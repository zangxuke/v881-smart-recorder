#!/usr/bin/env bash
# ============================================================================
#  把编好的 cx_sip + baresip 推到板子上，并生成板上的启动脚本 run.sh
#
#  必须在 PC 上跑（Windows 的 Git Bash 或 Linux 都行），板子用 USB 连着。
#
#  用法:
#      bash scripts/deploy_board.sh                  # 推 + 生成 run.sh
#      bash scripts/deploy_board.sh --check          # 只检查，不推
#      BOARD_IP=192.168.1.71 bash scripts/deploy_board.sh
#      ADB=/path/to/adb bash scripts/deploy_board.sh
#
#  可选环境变量:
#      BOARD_IP    板子 IP（写进 run.sh 的 -s），默认 192.168.1.71
#      BOARD_DIR   板上目录，默认 /mnt/UDISK/cxsip
#      PREFIX      交叉编出来的 baresip 前缀，默认 third_party/prefix-rv32
#      ADB         adb 可执行文件路径（Windows 上不在 PATH 时用）
#      SDK_ROOT    Tina SDK 根，默认 /opt/v881-sdk/tina-v861
#      READELF     riscv32 readelf，默认从 SDK 里自动找（补系统库要用）
# ============================================================================
set -u

ROOT=$(cd "$(dirname "$0")/.." && pwd)
BOARD_IP=${BOARD_IP:-192.168.1.71}
BOARD_DIR=${BOARD_DIR:-/mnt/UDISK/cxsip}
PREFIX=${PREFIX:-$ROOT/third_party/prefix-rv32}
BIN=${BIN:-$ROOT/build/cx_sip_test}

# 板上缺的系统库从这几处找（libstdc++ / libgcc_s 只在 toolchain 的 sysroot 里，
# staging 的 target/usr/lib 是没有的）。路径不存在会自动试 CIFS 共享的等价路径。
SDK_ROOT=${SDK_ROOT:-/opt/v881-sdk/tina-v861}
MPP_STAGING=${MPP_STAGING:-$SDK_ROOT/out/v861/bga_foxpi/openwrt/staging_dir/target}
SYSROOT_LIB=${SYSROOT_LIB:-$SDK_ROOT/prebuilt/rootfsbuilt/riscv/Xuantie-900-gcc-linux-6.6.36-musl32-x86_64-V3.3.0/sysroot/lib32/ilp32d}

# 编译在 Linux 上做、adb 在 Windows 上跑 是最常见的组合：
# 本地没有 build/ 时，自动去 CIFS 共享里找同一份工程。
CIFS=${CIFS:-//192.168.1.21/user/v881/src/demo/sip}
if [ ! -f "$BIN" ] && [ -f "$CIFS/build/cx_sip_test" ]; then
    BIN=$CIFS/build/cx_sip_test
fi
if [ ! -d "$PREFIX/lib" ] && [ -d "$CIFS/third_party/prefix-rv32/lib" ]; then
    PREFIX=$CIFS/third_party/prefix-rv32
fi

CHECK_ONLY=0
for a in "$@"; do
    case "$a" in
        --check) CHECK_ONLY=1 ;;
        -h|--help) sed -n '2,24p' "$0"; exit 0 ;;
        *) echo "未知参数: $a"; exit 2 ;;
    esac
done

say()  { printf '\n\033[1;36m==> %s\033[0m\n' "$*"; }
ok()   { printf '  \033[32m✓\033[0m %s\n' "$*"; }
warn() { printf '  \033[33m!\033[0m %s\n' "$*"; }
die()  { printf '  \033[31m✗\033[0m %s\n' "$*"; exit 1; }

# ---------------------------------------------------------------- 找 adb
find_adb() {
    if [ -n "${ADB:-}" ] && [ -x "$ADB" ]; then echo "$ADB"; return; fi
    if command -v adb >/dev/null 2>&1; then command -v adb; return; fi
    local c
    for c in \
        "/d/新建文件夹/pengxuexi/tools/PhoenixSuit1.19/adb" \
        "/c/Program Files/PhoenixSuit/adb" \
        "$HOME/Android/Sdk/platform-tools/adb"
    do
        [ -x "$c" ] && { echo "$c"; return; }
    done
    echo ""
}

