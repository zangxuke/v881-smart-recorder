/**
 * @file    cx_sip.c
 * @brief   cx_sip 实现: 把 baresip 当库用.
 *
 * 设计要点:
 *   1. baresip 的 API 不是线程安全的, 所有调用都必须在它的事件循环线程里执行。
 *      本文件用一个 post() 统一做"投递": 调用方线程 -> re 的 mqueue ->
 *      事件循环线程; 若已经在循环线程里(用户回调中), 直接执行, 避免自投自等。
 *   2. baresip 的配置是全局单例, 所以本库也是单例。
 *   3. 不读 baresip 的配置文件也能跑: init 里 conf_configure() 之后,
 *      把音频/视频关键字段全部显式覆盖一遍, 不依赖默认值。
 *
 * 与板端方案的衔接:
 *   本文件的视频走"baresip 自己采集+avcodec 编解码", 用于 PC 联调;
 *   板子阶段把 avcodec/v4l2 换成自定义 vidcodec + dummy vidsrc,
 *   业务侧看到的 cx_sip_* 接口不变, 只是多调 cx_sip_video_push()。
 */

#include <string.h>
#include <stdio.h>
#include <stdlib.h>
#include <stdarg.h>
#include <unistd.h>
#include <errno.h>
#include <time.h>
#include <pthread.h>

#include <re.h>
#include <baresip.h>

#include "cx_sip.h"

/* cx_sip_vidisp.c: 内建视频显示后端 "cxdump" (无桌面时把帧存成 BMP) */
int  cx_vidisp_register(void);
void cx_vidisp_unregister(void);

/* cx_sip_mpp.c: 全志 MPP VI+VENC 取流 (板端), PC 构建里是空实现 */
#include "cx_sip_mpp.h"

/* cx_sip_vneg.c: SDP 视频参数协商 (分辨率/帧率/码率) */
#include "cx_sip_vneg.h"

/* ------------------------------------------------------------------ */
/* 内部状态                                                            */
/* ------------------------------------------------------------------ */
static struct {
    cx_sip_cfg_t cfg;              /* 对外配置的本地副本, 字符串指向下面的数组 */

    char server[160];
    char user[64];
    char pass[64];
    char transport[8];
    char asrc_dev[128];
    char aplay_dev[128];
    char vsrc[16];
    char vsrc_dev[128];
    char vdisp[32];
    char vdisp_dev[192];
    char vcodec[16];
    char modpath[256];
    char aor[320];
    char dial_uri[256];            /* 按键呼叫的默认目标 */

    cx_sip_event_cb cb;
    void *cb_user;                 /* 回调的透传指针; 不能叫 user, 会和上面的 SIP 用户名字段重名 */

    struct ua *ua;
    struct call *call;
    struct message *smsg;          /* libbaresip 内置的 message 实例, 不持有引用 */
    struct sip_lsnr *reg_lsnr;     /* 冒充注册服务器的请求监听器 (可为空) */
    struct sip_lsnr *trace_lsnr;   /* 只打日志不消费的监听器, 排错用 */
    struct mqueue *mq;             /* 把调用投递到事件循环线程 */

    cx_sip_msg_cb msg_cb;          /* 收到的 SIP MESSAGE 往哪送 */
    void *msg_user;

    /* ---- 心跳 (定时给对端发一条 JSON) ---- */
    pthread_t       hb_thread;
    pthread_mutex_t hb_mtx;
    pthread_cond_t  hb_cnd;
    bool   hb_run;                 /* false = 线程该退出了 */
    bool   hb_started;
    int    hb_sec;
    char   hb_uri[192];
    cx_sip_hb_extra_cb hb_extra;   /* 应用层追加字段, 可为 NULL */
    void  *hb_user;
    time_t hb_t0;                  /* 起搏时刻, 用来算 uptime */

    thrd_t thread;
    bool   thread_started;
    bool   inited;
    bool   loop_running;
    bool   registered;
    bool   re_inited;              /* 本线程是否已经 re_thread_init (run_in_caller 模式) */

    /* 跨线程握手: 线程里做完 baresip 初始化再让 init 返回 */
    int    setup_err;
    bool   setup_done;

    char last_error[256];
} g;

/* 初始化走到哪一步了, 失败时按这个回滚 (0=未开始, 1=libre, 2=baresip, 3=ua) */
static int s_stage;

/* baresip 的所有初始化/收尾都必须在"跑 re_main 的那个线程"里做:
 * re 的 fd 是按线程归属的(tss), 在主线程建的 socket 挂到 re_global 上,
 * 循环线程用自己那份 re 去 poll, 永远看不到这些 fd —— 表现就是
 * "能发不能收": 发 REGISTER 出去, 对面回什么本机都收不到, 直到超时。 */
static int  core_setup(void);
static void core_teardown(void);

static void set_err(const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(g.last_error, sizeof(g.last_error), fmt, ap);
    va_end(ap);
}

static void emit(cx_sip_event_t ev, const char *detail)
{
    if (g.cb)
        g.cb(ev, detail, g.cb_user);
}

static void cpy(char *dst, size_t sz, const char *src, const char *def)
{
    str_ncpy(dst, (src && *src) ? src : def, sz);
}

/* 定义在下面, bevent_handler 里要用 */
static enum sdp_dir map_vdir(int d);
static void apply_video_dir(struct call *call);

/* ------------------------------------------------------------------ */
/* 线程投递                                                            */
/* ------------------------------------------------------------------ */
typedef void (*cx_fn)(void *);

struct posted {
    cx_fn fn;
    void *arg;
};

/* mqueue 的回调 (在循环线程里执行) */
static void posted_run(int id, void *data, void *arg)
{
    struct posted *p = data;
    (void)id;
    (void)arg;
    p->fn(p->arg);
    free(p);
}

/**
 * 当前线程是不是 baresip 的事件循环线程.
 *
 * 不能用 re_thread_check(): 它比的是 re 实例创建时记下的那个 tid。init 是在
 * 调用方(主)线程里跑的, 那个 tid 就是主线程, 于是主线程永远被误判成"在循环
 * 线程上" —— post() 会直接内联执行, baresip 的调用就跑到主线程去了(竞态),
 * close() 的守卫也会误报"不要在回调里调用"。
 */
static bool in_loop_thread(void)
{
    if (g.thread_started)
        return thrd_equal(thrd_current(), g.thread) != 0;

    /* 没起内部线程 = 调用方自己跑 re_main, 那时调用方就是循环线程 */
    return g.loop_running ? true : false;
}

/**
 * 把 fn 投递到 baresip 事件循环线程执行.
 * 已经在循环线程里就直接执行 —— 用户回调里调 API 才不会死锁.
 *
 * 用 re 的 mqueue (线程安全的消息队列) 而不是 re_thread_async_main():
 * async 的 mqueue 是"谁先调用 re_thread_async_* 就注册到谁的 re 实例上",
 * 我们从调用方线程发起投递时, 那条管道挂在了从不跑 re_main 的线程上,
 * 结果任务永远没人取 —— 表现就是调了 API 却一点事件都没有。
 * 我们自己在循环线程里建 mqueue, 管道一定挂在 re_main 的 poll 上。
 */
static int post(cx_fn fn, void *arg)
{
    struct posted *p;
    int err;

    if (!g.inited)
        return CX_SIP_ERR_STATE;

    if (in_loop_thread()) {
        fn(arg);
        return CX_SIP_OK;
    }

    if (!g.loop_running || !g.mq)
        return CX_SIP_ERR_STATE;

    p = malloc(sizeof(*p));
    if (!p)
        return CX_SIP_ERR_MEM;
    p->fn  = fn;
    p->arg = arg;

    err = mqueue_push(g.mq, 0, p);
    if (err) {
        free(p);
        return CX_SIP_ERR_THREAD;
    }
    return CX_SIP_OK;
}

/* ------------------------------------------------------------------ */
/* SIP MESSAGE (RFC 3428, 即时消息; 不建立通话)                        */
/* ------------------------------------------------------------------ */

/* 收到消息. baresip 在事件循环线程里调这个回调, 所以可以直接 emit.
 * body 是 mbuf, 只在本回调内有效, 要留住只能自己拷。 */
static void on_sip_message(struct ua *ua, const struct pl *peer,
                           const struct pl *ctype, struct mbuf *body, void *arg)
{
    char from[128] = "";
    char ct[64] = "";
    char text[CX_SIP_MSG_MAX + 1];
    size_t n;

    (void)ua;
    (void)arg;

    if (peer)
        re_snprintf(from, sizeof(from), "%r", peer);
    if (ctype)
        re_snprintf(ct, sizeof(ct), "%r", ctype);

    n = body ? mbuf_get_left(body) : 0;
    if (n > CX_SIP_MSG_MAX)
        n = CX_SIP_MSG_MAX;
    if (n && body)
        memcpy(text, mbuf_buf(body), n);
    text[n] = '\0';

    info("cx_sip: 收到消息 from=%s type=%s %zu 字节\n",
         from[0] ? from : "?", ct[0] ? ct : "?", n);

    if (g.msg_cb)
        g.msg_cb(from, ct, text, g.msg_user);

    emit(CX_SIP_EV_MESSAGE, text);
}

struct msg_req {
    char  uri[192];
    char  ctype[64];               /* 空串 = 用环境变量/默认值 */
    char *text;                    /* strdup 出来的, do_message 负责释放 */
};

static void do_message(void *arg)
{
    struct msg_req *r = arg;
    const char *ct, *accept;
    int err;

    /* 自己拼报文而不是用 message_send(), 因为要能控制 Content-Type。
     *
     * 三级取值 (优先在前):
     *   1. cx_sip_message_send_ctype() 显式指定
     *   2. 环境变量 CX_MSG_CTYPE  —— 现场改类型不用重编
     *   3. "text/plain"           —— 走 Asterisk 时唯一能过的一种
     *
     * 实测: Asterisk 23 对 MESSAGE 只放行 text/plain, 报 application/json
     * 会被回 415 Unsupported Media Type, 消息死在服务器。所以默认值就是
     * text/plain, 心跳的 JSON 也只是"正文是 JSON", 类型不变。
     * 另外某些旧客户端对带参数的 Content-Type (例如加了 charset) 只弹通知
     * 不入聊天记录, 严格匹配裸 text/plain 才存 —— 默认值一并保守处理。
     *
     * Accept 默认跟着 ct 走: text 类时仍只声明 text/plain (和历史报文一字
     * 不差, 免得旧客户端又犯病), 其它类型用通配, 不限制对端回什么。
     * 也可用 CX_MSG_ACCEPT 覆盖。
     * 打开 CX_MSG_DUMP=1 可把完整报头打进日志, 排查客户端兼容性用。 */
    ct = r->ctype[0] ? r->ctype : getenv("CX_MSG_CTYPE");
    if (!ct || !*ct)
        ct = "text/plain";

    accept = getenv("CX_MSG_ACCEPT");
    if (!accept || !*accept)
        accept = strncmp(ct, "text/", 5) ? "*/*" : "text/plain";

    if (getenv("CX_MSG_DUMP")) {
        info("cx_sip: [MESSAGE] -> %s\n"
             "  Accept: %s\n"
             "  Content-Type: %s\n"
             "  Content-Length: %zu\n"
             "  body: %s\n",
             r->uri, accept, ct, strlen(r->text), r->text);
    }

    err = sip_req_send(g.ua, "MESSAGE", r->uri, NULL, NULL,
                       "Accept: %s\r\n"
                       "Content-Type: %s\r\n"
                       "Content-Length: %zu\r\n"
                       "\r\n%s",
                       accept, ct, strlen(r->text), r->text);
    if (err) {
        set_err("消息发送失败 (%d): %s", err, r->uri);
        emit(CX_SIP_EV_ERROR, g.last_error);
    }
    else {
        info("cx_sip: 消息已发出 -> %s (%zu 字节)\n", r->uri, strlen(r->text));
    }

    free(r->text);
    free(r);
}

