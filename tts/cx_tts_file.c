/**
 * @file    cx_tts_file.c
 * @brief   文本文件 -> AMR 语音文件 -> 可直接播放. 纯软件实现, 不依赖任何硬件.
 *
 * 数据流:
 *
 *   txt(UTF-8/GB2312/GBK) --按字符读--> 统一转 UTF-8 --> 按标点断句
 *        --> 每句按语种切段(中文/英文各用各的音色) --> 引擎合成 8k PCM
 *        --> AMR-NB(MR475) 编码 --> 写 .amr ("#!AMR\n" + 13B/20ms)
 *
 * 播放: 自带 AMR 解码 -> 临时 wav -> 交给系统播放器 (paplay/aplay/ffplay/play).
 */

#define _POSIX_C_SOURCE 200809L

#include "cx_tts_file.h"

#include "cx_amr_enc.h"
#include "cx_tts_engine.h"
#include "tw_amr.h"

#include <errno.h>
#include <iconv.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

/*===========================================================================
 *  常量与全局状态
 *===========================================================================*/
#define TTSF_READ_BUF   4096
#define TTSF_UTT_BUF    (CX_TTSF_CHUNK_MAX + 8)
#define TTSF_AMR_HDR    "#!AMR\n"

/* 断点类型 */
#define CHAR_NONE  0
#define CHAR_SOFT  1   /* 逗号/顿号/空格: 攒够一半就切 */
#define CHAR_HARD  2   /* 句号/问号/换行: 立即切 */

typedef struct {
    cx_ttsf_cfg_t  cfg;
    cx_ttsf_stat_t st;

    FILE          *amr;
    cx_amr_enc_t  *enc;
    iconv_t        cd;        /* GBK -> UTF-8, (iconv_t)-1 表示没打开 */

    int            busy;
    struct timespec t0;
} ttsf_ctx_t;

static ttsf_ctx_t g;

static int g_verbose;

#define LOG_I(...)  do { if (g_verbose) { fprintf(stdout, "[ttsf] " __VA_ARGS__); } } while (0)
#define LOG_E(...)  do { fprintf(stderr, "[ttsf] " __VA_ARGS__); } while (0)

static unsigned int now_ms(void)
{
    struct timespec ts;

    if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0) {
        return 0;
    }
    return (unsigned int)((ts.tv_sec - g.t0.tv_sec) * 1000u +
                          (unsigned int)((ts.tv_nsec - g.t0.tv_nsec) / 1000000));
}

/*===========================================================================
 *  文本字符级工具 (统一在 UTF-8 上工作)
 *===========================================================================*/

/* 解码一个 UTF-8 字符的码点, n 为字节数 */
static unsigned int utf8_cp(const uint8_t *c, int n)
{
    if (n == 1) {
        return c[0];
    }
    if (n == 2) {
        return ((unsigned int)(c[0] & 0x1F) << 6) | (c[1] & 0x3F);
    }
    if (n == 3) {
        return ((unsigned int)(c[0] & 0x0F) << 12) |
               ((unsigned int)(c[1] & 0x3F) << 6) | (c[2] & 0x3F);
    }
    return ((unsigned int)(c[0] & 0x07) << 18) |
           ((unsigned int)(c[1] & 0x3F) << 12) |
           ((unsigned int)(c[2] & 0x3F) << 6) | (c[3] & 0x3F);
}

/* 是否中日韩文字或全角标点 (用于判断该用中文音色) */
static int cp_is_cjk(unsigned int cp)
{
    if ((cp >= 0x4E00) && (cp <= 0x9FFF)) {
        return 1;   /* 常用汉字 */
    }
    if ((cp >= 0x3400) && (cp <= 0x4DBF)) {
        return 1;   /* 扩展 A */
    }
    if ((cp >= 0xF900) && (cp <= 0xFAFF)) {
        return 1;   /* 兼容汉字 */
    }
    if ((cp >= 0x3000) && (cp <= 0x303F)) {
        return 1;   /* 中文标点 */
    }
    if ((cp >= 0xFF00) && (cp <= 0xFF65)) {
        return 1;   /* 全角字符 */
    }
    return 0;
}

/* 英文/数字: 用英文音色 */
static int cp_is_latin(unsigned int cp)
{
    return ((cp >= 'a') && (cp <= 'z')) || ((cp >= 'A') && (cp <= 'Z')) ||
           ((cp >= '0') && (cp <= '9'));
}

/* 断点判定, 作用在 UTF-8 字节上 */
static int char_break(const uint8_t *c, int n)
{
    if (n == 1) {
        switch (c[0]) {
        case '\n':
        case '\r':
            return CHAR_HARD;
        case ' ':
        case '\t':
            return CHAR_SOFT;
        case '.':
        case '!':
        case '?':
        case ';':
            return CHAR_HARD;
        case ',':
        case ':':
            return CHAR_SOFT;
        default:
            return CHAR_NONE;
        }
    }
    if (n == 3) {
        /* 。 */
        if ((c[0] == 0xE3) && (c[1] == 0x80) && (c[2] == 0x82)) {
            return CHAR_HARD;
        }
        /* 、 ・ */
        if ((c[0] == 0xE3) && (c[1] == 0x80) && ((c[2] == 0x81) || (c[2] == 0x85))) {
            return CHAR_SOFT;
        }
        if ((c[0] == 0xEF) && (c[1] == 0xBC)) {
            /* ！ ？ ； —— 全角 */
            if ((c[2] == 0x81) || (c[2] == 0x9F) || (c[2] == 0x9B)) {
                return CHAR_HARD;
            }
            /* ， ： */
            if ((c[2] == 0x8C) || (c[2] == 0x9A)) {
                return CHAR_SOFT;
            }
        }
        return CHAR_NONE;
    }
    return CHAR_NONE;
}

