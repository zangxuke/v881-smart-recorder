#!/usr/bin/env bash
# ============================================================================
#  交叉编译 webrtc-audio-processing 1.3 + 重建 baresip 的 webrtc_aec 模块
#
#  背景:
#      baresip 的 modules/webrtc_aec 通过 cmake 的 FindWEBRTC_AEC 自动探测,
#      只认 libwebrtc-audio-processing-1 (头文件在 webrtc-audio-processing-1/)。
#      本脚本: 编库 -> 装进 prefix-rv32 -> 重跑 baresip 的 cmake -> 产出
#              prefix-rv32/lib/baresip/modules/webrtc_aec.so
#
#  用法:
#      bash scripts/build_webrtc_aec.sh
#      bash scripts/build_webrtc_aec.sh --check          # 只检查环境和依赖
#      bash scripts/build_webrtc_aec.sh --only-baresip   # 库已编好, 只重跑 baresip
#                                                        # 的 cmake 重新找库、重编模块
#      (cmake 默认用 SDK host staging 里那份 3.30, 也可 CMAKE=... 覆盖)
#
#  三个必须知道的坑 (踩过才知道):
#      1. -Ddefault_library=shared 必须开。abseil 的 wrap 把库写成显式
#         static_library(), 设成 static 时 webrtc 的 .a 不会把 abseil 打进去,
#         最后链接缺一堆 absl::* 符号。设 shared 后 abseil 被静态内嵌进 .so,
#         板端只需部署一个 libwebrtc-audio-processing-1.so.3。
#      2. needs_exe_wrapper=true。meson 配置期会尝试运行测试程序,
#         riscv32 二进制在 x86 主机跑不了, 不设会报 Exec format error。
#      3. baresip 的 cmake 缓存里 WEBRTC_AEC_* 已经是 NOTFOUND,
#         重跑 configure 不会重新查找, 必须 -U 清掉缓存项。
# ============================================================================
set -u

ROOT=$(cd "$(dirname "$0")/.." && pwd)

TC=${TC:-/opt/v881-sdk/tina-v861/out/v861/bga_foxpi/openwrt/staging_dir/toolchain/bin}
CC=${CC:-$TC/riscv32-unknown-linux-musl-gcc}
CXX=${CXX:-$TC/riscv32-unknown-linux-musl-g++}
PREFIX=${PREFIX:-$ROOT/third_party/prefix-rv32}
SRC=${SRC:-$ROOT/third_party/src-rv32}
JOBS=${JOBS:-$(nproc 2>/dev/null || echo 4)}

WVER=1.3
WNAME=webrtc-audio-processing-${WVER}
WDIR=$SRC/$WNAME
# 1.3 官方只发 .tar.gz (没有 .tar.xz), 写错后缀会直接 404
WTAR=$SRC/$WNAME.tar.gz
WSHA=95552fc17faa0202133707bbb3727e8c2cf64d4266fe31bfdb2298d769c1db75
WURL=https://freedesktop.org/software/pulseaudio/webrtc-audio-processing/${WNAME}.tar.gz
# 国内直连 freedesktop 经常很慢, 备用镜像 (文件同名)
WURL_ALT=https://mirrors.ustc.edu.cn/gentoo/distfiles/${WNAME}.tar.gz
# 预放好的依赖包目录: 里面有 abseil-cpp-*.tar.gz 和 wrapdb 补丁时,
# 直接塞进 meson 的 packagecache, 编译机完全不用联网
SEED=${SEED:-$SRC/deps-cache}

CHECK_ONLY=0
ONLY_BARESIP=0
for a in "$@"; do
    case "$a" in
        --check) CHECK_ONLY=1 ;;
        # 库已经编好了, 只想重跑 baresip 的 cmake 找它: 跳过 455 个目标的 meson 编译
        --only-baresip) ONLY_BARESIP=1 ;;
        -h|--help) sed -n '2,27p' "$0"; exit 0 ;;
        *) echo "未知参数: $a"; exit 2 ;;
    esac
done

