#!/usr/bin/env bash
# ============================================================================
#  直接 TCP 推文件到板子（板上没有 wget / tftp / ftp，但有 nc 和 tar）
#
#  用法：
#      bash scripts/push_nc.sh                    # 打包 build/deploy 并监听 9000
#      PORT=9100 bash scripts/push_nc.sh
#
#  它会先打包，然后打印板子上要执行的命令，之后在本机监听等板子连进来。
#  板子端（串口或 telnet 里）：
#      mkdir -p /mnt/UDISK/cxsip && cd /mnt/UDISK/cxsip
#      nc <PC_IP> 9000 | tar xf -
#
#  用 python3 发送而不是 nc，是为了绕开 nc 各版本 -l/-p 参数不一致的坑。
# ============================================================================
set -u

ROOT=$(cd "$(dirname "$0")/.." && pwd)
SRC=${SRC:-$ROOT/build/deploy}
PORT=${PORT:-9000}
TARFILE=${TARFILE:-$ROOT/build/deploy.tar}

[ -d "$SRC" ] || { echo "没有 $SRC —— 先跑 bash scripts/deploy_http.sh --prepare"; exit 1; }
command -v python3 >/dev/null 2>&1 || { echo "没有 python3"; exit 1; }

PC_IP=${PC_IP:-$(ip -4 -o addr show scope global 2>/dev/null | awk '{print $4}' \
    | cut -d/ -f1 | grep '^192\.168\.0\.' | head -1)}
[ -n "$PC_IP" ] || PC_IP=$(hostname -I 2>/dev/null | awk '{print $1}')
[ -n "$PC_IP" ] || { echo "取不到本机 IP，用 PC_IP=x.x.x.x 指定"; exit 1; }

say()  { printf '\n\033[1;36m==> %s\033[0m\n' "$*"; }

say "打包 $SRC"
tar cf "$TARFILE" -C "$SRC" . || exit 1
printf '  %s  (%s)\n' "$TARFILE" "$(du -h "$TARFILE" | cut -f1)"

cat <<EOF

板上执行（串口或 telnet 里，注意 IP 是 PC 的）：
  mkdir -p /mnt/UDISK/cxsip
  cd /mnt/UDISK/cxsip
  nc $PC_IP $PORT | tar xf -

EOF

exec python3 - "$TARFILE" "$PORT" <<'PY'
import socket, sys
path, port = sys.argv[1], int(sys.argv[2])
s = socket.socket()
s.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
s.bind(("0.0.0.0", port))
s.listen(1)
print("监听 %d 端口，等板子连进来（Ctrl-C 取消）..." % port, flush=True)
c, addr = s.accept()
print("已连接:", addr, flush=True)
n = 0
with open(path, "rb") as f:
    while True:
        b = f.read(65536)
        if not b:
            break
        c.sendall(b)
        n += len(b)
c.shutdown(socket.SHUT_WR)
c.close()
s.close()
print("发送完成，共 %d 字节" % n)
PY