static int char_is_space(const uint8_t *c, int n)
{
    return (n == 1) && ((c[0] == ' ') || (c[0] == '\t'));
}

/*===========================================================================
 *  文本读取: 任意编码 -> UTF-8
 *===========================================================================*/
typedef struct {
    FILE   *fp;
    int     enc;               /* CX_TTSF_ENC_UTF8 / _GBK */
    uint8_t buf[TTSF_READ_BUF];
    int     len;
    int     pos;
    int     eof;

    int     pushback[4];
    int     npush;
    int     skip_lf;

    uint8_t utt[TTSF_UTT_BUF];
    int     ulen;

    unsigned long bytes;
    unsigned int  chars;
} cx_txt_t;

static int txt_raw_getc(cx_txt_t *t)
{
    if (t->pos >= t->len) {
        size_t n;

        if (t->eof) {
            return -1;
        }
        n = fread(t->buf, 1, sizeof(t->buf), t->fp);
        if (n == 0) {
            t->eof = 1;
            return -1;
        }
        t->len = (int)n;
        t->pos = 0;
    }
    t->bytes++;
    return (int)t->buf[t->pos++];
}

static int txt_getc(cx_txt_t *t)
{
    if (t->npush > 0) {
        int c = t->pushback[0];

        t->pushback[0] = t->pushback[1];
        t->pushback[1] = t->pushback[2];
        t->pushback[2] = t->pushback[3];
        t->npush--;
        return c;
    }
    return txt_raw_getc(t);
}

static void txt_ungetc(cx_txt_t *t, int c)
{
    int i;

    if ((c < 0) || (t->npush >= 4)) {
        return;
    }
    for (i = t->npush; i > 0; i--) {
        t->pushback[i] = t->pushback[i - 1];
    }
    t->pushback[0] = c;
    t->npush++;
}

/* 双字节中文编码: GBK 与 GB2312 解码路径完全相同 (GB2312 是 GBK 的子集) */
static int enc_is_dbcs(int enc)
{
    return (enc == CX_TTSF_ENC_GBK) || (enc == CX_TTSF_ENC_GB2312);
}

/* 编码名, 只用于日志/回报 */
static const char *enc_name(int enc)
{
    if (enc == CX_TTSF_ENC_UTF8) {
        return "UTF-8";
    }
    return (enc == CX_TTSF_ENC_GB2312) ? "GB2312" : "GBK";
}

/* 双字节中文 -> UTF-8, 返回写入字节数, 失败返回 0 */
static int gbk_to_utf8(const uint8_t *in, int n, uint8_t *out, int out_cap)
{
    char  *ip;
    char  *op;
    size_t il;
    size_t ol;

    if (g.cd == (iconv_t)-1) {
        return 0;
    }
    ip = (char *)in;
    op = (char *)out;
    il = (size_t)n;
    ol = (size_t)out_cap;
    if (iconv(g.cd, &ip, &il, &op, &ol) == (size_t)-1) {
        /* 出错后必须重置, 否则后续转换都会失败 */
        (void)iconv(g.cd, NULL, NULL, NULL, NULL);
        return 0;
    }
    return (int)((size_t)out_cap - ol);
}

/**
 * 读一个字符, 统一输出为 UTF-8.
 * @return 写入 out 的字节数, 0 = EOF
 */
static int txt_read_char(cx_txt_t *t, uint8_t *out, int max)
{
    int c0 = txt_getc(t);
    int need;
    int i;
    int n = 0;

    if (c0 < 0) {
        return 0;
    }
    if (c0 < 0x80) {
        out[0] = (uint8_t)c0;
        t->chars++;
        return 1;
    }

    if (enc_is_dbcs(t->enc)) {
        int c1 = txt_getc(t);

        if (c1 < 0) {
            out[0] = '?';
            t->chars++;
            return 1;
        }
        {
            uint8_t raw[2];

            raw[0] = (uint8_t)c0;
            raw[1] = (uint8_t)c1;
            n = gbk_to_utf8(raw, 2, out, max);
        }
        if (n <= 0) {
            out[0] = '?';
            n = 1;
        }
        t->chars++;
        return n;
    }

    /* UTF-8 */
    out[0] = (uint8_t)c0;
    if ((c0 & 0xE0) == 0xC0) {
        need = 2;
    } else if ((c0 & 0xF0) == 0xE0) {
        need = 3;
    } else if ((c0 & 0xF8) == 0xF0) {
        need = 4;
    } else {
        t->chars++;
        return 1; /* 孤立续字节 */
    }
    if (need > max) {
        t->chars++;
        return 1;
    }
    n = 1;
    for (i = 1; i < need; i++) {
        int c = txt_getc(t);

        if ((c < 0) || ((c & 0xC0) != 0x80)) {
            txt_ungetc(t, c);
            break;
        }
        out[n++] = (uint8_t)c;
    }
    t->chars++;
    return n;
}

static void utt_reset(cx_txt_t *t)
{
    t->ulen = 0;
}

static void utt_append(cx_txt_t *t, const uint8_t *c, int n)
{
    if ((t->ulen + n) >= TTSF_UTT_BUF) {
        return;
    }
    memcpy(&t->utt[t->ulen], c, (size_t)n);
    t->ulen += n;
}

static void utt_trim(cx_txt_t *t)
{
    while ((t->ulen > 0) && (t->utt[t->ulen - 1] == ' ')) {
        t->ulen--;
    }
}

/*===========================================================================
 *  第一遍: 编码探测 + 语言统计
 *===========================================================================*/
