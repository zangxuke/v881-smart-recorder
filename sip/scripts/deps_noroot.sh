#!/usr/bin/env bash
# ============================================================================
#  无 root 权限时准备编译环境 —— 不写 /usr，不动系统包
#
#  解决两类缺失:
#    1. 二进制工具 cmake (编译 re/rem 必需) —— 解到 ~/opt, 加 PATH
#    2. dev 包 (alsa / avcodec / v4l2 ...)     —— .deb 解到 third_party/sysroot
#
#  原理:
#      apt-get download <pkg>      只下载, 不需要 root
#      dpkg -x pkg.deb sysroot/    只解包, 不安装
#      修 -dev 包里的断链           libfoo.so -> 系统真实存在的 libfoo.so.X
#      生成 third_party/env.sh      pkg-config 用 sysroot 找到头文件和库
#
#  用法:
#      bash scripts/deps_noroot.sh            # 补齐缺的
#      bash scripts/deps_noroot.sh --check    # 只报告, 不下载
#      bash scripts/deps_noroot.sh --clean    # 删掉 sysroot 重来
#      MIRROR="https://mirrors.aliyun.com https://mirrors.tuna.tsinghua.edu.cn" \
#          bash scripts/deps_noroot.sh        # 走国内镜像(apt 默认源慢时用)
#      CMAKE_VER=3.31.6 bash scripts/deps_noroot.sh
#
#  说明:
#      - 已经下载过的 .deb 会直接复用, 不会重复下载
#      - MIRROR 是"空格分隔的镜像前缀", 脚本把原生 URL 的主机名换掉再下,
#        路径保持不变(Ubuntu/Debian 的 pool 结构在镜像上是镜像的), 全失败则回退原地址
#
#  之后:
#      source third_party/env.sh
#      bash scripts/build_baresip.sh
# ============================================================================
set -u

ROOT=$(cd "$(dirname "$0")/.." && pwd)
DEB=$ROOT/third_party/deb
SYSROOT=$ROOT/third_party/sysroot
BINDIR=$ROOT/third_party/bin
ENVF=$ROOT/third_party/env.sh
OPTDIR=$HOME/opt
CMAKE_VER=${CMAKE_VER:-3.31.6}
MIRROR=${MIRROR:-}
MULTI=$(gcc -print-multiarch 2>/dev/null || true)
[ -n "${MULTI:-}" ] || MULTI=$(uname -m)-linux-gnu

CHECK_ONLY=0
DO_CLEAN=0
for a in "$@"; do
    case "$a" in
        --check) CHECK_ONLY=1 ;;
        --clean) DO_CLEAN=1 ;;
        -h|--help) sed -n '2,26p' "$0"; exit 0 ;;
        *) echo "未知参数: $a"; exit 2 ;;
    esac
done

say()  { printf '\n\033[1;36m==> %s\033[0m\n' "$*"; }
ok()   { printf '  \033[32m✓\033[0m %s\n' "$*"; }
warn() { printf '  \033[33m!\033[0m %s\n' "$*"; }
bad()  { printf '  \033[31m✗\033[0m %s\n' "$*"; }

# ---------------------------------------------------------------- deb 工具
okq()   { [ "${DL_QUIET:-0}" = "1" ] || ok   "$*"; }
badq()  { [ "${DL_QUIET:-0}" = "1" ] || bad  "$*"; }
warnq() { [ "${DL_QUIET:-0}" = "1" ] || warn "$*"; }

deb_ok() { [ -f "$1" ] && dpkg-deb --info "$1" >/dev/null 2>&1; }

# 目录里已有完整的同名 .deb 就复用, 避免重复下载(14MB 的 cmake 包尤其明显)
find_deb() {
    local f
    for f in "$DEB/${1}"_*.deb; do
        [ -e "$f" ] || continue
        if deb_ok "$f"; then printf '%s' "$f"; return 0; fi
    done
    return 1
}

