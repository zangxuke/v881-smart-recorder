#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""验证 MQTT property/set 的多属性分派与录像参数控制面。

自动通过串口让板子常驻运行，然后发两条设置消息：
  1) 合法值: fps=25, resolution=1280x720, bitrate=1500, volume=48 -> 4 个 result=0
  2) 非法值: fps=31, resolution=800x600, bitrate=10, volume=200 -> 4 个 result=1
"""

import json
import os
import time
import uuid

import paho.mqtt.client as mqtt
import serial

HOST = os.environ.get("BROKER_HOST", "203.0.113.10")
PORT = int(os.environ.get("BROKER_PORT", "11883"))
USER = os.environ.get("BROKER_USER", "device-user")
PASS = os.environ.get("BROKER_PASS", "device-pass")
SN = os.environ.get("DEVICE_SN", "REC-2026-0001")
COM = os.environ.get("BOARD_COM", "COM4")
BOARD_DIR = os.environ.get("BOARD_DIR", "/mnt/UDISK/cxmqtt")
PREFIX = "thing/product/%s" % SN

replies = []


def on_message(client, userdata, msg):
    try:
        d = json.loads(msg.payload.decode())
    except Exception:
        return
    replies.append(d)
    print("[recv] %s -> %s" % (msg.topic, msg.payload.decode()), flush=True)


def board_cmd(s, cmd, wait=2.0):
    s.reset_input_buffer()
    time.sleep(0.1)
    s.write(cmd.encode() + b"\r")
    s.flush()
    buf = b""
    t0 = time.time()
    while time.time() - t0 < wait:
        data = s.read(8192)
        if data:
            buf += data
    print("[board] %s\n%s" % (cmd, buf.decode("utf-8", "replace").strip()[-800:]), flush=True)


def main():
    s = serial.Serial(COM, 115200, timeout=0.2)
    board_cmd(s, "cd %s && killall cx_mqtt_test 2>/dev/null; "
                 "(./run.sh -H 30 -v > resident.log 2>&1 &)" % BOARD_DIR)

    client = mqtt.Client(mqtt.CallbackAPIVersion.VERSION1,
                         client_id="wb_rec_ctl_" + uuid.uuid4().hex[:6])
    client.username_pw_set(USER, PASS)
    client.on_message = on_message
    client.connect(HOST, PORT, 30)
    client.loop_start()
    client.subscribe(PREFIX + "/property/set_reply", qos=1)
    time.sleep(2)

    cases = [
        ("合法值", {"fps": 25, "resolution": "1280x720",
                  "bitrate": 1500, "volume": 48}, 0),
        ("非法值", {"fps": 31, "resolution": "800x600",
                  "bitrate": 10, "volume": 200}, 1),
    ]

    for name, data, expect in cases:
        tid = str(uuid.uuid4())
        payload = json.dumps({"tid": tid, "timestamp": int(time.time() * 1000),
                              "data": data}, separators=(",", ":"))
        print("[send] %s: %s" % (name, payload), flush=True)
        client.publish(PREFIX + "/property/set", payload, qos=1)
        deadline = time.time() + 12
        while time.time() < deadline:
            got = [r for r in replies if r.get("tid") == tid]
            if len(got) >= len(data):
                break
            time.sleep(0.2)
        got = [r for r in replies if r.get("tid") == tid]
        ok = len(got) == len(data)
        if ok:
            for r in got:
                prop = next(iter(r.get("data", {})))
                res = r["data"][prop].get("result")
                if prop not in data or res != expect:
                    ok = False
        print("[%s] %s: 收到 %d/%d 条, 期望 result=%d" %
              ("PASS" if ok else "FAIL", name, len(got), len(data), expect), flush=True)

    board_cmd(s, "killall cx_mqtt_test 2>/dev/null; echo killed")
    s.close()
    client.loop_stop()
    client.disconnect()


if __name__ == "__main__":
    main()