static int txt_scan(const char *path, int *enc_out, unsigned int *cjk_out,
                    unsigned int *latin_out, unsigned long *bytes_out,
                    unsigned int *chars_out)
{
    FILE     *fp;
    uint8_t   buf[TTSF_READ_BUF];
    size_t    n;
    unsigned long total = 0;
    unsigned int cjk_utf8 = 0;
    unsigned int cjk_gbk = 0;
    unsigned int latin = 0;
    unsigned int chars = 0;
    int       need = 0;
    int       utf8_ok = 1;
    int       gbk_ok = 1;
    int       gbk_need = 0;
    int       gs_need = 0;        /* 统计用, 与合法性校验分开, 互不干扰 */
    int       gs_c0 = 0;
    int       gb2312_only = 1;    /* 所有双字节都落在 GB2312 区 */
    int       first = 1;
    int       has_bom = 0;
    int       scan_left = 4 * 1024 * 1024;  /* 只统计前 4MB, 足够判语言 */
    int       i;

    fp = fopen(path, "rb");
    if (fp == NULL) {
        return CX_TTSF_ERR_TXT;
    }

    while ((n = fread(buf, 1, sizeof(buf), fp)) > 0) {
        i = 0;
        if (first) {
            first = 0;
            if ((n >= 3) && (buf[0] == 0xEF) && (buf[1] == 0xBB) && (buf[2] == 0xBF)) {
                has_bom = 1;
                i = 3;
            }
        }

        for (; i < (int)n; i++) {
            uint8_t c = buf[i];

            total++;
            if (scan_left > 0) {
                scan_left--;
                if (c < 0x80) {
                    if (((c >= 'a') && (c <= 'z')) || ((c >= 'A') && (c <= 'Z')) ||
                        ((c >= '0') && (c <= '9'))) {
                        if (need == 0) {
                            latin++;
                            chars++;
                        }
                    } else if ((need == 0) && (c != ' ') && (c != '\t') &&
                               (c != '\r') && (c != '\n')) {
                        chars++;
                    }
                } else if (c >= 0xE3) {
                    if (need == 0) {
                        cjk_utf8++;
                        chars++;
                    }
                }
                /* GBK 统计: 首字节 0x81~0xFE, 次字节 0x40~0xFE */
                if (gs_need) {
                    gs_need = 0;
                    if ((c >= 0x40) && (c != 0x7F) && (c != 0xFF)) {
                        cjk_gbk++;
                        /* GB2312 区: 首字节 A1~F7, 次字节 A1~FE.
                         * 出了这个范围说明用到了 GBK 扩展字, 就不能再叫 GB2312 了 */
                        if (!((gs_c0 >= 0xA1) && (gs_c0 <= 0xF7) &&
                              (c >= 0xA1) && (c <= 0xFE))) {
                            gb2312_only = 0;
                        }
                    }
                } else if (c >= 0x81) {
                    gs_need = 1;
                    gs_c0 = c;
                }
            }

            /* UTF-8 合法性 */
            if (utf8_ok) {
                if (need > 0) {
                    if ((c & 0xC0) != 0x80) {
                        utf8_ok = 0;
                    }
                    need--;
                } else if (c < 0x80) {
                    /* ASCII */
                } else if ((c & 0xE0) == 0xC0) {
                    need = 1;
                } else if ((c & 0xF0) == 0xE0) {
                    need = 2;
                } else if ((c & 0xF8) == 0xF0) {
                    need = 3;
                } else {
                    utf8_ok = 0;
                }
            }

            /* GBK 合法性 (粗校验) */
            if (gbk_ok) {
                if (gbk_need) {
                    if ((c < 0x40) || (c == 0x7F) || (c == 0xFF)) {
                        gbk_ok = 0;
                    }
                    gbk_need = 0;
                } else if (c >= 0x81) {
                    gbk_need = 1;
                }
            }
        }
    }

    fclose(fp);

    if (total == 0) {
        return CX_TTSF_ERR_EMPTY;
    }

    if (has_bom || (utf8_ok && (need == 0))) {
        *enc_out = CX_TTSF_ENC_UTF8;
    } else if (gbk_ok && (gbk_need == 0)) {
        /* GB2312 是 GBK 的子集: 只用 GB2312 字符集就如实报 GB2312,
         * 一旦出现 GBK 扩展字就报 GBK. 两者解码路径相同, 都能正确转 UTF-8. */
        *enc_out = gb2312_only ? CX_TTSF_ENC_GB2312 : CX_TTSF_ENC_GBK;
    } else {
        *enc_out = CX_TTSF_ENC_UTF8; /* 都不合法: 按 UTF-8 硬读, 非 ASCII 会退化成 '?' */
    }

    if (cjk_out != NULL) {
        *cjk_out = (*enc_out == CX_TTSF_ENC_UTF8) ? cjk_utf8 : cjk_gbk;
    }
    if (latin_out != NULL) {
        *latin_out = latin;
    }
    if (bytes_out != NULL) {
        *bytes_out = total;
    }
    if (chars_out != NULL) {
        *chars_out = chars;
    }
    return CX_TTSF_OK;
}

static int lang_from_counts(int want, unsigned int cjk, unsigned int latin)
{
    if ((want == CX_TTSF_LANG_ZH) || (want == CX_TTSF_LANG_EN) ||
        (want == CX_TTSF_LANG_ZH_EN)) {
        return want;
    }
    if (cjk == 0) {
        return CX_TTSF_LANG_EN;
    }
    if (latin == 0) {
        return CX_TTSF_LANG_ZH;
    }
    return CX_TTSF_LANG_ZH_EN;
}

/*===========================================================================
 *  AMR 输出
 *===========================================================================*/
