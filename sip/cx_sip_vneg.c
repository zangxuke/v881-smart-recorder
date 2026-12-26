/**
 * @file    cx_sip_vneg.c
 * @brief   SDP 视频参数协商: 解析 + 收敛 + 目标保存. 见 cx_sip_vneg.h.
 *
 * 这里刻意把"解析"和"收敛"分开:
 *   解析只负责回答"对端说了什么", 不做任何取舍;
 *   收敛负责回答"我们能给什么", 所有限制都落在这里。
 * 这样以后要加别的解析来源 (自定义报文、按键、配置) 时, 不用碰限制逻辑。
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <ctype.h>
#include <pthread.h>

#include <re.h>
#include <baresip.h>        /* info() 日志宏 (码率估算时提示一次) */

#include "cx_sip_vneg.h"

/* ------------------------------------------------------------------ */
/* 标准分辨率阶梯                                                       */
/* ------------------------------------------------------------------ */
/* 只放常见档位: 编码器本身能编任意偶数尺寸, 但"对端随便填一个数"往往意味着
 * 它自己心里也没谱。吸附到阶梯上, 解码器兼容性和码率估算都更好做。
 * 顺序按面积从大到小, 收敛时靠这个顺序找"不超过请求值里最大的那一档"。 */
static const struct {
    unsigned w, h;
} s_ladder[] = {
    { 1920, 1080 },
    { 1280,  720 },
    { 1024,  576 },
    {  960,  540 },
    {  800,  450 },
    {  640,  480 },
    {  640,  360 },
    {  480,  270 },
    {  320,  240 },
    {  320,  180 },
};

#define LADDER_NUM ((int)(sizeof(s_ladder) / sizeof(s_ladder[0])))

/* 帧的宏块数 (16x16 一块), H.264 的 level/max-fs 都用这个单位 */
static unsigned mbs(unsigned w, unsigned h)
{
    return ((w + 15) / 16) * ((h + 15) / 16);
}

int cx_vneg_snap(unsigned *w, unsigned *h)
{
    unsigned bw, bh;
    int i, pick = -1;

    if (!w || !h || !*w || !*h)
        return 0;

    /* 找"宽高都不超过请求值"的最大一档 */
    for (i = 0; i < LADDER_NUM; i++) {
        if (s_ladder[i].w <= *w && s_ladder[i].h <= *h) {
            pick = i;
            break;
        }
    }

    /* 比最小档还小 (或者比例太怪一档都放不下): 取面积最接近的那档,
     * 这样 100x100 会变成 320x180, 而不是被放大到 1080p。 */
    if (pick < 0) {
        unsigned long want = (unsigned long)*w * *h;
        unsigned long best = 0;
        for (i = 0; i < LADDER_NUM; i++) {
            unsigned long a = (unsigned long)s_ladder[i].w * s_ladder[i].h;
            unsigned long d = a > want ? a - want : want - a;
            if (pick < 0 || d < best) {
                pick = i;
                best = d;
            }
        }
    }

    bw = s_ladder[pick].w;
    bh = s_ladder[pick].h;
    if (bw == *w && bh == *h)
        return 0;

    *w = bw;
    *h = bh;
    return 1;
}

/* ------------------------------------------------------------------ */
/* imageattr 解析                                                      */
/* ------------------------------------------------------------------ */

/* 词边界查找: 避免 "recvonly" 里的 recv 被当成 imageattr 的方向关键字 */
static const char *find_kw(const char *s, const char *kw)
{
    size_t kl = strlen(kw);
    const char *p = s;

    while ((p = strstr(p, kw)) != NULL) {
        char l = (p == s) ? ' ' : p[-1];
        char r = p[kl];
        bool lb = isspace((unsigned char)l) || l == '(' || l == ';';
        bool rb = (r == '\0') || isspace((unsigned char)r) ||
                  r == '[' || r == '*';
        if (lb && rb)
            return p;
        p += kl;
    }
    return NULL;
}

/* 找与 s (指向 '[') 配对的 ']'。imageattr 的区间是嵌套写法:
 *   [x=[320:1920],y=[240:1080]]
 * 用第一个 ']' 当结尾会把 y 截掉, 所以必须按层数配对。 */
static const char *set_close(const char *s, const char *end)
{
    int depth = 0;

    for (; s < end; s++) {
        if (*s == '[') {
            depth++;
        }
        else if (*s == ']') {
            depth--;
            if (depth == 0)
                return s;
        }
    }
    return NULL;
}

/* 在 [s,end) 里找 "key=" 后面的数值。value 可能是
 *   1280          单值
 *   [320:1920]    区间 (取上界, 因为区间表达的是"最高能给到")
 * 返回 1 = 找到。 */
