/**
 * @file    cx_mqtt.c
 * @brief   记录仪 MQTT 通信模块实现 (Paho, 独立于 SIP)
 *
 * 只依赖: libc + pthread + libpaho-mqtt3c (C 同步客户端)。
 */

#include "cx_mqtt.h"

#include <MQTTClient.h>

#include <ctype.h>
#include <errno.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

/* ------------------------------------------------------------------ */
/* 内部状态                                                            */
/* ------------------------------------------------------------------ */
typedef struct {
    cx_mqtt_cfg_t cfg;

    int   initialized;
    volatile int running;
    int   cond_ready;

    MQTTClient client;          /* 只在 cli_mtx 下访问 */
    int        client_live;
    int        connected;

    pthread_t  worker_tid;
    pthread_t  hb_tid;
    pthread_t  pub_tid;
    int        worker_started;
    int        hb_started;
    int        pub_started;

    pthread_mutex_t cfg_mtx;    /* 保护 cfg / 回调 / last_hb */
    pthread_mutex_t cli_mtx;    /* 保护 client / connected */
    pthread_mutex_t wait_mtx;   /* 配合 wait_cond */
    pthread_cond_t  wait_cond;  /* 时钟域 = CLOCK_MONOTONIC */

    struct timespec t0;
    struct timespec last_hb;

    cx_mqtt_property_set_cb prop_cb;
    void                   *prop_user;

    int   verbose;
    char  last_error[256];
} cx_mqtt_ctx;

static cx_mqtt_ctx g;

/* Paho 的同步客户端不允许在消息回调线程里再次 publish (会卡在内部锁上)。
 * 标记当前是否处于回调线程; 是的话把发布请求放进队列交给专门线程发。 */
static __thread int in_cb_thread;

#define PUBQ_MAX 64
typedef struct {
    char topic[128];
    char body[512];
    int  len;
    int  qos;
} pub_item_t;

static struct {
    pthread_mutex_t mtx;
    pthread_cond_t  cv;
    pub_item_t  items[PUBQ_MAX];
    int head, tail, count;
    volatile int running;
} pubq = {
    .mtx = PTHREAD_MUTEX_INITIALIZER,
    .cv  = PTHREAD_COND_INITIALIZER,
};

/* ------------------------------------------------------------------ */
/* 小工具                                                              */
/* ------------------------------------------------------------------ */
static void set_err(const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(g.last_error, sizeof(g.last_error), fmt, ap);
    va_end(ap);
}

static void mqtt_log(const char *fmt, ...)
{
    va_list ap;
    fprintf(stderr, "[cx_mqtt] ");
    va_start(ap, fmt);
    vfprintf(stderr, fmt, ap);
    va_end(ap);
    fputc('\n', stderr);
    fflush(stderr);
}

static void mqtt_dbg(const char *fmt, ...)
{
    va_list ap;
    if (!g.verbose)
        return;
    fprintf(stderr, "[cx_mqtt] ");
    va_start(ap, fmt);
    vfprintf(stderr, fmt, ap);
    va_end(ap);
    fputc('\n', stderr);
    fflush(stderr);
}

static struct timespec mono_now(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts;
}

static long mono_diff_sec(const struct timespec *a, const struct timespec *b)
{
    return (long)(a->tv_sec - b->tv_sec);
}

/* 13 位毫秒 Unix 时间戳 (UTC), 依赖系统已校时 */
static long long now_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    return (long long)ts.tv_sec * 1000LL + (long long)ts.tv_nsec / 1000000LL;
}

static void env_str(const char *name, char *dst, size_t dsz)
{
    const char *v = getenv(name);
    if (v && *v && dsz)
        snprintf(dst, dsz, "%s", v);
}

static void env_int(const char *name, int *dst)
{
    const char *v = getenv(name);
    if (v && *v) {
        char *end = NULL;
        long n = strtol(v, &end, 10);
        if (end != v)
            *dst = (int)n;
    }
}

static void derive_topics(cx_mqtt_cfg_t *cfg)
{
    snprintf(cfg->state_topic, sizeof(cfg->state_topic),
             "thing/product/%s/state", cfg->device_sn);
    snprintf(cfg->prop_set_topic, sizeof(cfg->prop_set_topic),
             "thing/product/%s/property/set", cfg->device_sn);
    snprintf(cfg->set_reply_topic, sizeof(cfg->set_reply_topic),
             "thing/product/%s/property/set_reply", cfg->device_sn);
    snprintf(cfg->events_topic, sizeof(cfg->events_topic),
             "thing/product/%s/events", cfg->device_sn);
}

/* JSON 字符串转义 (经纬度/电量都是字符串, 防引号破坏 JSON) */
static void json_escape(char *dst, size_t dsz, const char *src)
{
    size_t o = 0;

    if (!dsz)
        return;
    for (; src && *src && o + 8 < dsz; src++) {
        unsigned char c = (unsigned char)*src;
        switch (c) {
        case '"':  dst[o++] = '\\'; dst[o++] = '"';  break;
        case '\\': dst[o++] = '\\'; dst[o++] = '\\'; break;
        case '\n': dst[o++] = '\\'; dst[o++] = 'n';  break;
        case '\r': dst[o++] = '\\'; dst[o++] = 'r';  break;
        case '\t': dst[o++] = '\\'; dst[o++] = 't';  break;
        default:
            if (c < 0x20)
                o += (size_t)snprintf(dst + o, dsz - o, "\\u%04x", (unsigned)c);
            else
                dst[o++] = (char)c;
            break;
        }
    }
    dst[o] = '\0';
}

