/**
 * @file    cx_tts_engine.c
 * @brief   语音合成后端实现: edge-tts 桥 / espeak-ng (外部进程) + 内置假引擎.
 *
 * 两条真引擎路线, 优先 edge:
 *
 *   edge-tts:  文本 --(临时文件)--> python3 tools/edge_tts_bridge.py --> wav --> 8k
 *              神经网络音色, 中文能听懂; 代价是要联网, 且机器上得有 python3 和
 *              edge-tts 包 (以及一个 mp3 解码器, 一般 ffmpeg 就够).
 *
 *   espeak-ng: 文本 --(stdin)--> espeak-ng -w tmp.wav --> 解析 wav --> 8k
 *              纯离线, 谁都能装; 但它是共振峰合成, 中文听感像"外国人念拼音".
 *
 * 只用 popen/pclose, 不链接任何 TTS 库, 换引擎只要改 build_cmd()/run_edge().
 */

#define _POSIX_C_SOURCE 200809L

#include "cx_tts_engine.h"

#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>

/* 单次合成允许的最大 PCM (样本数): 60 秒 @8k, 防止异常文本把内存吃光 */
#define ENG_MAX_SAMPLES (CX_TTS_PCM_RATE * 60)

typedef struct {
    int  opened;
    int  real;            /* 1 = 真引擎可用 */
    int  is_edge;         /* 1 = 走 edge-tts 桥, 0 = 走 espeak 命令行 */
    char name[32];        /* edge-tts / espeak-ng / espeak / stub / none */
    char cmd[128];        /* 引擎命令 (不含参数) */
    char py[256];         /* python3 解释器 (可能是 <root>/.venv/bin/python, 别给太小) */
    char bridge[192];     /* edge_tts_bridge.py 路径 */
    char voice_zh[48];    /* edge 中文音色 */
    char voice_en[48];    /* edge 英文音色 */
    char tmp_dir[160];    /* 临时 wav 目录 (自己存一份, 不引用调用方内存) */
    cx_tts_engine_cfg_t cfg;  /* 只有数值字段有意义, 指针字段不使用 */
    int  zh_failed;       /* 中文音色都试过了且都失败 */
    char zh_voice[16];    /* 探测成功后记下来, 后续直接用 */
} eng_t;

static eng_t s_eng;

/** 用 basename 当引擎显示名, 避免长路径被 name[] 截断成 ".../espeak-ng/bi" */
static void set_name_from_path(const char *path)
{
    const char *slash = strrchr(path, '/');
    snprintf(s_eng.name, sizeof(s_eng.name), "%s",
             ((slash != NULL) && (slash[1] != '\0')) ? (slash + 1) : path);
}

/* 自定义后端 (嵌入式移植用), NULL = 走外部命令 */
static cx_tts_engine_fn s_user_fn;
static void          *s_user;

void cx_tts_engine_set_backend(cx_tts_engine_fn fn, void *user)
{
    s_user_fn = fn;
    s_user    = user;
}

/*---------------------------------------------------------------------------
 *  小工具
 *-------------------------------------------------------------------------*/
static int env_verbose(void)
{
    const char *v = getenv("CX_TTS_VERBOSE");

    return (v != NULL) && (v[0] != '0');
}

/** 执行命令, 只要退出码; 用于探测引擎是否可用. */
static int run_shell(const char *cmd)
{
    FILE *fp = popen(cmd, "r");
    int   st = 0;

    if (fp == NULL) {
        return -1;
    }
    /* 把输出读掉, 免得 SIGPIPE 或残留 */
    {
        char buf[256];
        while (fgets(buf, (int)sizeof(buf), fp) != NULL) {
            /* 丢弃 */
        }
    }
    st = pclose(fp);
    if (st == -1) {
        return -1;
    }
    return WIFEXITED(st) ? WEXITSTATUS(st) : -1;
}

/** 在 PATH 里找命令 (which). @return 1=有 */
static int have_cmd(const char *bin)
{
    char cmd[256];
    int  rc;

    snprintf(cmd, sizeof(cmd), "command -v %s >/dev/null 2>&1", bin);
    rc = run_shell(cmd);
    return (rc == 0) ? 1 : 0;
}

