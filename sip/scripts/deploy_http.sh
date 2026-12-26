#!/usr/bin/env bash
# ============================================================================
#  不依赖 adb 的部署：PC 上起一个 http 服务，板子上用 busybox wget 拉文件
#
#  适用场景：没有 USB adb（线不对 / 板子 USB 是 host 模式 / PC 无 sudo 装不了
#  udev 规则，adb devices 一直空）。只要板子联网能 ping 通这台 PC 就行。
#
#  用法：
#      bash scripts/deploy_http.sh                 # 准备文件 + 起服务
#      bash scripts/deploy_http.sh --prepare       # 只准备文件，不起服务
#
#  然后在板子（串口或 telnet）上：
#      cd /mnt/UDISK
#      wget -q http://<PC_IP>:8000/pull.sh -O pull.sh && sh pull.sh
#      /mnt/UDISK/cxsip/run.sh
#
#  可选环境变量：
#      PC_IP        PC 的 IP（板子能访问到的那个），默认 192.168.1.21
#      PORT         http 端口，默认 8000
#      BOARD_IP     写进 run.sh 的 SIP 地址，默认 192.168.1.71
#      PREFIX       交叉编的 baresip 前缀，默认 third_party/prefix-rv32
#      MPP_STAGING  Tina staging_dir/target
#      SYSROOT_LIB  toolchain 的 sysroot/lib32/ilp32d（libstdc++ 在这）
# ============================================================================
set -u

ROOT=$(cd "$(dirname "$0")/.." && pwd)
PC_IP=${PC_IP:-192.168.1.21}
PORT=${PORT:-8000}
BOARD_IP=${BOARD_IP:-192.168.1.71}
BOARD_DIR=${BOARD_DIR:-/mnt/UDISK/cxsip}
PREFIX=${PREFIX:-$ROOT/third_party/prefix-rv32}
BIN=${BIN:-$ROOT/build/cx_sip_test}
OUT=${OUT:-$ROOT/build/deploy}

SDK_ROOT=${SDK_ROOT:-/opt/v881-sdk/tina-v861}
MPP_STAGING=${MPP_STAGING:-$SDK_ROOT/out/v861/bga_foxpi/openwrt/staging_dir/target}
SYSROOT_LIB=${SYSROOT_LIB:-$SDK_ROOT/prebuilt/rootfsbuilt/riscv/Xuantie-900-gcc-linux-6.6.36-musl32-x86_64-V3.3.0/sysroot/lib32/ilp32d}

PREPARE_ONLY=0
for a in "$@"; do
    case "$a" in
        --prepare) PREPARE_ONLY=1 ;;
        -h|--help) sed -n '2,28p' "$0"; exit 0 ;;
        *) echo "未知参数: $a"; exit 2 ;;
    esac
done

say()  { printf '\n\033[1;36m==> %s\033[0m\n' "$*"; }
ok()   { printf '  \033[32m✓\033[0m %s\n' "$*"; }
warn() { printf '  \033[33m!\033[0m %s\n' "$*"; }
die()  { printf '  \033[31m✗\033[0m %s\n' "$*"; exit 1; }

[ -f "$BIN" ] || die "没有 $BIN —— 先 make WITH_MPP=1 ..."
[ -d "$PREFIX/lib/baresip/modules" ] || die "没有 $PREFIX/lib/baresip/modules —— 先跑 build_board.sh"

# ---------------------------------------------------------------- 1. 准备目录
say "准备待推送目录 $OUT"
rm -rf "$OUT"
mkdir -p "$OUT/modules" || die "建 $OUT 失败"

cp -f "$BIN" "$OUT/" || die "拷 cx_sip_test 失败"
ok "cx_sip_test ($(du -h "$BIN" | cut -f1))"

for f in "$PREFIX"/lib/libbaresip.so* "$PREFIX"/lib/libre.so*; do
    [ -e "$f" ] && cp -fL "$f" "$OUT/"      # -L: 把符号链接解成实体，板上不靠链接关系