static int amr_sink(const uint8_t *frame, uint32_t len, void *user)
{
    FILE *fp = (FILE *)user;

    if ((fp == NULL) || (len == 0)) {
        return -1;
    }
    return (fwrite(frame, 1, (size_t)len, fp) == (size_t)len) ? 0 : -1;
}

static int amr_file_open(const char *path)
{
    FILE *fp;

    fp = fopen(path, "wb");
    if (fp == NULL) {
        LOG_E("创建 %s 失败: %s\n", path, strerror(errno));
        return CX_TTSF_ERR_AMR_IO;
    }
    if (fwrite(TTSF_AMR_HDR, 1, 6, fp) != 6) {
        fclose(fp);
        return CX_TTSF_ERR_AMR_IO;
    }
    g.amr = fp;
    return CX_TTSF_OK;
}

/*===========================================================================
 *  单句合成
 *===========================================================================*/

/* 把一句 UTF-8 文本按语种切段后送引擎, 结果 PCM 追加进 *pcm */
static int speak_runs(const uint8_t *s, int len, short **pcm, size_t *n)
{
    int i = 0;
    int forced = (g.cfg.lang == CX_TTSF_LANG_ZH) || (g.cfg.lang == CX_TTSF_LANG_EN);

    while (i < len) {
        int j;
        int is_cjk;
        int start;
        cx_tts_voice_t voice;

        /* 跳到"有语义"的字符 */
        while (i < len) {
            int cn = 1;
            unsigned int cp;

            if ((s[i] & 0xE0) == 0xC0) {
                cn = 2;
            } else if ((s[i] & 0xF0) == 0xE0) {
                cn = 3;
            } else if ((s[i] & 0xF8) == 0xF0) {
                cn = 4;
            }
            if (i + cn > len) {
                cn = 1;
            }
            cp = utf8_cp(s + i, cn);
            if (cp_is_cjk(cp) || cp_is_latin(cp)) {
                break;
            }
            i += cn; /* 纯标点/空白: 丢掉, 不单独送引擎 */
        }
        if (i >= len) {
            break;
        }

        {
            int cn = 1;
            unsigned int cp;

            if ((s[i] & 0xE0) == 0xC0) {
                cn = 2;
            } else if ((s[i] & 0xF0) == 0xE0) {
                cn = 3;
            } else if ((s[i] & 0xF8) == 0xF0) {
                cn = 4;
            }
            if (i + cn > len) {
                cn = 1;
            }
            cp = utf8_cp(s + i, cn);
            is_cjk = cp_is_cjk(cp);
        }

        start = i;
        for (j = i; j < len;) {
            int cn = 1;
            unsigned int cp;

            if ((s[j] & 0xE0) == 0xC0) {
                cn = 2;
            } else if ((s[j] & 0xF0) == 0xE0) {
                cn = 3;
            } else if ((s[j] & 0xF8) == 0xF0) {
                cn = 4;
            }
            if (j + cn > len) {
                cn = 1;
            }
            cp = utf8_cp(s + j, cn);
            if (cp_is_cjk(cp) != is_cjk && (cp_is_cjk(cp) || cp_is_latin(cp))) {
                break; /* 语种切换 */
            }
            j += cn;
        }

        if (forced) {
            voice = (g.cfg.lang == CX_TTSF_LANG_ZH) ? CX_TTS_VOICE_ZH : CX_TTS_VOICE_EN;
        } else {
            voice = is_cjk ? CX_TTS_VOICE_ZH : CX_TTS_VOICE_EN;
        }

        if (cx_tts_engine_speak(voice, (const char *)(s + start), j - start, pcm, n) != 0) {
            return CX_TTSF_ERR_ENGINE;
        }
        i = j;
    }
    return CX_TTSF_OK;
}

/* 合成一句: 句间静音 + 分语种合成 + 编码落盘 */
static int tts_synth_one(const uint8_t *utf8, int len)
{
    short  *pcm = NULL;
    size_t  n = 0;
    int     rc;

    if (len <= 0) {
        return CX_TTSF_OK;
    }

    if ((g.st.utt_cnt > 0) && (g.cfg.gap_ms > 0)) {
        if (cx_tts_pcm_silence(&pcm, &n, g.cfg.gap_ms) != 0) {
            return CX_TTSF_ERR_ENGINE;
        }
    }

    rc = speak_runs(utf8, len, &pcm, &n);
    if (rc != CX_TTSF_OK) {
        cx_tts_pcm_free(pcm);
        return rc;
    }
    if (n == 0) {
        cx_tts_pcm_free(pcm);
        return CX_TTSF_OK;
    }

    g.st.pcm_bytes += (unsigned int)(n * sizeof(short));
    cx_amr_enc_feed(g.enc, (const uint8_t *)pcm, (uint32_t)(n * sizeof(short)));
    g.st.utt_cnt++;
    cx_tts_pcm_free(pcm);

    if (cx_amr_enc_get_err(g.enc)) {
        return CX_TTSF_ERR_AMR_IO;
    }
    return CX_TTSF_OK;
}

/*===========================================================================
 *  断句 + 逐句合成
 *===========================================================================*/
