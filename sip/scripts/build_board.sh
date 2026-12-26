#!/usr/bin/env bash
# ============================================================================
#  为板子交叉编译 baresip 栈 (riscv32 / musl / Tina v861 openwrt)
#
#  做的事:
#    1. 解 third_party/tarballs/{re,baresip}.tar.gz 到 third_party/src-rv32
#    2. 用 SDK 的 riscv32-unknown-linux-musl 工具链 + cmake 编 libre
#       (PC 上没装 cmake 也能跑: 脚本自动去 SDK 的 host 目录里找)
#    3. 再编 baresip, 只启用板子上真正需要的模块
#       (g711 / auconv / auresamp / alsa), 不编 avcodec/v4l2/x11
#    4. 装到 third_party/prefix-rv32
#
#  用法:
#      bash scripts/build_board.sh                  # 全流程
#      bash scripts/build_board.sh --check          # 只检查路径和工具链
#      bash scripts/build_board.sh --clean          # 删掉源码和产物重来
#
#  可用环境变量覆盖:
#      SDK=/opt/v881-sdk/tina-v861
#      BOARD_OUT=$SDK/out/v861/bga_foxpi/openwrt/staging_dir
#      PREFIX=$PWD/third_party/prefix-rv32
#      MODULES="g711;auconv;auresamp;alsa"
#      CMAKE=/某路径/cmake        # 手动指定 cmake, 默认自动探测
#      (re 必须链 OpenSSL: hmac 没有纯 C 后端, 见"SSL 依赖"一节)
#
#  说明:
#      - 板子是 riscv32 + musl, 和 PC 的 x86-64/glibc 完全不通用,
#        PC 编出来的 .so 一个都不能拷上去
#      - 不启用 avcodec: 板端视频是 MPP 硬编, baresip 只做 RTP 分片
#      - 不启用 v4l2/x11: 摄像头走 MPP, 没有屏幕
# ============================================================================
set -u

ROOT=$(cd "$(dirname "$0")/.." && pwd)
SDK=${SDK:-/opt/v881-sdk/tina-v861}
BOARD_OUT=${BOARD_OUT:-$SDK/out/v861/bga_foxpi/openwrt/staging_dir}
TOOLCHAIN=${TOOLCHAIN:-$BOARD_OUT/toolchain}
STAGING=${STAGING:-$BOARD_OUT/target}
PREFIX=${PREFIX:-$ROOT/third_party/prefix-rv32}
SRC=${SRC:-$ROOT/third_party/src-rv32}
TARBALLS=${TARBALLS:-$ROOT/third_party/tarballs}
JOBS=${JOBS:-$(nproc 2>/dev/null || echo 4)}
MODULES=${MODULES:-"g711;auconv;auresamp;alsa"}

CROSS=${CROSS:-riscv32-unknown-linux-musl-}
CC_BIN=$TOOLCHAIN/bin/${CROSS}gcc
CXX_BIN=$TOOLCHAIN/bin/${CROSS}g++

CHECK_ONLY=0
DO_CLEAN=0
for a in "$@"; do
    case "$a" in
        --check) CHECK_ONLY=1 ;;
        --clean) DO_CLEAN=1 ;;
        -h|--help) awk 'NR>3 && /^# ={20,}/{exit} NR>1' "$0"; exit 0 ;;
        *) echo "未知参数: $a"; exit 2 ;;
    esac
done

say()  { printf '\n\033[1;36m==> %s\033[0m\n' "$*"; }
ok()   { printf '  \033[32m✓\033[0m %s\n' "$*"; }
warn() { printf '  \033[33m!\033[0m %s\n' "$*"; }
die()  { printf '  \033[31m✗\033[0m %s\n' "$*"; exit 1; }

# ---------------------------------------------------------------- 检查
say "环境检查"

[ -d "$SDK" ]      || die "找不到 SDK: $SDK (用 SDK=... 指定)"
[ -d "$STAGING" ]  || die "找不到 staging: $STAGING (用 STAGING=... 指定)"
[ -x "$CC_BIN" ]   || die "找不到交叉编译器: $CC_BIN (先跑一次 SDK 的 lunch, 会生成 toolchain)"
[ -f "$STAGING/usr/lib/libasound.so" ] || die "staging 里没有 libasound.so, 没法编 alsa 模块"
[ -f "$STAGING/usr/include/alsa/asoundlib.h" ] || die "staging 里没有 alsa 头文件"

