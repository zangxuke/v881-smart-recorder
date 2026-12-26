/**
 * @file    cx_sip_vneg.h
 * @brief   SDP 视频参数协商: 把对端"想要什么画面"翻译成编码器参数.
 *
 * 背景: 板子的分辨率/帧率/码率原来是启动参数里写死的 (-g / -f / -Y 的第四段),
 * 对端 SDP 里说什么都不起作用。这里把"听对端的"补齐, 每次通话建立前从对端
 * SDP 读三样东西:
 *
 *   分辨率  a=imageattr (RFC 6236) 里 recv 方向的集合;
 *           对端没写 imageattr 时退而看 H.264 fmtp 的 max-fs;
 *   帧率    a=framerate (RFC 4566), 再用 fmtp 的 max-mbps 压一道;
 *   码率    b=AS (RFC 4566, kbit/s) 或 b=TIAS (RFC 3890, bit/s)。
 *
 * 自有客户端还可以用一条自定义属性一次点名三项:
 *   a=x-cx-video:1280x720@15/1200
 * 优先级最高, 标准客户端不会发, 对别人无影响 (解析在 cx_sip.c)。
 *
 * SDP 里的值只当"意向/上限", 最终一定收敛到本机范围:
 *   - 分辨率吸附到标准阶梯 (320x180 ... 1920x1080), 不会出 1234x567 这种;
 *   - 帧率 1~30, 且 1080p 压到 25 (板子现行能力);
 *   - 码率 64~4000 kbps; 对端明确给了就照它, 没给时按 ~0.05 bpp 估,
 *     配置默认值只在 0.01~0.15 bpp 这个合理区间内沿用。
 * 对端什么都没说 = 用启动参数里的默认值, 也就是原来的行为, 零回归。
 *
 * 注意 H.264 level: 720p 及以下按 3.1 (profile-level-id=42e01f),
 * 1080p 按 4.0 (42e028), 由编码尺寸自动选 (见 cx_sip_mpp.c 的
 * h264_level_for)。level 3.1 的 MaxFS 只有 3600 宏块, 装不下 1080p。
 *
 * 范围可以用环境变量改, 不用重编:
 *   CX_VID_MIN_SIZE=320x180  CX_VID_MAX_SIZE=1920x1080
 *   CX_VID_MIN_FPS=1         CX_VID_MAX_FPS=30
 *   CX_VID_MIN_KBPS=64       CX_VID_MAX_KBPS=4000
 *
 * 联调时还能用 CX_VID_REQ="1280x720@15/1200" 假装对端提了这个要求 —— 用来在
 * 对端不会发 imageattr 的情况下验证整条链路 (日志里会标明来源是强制值)。
 */

#ifndef CX_SIP_VNEG_H
#define CX_SIP_VNEG_H

#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

/** 一路视频参数; 字段为 0 表示"这一项没说" */
typedef struct {
    unsigned w, h;      /* 分辨率 (像素) */
    double   fps;       /* 帧率 */
    unsigned kbps;      /* 编码目标码率 (kbit/s) */
} cx_vneg_t;

/* ------------------------------------------------------------------ */
/* 解析 (纯字符串, 不依赖 baresip, 可单独测)                             */
/* ------------------------------------------------------------------ */

/**
 * 解析一条 imageattr 的内容 (冒号后面那部分, 例如
 * "96 send [x=1280,y=720] recv [x=[320:1920],y=[240:1080]]")。
 *
 * 只认 recv 方向: 那是"对端能收什么尺寸"。send 方向是"对端要发什么",
 * 和我们发什么无关, 拿它当目标会把 PC 自己摄像头的分辨率套到板子上。
 *
 * @param val 属性值 (可含 payload type 前缀)
 * @param pt  我们的 H.264 payload type; 0 = 不校验
 * @param req 输出: 只填 w/h, 已有的 fps/kbps 不动
 * @return 1 = 取到了尺寸; 0 = 没提到/不是这一路/只有通配
 */
int cx_vneg_parse_imageattr(const char *val, unsigned pt, cx_vneg_t *req);

/**
 * 解析 H.264 fmtp 里的 max-fs / max-mbps (RFC 6184 8.2.1)。
 * max-fs 是"最大帧尺寸, 以宏块计", 换算成阶梯上能放下的最大分辨率。
 *
 * @param fmtp    fmtp 内容, 例如 "packetization-mode=1;max-fs=3600;max-mbps=108000"
 * @param req     输出: 可能填 w/h; 已有的字段不动
 * @param max_mbps 输出: max-mbps 原值 (宏块/秒), 0 = 没写
 * @return 被识别出来的字段个数
 */
int cx_vneg_parse_fmtp(const char *fmtp, cx_vneg_t *req, unsigned *max_mbps);

/**
 * 解析 a=framerate 的值 (可能是 "15" 或 "15.00")。
 * @return 1 = 有效; 0 = 不是数字/<=0
 */
int cx_vneg_parse_framerate(const char *val, double *fps);

/* ------------------------------------------------------------------ */
/* 收敛                                                                */
/* ------------------------------------------------------------------ */

/** 取本机范围 (默认值 + CX_VID_* 环境变量覆盖) */
void cx_vneg_range(cx_vneg_t *min, cx_vneg_t *max);

/** 把任意分辨率吸附到标准阶梯上; 返回 1 = 改过 */
int cx_vneg_snap(unsigned *w, unsigned *h);

/**
 * 把"对端请求"收敛成"本机要用的参数"。
 *
 * @param req      对端请求 (字段可为 0)
 * @param def      本机默认值 (启动参数), 对端没说的项用它
 * @param min,max  范围 (cx_vneg_range)
 * @param max_mbps fmtp 的 max-mbps, 0 = 没有; 用来再压一次帧率
 * @param out      结果
 */
void cx_vneg_resolve(const cx_vneg_t *req, const cx_vneg_t *def,
                     const cx_vneg_t *min, const cx_vneg_t *max,
                     unsigned max_mbps, cx_vneg_t *out);

/* ------------------------------------------------------------------ */
/* 本次通话的目标 (cx_sip.c 在 SDP 事件里写, MPP 在 alloc 时读)          */
/* ------------------------------------------------------------------ */

/** 记录本次通话要用的参数; src 是给人看的来源说明, 会原样进日志 */
void cx_vneg_set_target(const cx_vneg_t *v, const char *src);

/** 取目标; 没有设置过返回 1 (此时调用方应保持自己的默认值) */
int  cx_vneg_get_target(cx_vneg_t *v, char *src, size_t sz);

/** 通话结束/未协商时清掉, 免得上一次的参数漏到下一次 */
void cx_vneg_clear_target(void);

/** 配置的默认画面尺寸 (对端什么都不提时我们会编多大)。
 *  主动呼出的 INVITE 里 H.264 level 要按它声明, 而不是按能力上限 ——
 *  否则 720p 的设备会被标成 level 4.0。传 0 等于"没配置", 调用方回退到上限。 */
void cx_vneg_set_default_size(unsigned w, unsigned h);
void cx_vneg_default_size(unsigned *w, unsigned *h);

#ifdef __cplusplus
}
#endif

#endif /* CX_SIP_VNEG_H */