say()  { printf '\n\033[1;36m==> %s\033[0m\n' "$*"; }
ok()   { printf '  \033[32m+\033[0m %s\n' "$*"; }
warn() { printf '  \033[33m!\033[0m %s\n' "$*"; }
die()  { printf '  \033[31mX %s\033[0m\n' "$*"; exit 1; }

# ---------------------------------------------------------------- 工具链
say "检查交叉工具链"
[ -x "$CC" ]  || die "找不到 C 编译器: $CC"
[ -x "$CXX" ] || die "找不到 C++ 编译器: $CXX"
ok "CC  = $CC"
ok "CXX = $CXX"
"$CC" --version 2>/dev/null | head -1 | sed 's/^/     /'
[ -d "$PREFIX" ] || die "交叉 prefix 不存在: $PREFIX (先把 baresip 编出来)"
ok "PREFIX = $PREFIX"

# meson / ninja
#
# 这台机器的 Python 是 PEP 668 externally-managed (Debian 12 / Python 3.12),
# `pip3 install --user` 会被直接拒绝 (error: externally-managed-environment)。
# 不要跟它硬碰 (加 --break-system-packages 装到 ~/.local 也不干净),
# 正确做法是建一个只给本工程用的 venv。
# meson 固定 1.3.2: 1.3 起才正式支持 Python 3.12, 再老的版本在 3.12 上可能报错。
say "检查 meson / ninja"
MESON_VER=${MESON_VER:-1.3.2}
PIPIDX=${PIPIDX:-https://pypi.tuna.tsinghua.edu.cn/simple}
SDKHOST=${SDKHOST:-/opt/v881-sdk/tina-v861/out/v861/bga_foxpi/openwrt/staging_dir/host/bin}

have_tools() { command -v meson >/dev/null 2>&1 && command -v ninja >/dev/null 2>&1; }

# 1) SDK 的 host staging 里如果自带, 直接用, 不装任何东西
if ! have_tools && { [ -x "$SDKHOST/meson" ] || [ -x "$SDKHOST/ninja" ]; }; then
    export PATH=$SDKHOST:$PATH; hash -r
    ok "使用 SDK host 工具: $SDKHOST"
fi

# 2) 独立 venv, 不动系统 Python
if ! have_tools; then
    VENV=${VENV:-$ROOT/third_party/tools-venv}
    if [ ! -x "$VENV/bin/pip" ]; then
        warn "缺 meson/ninja, 建独立 venv: $VENV"
        python3 -m venv "$VENV" >/dev/null 2>&1 \
            || warn "python3 -m venv 不可用 (系统没装 python3-venv)"
    fi
    if [ -x "$VENV/bin/pip" ]; then
        warn "venv 内安装 meson==$MESON_VER + ninja"
        # 先走默认源(这台机器实测能通), 失败再换国内镜像。
        # 反过来的话镜像有时返回 HTML, pip 会报 "Cannot unpack ... simple.html"。
        "$VENV/bin/pip" install -q "meson==$MESON_VER" ninja \
            || "$VENV/bin/pip" install -q $PIPIDX "meson==$MESON_VER" ninja \
            || warn "venv 内安装失败, 见上面报错"
        export PATH=$VENV/bin:$PATH; hash -r
    fi
fi

# 3) 最后兜底: --break-system-packages + --user, 只写 ~/.local, 不覆盖系统包
if ! have_tools && command -v pip3 >/dev/null 2>&1; then
    warn "退回 ~/.local 安装 (--break-system-packages, 不覆盖系统包)"
    PIP_BREAK_SYSTEM_PACKAGES=1 pip3 install -q --user --break-system-packages \
        "meson==$MESON_VER" ninja \
        || PIP_BREAK_SYSTEM_PACKAGES=1 pip3 install -q --user --break-system-packages \
             $PIPIDX "meson==$MESON_VER" ninja \
        || warn "~/.local 安装也失败"
    export PATH=$HOME/.local/bin:$PATH; hash -r
fi

if ! have_tools; then
    warn "meson/ninja 仍未就绪。手动方案:"
    warn "  python3 -m venv ~/venv && ~/venv/bin/pip install meson ninja"
    warn "  export PATH=~/venv/bin:\$PATH   然后重跑本脚本"
    die "缺少构建工具 meson/ninja"
fi
ok "meson $(meson --version)  $(command -v meson)"
ok "ninja $(ninja --version)  $(command -v ninja)"

# cmake: 这台机器系统层面没装, 只有 SDK 的 host staging 里带了一份 (3.30),
# 上次编 baresip 用的就是它 (见 baresip/build-rv32/CMakeCache.txt 里的 CMAKE_COMMAND)。
# 一定要 **append** 到 PATH 末尾, 不能 prepend: SDK host/bin 里还有 python3/perl/
# pkg-config 一大堆东西, 放前面会把 meson 正在用的 python 甚至 ninja 换掉,
# 那会引出更难查的问题。
if [ -d "$SDKHOST" ]; then
    case ":$PATH:" in
        *":$SDKHOST:"*) ;;
        *) export PATH="$PATH:$SDKHOST"; hash -r ;;
    esac
