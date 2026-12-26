/**
 * @file    cx_sip_vol.c
 * @brief   板载 codec 的音量控制 (喇叭 / 麦克风), 走 ALSA mixer.
 *
 * 为什么单独一个文件:
 *   音量跟 baresip 的会话状态没关系, 通话中、待机时都要能调 (现场按键调音量
 *   就是通话中按的), 所以不能塞进 cx_sip.c 的"投递到事件循环线程"那套里,
 *   这里自己带一把锁, 任何线程随时可调。
 *
 * 用法 (业务侧):
 *      cx_sip_spk_vol_set_percent(85);   // 0~100
 *      cx_sip_spk_vol_bump(+5);          // 按键"音量+", 返回新值
 *      cx_sip_spk_vol_percent();         // 读当前值
 *
 * 控件名不是硬编码: 先看环境变量, 再按名字找, 再按 numid 找。
 *      CX_MIXER_DEV=hw:0     mixer 设备
 *      CX_SPK_CTRL=DACL      喇叭音量控件名
 *      CX_SPK_NUMID=10       喇叭音量控件 numid (名字找不到时用)
 *      CX_MIC_CTRL=ADC1      麦克风音量控件名
 *      CX_MIC_NUMID=11       麦克风音量控件 numid
 * 全志 V861 (FoxPi) 上的对应关系是 DACL=numid 10、ADC1=numid 11。
 *
 * 没有 libasound (PC 上没装 alsa-lib) 时整个文件退化成 -11 (CX_SIP_ERR_UNSUP),
 * 不影响其它功能。
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <pthread.h>

#include "cx_sip.h"

#ifdef CX_HAVE_ALSA
#include <alsa/asoundlib.h>
#endif

/* ------------------------------------------------------------------ */
/* 内部状态                                                            */
/* ------------------------------------------------------------------ */
static struct {
    pthread_mutex_t lock;
    int  opened;                /* 1 = mixer 已打开并找到控件 */
    int  failed;                /* 1 = 打开失败过, 别每次调用都重试刷日志 */

#ifdef CX_HAVE_ALSA
    snd_mixer_t      *mix;
    snd_mixer_elem_t *spk;
    snd_mixer_elem_t *mic;
    long spk_min, spk_max;
    long mic_min, mic_max;
    int  spk_cap;               /* 1 = 该控件是 capture 音量 (少见) */
    int  mic_cap;
#endif

    char dev[32];
} v = { .lock = PTHREAD_MUTEX_INITIALIZER };   /* 其余字段静态零初始化 */

/* ------------------------------------------------------------------ */
/* 小工具                                                             */
/* ------------------------------------------------------------------ */
#ifdef CX_HAVE_ALSA
static const char *env_or(const char *name, const char *def)
{
    const char *s = getenv(name);
    return (s && *s) ? s : def;
}

static int env_int(const char *name, int def)
{
    const char *s = getenv(name);
    return (s && *s) ? atoi(s) : def;
}
#endif

static int clamp_pct(int pct)
{
    if (pct < 0)   return 0;
    if (pct > 100) return 100;
    return pct;
}

#ifdef CX_HAVE_ALSA

/* raw -> 0~100 */
static int raw2pct(long raw, long min, long max)
{
    if (max <= min) return 0;
    if (raw <= min) return 0;
    if (raw >= max) return 100;
    return (int)(((raw - min) * 100 + (max - min) / 2) / (max - min));
}

/* 0~100 -> raw */
static long pct2raw(int pct, long min, long max)
{
    if (max <= min) return min;
    return min + (long)(((max - min) * (long)clamp_pct(pct) + 50) / 100);
}

/* 按 numid 找控件; numid <= 0 时返回 NULL
 * 遍历用 snd_mixer_elem_next(): 1.1.x 只有这个名字, 1.2 才加了 snd_mixer_next_elem
 * 这个别名。用老名字两个版本都能编 (Tina SDK 里就是 1.1.8)。 */
static snd_mixer_elem_t *find_by_numid(snd_mixer_t *mix, int numid)
{
    snd_mixer_elem_t *e;
    snd_mixer_selem_id_t *id = NULL;

    if (numid <= 0) return NULL;
    if (snd_mixer_selem_id_malloc(&id) < 0) return NULL;

    for (e = snd_mixer_first_elem(mix); e; e = snd_mixer_elem_next(e)) {
        snd_mixer_selem_get_id(e, id);
        if ((int)snd_mixer_selem_id_get_index(id) == numid) {
            snd_mixer_selem_id_free(id);
            return e;
        }
    }
    snd_mixer_selem_id_free(id);
    return NULL;
}

