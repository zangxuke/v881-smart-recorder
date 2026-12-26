#!/usr/bin/env bash
# ============================================================================
#  一键把 baresip 栈装到本地 prefix (不需要 root, 不污染系统目录)
#
#  做的事: 取 re / baresip 源码 (优先本地 third_party/tarballs/) -> cmake 编译
#          -> 装到 ./third_party/prefix
#
#  用法:
#      ./scripts/build_baresip.sh              # 默认装到 third_party/prefix
#      PREFIX=~/opt/baresip ./scripts/build_baresip.sh
#      ./scripts/build_baresip.sh --check      # 只检查依赖, 不编译
#      ./scripts/build_baresip.sh --clean      # 删掉源码和产物重来
#
#  装完:
#      make BARESIP_PREFIX=<PREFIX>
#
#  说明:
#      - re 4.x 起 librem 已并入 libre, 不再单独编译 rem
#      - 版本可用 RE_VER / BARESIP_VER 覆盖; 本地源码包优先 (内网无法访问 GitHub 时靠它)
#      - 模块依赖缺了就自动跳过, 最后汇总告诉你缺了什么
# ============================================================================
set -u

ROOT=$(cd "$(dirname "$0")/.." && pwd)
PREFIX=${PREFIX:-$ROOT/third_party/prefix}
SRC=$ROOT/third_party/src
TARBALLS=${TARBALLS:-$ROOT/third_party/tarballs}
# 没有 root 时 deps_noroot.sh 会把 dev 包解到这里, 交叉查找时要用
SYSROOT=${SYSROOT:-$ROOT/third_party/sysroot}
JOBS=${JOBS:-$(nproc 2>/dev/null || echo 4)}

RE_VER=${RE_VER:-}
REM_VER=${REM_VER:-}
BARESIP_VER=${BARESIP_VER:-}

# GitHub 前缀。
#   GH="<单个前缀>"        -> 只用它
#   GH_LIST="<多个, 空格>" -> 按顺序试, 第一个能拉下来的就用
# 默认: 直连 + 常见国内加速前缀 (路径格式与 github 一致, 直接拼 /baresip/re.git)
if [ -n "${GH:-}" ]; then
    GH_LIST=${GH_LIST:-$GH}
else
    GH_LIST=${GH_LIST:-"https://github.com
https://ghfast.top/https://github.com
https://gh-proxy.com/https://github.com
https://ghproxy.net/https://github.com
https://kkgithub.com
https://gitclone.com/github.com"}
fi

# git 走低速保护: 卡住超过 60 秒且速度 <1KB/s 就断开, 别让人干等
GIT="git -c http.lowSpeedLimit=1024 -c http.lowSpeedTime=60"
GH_FIRST=$(printf '%s\n' $GH_LIST | head -1)

CHECK_ONLY=0
DO_CLEAN=0

for a in "$@"; do
    case "$a" in
        --check) CHECK_ONLY=1 ;;
        --clean) DO_CLEAN=1 ;;
        -h|--help) sed -n '2,30p' "$0"; exit 0 ;;
        *) echo "未知参数: $a"; exit 2 ;;
    esac
done

say()  { printf '\n\033[1;36m==> %s\033[0m\n' "$*"; }
ok()   { printf '  \033[32m✓\033[0m %s\n' "$*"; }
warn() { printf '  \033[33m!\033[0m %s\n' "$*"; }
bad()  { printf '  \033[31m✗\033[0m %s\n' "$*"; }
die()  { printf '  \033[31m✗\033[0m %s\n' "$*"; exit 1; }

# ---------------------------------------------------------------- 工具链
say "检查构建工具"
for t in git cmake make cc pkg-config; do
    command -v "$t" >/dev/null 2>&1 && ok "$t" || die "缺少 $t (apt install build-essential cmake git pkg-config)"
done

# ---------------------------------------------------------------- 依赖库
say "检查依赖库 (缺的模块会被跳过)"
MISSING=""
have_pkg() { pkg-config --exists "$1" 2>/dev/null; }

if have_pkg alsa;            then ok "alsa     (音频, 必需)";  else die "缺 alsa: apt install libasound2-dev"; fi

# baresip 的 avcodec 模块要求 avcodec/avfilter/avformat/swscale/avdevice/avutil 六件套
FF_OK=1
for c in libavcodec libavformat libavfilter libavdevice libavutil libswscale; do
    have_pkg "$c" || { FF_OK=0; MISSING="$MISSING ${c}-dev"; }
done
if [ "$FF_OK" = "1" ]; then ok "ffmpeg   (avcodec+avformat+avfilter+avdevice+avutil+swscale)"; else
    warn "ffmpeg 组件不全 -> baresip 会跳过 avcodec 模块 (视频编解码不可用)"
fi

