#!/usr/bin/env bash
# ============================================================================
#  PC 端环境自检 —— 在开手机之前先跑这个, 能提前排除掉一半问题.
#
#  用法:
#      ./scripts/pc_check.sh              # 检查 + 给出建议命令
#      ./scripts/pc_check.sh <手机IP>      # 顺便测一下到手机的连通性
#
#  只读, 不改任何配置.
# ============================================================================
set -u

PEER=${1:-}
ROOT=$(cd "$(dirname "$0")/.." && pwd)
PREFIX=${BARESIP_PREFIX:-$ROOT/third_party/prefix}

say()  { printf '\n\033[1;36m== %s\033[0m\n' "$*"; }
ok()   { printf '  \033[32m✓\033[0m %s\n' "$*"; }
warn() { printf '  \033[33m!\033[0m %s\n' "$*"; }
bad()  { printf '  \033[31m✗\033[0m %s\n' "$*"; }

PROBLEM=0

# ---------------------------------------------------------------- 网络
say "网络"
IP=$(ip route get 1.1.1.1 2>/dev/null | awk '{for(i=1;i<=NF;i++) if($i=="src"){print $(i+1); exit}}')
[ -n "${IP:-}" ] || IP=$(hostname -I 2>/dev/null | awk '{print $1}')
if [ -n "${IP:-}" ]; then
    ok "本机 IP: $IP    (手机要呼 sip:<user>@$IP)"
else
    bad "取不到本机 IP, 检查网卡"
    PROBLEM=1
fi

if [ -n "$PEER" ]; then
    if ping -c 1 -W 1 "$PEER" >/dev/null 2>&1; then
        ok "能 ping 通手机 $PEER"
    else
        warn "ping 不通 $PEER (有些手机禁 ping, 不代表一定不行; 但先确认同一网段)"
    fi
fi

# ---------------------------------------------------------------- 端口
say "端口占用"
if command -v ss >/dev/null 2>&1; then
    BUSY=$(ss -lun 2>/dev/null | awk '$5 ~ /:5060$/ {print}')
    if [ -n "$BUSY" ]; then
        bad "UDP 5060 已被占用 —— 先关掉占用的程序 (另一个 baresip/linphone?)"
        echo "$BUSY" | sed 's/^/      /'
        PROBLEM=1
    else
        ok "UDP 5060 空闲"
    fi
else
    warn "没有 ss 命令, 跳过端口检查 (apt install iproute2)"
fi

# ---------------------------------------------------------------- 音频
say "音频设备"
if command -v arecord >/dev/null 2>&1; then
    CAP=$(arecord -l 2>/dev/null | grep -c '^card')
    PLY=$(aplay -l 2>/dev/null | grep -c '^card')
    if [ "$CAP" -gt 0 ] && [ "$PLY" -gt 0 ]; then
        ok "采集卡 $CAP 个 / 播放卡 $PLY 个"
        arecord -l 2>/dev/null | grep '^card' | sed 's/^/      /'
    else
        bad "没有可用声卡 (采集 $CAP / 播放 $PLY) —— 通话会没有声音"
        PROBLEM=1
    fi
else
    warn "没有 arecord, 装 alsa-utils 后再看"
fi

# ---------------------------------------------------------------- 显示
say "显示环境 (手机视频要在 PC 上显示, 没这个就看不到画面)"
if [ -n "${DISPLAY:-}" ]; then
    if command -v xdpyinfo >/dev/null 2>&1 && xdpyinfo >/dev/null 2>&1; then
        ok "DISPLAY=$DISPLAY 可用"
    elif command -v xset >/dev/null 2>&1 && xset q >/dev/null 2>&1; then
        ok "DISPLAY=$DISPLAY 可用"
    else
        warn "DISPLAY=$DISPLAY 设了但连不上 X server (ssh 登录? 试试 export DISPLAY=:0)"
        PROBLEM=1
    fi
else
    warn "DISPLAY 为空 —— 屏幕上出不来画面 (库会自动降级, 通话本身不受影响)"
    if command -v Xvfb >/dev/null 2>&1; then
        echo "      可以无头跑:  Xvfb :99 & DISPLAY=:99 ./build/cx_sip_test ..." | sed 's/^/  /'
    fi
    echo "      或者用内建后端把帧存成 BMP:  -D cxdump -F \$HOME/sip_frames" | sed 's/^/  /'
fi

# ---------------------------------------------------------------- 解码
say "H.264 解码能力 (手机发过来的是 H.264)"
if command -v ffmpeg >/dev/null 2>&1; then
    if ffmpeg -hide_banner -decoders 2>/dev/null | grep -qi ' h264'; then
        ok "ffmpeg 带 H.264 解码器"
    else
        bad "ffmpeg 没有 h264 解码器"
        PROBLEM=1
    fi
else
    warn "没有 ffmpeg 命令 (baresip 用的是 libavcodec 库, 不一定要命令行)"
fi
for m in avcodec x11 g711 auconv auresamp; do
    if [ -f "$PREFIX/lib/baresip/modules/$m.so" ]; then
        ok "baresip 模块 $m 已编译"
    else
        bad "baresip 模块 $m 缺失 —— 先跑 bash scripts/build_baresip.sh"
        [ "$m" = "x11" ] && warn "x11 缺失 = 有 DISPLAY 也看不见画面 (需要 Xshm: libxext-dev)"
        PROBLEM=1
    fi
done

# ---------------------------------------------------------------- 防火墙
say "防火墙"
if command -v ufw >/dev/null 2>&1; then
    if ufw status 2>/dev/null | grep -q 'Status: active'; then
        ufw status 2>/dev/null | grep -E '5060|10000' >/dev/null \
            && ok "ufw 已放行 5060 / RTP" \
            || { warn "ufw 开着但没看到 5060 规则"; \
                 echo "      sudo ufw allow 5060/udp; sudo ufw allow 10000:20000/udp" | sed 's/^/  /'; }
    else
        ok "ufw 未启用"
    fi
else
    ok "没有 ufw"
fi

# ---------------------------------------------------------------- 结论
say "结论"
if [ "$PROBLEM" = "0" ]; then
    ok "环境看起来没问题"
else
    warn "有需要处理的项目, 见上面 ✗ / ! 的行"
fi

cat <<EOF

手机把视频推给电脑(电脑只看不收)时, 这样启动:

  ./build/cx_sip_test -s ${IP:-<本机IP>}:5060 -u cx -p secret -v -r -l

  -v  开视频
  -r  只收不发(只收不发, 不需要摄像头)
  -l  只接听

手机 Linphone 拨:  sip:cx@${IP:-<本机IP>}:5060

EOF