done
for f in "$PREFIX"/lib/baresip/modules/*.so; do
    [ -e "$f" ] && cp -fL "$f" "$OUT/modules/"
done
ok "baresip 运行时: $(ls "$OUT" | grep -c '^lib') 个库, $(ls "$OUT/modules" | wc -l) 个模块"

# ---------------------------------------------------------------- 2. 补系统库
# 板上 squashfs 只读，Tina rootfs 不带 libstdc++.so.6 / libgcc_s.so.1；
# libasound / libssl 也未必有。这几个直接从链接产物 NEEDED 里抄来的。
SYS_NEED="libssl.so.1.1 libcrypto.so.1.1 libasound.so.2 libstdc++.so.6 libgcc_s.so.1"
SEARCH="$MPP_STAGING/usr/lib $MPP_STAGING/usr/lib/eyesee-mpp $SYSROOT_LIB"
n_sys=0; miss=""
for n in $SYS_NEED; do
    src=""
    for d in $SEARCH; do [ -f "$d/$n" ] && { src="$d/$n"; break; }; done
    if [ -z "$src" ]; then miss="$miss $n"; continue; fi
    cp -fL "$src" "$OUT/" && { n_sys=$((n_sys + 1)); ok "$n  <- ${src%/*}"; }
done
ok "补入 $n_sys 个系统库"
[ -n "$miss" ] && warn "SDK 里没找到:$miss"

# ---------------------------------------------------------------- 3. 生成板上脚本
say "生成板上脚本"

FILES=$(cd "$OUT" && ls -1 | grep -v -E '^(pull|run)\.sh$')
MODS=$(cd "$OUT/modules" && ls -1)

cat > "$OUT/pull.sh" <<EOF
#!/bin/sh
# 由 deploy_http.sh 生成：板上执行，把文件从 PC 的 http 服务拉下来
BASE=http://$PC_IP:$PORT
D=$BOARD_DIR
mkdir -p \$D/modules || exit 1

fetch() {   # \$1 = 相对路径(可含 modules/)
    wget -q "\$BASE/\$1" -O "\$D/\$1" || { echo "  ! 失败 \$1"; return 1; }
    echo "  . \$1"
}

$(for f in $FILES; do echo "fetch $f"; done)
$(for f in $MODS; do echo "fetch modules/$f"; done)

chmod +x \$D/cx_sip_test \$D/run.sh 2>/dev/null
echo "完成: \$D"
EOF

cat > "$OUT/run.sh" <<EOF
#!/bin/sh
# 由 deploy_http.sh 生成；改参数请改本文件或传环境变量
export LD_LIBRARY_PATH=$BOARD_DIR:\$LD_LIBRARY_PATH
cd $BOARD_DIR || exit 1

exec ./cx_sip_test \\
    -s \${BOARD_IP:-$BOARD_IP}:5060 \\
    -u \${SIP_USER:-board} -p \${SIP_PASS:-secret} \\
    -v -S -A \\
    -g \${VIDEO_W:-1280}x\${VIDEO_H:-720} -f \${VIDEO_FPS:-15} -b \${VIDEO_KBPS:-1200} \\
    -X mpp -Y \${MPP_DEV:-4,1920x1080,60,1200} \\
    -D "" \\
    -d \${AUDIO_DEV:-hw:0,0} -o \${AUDIO_DEV:-hw:0,0} \\
    -m $BOARD_DIR/modules "\$@"
EOF

ok "pull.sh / run.sh"

cat <<EOF

板上执行（串口或 telnet 里）：

  cd /mnt/UDISK
  wget -q http://$PC_IP:$PORT/pull.sh -O pull.sh && sh pull.sh
  $BOARD_DIR/run.sh

EOF

if [ "$PREPARE_ONLY" = 1 ]; then
    say "只准备文件，未起服务"
    exit 0
fi

# ---------------------------------------------------------------- 4. 起服务
if ! command -v python3 >/dev/null 2>&1; then
    die "没有 python3。可以直接用任意静态服务: cd $OUT && python3 -m http.server $PORT"
fi

say "http 服务: http://$PC_IP:$PORT/  (Ctrl-C 结束)"
cd "$OUT" && exec python3 -m http.server "$PORT"
