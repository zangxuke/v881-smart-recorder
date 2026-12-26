/**
 * @file    cx_rec_ctl.c
 * @brief   录像参数控制面实现 (见 cx_rec_ctl.h)
 *
 * 音量部分从 sip/cx_sip_vol.c 摘出麦克风那一路, 不链接 libcxsip,
 * 保持 MQTT 模块对 SIP 零依赖。没有 libasound 时编译通过但音量接口返回 -2。
 */

#include "cx_rec_ctl.h"

#include <ctype.h>
#include <stdarg.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

#ifdef CX_HAVE_ALSA
#include <alsa/asoundlib.h>
#endif

typedef struct {
    unsigned w, h;
    unsigned fps;
    unsigned kbps;
    int      volume_pct;
} cx_rec_cfg_t;

static struct {
    pthread_mutex_t lock;
    cx_rec_cfg_t cfg;
    char err[160];

#ifdef CX_HAVE_ALSA
    snd_mixer_t      *mix;
    snd_mixer_elem_t *mic;
    long              mic_min, mic_max;
    int               mic_cap;
#endif
    int opened;
    int failed;
    char dev[32];
} v = {
    .lock = PTHREAD_MUTEX_INITIALIZER,
    .cfg  = { 1920, 1080, 25, 2500, 48 },
};

static void set_err(const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(v.err, sizeof(v.err), fmt, ap);
    va_end(ap);
}

const char *cx_rec_ctl_last_error(void)
{
    return v.err;
}

static int clamp_pct(int pct)
{
    if (pct < 0) return 0;
    if (pct > 100) return 100;
    return pct;
}

/* 1080p 压到 25fps, 与 sip/cx_sip_vneg.c 的能力限制一致 */
static int fps_allowed(unsigned w, unsigned h, unsigned fps)
{
    if (fps < 1 || fps > 30)
        return 0;
    if (w * h > 1280u * 720u && fps > 25)
        return 0;
    return 1;
}

void cx_rec_ctl_default(void)
{
    pthread_mutex_lock(&v.lock);
    v.cfg.w = 1920;
    v.cfg.h = 1080;
    v.cfg.fps = 25;
    v.cfg.kbps = 2500;
    v.cfg.volume_pct = 48;
    snprintf(v.err, sizeof(v.err), "ok");
    pthread_mutex_unlock(&v.lock);
}

/* ------------------------------------------------------------------ */
/* ALSA 麦克风采集音量 (可选)                                          */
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

static int raw2pct(long raw, long min, long max)
{
    if (max <= min) return 0;
    if (raw <= min) return 0;
    if (raw >= max) return 100;
    return (int)(((raw - min) * 100 + (max - min) / 2) / (max - min));
}

static long pct2raw(int pct, long min, long max)
{
    if (max <= min) return min;
    return min + (long)(((max - min) * (long)clamp_pct(pct) + 50) / 100);
}