fi
CMAKE=${CMAKE:-$(command -v cmake 2>/dev/null || echo "$SDKHOST/cmake")}
if [ ! -x "$CMAKE" ]; then
    die "找不到 cmake。
    系统没装, SDK host 里也没有: $SDKHOST/cmake
    临时办法: CMAKE=/path/to/cmake bash scripts/build_webrtc_aec.sh"
fi
ok "cmake $("$CMAKE" --version 2>/dev/null | head -1 | awk '{print $3}')  $CMAKE"

if [ "$CHECK_ONLY" = "1" ]; then
    say "只检查, 不编译"
    exit 0
fi

# ---------------------------------------------------------------- 源码
mkdir -p "$SRC"
say "准备 $WNAME 源码"
if [ -d "$WDIR" ]; then
    ok "源码已存在, 跳过下载"
else
    if [ ! -f "$WTAR" ]; then
        for u in "$WURL" "$WURL_ALT"; do
            ok "下载 $u"
            if curl -L -f --connect-timeout 15 --retry 2 -o "$WTAR" "$u"; then
                break
            fi
            warn "下载失败, 换下一个源"
            rm -f "$WTAR"
        done
    fi
    [ -f "$WTAR" ] || die "源码包下载失败, 请手动放到 $WTAR"
    GOT=$(sha256sum "$WTAR" | cut -d' ' -f1)
    if [ "$GOT" != "$WSHA" ]; then
        warn "sha256 不匹配"
        warn "  期望 $WSHA"
        warn "  实际 $GOT"
        die "版本不对, 别继续 (ABI/API 都会对不上)"
    fi
    ok "sha256 校验通过"
    tar xf "$WTAR" -C "$SRC" || die "解压失败"
    [ -d "$WDIR" ] || die "解压后没看到 $WDIR"
    ok "解压到 $WDIR"
fi

