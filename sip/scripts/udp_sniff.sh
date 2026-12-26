#!/usr/bin/env bash
# ===================================================================
# 在指定 UDP 端口上"裸监听", 只打印不回應答。
#
# 用途: 手机点「登录」但 PC 端一行日志都没有时, 用它判断
#       「手机的包根本没到这台机器」 还是 「到了但我们的应答没被接受」。
#
#   用法:
#     pkill -f cx_sip_test              # 必须先把占着 5060 的程序停掉
#     bash scripts/udp_sniff.sh         # 默认 5060
#     bash scripts/udp_sniff.sh 5060
#
#   然后手机点「登录」:
#     - 这里打出 "来自 192.168.1.55:xxxxx"  -> 包到了, 是应答内容的问题
#     - 什么都不打印                        -> 网络/权限问题 (本地网络权限、AP 隔离、不同网段)
#
# 5060 > 1024, 不需要 root。
# ===================================================================
set -u

PORT="${1:-5060}"
PY="$(command -v python3 || command -v python || true)"

if [ -z "$PY" ]; then
    echo "没有 python3, 用这个代替:"
    echo "  nc -ul $PORT"
    exit 1
fi

exec "$PY" - "$PORT" <<'PY'
import socket, sys, time, datetime

port = int(sys.argv[1])
s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
s.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)

try:
    s.bind(("0.0.0.0", port))
except OSError as e:
    print("绑定 0.0.0.0:%d 失败: %s" % (port, e))
    print("多半是 cx_sip_test 还在跑, 先执行: pkill -f cx_sip_test")
    sys.exit(1)

print("裸监听 udp 0.0.0.0:%d (只收不答)" % port)
print("现在去手机上点「登录」, 下面出现内容就说明包到了")
print("-" * 62)
sys.stdout.flush()

seen = {}
total = 0
try:
    while True:
        data, addr = s.recvfrom(65535)
        total += 1
        src = "%s:%d" % (addr[0], addr[1])
        seen[src] = seen.get(src, 0) + 1
        ts = datetime.datetime.now().strftime("%H:%M:%S")
        text = data.decode("utf-8", "replace").replace("\r\n", "\n").replace("\n", " | ")
        first = text.split(" | ")[0][:100]
        print("[%s] #%d 来自 %-22s %5d 字节" % (ts, total, src, len(data)))
        print("        %s" % first)
        if total == 1 or seen[src] == 1:
            print("        ---- 完整内容 ----")
            for line in text.split(" | "):
                if line.strip():
                    print("        " + line)
            print("        ------------------")
        sys.stdout.flush()
except KeyboardInterrupt:
    print()
    print("-" * 62)
    if not total:
        print("一个包都没收到。按这个顺序查:")
        print("  1) 手机 IP 是 192.168.1.x 吗 (iPhone: 设置-无线局域网-当前网络右侧 i)")
        print("  2) iPhone: 设置-PortSIP UC-本地网络 是不是被关了")
        print("  3) 路由器有没有开 AP 隔离 / 访客网络")
        print("  4) 高级选项里的「出站代理」是不是还留着 <-PC_IP>:5060 的灰字占位")
    else:
        print("共收到 %d 个包, 来源: %s" % (total, ", ".join(seen)))
PY