# dl_deb <apt 包名>
#   有 MIRROR -> 用 apt-get --print-uris 拿到原生地址, 换热主机名走镜像; 全失败回退原地址
#   没 MIRROR -> apt-get download
#   变量全部 local: 这个函数会被 fix_cmake_runtime 在循环里反复调用
dl_deb() {
    local pkg=$1 f line url fn h u dir
    if f=$(find_deb "$pkg"); then
        okq "$pkg 已就绪 ($(basename "$f"), 不重下)"
        return 0
    fi
    rm -f "$DEB/${pkg}"_*.deb            # 清掉上次中断留下来的半截文件

    if [ -z "$MIRROR" ]; then
        if ( cd "$DEB" && apt-get download "$pkg" ) >/dev/null 2>&1; then
            okq "$pkg (apt 默认源)"
            return 0
        fi
        badq "$pkg apt 下载失败"
        return 1
    fi

    command -v curl >/dev/null 2>&1 || { bad "没有 curl, MIRROR 模式用不了"; return 1; }

    line=$(apt-get --print-uris download "$pkg" 2>/dev/null | head -1)
    url=$(printf '%s' "$line" | sed -n "s/^'\([^']*\)'.*/\1/p")
    fn=$(printf '%s' "$line" | sed -n "s/^'[^']*'[[:space:]]*\([^[:space:]]*\).*/\1/p")
    if [ -z "${url:-}" ]; then
        # 已经下过时 --print-uris 会给空, 再确认一次目录
        if f=$(find_deb "$pkg"); then okq "$pkg 已就绪 (不重下)"; return 0; fi
        badq "$pkg 解析不到下载地址 (包名不对 / 索引为空)"
        return 1
    fi
    [ -n "${fn:-}" ] || fn=$(basename "$url")

    for h in $MIRROR; do
        u=$(printf '%s' "$url" | sed -E "s#^https?://[^/]+#$h#")
        if curl -fsSL --connect-timeout 10 --max-time 600 -o "$DEB/$fn" "$u" 2>/dev/null \
           && deb_ok "$DEB/$fn"; then
            okq "$pkg <- ${h#https://}"
            return 0
        fi
        rm -f "$DEB/$fn"
    done
    if curl -fsSL --max-time 600 -o "$DEB/$fn" "$url" 2>/dev/null && deb_ok "$DEB/$fn"; then
        okq "$pkg <- 原地址(镜像都没有这个文件)"
        return 0
    fi
    badq "$pkg 所有源都失败"
    return 1
}

# ---------------------------------------------------------------- cmake 运行时
# apt 里的 cmake 是动态链接的, 只解 cmake + cmake-data 会缺
# libarchive / libcurl / libjsoncpp / librhash / libuv 这些 .so,
# 表现就是 "解出来了但跑不起来"。这里用 ldd 查出缺哪个 soname, 反推包名补上。
CMLIB() { printf '%s:%s:%s' "$SYSROOT/usr/lib/$MULTI" "$SYSROOT/usr/lib" "$SYSROOT/lib/$MULTI"; }

# cmake_runs <可执行路径>  -> 能跑则把版本写进 CMAKE_V
cmake_runs() {
    local bin=$1 v
    [ -x "$bin" ] || return 1
    v=$(LD_LIBRARY_PATH="$(CMLIB)${LD_LIBRARY_PATH:+:$LD_LIBRARY_PATH}" \
        "$bin" --version 2>/dev/null | head -1 | awk '{print $3}')
    [ -n "${v:-}" ] || return 1
    CMAKE_V=$v
    return 0
}