# ---------------------------------------------------------------- abseil
# webrtc 的 meson 构建依赖 abseil, 源码包里没有, 只有 subprojects/abseil-cpp.wrap。
# 提前按 wrap 里写的文件名把包装进 packagecache, 避免 meson 联网超时。
say "预取 abseil (按 wrap 里的文件名)"
WRAP=$WDIR/subprojects/abseil-cpp.wrap
if [ -f "$WRAP" ]; then
    PKGCACHE=$WDIR/subprojects/packagecache
    mkdir -p "$PKGCACHE"
    get_wrap_file() {   # $1=url  $2=filename
        local url="$1" fn="$2"
        [ -n "$url" ] && [ -n "$fn" ] || return 0
        [ -f "$PKGCACHE/$fn" ] && { ok "$fn 已在缓存"; return 0; }
        for u in "$url" "https://gh-proxy.com/$url" "https://ghfast.top/$url"; do
            ok "拉取 $fn"
            if curl -L -f --connect-timeout 15 --retry 1 -o "$PKGCACHE/$fn" "$u"; then
                ok "  -> $(du -h "$PKGCACHE/$fn" | cut -f1)"
                return 0
            fi
            rm -f "$PKGCACHE/$fn"
        done
        warn "拉不到 $fn (让 meson 自己试)"
    }
    SRC_URL=$(sed -n 's/^source_url[[:space:]]*=[[:space:]]*//p'   "$WRAP" | head -1)
    SRC_FN=$( sed -n 's/^source_filename[[:space:]]*=[[:space:]]*//p' "$WRAP" | head -1)
    PAT_URL=$(sed -n 's/^patch_url[[:space:]]*=[[:space:]]*//p'   "$WRAP" | head -1)
    PAT_FN=$( sed -n 's/^patch_filename[[:space:]]*=[[:space:]]*//p' "$WRAP" | head -1)
    ok "wrap 指定: ${SRC_FN:-?}  ${PAT_FN:-?}"

    # 先扫种子目录: 已经预放好的包直接复制, 不走网络
    if [ -d "$SEED" ]; then
        for f in "$SEED"/*.tar.gz "$SEED"/*.zip; do
            [ -f "$f" ] || continue
            cp -f "$f" "$PKGCACHE/" && ok "seed -> $(basename "$f")"
        done
    fi

    get_wrap_file "$SRC_URL"  "$SRC_FN"
    get_wrap_file "$PAT_URL"  "$PAT_FN"
else
    warn "没找到 $WRAP (新版可能不用 wrap), 交给 meson 自己处理"
fi

# ---------------------------------------------------------------- cross file
say "生成 meson 交叉编译配置"
SYSROOT=$("$CC" -print-sysroot 2>/dev/null || true)
CROSS=$SRC/rv32-meson-cross.txt
{
    echo '[binaries]'
    echo "c = '$CC'"
    echo "cpp = '$CXX'"
    echo "ar = '${CC%gcc}ar'"
    echo "strip = '${CC%gcc}strip'"
    echo "ranlib = '${CC%gcc}ranlib'"
    echo ''
    echo '[host_machine]'
    echo "system = 'linux'"
    echo "cpu_family = 'riscv32'"
    echo "cpu = 'riscv32'"
    echo "endian = 'little'"
    echo ''
    echo '[properties]'
    echo 'needs_exe_wrapper = true'
    if [ -n "${SYSROOT:-}" ] && [ -d "$SYSROOT" ]; then
        echo "sys_root = '$SYSROOT'"
    fi
    echo ''
    # 这套 Xuantie 的 musl 头文件里 off64_t 只在 _LARGEFILE64_SOURCE 下才存在
    # (sys/types.h:74 `#if defined(_LARGEFILE64_SOURCE)` -> `#define off64_t off_t`),
    # 而 glibc 的 g++ 会自动带上 _GNU_SOURCE, 所以 abseil 在 glibc 上编得过、
    # 在这里报 "'off64_t' has not been declared"(direct_mmap.h:75)。
    # 必须写在 [built-in options] 里: 命令行 -Dcpp_args 只作用于主工程,
    # 不会传给 abseil 这个 subproject。
    #
    # 第二组是给 GCC 14 的"断奶"补丁: 从 GCC 13 开始 libstdc++ 逐步去掉了
    # 头文件之间那些"顺带"的传递 include。webrtc 1.3 是 2022 年的代码, 大量
    # TU 依赖 <string>/<vector> 顺手带进 <cstdint> 才看得见 int64_t。在 14.3.0
    # 上就报 'int64_t' has not been declared (rtc_base/system/file_wrapper.h:86)。
    #
    # 一个文件一个文件补 #include 是纯纯的坑: 455 个目标, 每轮只能暴露一个,
    # 每轮还要你手动跑一次几分钟。这里直接用 -include 把基础标准头强制预置到
    # 每个 C++ TU 的最前面, 一次把"类型名没声明"这一类错误全堵掉。
    #
    # 只放轻量的 C 头, **不要**放 <memory>/<algorithm>/<utility> 这种重型模板头:
    # 上一版塞了 11 个, 结果 abseil 的 periodic_sampler.cc 直接把 cc1plus 编译
    # 到段错误 (internal compiler error: Segmentation fault)。给一个只 include
    # <atomic> 的 TU 强行塞进整棵模板树, 正好把这个编译器 bug 逼出来了。
    echo '[built-in options]'
    echo "c_args = ['-D_GNU_SOURCE', '-D_LARGEFILE64_SOURCE']"
    echo "cpp_args = ['-D_GNU_SOURCE', '-D_LARGEFILE64_SOURCE'," \
         "'-include', 'cstdint', '-include', 'cstddef', '-include', 'cstring'," \
         "'-include', 'cstdlib', '-include', 'cstdio',  '-include', 'cerrno'," \
         "'-include', 'climits', '-include', 'limits']"
} > "$CROSS"
ok "写入 $CROSS"
sed 's/^/     /' "$CROSS"
if [ -n "${SYSROOT:-}" ] && [ -d "$SYSROOT" ]; then
    ok "sysroot = $SYSROOT"
else
    warn "编译器没有独立 sysroot, 用工具链内置路径 (通常没问题)"
fi

# ---------------------------------------------------------------- build
# --only-baresip 时整段跳过 (bash 不看缩进, 这里不重新缩进 100 行, 免得引入低级错误)
if [ "$ONLY_BARESIP" = "1" ]; then
    say "跳过 webrtc-audio-processing 编译 (--only-baresip)"
    if [ ! -f "$PREFIX/lib/libwebrtc-audio-processing-1.so.3" ]; then
        die "库里还没有 libwebrtc-audio-processing-1.so.3, --only-baresip 用不了"
    fi
    ok "沿用已装好的 $PREFIX/lib/libwebrtc-audio-processing-1.so.3"
else
say "meson setup (default_library=shared 是必须的)"
cd "$WDIR" || die "进不去 $WDIR"
rm -rf build-rv32
meson setup build-rv32 \
    --cross-file "$CROSS" \
    --prefix="$PREFIX" \
    --buildtype=release \
    -Doptimization=2 \
    -Ddefault_library=shared \
    -Dneon=no \
    -Dcpp_std=c++17 \
    > .meson_setup.log 2>&1
if [ $? -ne 0 ]; then
    die "meson setup 失败, 最后 30 行 (完整见 $WDIR/.meson_setup.log):"$'\n'"$(tail -30 .meson_setup.log | sed 's/^/     /')"
fi
grep -E "absl_(base|.*)[[:space:]]*\.\.\.|Downloading|Timeout" .meson_setup.log | head -10 | sed 's/^/     /'
ok "配置完成"

# riscv32 补丁必须在 setup 之后: abseil 的源码是 meson 在 setup 阶段才解压出来的。
# 解压位置是**源码树**的 subprojects/ 下 (WDIR/subprojects/abseil-cpp-*/),
# 不是 build-rv32/subprojects/ —— 上一版只找 build 目录, 所以一直"没找到"。
say "给 abseil 打 riscv32 补丁 (mmap2 -> mmap)"
ABSLDM=$(find build-rv32/subprojects "$WDIR/subprojects" \
             -path '*absl/base/internal/direct_mmap.h' 2>/dev/null | head -1)