/* ------------------------------------------------------------------ */
/* 心跳: 每隔 N 秒给对端发一条 JSON 状态报文                            */
/* ------------------------------------------------------------------ */
/*
 * 为什么要独立线程而不是用 re 的 tmr:
 *   心跳的语义是"不管有没有通话、通话里媒体线程忙不忙, 都要按点报"。
 *   挂在 re_main 的定时器上, 一旦事件循环被某个慢操作(例如 ALSA 打开失败重试)
 *   拖住, 心跳就会跟着漂。独立线程用 clock_gettime(CLOCK_MONOTONIC) 计时,
 *   只把"真正发送"这一件事 post 回事件循环 —— 发送仍由 baresip 做, 线程安全。
 *
 * 未注册成功、或没有目标号码时, 本轮直接跳过(不攒积压, 不补发)。
 */

/* JSON 字符串转义 (设备名可能带引号/反斜杠/中文) */
static void hb_escape(char *dst, size_t dsz, const char *src)
{
    size_t o = 0;

    if (!dsz)
        return;

    for (; src && *src && o + 8 < dsz; src++) {
        unsigned char c = (unsigned char)*src;

        switch (c) {
        case '"':  dst[o++] = '\\'; dst[o++] = '"';  break;
        case '\\': dst[o++] = '\\'; dst[o++] = '\\'; break;
        case '\n': dst[o++] = '\\'; dst[o++] = 'n';  break;
        case '\r': dst[o++] = '\\'; dst[o++] = 'r';  break;
        case '\t': dst[o++] = '\\'; dst[o++] = 't';  break;
        default:
            if (c < 0x20)
                o += (size_t)re_snprintf(dst + o, dsz - o, "\\u%04x", (unsigned)c);
            else
                dst[o++] = (char)c;      /* UTF-8 多字节原样保留 */
            break;
        }
    }
    dst[o] = '\0';
}

static void hb_build(char *body, size_t bsz)
{
    char dev[96];
    char tbuf[40];
    char extra[384] = "";
    time_t now = time(NULL);
    struct tm tm;
    int spk, mic;

    hb_escape(dev, sizeof(dev), g.user[0] ? g.user : "unknown");
    localtime_r(&now, &tm);
    strftime(tbuf, sizeof(tbuf), "%Y-%m-%d %H:%M:%S", &tm);

    if (g.hb_extra && g.hb_extra(extra, sizeof(extra), g.hb_user) < 0)
        extra[0] = '\0';

    /* 音量接口在没链 libasound 时返回负值, 用 -1 表示"读不到", 别混进 JSON 数字里 */
    spk = cx_sip_spk_vol_percent();
    mic = cx_sip_mic_vol_percent();
    if (spk < 0) spk = -1;
    if (mic < 0) mic = -1;

    re_snprintf(body, bsz,
        "{\"type\":\"heartbeat\",\"ver\":1,\"dev\":\"%s\","
        "\"ts\":%ld,\"time\":\"%s\",\"uptime\":%ld,"
        "\"reg\":%d,\"call\":%d,\"spk\":%d,\"mic\":%d%s}",
        dev, (long)now, tbuf,
        (long)(now - g.hb_t0),
        g.registered ? 1 : 0,
        g.call ? 1 : 0,
        spk, mic, extra);
}

static void hb_tick(void)
{
    static struct timespec last;   /* 只被心跳线程用, 不需要加锁 */
    struct timespec now;
    char body[CX_SIP_MSG_MAX];
    const char *dst, *ct;
    int err;

    /* 没注册就别发: 否则每轮都往事件回调里塞一个 ERROR, 现场日志全是噪音 */
    if (!g.registered || !g.loop_running)
        return;

    /* 防刷屏闸门: 两次发送间隔不得小于半个周期。
     * 挡的是"计时算错导致满速空转"这类事故 —— 现场真的发生过: cond 时钟域
     * 用错, 12 秒发了 8184 条, 手机通知栏被刷爆、服务器也可能限流。宁可不发,
     * 也不能让它无限发。 */
    clock_gettime(CLOCK_MONOTONIC, &now);
    if (last.tv_sec &&
        (now.tv_sec - last.tv_sec) < (time_t)(g.hb_sec / 2)) {
        info("cx_sip: 心跳被节流 (距上次 %ld 秒 < %d), 检查计时逻辑\n",
             (long)(now.tv_sec - last.tv_sec), g.hb_sec / 2);
        return;
    }

    dst = g.hb_uri[0] ? g.hb_uri : g.dial_uri;
    if (!dst || !*dst)
        return;

    /* 心跳正文就是 JSON, 但 Content-Type 必须留在 text/plain:
     * 实测 Asterisk 23 (res_pjsip) 对 MESSAGE 只放行 text/plain, 带
     * "application/json" 直接回 415 Unsupported Media Type, 消息根本到不了
     * 手机 —— 正文是不是 JSON 跟类型无关, 对端按正文里的 "type" 分流即可。
     * 只有绕开 Asterisk 直连、或换支持 application/json 的服务器时才用
     * CX_HB_CTYPE 改 (也支持 CX_MSG_CTYPE 一把改)。 */
    ct = getenv("CX_HB_CTYPE");
    if (!ct || !*ct)
        ct = getenv("CX_MSG_CTYPE");
    if (!ct || !*ct)
        ct = "text/plain";

    hb_build(body, sizeof(body));

    err = cx_sip_message_send_ctype(dst, body, ct);
    if (err == CX_SIP_OK) {
        last = now;              /* 只有真发出去了才记账, 失败下轮还能重试 */
        info("cx_sip: 心跳已投递 -> %s (%zu 字节, %s)\n",
             dst, strlen(body), ct);
    }
}

static void *hb_main(void *arg)
{
    struct timespec ts;
    (void)arg;

    for (;;) {
        bool run;
        int rc = 0;

        clock_gettime(CLOCK_MONOTONIC, &ts);
        ts.tv_sec += (g.hb_sec > 0) ? g.hb_sec : 30;

        pthread_mutex_lock(&g.hb_mtx);
        /* 只能靠 rc == 0 (被 stop 的 signal 唤醒) 继续等:
         *   ETIMEDOUT -> 到点, 该发了;
         *   其它错误 (EINVAL 等) -> 绝不能再循环, 否则就是满速空转刷屏。 */
        while (g.hb_run && rc == 0)
            rc = pthread_cond_timedwait(&g.hb_cnd, &g.hb_mtx, &ts);
        run = g.hb_run;
        pthread_mutex_unlock(&g.hb_mtx);

        if (!run)
            break;

        hb_tick();
    }

    return NULL;
}

int cx_sip_heartbeat_start(int interval_sec, const char *uri)
{
    const char *env;
    int sec = interval_sec;

    if (!g.inited)
        return CX_SIP_ERR_STATE;

    /* 现场改间隔不用重编: CX_HB_SEC=20 ./run.sh */
    env = getenv("CX_HB_SEC");
    if (env && *env)
        sec = atoi(env);

    if (sec <= 0)
        return CX_SIP_ERR_PARAM;
    if (sec < 5)                /* 再密就是拿 SIP 事务刷屏了 */
        sec = 5;
    if (sec > 86400)
        sec = 86400;

    if (g.hb_started)
        (void)cx_sip_heartbeat_stop();

    g.hb_sec = sec;
    g.hb_t0  = time(NULL);

    env = getenv("CX_HB_URI");
    if (env && *env)
        str_ncpy(g.hb_uri, env, sizeof(g.hb_uri));
    else if (uri && *uri && uri != g.hb_uri)   /* 自拷贝会踩 memcpy 的 UB */
        str_ncpy(g.hb_uri, uri, sizeof(g.hb_uri));
    else
        str_ncpy(g.hb_uri, g.dial_uri, sizeof(g.hb_uri));

    if (!g.hb_uri[0])
        info("cx_sip: 心跳启用但还没有目标号码 (配 cfg.hb_uri 或 cfg.dial_uri)\n");

    pthread_mutex_init(&g.hb_mtx, NULL);

    /* 这里必须是 MONOTONIC 时钟: hb_main 用 clock_gettime(CLOCK_MONOTONIC)
     * 算绝对截止时间, 而 cond 默认是 CLOCK_REALTIME。两者的时间基准差了
     * 一个"开机至今的秒数"(1970 vs 上电), 混用会让 timedwait 认为早已过期,
     * 立刻返回 ETIMEDOUT -> 心跳线程满速空转, 一条接一条刷 MESSAGE。
     * 现场实测过: 12 秒发了 8184 条。别删这个 condattr。 */
    {
        pthread_condattr_t ca;

        pthread_condattr_init(&ca);
        pthread_condattr_setclock(&ca, CLOCK_MONOTONIC);
        pthread_cond_init(&g.hb_cnd, &ca);
        pthread_condattr_destroy(&ca);
    }

    g.hb_run = true;

    if (pthread_create(&g.hb_thread, NULL, hb_main, NULL) != 0) {
        g.hb_run = false;
        pthread_mutex_destroy(&g.hb_mtx);
        pthread_cond_destroy(&g.hb_cnd);
        set_err("心跳线程创建失败");
        return CX_SIP_ERR_THREAD;
    }

    g.hb_started = true;
    info("cx_sip: 心跳已启动, 每 %d 秒一次 -> %s\n",
         sec, g.hb_uri[0] ? g.hb_uri : "(未配置目标)");
    return CX_SIP_OK;
}

int cx_sip_heartbeat_stop(void)
{
    if (!g.hb_started)
        return CX_SIP_OK;

    pthread_mutex_lock(&g.hb_mtx);
    g.hb_run = false;
    pthread_cond_signal(&g.hb_cnd);
    pthread_mutex_unlock(&g.hb_mtx);

    pthread_join(g.hb_thread, NULL);

    g.hb_started = false;
    pthread_mutex_destroy(&g.hb_mtx);
    pthread_cond_destroy(&g.hb_cnd);
    info("cx_sip: 心跳已停止\n");
    return CX_SIP_OK;
}

int cx_sip_heartbeat_active(void)
{
    return g.hb_started ? 1 : 0;
}

void cx_sip_set_hb_extra(cx_sip_hb_extra_cb cb, void *user)
{
    g.hb_extra = cb;
    g.hb_user  = user;
}

/* ------------------------------------------------------------------ */
/* 视频参数协商 (对端 SDP -> 编码器参数)                                */
/* ------------------------------------------------------------------ */
/* 启动参数 (-g/-f/-b) 只在"对端没提要求"时生效; 对端提了就按对端的来,
 * 但必须过一遍本机范围 (见 cx_sip_vneg.c)。
 *
 * 时机是唯一的关键: REMOTE_SDP 事件发生在对端 SDP 解析完、媒体起流之前,
 * 也就是 video_start_source() 之前 —— 这是能改编码参数的唯一窗口。晚一步
 * VENC 就按老参数建好链了, 通话中再改只能重来 (本版不支持, 见 src_update)。 */

