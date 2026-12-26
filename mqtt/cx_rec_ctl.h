/**
 * @file    cx_rec_ctl.h
 * @brief   录像参数控制面 (独立于 SIP / Paho)
 *
 * 保存后台通过 MQTT property/set 下发的录像参数:
 *   fps        1~30 整数, 1080p 上限 25
 *   resolution "320x180" / "640x360" / "1280x720" / "1920x1080"
 *   bitrate    64~4000 kbit/s 整数
 *   volume     0~100 整数, 麦克风采集增益 (ADC1 / amixer numid=11)
 *
 * 这里只做"控制面": 参数校验、保存、音量立即生效。
 * 本地录像链路(VI->VENC->MP4)尚未实现, 等它落地时在 CreateChn 前读
 * cx_rec_ctl_get() 取这些值; VENC 是建通道时定参, 运行中改不会生效,
 * 需要重启录制/重建 VENC 通道。
 */

#ifndef CX_REC_CTL_H
#define CX_REC_CTL_H

#ifdef __cplusplus
extern "C" {
#endif

#define CX_REC_OK        0
#define CX_REC_ERR_PARAM (-1)   /* 值不合法 / 超出范围 */
#define CX_REC_ERR_ALSA  (-2)   /* ALSA 麦克风控件不可用 */

/** 填默认值: 1080p / 25fps / 2500kbps / 麦克风 48% (raw 123 附近) */
void cx_rec_ctl_default(void);

/** 单项设置; value 里带不带 JSON 引号都可以。成功 0, 失败见错误码。 */
int cx_rec_ctl_set_fps(int fps);
int cx_rec_ctl_set_resolution(const char *value);
int cx_rec_ctl_set_bitrate(int kbps);
int cx_rec_ctl_set_volume(int pct);

/** 读快照, 任意参数可传 NULL */
void cx_rec_ctl_get(unsigned *w, unsigned *h, unsigned *fps,
                    unsigned *kbps, int *volume_pct);

/** 读当前麦克风采集音量百分比; ALSA 不可用时返回负数 */
int  cx_rec_ctl_volume_percent(void);

/** 最近一次错误说明 */
const char *cx_rec_ctl_last_error(void);

#ifdef __cplusplus
}
#endif

#endif /* CX_REC_CTL_H */