/* 控件名匹配.
 * ALSA 的 simple mixer 约定: kcontrol 叫 "DACL Playback Volume" 时 selem 名是
 * "DACL"; 但有的驱动直接叫 "DACL Volume", selem 名就带上了后缀。
 * 所以除了完全相等, 还接受 "<名字> Volume / Playback Volume / Capture Volume"。 */
static int name_match(const char *n, const char *want)
{
    size_t lw, ln;

    if (!n || !*n || !want || !*want) return 0;

    lw = strlen(want);
    if (!strcasecmp(n, want)) return 1;

    ln = strlen(n);
    if (ln > lw && !strncasecmp(n, want, lw) && (n[lw] == ' ' || n[lw] == '_')) {
        const char *rest = n + lw;

        if (!strcasecmp(rest, " volume") ||
            !strcasecmp(rest, " playback volume") ||
            !strcasecmp(rest, " capture volume") ||
            !strcasecmp(rest, " switch"))
            return 1;
    }
    return 0;
}

/* 按名字找控件 */
static snd_mixer_elem_t *find_by_name(snd_mixer_t *mix, const char *name)
{
    snd_mixer_elem_t *e;

    if (!name || !*name) return NULL;
    for (e = snd_mixer_first_elem(mix); e; e = snd_mixer_elem_next(e)) {
        if (name_match(snd_mixer_selem_get_name(e), name)) return e;
    }
    return NULL;
}

/* 现场排错用: CX_VOL_DEBUG=1 时把所有控件名和范围打出来 */
static int probe_elem(snd_mixer_elem_t *e, long *min, long *max, int *is_capture);

static void dump_elems(snd_mixer_t *mix)
{
    snd_mixer_elem_t *e;
    long min = 0, max = 0;
    int cap = 0;

    if (!env_int("CX_VOL_DEBUG", 0)) return;

    fprintf(stderr, "[vol] %s 上的控件:\n", v.dev);
    for (e = snd_mixer_first_elem(mix); e; e = snd_mixer_elem_next(e)) {
        const char *n = snd_mixer_selem_get_name(e);

        if (probe_elem(e, &min, &max, &cap) == 0)
            fprintf(stderr, "[vol]   %-24s %s  %ld~%ld\n",
                    n ? n : "?", cap ? "capture " : "playback", min, max);
        else
            fprintf(stderr, "[vol]   %-24s (无音量属性)\n", n ? n : "?");
    }
}

/* 名字 + 一组常见别名, 谁先命中用谁 */
static snd_mixer_elem_t *find_ctrl(snd_mixer_t *mix, const char *name, int numid,
                                   const char *const *aliases)
{
    snd_mixer_elem_t *e;
    int i;

    e = find_by_numid(mix, numid);
    if (e) return e;
    e = find_by_name(mix, name);
    if (e) return e;
    for (i = 0; aliases && aliases[i]; i++) {
        e = find_by_name(mix, aliases[i]);
        if (e) return e;
    }
    return NULL;
}

/* 控件当前是 playback 还是 capture 音量, 顺便记下范围 */
static int probe_elem(snd_mixer_elem_t *e, long *min, long *max, int *is_capture)
{
    if (!e) return -1;

    if (snd_mixer_selem_has_playback_volume(e)) {
        snd_mixer_selem_get_playback_volume_range(e, min, max);
        *is_capture = 0;
        return 0;
    }
    if (snd_mixer_selem_has_capture_volume(e)) {
        snd_mixer_selem_get_capture_volume_range(e, min, max);
        *is_capture = 1;
        return 0;
    }
    return -1;
}

/* 把某个 switch 类控件拨到 on (SPK / LINEOUTL 之类); 找不到就算了 */
static void switch_on(snd_mixer_t *mix, const char *name)
{
    snd_mixer_elem_t *e = find_by_name(mix, name);
    int ch;

    if (!e) return;
    if (snd_mixer_selem_has_playback_switch(e)) {
        for (ch = 0; ch <= SND_MIXER_SCHN_LAST; ch++) {
            if (snd_mixer_selem_has_playback_channel(e, (snd_mixer_selem_channel_id_t)ch))
                snd_mixer_selem_set_playback_switch(e, (snd_mixer_selem_channel_id_t)ch, 1);
        }
    }
}