# soname -> 候选 apt 包名
#   libarchive.so.13  -> libarchive13 / libarchive13t64
#   libjsoncpp.so.25  -> libjsoncpp25 / libjsoncpp25t64
#   libuv.so.1        -> libuv1 / libuv1t64
soname_pkgs() {
    local so=$1 base ver
    base=${so%%.so*}
    ver=${so##*.so.}
    [ "$ver" = "$so" ] && ver=""
    printf '%s\n' "${base}${ver}" "${base}${ver}t64"
}

# 补齐 cmake 的运行时库, 最多 5 轮(依赖可能套两层: libcurl -> libnghttp2)
fix_cmake_runtime() {
    local bin=$1 round=0 miss so pkg f got
    while [ "$round" -lt 5 ]; do
        round=$((round + 1))
        miss=$(LD_LIBRARY_PATH="$(CMLIB)" ldd "$bin" 2>/dev/null | awk '/not found/ {print $1}' | sort -u)
        [ -z "$miss" ] && return 0
        got=0
        for so in $miss; do
            for pkg in $(soname_pkgs "$so"); do
                if DL_QUIET=1 dl_deb "$pkg"; then
                    f=$(find_deb "$pkg") && dpkg -x "$f" "$SYSROOT" 2>/dev/null
                    ok "补 $so <- $pkg"
                    got=$((got + 1))
                    break
                fi
            done
            [ "$got" -gt 0 ] || warn "补不上 $so (没有对应的 apt 包?)"
        done
        [ "$got" -gt 0 ] || return 1
    done
    return 1
}

# 每项格式: "pkg-config 名|apt 包名(可多个, 空格分隔)"
# 用数组而不是字符串, 否则 for 会按空白把包名拆成独立项
LIBS=(
    "alsa|libasound2-dev"
    "libavcodec|libavcodec-dev libavutil-dev libswscale-dev libswresample-dev"
    "libavutil|libavcodec-dev libavutil-dev libswscale-dev libswresample-dev"
    "libswscale|libavcodec-dev libavutil-dev libswscale-dev libswresample-dev"
    "libv4l2|libv4l-dev"
    # libv4lconvert.pc 依赖 libjpeg.pc, 少了它 libv4l2 整个模块判定为缺失
    "libjpeg|libjpeg-turbo8-dev libjpeg-dev"
    # baresip 的 avcodec 模块要 avcodec/avfilter/avformat/swscale/avdevice/avutil 六件套
    # 坑: libavfilter.pc 和 libavdevice.pc 的 Requires 里还挂着 libpostproc,
    #     少了 libpostproc.pc, pkg-config 会把这两个包整体判成 "不存在",
    #     avcodec 模块就被静默跳过 —— 所以三个包都顺带拉 libpostproc-dev
    "libavformat|libavformat-dev libpostproc-dev"
    "libavfilter|libavfilter-dev libpostproc-dev"
    "libavdevice|libavdevice-dev libpostproc-dev"
    "libpostproc|libpostproc-dev"
    "x11|libx11-dev"
    "openssl|libssl-dev"
)

# 没有 .pc / pkg-config 查不出来的包: "apt 包名|用哪个头文件判断有没有"
EXTRA_PKGS=(
    "libxext-dev|X11/extensions/XShm.h"    # baresip 的 x11 模块硬性要求 XShm
)

if [ "$DO_CLEAN" = "1" ]; then
    say "清理 $SYSROOT"
    rm -rf "$SYSROOT" "$DEB"
fi

mkdir -p "$DEB" "$SYSROOT" "$OPTDIR"

if [ -n "$MIRROR" ]; then
    say "下载源: 国内镜像优先"
    for h in $MIRROR; do printf '      %s\n' "$h"; done
else
    say "下载源: apt 默认配置 (慢的话加 MIRROR=... 重跑)"
fi

# pkg-config 搜索路径: 用 glob 覆盖所有 multiarch 目录, 不写死 $MULTI
# (个别包把 .pc 放到 usr/lib/pkgconfig 或 usr/lib/<triple>/pkgconfig 下)
pc_paths() {
    local d out=""
    for d in "$SYSROOT"/usr/lib/*/pkgconfig "$SYSROOT"/usr/lib/pkgconfig \
             "$SYSROOT"/usr/share/pkgconfig; do
        [ -d "$d" ] && out="${out:+$out:}$d"
    done
    printf '%s' "$out"
}
export PKG_CONFIG_PATH="$(pc_paths)${PKG_CONFIG_PATH:+:$PKG_CONFIG_PATH}"

# ---------------------------------------------------------------- 基础工具
say "基础工具"
for t in gcc make pkg-config git; do
    if command -v "$t" >/dev/null 2>&1; then
        ok "$t"
    else
        bad "$t 缺失 —— 编译器类工具没法解包使用, 必须找管理员装"
        exit 1
    fi
done

# ---------------------------------------------------------------- cmake
# re / rem 用 cmake 构建, 没有它 baresip 编不出来
say "cmake (re/rem 必需)"
CMAKE_BIN=""
if command -v cmake >/dev/null 2>&1; then
    CMAKE_BIN=$(command -v cmake)
    ok "系统已有: $($CMAKE_BIN --version | head -1)"
else
    # SDK 里可能自带, 先找一下, 省一次下载
    # 排除 third_party: 那里面的 cmake 要挂 sysroot 库才能跑, 不能直接用
    while IFS= read -r c; do
        [ -n "$c" ] || continue
        if [ -x "$c" ] && cmake_runs "$c"; then
            CMAKE_BIN=$c
            ok "找到现成的: $c (cmake $CMAKE_V)"
            break
        fi
    done <<EOF2
$(find "$HOME" -maxdepth 6 -type f -name cmake -not -path "*/third_party/*" 2>/dev/null | head -5)
EOF2
fi

if [ -z "$CMAKE_BIN" ]; then
    # ~/opt 里以前装过
    for c in $(ls -d "$OPTDIR"/cmake-*/bin/cmake 2>/dev/null | sort -V -r); do
        if cmake_runs "$c"; then
            CMAKE_BIN=$c
            ok "~/opt 里已有: $c (cmake $CMAKE_V)"
            break
        fi
    done
fi

if [ -z "$CMAKE_BIN" ]; then
    bad "系统里没有 cmake"
    if [ "$CHECK_ONLY" = "1" ]; then
        warn "只检查模式, 跳过安装"
    else
        # ① 首选: apt 源里的 cmake 二进制包, 解包就能用
        #    注意 Ubuntu 把它拆成 cmake(可执行) + cmake-data(Modules), 少一个都跑不起来
        #    已经下过的 .deb 直接复用, 不再重下 (14MB, 慢源上要命)
        say "方式 1: 用 apt 源里的 cmake 包 (已下载的直接解包)"
        if [ ! -x "$SYSROOT/usr/bin/cmake" ]; then
            dl_deb cmake      || true
            dl_deb cmake-data || true
        else
            ok "cmake 已解在 $SYSROOT/usr/bin, 跳过下载"
        fi
        DATAF=$(find_deb cmake-data) || DATAF=""
        DEBF=$(find_deb cmake)       || DEBF=""
        [ -n "$DATAF" ] && dpkg -x "$DATAF" "$SYSROOT" 2>/dev/null
        [ -n "$DEBF" ]  && dpkg -x "$DEBF"  "$SYSROOT" 2>/dev/null

        if [ -x "$SYSROOT/usr/bin/cmake" ]; then
            if cmake_runs "$SYSROOT/usr/bin/cmake"; then
                ok "cmake $CMAKE_V 直接可用"
            else
                say "cmake 缺运行时库, 自动补齐 (解包, 不安装)"
                if fix_cmake_runtime "$SYSROOT/usr/bin/cmake" && cmake_runs "$SYSROOT/usr/bin/cmake"; then
                    ok "补全后可用: cmake $CMAKE_V"
                else
                    bad "仍跑不起来, 缺的是:"
                    LD_LIBRARY_PATH="$(CMLIB)" ldd "$SYSROOT/usr/bin/cmake" 2>/dev/null \
                        | awk '/not found/ {print "      " $1}' | sort -u | head -8
                fi
            fi
        else
            warn "取不到 cmake 包 (包索引为空 / 下载失败), 换方式 2"
        fi

        # 用 wrapper 启动: 只在跑 cmake 时挂 sysroot 的库, 不污染整个 shell
        if [ -x "$SYSROOT/usr/bin/cmake" ] && cmake_runs "$SYSROOT/usr/bin/cmake"; then
            mkdir -p "$BINDIR"
            cat > "$BINDIR/cmake" <<WRAP
#!/bin/sh
# 由 scripts/deps_noroot.sh 生成: 给 cmake 挂上 sysroot 里的运行时库
LD_LIBRARY_PATH="$SYSROOT/usr/lib/$MULTI:$SYSROOT/usr/lib:$SYSROOT/lib/$MULTI\${LD_LIBRARY_PATH:+:\$LD_LIBRARY_PATH}"
export LD_LIBRARY_PATH
exec "$SYSROOT/usr/bin/cmake" "\$@"
WRAP
            chmod +x "$BINDIR/cmake"
            CMAKE_BIN=$BINDIR/cmake
        fi
    fi
fi

if [ -z "$CMAKE_BIN" ] && [ "$CHECK_ONLY" = "0" ]; then
    # ② pip 的 cmake wheel: 依赖是静态打包的, PyPI 国内镜像通常很快
    if command -v python3 >/dev/null 2>&1 && python3 -m pip --version >/dev/null 2>&1; then
        say "方式 2: pip 装 cmake (走 PyPI, 依赖自带)"
        if python3 -m pip install --quiet --upgrade --target "$OPTDIR/pip-cmake" cmake >/dev/null 2>&1; then
            for c in "$OPTDIR"/pip-cmake/bin/cmake "$OPTDIR"/pip-cmake/cmake/data/bin/cmake; do
                if cmake_runs "$c"; then
                    ok "cmake $CMAKE_V (pip)"
                    CMAKE_BIN=$c
                    break
                fi
            done
        fi
        [ -n "${CMAKE_BIN:-}" ] || warn "pip 装不上 (没网 / 索引不对), 换方式 3"
    else
        warn "没有可用的 pip, 跳过方式 2"
    fi
fi

if [ -z "$CMAKE_BIN" ] && [ "$CHECK_ONLY" = "0" ]; then
    # ③ 最后: 官方 tarball, 海外源很慢, 只给 60 秒
    URL="https://cmake.org/files/v${CMAKE_VER%.*}/cmake-${CMAKE_VER}-linux-x86_64.tar.gz"
    TGZ=$OPTDIR/cmake-${CMAKE_VER}.tar.gz
    say "方式 3: 下载 cmake ${CMAKE_VER} (海外源 38KB/s 左右, 只等 60 秒)"
    GOT=0
    if command -v curl >/dev/null 2>&1; then
        curl -fL --connect-timeout 10 --max-time 60 -o "$TGZ" "$URL" && GOT=1
    elif command -v wget >/dev/null 2>&1; then
        wget -q --timeout=60 -O "$TGZ" "$URL" && GOT=1
    fi
    if [ "$GOT" = "1" ] && [ -s "$TGZ" ]; then
        tar xzf "$TGZ" -C "$OPTDIR" && CMAKE_BIN=$OPTDIR/cmake-${CMAKE_VER}-linux-x86_64/bin/cmake
        ok "解到 $OPTDIR/cmake-${CMAKE_VER}-linux-x86_64"
    else
        rm -f "$TGZ"
        bad "下载失败/超时 (预期之内)"
        warn "备选 1: 让管理员 apt install cmake cmake-data"
        warn "备选 2: 从国内镜像手动下载 cmake-${CMAKE_VER}-linux-x86_64.tar.gz 解到 ~/opt"
        warn "备选 3: pip3 install --user cmake --break-system-packages"
    fi
fi

[ -n "${CMAKE_BIN:-}" ] && ok "cmake 就绪: $CMAKE_BIN"

# ---------------------------------------------------------------- dev 库
say "检查 dev 库 (pkg-config 视角)"
NEED=""
for e in "${LIBS[@]}"; do
    name=${e%%|*}
    pkgs=${e#*|}
    if pkg-config --exists "$name" 2>/dev/null; then
        ok "$name ($(pkg-config --modversion "$name" 2>/dev/null))"
    else
        bad "$name 缺失  <- $pkgs"
        for p in $pkgs; do
            case " $NEED " in *" $p "*) ;; *) NEED="$NEED $p" ;; esac
        done
    fi