/* 生效范围: 环境变量给一套, cfg 里显式填了的覆盖上去 (cfg 更接近业务意图) */
static void video_range(cx_vneg_t *mn, cx_vneg_t *mx)
{
    cx_vneg_range(mn, mx);

    if (g.cfg.video_min_w && g.cfg.video_min_h) {
        mn->w = g.cfg.video_min_w;
        mn->h = g.cfg.video_min_h;
    }
    if (g.cfg.video_max_w && g.cfg.video_max_h) {
        mx->w = g.cfg.video_max_w;
        mx->h = g.cfg.video_max_h;
    }
    if (g.cfg.video_min_fps > 0) mn->fps = g.cfg.video_min_fps;
    if (g.cfg.video_max_fps > 0) mx->fps = g.cfg.video_max_fps;
    if (g.cfg.video_min_kbps)    mn->kbps = g.cfg.video_min_kbps;
    if (g.cfg.video_max_kbps)    mx->kbps = g.cfg.video_max_kbps;
}

static bool video_nego_enabled(void)
{
    const char *e;

    if (!g.cfg.video || g.cfg.video_fixed)
        return false;

    /* 现场想临时退回"写死参数"不用重编: CX_VID_FIXED=1 */
    e = getenv("CX_VID_FIXED");
    return !(e && *e && atoi(e) != 0);
}

static struct sdp_media *call_video_media(struct call *call)
{
    struct video *v;
    struct stream *s;

    if (!call)
        return NULL;
    v = call_video(call);
    if (!v)
        return NULL;
    s = video_strm(v);
    return s ? stream_sdpmedia(s) : NULL;
}

/* baresip 的 vidcodec 模块给 H.264 分配的默认 payload type。
 * 只在"首次 offer、format list 还没填"这种拿不到真实 PT 的场合当兜底值。 */
#define CX_DEFAULT_H264_PT 96

/* 这一路 H.264 的 payload type; local=1 查本机列表, 0 查对端列表。
 * 报 imageattr 和解析 imageattr 都要带 PT, 所以得先把它找出来。 */
static unsigned media_h264_pt(const struct sdp_media *m, bool local)
{
    const struct list *lst;
    const struct le *le;

    if (!m)
        return 0;

    lst = sdp_media_format_lst(m, local);
    for (le = lst ? list_head(lst) : NULL; le; le = le->next) {
        const struct sdp_format *f = le->data;
        if (f->name && !strcmp(f->name, "H264"))
            return (unsigned)f->pt;
    }
    return 0;
}

/* 对端这次 SDP 里到底有没有 imageattr —— 有才在我们的应答里回一条。
 * RFC 6236 允许应答省略, 但"对端没发我们却主动发"容易被严格的客户端当成
 * 未知属性处理, 所以只在对方先提的时候才回。 */
static bool s_remote_img;

struct img_pick {
    unsigned pt;
    bool     hit;
    unsigned w, h;
};

/* 一个 payload type 可能有自己的一条 imageattr, 只认 H.264 那一条 */
static bool img_pick_cb(const char *name, const char *val, void *arg)
{
    struct img_pick *p = arg;
    cx_vneg_t t = { 0 };

    (void)name;

    if (p->hit || !val)
        return false;

    if (cx_vneg_parse_imageattr(val, p->pt, &t)) {
        p->w = t.w;
        p->h = t.h;
        p->hit = true;
    }
    return false;
}

/* CX_VID_SDP_DUMP=1 时把对端视频 m-line 的所有 a= 属性原样打出来。
 * 排查"对端到底发没发 imageattr / b=AS"时, 这一屏比猜十次都管用。 */
static bool dump_attr_cb(const char *name, const char *val, void *arg)
{
    (void)arg;
    info("cx_sip:   a=%s:%s\n", name ? name : "", val ? val : "");
    return false;
}

static void video_negotiate(struct call *call, const char *phase)
{
    struct sdp_media *m;
    const struct sdp_format *rf;
    struct img_pick ip = { 0 };
    cx_vneg_t req = { 0 }, def = { 0 }, mn, mx, out;
    unsigned max_mbps = 0, fs_w = 0;
    int32_t as_bw = 0, tias_bw = 0;
    const char *v, *force, *xv;
    char buf[128], src[96];
    int kind = 0;

    if (!video_nego_enabled())
        return;

    m = call_video_media(call);
    if (!m || sdp_media_disabled(m))
        return;      /* 没视频或对端关掉了 m=video, 保持默认 */

    if (getenv("CX_VID_SDP_DUMP")) {
        info("cx_sip: 对端视频 SDP (%s):\n", phase ? phase : "-");
        sdp_media_rattr_apply(m, NULL, dump_attr_cb, NULL);
    }

    /* 我们的 H.264 PT: 优先按对端列表里的, 没有再用本机的 */
    ip.pt = media_h264_pt(m, false);
    if (!ip.pt)
        ip.pt = media_h264_pt(m, true);

    /* fmtp 是最弱的一级: max-fs=3600 说明"我只能收 720p", 很多客户端
     * 不写 imageattr 但会写这个, 所以先拿它垫底。 */
    rf = sdp_media_rformat(m, "H264");
    if (rf && rf->rparams)
        cx_vneg_parse_fmtp(rf->rparams, &req, &max_mbps);
    fs_w = req.w;      /* fmtp 是否给了尺寸, 用来判断协商来源 */

    /* imageattr 比 max-fs 精确: 有就盖掉 */
    sdp_media_rattr_apply(m, "imageattr", img_pick_cb, &ip);
    s_remote_img = ip.hit;
    if (ip.hit) {
        req.w = ip.w;
        req.h = ip.h;
        kind = 1;
    }
    else if (fs_w) {
        kind = 2;
    }

    v = sdp_media_rattr(m, "framerate");
    if (v)
        cx_vneg_parse_framerate(v, &req.fps);

    /* b=AS 是 kbit/s 的"总带宽"(含 RTP/UDP/IP 头), 编码目标取九成;
     * 没有 AS 就看 RFC 3890 的 TIAS (bit/s)。 */
    as_bw = sdp_media_rbandwidth(m, SDP_BANDWIDTH_AS);
    if (as_bw > 0) {
        req.kbps = (unsigned)as_bw * 9 / 10;
    }
    else {
        tias_bw = sdp_media_rbandwidth(m, SDP_BANDWIDTH_TIAS);
        if (tias_bw > 0)
            req.kbps = (unsigned)(tias_bw / 1000) * 9 / 10;
    }

    /* 自定义属性 a=x-cx-video:1280x720@15/1200 —— 给自研 PC/手机端留的直通口子。
     * 标准客户端不会发它, 发了也不影响别人; 我们自己的 App 想精确点名参数时
     * 加这一行就够了, 不用去实现整套 imageattr。优先级高于 imageattr。 */
    xv = sdp_media_rattr(m, "x-cx-video");
    if (xv) {
        unsigned w = 0, h = 0, kb = 0;
        double fp = 0;
        if (sscanf(xv, "%ux%u@%lf/%u", &w, &h, &fp, &kb) >= 2) {
            if (w && h) { req.w = w; req.h = h; }
            if (fp > 0) req.fps = fp;
            if (kb) req.kbps = kb;
            kind = 4;
        }
    }

    /* 联调用: 对端不会发 imageattr 时, 假装它提了这个要求 */
    force = getenv("CX_VID_REQ");
    if (force && *force) {
        unsigned w = 0, h = 0, kb = 0;
        double fp = 0;
        if (sscanf(force, "%ux%u@%lf/%u", &w, &h, &fp, &kb) >= 2) {
            if (w && h) { req.w = w; req.h = h; }
            if (fp > 0) req.fps = fp;
            if (kb) req.kbps = kb;
            kind = 3;
        }
    }

    def.w = g.cfg.video_w;
    def.h = g.cfg.video_h;
    def.fps = g.cfg.video_fps;
    def.kbps = g.cfg.video_kbps;

    video_range(&mn, &mx);

    cx_vneg_resolve(&req, &def, &mn, &mx, max_mbps, &out);

    switch (kind) {
    case 1:  str_ncpy(src, "对端 imageattr", sizeof(src)); break;
    case 2:  str_ncpy(src, "对端 fmtp max-fs", sizeof(src)); break;
    case 3:  str_ncpy(src, "CX_VID_REQ 强制", sizeof(src)); break;
    case 4:  str_ncpy(src, "对端 x-cx-video", sizeof(src)); break;
    default: str_ncpy(src, "默认(对端未提)", sizeof(src)); break;
    }

    cx_vneg_set_target(&out, src);

    /* 帧率取整输出: re 的精简 printf 不认 "%.0f", 会退化成 6 位小数
     * (打出 "15.000000"), 所以自己转成 int 更省事。 */
    re_snprintf(buf, sizeof(buf), "%ux%u@%d/%u",
                out.w, out.h, (int)(out.fps + 0.5), out.kbps);

    info("cx_sip: 视频协商[%s] 对端: %ux%u@%.1f/%ukbps "
         "(imageattr=%s framerate=%s x-cx-video=%s b=AS=%d b=TIAS=%d max-mbps=%u)\n",
         phase ? phase : "-", req.w, req.h, req.fps, req.kbps,
         ip.hit ? "有" : "无", v ? v : "无", xv ? xv : "无",
         (int)as_bw, (int)tias_bw, max_mbps);
    info("cx_sip: 视频协商[%s] 结果: %s 来源=%s "
         "(默认 %ux%u@%d/%u, 范围 %ux%u..%ux%u @%d..%d / %u..%u)\n",
         phase ? phase : "-", buf, src,
         def.w, def.h, (int)(def.fps + 0.5), def.kbps,
         mn.w, mn.h, mx.w, mx.h,
         (int)(mn.fps + 0.5), (int)(mx.fps + 0.5),
         mn.kbps, mx.kbps);

    emit(CX_SIP_EV_VIDEO_NEGO, buf);
}

/* 在我们自己的 SDP 里报 imageattr / framerate。
 * 不报也不影响解码 (画面尺寸以码流里的 SPS 为准), 但 RFC 6236 要求应答里带回
 * 实际选的尺寸, 对端 (尤其按 imageattr 做显示的客户端) 才能提前排版。
 *
 * CX_VID_NO_IMAGEATTR=1 可以只关掉"报", 解析照旧 —— 留给"加了之后某个老
 * 客户端反而不认"的现场应急。 */
static bool imageattr_ok(void)
{
    const char *e = getenv("CX_VID_NO_IMAGEATTR");

    return !(e && *e && atoi(e) != 0);
}