static int parse_dim(const char *s, const char *end, char key,
                     unsigned *lo, unsigned *hi)
{
    const char *p = s;
    char *e;

    while (p < end) {
        if (*p == key && (p + 1) < end && p[1] == '=')
            break;
        p++;
    }
    if (p >= end)
        return 0;

    p += 2;
    while (p < end && (*p == ' ' || *p == '\t'))
        p++;

    if (p < end && *p == '[') {
        unsigned a, b;
        p++;
        a = (unsigned)strtoul(p, &e, 10);
        if (e == p)
            return 0;
        if (*e != ':' && *e != ']')
            return 0;
        if (*e == ':') {
            p = e + 1;
            b = (unsigned)strtoul(p, &e, 10);
            if (e == p)
                return 0;
        }
        else {
            b = a;
        }
        *lo = a;
        *hi = b;
        return 1;
    }

    {
        unsigned a = (unsigned)strtoul(p, &e, 10);
        if (e == p)
            return 0;
        *lo = a;
        *hi = a;
    }
    return 1;
}

int cx_vneg_parse_imageattr(const char *val, unsigned pt, cx_vneg_t *req)
{
    const char *p, *recv, *sec_end, *nx, *nr;
    unsigned best_w = 0, best_h = 0;

    if (!val || !req)
        return 0;

    p = val;
    while (*p == ' ' || *p == '\t')
        p++;

    /* 前缀是 payload type: "96 ..." 或通配 "* ..." */
    if (*p == '*') {
        p++;
    }
    else if (isdigit((unsigned char)*p)) {
        char *e;
        unsigned v = (unsigned)strtoul(p, &e, 10);
        if (pt && v != pt)
            return 0;      /* 这一条是别的编码 (VP8/H265), 与我们无关 */
        p = e;
    }
    else {
        return 0;          /* 没有 PT 前缀, 不是标准写法, 不猜 */
    }

    recv = find_kw(p, "recv");
    if (!recv)
        return 0;          /* 只有 send 方向: 那是对端要发的尺寸 */

    p = recv + 4;
    while (*p == ' ' || *p == '\t')
        p++;
    if (*p == '*')
        return 0;          /* recv * = 什么都能收, 等于没提要求 */

    /* recv 这一段到下一个方向关键字为止, 别把 send 的集合也读进来 */
    nx = find_kw(p, "send");
    nr = find_kw(p, "recv");
    sec_end = nx;
    if (nr && (!sec_end || nr < sec_end))
        sec_end = nr;
    if (!sec_end)
        sec_end = p + strlen(p);

    /* 一个方向后面可以跟多个集合, 取面积最大的那个 (收敛时还会再夹) */
    while (p < sec_end && (p = memchr(p, '[', (size_t)(sec_end - p))) != NULL) {
        const char *close = set_close(p, sec_end);
        unsigned w, h, wl, wh, hl, hh;

        if (!close)
            break;

        if (parse_dim(p, close, 'x', &wl, &wh) &&
            parse_dim(p, close, 'y', &hl, &hh)) {
            w = wh;
            h = hh;
            if ((unsigned long)w * h > (unsigned long)best_w * best_h) {
                best_w = w;
                best_h = h;
            }
        }
        p = close + 1;
    }

    if (!best_w || !best_h)
        return 0;

    req->w = best_w;
    req->h = best_h;
    return 1;
}

/* ------------------------------------------------------------------ */
/* fmtp: max-fs / max-mbps                                             */
/* ------------------------------------------------------------------ */

static int find_key_uint(const char *s, const char *key, unsigned *out)
{
    const char *p;
    char *e;
    unsigned v;

    if (!s)
        return 0;

    p = strstr(s, key);
    if (!p)
        return 0;
    p += strlen(key);
    if (*p != '=')
        return 0;
    p++;
    while (*p == ' ' || *p == '\t')
        p++;
    v = (unsigned)strtoul(p, &e, 10);
    if (e == p)
        return 0;
    *out = v;
    return 1;
}

int cx_vneg_parse_fmtp(const char *fmtp, cx_vneg_t *req, unsigned *max_mbps)
{
    unsigned fs = 0, mbps = 0;
    int n = 0;
    int i;

    if (!fmtp)
        return 0;

    if (max_mbps)
        *max_mbps = 0;

    if (find_key_uint(fmtp, "max-fs", &fs) && fs > 0) {
        n++;
        /* 最大帧尺寸: 取宏块数不超过 fs 的最大一档 */
        for (i = 0; i < LADDER_NUM; i++) {
            if (mbs(s_ladder[i].w, s_ladder[i].h) <= fs) {
                if (req) {
                    req->w = s_ladder[i].w;
                    req->h = s_ladder[i].h;
                }
                break;
            }
        }
    }

    if (find_key_uint(fmtp, "max-mbps", &mbps) && mbps > 0) {
        n++;
        if (max_mbps)
            *max_mbps = mbps;
    }

    return n;
}

