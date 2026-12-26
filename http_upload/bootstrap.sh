#!/usr/bin/env bash
# =====================================================================
#  bootstrap.sh - 没有 root / sudo 权限时, 把编译环境凑齐
#
#  原则: 全程不写 /usr, 不改系统. 缺的包只下载 .deb 并解包到当前目录,
#        产出 third_party/curl/ 和 .cxenv, Makefile 会自动读 .cxenv.
#
#  用法:
#     ./bootstrap.sh                       体检 + 缺什么补什么(有网自动下 deb)
#     ./bootstrap.sh --deb xxx.deb         用你拷进来的 deb, 完全不联网
#     ./bootstrap.sh --offline             只认本地已有文件, 绝不联网
#     ./bootstrap.sh --check               只体检, 不动任何东西
#     ./bootstrap.sh --clean               删掉 third_party/ 和 .cxenv
#
#  离线场景(服务器无外网):
#     把 libcurl4-openssl-dev_<版本>_<架构>.deb 拷到本目录(或任意路径),
#     然后 ./bootstrap.sh --deb libcurl4-openssl-dev_8.5.0-2_amd64.deb
#     也可以直接扔进 ./ 或 third_party/deb/, 不加参数脚本会自己找。
#
#  退出码: 0 = 环境可用, 1 = 还缺东西(会告诉你缺什么/谁来装)
# =====================================================================
set -u

HERE=$(cd "$(dirname "$0")" && pwd)
cd "$HERE" || exit 1

DEPS="$HERE/third_party"
ENVFILE="$HERE/.cxenv"

c_red()   { printf '\033[31m%s\033[0m\n' "$*"; }
c_grn()   { printf '\033[32m%s\033[0m\n' "$*"; }
c_ylw()   { printf '\033[33m%s\033[0m\n' "$*"; }
ok()      { c_grn "  [OK]   $*"; }
bad()     { c_red "  [缺]   $*"; }
warn()    { c_ylw "  [注意] $*"; }
info()    { printf '  ..     %s\n' "$*"; }
step()    { printf '\n\033[1m== %s\033[0m\n' "$*"; }

usage() { sed -n '2,24p' "$0" | sed 's/^#\{1,\} \{0,1\}//'; }

# ---------------------------------------------------------------- 参数解析
CHECK_ONLY=0
OFFLINE=0
CLEAN=0
DEB_ARG=""
while [ $# -gt 0 ]; do
    case "$1" in
        --check)   CHECK_ONLY=1 ;;
        --offline) OFFLINE=1 ;;
        --clean)   CLEAN=1 ;;
        --deb)     DEB_ARG="${2:-}"; shift || true ;;
        -h|--help) usage; exit 0 ;;
        *) echo "未知参数: $1 (用 -h 看帮助)"; exit 2 ;;
    esac
    shift
done

if [ "$CLEAN" = "1" ]; then
    rm -rf "$DEPS" "$ENVFILE" build lib
    echo "已清理 third_party/ .cxenv build/ lib/"
    exit 0
fi

# ---------------------------------------------------------------- 1. 工具链
step "1/4 工具链检查"
MISSING_TOOL=0
for t in gcc make; do
    if command -v "$t" >/dev/null 2>&1; then
        ok "$t -> $(command -v "$t")"
    else
        bad "$t 不存在 (这个真装不了, 得找管理员)"; MISSING_TOOL=1
    fi
done
if command -v python3 >/dev/null 2>&1; then
    ok "python3 -> $(python3 -V 2>&1)"
else
    bad "python3 不存在"; MISSING_TOOL=1
fi
command -v dpkg-deb >/dev/null 2>&1 && ok "dpkg-deb -> $(command -v dpkg-deb)" \
    || warn "没有 dpkg-deb, 无法解包 deb(极少见)"

# ---------------------------------------------------------- 2. libcurl 头文件
step "2/4 libcurl 头文件检查"
CURL_CFLAGS=""
CURL_LIBS=""