if [ -n "${ABSLDM:-}" ]; then
    python3 "$ROOT/scripts/patch_riscv_mmap.py" "$ABSLDM" \
        || die "riscv32 mmap 补丁失败 (见上面报错)"
    ok "补丁后的 riscv32 分支:"
    grep -n -A2 "ABSL_RV32_MMAP_FIX:" "$ABSLDM" | sed 's/^/     /'
else
    # abseil 的 low_level_alloc.cc 一定会编, 也就一定会 include direct_mmap.h。
    # 找不到 = 路径判断错了, 不能静默跳过: 万一 __NR_mmap2 被定义成 222,
    # 编译能过, 但运行期把"页数"当"字节偏移"传给 mmap, 映射到错误物理页,
    # 是最难查的那类内存踩踏。宁可在这里停住。
    die "没找到 direct_mmap.h, 不能跳过。手动确认:
     ls $WDIR/subprojects/abseil-cpp-*/absl/base/internal/direct_mmap.h"
fi

say "编译 (约 460 个目标, 几分钟)"

show_ninja_summary() {
    # 这类"缺 include"的错往往一个文件报十几条, 只看 tail 容易被重复信息淹没,
    # 看不清到底还差几种问题, 所以先去重给清单, 再列失败目标。
    echo "  错误摘要 (去重):"
    grep -o "error: .*" .ninja.log | sort -u | head -25 | sed 's/^/     /'
    echo "  失败的目标:"
    sed -n 's/^FAILED: \(.*\)$/     \1/p' .ninja.log | head -15
}

