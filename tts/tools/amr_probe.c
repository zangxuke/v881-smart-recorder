/**
 * @file    amr_probe.c
 * @brief   校验一个 .amr 文件是不是"真能播"的 AMR-NB:
 *          逐帧解析 RFC 4867 头 + 帧, 用 libtwamr 解码回 PCM, 统计时长/帧型/能量,
 *          可选导出 wav 供人耳确认.
 *
 * 用法:
 *      ./amr_probe out.amr                # 只体检
 *      ./amr_probe out.amr --wav out.wav  # 同时导出 8k/16bit/mono wav
 *
 * 为什么需要它: 生成端只保证"写进去了字节", 只有真的解码一遍才能证明
 *             帧边界、帧型、比特流没写错 (拿 VLC 放不出来时也好定位).
 */

#include "tw_amr.h"

#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define PROBE_MAX_FRAME 32

static void put_le16(uint8_t *p, uint16_t v)
{
    p[0] = (uint8_t)(v & 0xFF);
    p[1] = (uint8_t)((v >> 8) & 0xFF);
}

static void put_le32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)(v & 0xFF);
    p[1] = (uint8_t)((v >> 8) & 0xFF);
    p[2] = (uint8_t)((v >> 16) & 0xFF);
    p[3] = (uint8_t)((v >> 24) & 0xFF);
}

static int write_wav_header(FILE *fp, uint32_t data_bytes)
{
    uint8_t h[44];

    memset(h, 0, sizeof(h));
    memcpy(h + 0, "RIFF", 4);
    put_le32(h + 4, 36 + data_bytes);
    memcpy(h + 8, "WAVEfmt ", 8);
    put_le32(h + 16, 16);          /* fmt chunk size */
    put_le16(h + 20, 1);           /* PCM */
    put_le16(h + 22, 1);           /* mono */
    put_le32(h + 24, 8000);        /* sample rate */
    put_le32(h + 28, 8000 * 2);    /* byte rate */
    put_le16(h + 32, 2);           /* block align */
    put_le16(h + 34, 16);          /* bits */
    memcpy(h + 36, "data", 4);
    put_le32(h + 40, data_bytes);
    return (fwrite(h, 1, sizeof(h), fp) == sizeof(h)) ? 0 : -1;
}

int main(int argc, char **argv)
{
    const char *path = NULL;
    const char *wav_path = NULL;
    FILE       *fp;
    FILE       *wf = NULL;
    uint8_t     hdr[6];
    uint8_t     frame[PROBE_MAX_FRAME + 1];
    struct amr_decoder_state *dec;
    struct amr_param_frame    pf;
    int16_t     pcm[160];
    uint32_t    frames = 0;
    uint32_t    bad = 0;
    uint32_t    ft_hist[16];
    uint32_t    data_bytes = 0;
    int32_t     peak = 0;
    long long   sumsq = 0;
    int         i;

    for (i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--wav") == 0 && (i + 1) < argc) {
            wav_path = argv[++i];
        } else if (argv[i][0] == '-') {
            fprintf(stderr, "unknown option %s\n", argv[i]);
            return 2;
        } else if (path == NULL) {
            path = argv[i];
        }
    }
    if (path == NULL) {
        fprintf(stderr, "usage: %s <file.amr> [--wav out.wav]\n", argv[0]);
        return 2;
    }

    fp = fopen(path, "rb");
    if (fp == NULL) {
        fprintf(stderr, "open %s failed\n", path);
        return 2;
    }
    if ((fread(hdr, 1, sizeof(hdr), fp) != sizeof(hdr)) ||
        (memcmp(hdr, amr_file_header_magic, sizeof(hdr)) != 0)) {
        fprintf(stderr, "%s: bad AMR header (expect \"#!AMR\\n\")\n", path);
        fclose(fp);
        return 3;
    }

    if (wav_path != NULL) {
        wf = fopen(wav_path, "wb");
        if (wf == NULL) {
            fprintf(stderr, "create %s failed\n", wav_path);
            fclose(fp);
            return 2;
        }
        if (write_wav_header(wf, 0) != 0) {
            fclose(wf);
            fclose(fp);
            return 2;
        }
    }

    dec = amr_decoder_create();
    if (dec == NULL) {
        fprintf(stderr, "amr_decoder_create failed\n");
        if (wf) fclose(wf);
        fclose(fp);
        return 2;
    }

    memset(ft_hist, 0, sizeof(ft_hist));

    for (;;) {
        int fo = fgetc(fp);
        int extra;
        int ft;

        if (fo == EOF) {
            break;
        }
        extra = amr_ietf_grok_first_octet((uint8_t)fo);
        if (extra < 0) {
            bad++;
            break;
        }
        frame[0] = (uint8_t)fo;
        if (extra > 0) {
            if (fread(&frame[1], 1, (size_t)extra, fp) != (size_t)extra) {
                bad++;
                break;
            }
        }

        ft = (fo & 0x78) >> 3;
        if (ft < 16) {
            ft_hist[ft]++;
        }
        frames++;

        if (extra > 0) {
            int k;

            if (amr_frame_from_ietf(frame, &pf) != 0) {
                bad++;
                continue;
            }
            memset(pcm, 0, sizeof(pcm));
            amr_decode_frame(dec, &pf, pcm);
            /* 只有要导出 wav 时才写文件; 统计任何时候都要做 */
            if (wf != NULL) {
                if (fwrite(pcm, 1, sizeof(pcm), wf) != sizeof(pcm)) {
                    fprintf(stderr, "wav write failed\n");
                    break;
                }
                data_bytes += (uint32_t)sizeof(pcm);
            }
            for (k = 0; k < 160; k++) {
                int32_t v = pcm[k];
                sumsq += (long long)v * v;
                if (v > peak)  peak = v;
                if (-v > peak) peak = -v;
            }
        }
    }

    fclose(fp);

    if (wf != NULL) {
        /* 回填 wav 头 */
        if (fseek(wf, 0, SEEK_SET) == 0) {
            (void)write_wav_header(wf, data_bytes);
        }
        fclose(wf);
    }

    {
        double dur = (double)frames * 0.02;
        double rms = (frames > 0) ? sqrt((double)sumsq / ((double)frames * 160.0)) : 0.0;
        int j;

        printf("file      : %s\n", path);
        printf("frames    : %u (%.2f s)\n", frames, dur);
        printf("bad       : %u\n", bad);
        printf("frame type: ");
        for (j = 0; j < 9; j++) {
            if (ft_hist[j] > 0) {
                printf("FT%d=%u ", j, ft_hist[j]);
            }
        }
        if (ft_hist[15] > 0) {
            printf("NO_DATA=%u", ft_hist[15]);
        }
        printf("\n");
        printf("peak      : %d\n", peak);
        printf("rms       : %.0f\n", rms);
        if (wav_path != NULL) {
            printf("wav       : %s (%.2f s)\n", wav_path, dur);
        }
        if ((frames == 0) || (bad != 0)) {
            return 4;
        }
        if (peak == 0) {
            printf("warning   : 全静音, 引擎可能没真的合成\n");
            return 5;
        }
    }
    return 0;
}
