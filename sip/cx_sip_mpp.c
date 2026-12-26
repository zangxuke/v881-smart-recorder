/**
 * @file    cx_sip_mpp.c
 * @brief   全志 MPP (VI + VENC) 取流 -> baresip RTP 的桥.
 *
 * 为什么不在板子上用 baresip 自带的 v4l2 + avcodec:
 *   1. 板子的摄像头不是标准 V4L2 采集节点, 要 ISP 参与, 必须走 MPP 的
 *      AW_MPI_VI_xxx 才能出图;
 *   2. V881 是 RISC-V + 512MB, 软件编 H.264 跑不动 640x480@15;
 *   3. 硬件编码出来的就是 H.264 裸流, 再解再编纯属浪费。
 *
 * 所以这里做两件事:
 *   A. 注册一个 baresip 视频源 "mpp": MPP 起 VI+VENC, 把每一帧
 *      Annex-B 码流通过 vidsrc 的 packet 通路交给 baresip;
 *   B. 注册一个 "H264" vidcodec: 不编码, 只把拿到的 NALU 用 libre 的
 *      h264_packetize() 打成 RTP (FU-A), 走原有的 RTP/SRTP 发送链路。
 *
 * 这样 SIP 信令、RTP、抖动缓冲、NAT 打洞全部还是 baresip 那一套,
 * 只有"画面从哪来"这一环换成了板子的硬编码器。
 *
 * 与 sample_virvi2venc 的对应关系:
 *   createViChn()   -> mpp_open() 里 VI 部分
 *   createVencChn() -> mpp_open() 里 VENC 部分
 *   prepare()       -> AW_MPI_SYS_Bind(VI, VENC)
 *   start()         -> EnableVirChn + StartRecvPic
 *   GetEncoderFrameThread() -> mpp_thread(), 区别是这里不写文件, 直接送 RTP
 *   stop()          -> mpp_close()
 */

#include <string.h>
#include <stdlib.h>
#include <unistd.h>
#include <errno.h>
#include <stdio.h>
#include <stdarg.h>
#include <time.h>

#include <re.h>            /* 已包含 re_h264.h (h264_packetize) */
#include <rem.h>           /* struct vidsz 等定义在 rem_vid.h, baresip.h 里只有前向声明 */
#include <baresip.h>

#include "cx_sip_mpp.h"
#include "cx_sip_vneg.h"

#ifdef CX_WITH_MPP

/* 累计发送统计 (跨通话累计, 不清零)。
 * 心跳报文要周期性上报"视频到底有没有在出", 光靠日志没法按需取数,
 * 所以在这里留一份只读快照, 供 cx_mpp_stats() 查询。 */
static volatile unsigned          g_tx_frames;
static volatile unsigned long long g_tx_bytes;
static struct timespec            g_tx_t0;
static volatile int               g_tx_began;

/* 全志 MPP: 只用公开头文件, 不依赖 sample 目录里的 private 头,
 * 这样升级 SDK 时不容易被内部结构变化打断。
 *
 * assert.h 必须放在这里先引入: libcedarc 的 UserKernelAdapter.h 里写了
 *   #define ASSERT(cond) assert(cond)
 * 但它自己没 include <assert.h>, GCC 14 把隐式函数声明当 error, 会直接编不过。 */
#include <assert.h>
#include <mm_common.h>
#include <mm_comm_vi.h>
#include <mm_comm_venc.h>
#include <mpi_sys.h>
#include <mpi_vi.h>
#include <mpi_venc.h>
#include <mpi_isp.h>
#include <mpi_videoformat_conversion.h>

/* ------------------------------------------------------------------ */
/* H.264 level 必须跟着编码尺寸走                                       */
/* ------------------------------------------------------------------ */
/* 不能写死 3.1: level 3.1 的 MaxFS 只有 3600 宏块 (1280x720 正好卡满),
 * 1080p 是 8160 宏块, 必须 level 4.0 (MaxFS 8192)。
 * 超 level 的流, 严格按 MaxFS 校验的解码器 (部分安卓机、一些 MCU) 会直接
 * 拒解, 现象就是"有声音没图像"。SPS 里的 level_idc 和 SDP 里的
 * profile-level-id 必须同时改 —— 两边对不上同样会被拒。
 * 以前视频写死 640x480 所以 3.1 够用, 协商加上去之后 1080p 就成了真风险。 */
static H264_LEVEL_E h264_level_for(unsigned w, unsigned h)
{
    unsigned long mb = ((unsigned long)(w + 15) / 16) *
                       ((unsigned long)(h + 15) / 16);

    return mb > 3600UL ? H264_LEVEL_4 : H264_LEVEL_31;
}

/* 给 a=fmtp 用的 profile-level-id: 0x42 Baseline + 0xe0 约束 + level_idc。
 * H264_LEVEL_E 的枚举值本身就是 level_idc 的十进制 (31 -> 0x1f, 40 -> 0x28)。 */
static const char *h264_plid_for(unsigned w, unsigned h)
{
    return h264_level_for(w, h) == H264_LEVEL_4 ? "42e028" : "42e01f";
}

/*
 * Allwinner 的 liblog.a 里 log_printf 的实现会牵进 glog_helper.cpp (C++ glog 包装),
 * 一头连到 google::LogMessage 和 libstdc++ —— 板上是 musl + 无 C++ 运行时, 不能走这条路。
 * 这个函数只被 venc_common / ISP 用来打调试日志, 自己实现一份直接写 stderr 即可,
 * 于是 liblog.a 可以完全不链接 (见 Makefile 里的说明)。
 *
 * 原型取自 platform/allwinner/common/libbase/libglogCWrapper/include/log.h:
 *     log_printf(__FILE__, __func__, __LINE__, level, fmt, ##arg);
 * 注意是 6 个参数 —— 早期版本误写成 (fmt, ...), 结果是 MPP 每条日志都把
 * __FILE__ 当格式串打出来(满屏 "videoIn/videoInputHw.cisp_dev.c..."),
 * 真正的报错文字全被当成可变参数丢掉, 排错时完全看不见。
 */
void log_printf(const char *file, const char *func, int line, int level,
                const char *fmt, ...)
{
    va_list ap;

    (void)level;
    if (!fmt)
        return;

    fprintf(stderr, "[mpp] %s:%d %s: ", file ? file : "-", line,
            func ? func : "-");
    va_start(ap, fmt);
    vfprintf(stderr, fmt, ap);
    va_end(ap);
    fputc('\n', stderr);
}

/* 通道号是本模块的"资源编号", 链路 B(本地录像) 接入时不能和这里撞:
 *   VI  : 共用 MPP_VI_CHN 这一路虚通道即可 (一个 vipp 可以绑多个 VENC)
 *   VENC: 链路 A 用 0, 录像用 1, 见 docs/04-板端出流.md 的"互斥"一节
 * 现在只有链路 A, 所以两个都是 0。 */
#define MPP_VI_CHN      0
#define MPP_ISP_DEV     0
#define MPP_VENC_CHN    0
#define NAL_MAX_PACKS   8          /* 一次 GetStream 最多取几个切片 */
#define FRAME_MAX_BYTES (2 * 1024 * 1024)

/* ------------------------------------------------------------------ */
/* 取流会话                                                            */
/* ------------------------------------------------------------------ */
struct vidsrc_st {
    /* --- baresip 侧 --- */
    thrd_t            thrd;
    RE_ATOMIC bool    run;
    vidsrc_packet_h  *packeth;
    void             *arg;
    struct vidsz      size;        /* 协商出来的目标分辨率 */
    double            fps;
    unsigned          kbps;

    /* --- MPP 参数 (来自 "-X mpp" 的 dev 字符串) --- */
    int               vi_dev;
    unsigned          src_w;       /* sensor 出图分辨率 */
    unsigned          src_h;
    /* 采集帧率必须落在 sensor/ISP 有 iq 配置的那个档位上, 不能随便填:
     * gc8613 在这块板子上只带 1920x1080@60 / 3840x2160@15 两套 isp 配置,
     * 填 15 会退化成 4K 模式 (sensor 跑 3072x1728), 再让 scaler 缩回 1080p,
     * 多一级缩放且 isp 配置不对, 实测会把系统带进 watchdog 复位。
     * 所以采集用 60, 真正的发送帧率由 VENC 的 mDstFrmRate 降到 fps。*/
    unsigned          vi_fps;

    /* --- MPP 会话状态 --- */
    bool              ve_created;
    bool              vi_created;
    bool              vipp_created;
    bool              mpp_inited;
    bool              cam_held;     /* 是否持有了摄像头归属 */

    /* --- 码流缓冲 --- */
    uint8_t          *acc;         /* 正在攒的一帧 */
    size_t            len;
    size_t            cap;
    uint8_t          *hdr;         /* 缓存的 SPS+PPS+SEI */
    size_t            hdr_len;
    bool              key;         /* 本帧是不是 IDR */
    unsigned          nframe;
    uint64_t          t0;          /* 第一帧的时刻, 用来算实测帧率 */
    uint64_t          bytes;       /* 累计送出字节, 用来算平均帧大小 */
    unsigned          sps_try;     /* GetH264SpsPpsInfo 已尝试次数 */
};