# --- cmake 不要求装在 PATH 里: PC 上没有 sudo, 直接用 SDK host 目录里的那份
#     查找顺序: 环境变量 CMAKE=... > SDK host bin > PATH
CMAKE_BIN=${CMAKE:-}
if [ -z "${CMAKE_BIN:-}" ]; then
    for c in \
        "$BOARD_OUT/host/bin/cmake" \
        "$SDK/staging_dir/host/bin/cmake" \
        "$SDK/out/host/bin/cmake" \
        "$SDK/out/v861/bga_foxpi/openwrt/staging_dir/host/bin/cmake" \
        "$HOME/.local/bin/cmake" ; do
        [ -x "$c" ] && { CMAKE_BIN=$c; break; }
    done
fi
if [ -z "${CMAKE_BIN:-}" ] && command -v cmake >/dev/null 2>&1; then
    CMAKE_BIN=$(command -v cmake)
fi
if [ -z "${CMAKE_BIN:-}" ]; then
    cat <<'EOT'
  ✗ 找不到 cmake, 三种解决办法 (都不用 sudo):

    (1) 用 SDK 自带的 host cmake —— 先看在哪:
        find /opt/v881_sdk -maxdepth 6 -name cmake -type f 2>/dev/null
        找到后: CMAKE=/那个路径/cmake bash scripts/build_board.sh

    (2) 用 pip 装到自己的家目录 (走清华源, 约 40MB):
        pip3 install --user -i https://pypi.tuna.tsinghua.edu.cn/simple cmake
        export PATH=$HOME/.local/bin:$PATH

    (3) 让有 sudo 权限的同事装: apt install -y cmake
EOT
    exit 1
fi

for t in make tar; do
    command -v "$t" >/dev/null 2>&1 || die "缺少 $t"
done
"$CMAKE_BIN" --version >/dev/null 2>&1 \
    || die "cmake 找到了但跑不起来: $CMAKE_BIN (可能缺它依赖的 .so, 换 pip 装的那份)"
command -v pkg-config >/dev/null 2>&1 || warn "没有 pkg-config, 模块探测可能不全 (不影响 g711/alsa)"

ok "SDK      : $SDK"
ok "工具链   : $CC_BIN"
ok "cmake    : $CMAKE_BIN ($("$CMAKE_BIN" --version 2>/dev/null | head -1))"
ok "staging  : $STAGING"
ok "安装到   : $PREFIX"
ok "模块     : $MODULES"

if [ "$CHECK_ONLY" = 1 ]; then
    "$CC_BIN" --version | head -2
    exit 0
fi

# ---------------------------------------------------------------- 清理
if [ "$DO_CLEAN" = 1 ]; then
    say "清理"
    rm -rf "$SRC" "$PREFIX"
    ok "已删除 $SRC 和 $PREFIX"
fi

# ---------------------------------------------------------------- 解包
say "准备源码"
mkdir -p "$SRC"

unpack() {   # $1=包名(必须和文件名一致) $2=目标目录名 $3=标志文件(相对 $2)
    local tb="$TARBALLS/$1.tar.gz"
    [ -f "$tb" ] || die "third_party/tarballs 里没有 $1.tar.gz"
    if [ -d "$SRC/$2" ]; then
        if [ -f "$SRC/$2/$3" ]; then
            ok "$2 已存在, 跳过解包"
            return
        fi
        # 目录在但内容不是这个包 —— 之前用通配符匹配过, 会误把 rem.tar.gz 当成 re
        warn "$2 里没有 $3, 内容不对, 重新解包"
        rm -rf "$SRC/$2"
    fi
    rm -rf "$SRC/.tmp_$2"
    mkdir -p "$SRC/.tmp_$2"
    tar xzf "$tb" -C "$SRC/.tmp_$2" || die "解包失败: $tb"
    local inner
    inner=$(find "$SRC/.tmp_$2" -maxdepth 1 -mindepth 1 -type d | head -1)
    [ -n "${inner:-}" ] || die "解包后没有目录: $tb"
    mv "$inner" "$SRC/$2"
    rm -rf "$SRC/.tmp_$2"
    ok "$2 <- $(basename "$tb")"
}

# 注意: re 4.x 已内置 rem (include/rem.h + rem_*.h), 不需要单独的 rem.tar.gz
unpack re      re      include/re.h
unpack baresip baresip include/baresip.h

# SDK 里的 host cmake 可能是老版本 (3.10 甚至 3.5), 新写法不一定认, 这里做降级
CM_VER=$("$CMAKE_BIN" --version 2>/dev/null | head -1 | awk '{print $3}')
ver_ge() { printf '%s\n%s\n' "$2" "$1" | sort -V -C 2>/dev/null; }   # $1 >= $2 ?