/* 极简 JSON 提取: 只处理文档里的平坦结构, 不做完整 JSON 解析 */
static const char *skip_ws(const char *p)
{
    while (*p == ' ' || *p == '\t' || *p == '\n' || *p == '\r')
        p++;
    return p;
}

static int json_get_string(const char *json, const char *key,
                           char *out, size_t dsz)
{
    char needle[80];
    const char *p;
    size_t i = 0;

    if (!json || !key || !out || !dsz)
        return -1;
    snprintf(needle, sizeof(needle), "\"%s\"", key);
    p = strstr(json, needle);
    if (!p)
        return -1;
    p = skip_ws(p + strlen(needle));
    if (*p != ':')
        return -1;
    p = skip_ws(p + 1);
    if (*p != '"')
        return -1;
    p++;
    while (*p && *p != '"' && i + 1 < dsz) {
        if (*p == '\\' && p[1])
            p++;
        out[i++] = *p++;
    }
    out[i] = '\0';
    return 0;
}

/* 定位 data 对象内部的第一个字符; 没有 data 返回 NULL */
static const char *json_data_begin(const char *json)
{
    const char *p;

    if (!json)
        return NULL;
    p = strstr(json, "\"data\"");
    if (!p)
        return NULL;
    p = strchr(p, '{');
    return p ? skip_ws(p + 1) : NULL;
}

/* 从 *pp 继续取下一对 key/value; 0 = 取到一对, -1 = 结束或格式错。
 * value 去掉外层引号, 数字保持原样; 支持一条消息下发多个属性。 */
static int json_next_data_pair(const char **pp,
                               char *key, size_t ksz,
                               char *val, size_t vsz)
{
    const char *p;
    size_t i;

    if (!pp || !*pp || !key || !val || !ksz || !vsz)
        return -1;
    p = skip_ws(*pp);
    if (*p == '\0' || *p == '}')
        return -1;
    if (*p != '"')
        return -1;

    p++;
    i = 0;
    while (*p && *p != '"' && i + 1 < ksz)
        key[i++] = *p++;
    key[i] = '\0';
    if (*p != '"')
        return -1;
    p = skip_ws(p + 1);
    if (*p != ':')
        return -1;
    p = skip_ws(p + 1);

    i = 0;
    if (*p == '"') {
        p++;
        while (*p && *p != '"' && i + 1 < vsz) {
            if (*p == '\\' && p[1])
                p++;
            val[i++] = *p++;
        }
        if (*p == '"')
            p++;
    } else {
        while (*p && *p != ',' && *p != '}' && i + 1 < vsz)
            val[i++] = *p++;
        while (i > 0 && isspace((unsigned char)val[i - 1]))
            i--;
    }
    val[i] = '\0';
    if (*p == ',')
        p++;
    *pp = p;
    return 0;
}

/* UUID v4, 格式与文档样例一致: xxxxxxxx-xxxx-4xxx-yxxx-xxxxxxxxxxxx */
static void gen_uuid(char *out, size_t dsz)
{
    unsigned char b[16];
    FILE *fp;
    int ok = 0;
    size_t i;

    fp = fopen("/dev/urandom", "rb");
    if (fp) {
        ok = (fread(b, 1, sizeof(b), fp) == sizeof(b));
        fclose(fp);
    }
    if (!ok) {
        unsigned int seed = (unsigned int)time(NULL) ^ (unsigned int)(size_t)&b;
        srand(seed);
        for (i = 0; i < sizeof(b); i++)
            b[i] = (unsigned char)(rand() & 0xff);
    }
    b[6] = (unsigned char)((b[6] & 0x0f) | 0x40);
    b[8] = (unsigned char)((b[8] & 0x3f) | 0x80);

    snprintf(out, dsz,
        "%02x%02x%02x%02x-%02x%02x-%02x%02x-%02x%02x-%02x%02x%02x%02x%02x%02x",
        b[0], b[1], b[2], b[3], b[4], b[5], b[6], b[7],
        b[8], b[9], b[10], b[11], b[12], b[13], b[14], b[15]);
}

/* ------------------------------------------------------------------ */
/* 等待: 单调时钟 + stop 可立即唤醒                                     */
/* 返回 1 = 被停止唤醒/异常; 0 = 正常超时                               */
/* ------------------------------------------------------------------ */
static int wait_sec(int sec)
{
    struct timespec ts;
    int rc;

    if (sec < 1)
        sec = 1;
    ts = mono_now();
    ts.tv_sec += sec;

    pthread_mutex_lock(&g.wait_mtx);
    while (g.running) {
        rc = pthread_cond_timedwait(&g.wait_cond, &g.wait_mtx, &ts);
        if (rc == ETIMEDOUT) {
            pthread_mutex_unlock(&g.wait_mtx);
            return 0;
        }
        if (rc != 0)
            break;
    }
    pthread_mutex_unlock(&g.wait_mtx);
    return 1;
}