static struct vidsrc_st *g_src;    /* 供 request_idr 用, 单例 */

/* ------------------------------------------------------------------ */
/* 全局资源: MPP 初始化 + 摄像头归属                                    */
/* ------------------------------------------------------------------ */
/* 板子上只有一颗摄像头, 而"实时通话"(链路 A) 和"本地录像"(链路 B) 都要用它。
 * 产品已定: 两条链路互斥, 同一时刻只有一条在跑。
 *
 * 这里的两个静态量就是这句话的落点:
 *   s_sys_ref   MPP 全局初始化的引用计数 —— 谁都不能再裸调 AW_MPI_SYS_Exit(),
 *               否则链路 B 未来在 SYS 还被别人用着的时候会把整个 MPP 关掉;
 *   s_cam_owner 摄像头归属 —— 链路 B 起来时先 cx_cam_acquire(CX_CAM_USER_REC),
 *               链路 A 的 vidsrc alloc 拿不到就返回 EBUSY, 表现为"本次通话只有
 *               音频"而不是两边同时抢 VI 把驱动搞挂。
 *
 * 本阶段只实现链路 A, 但这两个钩子现在就摆好, 免得将来回炉重写。
 */
static mtx_t s_lock;
static bool  s_lock_ready;
static int   s_sys_ref;                  /* 0 = MPP 未初始化 */
static int   s_cam_owner = CX_CAM_FREE;

static void res_lock_init(void)
{
    if (!s_lock_ready) {
        mtx_init(&s_lock, mtx_plain);
        s_lock_ready = true;
    }
}

static int mpp_sys_get(void)
{
    int err = 0;

    res_lock_init();
    mtx_lock(&s_lock);
    if (s_sys_ref == 0) {
        MPP_SYS_CONF_S conf;
        ERRORTYPE ret;

        /* 必须在 Init 之前把对齐宽度和临时目录交代清楚。
         * 不调 SetConf 时内部结构是全 0 (nAlignWidth=0), SYS_Init 会直接失败,
         * 而且失败点很早, 看起来就像"MPP 打不开"。厂商 sample 同样是先 SetConf。*/
        memset(&conf, 0, sizeof(conf));
        conf.nAlignWidth = 32;
        snprintf(conf.mkfcTmpDir, sizeof(conf.mkfcTmpDir), "%s", "/tmp");
        ret = AW_MPI_SYS_SetConf(&conf);
        if (ret != SUCCESS)
            warning("cxmpp: SYS_SetConf 返回 0x%x (继续尝试 Init)\n", ret);

        ret = AW_MPI_SYS_Init();
        if (ret != SUCCESS) {
            warning("cxmpp: AW_MPI_SYS_Init 失败 (0x%x)\n", ret);
            err = EIO;
        }
        else {
            s_sys_ref = 1;
        }
    }
    else {
        s_sys_ref++;
    }
    mtx_unlock(&s_lock);

    return err;
}

static void mpp_sys_put(void)
{
    bool last = false;

    res_lock_init();
    mtx_lock(&s_lock);
    if (s_sys_ref > 0 && --s_sys_ref == 0)
        last = true;
    mtx_unlock(&s_lock);

    if (last)
        AW_MPI_SYS_Exit();
}

static const char *cam_user_name(int user)
{
    switch (user) {
    case CX_CAM_USER_SIP: return "实时通话";
    case CX_CAM_USER_REC: return "本地录像";
    default:              return "?";
    }
}

int cx_cam_acquire(int user)
{
    int err = 0;

    res_lock_init();
    mtx_lock(&s_lock);
    if (s_cam_owner == CX_CAM_FREE || s_cam_owner == user)
        s_cam_owner = user;
    else
        err = EBUSY;
    mtx_unlock(&s_lock);

    if (err)
        warning("cxmpp: 摄像头正被%s占用, %s 拿不到\n",
                cam_user_name(s_cam_owner), cam_user_name(user));

    return err;
}

void cx_cam_release(int user)
{
    res_lock_init();
    mtx_lock(&s_lock);
    if (s_cam_owner == user)
        s_cam_owner = CX_CAM_FREE;
    mtx_unlock(&s_lock);
}

int cx_cam_owner(void)
{
    int owner;

    res_lock_init();
    mtx_lock(&s_lock);
    owner = s_cam_owner;
    mtx_unlock(&s_lock);

    return owner;
}

/* ------------------------------------------------------------------ */
/* 小工具                                                              */
/* ------------------------------------------------------------------ */
/* re 的 mem_realloc(NULL, n) 是返回 NULL 的 (它要求指针来自 mem_alloc),
 * 所以第一次分配必须走 mem_alloc。 */
static void *x_realloc(void *p, size_t n)
{
    return p ? mem_realloc(p, n) : mem_alloc(n, NULL);
}

static int buf_reserve(struct vidsrc_st *st, size_t need)
{
    size_t cap;
    void *p;

    if (st->cap >= need)
        return 0;

    cap = st->cap ? st->cap : 128 * 1024;
    while (cap < need)
        cap *= 2;

    p = x_realloc(st->acc, cap);
    if (!p)
        return ENOMEM;

    st->acc = p;
    st->cap = cap;
    return 0;
}

/* 从 from 开始找下一个 Annex-B 起始码, 返回起始码位置; 找不到返回 len */
static size_t next_startcode(const uint8_t *b, size_t len, size_t from)
{
    size_t i;

    for (i = from; i + 3 <= len; i++) {
        if (b[i] == 0 && b[i + 1] == 0 && b[i + 2] == 1)
            return i;
    }
    return len;
}

/* 整帧里第一个 slice NAL 的偏移; 它前面的 SPS/PPS/SEI 就是"参数集" */
static size_t first_slice_offset(const uint8_t *b, size_t len)
{
    size_t sc = 0;

    while (sc < len) {
        size_t pos = next_startcode(b, len, sc);
        size_t pay;
        int type;

        if (pos + 3 >= len)
            break;

        pay  = pos + 3;
        type = b[pay] & 0x1f;

        /* 1 = 非 IDR 切片, 5 = IDR 切片 */
        if (type == 1 || type == 5)
            return pos;

        sc = pay;
    }
    return len;
}

/* 把 SPS/PPS/SEI 缓存下来: 有些版本 MPP 只在第一帧带参数集,
 * 后面补发的 IDR 不带, 手机就会黑屏到下一次关键帧。 */
static void cache_param_sets(struct vidsrc_st *st)
{
    size_t off = first_slice_offset(st->acc, st->len);
    uint8_t *p;
    size_t sc = 0;
    bool has_ps = false;

    if (off == 0 || off >= st->len)
        return;

    /* 只有 off 前面确实存在 SPS(7)/PPS(8) 时才算"参数集", 否则不许动 hdr。
     *
     * 这个校验是必须的: MPP 出帧的起始码长度不固定, 首帧是 00 00 00 01,
     * first_slice_offset() 会返回 1, 于是这 1 个字节的 0x00 被当成参数集
     * 缓存下来, 把 fetch_param_sets() 从 VENC 取到的 29 字节真 SPS/PPS
     * 完整覆盖掉。表现是 hdr_len=1, IDR 前只多插一个 0x00(把 4 字节起始码
     * 变成 5 字节), 肉眼完全看不出异常, 但对端永远拿不到参数集 —— 黑屏。 */
    while (sc < off) {
        size_t pos = next_startcode(st->acc, off, sc);
        int type;

        if (pos + 3 >= off)
            break;

        type = st->acc[pos + 3] & 0x1f;
        if (type == 7 || type == 8) {
            has_ps = true;
            break;
        }
        sc = pos + 3;
    }
    if (!has_ps)
        return;

    if (st->hdr_len == off && st->hdr && !memcmp(st->hdr, st->acc, off))
        return;

    p = x_realloc(st->hdr, off);
    if (!p)
        return;

    memcpy(p, st->acc, off);
    st->hdr     = p;
    st->hdr_len = off;
}

static bool has_startcode_prefix(const uint8_t *b, size_t len)
{
    if (len >= 4 && b[0] == 0 && b[1] == 0 && b[2] == 0 && b[3] == 1)
        return true;
    if (len >= 3 && b[0] == 0 && b[1] == 0 && b[2] == 1)
        return true;
    return false;
}

/* 把参数集整段 hex 打出来。
 *
 * 目的: SPS 尾部可能带 VUI, 里面才有
 *   video_full_range_flag (色彩范围 0=limited 16-235 / 1=full 0-255)
 *   colour_primaries / transfer_characteristics / matrix_coefficients
 * 只有 8 字节根本看不出这些, 而"整体发灰发闷、像蒙了层纱"正是
 * 范围或矩阵不对的典型表现。一次通话只打一次, 开销可以忽略。 */