static int txt_split_and_synth(cx_txt_t *t)
{
    uint8_t ch[4];
    int     n;
    int     rc;
    int     brk;
    int     hard_len = (g.cfg.chunk_bytes > 0) ? g.cfg.chunk_bytes : 300;

    if (hard_len > CX_TTSF_CHUNK_MAX) {
        hard_len = CX_TTSF_CHUNK_MAX;
    }

    /* 跳过 UTF-8 BOM */
    if (t->enc == CX_TTSF_ENC_UTF8) {
        int a = txt_getc(t);
        int b = txt_getc(t);
        int c = txt_getc(t);

        if (!((a == 0xEF) && (b == 0xBB) && (c == 0xBF))) {
            txt_ungetc(t, c);
            txt_ungetc(t, b);
            txt_ungetc(t, a);
        }
    }

    for (;;) {
        n = txt_read_char(t, ch, (int)sizeof(ch));
        if (n == 0) {
            break;
        }

        /* CRLF */
        if ((n == 1) && (ch[0] == '\r')) {
            t->skip_lf = 1;
        } else if ((n == 1) && (ch[0] == '\n')) {
            if (t->skip_lf) {
                t->skip_lf = 0;
                continue;
            }
        } else {
            t->skip_lf = 0;
        }

        brk = char_break(ch, n);

        /* 空白: 句首丢弃, 句中折叠成一个空格 */
        if (char_is_space(ch, n)) {
            if (t->ulen > 0) {
                if (t->utt[t->ulen - 1] != ' ') {
                    utt_append(t, (const uint8_t *)" ", 1);
                }
            }
            if (t->ulen >= (hard_len / 2)) {
                utt_trim(t);
                rc = tts_synth_one(t->utt, t->ulen);
                utt_reset(t);
                if (rc != CX_TTSF_OK) {
                    return rc;
                }
            }
            continue;
        }

        /* 硬断点: 句子结束, 标点保留给引擎收语调 */
        if (brk == CHAR_HARD) {
            if (!((n == 1) && ((ch[0] == '\n') || (ch[0] == '\r')))) {
                utt_append(t, ch, n);
            }
            utt_trim(t);
            if (t->ulen > 0) {
                rc = tts_synth_one(t->utt, t->ulen);
                utt_reset(t);
                if (rc != CX_TTSF_OK) {
                    return rc;
                }
            }
            continue;
        }

        utt_append(t, ch, n);

        if ((brk == CHAR_SOFT) && (t->ulen >= (hard_len / 2))) {
            utt_trim(t);
            if (t->ulen > 0) {
                rc = tts_synth_one(t->utt, t->ulen);
                utt_reset(t);
                if (rc != CX_TTSF_OK) {
                    return rc;
                }
            }
            continue;
        }

        if (t->ulen >= hard_len) {
            utt_trim(t);
            if (t->ulen > 0) {
                rc = tts_synth_one(t->utt, t->ulen);
                utt_reset(t);
                if (rc != CX_TTSF_OK) {
                    return rc;
                }
            }
        }
    }

    utt_trim(t);
    if (t->ulen > 0) {
        rc = tts_synth_one(t->utt, t->ulen);
        utt_reset(t);
        if (rc != CX_TTSF_OK) {
            return rc;
        }
    }
    return CX_TTSF_OK;
}

/*===========================================================================
 *  上下文管理
 *===========================================================================*/
static void ctx_reset(void)
{
    memset(&g, 0, sizeof(g));
    g.cd = (iconv_t)-1;
}

/*===========================================================================
 *  对外接口
 *===========================================================================*/
void cx_ttsf_cfg_default(cx_ttsf_cfg_t *cfg)
{
    if (cfg == NULL) {
        return;
    }
    memset(cfg, 0, sizeof(*cfg));
    cfg->lang        = CX_TTSF_LANG_AUTO;
    cfg->enc         = CX_TTSF_ENC_AUTO;
    cfg->speed       = 0;
    cfg->volume      = 0;
    cfg->pitch       = 0;
    cfg->chunk_bytes = 300;
    cfg->gap_ms      = 0;
    cfg->engine_cmd  = NULL;
    cfg->tmp_dir     = NULL;
    cfg->allow_stub  = 1;
    cfg->keep_partial = 1;
    cfg->verbose     = 0;
}

int cx_ttsf_detect(const char *txt_path, int *lang_out, int *enc_out,
                   unsigned int *chars_out)
{
    int          enc = CX_TTSF_ENC_AUTO;
    unsigned int cjk = 0;
    unsigned int latin = 0;
    unsigned int chars = 0;
    unsigned long bytes = 0;
    int          rc;

    if ((txt_path == NULL) || (txt_path[0] == '\0')) {
        return CX_TTSF_ERR_PARAM;
    }
    if (strlen(txt_path) >= CX_TTSF_PATH_MAX) {
        return CX_TTSF_ERR_PATHLEN;
    }

    rc = txt_scan(txt_path, &enc, &cjk, &latin, &bytes, &chars);
    if (rc != CX_TTSF_OK) {
        return rc;
    }
    if (lang_out != NULL) {
        *lang_out = lang_from_counts(CX_TTSF_LANG_AUTO, cjk, latin);
    }
    if (enc_out != NULL) {
        *enc_out = enc;
    }
    if (chars_out != NULL) {
        *chars_out = chars;
    }
    return CX_TTSF_OK;
}

