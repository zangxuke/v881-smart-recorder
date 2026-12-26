/**
 * @file    cx_amr_enc.h
 * @brief   PCM -> AMR-NB (MR475) 编码器封装, 供 TTS 合成结果落盘使用.
 *
 * 特点:
 *   1. 输入支持 16kHz 或 8kHz, 单声道, 16bit 小端字节流 (与 SDK 音频流一致);
 *      16k 输入时内部先做 15 阶 FIR 抗混叠低通再 2:1 抽取到 8k;
 *   2. 每 160 个 8k 样本 (20ms) 编一帧, 输出 RFC 4867 IF1 帧 (13 字节,
 *      ToC = 0x04 即 MR475 speech good), 与 .amr 文件体格式一致;
 *   3. 不做内部缓冲以外的拷贝, 无动态扩容; 只在调用者线程使用, 不加锁;
 *   4. 只依赖 libtwamr (gsm-codec-lib-r6), 与 cx_tracker_app 里 cx_amr_enc.c
 *      使用同一套 API: amr_encoder_create / amr_encode_frame / amr_frame_to_ietf.
 *
 * 典型用法:
 *
 *      static int on_frame(const uint8_t *f, uint32_t n, void *user) {
 *          return fwrite(f, 1, n, (FILE *)user) == n ? 0 : -1;
 *      }
 *      cx_amr_enc_t *e = cx_amr_enc_open(16000, on_frame, fp);
 *      cx_amr_enc_feed(e, pcm, pcm_len);   // 任意长度, 奇数尾字节自动并入下次
 *      cx_amr_enc_flush(e);                // 残余样本补零成最后一帧
 *      cx_amr_enc_close(e);
 */

#ifndef CX_AMR_ENC_H
#define CX_AMR_ENC_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* AMR-NB 文件头 (RFC 4867): "#!AMR\n" */
#define CX_AMR_FILE_HDR_LEN 6

/* MR475: 13 字节/帧, 20ms/帧 -> 650 字节/秒 */
#define CX_AMR_FRAME_BYTES  13
#define CX_AMR_FRAME_MS     20
#define CX_AMR_RATE         8000

/* 单帧输出回调. frame 指向内部缓冲, 回调返回非 0 视为写失败(编码器会记录,
 * 后续帧不再回调, 由 cx_amr_enc_get_err() 查询). */
typedef int (*cx_amr_frame_cb)(const uint8_t *frame, uint32_t len, void *user);

typedef struct cx_amr_enc cx_amr_enc_t;

/**
 * 打开编码器.
 * @param src_rate  输入 PCM 采样率, 只支持 8000 / 16000
 * @param cb        帧输出回调 (必填)
 * @param user      回调私有指针
 * @return 句柄, 失败返回 NULL
 */
cx_amr_enc_t *cx_amr_enc_open(int src_rate, cx_amr_frame_cb cb, void *user);

/**
 * 喂入 PCM (16bit 小端, 单声道). len 为字节数, 可为奇数 (尾字节留到下次).
 * 每凑满 20ms 自动编码并通过回调输出.
 */
void cx_amr_enc_feed(cx_amr_enc_t *e, const uint8_t *pcm_le, uint32_t len);

/** 把残余样本 (<20ms) 补零编成最后一帧并输出, 复位累积状态. */
void cx_amr_enc_flush(cx_amr_enc_t *e);

/** 关闭并释放 (内部会 flush 一次, 可重复调用). */
void cx_amr_enc_close(cx_amr_enc_t *e);

/** 已输出的帧数 (每帧 20ms). */
uint32_t cx_amr_enc_frames(const cx_amr_enc_t *e);

/** 是否发生过回调写失败. 0=正常, 非 0=失败. */
int cx_amr_enc_get_err(const cx_amr_enc_t *e);

/** AMR-NB 文件头指针 (6 字节, "#!AMR\n"). */
const uint8_t *cx_amr_file_header(void);

#ifdef __cplusplus
}
#endif

#endif /* CX_AMR_ENC_H */