static void log_hex_dump(const char *tag, const uint8_t *b, size_t n)
{
    static const char hx[] = "0123456789abcdef";
    char   line[3 * 32 + 1];
    size_t i, o = 0;

    for (i = 0; i < n; i++) {
        line[o++] = hx[(b[i] >> 4) & 0x0f];
        line[o++] = hx[b[i] & 0x0f];
        line[o++] = ' ';
        if (o >= 3 * 32 || i + 1 == n) {
            line[o] = 0;
            info("cxmpp: %s %s\n", tag, line);
            o = 0;
        }
    }
}

/* 直接从 VENC 要 SPS/PPS 填进参数集缓存。
 *
 * 这是个坑: 上面 cache_param_sets() 是从码流里抠参数集, 但实测这颗 MPP 的
 * VENC **一个参数集都不往码流里放** —— 板上日志是
 *     NAL[sps=0 pps=0 idr=1]   首帧 IDR 都只有 0x65
 * 于是 hdr_len 永远是 0, deliver() 里"IDR 前补参数集"那一段永远不执行。
 *
 * 而 SDP 也只有 a=fmtp:125 packetization-mode=1;profile-level-id=42e01f,
 * **没有 sprop-parameter-sets**。两条路都断, 手机的 H264 解码器拿不到
 * SPS(分辨率/profile/level)/PPS, 永远无法初始化 —— 现象就是
 * "有声音、有流量、就是黑屏"。 */
static void fetch_param_sets(struct vidsrc_st *st)
{
    VencHeaderData hd;
    uint8_t       *p;
    size_t         pre = 0;
    size_t         total;
    ERRORTYPE      ret;

    if (st->hdr_len)
        return;

    memset(&hd, 0, sizeof(hd));
    ret = AW_MPI_VENC_GetH264SpsPpsInfo(MPP_VENC_CHN, &hd);

    if (ret != SUCCESS || !hd.pBuffer || hd.nLength < 4) {
        /* 这个接口失败时不会自己报错, 静默返回一个空结构, 所以必须自己打。
         * 前几次全打, 之后每 150 次打一条, 免得刷屏。 */
        if (st->sps_try < 3 || (st->sps_try % 150) == 0)
            warning("cxmpp: GetH264SpsPpsInfo 无数据 ret=0x%x buf=%p len=%u (第 %u 次)\n",
                    (unsigned)ret, (void *)hd.pBuffer, hd.nLength, st->sps_try + 1);
        st->sps_try++;
        return;                         /* 下一帧再试 */
    }
    st->sps_try++;

    /* 有的版本返回裸 NAL, 自己补起始码 */
    if (!has_startcode_prefix(hd.pBuffer, hd.nLength))
        pre = 4;

    total = pre + hd.nLength;
    p = x_realloc(st->hdr, total);
    if (!p)
        return;

    if (pre) {
        p[0] = 0; p[1] = 0; p[2] = 0; p[3] = 1;
    }
    memcpy(p + pre, hd.pBuffer, hd.nLength);

    st->hdr     = p;
    st->hdr_len = total;

    info("cxmpp: 从 VENC 取到 SPS/PPS %zu 字节%s\n",
         st->hdr_len, pre ? " (已补起始码)" : "");
    log_hex_dump("SPS/PPS", st->hdr, st->hdr_len);

    /* SPS 紧跟起始码: 67 <profile_idc> <约束标志> <level_idc> ...
     * SDP 里声明的 profile-level-id 由编码尺寸算出, 编出来的实际 level_idc
     * 必须和它对得上, 否则严格的手机解码器会直接拒解。 */
    {
        /* 起始码不一定是 4 字节: 编码器直接给的话 (pre==0) 头部就是
         * 00 00 00 01, 这时候按 pre 往后跳会停在 0x00 上, 判断永远不成立,
         * 自检等于没跑。这里显式扫掉前导 0 和 0x01 再说。 */
        size_t off = 0;
        const uint8_t *s;

        while (off + 1 < st->hdr_len && st->hdr[off] == 0x00)
            off++;
        if (off < st->hdr_len && st->hdr[off] == 0x01)
            off++;
        s = st->hdr + off;

        if (st->hdr_len >= off + 4 && (s[0] & 0x1f) == 7) {
            static const char *pf[] = {"-", "Baseline", "Main", "Extended", "High"};
            unsigned pidc = s[1];
            unsigned lidc = s[3];
            unsigned want = (unsigned)h264_level_for(st->size.w, st->size.h);
            const char *pn  = pidc == 66 ? pf[1] : pidc == 77 ? pf[2] :
                              pidc == 88 ? pf[3] : pidc == 100 ? pf[4] : "?";
            info("cxmpp: SPS profile_idc=%u(%s) level_idc=%u (%.1f), "
                 "SDP 声明 profile-level-id=%s(level_idc=%u), 编码 %ux%u\n",
                 pidc, pn, lidc, (double)lidc / 10.0,
                 h264_plid_for(st->size.w, st->size.h), want,
                 st->size.w, st->size.h);
            if (lidc != want)
                warning("cxmpp: SPS level_idc(%u) 与 SDP 声明(%u) 不一致, "
                        "严格解码器可能拒解\n", lidc, want);
        }
    }
}

static bool __attribute__((unused))
starts_with_param_set(const uint8_t *b, size_t len)
{
    size_t pos = next_startcode(b, len, 0);
    int type;

    if (pos + 3 >= len)
        return false;

    type = b[pos + 3] & 0x1f;
    return type == 7 || type == 8;
}

/* ------------------------------------------------------------------ */
/* 交给 baresip                                                        */
/* ------------------------------------------------------------------ */
static void deliver(struct vidsrc_st *st, uint64_t pts_us)
{
    struct vidpacket pkt;

    if (!st->packeth || st->len == 0)
        return;

    /* MPP 的 VENC 不会自动往码流里放参数集, 得主动要一次。
     * 不限定 key 帧: CreateChn 之后编码器可能还没把 SPS/PPS 生成出来,
     * 早先那版只在 key 帧试 (GOP 30 帧 = 2 秒一次), 很容易一直取不到。 */
    if (!st->hdr_len)
        fetch_param_sets(st);

    /* 每帧都把 SPS/PPS 拼在最前面, 不再挑 key 帧、也不再判断"是不是已经
     * 以参数集开头" —— 那两个条件任何一个判错, 结果都是静默不插, 现场只
     * 表现为黑屏, 极难定位。代价是 29 字节/帧, 就算 60fps 也只有 1.7KB/s,
     * 换来的是"任何一帧都能自解码", 对端任何时候开始接收都能出图。 */
    if (st->hdr_len) {
        if (!buf_reserve(st, st->hdr_len + st->len)) {
            memmove(st->acc + st->hdr_len, st->acc, st->len);
            memcpy(st->acc, st->hdr, st->hdr_len);
            st->len += st->hdr_len;
        }
    }

    /* 前 3 帧把真实状态打出来: hdr_len 是不是 0、key 有没有置上、
     * 插完以后首字节是不是 0x00(起始码)。这一条能一次定位整条链路。 */
    if (st->nframe < 3) {
        info("cxmpp: 送帧#%u key=%d hdr_len=%zu 总长=%zu 首8字节 "
             "%02x %02x %02x %02x %02x %02x %02x %02x\n",
             st->nframe + 1, (int)st->key, st->hdr_len, st->len,
             st->acc[0], st->acc[1], st->acc[2], st->acc[3],
             st->acc[4], st->acc[5], st->acc[6], st->acc[7]);
    }

    memset(&pkt, 0, sizeof(pkt));
    pkt.buf       = st->acc;
    pkt.size      = st->len;
    pkt.timestamp = pts_us;         /* baresip 的 VIDEO_TIMEBASE 就是微秒 */
    pkt.keyframe  = st->key;

    st->packeth(&pkt, st->arg);

    st->nframe++;
    st->bytes += st->len;
    if (st->nframe == 1)
        st->t0 = tmr_jiffies_usec();

    if (!g_tx_began) {
        clock_gettime(CLOCK_MONOTONIC, &g_tx_t0);
        g_tx_began = 1;
    }
    g_tx_frames++;
    g_tx_bytes += st->len;

    if (st->nframe == 1 || (st->nframe % 150) == 0) {
        double sec = (double)(tmr_jiffies_usec() - st->t0) / 1000000.0;
        /* 实测帧率/码率: 参数里写的是"期望值", 只有这里打出来的才是真的。
         * 之前 mDstFrmRate 写 15、实际 15fps 是巧合对上, 中间改到 60 也没人
         * 发现, 就是因为没有这行。 */
        info("cxmpp: 已送出 %u 帧, 本帧 %zu 字节, %s, 实测 %.1f fps, "
             "平均 %.1f KB/帧, %d kbps\n",
             st->nframe, st->len, st->key ? "IDR" : "P",
             sec > 0.5 ? (double)(st->nframe - 1) / sec : 0.0,
             (double)st->bytes / st->nframe / 1024.0,
             sec > 0.5 ? (int)(st->bytes * 8.0 / sec / 1000.0) : 0);
    }

    st->len = 0;
}

/* ------------------------------------------------------------------ */
/* ISP 画质调参                                                        */
/* ------------------------------------------------------------------ */

