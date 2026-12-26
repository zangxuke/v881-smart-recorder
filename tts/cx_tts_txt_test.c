/**
 * @file    cx_tts_txt_test.c
 * @brief   cx_tts_file 的命令行入口: txt -> amr (可顺带转 wav / 播放).
 *
 * 用法:
 *      cx_tts_txt_test <in.txt> [out.amr] [选项]
 *
 * 常用:
 *      cx_tts_txt_test samples/zh.txt out.amr -v
 *      cx_tts_txt_test samples/zh.txt out.amr --speed 50 --volume 120
 *      cx_tts_txt_test samples/zh.txt out.amr --wav out.wav --play
 *      cx_tts_txt_test samples/zh_gbk.txt --detect
 */

#include "cx_tts_file.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/stat.h>

/* 没给输出名时, 按输入文件名派生: samples/zh.txt -> zh.amr (放当前目录) */
static void default_out_name(const char *txt, char *buf, size_t n)
{
    const char *base = strrchr(txt, '/');
    char        stem[256];
    const char *dot;
    size_t      len;

    base = (base != NULL) ? (base + 1) : txt;
    snprintf(stem, sizeof(stem), "%s", base);
    dot = strrchr(stem, '.');
    if ((dot != NULL) && (dot != stem)) {
        stem[dot - stem] = '\0';
    }
    len = strlen(stem);
    if (len == 0) {
        snprintf(buf, n, "out.amr");
    } else {
        snprintf(buf, n, "%s.amr", stem);
    }
}

/* 打完显示最终文件的确切位置, 免得找不到 */
static void show_out_file(const char *path)
{
    char        cwd[1024];
    struct stat sb;

    if (path[0] == '/') {
        printf("  文件: %s\n", path);
    } else if (getcwd(cwd, sizeof(cwd)) != NULL) {
        printf("  文件: %s/%s\n", cwd, path);
    }
    if (stat(path, &sb) == 0) {
        printf("  大小: %ld 字节\n", (long)sb.st_size);
    }
}

static void usage(const char *prog)
{
    printf("用法: %s <in.txt> [out.amr] [选项]\n", prog);
    printf("\n");
    printf("  不写 out.amr 时, 按输入名生成到当前目录: samples/zh.txt -> zh.amr\n");
    printf("\n");
    printf("  --speed <n>        语速 -100~+100 (%%), 默认 0\n");
    printf("  --volume <n>       音量 0~200, 0=引擎默认\n");
    printf("  --pitch <n>        音高 0~99, 0=引擎默认\n");
    printf("  --lang <v>         auto|zh|en|mix, 默认 auto\n");
    printf("  --enc <v>          auto|utf8|gb2312|gbk (gb2312 与 gbk 解码路径相同)\n");
    printf("  --gap <ms>         句间静音, 默认 0\n");
    printf("  --chunk <bytes>    单句字节上限, 默认 300\n");
    printf("  --engine <cmd>     合成引擎: edge | espeak-ng | ..., 默认自动 (先 edge)\n");
    printf("  --no-stub          没装引擎时直接报错, 不用假引擎顶替\n");
    printf("  --wav <path>       生成后额外导出 wav\n");
    printf("  --play             生成后播放\n");
    printf("  --detect           只探测编码/语言, 不合成\n");
    printf("  -v, --verbose      打印过程日志\n");
    printf("  -h, --help         显示本帮助\n");
    printf("\n");
    printf("引擎: 自动先试 edge (中文清晰, 需 python3 + edge-tts + ffmpeg, 要联网),\n");
    printf("      不通再退 espeak-ng (纯离线, 机械音, 中文听不清字), 都没有则用假引擎.\n");
    printf("      --engine edge 可强制走 edge.\n");
}

static int parse_lang(const char *s)
{
    if (strcmp(s, "zh") == 0) {
        return CX_TTSF_LANG_ZH;
    }
    if (strcmp(s, "en") == 0) {
        return CX_TTSF_LANG_EN;
    }
    if ((strcmp(s, "mix") == 0) || (strcmp(s, "zh_en") == 0)) {
        return CX_TTSF_LANG_ZH_EN;
    }
    return CX_TTSF_LANG_AUTO;
}

static int parse_enc(const char *s)
{
    if ((strcmp(s, "utf8") == 0) || (strcmp(s, "utf-8") == 0)) {
        return CX_TTSF_ENC_UTF8;
    }
    if ((strcmp(s, "gb2312") == 0) || (strcmp(s, "euc-cn") == 0) ||
        (strcmp(s, "ansi") == 0)) {
        return CX_TTSF_ENC_GB2312;
    }
    if ((strcmp(s, "gbk") == 0) || (strcmp(s, "gb18030") == 0)) {
        return CX_TTSF_ENC_GBK;
    }
    return CX_TTSF_ENC_AUTO;
}

