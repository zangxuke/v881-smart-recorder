#!/usr/bin/env bash
# ============================================================================
#  板端交叉编译封装: 自动找到 riscv32-musl gcc, 一条命令出 build/cx_sip_test
#
#  用法 (在编译机上):
#      bash scripts/make_board.sh          # 全量重编 (先 make clean)
#      bash scripts/make_board.sh fast     # 增量编, 保留 build/
#
#  可选环境变量:
#      SDK_ROOT    Tina SDK 根, 默认 /opt/v881-sdk/tina-v861
#      PREFIX      baresip 交叉编前缀, 默认 third_party/prefix-rv32
#      MPP_STAGING staging_dir/target, 默认按 foxpi 路径自动找
#      CC          交叉 gcc, 给了就不自动探测
#
#  为什么要有这个脚本: 工具链路径在不同 SDK 版本里不一样 (以前文档里写的
#  ../staging-toolchain/ 早就没了), 每次翻文档找一个路径太费劲。
# ============================================================================
set -eu

ROOT=$(cd "$(dirname "$0")/.." && pwd)
SDK=${SDK_ROOT:-/opt/v881-sdk/tina-v861}
PREFIX=${PREFIX:-$ROOT/third_party/prefix-rv32}

# ---- staging: 先试 foxpi 的固定路径, 不行就扫 ----
STAGING=${MPP_STAGING:-$SDK/out/v861/bga_foxpi/openwrt/staging_dir/target}
if [ ! -d "$STAGING/usr/lib" ]; then
    STAGING=$(ls -d "$SDK"/out/*/*/openwrt/staging_dir/target 2>/dev/null | head -1 || true)
fi
if [ -z "${STAGING:-}" ] || [ ! -d "$STAGING/usr/lib" ]; then
    echo "找不到 staging_dir/target (SDK_ROOT=$SDK)" >&2
    echo "用 MPP_STAGING=/path/to/openwrt/staging_dir/target 指定" >&2
    exit 1
fi

# ---- 交叉 gcc: SDK 自带 toolchain 优先, 再退到 prebuilt ----
CC_BIN=${CC:-}
if [ -z "$CC_BIN" ]; then
    for c in "$SDK"/out/*/*/openwrt/staging_dir/toolchain/bin/riscv32-unknown-linux-musl-gcc \
             "$SDK"/prebuilt/rootfsbuilt/riscv/*/bin/riscv32-unknown-linux-musl-gcc; do
        if [ -x "$c" ]; then CC_BIN=$c; break; fi
    done
fi
if [ -z "$CC_BIN" ] || [ ! -x "$CC_BIN" ]; then
    echo "找不到 riscv32-unknown-linux-musl-gcc" >&2
    echo "用 CC=/path/to/riscv32-unknown-linux-musl-gcc 指定" >&2
    exit 1
fi

if [ ! -f "$PREFIX/lib/libbaresip.so" ]; then
    echo "没有 $PREFIX/lib/libbaresip.so —— 先跑 bash scripts/build_board.sh" >&2
    exit 1
fi

echo "CC      = $CC_BIN"
echo "PREFIX  = $PREFIX"
echo "STAGING = $STAGING"
echo

[ "${1:-}" = "fast" ] || make -C "$ROOT" clean

exec make -C "$ROOT" WITH_MPP=1 \
    CC="$CC_BIN" \
    BARESIP_PREFIX="$PREFIX" \
    MPP_STAGING="$STAGING"