/* 参数从 /mnt/UDISK/cxsip/isp.conf 读, 一行一个 key=value, 没写的项不动。
 *
 * 做成文件而不是命令行参数的原因: 改完只要重启程序就生效, 不用重新编译,
 * 也不用每次拨号前重新推一遍二进制。调画质本来就是个反复试的过程,
 * "改一个数->重编->推送->拨号"的循环太长了。 */
static char *read_conf(const char *path)
{
    FILE  *f = fopen(path, "rb");
    char  *b;
    size_t n;

    if (!f)
        return NULL;

    b = x_realloc(NULL, 4097);
    if (!b) {
        fclose(f);
        return NULL;
    }

    n = fread(b, 1, 4096, f);
    b[n] = 0;
    fclose(f);
    return b;
}

/* 在 key=value 文本里找 key; 返回 -1 表示"这一项没配, 不要覆盖" */
static int conf_int(const char *buf, const char *key)
{
    const char *p = buf;
    size_t      kl = strlen(key);

    while (p && *p) {
        while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n')
            p++;
        if (!strncmp(p, key, kl) && p[kl] == '=')
            return (int)strtol(p + kl + 1, NULL, 0);
        p = strchr(p, '\n');
        if (p)
            p++;
    }
    return -1;
}

struct isp_param {
    const char *key;
    int         lo, hi;
    AW_S32    (*set)(ISP_DEV, int);
};

/* 这几个接口都是 "传一个整数" 的形式, 值域写在注释里(见 mpi_isp.h):
 *   NR(2D 空域降噪)      [0,100]   太高会把色度平均掉 -> 发灰、掉饱和
 *   3DNR(时域降噪)       [0,100]   太高会在运动时拖影 -> "糊"
 *   锐化                 [1,4095]
 *   对比度               [0,512]   256 是中性
 *   饱和度               [0,768]   256 是中性
 *   亮度                 [0,512]   256 是中性, 但一般交给 AE, 别乱动
 *   工频闪烁             [0关,1=50Hz,2=60Hz,3自动]  国内电网是 50Hz */
static void isp_tune(void)
{
    static const struct isp_param tbl[] = {
        { "nr",         0,   100, AW_MPI_ISP_SetNRAttr     },
        { "nr3d",       0,   100, AW_MPI_ISP_Set3NRAttr    },
        { "sharp",      1,  4095, AW_MPI_ISP_SetSharpness  },
        { "contrast",   0,   512, AW_MPI_ISP_SetContrast   },
        { "saturation", 0,   768, AW_MPI_ISP_SetSaturation },
        { "brightness", 0,   512, AW_MPI_ISP_SetBrightness },
        { "flicker",    0,     3, AW_MPI_ISP_SetFlicker    },
        { "pltmwdr",    0,   255, AW_MPI_ISP_SetPltmWDR    },
    };
    char  *cfg;
    int    i, nr = -1, nr3d = -1, bri = -1, con = -1, sat = -1, shp = -1;
    int    lv, ct = 0, pltm = -1, wdr = -1;
    AW_U32 gain = 0;

    /* 先读基线。没有这一组数, 调完既说不清动了什么, 也没法跟改前对比。 */
    AW_MPI_ISP_GetNRAttr(MPP_ISP_DEV, &nr);
    AW_MPI_ISP_Get3NRAttr(MPP_ISP_DEV, &nr3d);
    AW_MPI_ISP_GetBrightness(MPP_ISP_DEV, &bri);
    AW_MPI_ISP_GetContrast(MPP_ISP_DEV, &con);
    AW_MPI_ISP_GetSaturation(MPP_ISP_DEV, &sat);
    AW_MPI_ISP_GetSharpness(MPP_ISP_DEV, &shp);
    AW_MPI_ISP_GetPltmStren(MPP_ISP_DEV, &pltm);
    AW_MPI_ISP_GetPltmWDR(MPP_ISP_DEV, &wdr);
    lv = AW_MPI_ISP_GetEnvLV(MPP_ISP_DEV);
    AW_MPI_ISP_GetEvTotalGain(MPP_ISP_DEV, &gain);
    AW_MPI_ISP_AWB_GetCurColorT(MPP_ISP_DEV, &ct);

    info("cxmpp: ISP 基线 NR=%d 3DNR=%d 亮度=%d 对比=%d 饱和=%d 锐化=%d "
         "PLTM强度=%d WDR=%d 环境LV=%d 总增益=%u 色温=%dK\n",
         nr, nr3d, bri, con, sat, shp, pltm, wdr, lv, gain, ct);

    cfg = read_conf("/mnt/UDISK/cxsip/isp.conf");
    if (!cfg) {
        info("cxmpp: 没有 isp.conf, ISP 参数保持原值\n");
        return;
    }

    for (i = 0; i < (int)(sizeof(tbl) / sizeof(tbl[0])); i++) {
        AW_S32 r;
        int    v = conf_int(cfg, tbl[i].key);

        if (v < 0)
            continue;                    /* 没配这一项 */
        if (v < tbl[i].lo || v > tbl[i].hi) {
            warning("cxmpp: isp.conf %s=%d 超出 [%d,%d], 忽略\n",
                    tbl[i].key, v, tbl[i].lo, tbl[i].hi);
            continue;
        }
        r = tbl[i].set(MPP_ISP_DEV, v);
        if (r != 0)
            warning("cxmpp: isp.conf %s=%d 设置失败(返回 0x%x)\n",
                    tbl[i].key, v, (unsigned)r);
    }
    mem_deref(cfg);

    /* 回读一遍。回读值和预期不一致 = ISP 没接受, 或者被 ctx 覆盖了。 */
    nr = nr3d = bri = con = sat = shp = -1;
    AW_MPI_ISP_GetNRAttr(MPP_ISP_DEV, &nr);
    AW_MPI_ISP_Get3NRAttr(MPP_ISP_DEV, &nr3d);
    AW_MPI_ISP_GetBrightness(MPP_ISP_DEV, &bri);
    AW_MPI_ISP_GetContrast(MPP_ISP_DEV, &con);
    AW_MPI_ISP_GetSaturation(MPP_ISP_DEV, &sat);
    AW_MPI_ISP_GetSharpness(MPP_ISP_DEV, &shp);

    info("cxmpp: ISP 生效后 NR=%d 3DNR=%d 亮度=%d 对比=%d 饱和=%d 锐化=%d\n",
         nr, nr3d, bri, con, sat, shp);
}