done

# 没有 .pc 的包: 用头文件判断是否已有 (系统 或 sysroot 里都算)
for e in "${EXTRA_PKGS[@]}"; do
    pkg=${e%%|*}
    hdr=${e#*|}
    if [ -e "/usr/include/$hdr" ] || [ -e "$SYSROOT/usr/include/$hdr" ]; then
        ok "$pkg ($hdr 已存在)"
    else
        bad "$pkg 缺失  <- 需要 $hdr"
        case " $NEED " in *" $pkg "*) ;; *) NEED="$NEED $pkg" ;; esac
    fi
done

if [ -z "$NEED" ]; then
    say "dev 库齐全"
else
    warn "缺少:$NEED"
    if [ "$CHECK_ONLY" = "1" ]; then
        warn "只检查模式, 不下载"
    else
        # apt-get download 依赖包索引, 索引为空时什么也下不到
        if [ -z "$(ls /var/lib/apt/lists/*_Packages 2>/dev/null)" ]; then
            warn "apt 包索引是空的, 下载大概率失败 —— 需要管理员跑一次 sudo apt update"
        fi

        say "准备 .deb (不需要 root; 已有的跳过不重下)"
        FAIL=""
        for p in $NEED; do
            dl_deb "$p" || FAIL="$FAIL $p"
        done
        [ -z "$FAIL" ] || warn "下载失败:$FAIL"

        say "解包到 $SYSROOT"
        n=0
        for f in "$DEB"/*.deb; do
            [ -e "$f" ] || continue
            if dpkg -x "$f" "$SYSROOT" 2>/dev/null; then n=$((n + 1)); else bad "$(basename "$f") 解包失败"; fi
        done
        ok "解开 $n 个包"

        # -dev 包里的 libfoo.so 指向运行时包的 libfoo.so.X, 没解进来就是断链
        say "修补软链 (指向系统里真实的 .so.X)"
        fixed=0
        for d in "$SYSROOT"/usr/lib/"$MULTI" "$SYSROOT"/usr/lib "$SYSROOT"/lib/"$MULTI"; do
            [ -d "$d" ] || continue
            for f in "$d"/*.so; do
                [ -L "$f" ] || continue
                [ -e "$f" ] && continue
                t=$(readlink "$f")
                case "$t" in
                    /*) real=$t ;;
                    *)  real=/usr/lib/"$MULTI"/$t ;;
                esac
                if [ -e "$real" ]; then
                    ln -sf "$real" "$f"; fixed=$((fixed + 1))
                else
                    warn "断链且系统里也没有: $(basename "$f") -> $t (缺运行时包)"
                fi
            done
        done
        [ "$fixed" -gt 0 ] && ok "修好 $fixed 个软链" || ok "没有断链"

        # .pc 里的 prefix 写的是 /usr; 必须改成本地 sysroot 的绝对路径
        # 这样不用设 PKG_CONFIG_SYSROOT_DIR, 系统里已装的 x11/openssl 就不会被改坏
        say "重写 .pc 的 prefix -> $SYSROOT/usr"
        npc=0
        while IFS= read -r f; do
            sed -i "s|^prefix=/usr$|prefix=$SYSROOT/usr|; s|^prefix=/usr/local$|prefix=$SYSROOT/usr/local|" "$f"
            npc=$((npc + 1))
        done <<EOF3
$(find "$SYSROOT" -name '*.pc' 2>/dev/null)
EOF3
        ok "处理 $npc 个 .pc"
    fi
fi

# ---------------------------------------------------------------- 运行时库
# 链接时 -lfoo 会顺着软链找到 libfoo.so.X, 这个 .X 必须真的存在于系统里
say "运行时库 (链接时的真正目标)"
for p in libasound libavcodec libavutil libswscale libswresample \
         libavformat libavfilter libavdevice libpostproc libv4l2; do
    hit=$(ldconfig -p 2>/dev/null | awk -v n="$p" '$1 == n".so" || index($1, n".so.") == 1 {print $1; exit}')
    if [ -n "${hit:-}" ]; then ok "$hit"; else
        warn "$p.so.* 不存在 —— 缺运行时包, 链接会失败"
    fi
done

# ---------------------------------------------------------------- 只检查就到此为止
if [ "$CHECK_ONLY" = "1" ]; then
    say "只检查完成, 未下载、未生成任何文件"
    if [ -n "$NEED" ]; then
        warn "需要补的 apt 包:$NEED"
        warn "去掉 --check 再跑一次即可自动补齐"
    fi
    if [ -z "${CMAKE_BIN:-}" ]; then
        warn "cmake 也缺, 同样去掉 --check 会自动装到 ~/opt"
    fi
    exit 0
fi

# ---------------------------------------------------------------- env.sh
say "生成 $ENVF"
{
    echo "# 由 scripts/deps_noroot.sh 生成 —— 每个新终端都要 source 一次"
    echo "#   source third_party/env.sh"
    if [ -n "${CMAKE_BIN:-}" ]; then
        echo "export PATH=\"$(dirname "$CMAKE_BIN"):\$PATH\""
    fi
    echo "# sysroot 里的 .pc 已经改写成绝对路径, 所以不设 PKG_CONFIG_SYSROOT_DIR ——"
    echo "# 否则 pkg-config 会把系统的 x11/openssl 也重定向到 sysroot, 反而找不到头文件"
    echo "unset PKG_CONFIG_SYSROOT_DIR"
    echo "PKG_CONFIG_PATH="
    echo "for _d in \"$SYSROOT\"/usr/lib/*/pkgconfig \"$SYSROOT\"/usr/lib/pkgconfig \"$SYSROOT\"/usr/share/pkgconfig; do"
    echo "    [ -d \"\$_d\" ] && PKG_CONFIG_PATH=\"\${PKG_CONFIG_PATH:+\$PKG_CONFIG_PATH:}\$_d\""
    echo "done"
    echo "unset _d"
    echo "export PKG_CONFIG_PATH"
    echo "export CFLAGS=\"\${CFLAGS:-} -I$SYSROOT/usr/include\""
    echo "export LDFLAGS=\"\${LDFLAGS:-} -L$SYSROOT/usr/lib/$MULTI\""
} > "$ENVF"
ok "已生成"

