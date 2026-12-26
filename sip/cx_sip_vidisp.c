/**
 * @file    cx_sip_vidisp.c
 * @brief   内建视频显示后端 "cxdump": 把收到的视频帧转成 BMP 存盘.
 *
 * 为什么需要它:
 *   baresip 解出来的 I420 帧必须交给一个 vidisp 才能"看见", 而 x11 模块
 *   要求有 X 服务器 (DISPLAY). 我们最常见的场景恰恰是 SSH 进一台没有桌面
 *   的工控机 —— 于是解码明明是通的 (日志里有 "receiving with resolution
 *   640 x 480"), 画面上却什么都没有, 更糟的是 vidisp 打不开会让整个
 *   media update 失败, baresip 直接回 488, 对端过一会儿就把电话挂了。
 *
 *   "cxdump" 把帧换成 BMP 落在磁盘上: 没有 DISPLAY 也能验证"手机 -> PC"
 *   链路是通的; 目录放在共享盘里, Windows 上双击就能看。
 *
 * 和板端的关系:
 *   这就是板端接屏幕的同一处接口. 将来把 bmp_write() 换成
 *   write(fb_fd, ...) / 或者把 RGB 数据交给 LVGL, 其余代码不用动。
 *
 * 用法:
 *   cfg.video_disp     = "cxdump";
 *   cfg.video_disp_dev = "/home/u/v881/src/demo/sip/frames";  // NULL = /tmp/cx_sip_frames
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include <stdbool.h>
#include <sys/stat.h>
#include <sys/types.h>

#include <re.h>
#include <rem.h>
#include <baresip.h>

/* baresip.h 里只前向声明了 struct vidisp_st, 模块自己给出定义 (x11 模块同此) */
struct vidisp_st {
    char      dir[200];
    struct vidframe rgb;        /* RGB32 转换缓冲 (baresip 的 RGB32 = B,G,R,X) */
    uint8_t  *buf;
    unsigned  nframe;           /* 收到的帧数 */
    unsigned  nsaved;           /* 落盘的张数 */
    uint64_t  last_ms;          /* 上次落盘时刻, 用来节流 */
    bool      intro;            /* 第一帧的横幅只打一次 */
};

#define DEFAULT_DIR      "/tmp/cx_sip_frames"
#define DUMP_INTERVAL_MS 500     /* 2 张/秒: 25fps 全存一天能写满硬盘 */

static struct vidisp *s_vd;

/* ------------------------------------------------------------------ */
/* BMP (24bit BGR, 行倒序, 4 字节对齐)                                  */
/* ------------------------------------------------------------------ */
static void put16(uint8_t *p, unsigned v)
{
    p[0] = (uint8_t)(v & 0xff);
    p[1] = (uint8_t)((v >> 8) & 0xff);
}

static void put32(uint8_t *p, unsigned v)
{
    p[0] = (uint8_t)(v & 0xff);
    p[1] = (uint8_t)((v >> 8) & 0xff);
    p[2] = (uint8_t)((v >> 16) & 0xff);
    p[3] = (uint8_t)((v >> 24) & 0xff);
}

/* 直接把 RGB32 (B,G,R,X) 抠成 24bit BGR: 字节顺序正好一致, 不用再过一遍转换 */
static int bmp_write(const char *path, const struct vidframe *f)
{
    unsigned w = f->size.w, h = f->size.h;
    unsigned stride = (w * 3 + 3) & ~3u;
    unsigned imgsz  = stride * h;
    uint8_t  hdr[54];
    uint8_t *row;
    FILE    *fp;
    unsigned y;
    int err = 0;

    if (!w || !h || !f->data[0])
        return EINVAL;

    row = malloc(stride);
    if (!row)
        return ENOMEM;

    fp = fopen(path, "wb");
    if (!fp) {
        err = errno ? errno : EIO;
        free(row);
        return err;
    }

    memset(hdr, 0, sizeof(hdr));
    hdr[0] = 'B';
    hdr[1] = 'M';
    put32(hdr +  2, 54 + imgsz);   /* 文件大小 */
    put32(hdr + 10, 54);           /* 像素数据偏移 */
    put32(hdr + 14, 40);           /* BITMAPINFOHEADER */
    put32(hdr + 18, w);
    put32(hdr + 22, h);            /* 正数 = 自下而上 */
    put16(hdr + 26, 1);            /* planes */
    put16(hdr + 28, 24);           /* bpp */
    put32(hdr + 34, imgsz);
    put32(hdr + 38, 2835);         /* 72 dpi */
    put32(hdr + 42, 2835);

    if (fwrite(hdr, 1, sizeof(hdr), fp) != sizeof(hdr))
        err = EIO;

    for (y = h; y-- > 0 && !err; ) {
        const uint8_t *src = f->data[0] + (size_t)y * f->linesize[0];
        unsigned x;

        memset(row, 0, stride);
        for (x = 0; x < w; x++) {
            row[x * 3 + 0] = src[x * 4 + 0];
            row[x * 3 + 1] = src[x * 4 + 1];
            row[x * 3 + 2] = src[x * 4 + 2];
        }

        if (fwrite(row, 1, stride, fp) != stride)
            err = EIO;
    }

    fclose(fp);
    free(row);
    return err;
}