/* ------------------------------------------------------------------ */
/* Paho 回调                                                           */
/* ------------------------------------------------------------------ */
static void on_connlost(void *context, char *cause)
{
    (void)context;
    mqtt_log("连接丢失: %s", (cause && *cause) ? cause : "unknown");
    pthread_mutex_lock(&g.cli_mtx);
    g.connected = 0;
    pthread_mutex_unlock(&g.cli_mtx);
}

static int on_message(void *context, char *topicName, int topicLen,
                      MQTTClient_message *message)
{
    char sub_topic[128];
    char tid[80] = "";
    char key[64] = "";
    char val[160] = "";
    cx_mqtt_property_set_cb cb;
    void *user;
    int payload_len;

    (void)context;
    (void)topicLen;
    in_cb_thread = 1;   /* 本线程内的 publish 全部走延迟队列 */
    payload_len = message ? message->payloadlen : 0;

    pthread_mutex_lock(&g.cfg_mtx);
    snprintf(sub_topic, sizeof(sub_topic), "%s", g.cfg.prop_set_topic);
    cb = g.prop_cb;
    user = g.prop_user;
    pthread_mutex_unlock(&g.cfg_mtx);

    if (topicName && strcmp(topicName, sub_topic) != 0) {
        mqtt_dbg("忽略非设置主题消息: %s", topicName);
    } else {
        char *body;
        if (!message || !message->payload || payload_len <= 0) {
            mqtt_log("收到空的 property/set 消息");
        } else {
            body = (char *)malloc((size_t)payload_len + 1);
            if (!body) {
                mqtt_log("property/set 内存不足");
            } else {
                memcpy(body, message->payload, (size_t)payload_len);
                body[payload_len] = '\0';
                mqtt_dbg("收到 property/set: %s", body);
                const char *dp;
                int count = 0;

                if (json_get_string(body, "tid", tid, sizeof(tid)) != 0 ||
                    !(dp = json_data_begin(body))) {
                    mqtt_log("property/set 报文格式不符合文档, 已忽略");
                } else {
                    /* 一条消息里可能有多个属性, 逐个回调/回复 */
                    while (json_next_data_pair(&dp, key, sizeof(key),
                                               val, sizeof(val)) == 0) {
                        count++;
                        if (cb) {
                            cb(tid, key, val, user);
                        } else {
                            mqtt_log("未注册属性回调, 自动回复 result=1 (%s)", key);
                            cx_mqtt_property_set_reply(tid, key, 1);
                        }
                    }
                    if (!count)
                        mqtt_log("property/set 的 data 里没有属性, 已忽略");
                }
                free(body);
            }
        }
    }

    MQTTClient_freeMessage(&message);
    MQTTClient_free(topicName);
    in_cb_thread = 0;
    return 1;
}

static void on_delivered(void *context, MQTTClient_deliveryToken dt)
{
    (void)context;
    mqtt_dbg("消息已送达 token=%d", (int)dt);
}

/* ------------------------------------------------------------------ */
/* 连接 / 断连                                                         */
/* ------------------------------------------------------------------ */
static int get_connected(void)
{
    int live;

    pthread_mutex_lock(&g.cli_mtx);
    live = g.client_live && g.connected;
    if (live && g.client && MQTTClient_isConnected(g.client) == 0)
        live = 0;
    pthread_mutex_unlock(&g.cli_mtx);
    return live;
}