probe() {   # probe <cflags> <libs>  编译+链接一个最小程序
    local cf="$1" lf="$2" f="$HERE/.probe.c" b="$HERE/.probe.bin"
    printf '#include <curl/curl.h>\nint main(void){return curl_version_info(CURLVERSION_NOW)==0;}\n' > "$f"
    # shellcheck disable=SC2086
    if gcc $cf "$f" -o "$b" $lf >/dev/null 2>&1; then
        rm -f "$f" "$b"; return 0
    fi
    rm -f "$f" "$b"; return 1
}

# 找系统里 libcurl 运行库的实体文件名(可能没有 libcurl.so 软链, 只有 .so.4)
find_rtlib() {
    ls /usr/lib/*/libcurl.so.4 /usr/lib/libcurl.so.4 /lib/*/libcurl.so.4 2>/dev/null | head -1
}

# 给定头文件路径, 试出可用的链接参数
try_link() {   # try_link <cflags>
    local cf="$1" rtl
    if probe "$cf" "-lcurl"; then
        CURL_CFLAGS="$cf"; CURL_LIBS="-lcurl"; return 0
    fi
    rtl=$(find_rtlib)
    if [ -n "$rtl" ] && probe "$cf" "-l:$(basename "$rtl")"; then
        CURL_CFLAGS="$cf"; CURL_LIBS="-l:$(basename "$rtl")"; return 0
    fi
    return 1
}

HAVE_HEADER=0
HAVE_HEADER_AT=""     # 头文件在哪(空=系统默认)

# 2.1 先看 third_party/(上次解包留下的, 或用户手工解包的)
if [ -f "$DEPS/curl/usr/include/curl/curl.h" ]; then
    if try_link "-I$DEPS/curl/usr/include"; then
        HAVE_HEADER=1
        HAVE_HEADER_AT="third_party"
        ok "third_party/curl 里的头文件可用 (LIBS='$CURL_LIBS')"
    else
        warn "third_party/curl 有头文件, 但链接 libcurl 失败"
    fi
fi