int cx_vneg_parse_framerate(const char *val, double *fps)
{
    char *e;
    double v;

    if (!val || !fps)
        return 0;

    while (*val == ' ' || *val == '\t')
        val++;
    v = strtod(val, &e);
    if (e == val || v <= 0.0)
        return 0;
    if (v > 120.0)
        v = 120.0;

    *fps = v;
    return 1;
}

/* ------------------------------------------------------------------ */
/* 范围                                                                */
/* ------------------------------------------------------------------ */

static void env_size(const char *name, unsigned dw, unsigned dh,
                     unsigned *w, unsigned *h)
{
    const char *v = getenv(name);
    unsigned a, b;

    *w = dw;
    *h = dh;

    if (!v || !*v)
        return;
    if (sscanf(v, "%ux%u", &a, &b) == 2 && a && b) {
        *w = a;
        *h = b;
    }
}

static void env_uint(const char *name, unsigned def, unsigned *out)
{
    const char *v = getenv(name);
    int n;

    *out = def;
    if (!v || !*v)
        return;
    n = atoi(v);
    if (n > 0)
        *out = (unsigned)n;
}

static void env_double(const char *name, double def, double *out)
{
    const char *v = getenv(name);
    double d;

    *out = def;
    if (!v || !*v)
        return;
    d = atof(v);
    if (d > 0.0)
        *out = d;
}

void cx_vneg_range(cx_vneg_t *min, cx_vneg_t *max)
{
    if (min) {
        memset(min, 0, sizeof(*min));
        env_size("CX_VID_MIN_SIZE", 320, 180, &min->w, &min->h);
        env_double("CX_VID_MIN_FPS", 1.0, &min->fps);
        env_uint("CX_VID_MIN_KBPS", 64, &min->kbps);
    }
    if (max) {
        memset(max, 0, sizeof(*max));
        env_size("CX_VID_MAX_SIZE", 1920, 1080, &max->w, &max->h);
        env_double("CX_VID_MAX_FPS", 30.0, &max->fps);
        env_uint("CX_VID_MAX_KBPS", 4000, &max->kbps);
    }
}

/* 分辨率带来的帧率上限: 1080p 在这块板子上按 25fps 跑是稳的, 再高
 * H.264 level 和硬件都吃紧; 720p 及以下可以跑到 30。 */
static double fps_cap_for_size(unsigned w, unsigned h)
{
    unsigned long px = (unsigned long)w * h;

    if (px >= 1920UL * 1080UL)
        return 25.0;
    return 30.0;
}

/* ------------------------------------------------------------------ */
/* 收敛                                                                */
/* ------------------------------------------------------------------ */

static unsigned clamp_u(unsigned v, unsigned lo, unsigned hi)
{
    if (lo && v < lo)
        return lo;
    if (hi && v > hi)
        return hi;
    return v;
}