static void video_publish_local(struct call *call, const char *phase)
{
    struct sdp_media *m;
    cx_vneg_t t = { 0 }, mn, mx;
    unsigned pt;
    char val[96];
    int offer;
    int have;
    bool dbg = getenv("CX_VID_SDP_DUMP") != NULL;

    if (dbg)
        info("cx_sip: [publish] phase=%s 协商开关=%d\n",
             phase ? phase : "-", video_nego_enabled() ? 1 : 0);

    if (!video_nego_enabled())
        return;

    m = call_video_media(call);
    if (dbg)
        info("cx_sip: [publish] call=%p video=%p sdp_media=%p\n",
             (void *)call, (void *)call_video(call), (void *)m);
    if (!m)
        return;

    pt = media_h264_pt(m, true);
    if (!pt)
        pt = media_h264_pt(m, false);
    if (!pt) {
        /* 首次呼出时拿不到 PT: stream_alloc() 只建了一个空的 sdp media,
         * H.264 的 format 要到 sipsess_desc_handler -> stream_encode() 才加
         * 进去, 而 bevent_call_emit(LOCAL_SDP) 在 sipsess_connect() 之前就
         * 触发了。这时只能按 vidcodec 的默认 PT 报 —— 加 imageattr 只是给
         * 对方一个建议范围, PT 填错了最坏情况是对方忽略这条属性, 不影响
         * 视频本身 (真实 PT 由后面的 rtpmap 决定)。 */
        pt = CX_DEFAULT_H264_PT;
        info("cx_sip: offer 阶段 PT 尚未生成, imageattr 按默认 %u 上报\n", pt);
    }

    offer = (phase && !strcmp(phase, "offer"));
    have  = (cx_vneg_get_target(&t, NULL, 0) == 0);

    if (offer && !have) {
        /* 主动呼出、还没拿到对端 SDP: 报我们能给的范围, 让对方在自己能收的
         * 尺寸里挑一个。对端不认这条属性也没关系, 下面照样按默认值发。
         * 帧率也一起报: 对端拿它估抖动缓冲, 不报就只能靠猜。 */
        sdp_media_set_lattr(m, true, "framerate", "%d",
                            (int)(g.cfg.video_fps + 0.5));
        if (imageattr_ok()) {
            video_range(&mn, &mx);
            re_snprintf(val, sizeof(val), "%u send [x=[%u:%u],y=[%u:%u]]",
                        pt, mn.w, mx.w, mn.h, mx.h);
            sdp_media_set_lattr(m, true, "imageattr", "%s", val);
        }
        return;
    }

    if (!have) {
        t.w   = g.cfg.video_w;
        t.h   = g.cfg.video_h;
        t.fps = g.cfg.video_fps;
    }

    /* 帧率一定报实际值: 对端拿它估抖动缓冲, 报 25 实际发 15 会更卡。
     * 用 %d 不用 %.0f: re 的精简 printf 不认精度 0, 会写成 25.000000。 */
    sdp_media_set_lattr(m, true, "framerate", "%d", (int)(t.fps + 0.5));

    /* 尺寸只在对方先提 imageattr 时回: 对方没提, 加了反而像"未请求的属性" */
    if (s_remote_img && imageattr_ok()) {
        re_snprintf(val, sizeof(val), "%u send [x=%u,y=%u]", pt, t.w, t.h);
        sdp_media_set_lattr(m, true, "imageattr", "%s", val);
    }
}

/* ------------------------------------------------------------------ */
/* baresip 事件                                                        */
/* ------------------------------------------------------------------ */
static void bevent_handler(enum bevent_ev ev, struct bevent *event, void *arg)
{
    struct call *call = bevent_get_call(event);
    const char *txt = bevent_get_text(event);
    (void)arg;

    switch (ev) {

    case BEVENT_REGISTERING:
        emit(CX_SIP_EV_REGISTERING, NULL);
        break;

    case BEVENT_REGISTER_OK:
        g.registered = true;
        emit(CX_SIP_EV_REGISTERED, NULL);
        break;

    case BEVENT_REGISTER_FAIL:
        g.registered = false;
        set_err("注册失败: %s", txt ? txt : "未知原因");
        emit(CX_SIP_EV_REGISTER_FAIL, txt);
        break;

    case BEVENT_UNREGISTERING:
        g.registered = false;
        emit(CX_SIP_EV_UNREGISTERED, NULL);
        break;

    case BEVENT_SIPSESS_CONN: {
        /* 兜底: call.accept=true 时根本不会走到这里。但如果谁把配置改回 false,
         * 这个事件没人接就意味着连 180 都不发, 主叫会一直重传 INVITE 到超时。 */
        struct ua *ua = bevent_get_ua(event);
        const struct sip_msg *msg = bevent_get_msg(event);
        int e;

        if (!ua || !msg)
            break;

        e = ua_accept(ua, msg);
        if (e)
            info("cx_sip: ua_accept 失败 (%d)\n", e);
        break;
    }

    case BEVENT_CALL_INCOMING:
        g.call = call;
        emit(CX_SIP_EV_INCOMING, call ? call_peeruri(call) : txt);
        if (g.cfg.auto_answer && call) {
            int err;

            /* 单向视频必须在应答之前把方向写进去: 200 OK 的 SDP
             * 是按 stream 的 local dir 生成的, 应答之后再改就得靠 re-INVITE,
             * 手机会先按 sendrecv 开摄像头再被改回来, 画面会闪一下。 */
            apply_video_dir(call);

            err = ua_answer(call_get_ua(call), call,
                            g.cfg.video ? VIDMODE_ON : VIDMODE_OFF);
            if (err) {
                set_err("自动接听失败: %d", err);
                emit(CX_SIP_EV_ERROR, g.last_error);
            }
        }
        break;

    case BEVENT_CALL_RINGING:
        emit(CX_SIP_EV_RINGING, call ? call_peeruri(call) : txt);
        break;

    case BEVENT_CALL_ESTABLISHED:
        g.call = call;
        emit(CX_SIP_EV_ESTABLISHED, call ? call_peeruri(call) : txt);
        break;

    /* 对端 SDP 解析完了、媒体还没起 —— 协商的唯一窗口, 见 video_negotiate() */
    case BEVENT_CALL_REMOTE_SDP:
        video_negotiate(call, txt);
        break;

    /* 我们的 SDP 马上就要序列化发出去了, 这时改 lattr 才来得及进报文 */
    case BEVENT_CALL_LOCAL_SDP:
        if (getenv("CX_VID_SDP_DUMP"))
            info("cx_sip: [bevent] LOCAL_SDP 到达, phase=%s\n",
                 txt ? txt : "-");
        video_publish_local(call, txt);
        break;

    case BEVENT_CALL_CLOSED:
        emit(CX_SIP_EV_CLOSED, txt);
        g.call = NULL;
        cx_vneg_clear_target();   /* 别让这次的通话参数漏到下一次 */
        break;

    case BEVENT_AUDIO_ERROR:
        set_err("音频设备错误 (ALSA 打不开或格式不支持)");
        emit(CX_SIP_EV_ERROR, g.last_error);
        break;

    case BEVENT_SHUTDOWN:
    case BEVENT_EXIT:
        emit(CX_SIP_EV_SHUTDOWN, NULL);
        break;

    case BEVENT_CALL_TRANSFER_FAILED:
        set_err("呼叫转移失败");
        emit(CX_SIP_EV_ERROR, g.last_error);
        break;

    default:
        break;
    }
}

/* ------------------------------------------------------------------ */
/* 配置                                                                */
/* ------------------------------------------------------------------ */
static void apply_config(struct config *c)
{
    /* 音频: 全部显式赋值, 不依赖 baresip 的默认配置或配置文件 */
    str_ncpy(c->audio.src_mod, "alsa", sizeof(c->audio.src_mod));
    str_ncpy(c->audio.play_mod, "alsa", sizeof(c->audio.play_mod));
    str_ncpy(c->audio.alert_mod, "alsa", sizeof(c->audio.alert_mod));
    str_ncpy(c->audio.src_dev, g.asrc_dev, sizeof(c->audio.src_dev));
    str_ncpy(c->audio.play_dev, g.aplay_dev, sizeof(c->audio.play_dev));

    /* 【必须为 true】这里的 accept 不是"自动接听", 而是"接受来电会话":
     * baresip 收到 INVITE 后, 若 accept=false 就只发一个 BEVENT_SIPSESS_CONN 事件
     * 然后**什么都不回**（连 100/180 都没有）。这个事件本来是给 menu 模块消费的,
     * 我们没加载 menu, 于是主叫一直重传 INVITE 直到 30s 超时 —— 屏幕上看就是
     * "手机能看到自己预览, PC 端一行响应都没有"。
     *
     * accept=true 时 baresip 会走 ua_accept() -> sipsess_accept(..., 180 "Ringing"),
     * 于是: 回 180 -> 触发 BEVENT_CALL_INCOMING -> 我们回调里等用户按 a -> 再 200 OK。
     * 真正的"自动接听"是 cfg.auto_answer, 在这里不参与。 */
    c->call.accept = true;
    if (c->call.local_timeout == 0)
        c->call.local_timeout = 120;      /* 来电 120s 无人接则超时 */

    if (g.cfg.video) {
        /* 只收不发时不要留 src_mod: 否则 baresip 会去 vidsrc_alloc("v4l2"),
         * 而 PC 上我们故意没加载 v4l2 模块, 会导致视频建立失败 */
        if (g.cfg.video_dir == CX_SIP_VDIR_RECVONLY) {
            c->video.src_mod[0] = '\0';
            c->video.src_dev[0] = '\0';
        }
        else {
            str_ncpy(c->video.src_mod, g.vsrc, sizeof(c->video.src_mod));
            str_ncpy(c->video.src_dev, g.vsrc_dev, sizeof(c->video.src_dev));
        }
        str_ncpy(c->video.disp_mod, g.vdisp, sizeof(c->video.disp_mod));
        str_ncpy(c->video.disp_dev, g.vdisp_dev, sizeof(c->video.disp_dev));
        c->video.width        = g.cfg.video_w;
        c->video.height       = g.cfg.video_h;
        c->video.fps          = g.cfg.video_fps;
        c->video.bitrate      = g.cfg.video_kbps * 1000;
        c->video.send_bitrate = g.cfg.video_kbps * 1000;
    }
    else {
        /* 不留任何视频源, 协商时就不会带 m=video */
        c->video.src_mod[0]  = '\0';
        c->video.disp_mod[0] = '\0';
        c->video.disp_dev[0] = '\0';
        c->video.width = c->video.height = 0;
        c->video.fps = 0;
    }
}

/* 模块目录: 优先用调用方指定的, 否则用编译期写死的绝对路径。
 * 注意 baresip 的 module_load(path, name) 在 path 为 NULL 时不会去读配置文件,
 * 只会拼出 "/g711.so" 这种路径 —— 所以这里必须自己给出目录。 */
#ifndef CX_SIP_MODULE_PATH
#define CX_SIP_MODULE_PATH ""
#endif

static const char *module_dir(void)
{
    if (g.modpath[0])
        return g.modpath;

    if (CX_SIP_MODULE_PATH[0] && access(CX_SIP_MODULE_PATH, R_OK) == 0)
        return CX_SIP_MODULE_PATH;

    return NULL;
}

static int load_module(const char *name, int required)
{
    const char *path = module_dir();
    int err;

    if (!path) {
        set_err("找不到 baresip 模块目录: 编译时没定义 CX_SIP_MODULE_PATH, "
                "也没用 -m 指定 (缺的是 %s.so)", name);
        return ENOENT;
    }

    err = module_load(path, name);

    if (err) {
        if (required) {
            set_err("模块 %s 加载失败 (%d): 检查 baresip 构建是否带该模块, "
                    "以及 module_path 是否指对", name, err);
            return err;
        }
        /* 可选模块失败不致命, 只在 last_error 里留个记录 */
        set_err("可选模块 %s 未加载 (%d), 相关能力不可用", name, err);
    }
    return err;
}