int cx_ttsf_txt_to_amr(const char *txt_path, const char *amr_path,
                       const cx_ttsf_cfg_t *cfg, cx_ttsf_stat_t *st)
{
    cx_tts_engine_cfg_t ec;
    cx_txt_t            txt;
    int                 enc = CX_TTSF_ENC_AUTO;
    int                 lang;
    int                 rc;
    unsigned int        cjk = 0;
    unsigned int        latin = 0;
    unsigned int        chars = 0;
    unsigned long       bytes = 0;
    int                 wpm;
    int                 base_wpm;

    if (st != NULL) {
        memset(st, 0, sizeof(*st));
    }
    if ((txt_path == NULL) || (txt_path[0] == '\0') ||
        (amr_path == NULL) || (amr_path[0] == '\0')) {
        return CX_TTSF_ERR_PARAM;
    }
    if ((strlen(txt_path) >= CX_TTSF_PATH_MAX) || (strlen(amr_path) >= CX_TTSF_PATH_MAX)) {
        return CX_TTSF_ERR_PATHLEN;
    }
    if (g.busy) {
        return CX_TTSF_ERR_BUSY;
    }

    ctx_reset();
    if (cfg != NULL) {
        /* 浅拷贝: engine_cmd/tmp_dir 两个指针在本次调用内就会被引擎消费掉,
         * 不是长期持有, 所以不复制字符串 */
        g.cfg = *cfg;
    } else {
        cx_ttsf_cfg_default(&g.cfg);
    }
    g_verbose = g.cfg.verbose;
    g.busy = 1;
    (void)clock_gettime(CLOCK_MONOTONIC, &g.t0);

    /* ---- ① 探测编码与语言 ---- */
    rc = txt_scan(txt_path, &enc, &cjk, &latin, &bytes, &chars);
    if (rc != CX_TTSF_OK) {
        if (rc == CX_TTSF_ERR_EMPTY) {
            LOG_E("%s 是空文件\n", txt_path);
        } else {
            LOG_E("打不开 %s: %s\n", txt_path, strerror(errno));
        }
        g.busy = 0;
        return rc;
    }
    if ((g.cfg.enc == CX_TTSF_ENC_UTF8) || enc_is_dbcs(g.cfg.enc)) {
        enc = g.cfg.enc;
    }
    lang = lang_from_counts(g.cfg.lang, cjk, latin);

    g.st.txt_bytes = bytes;
    g.st.txt_chars = chars;
    g.st.enc_used  = enc;
    g.st.lang_used = lang;

    LOG_I("txt=%s bytes=%lu chars=%u enc=%s lang=%s (cjk=%u latin=%u)\n",
          txt_path, bytes, chars, enc_name(enc),
          (lang == CX_TTSF_LANG_ZH) ? "zh" : (lang == CX_TTSF_LANG_EN) ? "en" : "zh+en",
          cjk, latin);

    if (chars == 0) {
        LOG_E("%s 里没有可读文字\n", txt_path);
        g.busy = 0;
        return CX_TTSF_ERR_EMPTY;
    }

    /* ---- ② 打开引擎 ---- */
    memset(&ec, 0, sizeof(ec));
    /* espeak 的 -s 是"词/分", 但中文按字走: 175 对中文明显偏快, 听不清在念什么。
     * 所以中文基准降到 130, 混排折中 150, 用户设了 --speed 再在这个基准上叠加百分比。 */
    base_wpm = 175;
    if (lang == CX_TTSF_LANG_ZH) {
        base_wpm = 130;
    } else if (lang == CX_TTSF_LANG_ZH_EN) {
        base_wpm = 150;
    }
    wpm = base_wpm * (100 + g.cfg.speed) / 100;
    if (wpm < 60) {
        wpm = 60;
    }
    if (wpm > 450) {
        wpm = 450;
    }
    ec.cmd        = g.cfg.engine_cmd;
    ec.speed_wpm  = wpm;
    ec.speed_pct  = g.cfg.speed;
    ec.amplitude  = g.cfg.volume;
    ec.pitch      = g.cfg.pitch;
    ec.allow_stub = g.cfg.allow_stub;
    ec.verbose    = g.cfg.verbose;
    ec.tmp_dir    = g.cfg.tmp_dir;

    if (cx_tts_engine_open(&ec) != 0) {
        LOG_E("没有可用的合成引擎. 两条路任选一条:\n"
              "    A. 想听清中文 (推荐, 要联网):  bash tools/setup_edge.sh\n"
              "       (会自动建 .venv 装 edge-tts, 绕开 PEP 668, 不用 root)\n"
              "    B. 纯离线 (机械音, 中文只能听出大概):  sudo apt install espeak-ng\n"
              "或允许用假引擎试跑: cfg.allow_stub = 1\n");
        g.busy = 0;
        return CX_TTSF_ERR_NO_ENG;
    }
    g.st.engine_real = cx_tts_engine_is_real();
    snprintf(g.st.engine, sizeof(g.st.engine), "%s", cx_tts_engine_name());
    LOG_I("engine=%s speed=%d wpm (%d%%)\n", g.st.engine, wpm, g.cfg.speed);
    if (!g.st.engine_real) {
        LOG_E("警告: 没找到可用引擎, 当前用假引擎生成提示音, 不会有人声\n");
    } else if ((strncmp(g.st.engine, "espeak", 6) == 0) && (lang != CX_TTSF_LANG_EN)) {
        LOG_E("提示: 当前用 %s 发声, 它是离线共振峰合成, 中文只能听出\"像中文\", 听不清字\n"
              "      要听懂请走 edge: --engine edge  (需 pip install edge-tts + ffmpeg)\n",
              g.st.engine);
    }

    /* ---- ③ 打开文本与输出 ---- */
    memset(&txt, 0, sizeof(txt));
    txt.fp = fopen(txt_path, "rb");
    if (txt.fp == NULL) {
        LOG_E("打不开 %s: %s\n", txt_path, strerror(errno));
        cx_tts_engine_close();
        g.busy = 0;
        return CX_TTSF_ERR_TXT;
    }
    txt.enc = enc;

    if (enc_is_dbcs(enc)) {
        /* 按"最贴切"顺序试: GB2312 文本优先用 GB2312 解码器, GBK 文本优先 GBK;
         * 系统少装了哪个就退到超集 (GB18030 / GBK), 解出来的 UTF-8 完全一样. */
        static const char *const from2312[] = { "GB2312", "EUC-CN", "GB18030", "GBK", NULL };
        static const char *const fromgbk[]  = { "GBK", "GB18030", "GB2312", "EUC-CN", NULL };
        const char *const *names = (enc == CX_TTSF_ENC_GB2312) ? from2312 : fromgbk;
        int k;

        for (k = 0; names[k] != NULL; k++) {
            g.cd = iconv_open("UTF-8", names[k]);
            if (g.cd != (iconv_t)-1) {
                break;
            }
        }
        if (g.cd == (iconv_t)-1) {
            LOG_E("系统 iconv 不支持 GB2312/GBK, 请先把 txt 转成 UTF-8:\n"
                  "    iconv -f GB18030 -t UTF-8 in.txt > out.txt\n");
            fclose(txt.fp);
            cx_tts_engine_close();
            g.busy = 0;
            return CX_TTSF_ERR_ENC;
        }
    }

    rc = amr_file_open(amr_path);
    if (rc != CX_TTSF_OK) {
        fclose(txt.fp);
        cx_tts_engine_close();
        g.busy = 0;
        return rc;
    }

    g.enc = cx_amr_enc_open(CX_TTS_PCM_RATE, amr_sink, g.amr);
    if (g.enc == NULL) {
        fclose(txt.fp);
        fclose(g.amr);
        g.amr = NULL;
        unlink(amr_path);
        cx_tts_engine_close();
        g.busy = 0;
        return CX_TTSF_ERR_AMR_IO;
    }

    /* ---- ④ 边读边断句边合成 ---- */
    rc = txt_split_and_synth(&txt);
    fclose(txt.fp);

    g.st.gen_ms = now_ms();

    /* ---- ⑤ 收尾 ---- */
    if (g.enc != NULL) {
        cx_amr_enc_flush(g.enc);
        g.st.frame_cnt = cx_amr_enc_frames(g.enc);
        cx_amr_enc_close(g.enc);
        g.enc = NULL;
    }
    if (g.amr != NULL) {
        int bad = (ferror(g.amr) != 0);

        if (fclose(g.amr) != 0) {
            bad = 1;
        }
        g.amr = NULL;
        if (bad && (rc == CX_TTSF_OK)) {
            rc = CX_TTSF_ERR_AMR_IO;
        }
    }

    if ((rc == CX_TTSF_OK) && (g.st.frame_cnt == 0)) {
        rc = CX_TTSF_ERR_EMPTY;
    }
    if (rc != CX_TTSF_OK) {
        if (!g.cfg.keep_partial) {
            (void)unlink(amr_path);
        }
        LOG_E("转换失败 rc=%d (%s)\n", rc, cx_ttsf_strerror(rc));
    }

    g.st.dur_ms = g.st.frame_cnt * CX_AMR_FRAME_MS;

    if (g.cd != (iconv_t)-1) {
        iconv_close(g.cd);
        g.cd = (iconv_t)-1;
    }
    cx_tts_engine_close();

    LOG_I("done: utt=%u frames=%u dur=%ums pcm=%u gen=%ums rc=%d\n",
          g.st.utt_cnt, g.st.frame_cnt, g.st.dur_ms, g.st.pcm_bytes,
          g.st.gen_ms, rc);

    if (st != NULL) {
        *st = g.st;
    }
    g.busy = 0;
    return rc;
}

