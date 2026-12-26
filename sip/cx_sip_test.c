/**
 * @file    cx_sip_test.c
 * @brief   cx_sip 命令行联调工具: 注册 / 呼出 / 接听 / 挂断, 音视频一体.
 *
 * 典型用法:
 *   被叫端 (等手机呼进来):
 *       ./build/cx_sip_test -s 192.168.1.100:5060 -u cx -p secret --video --listen
 *
 *   主叫端 (主动呼手机):
 *       ./build/cx_sip_test -s 192.168.1.100:5060 -u cx -p secret --video \
 *                           --call sip:alice@192.168.1.50:5060
 *
 * 交互命令 (运行时输入, 回车执行):
 *       a        接听来电
 *       h        挂断
 *       c <uri>  呼出, 例: c sip:alice@192.168.1.50:5060
 *       k        按键呼叫: 空闲=拨 -P 的号码, 来电=接听, 通话中=挂断
 *       msg <文本> 给 -P 的号码发一条 SIP MESSAGE (即时消息, 不建通话)
 *       + / -    喇叭音量 +2% / -2% (约 2.5dB) (现场"音量+/-"按键就调这两个接口)
 *       v        打印当前喇叭/麦克风音量
 *       v <0-100> 设置喇叭音量百分比
 *       m <0-100> 设置麦克风音量百分比
 *       s        打印当前状态
 *       q        退出
 *
 * 板端按键怎么接:
 *   1) 同进程: 按键线程里直接 cx_sip_toggle_call() (或 cx_sip_dial_default());
 *   2) 不同进程 (按键守护 / shell / GPIO 脚本):
 *          kill -USR1 $(pidof cx_sip_test)
 *      效果与 k 命令完全相同, 不需要标准输入, 也不需要 libc 之外的东西。
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <signal.h>
#include <time.h>
#include <unistd.h>

#include "cx_sip.h"
#include "cx_sip_mpp.h"
#include "cx_sip_vneg.h"

static volatile sig_atomic_t g_stop = 0;
static volatile sig_atomic_t g_key  = 0;   /* SIGUSR1: 相当于按了一下"呼叫/挂断"键 */

/* -T: 注册成功那一刻发一条消息, 只发一次.
 * 板子上 stdin 是 /dev/null, 没有键盘可用, 这是"发消息"方向唯一的验证入口。 */
static const char *g_boot_msg = NULL;

static void on_signal(int sig)
{
    (void)sig;
    g_stop = 1;
}

static void on_key_signal(int sig)
{
    (void)sig;
    g_key = 1;
}

/* 故意不用 signal(): glibc 的 signal() 默认带 SA_RESTART, 被中断的 read()
 * 会自动重启, 于是 Ctrl-C 之后 fgets 还卡在那里 —— 表现就是"按了 Ctrl-C 没反应"。
 * 这里去掉 SA_RESTART, 让 fgets 返回 NULL, 主循环才能退出并正常关闭 baresip。 */
static void install_signal(void)
{
    struct sigaction sa;

    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = on_signal;
    sigemptyset(&sa.sa_mask);
    sa.sa_flags = 0;
    sigaction(SIGINT, &sa, NULL);
    sigaction(SIGTERM, &sa, NULL);

    /* SIGUSR1 = 板端"呼叫/挂断"键. 按键进程只要 kill -USR1 <pid>,
     * 不用共享标准输入, 也不用跟本进程集成.
     * 同样不要 SA_RESTART: 让阻塞中的 fgets() 返回 NULL, 主循环才能
     * 立刻看到 g_key; 否则要等用户敲一下回车才响应, 手感就是"按键没反应". */
    sa.sa_handler = on_key_signal;
    sigaction(SIGUSR1, &sa, NULL);
}

/* 按键三态动作: 空闲呼 -P 的号码 / 来电接听 / 通话中挂断 */
static void key_action(void)
{
    int err = cx_sip_toggle_call();

    if (err == CX_SIP_OK)
        printf("[按键] 已受理\n");
    else
        printf("[按键] 未执行 (%d): %s\n", err, cx_sip_last_error());

    fflush(stdout);
}