ADB_BIN=$(find_adb)
[ -n "$ADB_BIN" ] || die "找不到 adb；用 ADB=/path/to/adb 指定"

# Git Bash 会把 /mnt/UDISK/xxx 改写成 Windows 路径，必须关掉。
# 但 Windows 版 adb 又不认 /d/... 这种本地路径，所以本地文件单独用 wpath 转。
export MSYS_NO_PATHCONV=1
wpath() { cygpath -w "$1" 2>/dev/null || printf '%s' "$1"; }

# ---------------------------------------------------------------- 检查
say "检查产物"

[ -f "$BIN" ] || die "没有 $BIN\n     先交叉编: bash scripts/build_board.sh\n     再编本库: make clean && make WITH_MPP=1 BARESIP_PREFIX=\$PWD/third_party/prefix-rv32 CC=<交叉gcc> MPP_STAGING=<staging>/target"
[ -f "$PREFIX/lib/libbaresip.so" ] || die "没有 $PREFIX/lib/libbaresip.so —— 先跑 scripts/build_board.sh"
[ -d "$PREFIX/lib/baresip/modules" ] || die "没有模块目录 —— build_board.sh 可能没跑完"

# ELF e_machine 在偏移 18，2 字节小端；RISC-V = 0xF3，x86-64 = 0x3E
MACHINE=$(od -An -tx1 -j18 -N2 "$BIN" 2>/dev/null | tr -d ' \n')
case "$MACHINE" in
    f300) ok "cx_sip_test 是 RISC-V (riscv32)" ;;
    3e00) die "cx_sip_test 是 x86-64！要在 make 时加 CC=<交叉编译器> WITH_MPP=1" ;;
    *)    warn "读不出架构 (e_machine=$MACHINE)，继续但注意别推错" ;;
esac

ok "adb      : $ADB_BIN"
ok "板子 IP  : $BOARD_IP"
ok "板上目录 : $BOARD_DIR"

say "检查板子连接"
"$ADB_BIN" devices | sed 's/^/  /'
"$ADB_BIN" shell true >/dev/null 2>&1 || die "adb 连不上板子（USB 插了吗？驱动装了吗？）"
ok "adb shell 可用"

if [ "$CHECK_ONLY" = 1 ]; then
    exit 0
fi

# ---------------------------------------------------------------- 推送
say "建目录"
"$ADB_BIN" shell "mkdir -p $BOARD_DIR/modules" || die "建目录失败（板上 $BOARD_DIR 不可写？）"
ok "$BOARD_DIR/modules"

push() {   # $1=本地文件  $2=板上路径
    [ -f "$1" ] || { warn "跳过不存在的 $1"; return; }
    "$ADB_BIN" push "$(wpath "$1")" "$2" >/dev/null || die "推送失败: $1"
    ok "$(basename "$1")"
}

say "推程序与库"
push "$BIN" "$BOARD_DIR/"
for f in "$PREFIX"/lib/libbaresip.so*; do push "$f" "$BOARD_DIR/"; done
for f in "$PREFIX"/lib/libre.so*;      do push "$f" "$BOARD_DIR/"; done
for f in "$PREFIX"/lib/baresip/modules/*.so; do push "$f" "$BOARD_DIR/modules/"; done

# ---------------------------------------------------------------- 补系统库
# 板子的 rootfs 是只读 squashfs，Tina 默认不带 libstdc++.so.6 / libgcc_s.so.1，
# libasound / libssl 也未必有。这里按 ELF 的 NEEDED 一条条对：
#   板上 /lib、/usr/lib、BOARD_DIR 都没有的 → 从 SDK 里找一份推到 BOARD_DIR，
#   并继续追它自己的依赖（libstdc++.so.6 → libgcc_s.so.1 这种）。
# run.sh 已经把 BOARD_DIR 放进 LD_LIBRARY_PATH，推过去就能被找到。
cifsify() { case "$1" in /opt/*) printf '%s' "//192.168.1.21/share/${1#/opt/}";; *) printf '%s' "$1";; esac; }

find_readelf() {
    local c
    if [ -n "${READELF:-}" ]; then printf '%s' "$READELF"; return; fi
    if [ -n "${CC:-}" ]; then c="${CC%gcc}readelf"; [ -x "$c" ] && { printf '%s' "$c"; return; }; fi
    c=$(command -v riscv32-unknown-linux-musl-readelf 2>/dev/null)
    [ -n "$c" ] && { printf '%s' "$c"; return; }
    for c in "$SDK_ROOT"/out/*/*/openwrt/staging_dir/toolchain/bin/riscv32-unknown-linux-musl-readelf; do
        [ -x "$c" ] && { printf '%s' "$c"; return; }
    done
    printf ''
}