static snd_mixer_elem_t *find_by_numid(snd_mixer_t *mix, int numid)
{
    snd_mixer_elem_t *e;
    snd_mixer_selem_id_t *id = NULL;

    if (numid <= 0 || snd_mixer_selem_id_malloc(&id) < 0)
        return NULL;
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

static int name_match(const char *n, const char *want)
{
    size_t lw, ln;

    if (!n || !want) return 0;
    if (!strcasecmp(n, want)) return 1;
    lw = strlen(want);
    ln = strlen(n);
    if (ln <= lw || strncasecmp(n, want, lw))
        return 0;
    n += lw;
    return !strcasecmp(n, " Volume") || !strcasecmp(n, " Capture Volume") ||
           !strcasecmp(n, " Playback Volume") || !strcasecmp(n, " Switch");
}

static snd_mixer_elem_t *find_by_name(snd_mixer_t *mix, const char *name)
{
    snd_mixer_elem_t *e;

    if (!name || !*name) return NULL;
    for (e = snd_mixer_first_elem(mix); e; e = snd_mixer_elem_next(e)) {
        if (name_match(snd_mixer_selem_get_name(e), name))
            return e;
    }
    return NULL;
}

static int probe_elem(snd_mixer_elem_t *e, long *min, long *max, int *is_capture)
{
    if (!e) return -1;
    if (snd_mixer_selem_has_capture_volume(e)) {
        snd_mixer_selem_get_capture_volume_range(e, min, max);
        *is_capture = 1;
        return 0;
    }
    if (snd_mixer_selem_has_playback_volume(e)) {
        snd_mixer_selem_get_playback_volume_range(e, min, max);
        *is_capture = 0;
        return 0;
    }
    return -1;
}

static int vol_open_locked(void)
{
    static const char *const mic_alias[] = {
        "ADC1", "ADC", "Mic", "MIC1", "Capture", NULL
    };
    int err, i;
    snd_mixer_elem_t *e;

    if (v.opened) return 0;
    if (v.failed) return -1;

    snprintf(v.dev, sizeof(v.dev), "%s", env_or("CX_MIXER_DEV", "hw:0"));
    err = snd_mixer_open(&v.mix, 0);
    if (err < 0) goto fail;
    err = snd_mixer_attach(v.mix, v.dev);
    if (err < 0) goto fail;
    err = snd_mixer_selem_register(v.mix, NULL, NULL);
    if (err < 0) goto fail;
    err = snd_mixer_load(v.mix);
    if (err < 0) goto fail;

    e = find_by_numid(v.mix, env_int("CX_MIC_NUMID", 11));
    if (!e) e = find_by_name(v.mix, env_or("CX_MIC_CTRL", "ADC1"));
    for (i = 0; !e && mic_alias[i]; i++)
        e = find_by_name(v.mix, mic_alias[i]);
    v.mic = e;
    if (!v.mic || probe_elem(v.mic, &v.mic_min, &v.mic_max, &v.mic_cap) < 0) {
        v.mic = NULL;
        goto fail;
    }
    v.opened = 1;
    return 0;

fail:
    set_err("打开 %s 的麦克风音量控件失败", v.dev);
    if (v.mix) {
        snd_mixer_close(v.mix);
        v.mix = NULL;
    }
    v.failed = 1;
    return -1;
}

static int elem_get(void)
{
    long raw = 0, sum = 0;
    int ch, n = 0;

    for (ch = 0; ch <= SND_MIXER_SCHN_LAST; ch++) {
        int has = v.mic_cap ?
            snd_mixer_selem_has_capture_channel(v.mic, (snd_mixer_selem_channel_id_t)ch) :
            snd_mixer_selem_has_playback_channel(v.mic, (snd_mixer_selem_channel_id_t)ch);
        if (!has) continue;
        if (v.mic_cap)
            snd_mixer_selem_get_capture_volume(v.mic, (snd_mixer_selem_channel_id_t)ch, &raw);
        else
            snd_mixer_selem_get_playback_volume(v.mic, (snd_mixer_selem_channel_id_t)ch, &raw);
        sum += raw;
        n++;
    }
    if (!n) return -1;
    return raw2pct(sum / n, v.mic_min, v.mic_max);
}

static int elem_set(int pct)
{
    long raw = pct2raw(pct, v.mic_min, v.mic_max);
    int ch, n = 0;

    for (ch = 0; ch <= SND_MIXER_SCHN_LAST; ch++) {
        int has = v.mic_cap ?
            snd_mixer_selem_has_capture_channel(v.mic, (snd_mixer_selem_channel_id_t)ch) :
            snd_mixer_selem_has_playback_channel(v.mic, (snd_mixer_selem_channel_id_t)ch);
        if (!has) continue;
        if (v.mic_cap) {
            if (snd_mixer_selem_set_capture_volume(v.mic, (snd_mixer_selem_channel_id_t)ch, raw) >= 0)
                n++;
        } else {
            if (snd_mixer_selem_set_playback_volume(v.mic, (snd_mixer_selem_channel_id_t)ch, raw) >= 0)
                n++;
        }
    }
    if (!n) return -1;
    snd_mixer_handle_events(v.mix);
    return 0;
}

#endif /* CX_HAVE_ALSA */

int cx_rec_ctl_volume_percent(void)
{
#ifdef CX_HAVE_ALSA
    int ret;

    pthread_mutex_lock(&v.lock);
    if (vol_open_locked() < 0) {
        pthread_mutex_unlock(&v.lock);
        return CX_REC_ERR_ALSA;
    }
    ret = elem_get();
    pthread_mutex_unlock(&v.lock);
    return ret < 0 ? CX_REC_ERR_ALSA : ret;
#else
    set_err("本构建没有 libasound, 音量接口不可用");
    return CX_REC_ERR_ALSA;
#endif
}

/* ------------------------------------------------------------------ */
/* 参数读写                                                            */
/* ------------------------------------------------------------------ */

int cx_rec_ctl_set_fps(int fps)
{
    int ok;

    pthread_mutex_lock(&v.lock);
    ok = fps_allowed(v.cfg.w, v.cfg.h, (unsigned)fps);
    if (!ok) {
        set_err("fps 必须在 1~30, 1080p 上限 25 (当前 %ux%u)",
                v.cfg.w, v.cfg.h);
        pthread_mutex_unlock(&v.lock);
        return CX_REC_ERR_PARAM;
    }
    v.cfg.fps = (unsigned)fps;
    set_err("ok");
    pthread_mutex_unlock(&v.lock);
    return CX_REC_OK;
}

int cx_rec_ctl_set_resolution(const char *value)
{
    const char *s = value ? value : "";
    unsigned w = 0, h = 0;
    char *end = NULL;

    while (*s && (isspace((unsigned char)*s) || *s == '"'))
        s++;
    w = (unsigned)strtoul(s, &end, 10);
    if (end == s || (*end != 'x' && *end != 'X')) {
        set_err("resolution 格式应为 \"1280x720\"");
        return CX_REC_ERR_PARAM;
    }
    s = end + 1;
    h = (unsigned)strtoul(s, &end, 10);
    if (end == s) {
        set_err("resolution 格式应为 \"1280x720\"");
        return CX_REC_ERR_PARAM;
    }

    pthread_mutex_lock(&v.lock);
    if (!((w == 320  && h == 180)  ||
          (w == 640  && h == 360)  ||
          (w == 1280 && h == 720)  ||
          (w == 1920 && h == 1080))) {
        set_err("分辨率必须是 320x180/640x360/1280x720/1920x1080");
        pthread_mutex_unlock(&v.lock);
        return CX_REC_ERR_PARAM;
    }
    if (!fps_allowed(w, h, v.cfg.fps)) {
        set_err("当前 %ufps 超出 %ux%u 的上限", v.cfg.fps, w, h);
        pthread_mutex_unlock(&v.lock);
        return CX_REC_ERR_PARAM;
    }
    v.cfg.w = w;
    v.cfg.h = h;
    set_err("ok");
    pthread_mutex_unlock(&v.lock);
    return CX_REC_OK;
}

int cx_rec_ctl_set_bitrate(int kbps)
{
    if (kbps < 64 || kbps > 4000) {
        set_err("bitrate 必须在 64~4000 kbit/s");
        return CX_REC_ERR_PARAM;
    }
    pthread_mutex_lock(&v.lock);
    v.cfg.kbps = (unsigned)kbps;
    set_err("ok");
    pthread_mutex_unlock(&v.lock);
    return CX_REC_OK;
}

int cx_rec_ctl_set_volume(int pct)
{
#ifdef CX_HAVE_ALSA
    int ret;

    if (pct < 0 || pct > 100) {
        set_err("volume 必须在 0~100");
        return CX_REC_ERR_PARAM;
    }
    pthread_mutex_lock(&v.lock);
    if (vol_open_locked() < 0) {
        pthread_mutex_unlock(&v.lock);
        return CX_REC_ERR_ALSA;
    }
    ret = elem_set(clamp_pct(pct));
    if (ret < 0) {
        set_err("设置 ADC1 采集音量失败");
        pthread_mutex_unlock(&v.lock);
        return CX_REC_ERR_ALSA;
    }
    v.cfg.volume_pct = clamp_pct(pct);
    set_err("ok");
    pthread_mutex_unlock(&v.lock);
    return CX_REC_OK;
#else
    (void)pct;
    set_err("本构建没有 libasound, 音量接口不可用");
    return CX_REC_ERR_ALSA;
#endif
}

void cx_rec_ctl_get(unsigned *w, unsigned *h, unsigned *fps,
                    unsigned *kbps, int *volume_pct)
{
    pthread_mutex_lock(&v.lock);
    if (w) *w = v.cfg.w;
    if (h) *h = v.cfg.h;
    if (fps) *fps = v.cfg.fps;
    if (kbps) *kbps = v.cfg.kbps;
    if (volume_pct) *volume_pct = v.cfg.volume_pct;
    pthread_mutex_unlock(&v.lock);
}