ninja_build() { ninja -C build-rv32 -j "${1:-$JOBS}" > .ninja.log 2>&1; }
is_ice()      { grep -q "internal compiler error" .ninja.log; }
ice_target()  { sed -n 's/^FAILED: \[code=[0-9]*\] *//p' .ninja.log | head -1 | sed 's/[[:space:]]*$//'; }

# 这套 Xuantie GCC 14.3.0 会自己崩:
#   absl/profiling/internal/periodic_sampler.cc:53: internal compiler error:
#   Segmentation fault
# 崩在 cc1plus 的 free() 里, 是编译器内部堆被踩坏 —— 跟我们的代码无关, 也没法靠
# 改 include 躲过去。下面按"代价从小到大"三级兜底, 只有 ICE 才继续往下走;
# 语法错/缺头错重试一百次也一样, 直接报错。
build_ok=0
if ninja_build; then
    build_ok=1
    ok "编译完成"
else
    show_ninja_summary
fi

# 第 1 招: 单独重编崩掉的那个目标。ICE 常和具体内存布局相关, 重来一次经常就过。
if [ $build_ok -eq 0 ] && is_ice; then
    T=$(ice_target)
    warn "编译器自己崩了 (ICE): ${T:-?} —— 单独重编一次"
    [ -n "${T:-}" ] && ninja -C build-rv32 -j1 "$T" >> .ninja.log 2>&1
    ninja_build && build_ok=1 && ok "编译完成 (ICE 单编重试后通过)"
fi

# 第 2 招: 要是崩的还是 abseil 那个没人用的 periodic_sampler.cc, 干脆别编它。
#         (全工程无人引用, 详见 scripts/patch_abseil_ice.py 的说明)
if [ $build_ok -eq 0 ] && is_ice; then
    ABSL_BUILD=$WDIR/subprojects/abseil-cpp-20230125.1/meson.build
    if [ -f "$ABSL_BUILD" ] && python3 "$ROOT/scripts/patch_abseil_ice.py" "$ABSL_BUILD" >> .ninja.log 2>&1; then
        warn "摘掉 abseil 里死代码 periodic_sampler.cc, 重编"
        ninja_build && build_ok=1 && ok "编译完成 (摘掉 periodic_sampler.cc 后)"
    fi
fi

# 第 3 招: 还崩就把优化降到 -O1 整轮重编。AEC 是 8kHz 单声道, -O1 与 -O2 这点
#         差别在板子上根本听不出来, 不值得为它卡住。
if [ $build_ok -eq 0 ] && is_ice; then
    show_ninja_summary
    warn "还是崩, 降优化到 -O1 整轮重编"
    meson configure build-rv32 -Doptimization=1 >> .meson_setup.log 2>&1
    ninja_build && build_ok=1 && ok "编译完成 (-O1)"
fi

if [ $build_ok -eq 0 ]; then
    show_ninja_summary
    die "编译失败, 最后 30 行 (完整见 $WDIR/.ninja.log):"$'\n'"$(tail -30 .ninja.log | sed 's/^/     /')"
fi

ninja -C build-rv32 install > .ninja_install.log 2>&1 || die "安装失败"
ok "安装到 $PREFIX"

# ---------------------------------------------------------------- 验证
say "验证产物"
WSO=$(ls "$PREFIX"/lib/libwebrtc-audio-processing-1.so.* 2>/dev/null | head -1)
[ -n "${WSO:-}" ] || die "没找到 libwebrtc-audio-processing-1.so.*"
ok "$WSO ($(du -h "$WSO" | cut -f1))"
echo "     NEEDED:" | tr -d '\n'; echo
readelf -d "$WSO" 2>/dev/null | grep NEEDED | sed 's/^/     /'
if readelf -d "$WSO" 2>/dev/null | grep -q 'libabsl_'; then
    warn "出现 libabsl_*.so —— default_library=shared 没生效, 板端会缺库"
else
    ok "没有 libabsl_ 外部依赖 (abseil 已静态内嵌)"
fi
readelf -h "$WSO" 2>/dev/null | grep -E "Machine|Class" | sed 's/^/     /'