static int connect_broker(void)
{
    cx_mqtt_cfg_t cfg;
    char address[192];
    MQTTClient_connectOptions opts = MQTTClient_connectOptions_initializer;
    MQTTClient_SSLOptions sslopts = MQTTClient_SSLOptions_initializer;
    int rc;

    pthread_mutex_lock(&g.cfg_mtx);
    cfg = g.cfg;
    pthread_mutex_unlock(&g.cfg_mtx);

    /* tcp:// 明文或 ssl:// TLS; Paho 靠 scheme 决定走不带/带 OPENSSL 的 socket */
    snprintf(address, sizeof(address), "%s://%s:%d",
             cfg.ssl ? "ssl" : "tcp", cfg.host, cfg.port);
    mqtt_log("连接 broker: %s (client_id=%s%s)", address, cfg.client_id,
             cfg.ssl ? ", TLS" : "");

    pthread_mutex_lock(&g.cli_mtx);
    rc = MQTTClient_create(&g.client, address, cfg.client_id,
                           MQTTCLIENT_PERSISTENCE_NONE, NULL);
    if (rc != MQTTCLIENT_SUCCESS) {
        set_err("MQTTClient_create 失败, rc=%d", rc);
        pthread_mutex_unlock(&g.cli_mtx);
        return CX_MQTT_ERR_CONNECT;
    }
    g.client_live = 1;

    rc = MQTTClient_setCallbacks(g.client, NULL,
                                 on_connlost, on_message, on_delivered);
    if (rc != MQTTCLIENT_SUCCESS) {
        set_err("MQTTClient_setCallbacks 失败, rc=%d", rc);
        goto failed;
    }

    opts.keepAliveInterval = cfg.keepalive;
    opts.cleansession = cfg.clean_session;
    opts.username = cfg.username;
    opts.password = cfg.password;
    opts.connectTimeout = 10;

    if (cfg.ssl) {
        /* 自签证书测试时把 verify_server 设 0: 不校验证书链和主机名 */
        sslopts.enableServerCertAuth = cfg.verify_server ? 1 : 0;
        sslopts.verify = cfg.verify_server ? 1 : 0;
        if (cfg.ca_file[0])
            sslopts.trustStore = cfg.ca_file;
        if (cfg.client_cert[0])
            sslopts.keyStore = cfg.client_cert;
        if (cfg.client_key[0])
            sslopts.privateKey = cfg.client_key;
        opts.ssl = &sslopts;
        mqtt_log("TLS: 服务端校验=%s CA=%s 客户端证书=%s",
                 cfg.verify_server ? "开" : "关",
                 cfg.ca_file[0] ? cfg.ca_file : "(默认信任库)",
                 cfg.client_cert[0] ? cfg.client_cert : "(无)");
    }

    rc = MQTTClient_connect(g.client, &opts);
    if (rc != MQTTCLIENT_SUCCESS) {
        set_err("MQTTClient_connect 失败, rc=%d", rc);
        goto failed;
    }
    g.connected = 1;
    pthread_mutex_unlock(&g.cli_mtx);

    /* 订阅后台下发的属性设置主题 */
    rc = MQTTClient_subscribe(g.client, cfg.prop_set_topic, cfg.qos);
    if (rc != MQTTCLIENT_SUCCESS)
        mqtt_log("订阅 %s 失败, rc=%d (后台将无法下发设置)", cfg.prop_set_topic, rc);
    else
        mqtt_log("已订阅 %s", cfg.prop_set_topic);

    mqtt_log("连接成功, 状态主题=%s 间隔=%d 秒", cfg.state_topic, cfg.hb_sec);
    return CX_MQTT_OK;

failed:
    MQTTClient_destroy(&g.client);
    g.client_live = 0;
    g.connected = 0;
    pthread_mutex_unlock(&g.cli_mtx);
    return CX_MQTT_ERR_CONNECT;
}

static void disconnect_broker(void)
{
    pthread_mutex_lock(&g.cli_mtx);
    if (g.client_live && g.client) {
        MQTTClient_disconnect(g.client, 5000);
        MQTTClient_destroy(&g.client);
        g.client = NULL;
    }
    g.client_live = 0;
    g.connected = 0;
    pthread_mutex_unlock(&g.cli_mtx);
}

/* ------------------------------------------------------------------ */
/* 线程                                                                */
/* ------------------------------------------------------------------ */
static void *worker_main(void *arg)
{
    int retry;

    (void)arg;
    pthread_mutex_lock(&g.cfg_mtx);
    retry = g.cfg.reconnect_sec;
    pthread_mutex_unlock(&g.cfg_mtx);
    if (retry < 1)
        retry = 1;

    while (g.running) {
        if (connect_broker() != 0) {
            mqtt_log("%s; %d 秒后重试", g.last_error, retry);
            if (wait_sec(retry))
                break;
            continue;
        }
        while (g.running && get_connected()) {
            if (wait_sec(1))
                break;
        }
        if (!g.running)
            break;
        disconnect_broker();
        mqtt_log("连接断开, %d 秒后重连", retry);
        if (wait_sec(retry))
            break;
    }
    return NULL;
}

static void *hb_main(void *arg)
{
    int waited = 0;

    (void)arg;
    while (g.running && !get_connected() && waited < 30) {
        if (wait_sec(1))
            return NULL;
        waited++;
    }
    {
        int auto_first;
        pthread_mutex_lock(&g.cfg_mtx);
        auto_first = !g.cfg.no_auto_state;
        pthread_mutex_unlock(&g.cfg_mtx);
        if (g.running && auto_first && get_connected())
            cx_mqtt_state_report();
    }

    while (g.running) {
        int sec;
        pthread_mutex_lock(&g.cfg_mtx);
        sec = g.cfg.hb_sec;
        pthread_mutex_unlock(&g.cfg_mtx);

        if (sec <= 0) {
            if (wait_sec(1))
                break;
            continue;
        }
        if (wait_sec(sec))
            break;
        if (!g.running)
            break;

        {
            struct timespec now = mono_now();
            struct timespec last;
            pthread_mutex_lock(&g.cfg_mtx);
            last = g.last_hb;
            pthread_mutex_unlock(&g.cfg_mtx);
            if (mono_diff_sec(&now, &last) < (sec / 2)) {
                mqtt_log("状态上报被节流 (距上次 < %d 秒), 检查计时逻辑", sec / 2);
                continue;
            }
        }
        if (get_connected())
            cx_mqtt_state_report();
        else
            mqtt_dbg("跳过本轮状态上报: broker 未连接");
    }
    return NULL;
}