/* 打开 mixer 并把两个控件都找出来. 调用方持锁. */
static int vol_open_locked(void)
{
    static const char *const spk_alias[] = { "DACL", "DAC", "Speaker", "Master", "Playback", NULL };
    static const char *const mic_alias[] = { "ADC1", "ADC", "Mic", "MIC1", "Capture", NULL };
    int err;

    if (v.opened) return CX_SIP_OK;
    if (v.failed) return CX_SIP_ERR_UNSUP;

    snprintf(v.dev, sizeof(v.dev), "%s", env_or("CX_MIXER_DEV", "hw:0"));

    err = snd_mixer_open(&v.mix, 0);
    if (err < 0) {
        fprintf(stderr, "[vol] snd_mixer_open: %s\n", snd_strerror(err));
        goto fail;
    }
    err = snd_mixer_attach(v.mix, v.dev);
    if (err < 0) {
        fprintf(stderr, "[vol] attach %s: %s\n", v.dev, snd_strerror(err));
        goto fail;
    }
    err = snd_mixer_selem_register(v.mix, NULL, NULL);
    if (err < 0) {
        fprintf(stderr, "[vol] selem_register: %s\n", snd_strerror(err));
        goto fail;
    }
    /* 第一次 load 必须做, 否则控件链是空的 */
    err = snd_mixer_load(v.mix);
    if (err < 0) {
        fprintf(stderr, "[vol] mixer_load: %s\n", snd_strerror(err));
        goto fail;
    }

    /* 喇叭通路上的静音开关顺手拨开, 免得"音量调满了还是没声" */
    switch_on(v.mix, "SPK");
    switch_on(v.mix, "LINEOUTL");

    dump_elems(v.mix);

    v.spk = find_ctrl(v.mix, env_or("CX_SPK_CTRL", "DACL"),
                      env_int("CX_SPK_NUMID", 0), spk_alias);
    v.mic = find_ctrl(v.mix, env_or("CX_MIC_CTRL", "ADC1"),
                      env_int("CX_MIC_NUMID", 0), mic_alias);

    if (v.spk && probe_elem(v.spk, &v.spk_min, &v.spk_max, &v.spk_cap) < 0) {
        fprintf(stderr, "[vol] %s 没有音量属性\n", snd_mixer_selem_get_name(v.spk));
        v.spk = NULL;
    }
    if (v.mic && probe_elem(v.mic, &v.mic_min, &v.mic_max, &v.mic_cap) < 0) {
        fprintf(stderr, "[vol] %s 没有音量属性\n", snd_mixer_selem_get_name(v.mic));
        v.mic = NULL;
    }
    if (!v.spk && !v.mic) {
        fprintf(stderr, "[vol] %s 上没找到可用的音量控件\n", v.dev);
        goto fail;
    }

    v.opened = 1;
    return CX_SIP_OK;

fail:
    if (v.mix) {
        snd_mixer_close(v.mix);
        v.mix = NULL;
    }
    v.spk = v.mic = NULL;
    v.failed = 1;
    return CX_SIP_ERR_UNSUP;
}

/* 读/写一个控件. 调用方持锁且已 open. */
static int elem_get(snd_mixer_elem_t *e, int is_capture, long min, long max)
{
    long sum = 0, raw = 0;
    int ch, n = 0;

    if (!e) return CX_SIP_ERR_UNSUP;

    /* 多声道取平均; sunxi 的 DACL/ADC1 都是单声道, 循环一次就够 */
    for (ch = 0; ch <= SND_MIXER_SCHN_LAST; ch++) {
        if (is_capture) {
            if (!snd_mixer_selem_has_capture_channel(e, (snd_mixer_selem_channel_id_t)ch))
                continue;
            if (snd_mixer_selem_get_capture_volume(e, (snd_mixer_selem_channel_id_t)ch, &raw) < 0)
                continue;
        } else {
            if (!snd_mixer_selem_has_playback_channel(e, (snd_mixer_selem_channel_id_t)ch))
                continue;
            if (snd_mixer_selem_get_playback_volume(e, (snd_mixer_selem_channel_id_t)ch, &raw) < 0)
                continue;
        }
        sum += raw;
        n++;
    }
    if (!n) return CX_SIP_ERR_UNSUP;

    return raw2pct(sum / n, min, max);
}

