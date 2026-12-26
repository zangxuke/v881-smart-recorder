/**
 * @file    cx_tts_engine.h
 * @brief   纯软件端语音合成后端 (espeak-ng / 内置假引擎).
 *
 * 这一层只干一件事: 给一段 UTF-8 文本, 吐出 8kHz/16bit/单声道 PCM.
 * 上层 (cx_tts_file.c) 不关心声音是谁合成的, 只管拿 PCM 去编码成 AMR.
 *
 * 为什么需要外部引擎: 文字 -> 波形 是语音合成, 不是格式转换, 纯 C 写不出来.
 * 现成的路子有两条, 本层都支持, 自动挑更好的那条:
 *   1) edge-tts  (微软神经网络音色, 接近真人, 要联网 + python3 + edge-tts 包)
 *      —— 通过 tools/edge_tts_bridge.py 调用, 中文清晰可懂, 推荐;
 *   2) espeak-ng (纯离线, 共振峰合成, 机械音, 中文只能听出"是中文"但听不清字).
 * 没装引擎时可以用内置假引擎(正弦音)把流程跑通, 便于自测.
 *
 * 用法:
 *      cx_tts_engine_cfg_t ec = {0};
 *      ec.speed_wpm = 175;
 *      cx_tts_engine_open(&ec);
 *      short *pcm = NULL; size_t n = 0;
 *      cx_tts_engine_speak(CX_TTS_VOICE_ZH, text, len, &pcm, &n);
 *      ... 用 pcm[0..n) ...
 *      free(pcm);
 *      cx_tts_engine_close();
 */

#ifndef CX_TTS_ENGINE_H
#define CX_TTS_ENGINE_H

#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

/* 输出固定 8kHz/16bit/mono, 正好是 AMR-NB 的采样率 */
#define CX_TTS_PCM_RATE 8000

typedef enum {
    CX_TTS_VOICE_ZH = 0, /* 中文 (普通话) */
    CX_TTS_VOICE_EN = 1  /* 英文 */
} cx_tts_voice_t;

typedef struct {
    const char *cmd;     /* 引擎命令. 特殊值 "edge" = 走 edge-tts 桥 (音质最好);
                          * NULL/"" = 自动探测 edge -> espeak-ng -> espeak */
    int  speed_wpm;      /* 语速, 词/分. espeak 默认 175, 有效范围约 80~450 */
    int  speed_pct;      /* 语速百分比 -100~+100, 给 edge 这类按百分比调速的引擎用 */
    int  amplitude;      /* 音量 0~200, 0 = 用引擎默认 */
    int  pitch;          /* 音高 0~99, 0 = 用引擎默认 */
    int  allow_stub;     /* 1 = 没有真引擎时用内置正弦音顶替; 0 = 直接报错 */
    int  verbose;        /* 1 = 打印实际执行的命令 */
    const char *tmp_dir; /* 临时 wav 放哪, NULL = 环境变量 TMPDIR 或 /tmp */
} cx_tts_engine_cfg_t;

/**
 * 自定义合成回调: 移植到板子/别的平台时, 把自家的 TTS 引擎接在这里.
 *
 * @param user  注册时给的回调私有指针
 * @param voice CX_TTS_VOICE_ZH / CX_TTS_VOICE_EN
 * @param utf8  待合成文本 (UTF-8, 不一定 NUL 结尾)
 * @param len   字节数
 * @param out   输出 PCM 缓冲指针; 首次传 *out=NULL 由回调 malloc, 也可以往已有
 *              缓冲追加(realloc), 每样本 16bit 单声道
 * @param out_n 输入已有样本数, 输出总样本数
 * @return 0=成功, 负=失败
 *
 * 注意: 采样率必须是 8kHz, 与 AMR-NB 对齐; 不是 8k 的请自己先重采样.
 * 注册后本模块不再调用任何外部命令, 也不做 wav 解析, 直接拿 PCM 去编码.
 */
typedef int (*cx_tts_engine_fn)(void *user, int voice,
                                const char *utf8, int len,
                                short **out, size_t *out_n);

/**
 * 安装自定义后端 (覆盖外部命令探测).
 * 传 fn=NULL 表示卸载, 回到 espeak-ng/espeak 探测逻辑.
 * 适合: 嵌入式板子上的 TTS 引擎、别的平台的合成库.
 */
void cx_tts_engine_set_backend(cx_tts_engine_fn fn, void *user);


/** 打开引擎 (进程内单例, 可重复调用). @return 0=成功, 负=失败 */
int cx_tts_engine_open(const cx_tts_engine_cfg_t *cfg);

/** 关闭引擎, 释放临时资源. */
void cx_tts_engine_close(void);

/**
 * 实际使用的后端名字: "edge-tts" / "espeak-ng" / "espeak" / "stub" / "none".
 * 用于日志和统计, 调用方可以据此提示"当前是假引擎, 声音是提示音".
 */
const char *cx_tts_engine_name(void);

/** 1 = 真引擎 (能发出人声), 0 = 假引擎, 负 = 没打开. */
int cx_tts_engine_is_real(void);

/**
 * 合成一段文本.
 *
 * @param voice   用哪种语言发音
 * @param utf8    文本 (UTF-8, 不需要 NUL 结尾, 长度由 len 给)
 * @param len     字节数
 * @param out     输出 PCM 缓冲. 传 *out=NULL 时由本函数 malloc;
 *                传已有指针时按需 realloc 并在末尾追加.
 * @param out_n   输入时为 *out 已有的样本数, 输出时为追加后的总样本数
 * @return 0=成功, 负=失败 (引擎不存在/执行失败/wav 解析失败)
 */
int cx_tts_engine_speak(cx_tts_voice_t voice, const char *utf8, int len,
                        short **out, size_t *out_n);

/** 往 PCM 缓冲末尾追加 ms 毫秒静音 (用于句间停顿). */
int cx_tts_pcm_silence(short **out, size_t *out_n, int ms);

/** 释放 cx_tts_engine_speak 分配的缓冲. */
void cx_tts_pcm_free(short *pcm);

#ifdef __cplusplus
}
#endif

#endif /* CX_TTS_ENGINE_H */