/* ------------------------------------------------------------------ */
/* 公共 API                                                            */
/* ------------------------------------------------------------------ */
void cx_mqtt_cfg_default(cx_mqtt_cfg_t *cfg)
{
    if (!cfg)
        return;
    memset(cfg, 0, sizeof(*cfg));

    snprintf(cfg->host, sizeof(cfg->host), "%s", "mqtt.example.com");
    cfg->port = 1883;
    snprintf(cfg->client_id, sizeof(cfg->client_id), "%s", "00001");
    snprintf(cfg->username, sizeof(cfg->username), "%s", "device-user");
    snprintf(cfg->password, sizeof(cfg->password), "%s", "device-pass");
    cfg->ssl = 0;              /* 默认明文 MQTT; 设 1 走 MQTTS */
    cfg->verify_server = 1;    /* TLS 默认校验服务端证书 */
    cfg->keepalive = 600;
    cfg->clean_session = 0;
    cfg->reconnect_sec = 5;
    cfg->qos = 1;

    snprintf(cfg->device_sn, sizeof(cfg->device_sn), "%s", "00001");
    cfg->hb_sec = 30;
    snprintf(cfg->qt, sizeof(cfg->qt), "%s", "1");
    snprintf(cfg->latitude, sizeof(cfg->latitude), "%s", "0");
    snprintf(cfg->longitude, sizeof(cfg->longitude), "%s", "0");
    snprintf(cfg->battery, sizeof(cfg->battery), "%s", "0");
    cfg->verbose = 0;

    derive_topics(cfg);
}

void cx_mqtt_cfg_from_env(cx_mqtt_cfg_t *cfg)
{
    const char *v;

    if (!cfg)
        return;

    env_str("CX_MQTT_HOST", cfg->host, sizeof(cfg->host));
    env_int("CX_MQTT_PORT", &cfg->port);
    env_str("CX_MQTT_CLIENT_ID", cfg->client_id, sizeof(cfg->client_id));
    env_str("CX_MQTT_USER", cfg->username, sizeof(cfg->username));
    env_str("CX_MQTT_PASS", cfg->password, sizeof(cfg->password));
    env_int("CX_MQTT_SSL", &cfg->ssl);
    env_str("CX_MQTT_CA_FILE", cfg->ca_file, sizeof(cfg->ca_file));
    env_str("CX_MQTT_CERT", cfg->client_cert, sizeof(cfg->client_cert));
    env_str("CX_MQTT_KEY", cfg->client_key, sizeof(cfg->client_key));
    env_int("CX_MQTT_VERIFY_SERVER", &cfg->verify_server);
    env_int("CX_MQTT_KEEPALIVE", &cfg->keepalive);
    env_int("CX_MQTT_CLEAN_SESSION", &cfg->clean_session);
    env_int("CX_MQTT_RECONNECT", &cfg->reconnect_sec);
    env_int("CX_MQTT_QOS", &cfg->qos);
    env_int("CX_MQTT_HB_SEC", &cfg->hb_sec);

    env_str("CX_MQTT_DEV", cfg->device_sn, sizeof(cfg->device_sn));
    env_str("CX_MQTT_DEVICE_SN", cfg->device_sn, sizeof(cfg->device_sn));
    env_str("CX_MQTT_QT", cfg->qt, sizeof(cfg->qt));
    env_str("CX_MQTT_LAT", cfg->latitude, sizeof(cfg->latitude));
    env_str("CX_MQTT_LON", cfg->longitude, sizeof(cfg->longitude));
    env_str("CX_MQTT_BATTERY", cfg->battery, sizeof(cfg->battery));
    env_int("CX_MQTT_VERBOSE", &cfg->verbose);

    /* 先按 device_sn 生成四个主题, 再允许逐个显式覆盖 */
    derive_topics(cfg);
    env_str("CX_MQTT_STATE_TOPIC", cfg->state_topic, sizeof(cfg->state_topic));
    v = getenv("CX_MQTT_TOPIC");                 /* 兼容旧变量名 */
    if (v && *v)
        env_str("CX_MQTT_TOPIC", cfg->state_topic, sizeof(cfg->state_topic));
    env_str("CX_MQTT_PROP_SET_TOPIC", cfg->prop_set_topic, sizeof(cfg->prop_set_topic));
    env_str("CX_MQTT_SET_REPLY_TOPIC", cfg->set_reply_topic, sizeof(cfg->set_reply_topic));
    env_str("CX_MQTT_EVENTS_TOPIC", cfg->events_topic, sizeof(cfg->events_topic));

    if (cfg->port < 1 || cfg->port > 65535)
        cfg->port = 1883;
    /* 开了 TLS 但端口还是默认 1883 时自动切 8883; 显式指定端口不受影响 */
    if (cfg->ssl && cfg->port == 1883 && !getenv("CX_MQTT_PORT"))
        cfg->port = 8883;
    if (cfg->hb_sec > 0 && cfg->hb_sec < 5)
        cfg->hb_sec = 5;
    if (cfg->qos < 0 || cfg->qos > 2)
        cfg->qos = 1;
}