/*===========================================================================
 *  AMR -> WAV
 *===========================================================================*/
#define WAV_HDR_LEN 44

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

static void wav_make_header(uint8_t *h, uint32_t data_bytes)
{
    memset(h, 0, WAV_HDR_LEN);
    memcpy(h + 0, "RIFF", 4);
    put_le32(h + 4, 36 + data_bytes);
    memcpy(h + 8, "WAVEfmt ", 8);
    put_le32(h + 16, 16);
    put_le16(h + 20, 1);              /* PCM */
    put_le16(h + 22, 1);              /* mono */
    put_le32(h + 24, CX_TTS_PCM_RATE);
    put_le32(h + 28, CX_TTS_PCM_RATE * 2);
    put_le16(h + 32, 2);
    put_le16(h + 34, 16);
    memcpy(h + 36, "data", 4);
    put_le32(h + 40, data_bytes);
}

int cx_ttsf_amr_to_wav(const char *amr_path, const char *wav_path)
{
    FILE     *in;
    FILE     *out;
    uint8_t   hdr[6];
    uint8_t   frame[32];
    uint8_t   wavh[WAV_HDR_LEN];
    struct amr_decoder_state *dec;
    struct amr_param_frame    pf;
    int16_t   pcm[160];
    uint32_t  data_bytes = 0;
    int       rc = CX_TTSF_OK;

    if ((amr_path == NULL) || (wav_path == NULL) ||
        (amr_path[0] == '\0') || (wav_path[0] == '\0')) {
        return CX_TTSF_ERR_PARAM;
    }

    in = fopen(amr_path, "rb");
    if (in == NULL) {
        LOG_E("打不开 %s: %s\n", amr_path, strerror(errno));
        return CX_TTSF_ERR_AMR_IO;
    }
    if ((fread(hdr, 1, sizeof(hdr), in) != sizeof(hdr)) ||
        (memcmp(hdr, TTSF_AMR_HDR, sizeof(hdr)) != 0)) {
        LOG_E("%s 不是 AMR-NB 文件 (缺少 \"#!AMR\\n\" 头)\n", amr_path);
        fclose(in);
        return CX_TTSF_ERR_AMR_IO;
    }

    out = fopen(wav_path, "wb");
    if (out == NULL) {
        LOG_E("创建 %s 失败: %s\n", wav_path, strerror(errno));
        fclose(in);
        return CX_TTSF_ERR_WAV_IO;
    }
    wav_make_header(wavh, 0);
    if (fwrite(wavh, 1, sizeof(wavh), out) != sizeof(wavh)) {
        fclose(in);
        fclose(out);
        return CX_TTSF_ERR_WAV_IO;
    }

    dec = amr_decoder_create();
    if (dec == NULL) {
        fclose(in);
        fclose(out);
        return CX_TTSF_ERR_WAV_IO;
    }

    for (;;) {
        int fo = fgetc(in);
        int extra;

        if (fo == EOF) {
            break;
        }
        extra = amr_ietf_grok_first_octet((uint8_t)fo);
        if (extra < 0) {
            break;
        }
        frame[0] = (uint8_t)fo;
        if ((extra > 0) && (fread(&frame[1], 1, (size_t)extra, in) != (size_t)extra)) {
            break;
        }
        if (extra <= 0) {
            continue; /* NO_DATA 帧, 跳过 */
        }
        if (amr_frame_from_ietf(frame, &pf) != 0) {
            continue;
        }
        memset(pcm, 0, sizeof(pcm));
        amr_decode_frame(dec, &pf, pcm);
        if (fwrite(pcm, 1, sizeof(pcm), out) != sizeof(pcm)) {
            rc = CX_TTSF_ERR_WAV_IO;
            break;
        }
        data_bytes += (uint32_t)sizeof(pcm);
    }

    fclose(in);

    /* 回填真实长度 */
    if (rc == CX_TTSF_OK) {
        wav_make_header(wavh, data_bytes);
        if ((fseek(out, 0, SEEK_SET) != 0) ||
            (fwrite(wavh, 1, sizeof(wavh), out) != sizeof(wavh))) {
            rc = CX_TTSF_ERR_WAV_IO;
        }
    }
    if (fclose(out) != 0) {
        rc = CX_TTSF_ERR_WAV_IO;
    }
    return rc;
}

