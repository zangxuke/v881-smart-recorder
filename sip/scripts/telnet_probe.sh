#!/usr/bin/env bash
# ============================================================================
#  在候选主机上试常见 root 密码，进去后打印型号，用来认出哪台是开发板
#
#  用法：
#      bash scripts/telnet_probe.sh                       # 用默认候选列表
#      bash scripts/telnet_probe.sh 192.168.1.89 192.168.1.71
#      PASSWORDS="__EMPTY__ 123456" bash scripts/telnet_probe.sh 192.168.1.89
#
#  说明：Tina 出厂镜像 root 常是空密码，telnet 提示 Password 时直接回车即可，
#        脚本里用 __EMPTY__ 表示"发一个空行"。
# ============================================================================
set -u

IPS=${*:-"192.168.1.89 192.168.1.152 192.168.1.161 192.168.1.210"}
PASSWORDS=${PASSWORDS:-"__EMPTY__ 123456 tina foxpi root admin password 888888"}
TIMEOUT=${TIMEOUT:-12}

command -v telnet >/dev/null 2>&1 || { echo "没有 telnet 客户端"; exit 1; }

say() { printf '\n\033[1;36m==> %s\033[0m\n' "$*"; }

try_one() {   # $1=ip $2=password  -> 成功时 echo 输出
    local ip=$1 pw=$2 out body
    [ "$pw" = "__EMPTY__" ] && pw=""
    out=$(
        {
            sleep 1; echo root
            sleep 1; echo "$pw"
            sleep 1
            echo 'echo ===BEGIN==='
            echo 'uname -m'
            echo 'cat /proc/device-tree/model 2>/dev/null; echo'
            echo "ip -4 a | grep 'inet ' | head -4"
            echo 'echo ===END==='
            sleep 2
            echo exit
        } | timeout "$TIMEOUT" telnet "$ip" 2>/dev/null | tr -d '\r'
    )
    # telnet 会把命令本身回显一遍，只认最后一对标记之间的内容才不会误判
    body=$(printf '%s\n' "$out" | awk '
        /===BEGIN===/ { buf=""; inb=1; next }
        /===END===/   { inb=0; ok=1;  next }
        inb           { buf = buf $0 "\n" }
        END           { if (ok) printf "%s", buf; exit(ok ? 0 : 1) }
    ') || return 1
    [ -n "$body" ] || return 1
    printf '%s' "$body"
}

hit=0
for ip in $IPS; do
    say "试 $ip"
    got=0
    for pw in $PASSWORDS; do
        label=$pw
        [ "$pw" = "__EMPTY__" ] && label="(空密码)"
        if out=$(try_one "$ip" "$pw"); then
            printf '  \033[32m✓ 登录成功，密码: %s\033[0m\n' "$label"
            printf '%s\n' "$out" | sed 's/^/     /'
            got=1; hit=1
            break
        fi
        printf '  \033[33m·\033[0m %s\n' "$label"
    done
    [ "$got" = 0 ] && printf '  \033[31m✗\033[0m 常见密码都不对\n'
done

say "结论"
if [ "$hit" = 0 ]; then
    echo "  没有试出来。要么密码是自定义的（问一下设备是谁配的），"
    echo "  要么这几台都不是你的板子 —— 那就得走 UART 串口看启动日志。"
else
    echo "  认板子看上面打印的 model / uname -m："
    echo "    · 出现 riscv64 / riscv32 → 就是全志 V861 这块（RISC-V）"
    echo "    · 出现 'sun20i' / 'v861' / 'foxpi' 字样 → 基本可确认"
    echo "  确认后直接 telnet 进去，把 /mnt/UDISK 准备好拉文件即可。"
fi