int cx_mqtt_set_device_sn(const char *sn)
{
    if (!sn || !*sn) {
        set_err("device_sn 为空");
        return CX_MQTT_ERR_PARAM;
    }
    pthread_mutex_lock(&g.cfg_mtx);
    snprintf(g.cfg.device_sn, sizeof(g.cfg.device_sn), "%s", sn);
    derive_topics(&g.cfg);
    pthread_mutex_unlock(&g.cfg_mtx);
    return CX_MQTT_OK;
}

/* ------------------------------------------------------------------ */
/* 延迟发布队列: 回调线程里只入队, 由独立线程调用 Paho publish          */
/* ------------------------------------------------------------------ */
static int publish_direct(const char *topic, const char *payload, int len, int qos);

static int enqueue_publish(const char *topic, const char *payload, int len, int qos)
{
    pub_item_t *it;

    pthread_mutex_lock(&pubq.mtx);
    if (!pubq.running || pubq.count >= PUBQ_MAX) {
        pthread_mutex_unlock(&pubq.mtx);
        set_err("发布队列未启动或已满, 消息被丢弃");
        return CX_MQTT_ERR_PUBLISH;
    }
    it = &pubq.items[pubq.tail];
    snprintf(it->topic, sizeof(it->topic), "%s", topic);
    if (len < 0) len = (int)strlen(payload);
    if (len > (int)sizeof(it->body) - 1)
        len = (int)sizeof(it->body) - 1;
    memcpy(it->body, payload, (size_t)len);
    it->body[len] = '\0';
    it->len = len;
    it->qos = qos;
    pubq.tail = (pubq.tail + 1) % PUBQ_MAX;
    pubq.count++;
    pthread_cond_signal(&pubq.cv);
    pthread_mutex_unlock(&pubq.mtx);
    return CX_MQTT_OK;
}

static void *pub_main(void *arg)
{
    (void)arg;
    for (;;) {
        pub_item_t it;

        pthread_mutex_lock(&pubq.mtx);
        while (pubq.count == 0 && pubq.running)
            pthread_cond_wait(&pubq.cv, &pubq.mtx);
        if (pubq.count == 0 && !pubq.running) {
            pthread_mutex_unlock(&pubq.mtx);
            break;
        }
        it = pubq.items[pubq.head];
        pubq.head = (pubq.head + 1) % PUBQ_MAX;
        pubq.count--;
        pthread_mutex_unlock(&pubq.mtx);

        publish_direct(it.topic, it.body, it.len, it.qos);
    }
    return NULL;
}

int cx_mqtt_init(const cx_mqtt_cfg_t *cfg)
{
    pthread_condattr_t attr;

    if (!cfg || !cfg->host[0] || cfg->port < 1 || cfg->port > 65535) {
        set_err("init 入参非法 (host 为空或 port 越界)");
        return CX_MQTT_ERR_PARAM;
    }
    if (g.initialized) {
        set_err("重复 init");
        return CX_MQTT_ERR_STATE;
    }

    memset(&g, 0, sizeof(g));
    pthread_mutex_lock(&pubq.mtx);
    pubq.head = pubq.tail = pubq.count = 0;
    pubq.running = 0;
    pthread_mutex_unlock(&pubq.mtx);
    pthread_mutex_init(&g.cfg_mtx, NULL);
    pthread_mutex_init(&g.cli_mtx, NULL);
    pthread_mutex_init(&g.wait_mtx, NULL);

    pthread_condattr_init(&attr);
    pthread_condattr_setclock(&attr, CLOCK_MONOTONIC);
    pthread_cond_init(&g.wait_cond, &attr);
    pthread_condattr_destroy(&attr);
    g.cond_ready = 1;

    g.cfg = *cfg;
    if (!g.cfg.device_sn[0])
        snprintf(g.cfg.device_sn, sizeof(g.cfg.device_sn), "%s", g.cfg.client_id);
    /* 只在调用方没给主题时按 device_sn 生成, 否则会覆盖环境变量里的显式主题 */
    if (!g.cfg.state_topic[0])
        derive_topics(&g.cfg);
    if (g.cfg.hb_sec > 0 && g.cfg.hb_sec < 5)
        g.cfg.hb_sec = 5;
    if (g.cfg.reconnect_sec < 1)
        g.cfg.reconnect_sec = 1;
    if (g.cfg.qos < 0 || g.cfg.qos > 2)
        g.cfg.qos = 1;

    g.verbose = g.cfg.verbose;
    g.t0 = mono_now();
    g.last_hb = g.t0;
    g.initialized = 1;
    g.last_error[0] = '\0';
    return CX_MQTT_OK;
}

int cx_mqtt_start(void)
{
    if (!g.initialized) {
        set_err("尚未 init");
        return CX_MQTT_ERR_STATE;
    }
    if (g.running) {
        set_err("已经启动");
        return CX_MQTT_ERR_STATE;
    }

    g.running = 1;
    pthread_mutex_lock(&pubq.mtx);
    pubq.running = 1;
    pthread_mutex_unlock(&pubq.mtx);
    if (pthread_create(&g.pub_tid, NULL, pub_main, NULL) != 0) {
        pthread_mutex_lock(&pubq.mtx);
        pubq.running = 0;
        pthread_mutex_unlock(&pubq.mtx);
        g.running = 0;
        set_err("发布线程创建失败");
        return CX_MQTT_ERR_STATE;
    }
    g.pub_started = 1;

    if (pthread_create(&g.worker_tid, NULL, worker_main, NULL) != 0) {
        g.running = 0;
        set_err("连接线程创建失败");
        cx_mqtt_stop();
        return CX_MQTT_ERR_STATE;
    }
    g.worker_started = 1;
    if (pthread_create(&g.hb_tid, NULL, hb_main, NULL) != 0) {
        set_err("心跳线程创建失败");
        cx_mqtt_stop();
        return CX_MQTT_ERR_STATE;
    }
    g.hb_started = 1;
    return CX_MQTT_OK;
}