static int load_modules(void)
{
    int err;

    /* 不加载 cons: 它只是往 stderr 打日志(默认就有), 却会独占 UDP 5555,
     * 两个实例同时跑就报 "Address already in use", 白白吓人。 */

    /*
     * 音频链路: g711(编解码) + auconv(采样格式) + auresamp(重采样) + alsa(驱动)
     *
     * g711 是最容易漏的一个: baresip 的模块是一个个独立 .so, 不加载 g711
     * 就一个音频 codec 都没有, SDP 里 audio m-line 里一个 payload 都带不出来,
     * 手机呼进来直接被 488 拒掉 —— 而报错信息完全不会提"没 codec"。
     * auconv/auresamp 负责 8kHz(G.711) <-> 48kHz(现代声卡) 的转换,
     * 少了它们音频格式对不上, 通话建立后没声音或者直接报 BEVENT_AUDIO_ERROR。
     */
    err = load_module("g711", 1);
    if (err)
        return err;
    err = load_module("auconv", 1);
    if (err)
        return err;
    err = load_module("auresamp", 1);
    if (err)
        return err;

    /* alsa 是硬依赖: 没有它就没有声音 */
    err = load_module("alsa", 1);
    if (err)
        return err;

    if (g.cfg.video) {
        int mpp = !strcmp(g.vsrc, "mpp");

        /* 板端: 摄像头只能通过全志 MPP 的 VI->VENC 出图, 硬编出来的就是
         * H.264 裸流。这时不加载 avcodec/v4l2, 改用库内建的 "mpp" 视频源
         * + H264 透传编码器 (只做 RTP 分片, 不重新编码)。
         * 必须先注册我们的 H264 (list_append, 先注册的先被选为编码器),
         * 再加载 avcodec 只当解码器用 —— 否则 avcodec 的 libx264 会被选中,
         * 板子上既没装也编不动。 */
        if (mpp) {
            err = cx_mpp_register();
            if (err) {
                set_err("内建 MPP 视频源注册失败 (%d): 编译时忘了加 CX_WITH_MPP?",
                        err);
                return err;
            }

            /* 只发不收时不需要解码器, 连 avcodec 都不用装 */
            if (g.cfg.video_dir != CX_SIP_VDIR_SENDONLY)
                (void)load_module("avcodec", 0);
        }
        else {
            /* avcodec 提供 H.264 编解码, 收发都要, 没有它视频协商不起来 */
            err = load_module("avcodec", 1);
            if (err)
                return err;
        }

        /* 只有需要"发"的时候才要摄像头; 只收不发(PC 看手机)不装摄像头也能跑 */
        if (g.cfg.video_dir != CX_SIP_VDIR_RECVONLY && !mpp) {
            err = load_module("v4l2", 1);
            if (err)
                return err;
        }

        /* 只有需要"看"的时候才要显示; 板端只发不收, 不需要屏幕.
         * "cxdump" 是本库内建的落盘后端, 不需要 dlopen 任何东西. */
        if (g.cfg.video_dir != CX_SIP_VDIR_SENDONLY && g.vdisp[0]) {
            if (!strcmp(g.vdisp, "cxdump")) {
                err = cx_vidisp_register();
                if (err) {
                    set_err("内建视频后端 cxdump 注册失败 (%d)", err);
                    return err;
                }
            }
            else {
                /* 可选模块: 加载不上不致命, 顶多是"看不到画面" */
                (void)load_module(g.vdisp, 0);
            }
        }
    }

    if (g.cfg.aec) {
        /* webrtc_aec 不是每次构建都有; 先看文件在不在, 免得 dlopen 失败刷屏 */
        char path[300];
        const char *dir = module_dir();

        if (dir) {
            re_snprintf(path, sizeof(path), "%s/webrtc_aec.so", dir);
            if (access(path, R_OK) == 0)
                (void)module_load(dir, "webrtc_aec");
        }
    }

    return 0;
}

/* ------------------------------------------------------------------ */
/* 最小 REGISTER 应答 (把本机当成"注册服务器")                          */
/* ------------------------------------------------------------------ */
/*
 * 背景: baresip 只是 UA, 不是 registrar。手机软电话 (PortSIP UC 等) 打开后
 * 第一件事是发 REGISTER, 而裸 baresip 对没实现的方法由 re 统一回 501,
 * 客户端表现就是永远卡在"登录中", 根本进不去拨号盘。
 *
 * uag_sip() 是 baresip.h 里的公开 API, 拿到内部那套 SIP 栈之后, 用 re 的
 * sip_listen() 挂一个请求监听器: REGISTER 回 200 OK, 别的方法返回 false
 * 交回给 baresip 自己处理 (INVITE 走 sipsess, 不受影响)。
 *
 * 不做鉴权 —— 只在点对点联调场景用, 相当于"谁注册都同意"。
 */
/* 取某个头部的原始值, 没有就返回 NULL */
static const struct pl *hdr_val(const struct sip_msg *msg, enum sip_hdrid id)
{
    struct le *le;

    for (le = msg->hdrl.head; le; le = le->next) {
        const struct sip_hdr *hdr = le->data;

        if (hdr->id == id)
            return &hdr->val;
    }

    return NULL;
}

/* 冒充 registrar:
 *   REGISTER -> 200 OK, 把对端自己的 Contact 原样回给它 (registrar 的正常行为)
 *   OPTIONS  -> 200 OK + Allow, 有的软电话登录后拿它探活, 不回就被判成不可达
 * 其它方法一律放行给 baresip (INVITE 走 sipsess, 不受影响)。 */
static bool reg_handler(const struct sip_msg *msg, void *arg)
{
    char hdr[1024];
    const struct pl *ct;
    struct pl user;
    int n = 0;

    (void)arg;

    if (pl_strcmp(&msg->met, "REGISTER") && pl_strcmp(&msg->met, "OPTIONS"))
        return false;

    if (!pl_strcmp(&msg->met, "OPTIONS")) {
        re_snprintf(hdr, sizeof(hdr),
                    "Allow: INVITE, ACK, CANCEL, BYE, OPTIONS, REGISTER, INFO\r\n"
                    "Accept: application/sdp\r\n"
                    "Content-Length: 0\r\n\r\n");

        info("cx_sip: OPTIONS from %j:%u -> 200 OK\n",
             &msg->src, sa_port(&msg->src));

        (void)sip_treplyf(NULL, NULL, uag_sip(), msg, false, 200, "OK",
                          "%s", hdr);
        return true;
    }

    ct = hdr_val(msg, SIP_HDR_CONTACT);

    if (ct && pl_isset(ct) && !(ct->l == 1 && *ct->p == '*')) {
        /* 最标准的做法: 手里有什么 binding 就回什么 binding */
        n = re_snprintf(hdr, sizeof(hdr),
                        "Contact: %r\r\nExpires: %u\r\nContent-Length: 0\r\n\r\n",
                        ct, 3600u);
    }

    if (n <= 0) {
        /* 没有 Contact (或太长撑爆缓冲): 拿 from-user + 对端地址自己造一个 */
        user = msg->from.uri.user;
        if (!pl_isset(&user)) {
            user.p = g.user;
            user.l = strlen(g.user);
        }

        re_snprintf(hdr, sizeof(hdr),
                    "Contact: <sip:%r@%j:%u>;expires=%u\r\nExpires: %u\r\n"
                    "Content-Length: 0\r\n\r\n",
                    &user, &msg->src, sa_port(&msg->src), 3600u, 3600u);
    }

    if (ct && pl_isset(ct))
        info("cx_sip: REGISTER from %j:%u -> 200 OK (contact=%r)\n",
             &msg->src, sa_port(&msg->src), ct);
    else
        info("cx_sip: REGISTER from %j:%u -> 200 OK (无 Contact, 自己造一个)\n",
             &msg->src, sa_port(&msg->src));

    if (sip_treplyf(NULL, NULL, uag_sip(), msg, false, 200, "OK", "%s", hdr))
        warning("cx_sip: REGISTER 应答发送失败\n");

    return true;
}

/* 只打日志、不消费: 用来区分"包根本没到"和"到了但没人处理" */
static bool trace_handler(const struct sip_msg *msg, void *arg)
{
    (void)arg;

    info("cx_sip: <- %r %r from %j:%u\n",
         &msg->met, &msg->ruri, &msg->src, sa_port(&msg->src));

    return false;                  /* 继续交给后面的监听器 */
}

/* ------------------------------------------------------------------ */
/* SIP 原始报文跟踪                                                    */
/* ------------------------------------------------------------------ */
/* 上面那个 trace_handler 有个致命盲点:
 * sip_listen() 是 list_append(挂到链尾), 而 baresip 的 sipsess 监听器在
 * ua_init() 时就注册了, 排在链表前面; 它在 request_handler 里对 INVITE
 * 直接 return true 把消息 claim 掉 —— 所以**我们的 trace_handler 永远看不到 INVITE**。
 * "日志里没有 INVITE" 完全不能证明包没到。
 *
 * 用 re 的 sip_set_trace_handler 才是真正的底层抓包: 它在分发到任何监听器之前
 * 触发, INVITE/ACK/BYE/重传全都看得到。 */
static void sip_trace(bool tx, enum sip_transp tp, const struct sa *src,
                      const struct sa *dst, const uint8_t *pkt, size_t len,
                      void *arg)
{
    char line[128];
    size_t i;
    size_t n = 0;
    char c;

    (void)tp;
    (void)arg;

    for (i = 0; i < len && n < sizeof(line) - 1; i++) {
        c = (char)pkt[i];
        if (c == '\r' || c == '\n')
            break;
        line[n++] = (c >= 0x20 && c < 0x7f) ? c : '.';
    }
    line[n] = '\0';

    if (!n)
        return;

    info("cx_sip: %s %j:%u -> %j:%u  %s\n",
         tx ? "TX" : "RX",
         src, sa_port(src), dst, sa_port(dst), line);

    /* 只盯 SDP 里真正决定"能不能出图出声"的那几行: m= / c=IN /
     * a=rtpmap / a=fmtp / a=sendrecv 系列。首行只给方法和 URI,
     * 端口 0、编解码缺失、方向不对这些关键信息全在下面这些行里。*/
    {
        size_t pos = 0;

        while (pos < len) {
            size_t end = pos;
            size_t k = 0;
            char buf[96];

            while (end < len && pkt[end] != '\n')
                end++;

            while (pos < end && k < sizeof(buf) - 1) {
                c = (char)pkt[pos++];
                if (c != '\r')
                    buf[k++] = (c >= 0x20 && c < 0x7f) ? c : '.';
            }
            buf[k] = '\0';
            pos = (end < len) ? end + 1 : end;

            if (!k)
                continue;

            /* 打全: 只挑几条会把 a=framerate / a=imageattr / a=ssrc 滤掉,
             * 调试时反而误导 (以为没写进去)。 */
            if (!strncmp(buf, "m=", 2) || !strncmp(buf, "c=", 2)
                    || !strncmp(buf, "a=", 2) || !strncmp(buf, "b=", 2))
                info("cx_sip:   | %s\n", buf);
        }
    }
}

static void trace_init(void)
{
    if (!g.cfg.trace_sip)
        return;

    sip_set_trace_handler(uag_sip(), sip_trace);
    info("cx_sip: SIP 报文跟踪已开 (RX/TX)\n");
}

static int serve_register_init(void)
{
    int err;

    err = sip_listen(&g.trace_lsnr, uag_sip(), true, trace_handler, NULL);
    if (err)
        warning("cx_sip: 请求日志监听器注册失败 (%d), 不影响呼叫\n", err);

    if (!g.cfg.serve_register)
        return 0;

    err = sip_listen(&g.reg_lsnr, uag_sip(), true, reg_handler, NULL);
    if (err) {
        set_err("REGISTER 应答监听器注册失败 (%d)", err);
        return err;
    }

    return 0;
}