/* ------------------------------------------------------------------ */
/* vidisp 回调                                                         */
/* ------------------------------------------------------------------ */
static void dump_destructor(void *arg)
{
    struct vidisp_st *st = arg;

    free(st->buf);
}

static int dump_alloc(struct vidisp_st **stp, const struct vidisp *vd,
                      struct vidisp_prm *prm, const char *dev,
                      vidisp_resize_h *resizeh, void *arg)
{
    struct vidisp_st *st;
    const char *dir = (dev && *dev) ? dev : DEFAULT_DIR;
    struct stat sb;
    (void)vd;
    (void)prm;
    (void)resizeh;
    (void)arg;

    st = mem_zalloc(sizeof(*st), dump_destructor);
    if (!st)
        return ENOMEM;

    str_ncpy(st->dir, dir, sizeof(st->dir));

    if (stat(st->dir, &sb) != 0) {
        if (mkdir(st->dir, 0775) != 0 && errno != EEXIST) {
            warning("cxdump: 目录 %s 建不了 (%m), 帧不会落盘\n", st->dir);
        }
    }

    info("cxdump: 视频帧存到 %s (2 张/秒, 24bit BMP)\n", st->dir);

    *stp = st;
    return 0;
}

static int dump_disp(struct vidisp_st *st, const char *title,
                     const struct vidframe *frame, uint64_t timestamp)
{
    char path[260];
    uint64_t now;
    int err;

    (void)title;
    (void)timestamp;

    if (!st || !frame || !frame->data[0])
        return 0;

    st->nframe++;

    /* 分辨率可能中途变 (对端换档), 缓冲按需重建 */
    if (st->rgb.size.w != frame->size.w || st->rgb.size.h != frame->size.h) {
        size_t sz = (size_t)frame->size.w * frame->size.h * 4;
        uint8_t *nb = realloc(st->buf, sz);

        if (!nb)
            return ENOMEM;

        st->buf = nb;
        memset(&st->rgb, 0, sizeof(st->rgb));
        vidframe_init_buf(&st->rgb, VID_FMT_RGB32, &frame->size, nb);

        if (st->nframe > 1)
            info("cxdump: 分辨率变成 %u x %u\n",
                 frame->size.w, frame->size.h);
    }

    vidconv(&st->rgb, frame, NULL);

    now = tmr_jiffies();
    if (st->last_ms && now - st->last_ms < DUMP_INTERVAL_MS)
        return 0;
    st->last_ms = now;

    re_snprintf(path, sizeof(path), "%s/frame_%04u.bmp", st->dir, ++st->nsaved);

    err = bmp_write(path, &st->rgb);
    if (err) {
        warning("cxdump: 写 %s 失败 (%d) —— 目录可能不存在或没权限\n",
                path, err);
        return err;
    }

    /* 第一帧必打, 之后每 25 张 (约 12s) 打一行, 别把日志刷爆.
     * fmt 打数字就行: 0 = YUV420P(I420), 也就是 avcodec 解码的输出格式 */
    if (!st->intro || (st->nsaved % 25) == 0) {
        info("cxdump: 收到视频 %u x %u fmt=%d, 第 %u 帧 -> %s\n",
             frame->size.w, frame->size.h, (int)frame->fmt,
             st->nframe, path);
        st->intro = true;
    }

    return 0;
}

static void dump_hide(struct vidisp_st *st)
{
    (void)st;
}

/* ------------------------------------------------------------------ */
/* 对外: 注册 / 注销                                                    */
/* ------------------------------------------------------------------ */
int cx_vidisp_register(void)
{
    int err;

    if (s_vd)
        return 0;

    err = vidisp_register(&s_vd, baresip_vidispl(), "cxdump",
                          dump_alloc, NULL, dump_disp, dump_hide);
    if (err) {
        s_vd = NULL;
        return err;
    }

    return 0;
}

void cx_vidisp_unregister(void)
{
    s_vd = mem_deref(s_vd);
}
