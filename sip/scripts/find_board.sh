#!/usr/bin/env bash
# ============================================================================
#  在局域网里找板子：扫本机所在 /24 网段，列出在线主机 + 开放的端口
#
#  用法（PC 上跑，不需要 sudo）：
#      bash scripts/find_board.sh
#      SUBNET=192.168.0 bash scripts/find_board.sh     # 手动指定网段
#      PORT_LIST="23 22 80" bash scripts/find_board.sh # 只探这几个端口
#
#  判断依据：Tina 默认开 telnetd(23)，装了 dropbear 的还有 22。
#  开 23 的那台基本就是板子，直接 telnet 上去。
# ============================================================================
set -u

PING_TIMEOUT=${PING_TIMEOUT:-1}
PORT_LIST=${PORT_LIST:-"23 22 80 443 5555 7681"}

say()  { printf '\n\033[1;36m==> %s\033[0m\n' "$*"; }
ok()   { printf '  \033[32m✓\033[0m %s\n' "$*"; }
warn() { printf '  \033[33m!\033[0m %s\n' "$*"; }

# ---------------------------------------------------------------- 网段
if [ -n "${SUBNET:-}" ]; then
    subnets=$SUBNET
else
    addrs=$(ip -4 -o addr show scope global 2>/dev/null | awk '{print $4}')
    [ -n "$addrs" ] || addrs=$(ip -4 -o addr show 2>/dev/null | awk '{print $4}')
    [ -n "$addrs" ] || { echo "读不到本机网卡地址（没有 ip 命令？）"; exit 1; }

    say "本机地址"
    for c in $addrs; do
        a=${c%/*}; m=${c#*/}
        [ "$m" = "$c" ] && m=32
        printf '  %-18s /%s\n' "$a" "$m"
    done

    subnets=$(for c in $addrs; do
        a=${c%/*}; m=${c#*/}
        [ "$m" = "$c" ] && m=32
        [ "$m" = 24 ] && echo "${a%.*}"
    done | sort -u)
fi

[ -n "$subnets" ] || { warn "没有 /24 网段，用 SUBNET=192.168.0 bash scripts/find_board.sh 指定"; exit 1; }

# ---------------------------------------------------------------- 扫在线主机
tmp=$(mktemp)
trap 'rm -f "$tmp"' EXIT

for s in $subnets; do
    say "扫描 $s.0/24（ping -W$PING_TIMEOUT，并发）"
    for i in $(seq 1 254); do
        ( ping -c1 -W"$PING_TIMEOUT" "$s.$i" >/dev/null 2>&1 && echo "$s.$i" >> "$tmp" ) &
    done
    wait
done

live=$(sort -t. -k4 -n "$tmp" 2>/dev/null)
if [ -z "$live" ]; then
    warn "一个都没扫到。板子没开机？网线没接到同一个交换机？"
    exit 0
fi

# ---------------------------------------------------------------- 探端口
probe_port() {   # $1=ip $2=port
    timeout 1 bash -c "echo > /dev/tcp/$1/$2" 2>/dev/null
}

say "在线主机与开放端口"
found=""
for ip in $live; do
    opens=""
    for p in $PORT_LIST; do
        probe_port "$ip" "$p" && opens="$opens $p"
    done
    if [ -n "$opens" ]; then
        printf '  %-15s 端口:%s\n' "$ip" "$opens"
        case "$opens" in *" 23 "*) found="$found telnet:$ip";; esac
        case "$opens" in *" 22 "*) found="$found ssh:$ip";; esac
    else
        printf '  %-15s (无常见端口)\n' "$ip"
    fi
done

say "结论"
case "$found" in
    *telnet:*)
        ip=${found#*telnet:}; ip=${ip%% *}
        ok "疑似板子: $ip （开了 telnet）"
        echo "     telnet $ip        # 用户名 root，一般免密"
        ;;
    *ssh:*)
        ip=${found#*ssh:}; ip=${ip%% *}
        ok "疑似板子: $ip （开了 ssh）"
        echo "     ssh root@$ip      # 密码通常为空或 123456"
        ;;
    *)
        warn "没找到开 telnet/ssh 的主机"
        echo "     若能看到板子对应的 IP，先手工试: telnet <IP>"
        echo "     都没有的话就得用 UART 串口了（3.3V USB-TTL，115200）"
        ;;
esac