/* ------------------------------------------------------------------ */
/* SIP 监听端口                                                        */
/* ------------------------------------------------------------------ */
/*
 * baresip 4.x 没有"设置监听端口"的 API: cfg->sip.local (config 里的
 * sip_listen) 为空时, uag_transp_add() 对每块网卡都只 set 了 port 0,
 * 也就是绑定到**临时端口**。于是 -s 里写的 ":5060" 只进了 AOR,
 * 5060 上根本没人在收包 —— 对端发来的 REGISTER / INVITE 全部石沉大海,
 * 本机自己发 REGISTER 给自己的表现就是 32 秒后
 * "Register: Connection timed out [110]"。
 *
 * 这里在 ua_init() 之后直接往 SIP 栈里补一条 UDP 传输, 绑定到
 * <本机地址>:<端口>。发仍然走 baresip 自己那条临时端口(对端按 Contact
 * 回包, 一样收得到), 收则确实落到 5060 上。
 */
static void split_server(const char *srv, char *host, size_t hsz, uint16_t *port)
{
    const char *p;
    size_t n;

    *port = 5060;

    /* 只处理 host / host:port; IPv6 字面量(多个冒号)不拆, 交给下面的兜底 */
    p = strrchr(srv, ':');
    if (p && strchr(srv, ':') == p) {
        int v = atoi(p + 1);
        if (v > 0 && v < 65536)
            *port = (uint16_t)v;
        n = (size_t)(p - srv);
    }
    else {
        n = strlen(srv);
    }

    if (n >= hsz)
        n = hsz - 1;
    memcpy(host, srv, n);
    host[n] = '\0';
}

static int listen_init(void)
{
    struct sa laddr;
    char host[160];
    uint16_t port;
    int err;

    split_server(g.server, host, sizeof(host), &port);
    if (g.cfg.local_port)
        port = (uint16_t)g.cfg.local_port;

    err = sa_set_str(&laddr, host, port);
    if (err || !sa_isset(&laddr, SA_ADDR)) {
        /* 域名 / 0.0.0.0: 让网络层自己挑一块 IPv4 网卡 */
        const struct sa *def = net_laddr_af(baresip_network(), AF_INET);

        if (!def) {
            set_err("找不到本机 IPv4 地址, 无法在 %u 上监听", port);
            return EADDRNOTAVAIL;
        }
        sa_cpy(&laddr, def);
        sa_set_port(&laddr, port);
    }

	err = sip_transp_add(uag_sip(), SIP_TRANSP_UDP, &laddr);

	/* [cx] 点对点模式下 -s 写的就是本机地址, 上面的绑定成立。但注册到远端
	 * 服务器时 (如 -s 203.0.113.10:6050), host 是别人的地址, 绑上去必然
	 * EADDRNOTAVAIL(99) —— 表现就是启动直接失败 "监听 UDP 6050 失败 (99)"。
	 * 这种情况改绑本机出口地址 + 本地端口, -s 只用于 AOR。 */
	if (err == EADDRNOTAVAIL) {
		const struct sa *def = net_laddr_af(baresip_network(), AF_INET);
		uint16_t lport = g.cfg.local_port
			? (uint16_t)g.cfg.local_port : 5060;

		if (!def) {
			set_err("没有可用 IPv4 地址, 无法监听");
			return EADDRNOTAVAIL;
		}

		sa_cpy(&laddr, def);
		sa_set_port(&laddr, lport);
		err = sip_transp_add(uag_sip(), SIP_TRANSP_UDP, &laddr);
		port = lport;
	}

	if (err == EADDRINUSE) {
        set_err("UDP %u 已被占用 —— 多半是上一次的 cx_sip_test 没退干净, "
                "先 pkill -f cx_sip_test", port);
        return err;
    }
    if (err) {
        set_err("监听 UDP %u 失败 (%d)", port, err);
        return err;
    }

    info("cx_sip: SIP 监听 udp %j:%u\n", &laddr, port);
    return 0;
}

static void build_aor(void)
{
    /* baresip 的 account 语法: sip:user@host[:port][;transport=tcp][;auth_pass=xxx] */
    re_snprintf(g.aor, sizeof(g.aor), "sip:%s@%s;transport=%s%s%s",
                g.user, g.server, g.transport,
                g.pass[0] ? ";auth_pass=" : "", g.pass);
}

/* ------------------------------------------------------------------ */
/* 事件循环                                                            */
/* ------------------------------------------------------------------ */
/*
 * 关键: baresip 的初始化必须在本线程里完成。
 *
 * re 的 fd 表是**按线程**存的 (tss_set/tss_get)。之前在主线程里调 ua_init(),
 * SIP 的 UDP socket 都挂到了 re_global 上; 而这个线程 re_thread_init() 之后
 * 用的是自己那份 re, re_main() 只 poll 自己这份 —— 两边对不上, 于是:
 *   发: 正常 (sendto 不需要 poll)
 *   收: 永远收不到 (没人 poll 那个 fd)
 * 症状就是本机发 REGISTER 给自己, 32 秒 Connection timed out, 而 re 连
 * "unhandled request" 都不会打 —— 因为包压根没被读出来。
 */
static int loop_thread(void *arg)
{
    (void)arg;

    re_thread_init();

    g.setup_err = core_setup();

    if (!g.setup_err) {
        /* mqueue 必须在本线程创建: 它内部用 fd_listen() 把管道注册到
         * 本线程的 re 实例, 别的线程 push 才会唤醒这个循环 */
        if (mqueue_alloc(&g.mq, posted_run, NULL)) {
            g.mq = NULL;
            set_err("mqueue 创建失败: 命令无法投递到事件循环线程");
            g.setup_err = CX_SIP_ERR_THREAD;
        }
    }

    g.setup_done = true;

    if (!g.setup_err) {
        g.loop_running = true;
        re_main(NULL);
        g.loop_running = false;

        emit(CX_SIP_EV_SHUTDOWN, NULL);

        /* 顺序不能反: 队列的 fd 属于本线程的 re 实例,
         * re_thread_close() 之后再释放会碰到已销毁的 fhs 链表 */
        g.mq = mem_deref(g.mq);
    }

    /* 收尾也在本线程, 否则又是"在 A 线程建的 fd, 在 B 线程释放" */
    core_teardown();
    re_thread_close();

    return 0;
}

/* ------------------------------------------------------------------ */
/* 投递体 (跑在事件循环线程)                                            */
/* ------------------------------------------------------------------ */
struct call_req {
    char uri[192];
};

static void do_register(void *arg)
{
    int err;
    (void)arg;

    if (!g.ua) {
        emit(CX_SIP_EV_REGISTER_FAIL, "账号未创建");
        return;
    }

    err = ua_register(g.ua);
    if (err) {
        set_err("发起注册失败: %d", err);
        emit(CX_SIP_EV_REGISTER_FAIL, g.last_error);
    }
}

static void do_unregister(void *arg)
{
    (void)arg;
    if (g.ua)
        ua_unregister(g.ua);
}

/* 视频方向映射: 板端 H.265 单向推流就是 CX_SIP_VDIR_SENDONLY */
static enum sdp_dir map_vdir(int d)
{
    switch (d) {
    case CX_SIP_VDIR_SENDONLY: return SDP_SENDONLY;
    case CX_SIP_VDIR_RECVONLY: return SDP_RECVONLY;
    default:                   return SDP_SENDRECV;
    }
}

/*
 * 单向视频必须"改两处", 少改一处就会多出一条 re-INVITE.
 *
 *   1) call_set_video_ldir(): 改流的本地方向, 200 OK 里的 m=video 才会带
 *      a=recvonly / a=sendonly. 这一处是"给对端看的".
 *
 *   2) call_set_media_estdir(): 改 call->estvdir. 这一处是"给 baresip 自己看的".
 *
 * 为什么第 2 步不能省: baresip 在通话建立后 ~100ms 会跑 set_established_mdir()
 * (call.c), 它拿各流当前方向和 estvdir 比, 只要不一样就**补发一条 re-INVITE**
 * 把方向"纠正"回 estvdir —— 而 estvdir 是收到 INVITE 那一刻的快照(默认
 * sendrecv). 只改 ldir 的话, 每条单向视频通话都会凭空冒出一条本机发出的
 * INVITE(R-URI 是对端 Contact, 源端口是新的临时端口), 对端收到后再回一次
 * media update; 这一轮只要显示设备没起来就变成 488 No such device, 然后
 * 对端挂断 —— 日志里那一串 "rtp timestamp wraps backwards / H264 decode
 * error" 全是被这轮重协商搞乱的解码器状态, 不是编码问题.
 */
static void apply_video_dir(struct call *call)
{
    enum sdp_dir vd;

    if (!call || !g.cfg.video || g.cfg.video_dir == CX_SIP_VDIR_SENDRECV)
        return;

    vd = map_vdir(g.cfg.video_dir);

    call_set_video_ldir(call, vd);
    call_set_media_estdir(call, SDP_SENDRECV, vd);
}

static void do_call(void *arg)
{
    struct call_req *r = arg;
    int err;

    if (g.call) {
        set_err("已有通话在进行, 先挂断");
        emit(CX_SIP_EV_ERROR, g.last_error);
        goto out;
    }

    /* 打这行是为了排"日志里凭空冒出一条 INVITE": 本库只有这一个地方会呼出,
     * 有这行就说明确实是应用层调的, 没有就说明是别的进程/别的原因 */
    info("cx_sip: 主动呼出 -> %s\n", r->uri);
    cx_vneg_clear_target();   /* 上一通的参数不能带进来, 等对端 SDP 重新协商 */
    s_remote_img = false;

    err = ua_connect_dir(g.ua, &g.call, NULL, r->uri,
                         g.cfg.video ? VIDMODE_ON : VIDMODE_OFF,
                         SDP_SENDRECV, map_vdir(g.cfg.video_dir));
    if (err) {
        set_err("呼出失败 (%d): %s", err, r->uri);
        emit(CX_SIP_EV_ERROR, g.last_error);
    }

out:
    mem_deref(r);
}

static void do_answer(void *arg)
{
    int err;
    (void)arg;

    if (!g.call) {
        set_err("当前没有来电");
        emit(CX_SIP_EV_ERROR, g.last_error);
        return;
    }

    /* 单向视频: 先把方向写进去再应答 —— 200 OK 的 SDP 直接就是
     * a=recvonly(或 sendonly), 不用再发 re-INVITE.
     * 板端只发不收就走 SENDONLY 这一支. 细节见 apply_video_dir(). */
    apply_video_dir(g.call);

    err = ua_answer(call_get_ua(g.call), g.call,
                    g.cfg.video ? VIDMODE_ON : VIDMODE_OFF);
    if (err) {
        set_err("接听失败 (%d)", err);
        emit(CX_SIP_EV_ERROR, g.last_error);
    }
}

static void do_hangup(void *arg)
{
    struct call *call = g.call;
    (void)arg;

    if (!call)
        return;

    /* scode = 0: 呼出用 CANCEL, 来电用 486, baresip 会自动选 */
    ua_hangup(call_get_ua(call), call, 0, "normal");
}

static void do_cancel(void *arg)
{
    (void)arg;
    re_cancel();
}

/* 一个键三态: 通话中挂断 / 来电接听 / 空闲呼默认号码.
 * 必须在循环线程里判断: g.call 的创建和释放、ua_answer/ua_hangup 都归那边管,
 * 在外面读 call_state() 可能读到正在销毁的 call。 */