static int elem_set(snd_mixer_elem_t *e, int is_capture, long min, long max, int pct)
{
    long raw = pct2raw(pct, min, max);
    int ch, n = 0;

    if (!e) return CX_SIP_ERR_UNSUP;

    for (ch = 0; ch <= SND_MIXER_SCHN_LAST; ch++) {
        if (is_capture) {
            if (!snd_mixer_selem_has_capture_channel(e, (snd_mixer_selem_channel_id_t)ch))
                continue;
            if (snd_mixer_selem_set_capture_volume(e, (snd_mixer_selem_channel_id_t)ch, raw) >= 0)
                n++;
        } else {
            if (!snd_mixer_selem_has_playback_channel(e, (snd_mixer_selem_channel_id_t)ch))
                continue;
            if (snd_mixer_selem_set_playback_volume(e, (snd_mixer_selem_channel_id_t)ch, raw) >= 0)
                n++;
        }
    }
    if (!n) return CX_SIP_ERR_UNSUP;

    /* 有些 codec 的寄存器要等 control 接口刷新后才生效 */
    snd_mixer_handle_events(v.mix);
    return CX_SIP_OK;
}

#endif /* CX_HAVE_ALSA */

/* ------------------------------------------------------------------ */
/* 对外接口                                                            */
/* ------------------------------------------------------------------ */

int cx_sip_spk_vol_percent(void)
{
#ifdef CX_HAVE_ALSA
    int ret;

    pthread_mutex_lock(&v.lock);
    if (vol_open_locked() != CX_SIP_OK) {
        pthread_mutex_unlock(&v.lock);
        return CX_SIP_ERR_UNSUP;
    }
    ret = elem_get(v.spk, v.spk_cap, v.spk_min, v.spk_max);
    pthread_mutex_unlock(&v.lock);
    return ret;
#else
    return CX_SIP_ERR_UNSUP;
#endif
}

int cx_sip_spk_vol_set_percent(int pct)
{
#ifdef CX_HAVE_ALSA
    int ret;

    pthread_mutex_lock(&v.lock);
    if (vol_open_locked() != CX_SIP_OK) {
        pthread_mutex_unlock(&v.lock);
        return CX_SIP_ERR_UNSUP;
    }
    ret = elem_set(v.spk, v.spk_cap, v.spk_min, v.spk_max, clamp_pct(pct));
    pthread_mutex_unlock(&v.lock);
    return ret;
#else
    (void)pct;
    return CX_SIP_ERR_UNSUP;
#endif
}

int cx_sip_spk_vol_bump(int delta_pct)
{
    int cur = cx_sip_spk_vol_percent();

    if (cur < 0) return cur;
    return cx_sip_spk_vol_set_percent(clamp_pct(cur + delta_pct));
}

int cx_sip_mic_vol_percent(void)
{
#ifdef CX_HAVE_ALSA
    int ret;

    pthread_mutex_lock(&v.lock);
    if (vol_open_locked() != CX_SIP_OK) {
        pthread_mutex_unlock(&v.lock);
        return CX_SIP_ERR_UNSUP;
    }
    ret = elem_get(v.mic, v.mic_cap, v.mic_min, v.mic_max);
    pthread_mutex_unlock(&v.lock);
    return ret;
#else
    return CX_SIP_ERR_UNSUP;
#endif
}

int cx_sip_mic_vol_set_percent(int pct)
{
#ifdef CX_HAVE_ALSA
    int ret;

    pthread_mutex_lock(&v.lock);
    if (vol_open_locked() != CX_SIP_OK) {
        pthread_mutex_unlock(&v.lock);
        return CX_SIP_ERR_UNSUP;
    }
    ret = elem_set(v.mic, v.mic_cap, v.mic_min, v.mic_max, clamp_pct(pct));
    pthread_mutex_unlock(&v.lock);
    return ret;
#else
    (void)pct;
    return CX_SIP_ERR_UNSUP;
#endif
}

int cx_sip_mic_vol_bump(int delta_pct)
{
    int cur = cx_sip_mic_vol_percent();

    if (cur < 0) return cur;
    return cx_sip_mic_vol_set_percent(clamp_pct(cur + delta_pct));
}

int cx_sip_vol_close(void)
{
#ifdef CX_HAVE_ALSA
    pthread_mutex_lock(&v.lock);
    if (v.mix) {
        snd_mixer_close(v.mix);
        v.mix = NULL;
    }
    v.spk = v.mic = NULL;
    v.opened = 0;
    v.failed = 0;
    pthread_mutex_unlock(&v.lock);
#endif
    return CX_SIP_OK;
}
