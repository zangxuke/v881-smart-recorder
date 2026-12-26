/**
 * @file    cx_sip_mpp.h
 * @brief   全志 MPP 摄像头取流接入 (板端专用, PC 上自动退化为空实现).
 *
 * 板子上没有 /dev/video0 这种"拿来就能读"的 V4L2 节点, 摄像头走的是
 * MPP 的 VI(ISP 出图) -> VENC(硬编 H.264) 通路。baresip 自带的 v4l2
 * 模块在这种板子上打不开, avcodec 的软件编码在 512MB / RISC-V 上也撑不住,
 * 所以这里自己实现一个 baresip 视频源, 把 VENC 出来的 H.264 裸流
 * 直接交给 baresip 的 RTP 打包器 —— 全程不重新编码。
 *
 * 前提: 编译时定义 CX_WITH_MPP, 并链接 libaw_mpp 等全志库 (见 Makefile).
 */

#ifndef CX_SIP_MPP_H
#define CX_SIP_MPP_H

#ifdef __cplusplus
extern "C" {
#endif

/**
 * 注册内建视频源 "mpp" 和配套的 H264 透传编码器.
 *
 * 必须在 baresip 起来之后、通话之前调用一次 (cx_sip 内部已代劳:
 * 配置里 video_src="mpp" 时自动调用)。注册之后:
 *   - SDP 里报的是 H264/90000, packetization-mode=1;
 *   - 通话建立时 MPP 自动 VI+VENC 起流, 挂断时自动停流;
 *   - 不加载 avcodec / v4l2。
 *
 * @return 0 成功; 负数失败 (errno), 未编译 MPP 支持时返回 -11 (ENOTSUP 语义)
 */
int cx_mpp_register(void);

/** 1 = 本构建带 MPP 支持; 0 = PC 构建, 只能走 v4l2/avcodec */
int cx_mpp_available(void);

/**
 * 摘掉 mpp 视频源和 H264 编码器.
 * 必须在 baresip_close() 之前调 (收尾顺序见 cx_sip.c: core_teardown)。
 */
void cx_mpp_unregister(void);

/**
 * 请求编码器立刻产一个 IDR。对端发 PLI/FIR 或丢包严重时调。
 * 没有活动视频源时什么都不做。
 */
void cx_mpp_request_idr(void);

/** 1 = 当前有活动的 MPP 取流会话 */
int cx_mpp_is_active(void);

/**
 * 取累计发送统计 (跨通话累计, 不清零); 供心跳/状态上报用.
 * 任意线程可调 (只读快照)。PC 构建下全部返回 0。
 * @param frames 已送出帧数, 可传 NULL
 * @param fps    自首帧起的平均帧率, 可传 NULL
 * @param kbps   自首帧起的平均码率, 可传 NULL
 */
void cx_mpp_stats(unsigned *frames, double *fps, unsigned *kbps);

/* ------------------------------------------------------------------ */
/* 摄像头归属 (两条链路互斥的落点)                                      */
/* ------------------------------------------------------------------ */
/* 板子只有一颗摄像头, 实时通话(A) 与本地录像(B) 不能同时开 VI。
 * 本阶段只做 A, 但归属已经做成显式的: A 在 vidsrc alloc 时 acquire,
 * 挂断时 release; B 将来起来时先 acquire(CX_CAM_USER_REC), 拿不到就等下一轮。
 * 这样"互斥"是代码保证的, 不依赖调用方自觉。 */
enum {
    CX_CAM_FREE     = 0,
    CX_CAM_USER_SIP = 1,   /* 链路 A: 实时通话 */
    CX_CAM_USER_REC = 2,   /* 链路 B: 本地录像 (本阶段未实现) */
};

/** 占摄像头。@return 0 成功; EBUSY = 已被另一条链路占用 */
int  cx_cam_acquire(int user);

/** 释放摄像头。只有持有者调用才生效 (防止误释放别人的) */
void cx_cam_release(int user);

/** 当前持有者: CX_CAM_FREE / CX_CAM_USER_xxx */
int  cx_cam_owner(void);

#ifdef __cplusplus
}
#endif

#endif /* CX_SIP_MPP_H */