# 2.2 再看系统
if [ "$HAVE_HEADER" = "0" ]; then
    CFG=$(ls /usr/include/curl/curl.h /usr/include/*/curl/curl.h 2>/dev/null | head -1)
    if [ -n "$CFG" ]; then
        ok "系统头文件存在: $CFG"
    elif command -v gcc >/dev/null 2>&1 &&
         printf '#include <curl/curl.h>\n' > "$HERE/.p.c" && gcc -E "$HERE/.p.c" >/dev/null 2>&1; then
        ok "gcc 默认搜索路径能找到 curl/curl.h"
    fi
    rm -f "$HERE/.p.c"
    if try_link ""; then
        HAVE_HEADER=1
        HAVE_HEADER_AT="system"
        ok "编译 + 链接 libcurl 通过: LIBS='$CURL_LIBS'"
    elif [ -n "${CFG:-}" ]; then
        bad "有头文件但链接失败(缺 libcurl.so 软链), 需要补开发包或运行库"
    elif command -v gcc >/dev/null 2>&1; then
        bad "找不到 curl/curl.h (缺 libcurl4-openssl-dev)"
    fi
fi

# ------------------------------------------------------ 3. 就地获取头文件
have_local_deb() {   # 打印找到的 deb 路径
    ls "$DEPS"/deb/*.deb "$DEPS"/*.deb ./libcurl4*.deb ./libcurl*.deb 2>/dev/null | head -1
}

if [ "$HAVE_HEADER" = "1" ] && [ "$HAVE_HEADER_AT" = "third_party" ]; then
    step "3/4 解包"
    info "已经解包过了, 跳过 (要重来先 ./bootstrap.sh --clean)"
elif [ "$HAVE_HEADER" = "0" ] && [ "$MISSING_TOOL" = "1" ]; then
    step "3/4 跳过 libcurl 补齐"
    info "gcc/make 都没齐, 补了头文件也编不了, 先解决工具链"
elif [ "$HAVE_HEADER" = "0" ] && [ "$CHECK_ONLY" = "1" ]; then
    step "3/4 跳过 (--check 模式不下载)"
else
    step "3/4 就地获取 libcurl 头文件 (不用 root)"
    mkdir -p "$DEPS/deb"

    ARCH=$(dpkg --print-architecture 2>/dev/null || echo amd64)
    . /etc/os-release 2>/dev/null || true
    DIST_ID="${ID:-ubuntu}"
    CODENAME="${VERSION_CODENAME:-${UBUNTU_CODENAME:-}}"
    info "本机: ${PRETTY_NAME:-unknown}  ($DIST_ID/$CODENAME, $ARCH)"

    DEB=""

    # 3.1 命令行指定的 deb 优先
    if [ -n "$DEB_ARG" ]; then
        if [ -f "$DEB_ARG" ]; then
            DEB="$DEB_ARG"
            ok "使用 --deb 指定: $(basename "$DEB")"
        else
            bad "--deb 指向的文件不存在: $DEB_ARG"
        fi
    fi

    # 3.2 目录里已经躺着的 deb(离线场景最常见)
    if [ -z "$DEB" ]; then
        DEB=$(have_local_deb)
        [ -n "$DEB" ] && ok "发现本地 deb: $DEB"
    fi

    # 3.3 有网时 apt-get download(普通用户可用, 读的是本机已缓存的索引)
    if [ -z "$DEB" ] && [ "$OFFLINE" = "0" ] && command -v apt-get >/dev/null 2>&1; then
        info "尝试 apt-get download libcurl4-openssl-dev ..."
        ( cd "$DEPS/deb" && apt-get download libcurl4-openssl-dev >/dev/null 2>&1 )
        DEB=$(ls "$DEPS"/deb/libcurl4*openssl*dev*.deb 2>/dev/null | head -1)
        [ -n "$DEB" ] && ok "apt-get download 成功"
    fi

    # 3.4 索引是空的(apt update 也得 root), 直接去镜像捞
    if [ -z "$DEB" ] && [ "$OFFLINE" = "0" ] && [ -n "$CODENAME" ]; then
        case "$DIST_ID" in
            debian) BASE="http://deb.debian.org/debian" ;;
            *)      BASE="http://archive.ubuntu.com/ubuntu" ;;
        esac
        fetch() {  # fetch <url> <输出文件|->
            if command -v curl >/dev/null 2>&1; then
                if [ "$2" = "-" ]; then curl -fsSL --max-time 120 "$1"
                else curl -fsSL --max-time 180 -o "$2" "$1"; fi
            else
                if [ "$2" = "-" ]; then
                    python3 -c 'import sys,urllib.request;sys.stdout.buffer.write(urllib.request.urlopen(sys.argv[1],timeout=120).read())' "$1"
                else
                    python3 -c 'import sys,urllib.request;urllib.request.urlretrieve(sys.argv[1],sys.argv[2])' "$1" "$2"
                fi
            fi
        }
        info "从镜像索引里找: $BASE/dists/$CODENAME/..."
        for comp in main universe; do
            FN=$(fetch "$BASE/dists/$CODENAME/$comp/binary-$ARCH/Packages.gz" - 2>/dev/null \
                 | gzip -dc 2>/dev/null \
                 | awk -v RS='' '$1=="Package:" && $2=="libcurl4-openssl-dev" \
                                 {for(i=1;i<=NF;i++) if($i=="Filename:"){print $(i+1); exit}}')
            [ -n "$FN" ] || continue
            info "命中: $FN"
            if fetch "$BASE/$FN" "$DEPS/deb/libcurl4-openssl-dev.deb"; then
                DEB="$DEPS/deb/libcurl4-openssl-dev.deb"
                break
            fi
        done
    fi

    # 3.5 解包
    if [ -n "$DEB" ] && [ -f "$DEB" ]; then
        info "解包 $(basename "$DEB") -> third_party/curl/"
        rm -rf "$DEPS/curl"
        mkdir -p "$DEPS/curl"
        if dpkg-deb -x "$DEB" "$DEPS/curl" 2>/dev/null &&
           [ -f "$DEPS/curl/usr/include/curl/curl.h" ]; then
            ok "头文件就位: third_party/curl/usr/include/curl/curl.h"
            VER_NUM=$(sed -n 's/^#define LIBCURL_VERSION_NUM  *//p' \
                      "$DEPS/curl/usr/include/curl/curlver.h" 2>/dev/null | head -1)
            VER_STR=$(sed -n 's/^#define LIBCURL_VERSION  *"\(.*\)"/\1/p' \
                      "$DEPS/curl/usr/include/curl/curlver.h" 2>/dev/null | head -1)
            info "包头里的 libcurl 版本: ${VER_STR:-unknown} (${VER_NUM:-?})"
            # 0x073800 = 7.56.0, 低于它没有 curl_mime_*
            if [ -n "$VER_NUM" ]; then
                VNUM=$(printf '%d' "$VER_NUM" 2>/dev/null || echo 0)
                if [ "${VNUM:-0}" -gt 0 ] && [ "$VNUM" -lt "$((0x073800))" ]; then
                    warn "这个包低于 libcurl 7.56, 没有 curl_mime_*, 编译会失败, 换个新点的包"
                fi
            fi
            if try_link "-I$DEPS/curl/usr/include"; then
                HAVE_HEADER=1
                HAVE_HEADER_AT="third_party"
                ok "编译 + 链接探测通过: LIBS='$CURL_LIBS'"
            else
                bad "带上补来的头文件仍编不过, 看上面 gcc 报错"
                if [ -z "$(find_rtlib)" ]; then
                    CURL_LIBS="$DEPS/curl/usr/lib/$ARCH-linux-gnu/libcurl.a -lssl -lcrypto -lz -lpthread"
                    info "系统没有 libcurl 运行库, 退一步试静态链接 ..."
                    if probe "-I$DEPS/curl/usr/include" "$CURL_LIBS"; then
                        HAVE_HEADER=1; HAVE_HEADER_AT="third_party"
                        ok "静态链接可行"
                    fi
                fi
            fi
        else
            bad "dpkg-deb 解包失败或包里没有 usr/include/curl/curl.h"
            info "确认这个 deb 是 libcurl4-openssl-dev(不是 libcurl4 / curl)"
        fi
    else
        bad "没有可用的 deb"
        if [ "$OFFLINE" = "1" ]; then
            echo
            c_ylw "离线模式下的正解:"
            echo "  1) 在有网的机器上下载 libcurl4-openssl-dev 的 deb(见 README.md 第 11 节)"
            echo "  2) scp 到本目录"
            echo "  3) ./bootstrap.sh --deb <文件名>.deb"
        fi
    fi
fi

# ------------------------------------------------------------- 写 .cxenv
if [ "$HAVE_HEADER" = "1" ] && [ "$CHECK_ONLY" = "0" ]; then
    {
        echo "# 由 bootstrap.sh 生成, 无 root 环境的 libcurl 参数"
        echo "# 同时兼容 make(-include) 和 shell(source), 所以不写 := 和空格"
        echo "CURL_CFLAGS=$CURL_CFLAGS"
        echo "CURL_LIBS=$CURL_LIBS"
    } > "$ENVFILE"
    ok "已写入 .cxenv: CURL_CFLAGS='$CURL_CFLAGS'  CURL_LIBS='$CURL_LIBS'"
fi

# ------------------------------------------------------------------ 4. 结论
step "4/4 结论"
if [ "$MISSING_TOOL" = "1" ] || [ "$HAVE_HEADER" = "0" ]; then
    c_ylw ""
    c_ylw "环境还不完整。"
    if [ "$MISSING_TOOL" = "1" ]; then
        echo
        echo "  gcc / make / python3 属于系统软件, 普通用户装不了, 只能找管理员:"
        echo
        echo "    sudo apt install -y gcc make libcurl4-openssl-dev python3"
    else
        echo
        echo "  只缺 libcurl 头文件, 两条路:"
        echo "    a) 有网:  ./bootstrap.sh"
        echo "    b) 没网:  拷 deb 进来, 然后 ./bootstrap.sh --deb <文件名>.deb"
    fi
    exit 1
fi

c_grn ""
c_grn "环境齐了, 直接跑:"
echo
echo "  make            # 会自动读 .cxenv 里的 libcurl 参数"
echo "  ./run_test.sh   # 一键自测"
exit 0