static const char *ev_name(cx_sip_event_t ev)
{
    switch (ev) {
    case CX_SIP_EV_REGISTERING:   return "REGISTERING";
    case CX_SIP_EV_REGISTERED:    return "REGISTERED";
    case CX_SIP_EV_REGISTER_FAIL: return "REGISTER_FAIL";
    case CX_SIP_EV_UNREGISTERED:  return "UNREGISTERED";
    case CX_SIP_EV_INCOMING:      return "INCOMING";
    case CX_SIP_EV_RINGING:       return "RINGING";
    case CX_SIP_EV_ESTABLISHED:   return "ESTABLISHED";
    case CX_SIP_EV_CLOSED:        return "CLOSED";
    case CX_SIP_EV_ERROR:         return "ERROR";
    case CX_SIP_EV_SHUTDOWN:      return "SHUTDOWN";
    case CX_SIP_EV_MESSAGE:       return "MESSAGE";
    case CX_SIP_EV_VIDEO_NEGO:    return "VIDEO_NEGO";
    default:                      return "?";
    }
}

/* 收到 SIP MESSAGE (手机发来的短消息) */
static void on_msg(const char *from, const char *ctype, const char *body, void *user)
{
    (void)ctype;
    (void)user;

    printf("\n[消息] %s: %s\n> ",
           (from && *from) ? from : "?",
           (body && *body) ? body : "");
    fflush(stdout);
}

/* 心跳报文的附加字段: 直接把视频链路状态塞进去, 对端就知道"设备活着、
 * 摄像头在出图、大概多少码率", 不用另外开一条通道问。
 * 运行在心跳线程上, 只读快照, 不要在这里做重活。 */
static int hb_extra(char *buf, size_t len, void *user)
{
    unsigned frames = 0, kbps = 0;
    double fps = 0;

    (void)user;
    cx_mpp_stats(&frames, &fps, &kbps);

    {
        cx_vneg_t t;
        char src[64] = "";

        /* 带上"本次通话协商出来的参数", 和对端设置的值一对就能看出协商有没有生效;
         * frames/fps/kbps 是实测值, 两者不一致说明编码器没吃进去。 */
        if (cx_vneg_get_target(&t, src, sizeof(src)) == 0) {
            return snprintf(buf, len,
                    ",\"video\":%d,\"frames\":%u,\"fps\":%.1f,\"kbps\":%u,"
                    "\"vset\":\"%ux%u@%.0f/%u\"",
                    cx_mpp_is_active() ? 1 : 0, frames, fps, kbps,
                    t.w, t.h, t.fps, t.kbps);
        }
    }

    return snprintf(buf, len,
                    ",\"video\":%d,\"frames\":%u,\"fps\":%.1f,\"kbps\":%u",
                    cx_mpp_is_active() ? 1 : 0, frames, fps, kbps);
}

static void on_event(cx_sip_event_t ev, const char *detail, void *user)
{
    (void)user;

    printf("\n[事件] %-14s %s\n> ", ev_name(ev), detail ? detail : "");
    fflush(stdout);

    if (ev == CX_SIP_EV_INCOMING) {
        printf("(来电, 输入 a 接听)\n> ");
        fflush(stdout);
    }
    if (ev == CX_SIP_EV_SHUTDOWN)
        g_stop = 1;

    /* 注册一成功就把 -T 那条消息发出去 (板端没有键盘, 用它验证发送方向) */
    if (ev == CX_SIP_EV_REGISTERED && g_boot_msg) {
        const char *txt = g_boot_msg;
        int e;

        g_boot_msg = NULL;

        e = cx_sip_message_send(NULL, txt);
        if (e != CX_SIP_OK)
            printf("(启动消息发送失败 %d: %s)\n> ", e, cx_sip_last_error());
        else
            printf("(启动消息已提交: %s)\n> ", txt);
        fflush(stdout);
    }
}