int main(int argc, char **argv)
{
    const char     *txt = NULL;
    const char     *amr = NULL;
    const char     *wav = NULL;
    char            amr_buf[300];
    cx_ttsf_cfg_t   cfg;
    cx_ttsf_stat_t  st;
    int             do_play = 0;
    int             do_detect = 0;
    int             rc;
    int             i;

    cx_ttsf_cfg_default(&cfg);
    memset(&st, 0, sizeof(st));

    for (i = 1; i < argc; i++) {
        const char *a = argv[i];

        if ((strcmp(a, "-h") == 0) || (strcmp(a, "--help") == 0)) {
            usage(argv[0]);
            return 0;
        } else if ((strcmp(a, "-v") == 0) || (strcmp(a, "--verbose") == 0)) {
            cfg.verbose = 1;
        } else if (strcmp(a, "--play") == 0) {
            do_play = 1;
        } else if (strcmp(a, "--detect") == 0) {
            do_detect = 1;
        } else if (strcmp(a, "--no-stub") == 0) {
            cfg.allow_stub = 0;
        } else if ((strcmp(a, "--speed") == 0) && (i + 1 < argc)) {
            cfg.speed = atoi(argv[++i]);
        } else if ((strcmp(a, "--volume") == 0) && (i + 1 < argc)) {
            cfg.volume = atoi(argv[++i]);
        } else if ((strcmp(a, "--pitch") == 0) && (i + 1 < argc)) {
            cfg.pitch = atoi(argv[++i]);
        } else if ((strcmp(a, "--gap") == 0) && (i + 1 < argc)) {
            cfg.gap_ms = atoi(argv[++i]);
        } else if ((strcmp(a, "--chunk") == 0) && (i + 1 < argc)) {
            cfg.chunk_bytes = atoi(argv[++i]);
        } else if ((strcmp(a, "--lang") == 0) && (i + 1 < argc)) {
            cfg.lang = parse_lang(argv[++i]);
        } else if ((strcmp(a, "--enc") == 0) && (i + 1 < argc)) {
            cfg.enc = parse_enc(argv[++i]);
        } else if ((strcmp(a, "--engine") == 0) && (i + 1 < argc)) {
            cfg.engine_cmd = argv[++i];
        } else if ((strcmp(a, "--wav") == 0) && (i + 1 < argc)) {
            wav = argv[++i];
        } else if (a[0] == '-') {
            fprintf(stderr, "未知选项: %s\n", a);
            usage(argv[0]);
            return 2;
        } else if (txt == NULL) {
            txt = a;
        } else if (amr == NULL) {
            amr = a;
        } else {
            fprintf(stderr, "多余的参数: %s\n", a);
            return 2;
        }
    }

    if (txt == NULL) {
        usage(argv[0]);
        return 2;
    }

    if (do_detect) {
        int          lang = 0;
        int          enc = 0;
        unsigned int chars = 0;

        rc = cx_ttsf_detect(txt, &lang, &enc, &chars);
        printf("文件: %s\n", txt);
        printf("  编码: %s\n",
               (enc == CX_TTSF_ENC_UTF8) ? "UTF-8"
                                         : (enc == CX_TTSF_ENC_GB2312) ? "GB2312" : "GBK");
        printf("  语言: %s\n", (lang == CX_TTSF_LANG_ZH) ? "中文" :
                               (lang == CX_TTSF_LANG_EN) ? "英文" : "中英混排");
        printf("  字数: %u\n", chars);
        printf("RESULT rc=%d chars=%u lang=%d enc=%d\n", rc, chars, lang, enc);
        return (rc == CX_TTSF_OK) ? 0 : 1;
    }

    if (amr == NULL) {
        default_out_name(txt, amr_buf, sizeof(amr_buf));
        amr = amr_buf;
    }

    printf("== 合成 ==\n");
    printf("  输入: %s\n", txt);
    printf("  输出: %s\n", amr);
    printf("  语速: %+d%%   音量: %d   音高: %d\n", cfg.speed, cfg.volume, cfg.pitch);

    rc = cx_ttsf_txt_to_amr(txt, amr, &cfg, &st);

    printf("  编码: %s   语言: %s\n",
           (st.enc_used == CX_TTSF_ENC_UTF8) ? "UTF-8" : "GBK",
           (st.lang_used == CX_TTSF_LANG_ZH) ? "中文" :
           (st.lang_used == CX_TTSF_LANG_EN) ? "英文" : "中英混排");
    printf("  引擎: %s (%s)\n", st.engine[0] ? st.engine : "?",
           st.engine_real ? "真人声" : "假引擎-提示音");
    printf("  句数: %u   帧数: %u   时长: %.2f 秒\n",
           st.utt_cnt, st.frame_cnt, st.dur_ms / 1000.0);
    printf("  PCM : %u 字节   耗时: %u ms\n", st.pcm_bytes, st.gen_ms);
    printf("  结果: %d (%s)\n", rc, cx_ttsf_strerror(rc));
    printf("RESULT rc=%d utt=%u frames=%u dur_ms=%u chars=%u pcm=%u engine_real=%d\n",
           rc, st.utt_cnt, st.frame_cnt, st.dur_ms, st.txt_chars,
           st.pcm_bytes, st.engine_real);

    if (rc != CX_TTSF_OK) {
        return 1;
    }

    show_out_file(amr);

    if (!st.engine_real) {
        printf("\n!! 本次生成的是提示音, 不是人声 —— 机器上没有 espeak-ng/espeak.\n"
               "   装一个再重跑: sudo apt install espeak-ng\n"
               "   (上面那行 \"引擎:\" 显示 stub 就说明走的是假引擎)\n");
    }

    if (wav != NULL) {
        printf("== 导出 WAV ==\n");
        rc = cx_ttsf_amr_to_wav(amr, wav);
        printf("  %s -> %s : %d (%s)\n", amr, wav, rc, cx_ttsf_strerror(rc));
        printf("RESULT_WAV rc=%d\n", rc);
        if (rc != CX_TTSF_OK) {
            return 1;
        }
    }

    if (do_play) {
        printf("== 播放 ==\n");
        rc = cx_ttsf_play_amr(amr, 0);
        printf("  播放结果: %d (%s)\n", rc, cx_ttsf_strerror(rc));
        printf("RESULT_PLAY rc=%d\n", rc);
        if (rc != CX_TTSF_OK) {
            return 1;
        }
    }
    return 0;
}