# riscv32 只有 32 位的 LR/SC, 对 8 字节原子量 (int64 + atomic) 编译器会生成
# __atomic_*_8 调用, 那是 libatomic 提供的。共享库默认允许未定义符号, 所以
# 链接期不会报错, 而是等到板端 dlopen 时才炸 (或更糟: 运行到那条指令才炸)。
# 这里必须提前查出来。
UND_ATOMIC=$(readelf -sW "$WSO" 2>/dev/null \
             | awk '$7=="UND" && $8 ~ /^__atomic_|^__sync_/ {print $8}' | sort -u)
if [ -n "${UND_ATOMIC:-}" ]; then
    warn "有未解析的 64 位原子操作符号 (板端会报 undefined symbol):"
    echo "$UND_ATOMIC" | sed 's/^/       /'
    warn "修法: 在 cross file 里加 cpp_link_args = ['-latomic'] 并让板端带上 libatomic.so.1"
else
    ok "没有未解析的原子操作符号"
fi

fi   # <-- ONLY_BARESIP 分支结束

# ---------------------------------------------------------------- 修头文件
# 两步都是为了让 baresip 的 webrtc_aec 模块能直接 include 这套库, 不改它的 cmake。
say "修 webrtc 公共头 (GCC 13+ 传递 include 断供)"

# 1) audio_processing.h 这条链上用了定长整型却不 include <cstdint> 的公共头。
#    它们在 GCC 14.3.0 上会直接报 'int64_t' has not been declared —— 而且这不是
#    内部文件, 是装给下游用的, 所以必须改头文件本身, 不能靠某个工程加 -include。
#    源码树和 prefix 两处都改: 前者让下次 install 能带走, 后者让本次不用重编库。
WEBRTC_PUBLIC_HDRS="modules/audio_processing/include/audio_processing.h
api/array_view.h
rtc_base/checks.h
rtc_base/system/file_wrapper.h"
for root in "$WDIR/webrtc" "$PREFIX/include/webrtc-audio-processing-1"; do
    [ -d "$root" ] || continue
    FILES=""
    while IFS= read -r h; do
        [ -n "$h" ] && [ -f "$root/$h" ] && FILES="$FILES $root/$h"
    done <<EOF
$WEBRTC_PUBLIC_HDRS
EOF
    # shellcheck disable=SC2086
    [ -n "$FILES" ] && python3 "$ROOT/scripts/patch_webrtc_stdint.py" $FILES
done

# 2) abseil 的头装在 include/absl (和发行版里的 /usr/include/absl 同一个位置),
#    但 audio_processing.h 里写的是 #include "absl/types/optional.h"。
#    在发行版上 /usr/include 本来就在编译器的默认搜索路径里, 换成交叉 prefix 就不是了;
#    模块只拿到 -I$PREFIX/include/webrtc-audio-processing-1, 于是找不到 absl/。
#    要么给 cmake 全局加 -isystem $PREFIX/include (会让 baresip 全部重编一次),
#    要么在这里补一个软链 —— 一秒完成, 不动任何编译参数。
ABSL_LINK=$PREFIX/include/webrtc-audio-processing-1/absl
if [ -d "$PREFIX/include/absl" ] && [ ! -e "$ABSL_LINK" ]; then
    ln -s ../absl "$ABSL_LINK" && ok "软链: include/webrtc-audio-processing-1/absl -> ../absl"
fi

# ---------------------------------------------------------------- aec 诊断
# baresip 自带的 webrtc_aec 模块只把 AEC 挂上去, 不报任何内部指标, 出问题时
# 除了 "ProcessStream error" 以外什么都看不到。scripts/aec_patch/ 里是加了
# 诊断的版本: 每秒打一行 AEC3 内部数据 (ERLE / 估计延迟 / 残留回声概率 /
# 自适应滤波器发散比例), 并且把写死的 20ms 声卡延迟改成环境变量 CX_AEC_DELAY。
# 原始文件保留为 *.orig, 只在第一次覆盖时备份。
AECDIAG=$ROOT/scripts/aec_patch
AECMOD=$SRC/baresip/modules/webrtc_aec
if [ -d "$AECDIAG" ] && [ -d "$AECMOD" ]; then
    say "应用 webrtc_aec 诊断补丁 (AEC3 内部指标 / 延迟可配)"
    for f in aec.h aec.cpp encode.cpp decode.cpp; do
        [ -f "$AECDIAG/$f" ] || continue
        [ -f "$AECMOD/$f.orig" ] || cp -p "$AECMOD/$f" "$AECMOD/$f.orig"
        cp -f "$AECDIAG/$f" "$AECMOD/$f" && ok "$f"
    done