static void usage(const char *prog)
{
    printf(
        "用法: %s -s <server[:port]> -u <user> [-p <pass>] [选项]\n"
        "\n"
        "必填:\n"
        "  -s   SIP 服务器/对端地址, 如 192.168.1.100:5060\n"
        "  -u   用户名 (也是 AOR 的 user 部分)\n"
        "\n"
        "选项:\n"
        "  -p   密码; 点对点不收认证时可省\n"
        "  -t   传输: udp(默认) / tcp\n"
        "  -d   音频采集设备, 如 hw:0,0 (默认 default)\n"
        "  -o   音频播放设备 (默认 default)\n"
        "  -v   开启视频 (默认关闭)\n"
        "  -g   视频分辨率, 如 640x480 / 1280x720 (默认 640x480)\n"
        "  -f   视频帧率 (默认 25)\n"
        "  -b   视频码率 kbps (默认 800)\n"
        "  -D   视频显示后端: x11(默认) / cxdump(帧存成 BMP) / 空字符串=不显示\n"
        "  -F   cxdump 的存帧目录 (默认 /tmp/cx_sip_frames)\n"
        "  -X   视频采集源: v4l2(默认) / mpp(板端全志 VI+VENC 硬编)\n"
        "  -Y   视频源参数; mpp 的格式是 <vipp>[,<宽x高>[,<fps>[,<kbps>]]]\n"
        "       例: 0,1280x720,15,800   (vipp0, sensor 出 720p, 编 15fps/800kbps)\n"
        "  -c   启动后立即呼出到该 URI\n"
        "  -l   只接听 (不主动呼出)\n"
        "  -A   来电自动接听\n"
        "  -r   视频只收不发 (PC 没摄像头时用)\n"
        "  -S   视频只发不收 (板端安全帽用)\n"
        "  -N   关闭 catchall (默认开启, 接受任意来电)\n"
        "  -R   不对 REGISTER 应答 (默认会答 200 OK, 让手机软电话能\"登录成功\")\n"
        "  -Q   关闭 SIP 原始报文打印 (默认开, 排错时很有用)\n"
        "  -m   baresip 模块目录 (默认用编译时路径)\n"
        "  -L   本地 SIP 监听端口 (默认 5060; 注册到远端服务器时用)\n"
        "  -V   启动时把喇叭音量设成 pct (0-100, 默认不动硬件)\n"
        "  -P   按键要拨的默认号码, 例 sip:1004@203.0.113.10:6050\n"
        "       配了它就能用 k 命令 / kill -USR1 一键呼叫(=空闲时拨号,\n"
        "       来电时接听, 通话中挂断); 有 -p 时未注册成功不拨号\n"
        "  -T   注册成功后发一条 SIP MESSAGE 给 -P 的号码 (板端没键盘, 用它验证)\n"
        "  -H   心跳间隔秒数, 例 30 = 每 30 秒给 -P 的号码发一条 JSON 状态报文\n"
        "       (0 或不写 = 不发; 环境变量 CX_HB_SEC 可覆盖, CX_HB_URI 可改目标)\n"
        "  -h   显示本帮助\n"
        "\n"
        "示例:\n"
        "  %s -s 192.168.1.100:5060 -u cx -p secret -v -l\n"
        "  %s -s 192.168.1.100:5060 -u cx -p secret -v -c sip:alice@192.168.1.50:5060\n",
        prog, prog, prog);
}