void cx_mqtt_stop(void)
{
    if (!g.initialized)
        return;

    g.running = 0;
    pthread_mutex_lock(&g.wait_mtx);
    pthread_cond_broadcast(&g.wait_cond);
    pthread_mutex_unlock(&g.wait_mtx);

    if (g.hb_started) {
        pthread_join(g.hb_tid, NULL);
        g.hb_started = 0;
    }
    if (g.worker_started) {
        pthread_join(g.worker_tid, NULL);
        g.worker_started = 0;
    }
    if (g.pub_started) {
        pthread_mutex_lock(&pubq.mtx);
        pubq.running = 0;
        pthread_cond_broadcast(&pubq.cv);
        pthread_mutex_unlock(&pubq.mtx);
        pthread_join(g.pub_tid, NULL);
        g.pub_started = 0;
    }
    disconnect_broker();
}

void cx_mqtt_cleanup(void)
{
    if (!g.initialized)
        return;
    cx_mqtt_stop();

    if (g.cond_ready) {
        pthread_cond_destroy(&g.wait_cond);
        g.cond_ready = 0;
    }
    pthread_mutex_destroy(&g.wait_mtx);
    pthread_mutex_destroy(&g.cli_mtx);
    pthread_mutex_destroy(&g.cfg_mtx);
    g.initialized = 0;
}

int cx_mqtt_is_connected(void)
{
    return get_connected();
}

static int publish_direct(const char *topic, const char *payload, int len, int qos)
{
    MQTTClient_message msg = MQTTClient_message_initializer;
    MQTTClient_deliveryToken token;
    int rc, n;

    if (!topic || !*topic || !payload) {
        set_err("publish 入参为空");
        return CX_MQTT_ERR_PARAM;
    }
    n = (len < 0) ? (int)strlen(payload) : len;
    if (qos < 0 || qos > 2)
        qos = 1;

    msg.payload = (void *)payload;
    msg.payloadlen = n;
    msg.qos = qos;
    msg.retained = 0;

    pthread_mutex_lock(&g.cli_mtx);
    if (!g.client_live || !g.client || !g.connected) {
        pthread_mutex_unlock(&g.cli_mtx);
        set_err("未连接 broker, 无法发布");
        return CX_MQTT_ERR_PUBLISH;
    }
    rc = MQTTClient_publishMessage(g.client, topic, &msg, &token);
    pthread_mutex_unlock(&g.cli_mtx);

    if (rc != MQTTCLIENT_SUCCESS) {
        set_err("MQTTClient_publishMessage 失败, rc=%d", rc);
        mqtt_log("发布失败 topic=%s rc=%d", topic, rc);
        return CX_MQTT_ERR_PUBLISH;
    }
    mqtt_dbg("已发布 topic=%s (%d 字节, qos=%d)", topic, n, qos);
    return CX_MQTT_OK;
}

int cx_mqtt_publish(const char *topic, const char *payload, int len, int qos)
{
    /* 在 Paho 的消息回调线程里同步 publish 会死锁; 改为入队异步发 */
    if (in_cb_thread)
        return enqueue_publish(topic, payload, len, qos);
    return publish_direct(topic, payload, len, qos);
}

int cx_mqtt_state_report(void)
{
    char body[512];
    char qt[32], lat[64], lon[64], bat[32];
    char topic[128];
    int qos, len;

    pthread_mutex_lock(&g.cfg_mtx);
    json_escape(qt, sizeof(qt), g.cfg.qt);
    json_escape(lat, sizeof(lat), g.cfg.latitude);
    json_escape(lon, sizeof(lon), g.cfg.longitude);
    json_escape(bat, sizeof(bat), g.cfg.battery);
    snprintf(topic, sizeof(topic), "%s", g.cfg.state_topic);
    qos = g.cfg.qos;
    pthread_mutex_unlock(&g.cfg_mtx);

    /* 协议要求五个字段全部是字符串, timestamp 是 13 位毫秒 */
    len = snprintf(body, sizeof(body),
        "{\"qt\":\"%s\",\"1x\":\"%s\",\"1y\":\"%s\","
        "\"timestamp\":\"%lld\",\"battery\":\"%s\"}",
        qt, lat, lon, now_ms(), bat);

    if (len < 0 || (size_t)len >= sizeof(body)) {
        set_err("state 消息超出缓冲区");
        return CX_MQTT_ERR_PARAM;
    }
    if (cx_mqtt_publish(topic, body, len, qos) != CX_MQTT_OK)
        return CX_MQTT_ERR_PUBLISH;

    pthread_mutex_lock(&g.cfg_mtx);
    g.last_hb = mono_now();
    pthread_mutex_unlock(&g.cfg_mtx);

    mqtt_log("状态已上报 -> %s (%d 字节)", topic, len);
    if (g.verbose)
        mqtt_log("%s", body);
    return CX_MQTT_OK;
}

