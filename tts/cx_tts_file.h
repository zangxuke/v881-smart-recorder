/**
 * @file    cx_tts_file.h
 * @brief   纯软件端: 文本文件 -> AMR 语音文件 (可播放), 纯 C, 无硬件依赖.
 *
 * 能力:
 *   - 输入 txt (UTF-8 / GB2312 / GBK, 自动识别; 也可强制), 输出标准 AMR-NB 文件
 *     ("#!AMR\n" + 13 字节/20ms 帧), VLC / ffplay / 手机都能直接放;
 *   - 中英文自动区分: 纯中文 / 纯英文 / 中英混读, 混读时按语种分段用各自音色念;
 *   - 语速 (-100% ~ +100%)、音量、音高可调;
 *   - 长文档流式处理: 边读边断句边合成, 内存占用只与"一句"有关;
 *   - 附带 amr -> wav 导出与系统播放器调用, 方便直接试听.
 *
 * 依赖:
 *   - 语音合成靠外部引擎, 自动按 edge-tts(要联网, 中文清晰) -> espeak-ng(纯离线,
 *     机械音) -> 内置假引擎(正弦音, 仅验证链路) 的顺序挑; 都通过外部命令调用,
 *     不链接任何 TTS 库;
 *   - AMR 编码用随包的 3GPP libtwamr (third_party/), 纯软件, 无外部依赖.
 *
 * 最简用法:
 *      cx_ttsf_txt_to_amr("in.txt", "out.amr", NULL, NULL);
 *      cx_ttsf_amr_to_wav("out.amr", "out.wav");   // 想听就转 wav
 *      cx_ttsf_play_amr("out.amr", 0);             // 或者直接调系统播放器
 */

#ifndef CX_TTS_FILE_H
#define CX_TTS_FILE_H

#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

#define CX_TTSF_VERSION "2.2.0"

/* ------------------------------------------------------------------ */
/* 返回码 (全部为负, 0 表示成功)                                        */
/* ------------------------------------------------------------------ */
#define CX_TTSF_OK             0
#define CX_TTSF_ERR_PARAM    (-1)  /* 入参非法: 路径为空 / 参数越界 */
#define CX_TTSF_ERR_TXT      (-2)  /* txt 打不开或读失败 */
#define CX_TTSF_ERR_EMPTY    (-3)  /* txt 里没有可读的文字 */
#define CX_TTSF_ERR_AMR_IO   (-4)  /* .amr 创建/写入失败 (目录不存在/只读/空间满) */
#define CX_TTSF_ERR_ENGINE   (-5)  /* 合成引擎执行失败 (命令报错/wav 解析失败) */
#define CX_TTSF_ERR_PATHLEN  (-6)  /* 路径过长 */
#define CX_TTSF_ERR_WAV_IO   (-7)  /* wav 读写失败 */
#define CX_TTSF_ERR_BUSY     (-8)  /* 上一次转换还没结束 (本库非线程安全) */
#define CX_TTSF_ERR_ENC      (-9)  /* 文本编码无法识别/转换失败 */
#define CX_TTSF_ERR_PLAY     (-10) /* 播放失败 (没找到可用的播放器) */
#define CX_TTSF_ERR_NO_ENG   (-11) /* 没装合成引擎, 且不允许用假引擎顶替 */

/* ------------------------------------------------------------------ */
/* 可调项                                                              */
/* ------------------------------------------------------------------ */
#define CX_TTSF_PATH_MAX     512   /* txt / amr / wav 路径上限 */
#define CX_TTSF_CHUNK_MAX    1024  /* 单句 UTF-8 字节上限 */
#define CX_TTSF_ENGINE_MAX   64    /* 引擎命令名上限 */

/* 语言 */
typedef enum {
    CX_TTSF_LANG_AUTO  = 0,  /* 扫描全文自动判定 (默认) */
    CX_TTSF_LANG_ZH    = 1,  /* 全部用中文音色 */
    CX_TTSF_LANG_EN    = 2,  /* 全部用英文音色 */
    CX_TTSF_LANG_ZH_EN = 3   /* 按字符脚本切分, 中英各用各的音色 */
} cx_ttsf_lang_t;

/* 文本编码 */
typedef enum {
    CX_TTSF_ENC_AUTO   = 0,  /* 自动: BOM -> UTF-8 合法性 -> GB2312 / GBK */
    CX_TTSF_ENC_UTF8   = 1,
    CX_TTSF_ENC_GBK    = 2,  /* 双字节中文, 含 GBK 扩展字 (GB2312 的超集) */
    CX_TTSF_ENC_GB2312 = 3   /* 与 GBK 走同一条解码路径; 单独列出只为如实回报
                              * (所有双字节都落在 GB2312 区时才报这个) */
} cx_ttsf_enc_t;