/* ------------------------------------------------------------------ */
/* MPP 打开 / 关闭                                                     */
/* ------------------------------------------------------------------ */
static int mpp_open(struct vidsrc_st *st)
{
    VI_ATTR_S attr;
    ViVirChnAttrS vir_chn;
    VENC_CHN_ATTR_S ve;
    MPP_CHN_S vi_chn, ve_chn;
    ERRORTYPE ret;

    if (mpp_sys_get()) {
        warning("cxmpp: MPP 系统初始化失败, 本次通话只有音频\n");
        return EIO;
    }
    st->mpp_inited = true;

    /* ---------------- VI: 采集 ---------------- */
    ret = AW_MPI_VI_CreateVipp(st->vi_dev);
    if (ret != SUCCESS) {
        warning("cxmpp: VI_CreateVipp(%d) 失败 (0x%x)\n", st->vi_dev, ret);
        return EIO;
    }
    st->vipp_created = true;
    info("cxmpp: [1/8] VI_CreateVipp(%d) ok\n", st->vi_dev);

    memset(&attr, 0, sizeof(attr));
    attr.type                  = V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE;
    attr.memtype               = V4L2_MEMORY_MMAP;
    attr.format.pixelformat    = map_PIXEL_FORMAT_E_to_V4L2_PIX_FMT(
                                     MM_PIXEL_FORMAT_YUV_SEMIPLANAR_420);
    attr.format.field          = V4L2_FIELD_NONE;
    attr.format.colorspace     = V4L2_COLORSPACE_REC709;
    attr.format.width          = st->src_w;
    attr.format.height         = st->src_h;
    attr.nbufs                 = 5;
    attr.nplanes               = 2;
    attr.wdr_mode              = 0;
    attr.fps                   = st->vi_fps > 0 ? st->vi_fps : 60;
    attr.drop_frame_num        = 0;

    ret = AW_MPI_VI_SetVippAttr(st->vi_dev, &attr);
    if (ret != SUCCESS) {
        /* 有些 sensor 只认自己的原生帧率, 15fps 会被拒; 退回 30fps 再试一次,
         * 真正的发送帧率由 VENC 的 mDstFrmRate 控制, 这里退让不影响码率目标。*/
        unsigned want = attr.fps;
        warning("cxmpp: VI_SetVippAttr(%ux%u@%ufps) 失败 (0x%x), 改用 30fps 重试\n",
                st->src_w, st->src_h, want, ret);
        attr.fps = 30;
        st->vi_fps = 30;
        ret = AW_MPI_VI_SetVippAttr(st->vi_dev, &attr);
        if (ret != SUCCESS) {
            warning("cxmpp: VI_SetVippAttr(%ux%u@30fps) 仍失败 (0x%x)\n",
                    st->src_w, st->src_h, ret);
            return EIO;
        }
    }

    ret = AW_MPI_ISP_Run(MPP_ISP_DEV);
    if (ret != SUCCESS)
        warning("cxmpp: ISP_Run 返回 0x%x (若后续无图, 先查 sensor/isp 配置)\n", ret);
    else
        info("cxmpp: [2/8] ISP_Run ok, 采集 %ux%u@%ufps vipp%d\n",
             st->src_w, st->src_h, attr.fps, st->vi_dev);

    /* ISP 起来之后问一下 sensor 当前模式的真实分辨率。
     * 直通通道(vipp 0~3)不接受比它小的采集分辨率, 一旦小了 EnableVipp 会
     * 回 0xa0108003 = ERR_VI_INVALID_PARA, 而日志里只会看到"打不开"。
     * 这里提前对齐: 采集按 sensor 原生来, 缩到 720p 的事交给 VENC。
     *
     * AW_MPI_ISP_GetSensorInfo 要 struct sensor_config (libisp 的私有头),
     * 我们只关心前两个 int, 用一个足够大的缓冲接住再强转, 避免把整套
     * libisp 私有头牵进来。*/
    {
        struct { int width, height; int pad[126]; } scfg;

        memset(&scfg, 0, sizeof(scfg));
        if (AW_MPI_ISP_GetSensorInfo(MPP_ISP_DEV,
                                     (struct sensor_config *)&scfg) == SUCCESS
                && scfg.width > 0 && scfg.height > 0) {
            info("cxmpp: sensor 原生 %dx%d, 采集请求 %ux%u, vipp%d\n",
                 scfg.width, scfg.height, st->src_w, st->src_h, st->vi_dev);

            if (st->vi_dev < 4
                    && ((unsigned)scfg.width  > st->src_w
                        || (unsigned)scfg.height > st->src_h)) {
                warning("cxmpp: 直通通道不支持缩放, 采集改为 sensor 原生 %dx%d\n",
                        scfg.width, scfg.height);
                st->src_w = (unsigned)scfg.width;
                st->src_h = (unsigned)scfg.height;
                attr.format.width  = st->src_w;
                attr.format.height = st->src_h;
                ret = AW_MPI_VI_SetVippAttr(st->vi_dev, &attr);
                if (ret != SUCCESS) {
                    warning("cxmpp: 按 sensor 原生改 VI 属性失败 (0x%x)\n", ret);
                    return EIO;
                }
            }
        }
        else {
            warning("cxmpp: 取不到 sensor 分辨率 (ISP 没 Run? 或接口不支持)\n");
        }
    }

    memset(&vir_chn, 0, sizeof(vir_chn));
    vir_chn.mbRecvInIdleState = TRUE;
    ret = AW_MPI_VI_CreateVirChn(st->vi_dev, MPP_VI_CHN, &vir_chn);
    if (ret != SUCCESS) {
        warning("cxmpp: VI_CreateVirChn 失败 (0x%x)\n", ret);
        return EIO;
    }
    st->vi_created = true;
    info("cxmpp: [3/8] VI_CreateVirChn(%d,%d) ok\n", st->vi_dev, MPP_VI_CHN);

    ret = AW_MPI_VI_EnableVipp(st->vi_dev);
    if (ret != SUCCESS) {
        warning("cxmpp: VI_EnableVipp 失败 (0x%x)\n", ret);
        return EIO;
    }
    info("cxmpp: [4/8] VI_EnableVipp(%d) ok, 开始采集\n", st->vi_dev);

    /* ---------------- VENC: 硬编 H.264 ---------------- */
    memset(&ve, 0, sizeof(ve));
    ve.VeAttr.Type            = PT_H264;
    ve.VeAttr.MaxKeyInterval  = (int)((st->fps > 0 ? st->fps : 15) * 2);
    ve.VeAttr.SrcPicWidth     = st->src_w;
    ve.VeAttr.SrcPicHeight    = st->src_h;
    ve.VeAttr.Field           = VIDEO_FIELD_FRAME;
    ve.VeAttr.PixelFormat     = MM_PIXEL_FORMAT_YUV_SEMIPLANAR_420;
    ve.VeAttr.mVeRefFrameLbcMode = VENC_REF_FRAME_LBC_MODE_NO_LOSSY;
    ve.VeAttr.AttrH264e.bByFrame   = TRUE;   /* 按帧取, 一次一帧好打 RTP */
    ve.VeAttr.AttrH264e.Profile    = 0;      /* 0 = Baseline, 和 fmtp 里的
                                              * profile-level-id=42e0xx 对齐,
                                              * 也是手机兼容性最好的档 */
    ve.VeAttr.AttrH264e.PicWidth   = st->size.w;
    ve.VeAttr.AttrH264e.PicHeight  = st->size.h;
    ve.VeAttr.AttrH264e.mbPIntraEnable = TRUE;
    /* level 由编码尺寸决定: 720p 及以下 3.1 (SPS level_idc=0x1f),
     * 1080p 用 4.0 (level_idc=0x28), 与 SDP 的 profile-level-id 同步。
     * 不显式设的话编码器会按码率自己挑, 挑到和 SDP 声明不一致的档,
     * 严格的手机解码器同样会拒解 —— 又一条"有声音没图像"的路。 */
    ve.VeAttr.AttrH264e.mLevel     = h264_level_for(st->size.w, st->size.h);

    ve.RcAttr.mRcMode = VENC_RC_MODE_H264CBR;
    ve.RcAttr.mAttrH264Cbr.mBitRate    = st->kbps * 1000;
    /* 输入是 vi_fps 的采集帧, 输出压到 fps: 中间丢帧由 VENC 自己做,
     * 这样既保住 sensor 的 isp 配置档, 又不会按 60fps 吃带宽 */
    ve.RcAttr.mAttrH264Cbr.mSrcFrmRate = st->vi_fps > 0 ? st->vi_fps : 60;
    ve.RcAttr.mAttrH264Cbr.mDstFrmRate = (unsigned)(st->fps > 0 ? st->fps : 15);

    ve.GopAttr.enGopMode = VENC_GOPMODE_NORMALP;
    ve.GopAttr.mGopSize  = (int)((st->fps > 0 ? st->fps : 15) * 2);

    ret = AW_MPI_VENC_CreateChn(MPP_VENC_CHN, &ve);
    if (ret != SUCCESS) {
        warning("cxmpp: VENC_CreateChn 失败 (0x%x)\n", ret);
        return EIO;
    }
    st->ve_created = true;
    info("cxmpp: [5/8] VENC_CreateChn ok, H264 %ux%u -> %ux%u@%dfps %ukbps\n",
         st->src_w, st->src_h, st->size.w, st->size.h,
         (int)(st->fps + 0.5), st->kbps);

    /* SDK 的注释写明 SetH264Vui "Must be called in COMP_StateIdle and before
     * AW_MPI_VENC_GetH264SpsPpsInfo()" —— 也就是说取参数集的预期窗口在
     * StartRecvPic 之前 (此时编码器已按 CreateChn 的参数生成好 SPS/PPS)。
     * 这一步拿不到也没关系, deliver() 里还会每帧重试。 */
    fetch_param_sets(st);

    /* ---------------- 绑定 + 开流 ---------------- */
    vi_chn.mModId = MOD_ID_VIU;
    vi_chn.mDevId = st->vi_dev;
    vi_chn.mChnId = MPP_VI_CHN;

    ve_chn.mModId = MOD_ID_VENC;
    ve_chn.mDevId = 0;
    ve_chn.mChnId = MPP_VENC_CHN;

    ret = AW_MPI_SYS_Bind(&vi_chn, &ve_chn);
    if (ret != SUCCESS) {
        warning("cxmpp: SYS_Bind(VI->VENC) 失败 (0x%x)\n", ret);
        return EIO;
    }
    info("cxmpp: [6/8] SYS_Bind(VI%d.%d -> VENC%d) ok\n",
         st->vi_dev, MPP_VI_CHN, MPP_VENC_CHN);

    ret = AW_MPI_VI_EnableVirChn(st->vi_dev, MPP_VI_CHN);
    if (ret != SUCCESS) {
        warning("cxmpp: VI_EnableVirChn 失败 (0x%x)\n", ret);
        return EIO;
    }
    info("cxmpp: [7/8] VI_EnableVirChn ok\n");

    ret = AW_MPI_VENC_StartRecvPic(MPP_VENC_CHN);
    if (ret != SUCCESS) {
        warning("cxmpp: VENC_StartRecvPic 失败 (0x%x)\n", ret);
        return EIO;
    }
    info("cxmpp: [8/8] VENC_StartRecvPic ok, 等第一帧\n");

    /* ISP 一定在 VI 起来之后才 RUN, 所以调参放在最后一步。 */
    isp_tune();

    info("cxmpp: 取流已启动 vipp%d %ux%u -> H264 %ux%u@%dfps %ukbps\n",
         st->vi_dev, st->src_w, st->src_h,
         st->size.w, st->size.h, (int)(st->fps + 0.5), st->kbps);
    return 0;
}