static void do_toggle(void *arg)
{
    struct call_req *r;

    (void)arg;

    if (g.call) {
        if (call_state(g.call) == CALL_STATE_INCOMING) {
            info("cx_sip: 按键 -> 接听来电\n");
            do_answer(NULL);
        }
        else {
            info("cx_sip: 按键 -> 挂断\n");
            do_hangup(NULL);
        }
        return;
    }

    /* mem_alloc: re 4.x 直接返回指针; 释放由 do_call() 里的 mem_deref 负责 */
    r = mem_alloc(sizeof(*r), NULL);
    if (!r) {
        set_err("内存不足, 无法呼出");
        emit(CX_SIP_EV_ERROR, g.last_error);
        return;
    }
    memset(r, 0, sizeof(*r));
    str_ncpy(r->uri, g.dial_uri, sizeof(r->uri));

    do_call(r);
}

/* ------------------------------------------------------------------ */
/* 公开 API                                                            */
/* ------------------------------------------------------------------ */
int cx_sip_init(const cx_sip_cfg_t *cfg, cx_sip_event_cb cb, void *user)
{
    int err, i;

    if (g.inited)
        return CX_SIP_ERR_STATE;
    if (!cfg || !cfg->server || !cfg->user)
        return CX_SIP_ERR_PARAM;

    memset(&g, 0, sizeof(g));
    s_stage = 0;

    /* ---- 配置副本 ---- */
    cpy(g.server, sizeof(g.server), cfg->server, NULL);
    cpy(g.user, sizeof(g.user), cfg->user, NULL);
    cpy(g.pass, sizeof(g.pass), cfg->pass, "");
    cpy(g.transport, sizeof(g.transport), cfg->transport, "udp");
    cpy(g.asrc_dev, sizeof(g.asrc_dev), cfg->audio_src_dev, "default");
    cpy(g.aplay_dev, sizeof(g.aplay_dev), cfg->audio_play_dev, "default");
    cpy(g.vsrc, sizeof(g.vsrc), cfg->video_src, "v4l2");
    /* 视频源的"设备"默认值按源类型分开: v4l2 是设备节点, mpp 是 vipp 号 */
    cpy(g.vsrc_dev, sizeof(g.vsrc_dev), cfg->video_src_dev,
        strcmp(g.vsrc, "mpp") == 0 ? "0" : "/dev/video0");
    /* 显示模块比较特殊: 显式传空串 = 不显示, 只有传 NULL 才用默认 x11 */
    if (cfg->video_disp)
        str_ncpy(g.vdisp, cfg->video_disp, sizeof(g.vdisp));
    else
        str_ncpy(g.vdisp, "x11", sizeof(g.vdisp));
    cpy(g.vdisp_dev, sizeof(g.vdisp_dev), cfg->video_disp_dev, "");

    /* x11 离不开 X 服务器. SSH 里跑的时候 DISPLAY 通常是空的, 这时候如果硬走
     * x11, 症状是: 解码明明成功(日志里有 receiving with resolution), 但
     * video_start_display() 返回 ENODEV -> 整个 media update 失败 ->
     * baresip 回 488 -> 对端挂断. 与其让人对着黑屏猜, 不如提前降级并说清楚. */
    if (cfg->video && !strcmp(g.vdisp, "x11")) {
        const char *dsp = getenv("DISPLAY");

        if (!dsp || !*dsp) {
            if (g.vdisp_dev[0])
                str_ncpy(g.vdisp, "cxdump", sizeof(g.vdisp));
            else
                g.vdisp[0] = '\0';

            printf("[提示] 没有 DISPLAY, x11 开不了窗口 (画面不可能出现在屏幕上)\n");
            if (g.vdisp[0])
                printf("[提示] 已自动改用内建后端 cxdump, 视频帧会存到 %s\n",
                       g.vdisp_dev);
            else
                printf("[提示] 本次只收不显示. 想看到画面: 用 ssh -X / MobaXterm\n"
                       "       登录, 或者加 -D cxdump -F <目录> 把帧存成 BMP\n");
            fflush(stdout);
        }
    }

    /* 没声卡的机器 (工控机/服务器很常见) 上, alsa 的 "default" 打不开,
     * 音频流会报 BEVENT_AUDIO_ERROR. 通话本身还能通 (视频照走), 但一句声音
     * 都没有; 不提示的话很容易怀疑是 SIP 的问题. */
    if (!cfg->audio_src_dev && access("/dev/snd/controlC0", F_OK) != 0) {
        printf("[提示] 没检测到声卡 (/dev/snd/controlC0 不存在):\n"
               "       只测视频/信令: 加 -d null -o null (声音直接丢掉, 不发也不响)\n"
               "       要听声音: 插个 USB 声卡, aplay -l 看卡号, 再传\n"
               "                 -d plughw:N,0 -o plughw:N,0\n");
        fflush(stdout);
    }
    cpy(g.vcodec, sizeof(g.vcodec), cfg->video_codec, "h264");
    cpy(g.modpath, sizeof(g.modpath), cfg->module_path, NULL);
    cpy(g.dial_uri, sizeof(g.dial_uri), cfg->dial_uri, "");
    /* 心跳目标默认跟按键呼叫同一个号码: 板端通常只有一个联系人 */
    cpy(g.hb_uri, sizeof(g.hb_uri), cfg->hb_uri, g.dial_uri);

    g.cfg = *cfg;
    g.cfg.server = g.server;
    g.cfg.user = g.user;
    g.cfg.pass = g.pass;
    g.cfg.transport = g.transport;
    g.cfg.audio_src_dev = g.asrc_dev;
    g.cfg.audio_play_dev = g.aplay_dev;
    g.cfg.video_src = g.vsrc;
    g.cfg.video_src_dev = g.vsrc_dev;
    g.cfg.video_disp = g.vdisp;
    g.cfg.video_disp_dev = g.vdisp_dev;
    g.cfg.video_codec = g.vcodec;
    g.cfg.module_path = g.modpath;
    g.cfg.hb_uri = g.hb_uri;
    g.cfg.dial_uri = g.dial_uri;   /* 指向本地副本, 调用方的 uri 可以就地释放 */

    if (!g.cfg.video_w)  g.cfg.video_w  = 640;
    if (!g.cfg.video_h)  g.cfg.video_h  = 480;
    if (!g.cfg.video_fps) g.cfg.video_fps = 25;
    if (!g.cfg.video_kbps) g.cfg.video_kbps = 800;

    /* 协商模块要知道"对端什么都不提时我们会编多大": 主动呼出的 INVITE 在拿到
     * 对端 SDP 之前就得声明 H.264 level, 只能按这个尺寸算。用能力上限去声明
     * 会把 720p 的配置也标成 level 4.0, 没必要地挡住只支持 3.1 的对端。
     * CX_VID_REQ 是联调用的强制值, 一并算进来, 免得日志和报文对不上。 */
    {
        unsigned dw = g.cfg.video_w, dh = g.cfg.video_h;
        const char *f = getenv("CX_VID_REQ");
        unsigned w = 0, h = 0;

        if (f && *f && sscanf(f, "%ux%u", &w, &h) >= 2 && w && h) {
            dw = w;
            dh = h;
        }
        cx_vneg_set_default_size(dw, dh);
    }

    /* 密码里出现 AOR 分隔符会破坏语法, 提前拦住比调试一小时强 */
    if (strchr(g.pass, ';') || strchr(g.pass, '@')) {
        set_err("密码里不能含 ';' 或 '@' (baresip AOR 语法限制), 请改用简单密码");
        return CX_SIP_ERR_PARAM;
    }

    g.cb = cb;
    g.cb_user = user;

    /* ---- 从这里开始的所有 baresip 调用都必须在"跑 re_main 的那个线程"里做 ----
     * 原因见 loop_thread 上面的注释: re 的 fd 表是按线程存的, 在别的线程
     * 初始化就会"能发不能收"。 */
    g.inited = true;

    if (g.cfg.run_in_caller) {
        /* 调用方自己就是循环线程: 就地初始化, 之后由它调 cx_sip_run() */
        re_thread_init();
        g.re_inited = true;

        err = core_setup();
        if (err) {
            core_teardown();
            re_thread_close();
            g.re_inited = false;
            g.inited = false;
            g.cb = NULL;
            g.cb_user = NULL;
            return err;
        }

        if (g.cfg.hb_sec > 0)
            (void)cx_sip_heartbeat_start(g.cfg.hb_sec, g.cfg.hb_uri);
        return CX_SIP_OK;
    }

    err = thread_create_name(&g.thread, "cx_sip", loop_thread, NULL);
    if (err) {
        set_err("事件循环线程创建失败 (%d)", err);
        g.inited = false;
        return CX_SIP_ERR_THREAD;
    }
    g.thread_started = true;

    /* 等线程把 baresip 初始化完 (模块 dlopen + SIP 绑定, 几百毫秒) */
    for (i = 0; i < 8000 && !g.setup_done; i++)
        usleep(1000);

    if (!g.setup_done) {
        set_err("初始化超时 (8s): 事件循环线程没完成 baresip 初始化");
        cx_sip_cancel();
        thrd_join(g.thread, NULL);
        g.thread_started = false;
        g.inited = false;
        return CX_SIP_ERR_INIT;
    }

    if (g.setup_err) {
        /* 线程里已经 teardown 完了, join 收尸 */
        thrd_join(g.thread, NULL);
        g.thread_started = false;
        g.inited = false;
        g.cb = NULL;
        g.cb_user = NULL;
        return g.setup_err;
    }

    /* 等 re_main 真正跑起来: 否则调用方紧接着调 cx_sip_register() 时
     * mqueue 还没建好, post() 会把调用直接丢掉 */
    for (i = 0; i < 2000 && !g.loop_running; i++)
        usleep(1000);

    /* 事件循环已在跑, 心跳线程可以安全地往 mqueue 投递了 */
    if (g.cfg.hb_sec > 0)
        (void)cx_sip_heartbeat_start(g.cfg.hb_sec, g.cfg.hb_uri);

    return CX_SIP_OK;
}

/*
 * baresip 的初始化序列. 只在事件循环线程里调用 (loop_thread / run_in_caller
 * 的调用方线程), 失败时不做收尾 —— 由调用方统一 core_teardown()。
 */
