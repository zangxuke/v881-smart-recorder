#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""用 paho 客户端把《记录仪通信topic和消息.md》里的示例报文发到真实 broker。

用户名/密码、SN、broker 均可由环境变量覆盖。
"""

import json
import os
import time

import paho.mqtt.client as mqtt

HOST = os.environ.get("BROKER_HOST", "203.0.113.10")
PORT = int(os.environ.get("BROKER_PORT", "11883"))
USER = os.environ.get("BROKER_USER", "device-user")
PASS = os.environ.get("BROKER_PASS", "device-pass")
SN = os.environ.get("DEVICE_SN", "REC-2026-0001")
PREFIX = "thing/product/%s" % SN

SAMPLES = [
    (PREFIX + "/state",
     {"qt": "1", "1x": "28.1745667778", "1y": "112.9164105102",
      "timestamp": "1795767603424", "battery": "56"}),
    (PREFIX + "/property/set",
     {"tid": "6a7bfe89-c386-4043-b600-b518e10096cc",
      "timestamp": 1598411295123, "data": {"fps": 20}}),
    (PREFIX + "/property/set_reply",
     {"tid": "6a7bfe89-c386-4043-b600-b518e10096cc",
      "timestamp": 1598411295123, "data": {"fps": {"result": 0}}}),
    (PREFIX + "/events",
     {"tid": "42a19f36-5117-4520-bd13-fd61d818d52e",
      "timestamp": 1598411295123, "need_reply": 0,
      "method": "start_recording", "data": {}}),
    (PREFIX + "/events",
     {"tid": "42a19f36-5117-4520-bd13-fd61d8183333",
      "timestamp": 1598411295123, "need_reply": 0,
      "method": "end_recording", "data": {}}),
]


def main():
    client = mqtt.Client(mqtt.CallbackAPIVersion.VERSION1,
                         client_id="wb_doc_samples_" + str(int(time.time())))
    client.username_pw_set(USER, PASS)
    connected = []

    def on_connect(c, u, f, rc):
        connected.append(rc)
        print("CONNACK rc=%s" % rc, flush=True)

    client.on_connect = on_connect
    client.connect(HOST, PORT, 30)
    client.loop_start()
    deadline = time.time() + 10
    while not connected and time.time() < deadline:
        time.sleep(0.1)
    if not connected or connected[0] != 0:
        print("连接失败: %s" % connected, flush=True)
        client.loop_stop()
        return 1

    print("broker=%s:%d sn=%s" % (HOST, PORT, SN), flush=True)
    for topic, body in SAMPLES:
        payload = json.dumps(body, separators=(",", ":"), ensure_ascii=False)
        info = client.publish(topic, payload, qos=1)
        info.wait_for_publish(5)
        print("已发送 %s\n  %s\n  published=%s" %
              (topic, payload, info.is_published()), flush=True)
        time.sleep(1)

    client.loop_stop()
    client.disconnect()
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