static void mpp_close(struct vidsrc_st *st)
{
    /* 顺序照 sample_virvi2venc 的 stop(): 先停进帧, 再拆编码, 最后拆 VI/ISP.
     * 反过来做会出现 VENC 还在拿 VI 的 buffer 时 VI 已被销毁. */
    if (st->vi_created)
        AW_MPI_VI_DisableVirChn(st->vi_dev, MPP_VI_CHN);

    if (st->ve_created) {
        AW_MPI_VENC_StopRecvPic(MPP_VENC_CHN);
        AW_MPI_VENC_DestroyChn(MPP_VENC_CHN);
        st->ve_created = false;
    }

    if (st->vi_created) {
        AW_MPI_VI_DestroyVirChn(st->vi_dev, MPP_VI_CHN);
        st->vi_created = false;
    }

    if (st->vipp_created) {
        AW_MPI_VI_DisableVipp(st->vi_dev);
        AW_MPI_ISP_Stop(MPP_ISP_DEV);
        AW_MPI_VI_DestroyVipp(st->vi_dev);
        st->vipp_created = false;
    }

    if (st->mpp_inited) {
        mpp_sys_put();          /* 引用计数减到 0 才真的 SYS_Exit */
        st->mpp_inited = false;
    }
}

/* ------------------------------------------------------------------ */
/* 取流线程                                                            */
/* ------------------------------------------------------------------ */
static int mpp_thread(void *arg)
{
    struct vidsrc_st *st = arg;
    VENC_STREAM_S stream;
    VENC_PACK_S packs[NAL_MAX_PACKS];
    unsigned n = 0;
    unsigned wait = 0;
    unsigned nidr = 0;
    uint64_t last_idr = tmr_jiffies_usec();

    if (mpp_open(st)) {
        warning("cxmpp: 摄像头/编码器打不开, 本次通话只有音频"
                " (查排线/sensor 驱动, 或用 sample_virvi 先验证)\n");
        mpp_close(st);      /* 把已经建了一半的 VI/VENC 收干净 */
        return 1;
    }

    memset(&stream, 0, sizeof(stream));
    memset(packs, 0, sizeof(packs));
    stream.mpPack = packs;

    while (re_atomic_rlx(&st->run)) {
        ERRORTYPE ret;
        unsigned i;
        uint64_t pts = 0;

        /* 每次调用前都要把容量写回去: 驱动会把它改成"实际返回几个包" */
        stream.mPackCount = NAL_MAX_PACKS;

        ret = AW_MPI_VENC_GetStream(MPP_VENC_CHN, &stream, 200);
        if (ret != SUCCESS) {
            /* 200ms 超时本身是常态(出帧慢时会走到这里), 但连续几十次拿不到
             * 就是 VI->VENC 链路没通, 不能静默空转, 否则现场只看到"卡住" */
            if (++wait >= 30) {
                warning("cxmpp: 连续 %u 次取不到编码帧 (ret=0x%x), "
                        "检查 vipp 是否真出图 / 绑定是否生效\n", wait, ret);
                wait = 0;
            }
            continue;               /* 超时: 顺便检查退出标志 */
        }
        wait = 0;

        /* [cx] 周期性请求 IDR —— 这一条是"公网上接通但全程黑屏"的正解。
         *
         * 编码器默认 GOP 极长(实测 21 秒 523 帧里只有第 1 帧是 IDR)。首帧 IDR
         * 是在媒体通道刚建立时发出去的, 那一刻 Asterisk 的转发路径/手机的解码
         * 器都还没就绪, 又是 16KB 的突发, 整包丢掉非常正常。丢了以后后面全是
         * P 帧, 解码器没有参考帧, 就永远黑屏; 而且我们不会再有第二个 IDR。
         *
         * 局域网直连时几乎不丢包, 所以点对点测试一直正常, 一到公网就黑屏。
         * 每 1 秒补一个 IDR, 对端最多 1 秒就能出图。1080p CBR 2.5Mbps 下 IDR
         * 约 16KB, 折合 +130kbps, 可以接受。SPS/PPS 已由 cache_param_sets()
         * 在每帧前补齐, 这里只缺 IDR 本身。
         */
        if (tmr_jiffies_usec() - last_idr >= 1000000ULL) {
            if (AW_MPI_VENC_RequestIDR(MPP_VENC_CHN, 1) == SUCCESS) {
                last_idr = tmr_jiffies_usec();
                if (++nidr % 30 == 0)
                    info("cxmpp: 已补发 %u 个 IDR (每 1s 一个)\n", nidr);
            }
        }

        for (i = 0; i < stream.mPackCount && i < NAL_MAX_PACKS; i++) {
            const VENC_PACK_S *p = &packs[i];
            size_t need;

            if (st->len == 0) {
                st->key = (p->mDataType.enH264EType == H264E_NALU_ISLICE);
                pts     = p->mPTS;
            }

            need = st->len + p->mLen0 + p->mLen1 + p->mLen2;
            if (need > FRAME_MAX_BYTES) {
                warning("cxmpp: 单帧超过 %d 字节, 丢弃\n", FRAME_MAX_BYTES);
                st->len = 0;
                break;
            }
            if (buf_reserve(st, need)) {
                st->len = 0;
                break;
            }

            if (p->mLen0 && p->mpAddr0) {
                memcpy(st->acc + st->len, p->mpAddr0, p->mLen0);
                st->len += p->mLen0;
            }
            if (p->mLen1 && p->mpAddr1) {
                memcpy(st->acc + st->len, p->mpAddr1, p->mLen1);
                st->len += p->mLen1;
            }
            if (p->mLen2 && p->mpAddr2) {
                memcpy(st->acc + st->len, p->mpAddr2, p->mLen2);
                st->len += p->mLen2;
            }

            /* 一帧可能被拆成多个 pack 返回; 编码器积压时, 一次 GetStream
             * 也可能带回**多帧**。只有 mbFrameEnd 才表示"这一帧收全了"。
             * 不按它切, 积压时会把好几帧拼成一个超级帧(实测出现过 418KB),
             * h264_packetize 一口气打几百个 RTP 包给对端, 现场就是画面
             * 一顿一顿、甚至直接把对端的收包缓冲打爆。 */
            if (p->mbFrameEnd && st->len) {
                cache_param_sets(st);
                deliver(st, pts ? pts : tmr_jiffies_usec());
                pts = 0;
            }
        }

        n++;

        /* 保底: 万一这版驱动不置 mbFrameEnd, 攒下的数据也不能丢,
         * 退回"一次 GetStream 就是一帧"的老办法送出去。 */
        if (st->len) {
            cache_param_sets(st);
            deliver(st, pts ? pts : tmr_jiffies_usec());
        }

        AW_MPI_VENC_ReleaseStream(MPP_VENC_CHN, &stream);

        /* GetStream 复用同一个 VENC_STREAM_S, 清掉长度避免下次误判 */
        for (i = 0; i < NAL_MAX_PACKS; i++) {
            packs[i].mLen0 = packs[i].mLen1 = packs[i].mLen2 = 0;
            packs[i].mbFrameEnd = FALSE;
        }
    }

    info("cxmpp: 取流线程退出, 共 %u 帧, %u 次 GetStream\n", st->nframe, n);

    mpp_close(st);
    return 0;
}

/* ------------------------------------------------------------------ */
/* baresip vidsrc 接口                                                 */
/* ------------------------------------------------------------------ */
static void src_destructor(void *arg)
{
    struct vidsrc_st *st = arg;

    if (st->thrd) {
        re_atomic_rlx_set(&st->run, false);
        thrd_join(st->thrd, NULL);   /* 线程自己收 MPP */
        st->thrd = 0;
    }

    if (g_src == st)
        g_src = NULL;

    if (st->cam_held) {
        cx_cam_release(CX_CAM_USER_SIP);
        st->cam_held = false;
    }

    mem_deref(st->acc);
    mem_deref(st->hdr);
}