static int core_setup(void)
{
    struct config *c;
    int err;

    s_stage = 0;

    err = libre_init();
    if (err) {
        set_err("libre_init 失败 (%d)", err);
        return CX_SIP_ERR_INIT;
    }
    s_stage = 1;

    /* 读系统/用户配置文件; 没有配置文件也继续, 后面我们自己覆盖关键项 */
    (void)conf_configure();

    c = conf_config();
    if (!c) {
        set_err("conf_config 返回空");
        return CX_SIP_ERR_INIT;
    }
    apply_config(c);

    err = baresip_init(c);
    if (err) {
        set_err("baresip_init 失败 (%d)", err);
        return CX_SIP_ERR_INIT;
    }
    s_stage = 2;

    err = ua_init("cx_sip/" CX_SIP_VERSION, true,
                  strcmp(g.transport, "tcp") == 0, false);
    if (err) {
        set_err("ua_init 失败 (%d)", err);
        return CX_SIP_ERR_INIT;
    }
    s_stage = 3;

    /* 真正把 SIP 绑到 -s 里的端口上, 否则 5060 上没人收包 */
    err = listen_init();
    if (err)
        return CX_SIP_ERR_INIT;

    trace_init();

    bevent_register(bevent_handler, NULL);

    /* 手机软电话要 REGISTER 成功才肯拨号, 这里让本机冒充注册服务器 */
    err = serve_register_init();
    if (err)
        return CX_SIP_ERR_INIT;

    err = load_modules();
    if (err)
        return CX_SIP_ERR_MODULE;

    build_aor();
    err = ua_alloc(&g.ua, g.aor);
    if (err) {
        set_err("账号创建失败 (%d): %s", err, g.aor);
        return CX_SIP_ERR_UA;
    }

    /* 点对点测试必需: 否则打到本机的 INVITE 会被 404 */
    ua_set_catchall(g.ua, g.cfg.catchall ? true : false);

    /* SIP MESSAGE: baresip 4.x 已经把 message 内置进 libbaresip 了
     * (modules 目录里没有 message.so, 不用 load_module),
     * 用 baresip_message() 取全局实例, 再挂自己的收消息回调。 */
    g.smsg = baresip_message();
    if (g.smsg) {
        err = message_listen(g.smsg, on_sip_message, NULL);
        if (err) {
            info("cx_sip: message_listen 失败 (%d), 收消息不可用\n", err);
            g.smsg = NULL;
        }
    }
    else {
        info("cx_sip: 没有 message 实例, 收消息不可用\n");
    }

    if (g.cfg.local_port && g.cfg.local_port != 5060) {
        /* listen_init() 已经按 local_port 绑过了, 这里只是留个日志 */
        info("cx_sip: 本地端口用配置值 %u\n", g.cfg.local_port);
    }

    return 0;
}

/* 按初始化进度回滚, 半初始化的全局状态留着会让下次 init 崩 */
static void core_teardown(void)
{
    /* 先摘消息回调: 它挂在 libbaresip 内部的 message 实例上,
     * 我们只是借用, 不 mem_deref (实例归 baresip 自己管) */
    if (g.smsg) {
        message_unlisten(g.smsg, on_sip_message);
        g.smsg = NULL;
    }

    if (s_stage >= 3) {
        ua_stop_all(true);
        /* 必须先摘掉自己的监听器: ua_close() 会把 sip 栈一起释放,
         * 顺序反了监听器会挂在已释放的 lsnrl 上 */
        g.reg_lsnr = mem_deref(g.reg_lsnr);
        g.trace_lsnr = mem_deref(g.trace_lsnr);
        ua_close();
    }
    if (s_stage >= 2) {
        /* 内建 vidisp / vidsrc 挂的是 baresip 的全局列表,
         * 要在 baresip_close 之前摘掉, 否则列表被释放后指针还在 */
        cx_vidisp_unregister();
        cx_mpp_unregister();
        bevent_unregister(bevent_handler);
        baresip_close();
    }
    if (s_stage >= 1) {
        conf_close();
        libre_close();
    }
    s_stage = 0;

    g.ua = NULL;
    g.call = NULL;
    g.registered = false;
    g.loop_running = false;
}

int cx_sip_run(void)
{
    if (!g.inited)
        return CX_SIP_ERR_STATE;
    if (g.thread_started)
        return CX_SIP_ERR_STATE;      /* 已经有内部线程在跑 */

    /* re_thread_init() 已经在 cx_sip_init() 里做过 (run_in_caller 模式),
     * 这里再用一次 re_thread_init 会新建一个 re 实例, fd 又对不上 */
    if (!g.re_inited) {
        re_thread_init();
        g.re_inited = true;
    }

    if (!g.mq) {
        if (mqueue_alloc(&g.mq, posted_run, NULL))
            g.mq = NULL;
    }

    g.loop_running = true;
    re_main(NULL);
    g.loop_running = false;
    g.mq = mem_deref(g.mq);

    return CX_SIP_OK;
}

void cx_sip_cancel(void)
{
    if (!g.inited)
        return;

    /* 已经在循环线程上就直接 cancel, 否则投递过去 */
    if (in_loop_thread()) {
        re_cancel();
        return;
    }
    if (g.loop_running)
        (void)post(do_cancel, NULL);
}

int cx_sip_close(void)
{
    int i;

    if (!g.inited)
        return CX_SIP_OK;

    /* 在事件回调里调 close 会自己 join 自己, 直接拒绝。
     * 不能用 re_thread_check(): 初始化阶段还没起循环线程时它同样返回 0,
     * 于是"init 失败 -> 回滚 close"会被误判成在回调里, 反而把真实错误盖掉。 */
    if (g.thread_started && thrd_equal(thrd_current(), g.thread)) {
        set_err("不要在事件回调里调用 cx_sip_close(), 请回到自己的线程再调");
        return CX_SIP_ERR_STATE;
    }

    /* 心跳线程会往 mqueue 投递, 必须先停掉再拆 mqueue/事件循环 */
    (void)cx_sip_heartbeat_stop();

    if (g.thread_started) {
        /* 线程模式下 baresip 的收尾在 loop_thread 里做 (必须和初始化同线程),
         * 这里只负责叫停 + join */
        if (g.loop_running) {
            (void)post(do_hangup, NULL);
            cx_sip_cancel();

            /* 避免 cancel 投递失败后 join 卡死 */
            for (i = 0; i < 2000 && g.loop_running; i++)
                usleep(1000);
        }
        thrd_join(g.thread, NULL);
        g.thread_started = false;
    }
    else {
        /* run_in_caller 模式, 或者初始化失败没起线程: 就地收尾 */
        if (g.loop_running) {
            (void)post(do_hangup, NULL);
            cx_sip_cancel();
            for (i = 0; i < 2000 && g.loop_running; i++)
                usleep(1000);
        }

        core_teardown();

        if (g.re_inited) {
            re_thread_close();
            g.re_inited = false;
        }
    }

    /* 只清运行态, 保留 last_error, 失败后还能取到原因 */
    g.cb = NULL;
    g.cb_user = NULL;
    g.hb_extra = NULL;             /* 应用层的回调指针不能留到下一次 init */
    g.hb_user = NULL;
    g.ua = NULL;
    g.call = NULL;
    g.reg_lsnr = NULL;
    g.inited = false;
    g.registered = false;
    g.loop_running = false;
    g.thread_started = false;

    return CX_SIP_OK;
}

int cx_sip_register(void)
{
    if (!g.inited) return CX_SIP_ERR_STATE;
    return post(do_register, NULL);
}

int cx_sip_unregister(void)
{
    if (!g.inited) return CX_SIP_ERR_STATE;
    return post(do_unregister, NULL);
}

int cx_sip_call(const char *uri)
{
    struct call_req *r;
    int err;

    if (!g.inited) return CX_SIP_ERR_STATE;
    if (!uri || !*uri) return CX_SIP_ERR_PARAM;
    if (g.call) return CX_SIP_ERR_BUSY;

    /* re 4.x: mem_alloc(size, destroy_h) 直接返回指针 (老版本才是 void** 出参) */
    r = mem_alloc(sizeof(*r), NULL);
    if (!r) return CX_SIP_ERR_MEM;

    memset(r, 0, sizeof(*r));
    str_ncpy(r->uri, uri, sizeof(r->uri));

    err = post(do_call, r);
    if (err) {
        mem_deref(r);
        return err;
    }
    return CX_SIP_OK;
}

int cx_sip_answer(void)
{
    if (!g.inited) return CX_SIP_ERR_STATE;
    if (!g.call) return CX_SIP_ERR_NOCALL;
    return post(do_answer, NULL);
}

int cx_sip_hangup(void)
{
    if (!g.inited) return CX_SIP_ERR_STATE;
    if (!g.call) return CX_SIP_ERR_NOCALL;
    return post(do_hangup, NULL);
}

int cx_sip_dial_default(void)
{
    if (!g.inited)
        return CX_SIP_ERR_STATE;

    if (!g.dial_uri[0]) {
        set_err("未配置默认被叫 (cfg.dial_uri); 请用 cx_sip_call() 显式指定 URI");
        return CX_SIP_ERR_PARAM;
    }

    /* 走服务器时必须先注册: 否则 INVITE 会被 403/404 拒, 现场就是"按键没反应" */
    if (g.cfg.dial_need_reg && !g.registered) {
        set_err("尚未注册成功 (%s), 稍后再按", g.server);
        return CX_SIP_ERR_NOREG;
    }

    return cx_sip_call(g.dial_uri);
}

int cx_sip_toggle_call(void)
{
    if (!g.inited)
        return CX_SIP_ERR_STATE;

    /* 只在"空闲要拨号"这一支检查前置条件; 通话中按一下就是挂断, 与注册无关 */
    if (!g.call) {
        if (!g.dial_uri[0]) {
            set_err("未配置默认被叫 (cfg.dial_uri); 请用 cx_sip_call() 显式指定 URI");
            return CX_SIP_ERR_PARAM;
        }
        if (g.cfg.dial_need_reg && !g.registered) {
            set_err("尚未注册成功 (%s), 稍后再按", g.server);
            return CX_SIP_ERR_NOREG;
        }
    }

    return post(do_toggle, NULL);
}

int cx_sip_set_msg_cb(cx_sip_msg_cb cb, void *user)
{
    if (!g.inited)
        return CX_SIP_ERR_STATE;

    g.msg_cb = cb;
    g.msg_user = user;
    return CX_SIP_OK;
}

int cx_sip_message_send_ctype(const char *uri, const char *text,
                              const char *ctype)
{
    struct msg_req *r;
    const char *dst;
    int err;

    if (!g.inited)
        return CX_SIP_ERR_STATE;
    if (!text || !*text)
        return CX_SIP_ERR_PARAM;

    /* 不传收件人就用按键那个默认号码: 板端通常只有一个联系人 */
    dst = (uri && *uri) ? uri : g.dial_uri;
    if (!*dst) {
        set_err("没有收件人: 传 uri, 或配置 cfg.dial_uri 当默认联系人");
        return CX_SIP_ERR_PARAM;
    }

    r = malloc(sizeof(*r));
    if (!r)
        return CX_SIP_ERR_MEM;

    str_ncpy(r->uri, dst, sizeof(r->uri));
    str_ncpy(r->ctype, ctype ? ctype : "", sizeof(r->ctype));
    r->text = strdup(text);
    if (!r->text) {
        free(r);
        return CX_SIP_ERR_MEM;
    }

    err = post(do_message, r);
    if (err) {
        free(r->text);
        free(r);
    }
    return err;
}

int cx_sip_message_send(const char *uri, const char *text)
{
    return cx_sip_message_send_ctype(uri, text, NULL);
}

int cx_sip_is_registered(void)
{
    return g.registered ? 1 : 0;
}

int cx_sip_in_call(void)
{
    return g.call ? 1 : 0;
}

const char *cx_sip_last_error(void)
{
    return g.last_error;
}

const char *cx_sip_video_disp(void)
{
    return g.vdisp;
}

int cx_sip_video_push(const void *nal_annexb, size_t len, int is_key, uint32_t pts_ms)
{
    (void)nal_annexb; (void)len; (void)is_key; (void)pts_ms;
    /* 板端的取流由 "mpp" 视频源自己做 (VI->VENC->RTP), 应用侧不需要推帧。
     * 这条接口留给"应用自己取流"的场景, 目前不实现, 免得两套通路抢编码器。 */
    set_err("视频由视频源模块自行采集; 板端用 video_src=\"mpp\"");
    return CX_SIP_ERR_UNSUP;
}

void cx_sip_request_idr(void)
{
    /* 对端丢包/发 PLI 时调; 没有 MPP 支持的构建里是空实现 */
    cx_mpp_request_idr();
}
