/**
 * @file    cx_mqtt.h
 * @brief   记录仪 MQTT 通信模块 (Paho) —— 独立于 SIP
 *
 * 协议 (见 记录仪通信topic和消息.md):
 *   thing/product/{device_sn}/state              记录仪->后台  状态/心跳
 *   thing/product/{device_sn}/property/set       后台->记录仪  属性设置 (本模块订阅)
 *   thing/product/{device_sn}/property/set_reply 记录仪->后台  设置回复
 *   thing/product/{device_sn}/events             记录仪->后台  事件 (开始/结束录制)
 *
 * state 心跳 (字段全部是字符串, timestamp 是 13 位毫秒):
 *   {"qt":"1","1x":"28.1745667778","1y":"112.9164105102",
 *    "timestamp":"1795767603424","battery":"56"}
 *
 * 事件 / 设置回复里的 timestamp 是**数字**(不是字符串), 按文档示例处理。
 *
 * GPS 和电量本模块不采集, 由业务侧通过 cx_mqtt_state_set_*() 填进来。
 * 编译: gcc app.c cx_mqtt.c -I<paho/include> -L<paho/lib> -lpaho-mqtt3c -lpthread -lm
 */

#ifndef CX_MQTT_H
#define CX_MQTT_H

#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

#if defined(_WIN32) || defined(__CYGWIN__)
#  if defined(CX_MQTT_BUILD_SHARED)
#    define CX_API __declspec(dllexport)
#  else
#    define CX_API
#  endif
#elif defined(__GNUC__) && (__GNUC__ >= 4)
#  if defined(CX_MQTT_BUILD_SHARED)
#    define CX_API __attribute__((visibility("default")))
#  else
#    define CX_API
#  endif
#else
#  define CX_API
#endif

#define CX_MQTT_VERSION "1.1.0"

/* 返回码 —— 注意宏名和值之间必须有空格, 否则 GCC 会当成函数式宏 */
#define CX_MQTT_OK           0
#define CX_MQTT_ERR_PARAM  -1
#define CX_MQTT_ERR_STATE  -2
#define CX_MQTT_ERR_CONNECT  -3
#define CX_MQTT_ERR_PUBLISH  -4
#define CX_MQTT_ERR_NOMEM  -5

/* 收到 property/set 时的回调 (运行在 Paho 回调线程, 不要做重活) */
typedef void (*cx_mqtt_property_set_cb)(const char *tid,
                                        const char *property,
                                        const char *value_json,
                                        void *user);

/* ------------------------------------------------------------------ */
/* 配置                                                                */
/* ------------------------------------------------------------------ */
typedef struct {
    /* ---- broker ---- */
    char  host[128];
    int   port;
    char  client_id[64];
    char  username[64];
    char  password[64];
    /* TLS/MQTTS: 0=tcp:// 明文; 1=ssl:// (Paho 库须带 OPENSSL 编译) */
    int   ssl;
    char  ca_file[192];        /* trustStore: 服务端 CA 证书 PEM; 空=用默认信任库/关闭校验 */
    char  client_cert[192];    /* keyStore: 客户端证书 PEM (双向认证才需要) */
    char  client_key[192];     /* privateKey: 客户端私钥 PEM */
    int   verify_server;       /* 1=校验证书(默认); 0=跳过, 仅测试自签证书时用 */
    int   keepalive;
    int   clean_session;
    int   reconnect_sec;
    int   qos;

    /* ---- 设备与主题 (改 device_sn 后四个主题自动跟随) ---- */
    char  device_sn[64];
    char  state_topic[128];
    char  prop_set_topic[128];
    char  set_reply_topic[128];
    char  events_topic[128];
    int   hb_sec;              /* 状态上报间隔秒, 0 = 不自动发; 默认 30 */
    int   no_auto_state;       /* 1 = 连接后不自动发首条 state (单次测试用) */

    /* ---- state 消息字段: 协议要求全部是字符串 ---- */
    char  qt[16];              /* 差分/定位质量, 样例 "1" = 单点定位 */
    char  latitude[32];        /* JSON 里的 1x, 十进制度数字符串 */
    char  longitude[32];       /* JSON 里的 1y */
    char  battery[16];         /* 电量 0~100 的字符串 */

    int   verbose;
} cx_mqtt_cfg_t;

/** 填默认值 (broker 沿用参考工程; 主题按新协议生成) */
CX_API void cx_mqtt_cfg_default(cx_mqtt_cfg_t *cfg);

/** 在现有值上叠加环境变量覆盖 (先 cfg_default 再调本函数) */
CX_API void cx_mqtt_cfg_from_env(cx_mqtt_cfg_t *cfg);

/** 改设备 SN, 四个主题自动重新生成 */
CX_API int  cx_mqtt_set_device_sn(const char *sn);

/* ---- 生命周期 ---- */
CX_API int  cx_mqtt_init(const cx_mqtt_cfg_t *cfg);
CX_API int  cx_mqtt_start(void);
CX_API void cx_mqtt_stop(void);          /* 幂等, 会等线程退出 */
CX_API void cx_mqtt_cleanup(void);       /* 幂等 */
CX_API int  cx_mqtt_is_connected(void);

/** 发布任意消息; len < 0 时按 strlen 处理 */
CX_API int  cx_mqtt_publish(const char *topic, const char *payload, int len, int qos);

/* ---- 状态消息 (心跳) ---- */
/** 立即上报一条 state 消息 (不受定时器影响), 线程安全 */
CX_API int  cx_mqtt_state_report(void);
/** 兼容旧名字, 等价于 cx_mqtt_state_report() */
CX_API int  cx_mqtt_heartbeat_publish(void);

/** 一次性设置定位质量/纬度/经度/电量; 传 NULL 的字段保持原值 */
CX_API int  cx_mqtt_state_set(const char *qt, const char *latitude,
                              const char *longitude, const char *battery);
/** 只设电量 (0~100) */
CX_API int  cx_mqtt_state_set_battery(int percent);

/* ---- 属性设置 ---- */
/** 注册 property/set 回调; 传 NULL 取消。未注册时收到设置会自动回复 result=1 */
CX_API int  cx_mqtt_property_set_cb_register(cx_mqtt_property_set_cb cb, void *user);
/** 发布设置回复: data.{property}.result, 0=成功 1=失败 2=超时 */
CX_API int  cx_mqtt_property_set_reply(const char *tid, const char *property, int result);

/* ---- 事件 ---- */
/** 上报事件, data_json 传 NULL 或 "" 时用 "{}"; tid 自动生成 UUID v4 */
CX_API int  cx_mqtt_event_report(const char *method, const char *data_json);
CX_API int  cx_mqtt_event_start_recording(void);
CX_API int  cx_mqtt_event_end_recording(void);

CX_API const char *cx_mqtt_last_error(void);

#ifdef __cplusplus
}
#endif

#endif /* CX_MQTT_H */