cm_build() {   # $1=build 目录  $2=日志
    local d=$1 log=$2
    if ver_ge "${CM_VER:-0}" 3.12; then
        "$CMAKE_BIN" --build "$d" -j "$JOBS" >"$log" 2>&1 && return 0
    else
        "$CMAKE_BIN" --build "$d"           >"$log" 2>&1 && return 0
    fi
    make -C "$d" -j "$JOBS" >>"$log" 2>&1
}

cm_install() {  # $1=build 目录   (--install 要 3.15+, 老版本走 make install)
    local d=$1
    "$CMAKE_BIN" --install "$d" >/dev/null 2>&1 && return 0
    make -C "$d" install >/dev/null 2>&1
}

# ---------------------------------------------------------------- SSL 依赖
# 不能关 OpenSSL: re 的 src/hmac/hmac_sha1.c 是无条件编译的, 里面只有
#   USE_OPENSSL / __APPLE__ / WIN32 / MBEDTLS_MD_C
# 四种后端, 没有纯 C 实现 —— 关了就直接 #error missing HMAC-SHA1 backend。
# 所以 libre.so 必然带 libssl.so.1.1 + libcrypto.so.1.1 的 NEEDED,
# 板子上也要有这两个 .so (Tina rootfs 一般自带; 没有就从 staging 拷)。
[ -e "$STAGING/usr/lib/libssl.so" ] || [ -e "$STAGING/usr/lib/libssl.so.1.1" ] \
    || die "staging 里没有 libssl (re 的 hmac 必须有 OpenSSL 后端)"

# ---------------------------------------------------------------- 交叉编译通用参数
export PKG_CONFIG_LIBDIR="$STAGING/usr/lib/pkgconfig:$STAGING/usr/share/pkgconfig"
export PKG_CONFIG_SYSROOT_DIR="$STAGING"
export PKG_CONFIG_PATH="$PREFIX/lib/pkgconfig"

CROSS_ARGS=(
    -DCMAKE_SYSTEM_NAME=Linux
    -DCMAKE_SYSTEM_PROCESSOR=riscv
    -DCMAKE_C_COMPILER="$CC_BIN"
    -DCMAKE_CXX_COMPILER="$CXX_BIN"
    -DCMAKE_FIND_ROOT_PATH="$STAGING;$PREFIX"
    -DCMAKE_FIND_ROOT_PATH_MODE_PROGRAM=NEVER
    -DCMAKE_FIND_ROOT_PATH_MODE_LIBRARY=ONLY
    -DCMAKE_FIND_ROOT_PATH_MODE_INCLUDE=ONLY
    -DCMAKE_INCLUDE_PATH="$STAGING/usr/include"
    -DCMAKE_LIBRARY_PATH="$STAGING/usr/lib"
    -DCMAKE_PREFIX_PATH="$STAGING/usr;$PREFIX"
    -DCMAKE_BUILD_TYPE=Release
    -DCMAKE_POSITION_INDEPENDENT_CODE=ON
    # 关键: libre.so 依赖 libssl.so.1.1 / libcrypto.so.1.1,
    # 链接 baresip 的 test/selftest 这类可执行文件时, ld 要顺着 libre.so 的
    # NEEDED 去找这些 .so。默认只搜 /lib /usr/lib, 所以必须显式 rpath-link,
    # 否则报一堆 "libre.so: undefined reference to EC_KEY_free@OPENSSL_1_1_0"。
    # rpath-link 只在链接期用, 不会写进 DT_RPATH, 不影响板上运行。
    "-DCMAKE_EXE_LINKER_FLAGS=-Wl,-rpath-link,$STAGING/usr/lib -Wl,-rpath-link,$STAGING/lib -Wl,-rpath-link,$PREFIX/lib"
    "-DCMAKE_SHARED_LINKER_FLAGS=-Wl,-rpath-link,$STAGING/usr/lib -Wl,-rpath-link,$STAGING/lib -Wl,-rpath-link,$PREFIX/lib"
    "-DCMAKE_MODULE_LINKER_FLAGS=-Wl,-rpath-link,$STAGING/usr/lib -Wl,-rpath-link,$STAGING/lib -Wl,-rpath-link,$PREFIX/lib"
)

# 编译参数一改 (比如这次关 OpenSSL), 旧的 CMakeCache 还记着老值,
# 不清掉会编出宏不一致的 .so, 这里用参数指纹判断
STAMP="$SRC/.cmake_args.stamp"
ARGS_HASH=$(printf '%s\n' "${CROSS_ARGS[@]}" | md5sum | cut -d' ' -f1)
if [ -f "$STAMP" ] && [ "$(cat "$STAMP" 2>/dev/null)" != "$ARGS_HASH" ]; then
    warn "cmake 参数变了, 清掉旧 build 目录重新配置"
    rm -rf "$SRC/re/build-rv32" "$SRC/baresip/build-rv32"