static int src_alloc(struct vidsrc_st **stp, const struct vidsrc *vs,
                     struct vidsrc_prm *prm, const struct vidsz *size,
                     const char *fmt, const char *dev,
                     vidsrc_frame_h *frameh, vidsrc_packet_h *packeth,
                     vidsrc_error_h *errorh, void *arg)
{
    struct vidsrc_st *st;
    int err;

    (void)vs;
    (void)fmt;
    (void)frameh;      /* 我们只走"已编码包"通路 */
    (void)errorh;

    if (!stp || !size || !packeth)
        return EINVAL;

    st = mem_zalloc(sizeof(*st), src_destructor);
    if (!st)
        return ENOMEM;

    st->packeth = packeth;
    st->arg     = arg;
    st->size    = *size;
    st->fps     = prm ? prm->fps : 15;
    st->kbps    = 800;
    /* 采集帧率默认跟 sensor 的 isp 配置档走 (这块板子是 1080p@60),
     * dev 字符串里的第三段可以覆盖。见 struct 里 vi_fps 的注释。*/
    st->vi_fps  = 60;
    /* vipp 0~3 是 sensor 的"直通"通道, 没有 scaler, 分辨率必须等于 sensor 原生,
     * 否则 EnableVipp 直接回 ERR_VI_INVALID_PARA (0xa0108003)。
     * vipp 4 起才是 ISP 缩放通道 (厂商 sample 的 preview 就用 dev 4),
     * 我们既要 1080p 采集又要 720p 编码, 所以默认走 4。 */
    st->vi_dev  = 4;

    /* 上游没给分辨率时要有个兜底, 否则 VENC 的 PicWidth=0 直接建链失败 */
    if (!st->size.w || !st->size.h) {
        st->size.w = 640;
        st->size.h = 480;
    }

    /* dev 形如 "0" / "0,1280x720" / "0,1280x720,20" / "0,1280x720,20,800"
     * 依次是: vipp 号, sensor 出图分辨率, 采集帧率, 码率(kbps) */
    if (dev && dev[0]) {
        char buf[128];
        char *p, *save = NULL;

        str_ncpy(buf, dev, sizeof(buf));
        p = strtok_r(buf, ",", &save);
        if (p)
            st->vi_dev = atoi(p);
        p = strtok_r(NULL, ",", &save);
        if (p) {
            unsigned w, h;
            if (sscanf(p, "%ux%u", &w, &h) == 2) {
                st->src_w = w;
                st->src_h = h;
            }
        }
        p = strtok_r(NULL, ",", &save);
        if (p && atof(p) > 0)
            st->vi_fps = (unsigned)atof(p);
        p = strtok_r(NULL, ",", &save);
        if (p && atoi(p) > 0)
            st->kbps = (unsigned)atoi(p);
    }

    /* 采集分辨率必须是 sensor 的原生模式: V861 的 vipp 不支持 scaler
     * (内核会打 "vipp0 not support scaler"), 想缩小只能让 VENC 去做
     * (SrcPicWidth/Height = 采集值, PicWidth/Height = 编码值)。
     * 这块板子的 sensor 是 gc8613, 原生 1920x1080, 所以默认按 1080p 采集。*/
    if (!st->src_w || !st->src_h) {
        st->src_w = 1920;
        st->src_h = 1080;
    }

    /* 协商结果优先级最高: 对端 SDP 说要 720p, 这里就按 720p 编码。
     * 上面的 dev 串和启动参数只是"对端什么也没说"时的兜底。
     * 数据由 cx_sip.c 在 REMOTE_SDP 事件里写好, 只在事件循环线程读写。*/
    {
        cx_vneg_t t;
        char src[96];

        if (cx_vneg_get_target(&t, src, sizeof(src)) == 0) {
            if (t.w && t.h) {
                st->size.w = t.w;
                st->size.h = t.h;
            }
            if (t.fps > 0.0)
                st->fps = t.fps;
            if (t.kbps)
                st->kbps = t.kbps;

            /* 编码尺寸不能超过采集尺寸: VENC 只能往下缩, 不能凭空放大。
             * 真遇到 (采集配成 720p 而对端要 1080p) 就降到采集值。*/
            if (st->size.w > st->src_w || st->size.h > st->src_h) {
                warning("cxmpp: 协商要 %ux%u, 但采集只有 %ux%u, 按采集值编码\n",
                        st->size.w, st->size.h, st->src_w, st->src_h);
                st->size.w = st->src_w;
                st->size.h = st->src_h;
            }

            info("cxmpp: 采用协商参数 %ux%u@%dfps %ukbps (来源: %s)\n",
                 st->size.w, st->size.h, (int)(st->fps + 0.5), st->kbps, src);
        }
    }

    /* 摄像头是独占资源: 录像(B)在跑时这里直接失败, baresip 会退化成"只有音频",
     * 而不是两个调用方同时 CreateVipp 把驱动搞挂。 */
    err = cx_cam_acquire(CX_CAM_USER_SIP);
    if (err) {
        warning("cxmpp: 摄像头被占用, 本次通话不带视频\n");
        mem_deref(st);
        return err;
    }
    st->cam_held = true;

    /* 先置 run 再起线程, 否则新线程可能一进来就看到 run=false 直接退出 */
    re_atomic_rlx_set(&st->run, true);

    err = thread_create_name(&st->thrd, "cxmpp", mpp_thread, st);
    if (err) {
        st->thrd = 0;
        mem_deref(st);          /* 析构里会释放摄像头归属 */
        return err;
    }

    g_src = st;
    *stp  = st;
    return 0;
}

static void src_update(struct vidsrc_st *st, struct vidsrc_prm *prm,
                       const char *dev)
{
    double d;

    (void)dev;

    if (!st || !prm || prm->fps <= 0.0)
        return;

    /* 通话中 (re-INVITE) 改帧率: baresip 会把新值送进来, 但 VENC 通道的
     * 帧率/分辨率是 CreateChn 时定死的, 这里改了也不会生效。如实报出来,
     * 免得现场以为"改了没反应是协商没做"。真要变只能挂断重拨。*/
    d = prm->fps - st->fps;
    if (d > 0.5 || d < -0.5) {
        warning("cxmpp: 通话中帧率 %d -> %d, 需挂断重拨才生效 "
                "(VENC 参数在通话期间固定)\n",
                (int)(st->fps + 0.5), (int)(prm->fps + 0.5));
    }
}

/* ------------------------------------------------------------------ */
/* H264 透传编码器 (只做 RTP 分片, 不做编码)                             */
/* ------------------------------------------------------------------ */
struct cx_enc {
    struct videnc_param  prm;
    videnc_packet_h     *pkth;
    const struct video  *vid;
    unsigned             npkt;      /* packetize 调用计数 (诊断用) */
};

/* 板子 eth0 的 MTU 是 950 (驱动写死, ifconfig 改 1500 会 EINVAL),
 * 减去 IP 20 + UDP 8 + RTP 12 = 910, 再留点余量取 800。
 * 不夹这个值的话 baresip 会按 1200 分片, 每个包到网卡都被 IP 分片,
 * 丢一个分片整包作废 —— 表现为画面花屏/卡顿, 但 SIP 日志一切正常。 */
#define CX_RTP_PKTSIZE_MAX 800

static void enc_clamp_pktsize(struct videnc_param *prm)
{
    if (prm->pktsize == 0 || prm->pktsize > CX_RTP_PKTSIZE_MAX)
        prm->pktsize = CX_RTP_PKTSIZE_MAX;
}

static void enc_destructor(void *arg)
{
    (void)arg;
}

static int enc_update(struct videnc_state **vesp, const struct vidcodec *vc,
                      struct videnc_param *prm, const char *fmtp,
                      videnc_packet_h *pkth, const struct video *vid)
{
    struct cx_enc *st;

    (void)fmtp;

    if (!vesp || !vc || !prm || !pkth)
        return EINVAL;

    enc_clamp_pktsize(prm);

    if (*vesp) {
        st = (struct cx_enc *)*vesp;
        st->prm  = *prm;
        st->pkth = pkth;
        return 0;
    }

    st = mem_zalloc(sizeof(*st), enc_destructor);
    if (!st)
        return ENOMEM;

    st->prm  = *prm;
    st->pkth = pkth;
    st->vid  = vid;

    *vesp = (struct videnc_state *)st;

    info("cxmpp: 透传编码器就绪, RTP 分片上限 %u 字节, 目标 %u bps\n",
         prm->pktsize, prm->bitrate);
    return 0;
}

/* 这条路径永远不会被调用 (我们从不送原始帧进 baresip), 留个空实现
 * 只是为了让 baresip 认为这是一个"有编码器"的 vidcodec。 */
static int enc_encode(struct videnc_state *ves, bool update,
                      const struct vidframe *frame, uint64_t timestamp)
{
    (void)ves;
    (void)update;
    (void)frame;
    (void)timestamp;
    return 0;
}

/* ---- 码流取证: 存在 /tmp/cxdump_on 时, 把前 300 帧裸流写到 U 盘,
 * 拿回 PC 用 ffmpeg 一解就知道是"编坏了"还是"手机解不了"。 */
static FILE    *g_dump_fp;
static int      g_dump_state;       /* 0=未检查 1=抓取中 2=已结束 */
static unsigned g_dump_cnt;

static void dump_frame(const struct vidpacket *pkt)
{
    if (g_dump_state == 2)
        return;

    if (g_dump_state == 0) {
        g_dump_state = (access("/tmp/cxdump_on", F_OK) == 0) ? 1 : 2;
        if (g_dump_state == 1) {
            g_dump_fp = fopen("/mnt/UDISK/dump.h264", "wb");
            if (!g_dump_fp) {
                g_dump_state = 2;
                return;
            }
            info("cxmpp: 码流 dump 开启 -> /mnt/UDISK/dump.h264\n");
        }
    }

    if (g_dump_state != 1 || !g_dump_fp)
        return;

    fwrite(pkt->buf, 1, pkt->size, g_dump_fp);
    fflush(g_dump_fp);

    if (++g_dump_cnt >= 300) {
        fclose(g_dump_fp);
        g_dump_fp    = NULL;
        g_dump_state = 2;
        info("cxmpp: 码流 dump 结束, 共 %u 帧\n", g_dump_cnt);
    }
}