READELF=$(find_readelf)
LIB_SEARCH=""
for d in "$PREFIX/lib" "$MPP_STAGING/usr/lib" "$MPP_STAGING/usr/lib/eyesee-mpp" \
         "$MPP_STAGING/lib" "$SYSROOT_LIB"; do
    if [ -d "$d" ]; then
        LIB_SEARCH="$LIB_SEARCH $d"
    else
        d2=$(cifsify "$d")
        [ -d "$d2" ] && LIB_SEARCH="$LIB_SEARCH $d2"
    fi
done

say "补齐板上缺的系统库"
if [ -z "$READELF" ]; then
    warn "找不到 riscv32 readelf，跳过（可 READELF=/path/to/readelf 指定）"
else
    needed_of() { "$READELF" -d "$1" 2>/dev/null | sed -n 's/.*(NEEDED).*\[\(.*\)\]/\1/p'; }

    seen=" "; todo=""
    add() {
        local n
        for n in "$@"; do
            [ -z "$n" ] && continue
            case "$seen" in *" $n "*) ;; *) seen="$seen$n "; todo="$todo$n ";; esac
        done
    }
    # 种子: 主程序 + 我们自己编的那几个 so 的全部依赖
    for f in "$BIN" "$PREFIX"/lib/libbaresip.so* "$PREFIX"/lib/libre.so* \
             "$PREFIX"/lib/baresip/modules/*.so; do
        [ -f "$f" ] && add $(needed_of "$f")
    done

    n_added=0; missing=""
    while [ -n "${todo% }" ]; do
        n=${todo%% *}
        case "$todo" in *" "*) todo=${todo#* } ;; *) todo="" ;; esac
        case "$n" in libc.so|ld-musl*) continue ;; esac

        if "$ADB_BIN" shell "[ -e /lib/$n ] || [ -e /usr/lib/$n ] || [ -e $BOARD_DIR/$n ]" >/dev/null 2>&1; then
            continue
        fi

        src=""
        for d in $LIB_SEARCH; do [ -f "$d/$n" ] && { src="$d/$n"; break; }; done
        if [ -z "$src" ]; then missing="$missing $n"; continue; fi

        if "$ADB_BIN" push "$(wpath "$src")" "$BOARD_DIR/" >/dev/null 2>&1; then
            n_added=$((n_added + 1))
            ok "$n"
        else
            warn "推送 $n 失败"
            continue
        fi
        add $(needed_of "$src")
    done
    ok "补入 $n_added 个系统库"
    [ -n "$missing" ] && warn "板子和 SDK 里都找不到:$missing（运行时可能报 not found）"
fi

# ---------------------------------------------------------------- 板上启动脚本
say "生成 run.sh"
TMP=$(mktemp -d)
trap 'rm -rf "$TMP"' EXIT

cat > "$TMP/run.sh" <<EOF
#!/bin/sh
# 由 deploy_board.sh 生成；改参数请改本文件或传环境变量
export LD_LIBRARY_PATH=$BOARD_DIR:\$LD_LIBRARY_PATH

# --- webrtc_aec 模块参数：这三项是实测调出来的，别随手删 -------------------
# CX_AEC_CAP_MS 参考环形缓冲容量。默认 500ms。实测 2000ms 会把未播放的远端
#   数据堆积到 200ms 以上，超出 AEC3 的延迟搜索窗口 -> 20 秒内就出回声；
#   500ms 时参考与播放保持同步，60 秒通话全程 att 14~22dB、零重对齐。
# CX_AEC_STAT   每秒打一行统计（ref/in/out 电平 + erle/dly）。
# CX_AEC_DUMP   成对录音，(render,capture) 交错 S16LE 8kHz，诊断用，平时可注掉。
export CX_AEC_CAP_MS=500
export CX_AEC_STAT=1
#export CX_AEC_DUMP=/mnt/UDISK/aecdump.pcm
#export CX_AEC_DUMP_MS=60000

# --- 校时：板子 RTC 没有电池，开机会停在 1970-01-01 ------------------------
# 心跳报文里的 ts/time 取的是系统时间，不校时的话手机收到的永远是 1970。
# 改为后台 ntpsync.sh：联网后自动校时（ntp.aliyun.com 的 IP 203.107.6.88，
# 板子无 DNS 不能写域名），未联网每 30s 重试，成功后每小时复查。
# netup.sh 也会拉起它，脚本内有 PID 保护，重复调用不会起两份。
if [ -f /mnt/UDISK/ntpsync.sh ]; then
    sh /mnt/UDISK/ntpsync.sh >/dev/null 2>&1 </dev/null &
fi

# --- 时区：校时只管 UTC，本地时间还得靠 TZ ---------------------------------
# 板上没有 /etc/localtime，不设 TZ 的话 localtime_r() 按 UTC 走，心跳里的
# time 会比北京时间少 8 小时（ts 时间戳本身是对的）。POSIX 写法的符号是
# 反的：CST-8 = UTC+8。换地区改这一行即可。
export TZ=CST-8

cd $BOARD_DIR || exit 1

# --- 模拟增益：这两项是 AEC 能不能工作的前提，别随手调大 -------------------
# 控件真实刻度（amixer -c 0 cget numid=10/11 能查到，别按 0~100 猜）：
#   min=0, max=255, step=0.5dB, 最小值 -64dB  =>  硬件值 = (dB + 64) * 2
#   即 0dB = 128，+16dB = 160，255 = +63.5dB(硬件会钳)。
# numid=11 ADC1 Volume：麦克风数字音量。出厂 160(+16dB) 时回声把 ADC 打满，
#   实测 63% 采样点在满量程（方波），AEC3 的线性滤波器对削顶无能为力。
#   123(-2.5dB) 实测零削顶，别动。
# numid=10 DACL Volume：喇叭音量。120 = -4dB（现场反馈偏小）；
#   128 = 0dB，比原来高 4dB，主观响度明显上一档，喇叭声在麦克风端约 -22dBFS
#   仍不削顶，AEC 还能压 15dB 以上。
#   再往上 2 步 = +1dB；超过 140(+6dB) 开始削顶、回声会明显变差。
# 通话中要临时调：程序里 +/- 命令（每次 2% ≈ 2.5dB），或 v <pct> 直接设。
SPK_VOL=\${SPK_VOL:-128}     # 硬件值 0~255（128 = 0dB）
SPK_PCT=\$(( (SPK_VOL * 100 + 127) / 255 ))   # 128 -> 50%
amixer -c 0 cset numid=19 on  2>/dev/null   # SPK
amixer -c 0 cset numid=18 on  2>/dev/null   # LINEOUTL
amixer -c 0 cset numid=16 on  2>/dev/null   # MIC1
amixer -c 0 cset numid=17 off 2>/dev/null   # MIC2
amixer -c 0 cset numid=9  40  2>/dev/null   # DAC
amixer -c 0 cset numid=13 7   2>/dev/null   # LINEOUT
amixer -c 0 cset numid=10 \$SPK_VOL 2>/dev/null   # DACL  <- 喇叭音量
amixer -c 0 cset numid=11 123 2>/dev/null   # ADC1  <- 麦克风音量

# --- stdin：别让程序跟串口 shell 抢字符 -------------------------------------
# run.sh 是 `./run.sh &` 后台跑的，程序的 stdin 还是那块 tty —— 于是 shell 和
# 程序两个进程同时 read() 同一个终端，谁抢到算谁的：现场表现就是"串口里敲
# amixer，一半字符不见了，命令报 not found"。
# 默认把 stdin 接到 /dev/null：程序读到 EOF 后进无人值守模式（不再读 stdin）。
# 要在串口里用 a/h/v/+/- 这些交互命令调试，就 CX_STDIN=/dev/tty ./run.sh

# --- 板端按键主动呼叫 -------------------------------------------------------
# 两个入口，效果完全相同：
#   同进程：按键线程里直接 cx_sip_toggle_call()
#   异进程：kill -USR1 \$(pidof cx_sip_test)   （GPIO 脚本 / 按键守护最省事）
# 三态：空闲=拨 DIAL_URI，来电=接听，通话中=挂断。
# DIAL_URI 形如 sip:1004@203.0.113.10:6050；留空 = 按键只做接听/挂断，不主动呼出。
DIAL_URI=\${DIAL_URI:-}
if [ -n "\$DIAL_URI" ]; then
    set -- -P "\$DIAL_URI" "\$@"
fi

# --- 心跳 -------------------------------------------------------------------
# 每 HB_SEC 秒给对端发一条 JSON 状态报文。
# 目标默认取 DIAL_URI，要发给别人就设 HB_URI。
#   HB_SEC=30 ./run.sh
# 注意正文是 JSON，但 Content-Type 仍是 text/plain —— Asterisk 对
# application/json 的 MESSAGE 直接回 415，实测过的，别改。
HB_SEC=\${HB_SEC:-0}
if [ "\$HB_SEC" -gt 0 ] 2>/dev/null; then
    set -- -H "\$HB_SEC" "\$@"
fi
# 心跳目标：优先 CX_HB_URI，没设就用 DIAL_URI（-P），所以一般不用管这个
HB_URI=\${HB_URI:-}
if [ -n "\$HB_URI" ]; then
    export CX_HB_URI="\$HB_URI"
fi

# --- 上线通知 ---------------------------------------------------------------
# 注册成功立刻给 DIAL_URI 发一条，用来区分"重启了"和"卡死了"。
# 板端没有键盘，这条也是验证发送方向最省事的手段。改文案：BOOT_MSG="xxx" ./run.sh
# 注意它会占一次带外的通知，排查收不到消息时先确认这条到了没有。

exec ./cx_sip_test \\
    -s \${BOARD_IP:-$BOARD_IP}:5060 \\
    -u \${SIP_USER:-board} -p \${SIP_PASS:-secret} \\
    -v -S -A \\
    -V \$SPK_PCT \\
    -g \${VIDEO_W:-1280}x\${VIDEO_H:-720} -f \${VIDEO_FPS:-15} -b \${VIDEO_KBPS:-1200} \\
    -X mpp -Y \${MPP_DEV:-4,1920x1080,60,1200} \\
    -D "" \\
    -d \${AUDIO_DEV:-hw:0,0} -o \${AUDIO_DEV:-hw:0,0} \\
    -T "\${BOOT_MSG:-设备已上线}" \\
    -m $BOARD_DIR/modules "\$@" < "\${CX_STDIN:-/dev/null}"
EOF

push "$TMP/run.sh" "$BOARD_DIR/run.sh" || die "推 run.sh 失败"
"$ADB_BIN" shell "chmod +x $BOARD_DIR/run.sh $BOARD_DIR/cx_sip_test" || true
ok "run.sh"

# netup.sh / ntpsync.sh 顺手推一份到 UDISK 根
# ntpsync.sh 现在放在 demo/ntp/，跟 SIP 工程解耦，两个工程共用。
if [ -f "$ROOT/scripts/netup.sh" ]; then
    push "$ROOT/scripts/netup.sh" "/mnt/UDISK/netup.sh" \
        && ok "netup.sh" || warn "netup.sh 推送失败（不影响主流程）"
fi
if [ -f "$ROOT/../ntp/ntpsync.sh" ]; then
    push "$ROOT/../ntp/ntpsync.sh" "/mnt/UDISK/ntpsync.sh" \
        && ok "ntpsync.sh" || warn "ntpsync.sh 推送失败（不影响主流程）"
fi

# ---------------------------------------------------------------- 收尾
say "板上的文件"
"$ADB_BIN" shell "ls -l $BOARD_DIR $BOARD_DIR/modules | head -20" | sed 's/^/  /'

cat <<EOF

下一步（在板子上跑，两条命令）:

  adb shell
  # 进板子后：
  sh /mnt/UDISK/netup.sh          # 拉网卡拿 IP（每次开机一次）
  $BOARD_DIR/run.sh               # 起 SIP，手机拨 sip:board@$BOARD_IP:5060（点视频键）

想临时改参数（不用重新推）:
  BOARD_IP=192.168.1.71 SIP_USER=board $BOARD_DIR/run.sh
  VIDEO_W=1280 VIDEO_H=720 VIDEO_FPS=20 $BOARD_DIR/run.sh

EOF