fi
printf '%s\n' "$ARGS_HASH" > "$STAMP"

# ---------------------------------------------------------------- libre
say "交叉编译 libre (re)"
mkdir -p "$SRC/re/build-rv32"
( cd "$SRC/re/build-rv32" && "$CMAKE_BIN" "$SRC/re" \
      "${CROSS_ARGS[@]}" \
      -DCMAKE_INSTALL_PREFIX="$PREFIX" ) \
      >"$SRC/.re_cmake.log" 2>&1 \
    || { printf '  最后 25 行:\n'; tail -25 "$SRC/.re_cmake.log" | sed 's/^/    /'; die "libre: cmake 配置失败"; }
cm_build "$SRC/re/build-rv32" "$SRC/.re_build.log" \
    || { printf '  最后 25 行:\n'; tail -25 "$SRC/.re_build.log" | sed 's/^/    /'; die "libre: 编译失败"; }
cm_install "$SRC/re/build-rv32" || die "libre: 安装失败"
ok "libre 装到 $PREFIX"

[ -f "$PREFIX/include/re/rem.h" ] || die "libre 里没有 rem.h —— re 版本太旧, 需要 4.x"

# ---------------------------------------------------------------- baresip
say "交叉编译 baresip"

# 必须把 libre.so 明确指过去: 不能用 libre.a, 否则 re 的全局状态会有两份
RE_LIB=""
for c in "$PREFIX"/lib/libre.so "$PREFIX"/lib/libre.so.*; do
    [ -e "$c" ] && { RE_LIB=$c; break; }
done
[ -n "${RE_LIB:-}" ] || die "没找到 $PREFIX/lib/libre.so"

mkdir -p "$SRC/baresip/build-rv32"
( cd "$SRC/baresip/build-rv32" && "$CMAKE_BIN" "$SRC/baresip" \
      "${CROSS_ARGS[@]}" \
      -DCMAKE_INSTALL_PREFIX="$PREFIX" \
      -DRE_INCLUDE_DIR="$PREFIX/include/re" \
      -DRE_LIBRARY="$RE_LIB" \
      -DMODULES="$MODULES" ) \
      >"$SRC/.baresip_cmake.log" 2>&1 \
    || { printf '  最后 25 行:\n'; tail -25 "$SRC/.baresip_cmake.log" | sed 's/^/    /'; die "baresip: cmake 配置失败"; }

MODS=$(grep -m1 '^MODULES_DETECTED=' "$SRC/.baresip_cmake.log" | cut -d= -f2-)
[ -n "${MODS:-}" ] && ok "实际编入模块: $MODS"

cm_build "$SRC/baresip/build-rv32" "$SRC/.baresip_build.log" \
    || { printf '  最后 25 行:\n'; tail -25 "$SRC/.baresip_build.log" | sed 's/^/    /'; die "baresip: 编译失败"; }
cm_install "$SRC/baresip/build-rv32" || die "baresip: 安装失败"
ok "baresip 装到 $PREFIX"

# ---------------------------------------------------------------- 验收
say "产物检查"

file "$PREFIX/lib/libbaresip.so" 2>/dev/null | sed 's/^/  /'
for m in g711 auconv auresamp alsa; do
    if [ -f "$PREFIX/lib/baresip/modules/$m.so" ]; then
        ok "模块 $m"
    else
        warn "模块 $m 没编出来 —— 板子上会缺对应能力"
    fi
done

cat <<EOF

下一步 (在 PC 上编本库):
  make clean
  make WITH_MPP=1 BARESIP_PREFIX=$PREFIX \\
       CC=$CC_BIN \\
       MPP_STAGING=$STAGING

打包上板 (板子侧路径按实际改):
  export LD_LIBRARY_PATH=/mnt/UDISK/cxsip:\$LD_LIBRARY_PATH
  adb push build/cx_sip_test /mnt/UDISK/cxsip/
  adb push $PREFIX/lib/libbaresip.so* $PREFIX/lib/libre.so* /mnt/UDISK/cxsip/
  adb push $PREFIX/lib/baresip/modules/*.so /mnt/UDISK/cxsip/modules/

跑:
  ./cx_sip_test -s 192.168.1.71:5060 -u board -p secret \\
      -v -S -A -g 1280x720 -f 15 -b 1200 -X mpp -Y 4,1920x1080,60,1200 -D "" \\
      -d hw:0,0 -o hw:0,0 -m /mnt/UDISK/cxsip/modules

详见 docs/04-板端出流.md
EOF