/*===========================================================================
 *  播放
 *===========================================================================*/
static const char *find_player(void)
{
    static const char *cand[] = { "paplay", "aplay", "ffplay", "play" };
    char cmd[96];
    int i;

    for (i = 0; i < 4; i++) {
        snprintf(cmd, sizeof(cmd), "command -v %s >/dev/null 2>&1", cand[i]);
        if (system(cmd) == 0) {
            return cand[i];
        }
    }
    return NULL;
}

int cx_ttsf_play_amr(const char *amr_path, int timeout_ms)
{
    char        tpl[] = "/tmp/cx_tts_play_XXXXXX";
    char        cmd[CX_TTSF_PATH_MAX + 128];
    const char *player;
    int         fd;
    int         rc;

    (void)timeout_ms;

    if ((amr_path == NULL) || (amr_path[0] == '\0')) {
        return CX_TTSF_ERR_PARAM;
    }
    if (access(amr_path, R_OK) != 0) {
        LOG_E("读不到 %s: %s\n", amr_path, strerror(errno));
        return CX_TTSF_ERR_AMR_IO;
    }

    player = find_player();
    if (player == NULL) {
        LOG_E("没找到可用的播放器, 试过 paplay/aplay/ffplay/play.\n"
              "可以手动播放: %s (VLC/ffplay 都行)\n", amr_path);
        return CX_TTSF_ERR_PLAY;
    }

    fd = mkstemp(tpl);
    if (fd < 0) {
        return CX_TTSF_ERR_WAV_IO;
    }
    close(fd);

    rc = cx_ttsf_amr_to_wav(amr_path, tpl);
    if (rc != CX_TTSF_OK) {
        unlink(tpl);
        return rc;
    }

    if (strcmp(player, "ffplay") == 0) {
        snprintf(cmd, sizeof(cmd), "ffplay -nodisp -autoexit -loglevel quiet '%s'", tpl);
    } else if (strcmp(player, "play") == 0) {
        snprintf(cmd, sizeof(cmd), "play -q '%s'", tpl);
    } else {
        snprintf(cmd, sizeof(cmd), "%s '%s' 2>/dev/null", player, tpl);
    }

    LOG_I("play: %s\n", cmd);
    rc = system(cmd);
    unlink(tpl);

    return (rc == 0) ? CX_TTSF_OK : CX_TTSF_ERR_PLAY;
}

/*===========================================================================
 *  杂项
 *===========================================================================*/
const char *cx_ttsf_strerror(int code)
{
    switch (code) {
    case CX_TTSF_OK:
        return "成功";
    case CX_TTSF_ERR_PARAM:
        return "参数非法";
    case CX_TTSF_ERR_TXT:
        return "文本文件打不开或读失败";
    case CX_TTSF_ERR_EMPTY:
        return "文本里没有可读文字";
    case CX_TTSF_ERR_AMR_IO:
        return "AMR 文件读写失败";
    case CX_TTSF_ERR_ENGINE:
        return "语音合成引擎执行失败";
    case CX_TTSF_ERR_PATHLEN:
        return "路径过长";
    case CX_TTSF_ERR_WAV_IO:
        return "WAV 文件读写失败";
    case CX_TTSF_ERR_BUSY:
        return "上一次转换还没结束";
    case CX_TTSF_ERR_ENC:
        return "文本编码无法识别或转换失败";
    case CX_TTSF_ERR_PLAY:
        return "播放失败(没找到可用播放器)";
    case CX_TTSF_ERR_NO_ENG:
        return "没有可用的语音合成引擎(未安装 espeak-ng)";
    default:
        return "未知错误";
    }
}

const char *cx_ttsf_version(void)
{
    return CX_TTSF_VERSION;
}

const char *cx_ttsf_engine_name(void)
{
    return cx_tts_engine_name();
}
