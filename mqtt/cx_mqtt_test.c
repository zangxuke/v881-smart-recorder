/**
 * @file    cx_mqtt_test.c
 * @brief   记录仪 MQTT 协议命令行验证程序
 *
 * 用法:
 *   cx_mqtt_test [-h host] [-p port] [-i client_id] [-u user] [-P pass]
 *                [-d device_sn] [-H sec] [-q qos] [-x lat] [-y lon]
 *                [-g qt] [-b battery] [-v] [-1] [-E method]
 *
 *   -1   连上后发一条 state 消息就退出 (验证 broker / 账号 / 主题)
 *   -E   连上后发一条事件(start_recording / end_recording)就退出
 *   默认 常驻, 30 秒一条 state; 串口里可敲:
 *        hb  立刻补发一条 state
 *        e1  上报 start_recording
 *        e2  上报 end_recording
 *        s   打印连接状态
 *        q   退出
 *
 * 属性设置回调: 打印后台下发的 tid/属性/值, 并自动回复 result=0 (成功)。
 */

#include "cx_mqtt.h"
#include "cx_rec_ctl.h"

#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#if defined(_WIN32)
#  include <winsock2.h>
#else
#  include <sys/select.h>
#  include <unistd.h>
#endif

static volatile int g_quit = 0;

static void on_signal(int sig)
{
    (void)sig;
    g_quit = 1;
}

static void on_property_set(const char *tid, const char *property,
                            const char *value_json, void *user)
{
    int rc = CX_REC_ERR_PARAM;
    unsigned w = 0, h = 0, fps = 0, kbps = 0;
    int vol = 0;

    (void)user;
    if (!strcmp(property, "fps"))
        rc = cx_rec_ctl_set_fps(atoi(value_json));
    else if (!strcmp(property, "resolution"))
        rc = cx_rec_ctl_set_resolution(value_json);
    else if (!strcmp(property, "bitrate"))
        rc = cx_rec_ctl_set_bitrate(atoi(value_json));
    else if (!strcmp(property, "volume"))
        rc = cx_rec_ctl_set_volume(atoi(value_json));

    printf("[设置] tid=%s property=%s value=%s -> %s\n",
           tid ? tid : "?", property, value_json ? value_json : "?",
           rc == CX_REC_OK ? "成功" : cx_rec_ctl_last_error());
    cx_rec_ctl_get(&w, &h, &fps, &kbps, &vol);
    printf("[录像参数] %ux%u @ %ufps, %ukbps, 麦克风 %d%%\n", w, h, fps, kbps, vol);
    fflush(stdout);

    /* 0=成功, 1=失败; 2=超时留给业务侧自己判定 */
    cx_mqtt_property_set_reply(tid, property, rc == CX_REC_OK ? 0 : 1);
}

static void usage(const char *prog)
{
    printf(
        "用法: %s [选项]\n"
        "  -h <host>      broker (默认 mqtt.example.com)\n"
        "  -p <port>      端口 (默认 1883)\n"
        "  -i <id>        MQTT client_id (默认 00001)\n"
        "  -u <user>      用户名\n"
        "  -P <pass>      密码 (含特殊字符请加单引号)\n"
        "  -s             启用 MQTTS (ssl://, 默认端口自动 8883)\n"
        "  -c <ca.pem>    服务端 CA 证书路径 (自签证书用; 配 -s 才有效)\n"
        "  -k             跳过服务端证书校验 (仅测试自签证书时用)\n"
        "  -d <sn>        设备 SN, 决定四个主题 (默认 00001)\n"
        "  -H <sec>       state 上报间隔秒, 0=只发启动一条 (默认 30)\n"
        "  -q <0|1|2>     QoS (默认 1)\n"
        "  -x <lat>       纬度 1x, 如 28.1745667778\n"
        "  -y <lon>       经度 1y, 如 112.9164105102\n"
        "  -g <qt>        定位质量 qt (默认 1)\n"
        "  -b <pct>       电量 0~100\n"
        "  -v             详细日志 (打印报文正文)\n"
        "  -1             发一条 state 后退出\n"
        "  -E <method>    发一条事件后退出 (start_recording/end_recording)\n"
        "  -?             本帮助\n", prog);
}