# ---------------------------------------------------------------- 复验
say "复验 (带 sysroot)"
(
    FAILED=0
    for e in "${LIBS[@]}"; do
        name=${e%%|*}
        if pkg-config --exists "$name" 2>/dev/null; then
            ok "$name ($(pkg-config --modversion "$name" 2>/dev/null))"
        else
            bad "$name 仍缺"
            FAILED=$((FAILED + 1))
            # 让 pkg-config 自己说原因: 是找不到文件, 还是 Requires 里的依赖缺
            pkg-config --print-errors --exists "$name" 2>&1 | head -3 | sed 's/^/      /'
            found=$(find "$SYSROOT" -name "$name.pc" 2>/dev/null | head -1)
            [ -n "${found:-}" ] && warn "  .pc 在 $found"
        fi
    done
    if [ -n "${CMAKE_BIN:-}" ]; then
        ok "cmake $("$CMAKE_BIN" --version | head -1 | awk '{print $3}')"
    fi
    exit "$FAILED"
) || warn "有库没补上, 见上面 ✗ 的行"

cat <<EOF

接下来:

  source third_party/env.sh
  bash scripts/build_baresip.sh
  make BARESIP_PREFIX=\$PWD/third_party/prefix

注意:
  - env.sh 只对当前 shell 生效, 新终端要重新 source
  - CFLAGS/LDFLAGS 指向 sysroot, 别拿它去编别的项目
  - 若某模块报 "header not found", 说明它的 .pc 写死了绝对路径,
    把报错贴出来, 改成显式 -I/-L 即可
EOF