int cx_mqtt_heartbeat_publish(void)
{
    return cx_mqtt_state_report();
}

int cx_mqtt_state_set(const char *qt, const char *latitude,
                      const char *longitude, const char *battery)
{
    if (!g.initialized) {
        set_err("尚未 init");
        return CX_MQTT_ERR_STATE;
    }
    pthread_mutex_lock(&g.cfg_mtx);
    if (qt && *qt)          snprintf(g.cfg.qt, sizeof(g.cfg.qt), "%s", qt);
    if (latitude && *latitude)   snprintf(g.cfg.latitude, sizeof(g.cfg.latitude), "%s", latitude);
    if (longitude && *longitude) snprintf(g.cfg.longitude, sizeof(g.cfg.longitude), "%s", longitude);
    if (battery && *battery)     snprintf(g.cfg.battery, sizeof(g.cfg.battery), "%s", battery);
    pthread_mutex_unlock(&g.cfg_mtx);
    return CX_MQTT_OK;
}

int cx_mqtt_state_set_battery(int percent)
{
    if (!g.initialized) {
        set_err("尚未 init");
        return CX_MQTT_ERR_STATE;
    }
    if (percent < 0 || percent > 100) {
        set_err("电量必须在 0~100");
        return CX_MQTT_ERR_PARAM;
    }
    pthread_mutex_lock(&g.cfg_mtx);
    snprintf(g.cfg.battery, sizeof(g.cfg.battery), "%d", percent);
    pthread_mutex_unlock(&g.cfg_mtx);
    return CX_MQTT_OK;
}

int cx_mqtt_property_set_cb_register(cx_mqtt_property_set_cb cb, void *user)
{
    if (!g.initialized) {
        set_err("尚未 init");
        return CX_MQTT_ERR_STATE;
    }
    pthread_mutex_lock(&g.cfg_mtx);
    g.prop_cb = cb;
    g.prop_user = user;
    pthread_mutex_unlock(&g.cfg_mtx);
    return CX_MQTT_OK;
}

int cx_mqtt_property_set_reply(const char *tid, const char *property, int result)
{
    char body[512];
    char topic[128];
    char tid_esc[96], prop_esc[96];
    int qos, len;

    if (!tid || !*tid || !property || !*property) {
        set_err("set_reply 入参为空");
        return CX_MQTT_ERR_PARAM;
    }
    json_escape(tid_esc, sizeof(tid_esc), tid);
    json_escape(prop_esc, sizeof(prop_esc), property);

    pthread_mutex_lock(&g.cfg_mtx);
    snprintf(topic, sizeof(topic), "%s", g.cfg.set_reply_topic);
    qos = g.cfg.qos;
    pthread_mutex_unlock(&g.cfg_mtx);

    len = snprintf(body, sizeof(body),
        "{\"tid\":\"%s\",\"timestamp\":%lld,\"data\":{\"%s\":{\"result\":%d}}}",
        tid_esc, now_ms(), prop_esc, result);
    if (len < 0 || (size_t)len >= sizeof(body)) {
        set_err("set_reply 消息超出缓冲区");
        return CX_MQTT_ERR_PARAM;
    }
    return cx_mqtt_publish(topic, body, len, qos);
}

int cx_mqtt_event_report(const char *method, const char *data_json)
{
    char body[512];
    char topic[128];
    char tid[64];
    char method_esc[96];
    int qos, len;

    if (!method || !*method) {
        set_err("event method 为空");
        return CX_MQTT_ERR_PARAM;
    }
    if (!data_json || !*data_json)
        data_json = "{}";
    gen_uuid(tid, sizeof(tid));
    json_escape(method_esc, sizeof(method_esc), method);

    pthread_mutex_lock(&g.cfg_mtx);
    snprintf(topic, sizeof(topic), "%s", g.cfg.events_topic);
    qos = g.cfg.qos;
    pthread_mutex_unlock(&g.cfg_mtx);

    len = snprintf(body, sizeof(body),
        "{\"tid\":\"%s\",\"timestamp\":%lld,\"need_reply\":0,"
        "\"method\":\"%s\",\"data\":%s}",
        tid, now_ms(), method_esc, data_json);
    if (len < 0 || (size_t)len >= sizeof(body)) {
        set_err("event 消息超出缓冲区");
        return CX_MQTT_ERR_PARAM;
    }
    mqtt_dbg("事件 tid=%s method=%s", tid, method);
    return cx_mqtt_publish(topic, body, len, qos);
}

int cx_mqtt_event_start_recording(void)
{
    return cx_mqtt_event_report("start_recording", NULL);
}

int cx_mqtt_event_end_recording(void)
{
    return cx_mqtt_event_report("end_recording", NULL);
}

const char *cx_mqtt_last_error(void)
{
    return g.last_error;
}