typedef struct {
    /* ---- 语言与编码 ---- */
    int lang;          /* cx_ttsf_lang_t, 默认 AUTO */
    int enc;           /* cx_ttsf_enc_t,  默认 AUTO */

    /* ---- 声音 ---- */
    int speed;         /* -100 ~ +100 (%) 相对 espeak 默认 175 词/分, 默认 0
                        * 内部: wpm = 175 * (100 + speed) / 100, 夹到 60~450 */
    int volume;        /* 0 ~ 200, 0 = 引擎默认 (espeak -a) */
    int pitch;         /* 0 ~ 99,  0 = 引擎默认 (espeak -p) */

    /* ---- 切句 ---- */
    int chunk_bytes;   /* 单句 UTF-8 字节上限, 默认 300, 上限 CX_TTSF_CHUNK_MAX
                        * 中文 3 字节/字, 300B ≈ 100 字 ≈ 20 秒语音 */
    int gap_ms;        /* 句间插入静音, 默认 0 (引擎自带停顿) */

    /* ---- 引擎 ---- */
    const char *engine_cmd; /* NULL/"" = 自动 (先试 edge, 不通再退 espeak-ng -> espeak);
                             * "edge"  = 强制用 edge-tts 桥 (中文最清楚, 要联网);
                             * 其它    = 当成 espeak 系命令名直接调用 */
    const char *tmp_dir;    /* 临时 wav 目录, NULL = $TMPDIR 或 /tmp */
    int allow_stub;    /* 1 = 没装引擎时用内置正弦音顶替 (默认, 便于自测);
                        * 0 = 直接返回 CX_TTSF_ERR_NO_ENG */

    /* ---- 行为 ---- */
    int keep_partial;  /* 1 = 出错时保留已生成的半成品 .amr (默认 1) */
    int verbose;       /* 1 = 打印过程日志 (含实际执行的引擎命令) */
} cx_ttsf_cfg_t;

/* 转换统计 */
typedef struct {
    unsigned long txt_bytes;   /* 读到的原始字节数 */
    unsigned int  txt_chars;   /* 可读字符数 (中文按字, 英文按字母) */
    unsigned int  utt_cnt;     /* 合成的句数 */
    unsigned int  pcm_bytes;   /* 引擎产出的 8k PCM 字节数 */
    unsigned int  frame_cnt;   /* AMR 帧数 (每帧 20ms) */
    unsigned int  dur_ms;      /* 音频时长 = frame_cnt * 20 */
    unsigned int  gen_ms;      /* 生成总耗时 */
    int           lang_used;   /* 实际使用的 cx_ttsf_lang_t */
    int           enc_used;    /* 实际使用的 cx_ttsf_enc_t */
    int           engine_real; /* 1 = 真引擎发声, 0 = 假引擎(提示音) */
    char          engine[CX_TTSF_ENGINE_MAX]; /* 引擎名 */
} cx_ttsf_stat_t;

/* ------------------------------------------------------------------ */
/* 接口                                                                */
/* ------------------------------------------------------------------ */

/** 用默认值填充配置. */
void cx_ttsf_cfg_default(cx_ttsf_cfg_t *cfg);

/**
 * 只探测不合成: 判断编码/语言, 统计字数.
 * @param lang_out  可空, 输出 cx_ttsf_lang_t
 * @param enc_out   可空, 输出 cx_ttsf_enc_t
 * @param chars_out 可空, 输出可读字符数
 * @return CX_TTSF_OK 或负错误码
 */
int cx_ttsf_detect(const char *txt_path, int *lang_out, int *enc_out,
                   unsigned int *chars_out);

/**
 * 文本文件 -> AMR 文件. 阻塞到全部合成完毕.
 *
 * @param txt_path  输入 txt
 * @param amr_path  输出 .amr (已存在则覆盖)
 * @param cfg       可空 (空 = 全默认)
 * @param st        可空, 输出统计 (含实际用的引擎名)
 * @return CX_TTSF_OK 或负错误码
 */
int cx_ttsf_txt_to_amr(const char *txt_path, const char *amr_path,
                       const cx_ttsf_cfg_t *cfg, cx_ttsf_stat_t *st);

/**
 * AMR 文件 -> WAV (8kHz/16bit/单声道), 转出来任何播放器都能放.
 * @return CX_TTSF_OK / CX_TTSF_ERR_WAV_IO / CX_TTSF_ERR_AMR_IO
 */
int cx_ttsf_amr_to_wav(const char *amr_path, const char *wav_path);

/**
 * 播放一个 AMR 文件 (内部先解码成临时 wav, 再交给系统播放器).
 * 播放器按 paplay -> aplay -> ffplay -> play(sox) 的顺序找第一个可用的.
 * @param timeout_ms 预留, 传 0 即可 (播放器自己管生命周期)
 * @return CX_TTSF_OK / CX_TTSF_ERR_PLAY (没找到播放器)
 */
int cx_ttsf_play_amr(const char *amr_path, int timeout_ms);

/** 错误码 -> 中文描述. */
const char *cx_ttsf_strerror(int code);

/** 库版本. */
const char *cx_ttsf_version(void);

/** 当前可用的合成引擎名 ("espeak-ng"/"espeak"/"stub"/"none"). */
const char *cx_ttsf_engine_name(void);

#ifdef __cplusplus
}
#endif

#endif /* CX_TTS_FILE_H */