fi

# ---------------------------------------------------------------- baresip
say "让 baresip 的 cmake 找到它并重建模块"
BDIR=$SRC/baresip/build-rv32
[ -d "$BDIR" ] || die "没找到 baresip 的构建目录: $BDIR"
# 关键: 缓存里 WEBRTC_AEC_* 已经是 NOTFOUND, 必须 -U 清掉才会重新查找
# 另一个坑: 这份 baresip 的 MODULES 缓存被人为裁成了 g711;auconv;auresamp;alsa,
#           而 modules.cmake 只对 MODULES 里的模块做 add_subdirectory。
#           不把 webrtc_aec 加进列表, 即使 find_package 成功也根本不会编这个模块。
#           EXTRA_MODULES 会被 list(APPEND) 到 MODULES 上, 不影响原有列表。
"$CMAKE" -S "$SRC/baresip" -B "$BDIR" \
    -U 'WEBRTC_AEC_*' \
    -DWEBRTC_AEC_INCLUDE_DIRS="$PREFIX/include/webrtc-audio-processing-1" \
    -DWEBRTC_AEC_LIBRARY_DIRS="$PREFIX/lib" \
    -DEXTRA_MODULES=webrtc_aec \
    > "$SRC/.baresip_aec_cmake.log" 2>&1
if [ $? -ne 0 ]; then
    die "baresip cmake 重配置失败, 最后 20 行:"$'\n'"$(tail -20 "$SRC/.baresip_aec_cmake.log" | sed 's/^/     /')"
fi
MODS=$(grep -m1 '^MODULES_DETECTED=' "$SRC/.baresip_aec_cmake.log" | cut -d= -f2-)
[ -n "${MODS:-}" ] && ok "MODULES_DETECTED = $MODS"
grep -m1 "Found WEBRTC_AEC" "$SRC/.baresip_aec_cmake.log" | sed 's/^/     /'

"$CMAKE" --build "$BDIR" -j "$JOBS" > "$SRC/.baresip_aec_build.log" 2>&1 \
    || die "baresip 编译失败, 最后 30 行:"$'\n'"$(tail -30 "$SRC/.baresip_aec_build.log" | sed 's/^/     /')"
"$CMAKE" --install "$BDIR" > /dev/null 2>&1 || die "baresip 安装失败"

# ---------------------------------------------------------------- 结果
say "完成"
AECSO=$PREFIX/lib/baresip/modules/webrtc_aec.so
if [ -f "$AECSO" ]; then
    ok "webrtc_aec.so $(du -h "$AECSO" | cut -f1)"
    echo "     依赖:" ; readelf -d "$AECSO" 2>/dev/null | grep NEEDED | sed 's/^/     /'
    echo "     架构:" ; readelf -h "$AECSO" 2>/dev/null | grep Machine | sed 's/^/     /'
else
    die "没有产出 webrtc_aec.so, 检查 $SRC/.baresip_aec_cmake.log"
fi

# --only-baresip 时 WSO 没在上面赋值, 这里补一下 (set -u 下空着会直接报错)
: "${WSO:=$(ls "$PREFIX"/lib/libwebrtc-audio-processing-1.so.* 2>/dev/null | head -1)}"

echo
echo "下一步 (在板子上):"
echo "  1. 把这两个文件送到板端"
echo "       $AECSO                              -> /mnt/UDISK/cxsip/modules/"
echo "       $WSO  (连同 .so 软链)               -> /mnt/UDISK/cxsip/"
echo "  2. 重启 cx_sip_test, 日志里应出现:"
echo "       webrtc_aec: creating shared state: [8000 Hz, 1 channels, blocksize 80 samples]"
