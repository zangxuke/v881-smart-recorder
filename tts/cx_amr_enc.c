/**
 * @file    cx_amr_enc.c
 * @brief   PCM(8k/16k, 16bit, mono) -> AMR-NB MR475 编码器封装.
 *
 * 实现要点:
 *   - 编码器来自 libtwamr, 调用序列与 cx_tracker_app/user/cx_amr_enc.c 保持一致:
 *     amr_encoder_create(dtx=0, vad2=0) -> amr_encode_frame(MR475) -> amr_frame_to_ietf
 *     dtx=0 时帧型恒为 TX_SPEECH_GOOD, 每帧恒 13 字节, 解码端(含 qcm_aud_play_file)
 *     兼容性最好.
 *   - 16k -> 8k: 15 阶 FIR 低通(fc≈3.4kHz, Hann 窗, Q14 定点)后 2:1 抽取.
 *     比两点平均的抗混叠好很多(4kHz 以上衰减 >12dB, 5k 处 -33dB), 语音齿音不发毛.
 *   - 编码器本身不带缓冲, 这里维护 160 样本(20ms)累积; 输入字节流长度任意,
 *     奇数尾字节与半个抽取对都会留到下一次调用.
 */

#include "cx_amr_enc.h"
#include "tw_amr.h"

#include <stdlib.h>
#include <string.h>

#define CX_AMR_ACC_SAMPLES 160 /* 20ms @ 8kHz */
#define CX_AMR_DL_LEN      16  /* 15 阶 FIR, 用 16 做环形下标(2 的幂) */

/* 15 阶低通, fs=16k, fc=3.4k, Hann 窗, Q14. DC 增益 = 16383/16384 ≈ 1.0 */
static const int32_t s_fir_q14[15] = {
    0, 43, 75, -412, -811, 964, 4838, 6989, 4838, 964, -811, -412, 75, 43, 0
};

static const uint8_t s_amr_hdr[CX_AMR_FILE_HDR_LEN] = { '#', '!', 'A', 'M', 'R', '\n' };

struct cx_amr_enc
{
    struct amr_encoder_state *enc;
    struct amr_param_frame    frame;

    int16_t  acc[CX_AMR_ACC_SAMPLES]; /* 8k 样本累积 */
    uint16_t cnt;

    int16_t  dl[CX_AMR_DL_LEN]; /* 降采样前 FIR 延迟线 */
    uint8_t  dpos;
    uint8_t  phase; /* 16k->8k 抽取相位 */

    uint8_t  carry;
    uint8_t  has_carry;

    int      src_rate;
    uint32_t frames;
    int      err;

    cx_amr_frame_cb cb;
    void           *user;

    uint8_t out[CX_AMR_FRAME_BYTES];
};

const uint8_t *cx_amr_file_header(void)
{
    return s_amr_hdr;
}

/* 编码一帧并回调输出 */
static void cx_amr_encode_one(cx_amr_enc_t *e)
{
    unsigned n;

    if ((e == NULL) || (e->enc == NULL)) {
        return;
    }

    amr_encode_frame(e->enc, MR475, e->acc, &e->frame);
    n = amr_frame_to_ietf(&e->frame, e->out);
    if (n == CX_AMR_FRAME_BYTES) {
        e->frames++;
        if ((e->cb != NULL) && (e->err == 0)) {
            if (e->cb(e->out, (uint32_t)n, e->user) != 0) {
                e->err = 1;
            }
        }
    }
}

/* 把一个 8k 样本放进累积缓冲, 满了就编码 */
static void cx_amr_push8k(cx_amr_enc_t *e, int16_t s)
{
    e->acc[e->cnt++] = s;
    if (e->cnt >= CX_AMR_ACC_SAMPLES) {
        e->cnt = 0;
        cx_amr_encode_one(e);
    }
}