int main(int argc, char **argv)
{
    cx_mqtt_cfg_t cfg;
    int i, rc, one_shot = 0, connected = 0, wait_cnt = 0, stdin_open = 1;
    char event_method[64] = "";

    cx_rec_ctl_default();
    cx_mqtt_cfg_default(&cfg);
    cx_mqtt_cfg_from_env(&cfg);

    for (i = 1; i < argc; i++) {
        const char *a = argv[i];
        if (!strcmp(a, "-h") && i + 1 < argc) snprintf(cfg.host, sizeof(cfg.host), "%s", argv[++i]);
        else if (!strcmp(a, "-p") && i + 1 < argc) cfg.port = atoi(argv[++i]);
        else if (!strcmp(a, "-i") && i + 1 < argc) snprintf(cfg.client_id, sizeof(cfg.client_id), "%s", argv[++i]);
        else if (!strcmp(a, "-u") && i + 1 < argc) snprintf(cfg.username, sizeof(cfg.username), "%s", argv[++i]);
        else if (!strcmp(a, "-P") && i + 1 < argc) snprintf(cfg.password, sizeof(cfg.password), "%s", argv[++i]);
        else if (!strcmp(a, "-s")) { cfg.ssl = 1; if (cfg.port == 1883) cfg.port = 8883; }
        else if (!strcmp(a, "-c") && i + 1 < argc) snprintf(cfg.ca_file, sizeof(cfg.ca_file), "%s", argv[++i]);
        else if (!strcmp(a, "-k")) cfg.verify_server = 0;
        else if (!strcmp(a, "-d") && i + 1 < argc) snprintf(cfg.device_sn, sizeof(cfg.device_sn), "%s", argv[++i]);
        else if (!strcmp(a, "-H") && i + 1 < argc) cfg.hb_sec = atoi(argv[++i]);
        else if (!strcmp(a, "-q") && i + 1 < argc) cfg.qos = atoi(argv[++i]);
        else if (!strcmp(a, "-x") && i + 1 < argc) snprintf(cfg.latitude, sizeof(cfg.latitude), "%s", argv[++i]);
        else if (!strcmp(a, "-y") && i + 1 < argc) snprintf(cfg.longitude, sizeof(cfg.longitude), "%s", argv[++i]);
        else if (!strcmp(a, "-g") && i + 1 < argc) snprintf(cfg.qt, sizeof(cfg.qt), "%s", argv[++i]);
        else if (!strcmp(a, "-b") && i + 1 < argc) snprintf(cfg.battery, sizeof(cfg.battery), "%s", argv[++i]);
        else if (!strcmp(a, "-v")) cfg.verbose = 1;
        else if (!strcmp(a, "-1")) one_shot = 1;
        else if (!strcmp(a, "-E") && i + 1 < argc) snprintf(event_method, sizeof(event_method), "%s", argv[++i]);
        else if (!strcmp(a, "-?") || !strcmp(a, "--help")) { usage(argv[0]); return 0; }
        else { fprintf(stderr, "未知参数: %s\n", a); usage(argv[0]); return 1; }
    }

    /* 单次模式: 关掉连接后的自动首条, 否则 -1/-E 会重复上报 */
    if (one_shot || event_method[0])
        cfg.no_auto_state = 1;

    printf("broker=%s://%s:%d sn=%s%s\n  state  = %s\n  set    = %s (订阅)\n  reply  = %s\n  events = %s\n",
           cfg.ssl ? "ssl" : "tcp", cfg.host, cfg.port, cfg.device_sn,
           cfg.ssl ? (cfg.verify_server ? " (TLS 校验开)" : " (TLS 校验关)") : "",
           cfg.state_topic, cfg.prop_set_topic, cfg.set_reply_topic, cfg.events_topic);
    {
        unsigned w = 0, h = 0, fps = 0, kbps = 0;
        int vol = 0;
        cx_rec_ctl_get(&w, &h, &fps, &kbps, &vol);
        printf("录像参数初值: %ux%u @ %ufps, %ukbps, 麦克风 %d%%\n", w, h, fps, kbps, vol);
    }

    signal(SIGINT, on_signal);
    signal(SIGTERM, on_signal);
#ifndef _WIN32
    signal(SIGHUP, on_signal);
#endif

    rc = cx_mqtt_init(&cfg);
    if (rc != CX_MQTT_OK) {
        fprintf(stderr, "init 失败: %s\n", cx_mqtt_last_error());
        return 1;
    }
    cx_mqtt_property_set_cb_register(on_property_set, NULL);

    rc = cx_mqtt_start();
    if (rc != CX_MQTT_OK) {
        fprintf(stderr, "start 失败: %s\n", cx_mqtt_last_error());
        cx_mqtt_cleanup();
        return 1;
    }

    while (!g_quit) {
        int now_connected = cx_mqtt_is_connected();

        if (now_connected != connected) {
            connected = now_connected;
            printf("状态: broker %s\n", connected ? "已连接" : "未连接");
            fflush(stdout);
        }

        if (connected && (one_shot || event_method[0])) {
            if (event_method[0]) {
                rc = cx_mqtt_event_report(event_method, NULL);
                printf("单次事件: %s\n", rc == CX_MQTT_OK ? "成功" : cx_mqtt_last_error());
            } else {
                rc = cx_mqtt_state_report();
                printf("单次 state: %s\n", rc == CX_MQTT_OK ? "成功" : cx_mqtt_last_error());
            }
            break;
        }
        if (!connected && (one_shot || event_method[0])) {
            if (++wait_cnt >= 40) {     /* 500ms 一轮, 最多 20 秒 */
                fprintf(stderr, "连接超时: %s\n", cx_mqtt_last_error());
                rc = 1;
                break;
            }
        }

        /* 串口交互: 不阻塞, EOF 后关掉以免空转 */
        if (stdin_open) {
            fd_set rd;
            struct timeval tv;
            char line[256];
            FD_ZERO(&rd);
            FD_SET(0, &rd);
            tv.tv_sec = 0;
            tv.tv_usec = 0;
            if (select(1, &rd, NULL, NULL, &tv) > 0 && FD_ISSET(0, &rd)) {
                if (fgets(line, sizeof(line), stdin) != NULL) {
                    if (!strncmp(line, "hb", 2))
                        printf("手工 state: %s\n",
                               cx_mqtt_state_report() == CX_MQTT_OK ? "成功" : cx_mqtt_last_error());
                    else if (!strncmp(line, "e1", 2))
                        printf("开始录制: %s\n",
                               cx_mqtt_event_start_recording() == CX_MQTT_OK ? "成功" : cx_mqtt_last_error());
                    else if (!strncmp(line, "e2", 2))
                        printf("结束录制: %s\n",
                               cx_mqtt_event_end_recording() == CX_MQTT_OK ? "成功" : cx_mqtt_last_error());
                    else if (!strncmp(line, "s", 1))
                        printf("状态: %s, 错误: %s\n",
                               cx_mqtt_is_connected() ? "已连接" : "未连接", cx_mqtt_last_error());
                    else if (!strncmp(line, "q", 1))
                        g_quit = 1;
                } else {
                    stdin_open = 0;
                }
            }
        }

        {
            struct timespec nap;
            nap.tv_sec = 0;
            nap.tv_nsec = 500000000L;
            nanosleep(&nap, NULL);
        }
    }

    cx_mqtt_stop();
    cx_mqtt_cleanup();
    printf("已退出\n");
    return (rc == CX_MQTT_OK || rc == 0) ? 0 : rc;
}