int main(int argc, char *argv[])
{
    cx_sip_cfg_t cfg;
    const char *server = NULL, *user = NULL, *pass = NULL;
    const char *callto = NULL;
    const char *dial = NULL;           /* -P: 按键呼叫的默认号码 */
    const char *disp = "x11";
    const char *disp_dev = NULL;
    const char *vsrc = "v4l2";
    const char *vsrc_dev = NULL;
    const char *asrc = NULL, *aplay = NULL, *modpath = NULL;
    unsigned w = 0, h = 0, kbps = 0;
    double fps = 0;
    int video = 0, auto_answer = 0, catchall = 1, serve_reg = 1, trace = 1;
    int vdir = CX_SIP_VDIR_SENDRECV;
    int spk_vol = -1;                  /* -1 = 不改硬件音量 */
    int hb_sec = 0;                    /* -H: 心跳间隔秒, 0 = 不发 */
    int opt, err;
    char line[256];

    /* 板上是 ./run.sh > /tmp/sip.log, stdout 进文件后变成全缓冲 (4KB),
     * 采集线程刚打的那几行会一直压在缓冲区里, 现场看到的就是"日志停住不动",
     * 一旦进程被看门狗带崩, 缓冲里的现场也就跟着丢了。调试期关掉缓冲。*/
    setvbuf(stdout, NULL, _IONBF, 0);
    setvbuf(stderr, NULL, _IONBF, 0);

    memset(&cfg, 0, sizeof(cfg));

    while ((opt = getopt(argc, argv, "s:u:p:t:d:o:vg:f:b:D:F:X:Y:c:lANm:L:rSRQhV:P:T:H:")) != -1) {
        switch (opt) {
        case 's': server = optarg; break;
        case 'u': user = optarg; break;
        case 'p': pass = optarg; break;
        case 't': cfg.transport = optarg; break;
        case 'd': asrc = optarg; break;
        case 'o': aplay = optarg; break;
        case 'v': video = 1; break;
        case 'g':
            if (sscanf(optarg, "%ux%u", &w, &h) != 2) {
                fprintf(stderr, "分辨率格式应为 640x480\n");
                return 2;
            }
            break;
        case 'f': fps = atof(optarg); break;
        case 'b': kbps = (unsigned)atoi(optarg); break;
        case 'D': disp = optarg; break;
        case 'F': disp_dev = optarg; break;
        case 'X': vsrc = optarg; break;
        case 'Y': vsrc_dev = optarg; break;
        case 'c': callto = optarg; break;
        case 'l': break;                       /* 只接听: 不主动呼出, 行为已是默认 */
        case 'A': auto_answer = 1; break;
        case 'r': vdir = CX_SIP_VDIR_RECVONLY; break;
        case 'S': vdir = CX_SIP_VDIR_SENDONLY; break;
        case 'R': serve_reg = 0; break;
        case 'Q': trace = 0; break;
        case 'N': catchall = 0; break;
        case 'm': modpath = optarg; break;
        case 'L': cfg.local_port = (unsigned)atoi(optarg); break;
        case 'V': spk_vol = atoi(optarg); break;
        case 'P': dial = optarg; break;
        case 'T': g_boot_msg = optarg; break;
        case 'H': hb_sec = atoi(optarg); break;
        case 'h':
        default:
            usage(argv[0]);
            return (opt == 'h') ? 0 : 2;
        }
    }

    if (!server || !user) {
        usage(argv[0]);
        return 2;
    }

    cfg.server = server;
    cfg.user = user;
    cfg.pass = pass;
    cfg.audio_src_dev = asrc;
    cfg.audio_play_dev = aplay;
    cfg.video = video;
    cfg.video_w = w;
    cfg.video_h = h;
    cfg.video_fps = fps;
    cfg.video_kbps = kbps;
    cfg.video_src = vsrc;
    cfg.video_src_dev = vsrc_dev;
    cfg.video_disp = disp;
    cfg.video_disp_dev = disp_dev;
    cfg.video_dir = vdir;
    cfg.module_path = modpath;
    cfg.catchall = catchall;
    cfg.auto_answer = auto_answer;
    cfg.serve_register = serve_reg;
    cfg.trace_sip = trace;
    cfg.aec = 1;

    /* 按键呼叫: 有密码说明是走 SIP 服务器注册, 没 REGISTERED 就拨会被 403/404
     * 拒掉, 提前拦住比"按了没反应"好排查; 点对点直呼(无密码)不等注册,
     * 否则本机冒充注册服务器那种用法永远拨不出去。 */
    cfg.dial_uri = dial;
    cfg.dial_need_reg = (pass && *pass) ? 1 : 0;

    /* 心跳: 目标默认就是 -P 那个号码 (库里会回退到 dial_uri);
     * 现场想改间隔不用重编: CX_HB_SEC=20 ./run.sh */
    cfg.hb_sec = hb_sec;
    cfg.hb_uri = dial;

    install_signal();

    err = cx_sip_init(&cfg, on_event, NULL);
    if (err != CX_SIP_OK) {
        fprintf(stderr, "初始化失败 (%d): %s\n", err, cx_sip_last_error());
        return 1;
    }

    cx_sip_set_msg_cb(on_msg, NULL);   /* 收 SIP MESSAGE */
    /* 心跳的附加字段 (视频帧数/码率) 必须在 init 之后再挂:
     * init 里已经按 cfg.hb_sec 起了心跳线程, 挂上后下一轮就带上 */
    cx_sip_set_hb_extra(hb_extra, NULL);

    printf("=== cx_sip %s ===\n", CX_SIP_VERSION);
    printf("账号: sip:%s@%s\n", user, server);    printf("视频: %s (%s)\n",
           video ? "开" : "关",
           vdir == CX_SIP_VDIR_SENDONLY ? "只发不收" :
           vdir == CX_SIP_VDIR_RECVONLY ? "只收不发" : "双向");
    if (video)
        printf("采集: %s%s%s\n", vsrc,
               vsrc_dev ? " " : "", vsrc_dev ? vsrc_dev : "");
    if (video)
        printf("显示: %s%s%s\n",
               cx_sip_video_disp()[0] ? cx_sip_video_disp() : "不显示",
               disp_dev ? " -> " : "", disp_dev ? disp_dev : "");
    if (video) {
        /* 协商是默认开的: 对端 SDP 要什么给什么, 但不出这个范围。
         * 想看"写死参数"的老行为: 环境变量 CX_VID_FIXED=1。 */
        cx_vneg_t mn, mx;
        const char *fixed = getenv("CX_VID_FIXED");
        int off = (fixed && *fixed && atoi(fixed) != 0);

        cx_vneg_range(&mn, &mx);
        printf("协商: %s\n", off ? "关 (CX_VID_FIXED, 用上面写死的参数)"
                                  : "开 (按对端 SDP 的分辨率/帧率/码率)");
        if (!off)
            printf("范围: %ux%u..%ux%u, %.0f..%.0ffps, %u..%ukbps\n",
                   mn.w, mn.h, mx.w, mx.h, mn.fps, mx.fps, mn.kbps, mx.kbps);
    }
    if (hb_sec > 0)
        printf("心跳: 每 %d 秒 -> %s (JSON, 注册成功后开始)\n",
               hb_sec, dial ? dial : "(未配置目标)");
    /* 音量走 ALSA mixer, 跟 SIP 状态无关: 待机/通话中都能调, 也不经过事件循环。
     * 现场"音量+/-"按键将来直接调 cx_sip_spk_vol_bump() 即可。 */
    if (spk_vol >= 0) {
        err = cx_sip_spk_vol_set_percent(spk_vol);
        if (err != CX_SIP_OK)
            fprintf(stderr, "设置喇叭音量失败 (%d)\n", err);
    }
    {
        int sv = cx_sip_spk_vol_percent();

        if (sv >= 0)
            printf("音量: 喇叭 %d%%  麦克风 %d%%\n",
                   sv, cx_sip_mic_vol_percent());
        else
            printf("音量: 读不到 mixer (功能未启用或控件名不同)\n");
    }

    printf("提示: k=按键呼叫/接听/挂断 msg <文本>=发消息 a=接听 h=挂断 "
           "c <uri>=呼出 +/-=音量 v=看音量 s=状态 q=退出\n");
    if (dial)
        printf("按键目标: %s (k 命令或 kill -USR1 %d)\n", dial, (int)getpid());

    cx_sip_register();

    if (callto) {
        /* 注册是异步的, 但点对点直呼不依赖注册结果, 直接发起即可 */
        printf("呼出: %s\n", callto);
        err = cx_sip_call(callto);
        if (err != CX_SIP_OK)
            fprintf(stderr, "呼出请求失败 (%d): %s\n", err, cx_sip_last_error());
    }

    printf("> ");
    fflush(stdout);

    while (!g_stop) {
        char *p;
        static const struct timespec tick = { 0, 200000000 };  /* 200ms: 无人值守轮询间隔 */

        /* SIGUSR1 (板端按键) 随时可能来, 优先处理.
         * 注意这一定要放在 fgets 之前: 信号处理函数只置标志, 真正的
         * cx_sip_toggle_call() 必须回到主循环里调 —— 在信号上下文里
         * 动 malloc/锁 是未定义行为。 */
        if (g_key) {
            g_key = 0;
            key_action();
        }

        if (!fgets(line, sizeof(line), stdin)) {
            if (g_stop) break;
            if (g_key) continue;              /* 被 SIGUSR1 打断, 不是 EOF */
            if (feof(stdin)) {
                /* 板子上常见 stdin 是 `tail -f /dev/null |` 或 /dev/null:
                 * 读到 EOF 不等于要退出, 转成"没人敲键盘"的无人值守模式,
                 * 只等信号 —— 这是板端唯一的按键入口 (kill -USR1 <pid>)。
                 * 以前这里直接退循环 -> 程序起来就自己关了。 */
                printf("\n[stdin 已关闭] 转入无人值守; 按键信号 kill -USR1 %d\n",
                       (int)getpid());
                fflush(stdout);
                while (!g_stop) {
                    if (g_key) {
                        g_key = 0;
                        key_action();
                    }
                    /* 不能用 pause(): 它只被信号唤醒, 一旦漏掉标志就会一直睡着 */
                    nanosleep(&tick, NULL);
                }
                break;
            }
            clearerr(stdin);                  /* EINTR: 清掉错误接着读 */
            continue;
        }

        p = strtok(line, " \t\r\n");

        if (!p) {
            printf("> ");
            fflush(stdout);
            continue;
        }

        if (!strcmp(p, "q") || !strcmp(p, "quit")) {
            break;
        }
        else if (!strcmp(p, "a") || !strcmp(p, "answer")) {
            err = cx_sip_answer();
            if (err != CX_SIP_OK)
                printf("接听失败 (%d): %s\n", err, cx_sip_last_error());
        }
        else if (!strcmp(p, "h") || !strcmp(p, "hangup")) {
            err = cx_sip_hangup();
            if (err != CX_SIP_OK)
                printf("挂断失败 (%d): %s\n", err, cx_sip_last_error());
        }
        else if (!strcmp(p, "c") || !strcmp(p, "call")) {
            char *uri = strtok(NULL, " \t\r\n");
            if (!uri) {
                printf("用法: c sip:alice@192.168.1.50:5060\n");
            }
            else {
                err = cx_sip_call(uri);
                if (err != CX_SIP_OK)
                    printf("呼出失败 (%d): %s\n", err, cx_sip_last_error());
            }
        }
        else if (!strcmp(p, "k") || !strcmp(p, "key")) {
            key_action();
        }
        else if (!strcmp(p, "msg") || !strcmp(p, "t")) {
            /* 正文里允许空格: 第一个 token 之后整行都算正文 */
            char *txt = strtok(NULL, "\r\n");

            if (!txt) {
                printf("用法: msg <文本>   (收件人 = -P 指定的号码)\n");
            }
            else {
                err = cx_sip_message_send(NULL, txt);
                if (err != CX_SIP_OK)
                    printf("发送失败 (%d): %s\n", err, cx_sip_last_error());
                else
                    printf("已提交: %s\n", txt);
            }
        }
        else if (!strcmp(p, "+") || !strcmp(p, "up")) {
            int nv = cx_sip_spk_vol_bump(+2);

            if (nv < 0)
                printf("调音量失败 (%d): 没有 mixer 可用?\n", nv);
            else
                printf("喇叭音量: %d%%\n", nv);
        }
        else if (!strcmp(p, "-") || !strcmp(p, "down")) {
            int nv = cx_sip_spk_vol_bump(-2);

            if (nv < 0)
                printf("调音量失败 (%d): 没有 mixer 可用?\n", nv);
            else
                printf("喇叭音量: %d%%\n", nv);
        }
        else if (!strcmp(p, "v") || !strcmp(p, "vol")) {
            char *arg = strtok(NULL, " \t\r\n");

            if (!arg) {
                printf("喇叭: %d%%   麦克风: %d%%\n",
                       cx_sip_spk_vol_percent(), cx_sip_mic_vol_percent());
            }
            else {
                int nv = cx_sip_spk_vol_set_percent(atoi(arg));

                if (nv < 0)
                    printf("设置喇叭音量失败 (%d)\n", nv);
                else
                    printf("喇叭音量: %d%%\n", cx_sip_spk_vol_percent());
            }
        }
        else if (!strcmp(p, "m") || !strcmp(p, "mic")) {
            char *arg = strtok(NULL, " \t\r\n");

            if (!arg) {
                printf("用法: m <0-100>\n");
            }
            else {
                int nv = cx_sip_mic_vol_set_percent(atoi(arg));

                if (nv < 0)
                    printf("设置麦克风音量失败 (%d)\n", nv);
                else
                    printf("麦克风音量: %d%%\n", cx_sip_mic_vol_percent());
            }
        }
        else if (!strcmp(p, "s") || !strcmp(p, "status")) {
            printf("注册: %s   通话中: %s\n",
                   cx_sip_is_registered() ? "是" : "否",
                   cx_sip_in_call() ? "是" : "否");
            if (cx_sip_last_error()[0])
                printf("最近错误: %s\n", cx_sip_last_error());
        }
        else if (!strcmp(p, "?") || !strcmp(p, "help")) {
            printf("k=按键(空闲拨号/来电接听/通话挂断) msg <文本>=发消息 "
                   "a=接听 h=挂断 c <uri>=呼出 +=音量大 -=音量小 "
                   "v=看音量 v <n>=设喇叭 m <n>=设麦克风 s=状态 q=退出\n");
        }
        else {
            printf("未知命令: %s (输入 ? 看帮助)\n", p);
        }

        printf("> ");
        fflush(stdout);
    }

    printf("\n正在退出...\n");
    cx_sip_vol_close();
    err = cx_sip_close();
    if (err != CX_SIP_OK)
        fprintf(stderr, "关闭异常 (%d): %s\n", err, cx_sip_last_error());

    printf("已退出\n");
    return 0;
}