void cx_vneg_resolve(const cx_vneg_t *req, const cx_vneg_t *def,
                     const cx_vneg_t *min, const cx_vneg_t *max,
                     unsigned max_mbps, cx_vneg_t *out)
{
    cx_vneg_t r = { 0 };
    cx_vneg_t d = { 0 };
    cx_vneg_t mn = { 0 };
    cx_vneg_t mx = { 0 };
    double fps;

    if (req)
        r = *req;
    if (def)
        d = *def;
    if (min)
        mn = *min;
    if (max)
        mx = *max;

    if (!out)
        return;

    memset(out, 0, sizeof(*out));

    /* ---- 分辨率 ---- */
    out->w = r.w ? r.w : d.w;
    out->h = r.h ? r.h : d.h;

    /* 兜底: 调用方连默认值都没给 (video_w=0), 别让 VENC 拿着 0 建链 */
    if (!out->w || !out->h) {
        out->w = mx.w ? mx.w : 640;
        out->h = mx.h ? mx.h : 480;
    }

    out->w = clamp_u(out->w, mn.w, mx.w);
    out->h = clamp_u(out->h, mn.h, mx.h);

    cx_vneg_snap(&out->w, &out->h);

    /* 吸附有可能把尺寸顶到范围外 (比如阶梯最小档比 min 还大), 再夹一次 */
    out->w = clamp_u(out->w, mn.w, mx.w);
    out->h = clamp_u(out->h, mn.h, mx.h);

    /* ---- 帧率 ---- */
    fps = r.fps > 0.0 ? r.fps : d.fps;
    if (fps <= 0.0)
        fps = mx.fps > 0.0 ? mx.fps : 30.0;

    if (mn.fps > 0.0 && fps < mn.fps)
        fps = mn.fps;
    if (mx.fps > 0.0 && fps > mx.fps)
        fps = mx.fps;

    if (fps > fps_cap_for_size(out->w, out->h))
        fps = fps_cap_for_size(out->w, out->h);

    /* max-mbps 是"每秒最多多少个宏块", 除以本帧宏块数就是帧率上限 */
    if (max_mbps > 0) {
        unsigned m = mbs(out->w, out->h);
        double cap = m ? (double)max_mbps / (double)m : fps;
        if (cap > 0.0 && cap < fps)
            fps = cap;
    }

    /* VENC 的 mDstFrmRate 是整数, 这里就取整, 免得日志和实际不一致 */
    out->fps = (double)(unsigned)(fps + 0.5);
    if (out->fps < 1.0)
        out->fps = 1.0;

    /* ---- 码率 ---- */
    if (r.kbps) {
        /* 对端明确报了带宽就听它的: 它比我们清楚链路能吃多少,
         * 我们往上抬反而会把本来就将就的通话搞断。 */
        out->kbps = r.kbps;
    }
    else {
        /* 对端没提: 配置里的默认值只在"这个分辨率下还算合理"时沿用,
         * 否则按像素面积和帧率估。
         * 固定 2500 用在 1080p 上没问题 (0.048 bpp), 但用在 320x180 上
         * 就是 2.8 bpp —— 白烧带宽, 画质一点不会变好;
         * 反过来 1080p 只给 300kbps 又会糊成一片。0.05 bpp 是 H.264
         * baseline 在 1080p25 下约 2.5Mbps 的经验值, 和原默认值吻合。 */
        double px  = (double)out->w * (double)out->h * out->fps;
        double bpp = px > 0.0 ? (double)d.kbps * 1000.0 / px : 0.0;
        unsigned est = px > 0.0 ? (unsigned)(px * 0.05 / 1000.0 + 0.5) : 0;

        if (d.kbps && bpp >= 0.01 && bpp <= 0.15) {
            out->kbps = d.kbps;
        }
        else if (est) {
            out->kbps = est;
            info("cxvneg: 默认码率 %u 对 %ux%u@%ufps 不合适 (%.2f bpp), "
                 "按面积估成 %u kbps\n",
                 d.kbps, out->w, out->h, (unsigned)out->fps, bpp, est);
        }
        else {
            out->kbps = d.kbps;
        }
    }
    out->kbps = clamp_u(out->kbps, mn.kbps, mx.kbps);
}

/* ------------------------------------------------------------------ */
/* 本次通话的目标                                                       */
/* ------------------------------------------------------------------ */
/* 写入方是 baresip 事件循环线程 (SDP 事件), 读取方是同一个线程里的
 * vidsrc alloc —— 单线程访问。加锁只是为了将来万一有别的线程来读。 */
static pthread_mutex_t s_mtx = PTHREAD_MUTEX_INITIALIZER;
static cx_vneg_t       s_target;
static char            s_src[96];
static int             s_have;

void cx_vneg_set_target(const cx_vneg_t *v, const char *src)
{
    if (!v)
        return;

    pthread_mutex_lock(&s_mtx);
    s_target = *v;
    str_ncpy(s_src, (src && *src) ? src : "SDP", sizeof(s_src));
    s_have = 1;
    pthread_mutex_unlock(&s_mtx);
}

int cx_vneg_get_target(cx_vneg_t *v, char *src, size_t sz)
{
    int have;

    pthread_mutex_lock(&s_mtx);
    have = s_have;
    if (have) {
        if (v)
            *v = s_target;
        if (src && sz)
            str_ncpy(src, s_src, sz);
    }
    pthread_mutex_unlock(&s_mtx);

    return have ? 0 : 1;
}

void cx_vneg_clear_target(void)
{
    pthread_mutex_lock(&s_mtx);
    s_have = 0;
    memset(&s_target, 0, sizeof(s_target));
    s_src[0] = '\0';
    pthread_mutex_unlock(&s_mtx);
}

/* ------------------------------------------------------------------ */
/* 默认尺寸 (还没协商时打算用多大画面)                                  */
/* ------------------------------------------------------------------ */
/* 主动呼出的 INVITE 是在拿到对端 SDP 之前编码的, 这时只能按"如果对端什么
 * 都不提, 我们会编多大"来声明 H.264 level。用能力上限 (1920x1080) 去声明
 * 会把只有 720p 的设备也标成 level 4.0, 没必要地把它们挡在门外。 */
static unsigned s_def_w;
static unsigned s_def_h;

void cx_vneg_set_default_size(unsigned w, unsigned h)
{
    pthread_mutex_lock(&s_mtx);
    s_def_w = w;
    s_def_h = h;
    pthread_mutex_unlock(&s_mtx);
}

void cx_vneg_default_size(unsigned *w, unsigned *h)
{
    pthread_mutex_lock(&s_mtx);
    if (w)
        *w = s_def_w;
    if (h)
        *h = s_def_h;
    pthread_mutex_unlock(&s_mtx);
}
