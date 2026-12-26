/**
 * @file    wav2amr.c
 * @brief   独立小工具: 把一个 wav 转成 AMR-NB 文件 (复用 cx_amr_enc).
 *
 * 用途:
 *   1. 批量生成演示音频 (先把文本合成成 wav, 再转 amr);
 *   2. 手里已有录音想转成 amr 时也能直接用.
 *
 * 用法:
 *      wav2amr <in.wav> <out.amr>
 *
 * 限制: 只支持 PCM wav (8bit / 16bit), 采样率必须是 8000 或 16000
 *       (16000 时内部走 15 阶 FIR 抗混叠降采样); 多声道会先混成单声道.
 */

#include "cx_amr_enc.h"

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static uint32_t rd_u32(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static uint16_t rd_u16(const uint8_t *p)
{
    return (uint16_t)((uint16_t)p[0] | ((uint16_t)p[1] << 8));
}

static int write_frame(const uint8_t *frame, uint32_t len, void *user)
{
    FILE *fp = (FILE *)user;

    return (fwrite(frame, 1, (size_t)len, fp) == (size_t)len) ? 0 : -1;
}

int main(int argc, char **argv)
{
    FILE     *fp;
    uint8_t  *raw;
    long      sz;
    uint8_t  *data = NULL;
    uint32_t  data_bytes = 0;
    int       channels = 1;
    int       rate = 0;
    int       bits = 16;
    int       fmt_ok = 0;
    size_t    pos;
    size_t    frames;
    size_t    i;
    int16_t  *pcm;
    cx_amr_enc_t *enc;
    FILE     *out;

    if (argc < 3) {
        printf("用法: %s <in.wav> <out.amr>\n", argv[0]);
        return 2;
    }

    fp = fopen(argv[1], "rb");
    if (fp == NULL) {
        printf("打不开 %s\n", argv[1]);
        return 1;
    }
    if ((fseek(fp, 0, SEEK_END) != 0) || ((sz = ftell(fp)) < 44)) {
        printf("%s 太小\n", argv[1]);
        fclose(fp);
        return 1;
    }
    rewind(fp);
    raw = (uint8_t *)malloc((size_t)sz);
    if ((raw == NULL) || (fread(raw, 1, (size_t)sz, fp) != (size_t)sz)) {
        printf("读 %s 失败\n", argv[1]);
        free(raw);
        fclose(fp);
        return 1;
    }
    fclose(fp);

    if ((memcmp(raw, "RIFF", 4) != 0) || (memcmp(raw + 8, "WAVE", 4) != 0)) {
        printf("%s 不是 wav\n", argv[1]);
        free(raw);
        return 1;
    }

    pos = 12;
    while (pos + 8 <= (size_t)sz) {
        const uint8_t *id = raw + pos;
        uint32_t clen = rd_u32(raw + pos + 4);

        if ((size_t)clen > (size_t)sz - (pos + 8)) {
            break;
        }
        if (memcmp(id, "fmt ", 4) == 0) {
            if (clen >= 16) {
                int tag = (int)rd_u16(raw + pos + 8);
                channels = (int)rd_u16(raw + pos + 10);
                rate     = (int)rd_u32(raw + pos + 12);
                bits     = (int)rd_u16(raw + pos + 22);
                fmt_ok   = (tag == 1) || (tag == 0xFFFE);
            }
        } else if (memcmp(id, "data", 4) == 0) {
            data = raw + pos + 8;
            data_bytes = clen;
            break;
        }
        pos += 8 + clen + (clen & 1);
    }

    if (!fmt_ok || (data == NULL) || (channels <= 0) ||
        ((rate != 8000) && (rate != 16000)) || ((bits != 8) && (bits != 16))) {
        printf("不支持的 wav: rate=%d ch=%d bits=%d (需要 8000/16000, 8/16bit)\n",
               rate, channels, bits);
        free(raw);
        return 1;
    }

    frames = data_bytes / (size_t)((bits / 8) * channels);
    pcm = (int16_t *)malloc(frames * sizeof(int16_t));
    if (pcm == NULL) {
        free(raw);
        return 1;
    }
    for (i = 0; i < frames; i++) {
        long sum = 0;
        int  c;

        for (c = 0; c < channels; c++) {
            size_t idx = (i * (size_t)channels + (size_t)c) * (size_t)(bits / 8);

            if (bits == 16) {
                sum += (int16_t)rd_u16(data + idx);
            } else {
                sum += (long)((int)data[idx] - 128) * 256;
            }
        }
        pcm[i] = (int16_t)(sum / channels);
    }
    free(raw);

    out = fopen(argv[2], "wb");
    if (out == NULL) {
        printf("创建 %s 失败\n", argv[2]);
        free(pcm);
        return 1;
    }
    if (fwrite(cx_amr_file_header(), 1, CX_AMR_FILE_HDR_LEN, out) != CX_AMR_FILE_HDR_LEN) {
        fclose(out);
        free(pcm);
        return 1;
    }

    enc = cx_amr_enc_open(rate, write_frame, out);
    if (enc == NULL) {
        printf("编码器打开失败\n");
        fclose(out);
        free(pcm);
        return 1;
    }
    cx_amr_enc_feed(enc, (const uint8_t *)pcm, (uint32_t)(frames * sizeof(int16_t)));
    cx_amr_enc_flush(enc);
    if (cx_amr_enc_get_err(enc) != 0) {
        printf("写 amr 失败\n");
        cx_amr_enc_close(enc);
        fclose(out);
        free(pcm);
        return 1;
    }
    printf("%s -> %s : %u 帧, %.2f 秒\n", argv[1], argv[2],
           cx_amr_enc_frames(enc),
           (double)cx_amr_enc_frames(enc) * CX_AMR_FRAME_MS / 1000.0);
    cx_amr_enc_close(enc);
    fclose(out);
    free(pcm);
    return 0;
}