if have_pkg libv4l2;         then ok "libv4l2  (摄像头采集, 可选)";  else warn "没有 libv4l2 -> v4l2 模块跳过 (只影响本机摄像头采集)"; fi
if have_pkg x11 && { [ -e /usr/include/X11/extensions/XShm.h ] || [ -e "$SYSROOT/usr/include/X11/extensions/XShm.h" ]; }
then ok "x11+XShm (视频显示)"
else MISSING="$MISSING libxext-dev"; warn "缺 XShm -> baresip 会跳过 x11 模块 (看不到画面)"; fi
if have_pkg openssl;         then ok "openssl  (SIP TLS, 可选)"; else warn "没有 openssl, 只支持 UDP/TCP"; fi

if [ -n "$MISSING" ]; then
    warn "以下包缺失:$MISSING"
    warn "没有 root 时用: bash scripts/deps_noroot.sh   (解到 third_party/sysroot)"
fi

if [ "$CHECK_ONLY" = "1" ]; then
    say "只检查, 不编译"
    exit 0
fi

[ -z "$MISSING" ] || warn "继续编译; 缺的模块会被自动跳过 (v4l2 只影响 PC 摄像头采集, 不影响接收画面)"

# ---------------------------------------------------------------- 准备目录
if [ "$DO_CLEAN" = "1" ]; then
    say "清理 $SRC 和 $PREFIX"
    rm -rf "$SRC" "$PREFIX"
fi

mkdir -p "$SRC" "$PREFIX"

# 取最新 release tag, 让构建可复现
# 拿不到(网络慢/被墙)就返回空, 由 fetch 退化成"拉默认分支", 不再直接失败
latest_tag() {
    local url=$1 out
    out=$(timeout 20 $GIT ls-remote --tags --refs "$url" 2>/dev/null \
          | awk -F/ '{print $NF}' | grep -E '^v?[0-9]+\.[0-9]+' \
          | sort -V | tail -1)
    printf '%s' "${out:-}"
}

# 仓库是否真的拉下来了 —— git 被中间设备拦时会出现"空仓库但 clone 返回成功"
# 只认标志文件, 不要求 .git: 本地源码包解出来的目录没有 .git
valid_repo() {
    [ -d "$1" ] && [ -f "$1/$2" ]
}