/*---------------------------------------------------------------------------
 *  WAV 读取: 只支持 PCM, 混成单声道, 重采样到 8k
 *-------------------------------------------------------------------------*/
static uint32_t rd_u32(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static uint16_t rd_u16(const uint8_t *p)
{
    return (uint16_t)((uint16_t)p[0] | ((uint16_t)p[1] << 8));
}

/** 盒式滤波 + 抽取: 每个输出样本取对应输入区间的平均, 顺带压掉 4k 以上. */
static short *resample_to_8k(const short *in, size_t n, int in_rate, size_t *out_n)
{
    short *out;
    size_t on;
    size_t i;

    if (n == 0) {
        *out_n = 0;
        return NULL;
    }

    if (in_rate == CX_TTS_PCM_RATE) {
        out = (short *)malloc(n * sizeof(short));
        if (out == NULL) {
            return NULL;
        }
        memcpy(out, in, n * sizeof(short));
        *out_n = n;
        return out;
    }

    on = (size_t)((double)n * CX_TTS_PCM_RATE / (double)in_rate);
    if (on == 0) {
        *out_n = 0;
        return NULL;
    }
    if (on > ENG_MAX_SAMPLES) {
        on = ENG_MAX_SAMPLES;
    }
    out = (short *)malloc(on * sizeof(short));
    if (out == NULL) {
        return NULL;
    }

    for (i = 0; i < on; i++) {
        size_t a = (size_t)((double)i * in_rate / CX_TTS_PCM_RATE);
        size_t b = (size_t)((double)(i + 1) * in_rate / CX_TTS_PCM_RATE);
        long   sum = 0;
        size_t k;

        if (b <= a) {
            b = a + 1;
        }
        if (b > n) {
            b = n;
        }
        if (a >= n) {
            out[i] = 0;
            continue;
        }
        for (k = a; k < b; k++) {
            sum += in[k];
        }
        out[i] = (short)(sum / (long)(b - a));
    }
    *out_n = on;
    return out;
}

/**
 * 解析 wav 并转成 8k/mono/s16. 返回新分配的缓冲 (调用方 free), NULL = 失败.
 */
static short *wav_to_pcm8k(const char *path, size_t *out_n)
{
    FILE   *fp;
    uint8_t *raw;
    long    sz;
    size_t  pos;
    int     rate = 0;
    int     channels = 1;
    int     bits = 16;
    int     fmt_ok = 0;
    const uint8_t *data = NULL;
    size_t  data_bytes = 0;
    short  *mono = NULL;
    size_t  frames = 0;
    short  *res = NULL;
    size_t  i;

    *out_n = 0;
    fp = fopen(path, "rb");
    if (fp == NULL) {
        return NULL;
    }
    if ((fseek(fp, 0, SEEK_END) != 0) || ((sz = ftell(fp)) < 44) || (sz > (32L * 1024 * 1024))) {
        fclose(fp);
        return NULL;
    }
    rewind(fp);
    raw = (uint8_t *)malloc((size_t)sz);
    if (raw == NULL) {
        fclose(fp);
        return NULL;
    }
    if (fread(raw, 1, (size_t)sz, fp) != (size_t)sz) {
        free(raw);
        fclose(fp);
        return NULL;
    }
    fclose(fp);

    if ((memcmp(raw, "RIFF", 4) != 0) || (memcmp(raw + 8, "WAVE", 4) != 0)) {
        free(raw);
        return NULL;
    }

    /* 遍历 chunk */
    pos = 12;
    while (pos + 8 <= (size_t)sz) {
        const uint8_t *id = raw + pos;
        uint32_t clen = rd_u32(raw + pos + 4);
        const uint8_t *body = raw + pos + 8;

        if ((size_t)clen > (size_t)sz - (pos + 8)) {
            break; /* 长度越界, 文件截断 */
        }
        if (memcmp(id, "fmt ", 4) == 0) {
            if (clen >= 16) {
                int tag = (int)rd_u16(body + 0);
                channels = (int)rd_u16(body + 2);
                rate     = (int)rd_u32(body + 4);
                bits     = (int)rd_u16(body + 14);
                fmt_ok   = (tag == 1) || (tag == 0xFFFE); /* PCM / extensible */
            }
        } else if (memcmp(id, "data", 4) == 0) {
            data = body;
            data_bytes = clen;
            break;
        }
        pos += 8 + clen + (clen & 1);
    }

    if (!fmt_ok || (data == NULL) || (rate <= 0) || (channels <= 0)) {
        free(raw);
        return NULL;
    }
    if ((bits != 16) && (bits != 8)) {
        free(raw); /* espeak 只会给 16bit; 其它位宽不支持 */
        return NULL;
    }

    frames = data_bytes / (size_t)((bits / 8) * channels);
    if (frames == 0) {
        free(raw);
        return NULL;
    }

    mono = (short *)malloc(frames * sizeof(short));
    if (mono == NULL) {
        free(raw);
        return NULL;
    }

    for (i = 0; i < frames; i++) {
        long sum = 0;
        int  c;

        for (c = 0; c < channels; c++) {
            size_t idx = (i * (size_t)channels + (size_t)c) * (size_t)(bits / 8);
            if (bits == 16) {
                sum += (short)rd_u16(data + idx);
            } else {
                sum += (long)((int)data[idx] - 128) * 256;
            }
        }
        mono[i] = (short)(sum / channels);
    }
    free(raw);

    res = resample_to_8k(mono, frames, rate, out_n);
    free(mono);
    return res;
}

/*---------------------------------------------------------------------------
 *  把 wav 解析成 8k PCM 并追加到 out (espeak / edge 两条路共用)
 *-------------------------------------------------------------------------*/
static int append_wav(const char *wav, short **out, size_t *out_n)
{
    short *pcm;
    size_t pcm_n = 0;

    pcm = wav_to_pcm8k(wav, &pcm_n);
    if ((pcm == NULL) || (pcm_n == 0)) {
        free(pcm);
        return -1;
    }
    if ((*out_n + pcm_n) > ENG_MAX_SAMPLES) {
        /* 超长: 只收下能放的部分 */
        size_t keep = (ENG_MAX_SAMPLES > *out_n) ? (ENG_MAX_SAMPLES - *out_n) : 0;

        if (keep > 0) {
            short *p = (short *)realloc(*out, (*out_n + keep) * sizeof(short));
            if (p != NULL) {
                *out = p;
                memcpy(p + *out_n, pcm, keep * sizeof(short));
                *out_n += keep;
            }
        }
        free(pcm);
        return 0;
    }
    {
        short *p = (short *)realloc(*out, (*out_n + pcm_n) * sizeof(short));
        if (p == NULL) {
            free(pcm);
            return -1;
        }
        *out = p;
        memcpy(p + *out_n, pcm, pcm_n * sizeof(short));
        *out_n += pcm_n;
    }
    free(pcm);
    return 0;
}

/*---------------------------------------------------------------------------
 *  edge-tts 桥: 中文能听懂的关键就在这一条路
 *-------------------------------------------------------------------------*/
static int file_ok(const char *p)
{
    return (p != NULL) && (p[0] != '\0') && (access(p, R_OK) == 0);
}

/** 找 edge_tts_bridge.py: 环境变量优先, 其次按常见相对路径/安装路径找. */
static int find_bridge(char *out, size_t cap)
{
    static const char *cand[] = {
        "tools/edge_tts_bridge.py",
        "./tools/edge_tts_bridge.py",
        "../tools/edge_tts_bridge.py",
        "/usr/local/share/cx_tts/edge_tts_bridge.py",
        "/usr/share/cx_tts/edge_tts_bridge.py"
    };
    const char *env = getenv("CX_TTS_EDGE_BRIDGE");
    size_t i;

    if (file_ok(env)) {
        snprintf(out, cap, "%s", env);
        return 1;
    }
    for (i = 0; i < sizeof(cand) / sizeof(cand[0]); i++) {
        if (file_ok(cand[i])) {
            snprintf(out, cap, "%s", cand[i]);
            return 1;
        }
    }
    return 0;
}

/** 找 python 解释器.
 *  优先级: CX_TTS_PYTHON > 项目自带虚拟环境 .venv > PATH 里的 python3.
 *  Debian/Ubuntu 的 PEP 668 不让往系统 Python 里装包, 所以装法一般是
 *  python3 -m venv .venv && .venv/bin/pip install edge-tts, 这里替用户认出来. */
static int find_python(char *out, size_t cap)
{
    static const char *venv[] = {
        "./.venv/bin/python",  "./.venv/bin/python3",
        "../.venv/bin/python", "../.venv/bin/python3",
        ".venv/bin/python",    "../.venv/bin/python"
    };
    static const char *bins[] = { "python3", "python" };
    const char *env = getenv("CX_TTS_PYTHON");
    size_t i;

    if ((env != NULL) && (env[0] != '\0')) {
        snprintf(out, cap, "%s", env);
        return 1;
    }

    /* 桥在 <root>/tools/edge_tts_bridge.py 时, 虚拟环境通常是 <root>/.venv.
     * 这样即使从别的目录调用、用 CX_TTS_EDGE_BRIDGE 指了绝对路径也能认对. */
    if (s_eng.bridge[0] != '\0') {
        char dir[192];
        char *slash;

        snprintf(dir, sizeof(dir), "%s", s_eng.bridge);
        slash = strrchr(dir, '/');                  /* 去掉 edge_tts_bridge.py */
        if (slash != NULL) {
            *slash = '\0';
            slash = strrchr(dir, '/');              /* 去掉 tools */
            if (slash != NULL) {
                *slash = '\0';
                snprintf(out, cap, "%s/.venv/bin/python", dir);
                if (file_ok(out)) {
                    return 1;
                }
            }
        }
    }

    for (i = 0; i < sizeof(venv) / sizeof(venv[0]); i++) {
        if (file_ok(venv[i])) {
            snprintf(out, cap, "%s", venv[i]);
            return 1;
        }
    }
    for (i = 0; i < sizeof(bins) / sizeof(bins[0]); i++) {
        if (have_cmd(bins[i])) {
            snprintf(out, cap, "%s", bins[i]);
            return 1;
        }
    }
    return 0;
}

/** 真正调一次桥, 成功则把 PCM 追加到 out. */
static int run_edge(const char *voice, const char *utf8, int len,
                    short **out, size_t *out_n)
{
    char  tpl_w[288];
    char  tpl_t[288];
    char  cmd[1536];   /* py + 桥 + 音色 + 语速 + 两个临时路径, 留够余量 */
    char  rate_s[16];
    char *wav;
    char *txt;
    int   fd;
    FILE *fp;
    int   rc = 0;
    int   st;
    const char *dir = s_eng.tmp_dir[0] ? s_eng.tmp_dir : "/tmp";
    int   pct = s_eng.cfg.speed_pct;

    if (pct < -90) {
        pct = -90;
    }
    if (pct > 200) {
        pct = 200;
    }
    snprintf(rate_s, sizeof(rate_s), "%+d%%", pct);

    /* 两个临时文件: 待念的文本 + 合成出来的 wav */
    snprintf(tpl_w, sizeof(tpl_w), "%s/cx_tts_XXXXXX", dir);
    fd = mkstemp(tpl_w);
    if (fd < 0) {
        return -1;
    }
    close(fd);
    wav = tpl_w;

    snprintf(tpl_t, sizeof(tpl_t), "%s/cx_tts_txt_XXXXXX", dir);
    fd = mkstemp(tpl_t);
    if (fd < 0) {
        unlink(wav);
        return -1;
    }
    txt = tpl_t;
    fp = fdopen(fd, "wb");
    if (fp == NULL) {
        close(fd);
        unlink(txt);
        unlink(wav);
        return -1;
    }
    if ((len > 0) && (fwrite(utf8, 1, (size_t)len, fp) != (size_t)len)) {
        fclose(fp);
        unlink(txt);
        unlink(wav);
        return -1;
    }
    fclose(fp);

    /* 用 --rate=-40% 而不是 --rate '-40%': 负号开头的值 argparse 会当成选项,
     * 报 "expected one argument", 慢速直接就废了. */
    snprintf(cmd, sizeof(cmd),
             "%s '%s' --voice '%s' --rate=%s --text-file '%s' --out '%s'%s",
             s_eng.py, s_eng.bridge, voice, rate_s, txt, wav,
             (s_eng.cfg.verbose || env_verbose()) ? "" : " 2>/dev/null");
    if (s_eng.cfg.verbose || env_verbose()) {
        fprintf(stderr, "[engine] %s\n", cmd);
    }

    st = system(cmd);
    if ((st != -1) && WIFEXITED(st) && (WEXITSTATUS(st) == 3)) {
        /* 文本里只有标点, 没有可念的字: 不是错误, 但别去解析那个空文件 */
        unlink(txt);
        unlink(wav);
        return 0;
    }
    if ((st == -1) || !WIFEXITED(st) || (WEXITSTATUS(st) != 0)) {
        rc = -1;
    }

    if (rc == 0) {
        rc = append_wav(wav, out, out_n);
    }

    unlink(txt);
    unlink(wav);
    return rc;
}

/**
 * 判断 edge-tts 这条路能不能走: 找得到 python + 桥, 依赖齐全, 而且真能合成出来.
 * 最后一步是必要的: 只查"装了包"不够, 断网/接口变了都得在这里暴露, 否则
 * 等到合成第一句才失败, 用户拿到的就是半截 amr.
 *
 * @return 1 = 可用, 0 = 不可用
 */
static int edge_init(void)
{
    char   probe[512];
    short *pcm = NULL;
    size_t n = 0;
    const char *v;

    if (!find_bridge(s_eng.bridge, sizeof(s_eng.bridge))) {
        return 0;
    }
    if (!find_python(s_eng.py, sizeof(s_eng.py))) {
        return 0;
    }

    v = getenv("CX_TTS_EDGE_VOICE_ZH");
    snprintf(s_eng.voice_zh, sizeof(s_eng.voice_zh), "%s",
             ((v != NULL) && (v[0] != '\0')) ? v : "zh-CN-XiaoxiaoNeural");
    v = getenv("CX_TTS_EDGE_VOICE_EN");
    snprintf(s_eng.voice_en, sizeof(s_eng.voice_en), "%s",
             ((v != NULL) && (v[0] != '\0')) ? v : "en-US-AriaNeural");

    snprintf(probe, sizeof(probe), "%s '%s' --probe >/dev/null 2>&1",
             s_eng.py, s_eng.bridge);
    if (run_shell(probe) != 0) {
        return 0;
    }

    if (run_edge(s_eng.voice_zh, "\xe6\xb5\x8b\xe8\xaf\x95", 6, &pcm, &n) != 0) {
        free(pcm);
        return 0;
    }
    free(pcm);
    return 1;
}

/*---------------------------------------------------------------------------
 *  假引擎: 一段固定音调, 时长与字数相关, 只为让自测有 PCM 可编
 *-------------------------------------------------------------------------*/
static int stub_speak(int len, short **out, size_t *out_n)
{
    int    ms = 40 + (len * 25);
    size_t n;
    size_t i;
    size_t base = *out_n;
    short *p;
    double step = 2.0 * 3.141592653589793 * 440.0 / (double)CX_TTS_PCM_RATE;

    if (ms > 4000) {
        ms = 4000;
    }
    n = (size_t)((long)CX_TTS_PCM_RATE * ms / 1000);
    if ((base + n) > ENG_MAX_SAMPLES) {
        n = (ENG_MAX_SAMPLES > base) ? (ENG_MAX_SAMPLES - base) : 0;
    }
    if (n == 0) {
        return 0;
    }

    p = (short *)realloc(*out, (base + n) * sizeof(short));
    if (p == NULL) {
        return -1;
    }
    *out = p;

    for (i = 0; i < n; i++) {
        double v = sin(step * (double)i) * 2500.0;
        size_t fade = (size_t)(CX_TTS_PCM_RATE / 200); /* 5ms 淡入淡出, 免爆音 */

        if (i < fade) {
            v *= (double)i / (double)fade;
        } else if (i + fade > n) {
            v *= (double)(n - i) / (double)fade;
        }
        p[base + i] = (short)v;
    }
    *out_n = base + n;
    return 0;
}

/*---------------------------------------------------------------------------
 *  对外接口
 *-------------------------------------------------------------------------*/
static void cfg_copy(cx_tts_engine_cfg_t *dst, const cx_tts_engine_cfg_t *src)
{
    memset(dst, 0, sizeof(*dst));
    if (src == NULL) {
        return;
    }
    /* 只取数值项; 指针项 (cmd/tmp_dir) 由调用方在使用时立即消费, 不长期引用 */
    dst->speed_wpm  = src->speed_wpm;
    dst->speed_pct  = src->speed_pct;
    dst->amplitude  = src->amplitude;
    dst->pitch      = src->pitch;
    dst->allow_stub = src->allow_stub;
    dst->verbose    = src->verbose;
}

int cx_tts_engine_open(const cx_tts_engine_cfg_t *cfg)
{
    const char *cand[2];
    int i;

    if (s_eng.opened) {
        return 0;
    }
    memset(&s_eng, 0, sizeof(s_eng));
    cfg_copy(&s_eng.cfg, cfg);
    if ((cfg != NULL) && (cfg->tmp_dir != NULL) && (cfg->tmp_dir[0] != '\0')) {
        snprintf(s_eng.tmp_dir, sizeof(s_eng.tmp_dir), "%s", cfg->tmp_dir);
    } else {
        const char *env = getenv("TMPDIR");
        snprintf(s_eng.tmp_dir, sizeof(s_eng.tmp_dir), "%s",
                 ((env != NULL) && (env[0] == '/')) ? env : "/tmp");
    }

    cand[0] = (cfg != NULL && cfg->cmd != NULL && cfg->cmd[0] != '\0') ? cfg->cmd : NULL;
    cand[1] = NULL;

    /* 已经装了自定义后端: 最高优先级, 不探测外部命令 */
    if (s_user_fn != NULL) {
        snprintf(s_eng.name, sizeof(s_eng.name), "custom");
        s_eng.real   = 1;
        s_eng.opened = 1;
        return 0;
    }

    /* ---- edge-tts 优先: 中文能不能听懂, 全看有没有走到这条路 ----
     * cfg->cmd == "edge" 是强制; 设了 CX_TTS_ENGINE=espeak/stub 是明确不要;
     * 其余情况先试 edge, 试不通再退 espeak. */
    {
        int want = -1;
        const char *env = getenv("CX_TTS_ENGINE");

        if ((cand[0] != NULL) && (strcmp(cand[0], "edge") == 0)) {
            want   = 1;
            cand[0] = NULL;   /* "edge" 不是命令名, 别拿去 --version */
        } else if (env != NULL) {
            if (strcmp(env, "edge") == 0) {
                want = 1;
            } else if ((strcmp(env, "espeak") == 0) || (strcmp(env, "stub") == 0)) {
                want = 0;
            }
        }
        if (want != 0) {
            if (edge_init()) {
                s_eng.is_edge = 1;
                s_eng.real    = 1;
                snprintf(s_eng.name, sizeof(s_eng.name), "edge-tts");
            } else if (want == 1) {
                fprintf(stderr,
                        "[engine] 指定了 edge 引擎, 但这条路走不通.\n"
                        "[engine] 一条命令装好: bash tools/setup_edge.sh  (建 .venv, 不用 root)\n"
                        "[engine] 手动装: python3 -m venv .venv && .venv/bin/pip install edge-tts\n"
                        "[engine]         再装个 mp3 解码器: sudo apt install ffmpeg\n"
                        "[engine] 桥的位置可以用 CX_TTS_EDGE_BRIDGE 指定, 当前找不到时\n"
                        "[engine] 默认找 tools/edge_tts_bridge.py\n");
                s_eng.opened = 1;
                s_eng.real   = 0;
                snprintf(s_eng.name, sizeof(s_eng.name), "none");
                return -1;
            }
        }
    }

    if (!s_eng.real && (cand[0] != NULL)) {
        /* 用户指定的命令: 直接试 */
        char probe[192];
        snprintf(probe, sizeof(probe), "%s --version >/dev/null 2>&1", cand[0]);
        if (run_shell(probe) == 0) {
            snprintf(s_eng.cmd, sizeof(s_eng.cmd), "%s", cand[0]);
            set_name_from_path(cand[0]);
            s_eng.real = 1;
        }
    }
    if (!s_eng.real) {
        static const char *prefer[] = { "espeak-ng", "espeak" };
        for (i = 0; i < 2; i++) {
            char probe[64];
            if (!have_cmd(prefer[i])) {
                continue;
            }
            snprintf(probe, sizeof(probe), "%s --version >/dev/null 2>&1", prefer[i]);
            if (run_shell(probe) != 0) {
                continue;
            }
            snprintf(s_eng.cmd, sizeof(s_eng.cmd), "%s", prefer[i]);
            set_name_from_path(prefer[i]);
            s_eng.real = 1;
            break;
        }
    }

    if (!s_eng.real) {
        snprintf(s_eng.name, sizeof(s_eng.name), "stub");
        if ((cfg != NULL) && !cfg->allow_stub) {
            s_eng.opened = 1;
            s_eng.real = 0;
            snprintf(s_eng.name, sizeof(s_eng.name), "none");
            return -1;
        }
    }

    s_eng.opened = 1;
    return 0;
}

void cx_tts_engine_close(void)
{
    s_eng.opened = 0;
    s_eng.real = 0;
    s_eng.is_edge = 0;
    s_eng.zh_failed = 0;
    snprintf(s_eng.name, sizeof(s_eng.name), "none");
}

const char *cx_tts_engine_name(void)
{
    return (s_eng.name[0] != '\0') ? s_eng.name : "none";
}

int cx_tts_engine_is_real(void)
{
    return s_eng.real;
}

/** 拼一条 espeak 命令; voice 为 zh/en. */
static void build_cmd(char *buf, size_t cap, const char *wav,
                      const char *voice, const cx_tts_engine_cfg_t *c)
{
    int wpm = (c->speed_wpm > 0) ? c->speed_wpm : 175;
    int n;

    if (wpm < 60) {
        wpm = 60;
    }
    if (wpm > 450) {
        wpm = 450;
    }

    n = snprintf(buf, cap, "%s -v %s -s %d", s_eng.cmd, voice, wpm);
    if ((n < 0) || ((size_t)n >= cap)) {
        return;
    }
    if (c->amplitude > 0) {
        n += snprintf(buf + n, cap - (size_t)n, " -a %d", (c->amplitude > 200) ? 200 : c->amplitude);
    }
    if (c->pitch > 0) {
        n += snprintf(buf + n, cap - (size_t)n, " -p %d", (c->pitch > 99) ? 99 : c->pitch);
    }
    /* 中文加 40ms 词间停顿: espeak 中文默认连读, 不加停顿几乎听不出字与字的分界.
     * -g 的单位是 10ms. */
    if ((voice != NULL) && ((voice[0] == 'c') || (voice[0] == 'z'))) {
        n += snprintf(buf + n, cap - (size_t)n, " -g 4");
    }
    /* verbose 时把引擎的 stderr 接到终端, 否则出错只看到 rc=-5 却不知道原因 */
    snprintf(buf + n, cap - (size_t)n, " -w '%s' --stdin%s", wav,
             (c->verbose ? " 2>&1" : " 2>/dev/null"));
}

/** 真正调一次引擎, 成功后把 PCM 追加到 out. */
static int run_engine(const char *voice, const char *utf8, int len,
                      short **out, size_t *out_n)
{
    char  tpl[256];
    char  cmd[512];
    char *wav;
    int   fd;
    FILE *fp;
    int   rc = 0;
    const char *dir = s_eng.tmp_dir[0] ? s_eng.tmp_dir : "/tmp";

    snprintf(tpl, sizeof(tpl), "%s/cx_tts_XXXXXX", dir);
    fd = mkstemp(tpl);
    if (fd < 0) {
        return -1;
    }
    close(fd);
    wav = tpl;

    build_cmd(cmd, sizeof(cmd), wav, voice, &s_eng.cfg);
    if (s_eng.cfg.verbose || env_verbose()) {
        fprintf(stderr, "[engine] %s\n", cmd);
    }

    fp = popen(cmd, "w");
    if (fp == NULL) {
        unlink(wav);
        return -1;
    }
    if ((len > 0) && (fwrite(utf8, 1, (size_t)len, fp) != (size_t)len)) {
        (void)pclose(fp);
        unlink(wav);
        return -1;
    }
    {
        int st = pclose(fp);
        if ((st == -1) || !WIFEXITED(st) || (WEXITSTATUS(st) != 0)) {
            rc = -1;
        }
    }

    if (rc == 0) {
        rc = append_wav(wav, out, out_n);
    }

    unlink(wav);
    return rc;
}

int cx_tts_engine_speak(cx_tts_voice_t voice, const char *utf8, int len,
                        short **out, size_t *out_n)
{
    if ((out == NULL) || (out_n == NULL) || (utf8 == NULL) || (len <= 0)) {
        return 0;
    }
    if (!s_eng.opened) {
        return -1;
    }

    if (s_user_fn != NULL) {
        return s_user_fn(s_user, (int)voice, utf8, len, out, out_n);
    }

    if (!s_eng.real) {
        return stub_speak(len, out, out_n);
    }

    /* edge: 音色直接指定, 中英各一套, 不用试来试去 */
    if (s_eng.is_edge) {
        return run_edge((voice == CX_TTS_VOICE_ZH) ? s_eng.voice_zh : s_eng.voice_en,
                        utf8, len, out, out_n);
    }

    if (voice == CX_TTS_VOICE_ZH) {
        /* cmn 是 espeak-ng 官方普通话音色名, 优先用它; zh 是部分版本的别名 */
        static const char *zhv[] = { "cmn", "zh", "zh-cn" };
        int i;

        if (s_eng.zh_voice[0] != '\0') {
            return run_engine(s_eng.zh_voice, utf8, len, out, out_n);
        }
        if (!s_eng.zh_failed) {
            for (i = 0; i < 3; i++) {
                if (run_engine(zhv[i], utf8, len, out, out_n) == 0) {
                    snprintf(s_eng.zh_voice, sizeof(s_eng.zh_voice), "%s", zhv[i]);
                    return 0;
                }
            }
            s_eng.zh_failed = 1;
            fprintf(stderr,
                    "[engine] 警告: 引擎没有中文音色(zh/cmn), 中文将按英文音色念\n"
                    "[engine] 中文音色属于 espeak-ng-data 包, 缺数据时英文也念不出来;\n"
                    "[engine] 请确认 ESPEAK_DATA_PATH 指向 *包含* espeak-ng-data 的目录\n");
        }
        return run_engine("en", utf8, len, out, out_n);
    }

    return run_engine("en", utf8, len, out, out_n);
}

int cx_tts_pcm_silence(short **out, size_t *out_n, int ms)
{
    size_t n;
    size_t base;
    short *p;

    if ((out == NULL) || (out_n == NULL) || (ms <= 0)) {
        return 0;
    }
    n = (size_t)((long)CX_TTS_PCM_RATE * ms / 1000);
    base = *out_n;
    if ((base + n) > ENG_MAX_SAMPLES) {
        n = (ENG_MAX_SAMPLES > base) ? (ENG_MAX_SAMPLES - base) : 0;
    }
    if (n == 0) {
        return 0;
    }
    p = (short *)realloc(*out, (base + n) * sizeof(short));
    if (p == NULL) {
        return -1;
    }
    memset(p + base, 0, n * sizeof(short));
    *out = p;
    *out_n = base + n;
    return 0;
}

void cx_tts_pcm_free(short *pcm)
{
    free(pcm);
}
