#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""按《记录仪通信topic和消息.md》对板端 cx_mqtt_test 做端到端自测。

PC 上的 paho 客户端扮演“后台”：订阅四个主题，并通过串口驱动板子发送，
再校验收到的 state / events / property/set_reply 是否符合文档。

用法：
    python mqtt/tests/protocol_loopback_test.py
    BROKER_HOST=broker.emqx.io python mqtt/tests/protocol_loopback_test.py
"""

import json
import os
import re
import sys
import time
import uuid

import paho.mqtt.client as mqtt
import serial

BROKER_HOST = os.environ.get("BROKER_HOST", "broker.example.com")
BROKER_PORT = int(os.environ.get("BROKER_PORT", "1883"))
SN = os.environ.get("SN", "00001")
COM = os.environ.get("BOARD_COM", "COM4")
BOARD_DIR = os.environ.get("BOARD_DIR", "/mnt/UDISK/cxmqtt")

PREFIX = "thing/product/%s" % SN
TOPICS = {
    "state": PREFIX + "/state",
    "set": PREFIX + "/property/set",
    "reply": PREFIX + "/property/set_reply",
    "events": PREFIX + "/events",
}

received = []
connected = False


def on_connect(client, userdata, flags, rc):
    global connected
    connected = (rc == 0)
    print("[mqtt] 连接结果 rc=%s" % rc, flush=True)
    for name, topic in TOPICS.items():
        client.subscribe(topic, qos=1)
        print("[mqtt] 订阅 %s -> %s" % (name, topic), flush=True)


def on_message(client, userdata, msg):
    try:
        body = json.loads(msg.payload.decode("utf-8"))
    except Exception:
        body = msg.payload.decode("utf-8", "replace")
    received.append((msg.topic, body, msg.payload))
    print("[recv] %s\n       %s" % (msg.topic, msg.payload.decode("utf-8", "replace")), flush=True)


class Board:
    def __init__(self):
        self.s = serial.Serial(COM, 115200, timeout=0.2)
        self.s.reset_input_buffer()

    def cmd(self, command, wait=2.0):
        self.s.reset_input_buffer()
        time.sleep(0.1)
        self.s.write(command.encode() + b"\r")
        self.s.flush()
        buf = b""
        t0 = time.time()
        while time.time() - t0 < wait:
            data = self.s.read(8192)
            if data:
                buf += data
        text = buf.decode("utf-8", "replace")
        print("[board] $ %s\n%s" % (command, text.strip()[-1200:]), flush=True)
        return text

    def close(self):
        self.s.close()


def wait_for(topic, predicate, timeout=20):
    """等待某个主题上满足 predicate 的消息，返回主题/对象/原始字节。"""
    deadline = time.time() + timeout
    while time.time() < deadline:
        for item in received:
            if item[0] == topic and predicate(item[1]):
                return item
        time.sleep(0.2)
    return None


def check(name, ok, detail=""):
    print("[%s] %s %s" % ("PASS" if ok else "FAIL", name, detail), flush=True)
    return bool(ok)


def main():
    client = mqtt.Client(mqtt.CallbackAPIVersion.VERSION1,
                         client_id="wb_backend_" + uuid.uuid4().hex[:8])
    client.on_connect = on_connect
    client.on_message = on_message
    client.connect(BROKER_HOST, BROKER_PORT, 30)
    client.loop_start()

    deadline = time.time() + 10
    while not connected and time.time() < deadline:
        time.sleep(0.2)
    if not connected:
        print("FAIL: 后台客户端连不上 broker", flush=True)
        client.loop_stop()
        return 1

    board = Board()
    results = []

    try:
        time.sleep(1)

        # ---------- 1. state 心跳 ----------
        board.cmd("cd %s && ./cx_mqtt_test -h %s -p %d -i wb_state -u '' -P '' "
                  "-1 -v -g 1 -x 28.1745667778 -y 112.9164105102 -b 56"
                  % (BOARD_DIR, BROKER_HOST, BROKER_PORT), wait=14)
        item = wait_for(TOPICS["state"], lambda d: isinstance(d, dict), timeout=15)
        ok = item is not None
        if ok:
            d = item[1]
            ok = check("state 字段齐全",
                       all(k in d for k in ("qt", "1x", "1y", "timestamp", "battery")))
            ok &= check("state 五字段均为字符串",
                        all(isinstance(d.get(k), str) for k in
                            ("qt", "1x", "1y", "timestamp", "battery")), str(d))
            ok &= check("state timestamp 13 位",
                        bool(re.fullmatch(r"\d{13}", str(d.get("timestamp", "")))),
                        str(d.get("timestamp")))
            ok &= check("state GPS/电量样例一致",
                        d.get("1x") == "28.1745667778" and
                        d.get("1y") == "112.9164105102" and
                        d.get("battery") == "56")
        results.append(("state", ok))

        # ---------- 2. events 事件 ----------
        for method in ("start_recording", "end_recording"):
            board.cmd("cd %s && ./cx_mqtt_test -h %s -p %d -i wb_%s -u '' -P '' "
                      "-E %s -v" % (BOARD_DIR, BROKER_HOST, BROKER_PORT,
                                    method[:6], method), wait=14)
        ok = True
        for method in ("start_recording", "end_recording"):
            item = wait_for(TOPICS["events"],
                            lambda d, m=method: isinstance(d, dict) and d.get("method") == m,
                            timeout=15)
            if not item:
                ok = check("events %s 收到" % method, False)
                continue
            d = item[1]
            ok &= check("events %s 字段" % method,
                        bool(re.fullmatch(r"[0-9a-f\-]{36}", str(d.get("tid", "")))) and
                        isinstance(d.get("timestamp"), int) and
                        d.get("need_reply") == 0 and
                        d.get("data") == {}, str(d))
        results.append(("events", ok))

        # ---------- 3. property/set -> set_reply ----------
        board.cmd("cd %s && killall cx_mqtt_test 2>/dev/null; "
                  "(./cx_mqtt_test -h %s -p %d -i wb_resident -u '' -P '' "
                  "-H 30 -v > resident.log 2>&1 &)"
                  % (BOARD_DIR, BROKER_HOST, BROKER_PORT), wait=2)
        time.sleep(3)
        tid = "6a7bfe89-c386-4043-b600-b518e10096cc"
        payload = json.dumps({"tid": tid, "timestamp": 1598411295123,
                              "data": {"fps": 20}}, separators=(",", ":"))
        print("[send] %s -> %s" % (TOPICS["set"], payload), flush=True)
        client.publish(TOPICS["set"], payload, qos=1)
        item = wait_for(TOPICS["reply"],
                        lambda d: isinstance(d, dict) and d.get("tid") == tid, timeout=15)
        ok = item is not None
        if ok:
            d = item[1]
            fps = d.get("data", {}).get("fps", {}) if isinstance(d.get("data"), dict) else {}
            ok = check("set_reply tid 关联", d.get("tid") == tid)
            ok &= check("set_reply result=0", fps.get("result") == 0, str(d))
            ok &= check("set_reply timestamp 为数字",
                        isinstance(d.get("timestamp"), int), str(d.get("timestamp")))
        else:
            check("set_reply 收到", False)
        results.append(("property/set -> set_reply", ok))
        board.cmd("killall cx_mqtt_test 2>/dev/null; echo killed", wait=2)
    finally:
        board.close()
        client.loop_stop()
        client.disconnect()

    print("\n========== 汇总 ==========", flush=True)
    for name, ok in results:
        print("%-28s %s" % (name, "PASS" if ok else "FAIL"), flush=True)
    return 0 if all(ok for _, ok in results) else 2


if __name__ == "__main__":
    sys.exit(main())