/* 统计整帧里各类 NAL 的个数: 手机上能否解码, 关键看 IDR 帧有没有
 * 同时带上 SPS(7)/PPS(8)。SDP 里没有 sprop-parameter-sets, 参数集只能带内给。 */
static void scan_nals(const uint8_t *b, size_t len,
                      unsigned *sps, unsigned *pps, unsigned *idr, unsigned *sl)
{
    size_t pos = 0;

    while (pos + 4 <= len) {
        size_t sc  = next_startcode(b, len, pos);
        size_t pay = sc + 3;
        unsigned type;

        if (pay >= len)
            break;

        type = b[pay] & 0x1f;
        if (type == 7)      (*sps)++;
        else if (type == 8) (*pps)++;
        else if (type == 5) (*idr)++;
        else if (type == 1) (*sl)++;

        pos = pay;
    }
}

static int enc_packetize(struct videnc_state *ves, const struct vidpacket *pkt)
{
    struct cx_enc *st = (struct cx_enc *)ves;
    uint64_t ts;
    int err;

    if (!st || !pkt || !pkt->buf || !pkt->size)
        return EINVAL;

    dump_frame(pkt);

    ts = video_calc_rtp_timestamp_fix(pkt->timestamp);

    /* 关键: h264_packetize() **自己就是按 Annex-B 起始码切 NAL 的** ——
     * 它内部第一步调用 h264_find_startcode(), 而这行是:
     *     r = h264_find_startcode(start, end);
     *     while (r < end) { ... }
     * 如果喂进去的数据里没有起始码, 循环一次都不执行, 它**返回 0 (看起来成功)
     * 但一个 RTP 包都不发**。之前"先剥起始码再逐个 NAL 传"就是踩了这个坑:
     * 帧计数一直涨、没有任何错误、网卡上视频流量为 0。
     *
     * 所以必须把 VENC 出来的整帧原样传进去 (带 00 00 01 / 00 00 00 01),
     * 让 libre 自己去切。这和 baresip 官方 h264 模块的做法一致。 */
    err = h264_packetize(ts, pkt->buf, pkt->size, st->prm.pktsize,
                         (h264_packet_h *)st->pkth, (void *)st->vid);

    st->npkt++;
    if (st->npkt == 1 || st->npkt == 2 || (st->npkt % 150) == 0) {
        unsigned sps = 0, pps = 0, idr = 0, sl = 0;

        scan_nals(pkt->buf, pkt->size, &sps, &pps, &idr, &sl);
        info("cxmpp: 帧%u %zuB ret=%d NAL[sps=%u pps=%u idr=%u sl=%u] "
             "头 %02x %02x %02x %02x %02x %02x %02x %02x\n",
             st->npkt, pkt->size, err, sps, pps, idr, sl,
             pkt->buf[0],
             pkt->size > 1 ? pkt->buf[1] : 0,
             pkt->size > 2 ? pkt->buf[2] : 0,
             pkt->size > 3 ? pkt->buf[3] : 0,
             pkt->size > 4 ? pkt->buf[4] : 0,
             pkt->size > 5 ? pkt->buf[5] : 0,
             pkt->size > 6 ? pkt->buf[6] : 0,
             pkt->size > 7 ? pkt->buf[7] : 0);
    }

    return err;
}

static int h264_fmtp_enc(struct mbuf *mb, const struct sdp_format *fmt,
                         bool offer, void *arg)
{
    const struct vidcodec *vc = arg;
    cx_vneg_t t = { 0 }, mn = { 0 }, mx = { 0 };
    unsigned w, h;

    (void)offer;

    if (!mb || !fmt || !vc)
        return 0;

    /* profile-level-id 必须和 SPS 里的 level_idc 一致。
     * 用"本次通话协商到的尺寸"; 主动呼出的 INVITE 阶段还没有对端 SDP,
     * 就按我们能力上限声明 —— level 只升不降, 报高了不会害人,
     * 报低了反而会让解码器按小尺寸的能力去判。 */
    if (cx_vneg_get_target(&t, NULL, 0) != 0 || !t.w || !t.h) {
        /* 还没协商: 按配置的默认尺寸 (对端不提时我们会编多大),
         * 没配置才退回能力上限。 */
        cx_vneg_default_size(&t.w, &t.h);
        if (!t.w || !t.h) {
            cx_vneg_range(&mn, &mx);
            t.w = mx.w;
            t.h = mx.h;
        }
    }
    w = t.w ? t.w : 1920;
    h = t.h ? t.h : 1080;

    return mbuf_printf(mb, "a=fmtp:%s %s;profile-level-id=%s\r\n",
                       fmt->id, vc->variant, h264_plid_for(w, h));
}

/* 取 fmtp 里的 packetization-mode; 没写时按 RFC 6184 的默认值 0 处理,
 * 但对端不写我们也只能接受 (很多手机软电话不写), 所以缺省给 1 更实用。 */
static int pkt_mode(const char *fmtp)
{
    static const char key[] = "packetization-mode=";
    const char *p;

    if (!fmtp)
        return 1;

    p = strstr(fmtp, key);
    if (!p)
        return 1;

    return atoi(p + sizeof(key) - 1);
}

static bool h264_fmtp_cmp(const char *lfmtp, const char *rfmtp, void *arg)
{
    (void)lfmtp;
    (void)arg;

    /* 我们发 FU-A (mode=1), 对端只要不是明确的 mode=0 就认为兼容。
     * 这里不做严格相等: 严格相等会让"不写 fmtp"的手机在协商时被刷掉。 */
    return pkt_mode(rfmtp) != 0;
}

static struct vidcodec h264 = {
    .name       = "H264",
    .variant    = "packetization-mode=1",
    .encupdh    = enc_update,
    .ench       = enc_encode,
    .fmtp_ench  = h264_fmtp_enc,
    .fmtp_cmph  = h264_fmtp_cmp,
    .packetizeh = enc_packetize,
};

static struct vidsrc *vsrc;

/* ------------------------------------------------------------------ */
/* 对外接口                                                            */
/* ------------------------------------------------------------------ */
int cx_mpp_register(void)
{
    int err;

    if (vsrc)
        return 0;

    res_lock_init();       /* 锁在单线程的注册阶段建好, 后面多线程直接用 */

    err = vidsrc_register(&vsrc, baresip_vidsrcl(), "mpp", src_alloc, src_update);
    if (err) {
        vsrc = NULL;
        return err;
    }

    vidcodec_register(baresip_vidcodecl(), &h264);
    return 0;
}

int cx_mpp_available(void)
{
    return 1;
}

void cx_mpp_unregister(void)
{
    if (vsrc) {
        mem_deref(vsrc);       /* 内部会把 le 从 baresip 的列表里摘掉 */
        vsrc = NULL;
    }

    vidcodec_unregister(&h264);
}

void cx_mpp_request_idr(void)
{
    if (!g_src || !g_src->ve_created)
        return;

    if (AW_MPI_VENC_RequestIDR(MPP_VENC_CHN, 1) != SUCCESS)
        warning("cxmpp: RequestIDR 失败\n");
}

int cx_mpp_is_active(void)
{
    return g_src && re_atomic_rlx(&g_src->run);
}

void cx_mpp_stats(unsigned *frames, double *fps, unsigned *kbps)
{
    struct timespec now;
    double sec = 0.0;
    unsigned f = g_tx_frames;
    unsigned long long b = g_tx_bytes;

    if (g_tx_began) {
        clock_gettime(CLOCK_MONOTONIC, &now);
        sec = (double)(now.tv_sec  - g_tx_t0.tv_sec)
            + (double)(now.tv_nsec - g_tx_t0.tv_nsec) / 1e9;
    }

    if (frames) *frames = f;
    if (fps)    *fps    = (sec > 0.5 && f > 1) ? (double)(f - 1) / sec : 0.0;
    if (kbps)   *kbps   = (sec > 0.5 && b)
                          ? (unsigned)((double)b * 8.0 / sec / 1000.0) : 0;
}

#else /* !CX_WITH_MPP ---------------------------------------------------- */

int cx_mpp_register(void)
{
    return ENOTSUP;
}

int cx_mpp_available(void)
{
    return 0;
}

void cx_mpp_unregister(void)
{
}

void cx_mpp_request_idr(void)
{
}

int cx_mpp_is_active(void)
{
    return 0;
}

void cx_mpp_stats(unsigned *frames, double *fps, unsigned *kbps)
{
    if (frames) *frames = 0;
    if (fps)    *fps = 0.0;
    if (kbps)   *kbps = 0;
}

/* PC 构建没有摄像头归属问题, 但接口要保持可用, 语义退化为"永远拿得到" */
int cx_cam_acquire(int user)
{
    (void)user;
    return 0;
}

void cx_cam_release(int user)
{
    (void)user;
}

int cx_cam_owner(void)
{
    return CX_CAM_FREE;
}

#endif /* CX_WITH_MPP */