/* 15 阶 FIR, 返回滤波后的样本 (Q14 定点, int32 累加不溢出: Σ|h|≈1.3) */
static int16_t cx_amr_fir(const cx_amr_enc_t *e)
{
    int32_t  acc = 0;
    uint8_t  i;
    /* dpos 指向"16 个样本前"的那个槽, +1 起才是最近 15 个样本的时间顺序 */
    uint8_t  idx = (uint8_t)((e->dpos + 1) & (CX_AMR_DL_LEN - 1));

    for (i = 0; i < 15; i++) {
        acc += s_fir_q14[i] * (int32_t)e->dl[idx];
        idx = (uint8_t)((idx + 1) & (CX_AMR_DL_LEN - 1));
    }
    acc >>= 14;
    if (acc > 32767) {
        acc = 32767;
    } else if (acc < -32768) {
        acc = -32768;
    }
    return (int16_t)acc;
}

cx_amr_enc_t *cx_amr_enc_open(int src_rate, cx_amr_frame_cb cb, void *user)
{
    cx_amr_enc_t *e;

    if ((src_rate != 8000) && (src_rate != 16000)) {
        return NULL;
    }
    if (cb == NULL) {
        return NULL;
    }

    e = (cx_amr_enc_t *)calloc(1, sizeof(*e));
    if (e == NULL) {
        return NULL;
    }

    e->enc = amr_encoder_create(0, 0); /* dtx=0, vad2=0 */
    if (e->enc == NULL) {
        free(e);
        return NULL;
    }

    e->src_rate = src_rate;
    e->cb       = cb;
    e->user     = user;
    return e;
}

void cx_amr_enc_feed(cx_amr_enc_t *e, const uint8_t *pcm_le, uint32_t len)
{
    uint32_t i = 0;

    if ((e == NULL) || (pcm_le == NULL) || (len == 0) || (e->err != 0)) {
        return;
    }

    while (i < len) {
        int16_t smp;

        if (e->has_carry) {
            smp         = (int16_t)((uint16_t)e->carry | ((uint16_t)pcm_le[i] << 8));
            e->has_carry = 0;
            i++;
        } else {
            if ((i + 1) >= len) {
                e->carry     = pcm_le[i];
                e->has_carry = 1;
                break;
            }
            smp = (int16_t)((uint16_t)pcm_le[i] | ((uint16_t)pcm_le[i + 1] << 8));
            i += 2;
        }

        if (e->src_rate == 8000) {
            cx_amr_push8k(e, smp);
        } else {
            /* 16k: 先入延迟线, 每两个样本输出一个滤波结果 */
            e->dl[e->dpos] = smp;
            e->dpos        = (uint8_t)((e->dpos + 1) & (CX_AMR_DL_LEN - 1));

            if (e->phase != 0) {
                cx_amr_push8k(e, cx_amr_fir(e));
            }
            e->phase ^= 1u;
        }
    }
}

void cx_amr_enc_flush(cx_amr_enc_t *e)
{
    if ((e == NULL) || (e->enc == NULL) || (e->err != 0)) {
        return;
    }

    /* 半个 16k 抽取对: 只有一点时直接按 8k 样本送出 (尾部极短, 听不出来) */
    if ((e->src_rate == 16000) && (e->phase != 0)) {
        cx_amr_push8k(e, cx_amr_fir(e));
        e->phase = 0;
    }
    /* 奇数字节: 高字节按 0 补齐 */
    if (e->has_carry) {
        cx_amr_push8k(e, (int16_t)(uint8_t)e->carry);
        e->has_carry = 0;
    }
    /* 残余样本补零成一帧, 保证语音尾巴不被截断 */
    if (e->cnt > 0) {
        while (e->cnt < CX_AMR_ACC_SAMPLES) {
            e->acc[e->cnt++] = 0;
        }
        e->cnt = 0;
        cx_amr_encode_one(e);
    }
}

void cx_amr_enc_close(cx_amr_enc_t *e)
{
    if (e == NULL) {
        return;
    }
    cx_amr_enc_flush(e);
    if (e->enc != NULL) {
        free(e->enc);
        e->enc = NULL;
    }
    free(e);
}

uint32_t cx_amr_enc_frames(const cx_amr_enc_t *e)
{
    return (e != NULL) ? e->frames : 0;
}

int cx_amr_enc_get_err(const cx_amr_enc_t *e)
{
    return (e != NULL) ? e->err : -1;
}