# 优先用 third_party/tarballs/ 里的源码包 (GitHub 不通时的离线方案)
#   third_party/tarballs/re.tar.gz / baresip.tar.gz  (rem.tar.gz 不再需要)
#   包内可以有一层根目录 (re-main/ 之类), 自动剥掉
extract_tarball() {
    local name=$1 marker=$2 tb tmp inner
    for tb in "$TARBALLS/$name.tar.gz" "$TARBALLS/$name"-*.tar.gz; do
        [ -f "$tb" ] || continue
        tmp=$(mktemp -d)
        if ! tar xzf "$tb" -C "$tmp" 2>/dev/null; then
            warn "$(basename "$tb") 解压失败, 跳过"
            rm -rf "$tmp"; continue
        fi
        # 文件直接在根 或 包了一层目录(re-main/); 只认第一层, 不深挖
        if [ -f "$tmp/$marker" ]; then
            inner=$tmp
        else
            inner=$(ls -d "$tmp"/*/ 2>/dev/null | head -1)
            inner=${inner%/}
        fi
        if [ -n "${inner:-}" ] && [ -f "$inner/$marker" ]; then
            rm -rf "$SRC/$name"
            mv "$inner" "$SRC/$name"
            rm -rf "$tmp"
            ok "$name: 用本地包 $(basename "$tb")"
            return 0
        fi
        warn "$(basename "$tb") 里没有 $marker, 跳过"
        rm -rf "$tmp"
    done
    return 1
}

# 逐个镜像试 clone, 成功后校验仓库内容
clone_any() {
    local name=$1 path=$2 want=$3 marker=$4 dir base log
    dir=$SRC/$name
    log=$SRC/.clone_err_$name.log
    for base in $GH_LIST; do
        rm -rf "$dir"
        printf '  \033[2m→ %s\033[0m\n' "$base"
        if [ -n "$want" ]; then
            timeout 240 $GIT clone --depth 1 --branch "$want" "$base/$path" "$dir" >"$log" 2>&1
        else
            timeout 240 $GIT clone --depth 1 "$base/$path" "$dir" >"$log" 2>&1
        fi
        if valid_repo "$dir" "$marker"; then
            ok "$name <- ${base#https://}"
            return 0
        fi
    done
    rm -rf "$dir"
    bad "$name: 所有源都失败, 最后一次输出:"
    tail -4 "$log" 2>/dev/null | sed 's/^/      /'
    return 1
}

fetch() {
    local name=$1 path=$2 want=$3 marker dir cur
    dir=$SRC/$name
    # baresip 4.x 已全面改用 CMake, 顶层不再有 Makefile (mk/ 只剩 Doxyfile)
    # 三个仓库统一用 CMakeLists.txt 作为"源码是否完整"的标记
    marker=CMakeLists.txt

    if valid_repo "$dir" "$marker"; then
        if [ -n "$want" ]; then
            cur=$(git -C "$dir" describe --tags --always 2>/dev/null || echo "")
            if [ "$cur" != "$want" ]; then
                say "$name: 切到 $want"
                git -C "$dir" fetch --depth 1 origin "refs/tags/$want:refs/tags/$want" 2>/dev/null \
                    && git -C "$dir" checkout -q "$want" \
                    || warn "$name: 切 tag $want 失败, 保持当前版本"
            else
                ok "$name: 已是 $want"
            fi
        else
            ok "$name: 已就绪"
        fi
        return
    fi

    if [ -d "$dir" ]; then
        warn "$name: 目录在但不完整 (上次 clone 留下空仓库), 清掉重来"
        rm -rf "$dir"
    fi

    # ① 本地源码包优先: GitHub 不通的机器上这是唯一可靠的路
    if extract_tarball "$name" "$marker"; then
        [ -n "$want" ] && warn "$name: 用的是本地包, 忽略指定的 $want"
        return
    fi

    if [ -z "$want" ]; then
        want=$(latest_tag "$GH_FIRST/baresip/$name.git")
        [ -n "$want" ] || warn "$name: 查不到 tag, 改为拉默认分支 (不影响编译)"
    fi

    [ -n "$want" ] && say "$name: 拉取 $want" || say "$name: 拉取默认分支"
    clone_any "$name" "$path" "$want" "$marker" \
        || die "$name: clone 全部失败。两条出路:
        1) 把源码包放到 $TARBALLS/$name.tar.gz 后重跑 (离线方案)
        2) 指定可用源: GH=https://<镜像前缀> bash scripts/build_baresip.sh"
    ok "$name: $(git -C "$dir" rev-parse --short HEAD 2>/dev/null)"
}

# 注意: 从 re 4.x 起, librem 已经并进 libre (re/include/rem.h, 源码在 re 仓库里),
#       baresip 4.13 的 CMake 只 find_package(RE), 不再链接独立的 librem。
#       所以独立 rem 仓库不用拉了 —— 少一个 clone、少一个失败点。
fetch re      baresip/re.git      "$RE_VER"
fetch baresip baresip/baresip.git "$BARESIP_VER"

# ---------------------------------------------------------------- libre
say "编译 libre (re)"
cmake -S "$SRC/re" -B "$SRC/re/build" \
      -DCMAKE_INSTALL_PREFIX="$PREFIX" \
      -DCMAKE_BUILD_TYPE=Release \
      -DCMAKE_POSITION_INDEPENDENT_CODE=ON >/dev/null \
    || die "libre: cmake 配置失败"
cmake --build "$SRC/re/build" -j "$JOBS" >/dev/null || die "libre: 编译失败"
cmake --install "$SRC/re/build" >/dev/null || die "libre: 安装失败"
ok "libre 装到 $PREFIX"

# 校验 rem.h 真的在里面 (4.x 起 rem 内置在 re, 老版本没有)
[ -f "$PREFIX/include/re/rem.h" ] \
    && ok "rem.h 已随 libre 安装 (4.x 内置)" \
    || die "libre 里没有 rem.h —— 这个 re 版本太旧, 请用 4.x 源码包"

# ---------------------------------------------------------------- baresip
# 注意: baresip 4.x 起改用 CMake, 顶层没有 Makefile 了
# 模块不是靠 USE_XXX 开关, 而是各模块自己 find_package, 缺依赖自动跳过
say "编译 baresip (CMake)"

# FindRE.cmake 默认靠 ../re/include 和 pkg-config 猜路径; 直接给准确值最稳
#
# 一定要用 libre.so, 不能用 libre.a!
#   re 的 CMake 默认同时产出 libre.so 和 libre.a; 如果给 .a, baresip 会把 re 的
#   目标文件静态塞进 libbaresip.so, 于是进程里同时存在两份 re 全局状态
#   (re_global / mqueue / tmr 各一份), 表现是 re_main 在跑但 SIP 定时器、
#   线程投递全部失效, 甚至直接段错误 —— 而且极难查。
#   指定 .so 之后 libbaresip.so 只有 DT_NEEDED libre.so.X, 全局只有一份。
RE_LIB=""
for c in "$PREFIX"/lib/libre.so "$PREFIX"/lib/libre.so.*; do
    if [ -e "$c" ]; then RE_LIB=$c; break; fi
done
RE_HINT=""
if [ -n "${RE_LIB:-}" ]; then
    RE_HINT="-DRE_INCLUDE_DIR=$PREFIX/include/re -DRE_LIBRARY=$RE_LIB"
    ok "用 $RE_LIB"
elif [ -e "$PREFIX/lib/libre.a" ]; then
    RE_HINT="-DRE_INCLUDE_DIR=$PREFIX/include/re -DRE_LIBRARY=$PREFIX/lib/libre.a"
    warn "只找到静态 libre.a —— re 的全局状态会和 libbaresip.so 里的一份冲突,"
    warn "  建议重编 re 时带上 -DLIBRE_BUILD_SHARED=ON (默认就是 ON)"
else
    warn "没在 $PREFIX/lib 找到 libre, 交给 FindRE 自己找"
fi

# sysroot 里的 libXext / ffmpeg 不在 CMake 的默认搜索路径上, 显式指出来
SYS_HINT=""
if [ -d "$SYSROOT/usr" ]; then
    SYS_HINT="-DCMAKE_PREFIX_PATH=$PREFIX;$SYSROOT/usr"
    if [ -e "$SYSROOT/usr/include/X11/extensions/XShm.h" ]; then
        SYS_HINT="$SYS_HINT -DX11_XShm_INCLUDE_PATH=$SYSROOT/usr/include"
        XE=$(ls "$SYSROOT"/usr/lib/*/libXext.so "$SYSROOT"/usr/lib/libXext.so 2>/dev/null | head -1)
        [ -n "${XE:-}" ] && SYS_HINT="$SYS_HINT -DX11_Xext_LIB=$XE"
    fi
else
    SYS_HINT="-DCMAKE_PREFIX_PATH=$PREFIX"
fi

# 让 pkg-config 也能找到刚装进 prefix 的 libre.pc (FindRE 会先查 pkg-config)
MULTI_ARCH=$(cc -print-multiarch 2>/dev/null || true)
for d in "$PREFIX/lib/pkgconfig" "$PREFIX/lib/${MULTI_ARCH:-none}/pkgconfig"; do
    [ -d "$d" ] && export PKG_CONFIG_PATH="$d${PKG_CONFIG_PATH:+:$PKG_CONFIG_PATH}"
done
cmake -S "$SRC/baresip" -B "$SRC/baresip/build" \
      -DCMAKE_INSTALL_PREFIX="$PREFIX" \
      ${SYS_HINT:-} \
      -DCMAKE_BUILD_TYPE=Release \
      -DCMAKE_POSITION_INDEPENDENT_CODE=ON \
      ${RE_HINT:-} \
      >"$SRC/.baresip_cmake.log" 2>&1 \
    || { bad "baresip: cmake 配置失败, 最后 20 行:"; tail -20 "$SRC/.baresip_cmake.log" | sed 's/^/      /'; exit 1; }
MODS=$(grep -m1 '^MODULES_DETECTED=' "$SRC/.baresip_cmake.log" | cut -d= -f2-)
if [ -n "${MODS:-}" ]; then
    ok "检测到的模块: $MODS"
    case ";$MODS;" in
        *";avcodec;"*) ok "avcodec 已编入 (H.264 收发可用)" ;;
        *) warn "avcodec 模块被跳过 -> 视频编解码不可用, 检查 libavformat/avfilter/avdevice-dev" ;;
    esac
    case ";$MODS;" in
        *";x11;"*)     ok "x11 已编入 (可显示远端画面)" ;;
        *) warn "x11 模块被跳过 -> 看不到画面, 检查 libxext-dev (XShm)" ;;
    esac
else
    warn "没抓到 MODULES_DETECTED, 详见 $SRC/.baresip_cmake.log"
fi

cmake --build "$SRC/baresip/build" -j "$JOBS" >"$SRC/.baresip_build.log" 2>&1 \
    || { bad "baresip: 编译失败, 最后 30 行:"; tail -30 "$SRC/.baresip_build.log" | sed 's/^/      /'; exit 1; }
cmake --install "$SRC/baresip/build" >/dev/null 2>&1 || die "baresip: 安装失败"
ok "baresip 装到 $PREFIX"

# ---------------------------------------------------------------- 结果
say "完成"
echo "  头文件: $PREFIX/include/baresip.h"
MODDIR=$(ls -d "$PREFIX"/lib*/baresip/modules 2>/dev/null | head -1)
echo "  模块:   ${MODDIR:-未找到 (检查 cmake 日志)}"
[ -n "${MODDIR:-}" ] && ls "$MODDIR"/*.so 2>/dev/null | xargs -n1 basename | tr '\n' ' '
echo
echo
echo "接下来:"
echo "  make BARESIP_PREFIX=$PREFIX"
echo "  make BARESIP_PREFIX=$PREFIX deps"
