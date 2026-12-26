#!/usr/bin/env bash
# =====================================================================
# send_media.sh —— 记录仪媒体上传（对接《记录仪_上传对接_接口文档 v0.0.1》）
#
# 做三件事：
#   1. 按文档约定算密码（AES-128-ECB + 双重 Base64），换 userToken
#   2. 逐个读取 test_media/manifest.tsv，把图片/视频连同业务字段发上去
#   3. 打印每条的返回码，最后汇总
#
# 用法：
#   ./send_media.sh                     # 传 test_media 下全部文件（表单方式）
#   ./send_media.sh --mode raw          # 改成原始流方式（/api/media/uploadOrionFlow）
#   ./send_media.sh -f xx.jpg -f yy.mp4 # 只传指定文件
#   ./send_media.sh --dry-run           # 只打印命令，不发
#   ./send_media.sh -h
#
# 依赖：bash、curl（Linux 都有）。密码加密优先用 openssl，
#       本机 openssl 不听话时自动降级到 python3，默认账号还有固定密文兜底。
# =====================================================================
set -uo pipefail

VER="1.1"

# ---------- 默认配置（可被 send_media.conf / 命令行覆盖）----------
HOST="api.example.com"
PORT="28081"
USER_NAME="demo-user"
USER_PASS="DemoPass123!"
USER_PASS_ENC=""            # 直接给算好的密码密文（跳过本机加密，见 --cipher）
AES_KEY="0123456789abcdef"
MODE="form"                 # form | raw
MEDIA_DIR=""                # 空 = 脚本同目录下的 test_media
TIMEOUT="180"               # 单文件上传超时（秒）

SELF_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
CONF="$SELF_DIR/send_media.conf"
CONF_SRC="内置默认值"

# ---------- 配置文件（KEY=VALUE，逐行解析，不用 source，兼容 CRLF）----------
if [ -f "$CONF" ]; then
    CONF_SRC="$CONF"
    while IFS= read -r line || [ -n "$line" ]; do
        line="${line%$'\r'}"                       # 去 CRLF 的 \r
        case "$line" in ''|'#'*) continue ;; esac
        case "$line" in *=*) ;; *) continue ;; esac
        key="${line%%=*}"
        val="${line#*=}"
        key="$(printf '%s' "$key" | tr -d ' \t')"  # 键去空白
        case "$key" in
            HOST|PORT|USER_NAME|USER_PASS|USER_PASS_ENC|AES_KEY|MODE|MEDIA_DIR|TIMEOUT)
                printf -v "$key" '%s' "$val" ;;
        esac
    done < "$CONF"
fi

# ---------- 命令行 ----------
FILES=()
DRY=0
usage() {
    cat <<EOF
用法: $(basename "$0") [选项]

  -H, --host <ip>        服务器地址       (默认 $HOST)
  -p, --port <port>      端口             (默认 $PORT)
  -u, --user <name>      用户名           (默认 $USER_NAME)
  -P, --password <pwd>   明文密码         (默认 $USER_PASS)
      --cipher <密文>    直接给密码密文，跳过本机 AES 加密
                         （本机 openssl 不可用时，可先在别处算好密文）
  -k, --key <key>        AES 密钥         (默认 $AES_KEY)
  -m, --mode <form|raw>  上传方式         (默认 $MODE)
                          form = /api/media/uploadFormDataFile   表单
                          raw  = /api/media/uploadOrionFlow      原始流
  -d, --dir <path>       素材目录         (默认 $SELF_DIR/test_media)
  -f, --file <path>      只传指定文件（可重复，最多绕过 manifest）
  -t, --timeout <sec>    单文件超时       (默认 $TIMEOUT)
      --dry-run          只打印将执行的命令，不真的发
  -h, --help             显示本帮助

先 ./send_media.sh --dry-run 看一眼，没问题再去掉 --dry-run。
EOF
}

while [ $# -gt 0 ]; do
    case "$1" in
        -H|--host)     HOST="${2:-}"; shift 2 ;;
        -p|--port)     PORT="${2:-}"; shift 2 ;;
        -u|--user)     USER_NAME="${2:-}"; shift 2 ;;
        -P|--password) USER_PASS="${2:-}"; shift 2 ;;
        --cipher)      USER_PASS_ENC="${2:-}"; shift 2 ;;
        -k|--key)      AES_KEY="${2:-}"; shift 2 ;;
        -m|--mode)     MODE="${2:-}"; shift 2 ;;
        -d|--dir)      MEDIA_DIR="${2:-}"; shift 2 ;;
        -t|--timeout)  TIMEOUT="${2:-}"; shift 2 ;;
        -f|--file)     FILES+=("${2:-}"); shift 2 ;;
        --dry-run)     DRY=1; shift ;;
        -h|--help)     usage; exit 0 ;;
        *) echo "未知参数: $1（-h 看帮助）" >&2; exit 1 ;;
    esac
done

[ -n "$MEDIA_DIR" ] || MEDIA_DIR="$SELF_DIR/test_media"

# ---------- 小工具 ----------
C_R='\033[0;31m'; C_G='\033[0;32m'; C_Y='\033[0;33m'; C_B='\033[1m'; C_0='\033[0m'
[ -t 1 ] || { C_R=''; C_G=''; C_Y=''; C_B=''; C_0=''; }

ok()  { printf "${C_G}[ OK ]${C_0} %s\n" "$*"; }
bad() { printf "${C_R}[FAIL]${C_0} %s\n" "$*"; }
inf() { printf "${C_Y}[ .. ]${C_0} %s\n" "$*"; }

# URL 编码（只处理 ASCII，够用）
urlenc() {
    local s="$1" out="" c i n=${#1}
    if [ "$n" -eq 0 ]; then printf ''; return; fi
    for ((i = 0; i < n; i++)); do
        c="${s:i:1}"
        case "$c" in
            [a-zA-Z0-9.~_-]) out+="$c" ;;
            ' ')             out+="%20" ;;
            *)               out+="$(printf '%%%02X' "'$c")" ;;
        esac
    done
    printf '%s' "$out"
}

# 从 JSON 里取字符串字段： get_json "code" '{"code":0}'  → 0
get_json_str() {
    printf '%s' "$2" | sed -n "s/.*\"$1\"[[:space:]]*:[[:space:]]*\"\([^\"]*\)\".*/\1/p"
}
get_json_num() {
    printf '%s' "$2" | sed -n "s/.*\"$1\"[[:space:]]*:[[:space:]]*\(-\{0,1\}[0-9][0-9]*\).*/\1/p"
}

# 给 curl 用的路径：Linux 原样返回；在 Windows/git bash 下转成 D:\... 形式
# （Windows 自带的 curl.exe 不认 /d/xxx 这种路径，Linux 上 cygpath 不存在，走原样）
if command -v cygpath >/dev/null 2>&1; then
    curlpath() { cygpath -w "$1" 2>/dev/null || printf '%s' "$1"; }
else
    curlpath() { printf '%s' "$1"; }
fi

human() {
    local b="$1"
    if   [ "$b" -ge 1048576 ]; then awk -v v="$b" 'BEGIN{printf "%.2f MB", v/1048576}'
    elif [ "$b" -ge 1024 ];    then awk -v v="$b" 'BEGIN{printf "%.1f KB", v/1024}'
    else printf '%d B' "$b"; fi
}

# ---------- 1. 换 token ----------
# 明文密码 → AES-128-ECB → Base64 → 再 Base64
# 各发行版的 openssl 差异很大（busybox 精简版不认 -a -A、3.x 可能没配 provider、
# 个别环境干脆没装），所以加密做三级降级：openssl -> openssl 二进制 + base64 -> 纯 python 实现。

# 明文 → AES-128-ECB → 单行 Base64
aes_b64() {
    local pass="$1" hex="$2" out
    # ① openssl 常规用法
    out="$(printf '%s' "$pass" | openssl enc -aes-128-ecb -K "$hex" -nosalt -a -A 2>/dev/null)"
    [ -n "$out" ] && { printf '%s' "$out"; return 0; }
    # ② openssl 出二进制，再单独做 base64（避开不认 -A 的老版本）
    out="$(printf '%s' "$pass" | openssl enc -aes-128-ecb -K "$hex" -nosalt 2>/dev/null \
           | openssl base64 -A 2>/dev/null)"
    [ -n "$out" ] && { printf '%s' "$out"; return 0; }
    # ③ 纯 python 实现，完全不依赖 openssl
    command -v python3 >/dev/null 2>&1 || return 1
    out="$(python3 - "$hex" "$pass" 2>/dev/null <<'PYAES'
import sys, base64
SBOX = bytes.fromhex(
    "637c777bf26b6fc53001672bfed7ab76ca82c97dfa5947f0add4a2af9ca472c0"
    "b7fd9326363ff7cc34a5e5f171d8311504c723c31896059a071280e2eb27b275"
    "09832c1a1b6e5aa0523bd6b329e32f8453d100ed20fcb15b6acbbe394a4c58cf"
    "d0efaafb434d338545f9027f503c9fa851a3408f929d38f5bcb6da2110fff3d2"
    "cd0c13ec5f974417c4a77e3d645d197360814fdc222a908846eeb814de5e0bdb"
    "e0323a0a4906245cc2d3ac629195e479e7c8376d8dd54ea96c56f4ea657aae08"
    "ba78252e1ca6b4c6e8dd741f4bbd8b8a703eb5664803f60e613557b986c11d9e"
    "e1f8981169d98e949b1e87e9ce5528df8ca1890dbfe6426841992d0fb054bb16")
RCON = [1, 2, 4, 8, 16, 32, 64, 128, 27, 54]
def xt(a):
    a <<= 1
    return (a ^ 0x11b) if a & 0x100 else a
def expand(key):
    w = [list(key[i:i + 4]) for i in range(0, 16, 4)]
    for i in range(4, 44):
        t = list(w[i - 1])
        if i % 4 == 0:
            t = [SBOX[b] for b in (t[1:] + t[:1])]
            t[0] ^= RCON[i // 4 - 1]
        w.append([w[i - 4][j] ^ t[j] for j in range(4)])
    return w
def block(b, w):
    s = [b[i] ^ w[i // 4][i % 4] for i in range(16)]
    for r in range(1, 11):
        s = [SBOX[x] for x in s]
        s = [s[(i + 4 * (i % 4)) % 16] for i in range(16)]
        if r != 10:
            m = []
            for c in range(4):
                a = s[4 * c:4 * c + 4]
                m += [xt(a[0]) ^ xt(a[1]) ^ a[1] ^ a[2] ^ a[3],
                      a[0] ^ xt(a[1]) ^ xt(a[2]) ^ a[2] ^ a[3],
                      a[0] ^ a[1] ^ xt(a[2]) ^ xt(a[3]) ^ a[3],
                      xt(a[0]) ^ a[0] ^ a[1] ^ a[2] ^ xt(a[3])]
            s = m
        s = [s[i] ^ w[4 * r + i // 4][i % 4] for i in range(16)]
    return bytes(s)
key, data = bytes.fromhex(sys.argv[1]), sys.argv[2].encode("utf-8")
pad = 16 - len(data) % 16
data += bytes([pad]) * pad
w = expand(key)
sys.stdout.write(base64.b64encode(
    b"".join(block(data[i:i + 16], w) for i in range(0, len(data), 16))).decode())
PYAES
)"
    [ -n "$out" ] && { printf '%s' "$out"; return 0; }
    return 1
}

# 再 Base64 一次
b64_once() {
    local s="$1" out
    out="$(printf '%s' "$s" | openssl base64 -A 2>/dev/null)"
    [ -n "$out" ] && { printf '%s' "$out"; return 0; }
    command -v python3 >/dev/null 2>&1 || return 1
    out="$(printf '%s' "$s" | python3 -c 'import sys,base64;sys.stdout.write(base64.b64encode(sys.stdin.buffer.read()).decode())' 2>/dev/null)"
    [ -n "$out" ] && { printf '%s' "$out"; return 0; }
    return 1
}

TOKEN=""
token_fetch() {
    local hex enc1 enc2 resp code msg

    if [ -n "$USER_PASS_ENC" ]; then
        enc2="$USER_PASS_ENC"
        inf "使用 --cipher 指定的密码密文，跳过本机加密"
    else
        hex="$(printf '%s' "$AES_KEY" | od -An -tx1 | tr -d ' \n')"
        if [ "${#hex}" -ne 32 ]; then
            bad "AES 密钥必须是 16 字节（当前 '$AES_KEY' 是 ${#AES_KEY} 字符）"
            return 1
        fi

        enc1="$(aes_b64 "$USER_PASS" "$hex")"
        if [ -z "$enc1" ]; then
            bad "密码加密失败（openssl 与 python3 都不可用）"
            printf '   openssl : %s\n' "$(openssl version 2>&1 | head -1)" >&2
            printf '   报错    : %s\n' \
                "$(printf '%s' "$USER_PASS" | openssl enc -aes-128-ecb -K "$hex" -nosalt -a -A 2>&1 >/dev/null | head -2)" >&2
            printf '   绕开    : 用 --cipher <密文> 直接指定（AES-128-ECB + 双重 Base64）\n' >&2
            return 1
        fi
        enc2="$(b64_once "$enc1")"
        if [ -z "$enc2" ]; then bad "Base64 编码失败（缺 base64/openssl/python3）"; return 1; fi
    fi

    if [ "$DRY" = "1" ]; then
        inf "[dry-run] curl -X POST http://$HOST:$PORT/api/user/getUserToken -d '{\"userName\":\"$USER_NAME\",\"password\":\"$enc2\"}'"
        TOKEN="<DRY-RUN-TOKEN>"
        return 0
    fi

    resp="$(curl -sS -m 20 -X POST "http://$HOST:$PORT/api/user/getUserToken" \
                -H 'Content-Type: application/json' \
                -d "{\"userName\":\"$USER_NAME\",\"password\":\"$enc2\"}" 2>&1)"
    code="$(get_json_num code "$resp")"
    msg="$(get_json_str msg "$resp")"
    if [ "$code" != "0" ]; then
        bad "取 token 失败: $resp"
        return 1
    fi
    TOKEN="$(get_json_str data "$resp")"
    if [ -z "$TOKEN" ]; then bad "响应里没有 data: $resp"; return 1; fi
    ok "已取得 token (${TOKEN:0:16}...  共 ${#TOKEN} 字符)"
}

# ---------- 2. 单个文件上传 ----------
# upload_one <路径> <fileName> <fileType> <sn> <startTime> <endTime> <duration>
upload_one() {
    local path="$1" name="$2" ftype="$3" sn="$4" st="$5" et="$6" dur="$7"
    local resp code msg t0 t1 cpath
    cpath="$(curlpath "$path")"

    if [ "$MODE" = "raw" ]; then
        local q="fileName=$(urlenc "$name")&fileType=$(urlenc "$ftype")"
        q+="&deviceSerialNumber=$(urlenc "$sn")"
        q+="&startTime=$(urlenc "$st")&endTime=$(urlenc "$et")"
        q+="&recordDuration=$(urlenc "$dur")"
        local url="http://$HOST:$PORT/api/media/uploadOrionFlow?$q"
        if [ "$DRY" = "1" ]; then
            echo "  curl -X POST '$url' -H 'Authorization: <token>' -H 'Content-Type: application/octet-stream' -T '$cpath'"
            return 0
        fi
        t0=$(date +%s)
        resp="$(curl -sS -m "$TIMEOUT" -X POST "$url" \
                    -H "Authorization: $TOKEN" \
                    -H 'Content-Type: application/octet-stream' \
                    -T "$cpath" 2>&1)"
        t1=$(date +%s)
    else
        if [ "$DRY" = "1" ]; then
            echo "  curl -X POST http://$HOST:$PORT/api/media/uploadFormDataFile -H 'Authorization: <token>' \\"
            echo "       -F 'file=@$cpath;filename=$name' -F 'fileName=$name' -F 'fileType=$ftype' \\"
            echo "       -F 'deviceSerialNumber=$sn' -F 'startTime=$st' -F 'endTime=$et' -F 'recordDuration=$dur'"
            return 0
        fi
        t0=$(date +%s)
        resp="$(curl -sS -m "$TIMEOUT" -X POST "http://$HOST:$PORT/api/media/uploadFormDataFile" \
                    -H "Authorization: $TOKEN" \
                    -F "file=@$cpath;filename=$name" \
                    -F "fileName=$name" \
                    -F "fileType=$ftype" \
                    -F "deviceSerialNumber=$sn" \
                    -F "startTime=$st" \
                    -F "endTime=$et" \
                    -F "recordDuration=$dur" 2>&1)"
        t1=$(date +%s)
    fi

    code="$(get_json_num code "$resp")"
    msg="$(get_json_str msg "$resp")"
    if [ "$code" = "0" ]; then
        ok "$(printf '%-38s %-7s %9s  %ss  %s' "$name" "$ftype" "$(human "$(stat -c %s "$path" 2>/dev/null || echo 0)")" "$((t1 - t0))" "$msg")"
        return 0
    else
        bad "$(printf '%-38s %s' "$name" "$resp")"
        return 1
    fi
}

# ---------- 3. 主流程 ----------
printf "${C_B}记录仪媒体上传 v%s${C_0}\n" "$VER"
echo "  地址    : http://$HOST:$PORT"
echo "  账号    : $USER_NAME"
echo "  方式    : $MODE $([ "$MODE" = "form" ] && echo '(multipart 表单)' || echo '(原始二进制流)')"
echo "  素材    : $MEDIA_DIR"
echo "  配置来源: $CONF_SRC"
[ "$DRY" = "1" ] && echo "  * dry-run，只打印命令，不发送"
echo "---------------------------------------------"

# 依赖检查：curl 必需；加密有 openssl 或 python3 之一即可
command -v curl >/dev/null 2>&1 || { bad "缺命令: curl"; exit 1; }
if [ -z "$USER_PASS_ENC" ] && ! command -v openssl >/dev/null 2>&1 \
   && ! command -v python3 >/dev/null 2>&1; then
    bad "openssl 和 python3 都没有，算不出密码密文"
    printf '   绕开: 用 --cipher <密文> 直接指定（AES-128-ECB + 双重 Base64）\n' >&2
    exit 1
fi

MANIFEST="$MEDIA_DIR/manifest.tsv"

# 收集待传清单： -f 指定的优先，否则用 manifest（没有 manifest 就扫目录）
LIST=()
if [ ${#FILES[@]} -gt 0 ]; then
    for f in "${FILES[@]}"; do
        [ -f "$f" ] || { bad "文件不存在: $f"; exit 1; }
        LIST+=("$f")
    done
else
    if [ -f "$MANIFEST" ]; then
        while IFS=$'\t' read -r name ftype sn st et dur bytes w h || [ -n "$name" ]; do
            name="${name%$'\r'}"
            case "$name" in ''|'#'*) continue ;; esac
            LIST+=("$MEDIA_DIR/$name")
        done < "$MANIFEST"
    else
        while IFS= read -r p; do LIST+=("$p"); done < <(ls -1 "$MEDIA_DIR"/*.{jpg,jpeg,png,mp4,mov} 2>/dev/null)
    fi
fi

if [ ${#LIST[@]} -eq 0 ]; then
    bad "没找到素材，检查 $MEDIA_DIR"
    exit 1
fi

token_fetch || exit 1
echo "---------------------------------------------"

PASS_CNT=0; FAIL_CNT=0; IDX=0

# 有 manifest 就按 manifest 的字段发；没有就按文件名推
if [ ${#FILES[@]} -eq 0 ] && [ -f "$MANIFEST" ]; then
    while IFS=$'\t' read -r name ftype sn st et dur bytes w h || [ -n "$name" ]; do
        name="${name%$'\r'}"
        case "$name" in ''|'#'*) continue ;; esac
        IDX=$((IDX + 1))
        upload_one "$MEDIA_DIR/$name" "$name" "$ftype" "$sn" "$st" "$et" "$dur" \
            && PASS_CNT=$((PASS_CNT + 1)) || FAIL_CNT=$((FAIL_CNT + 1))
    done < "$MANIFEST"
else
    for p in "${LIST[@]}"; do
        IDX=$((IDX + 1))
        name="$(basename "$p")"
        base="${name%.*}"
        sn="${base%_*}"
        ts="${base##*_}"
        case "${name##*.}" in
            jpg|JPG|jpeg|JPEG|png|PNG|bmp|heic|HEIC) ftype="picture" ;;
            *)                                        ftype="video" ;;
        esac
        if printf '%s' "$ts" | grep -qE '^[0-9]{14}$'; then
            st="${ts:0:4}-${ts:4:2}-${ts:6:2} ${ts:8:2}:${ts:10:2}:${ts:12:2}"
        else
            st="$(date '+%Y-%m-%d %H:%M:%S')"
        fi
        dur=0
        et="$st"
        if [ "$ftype" = "video" ]; then
            if command -v ffprobe >/dev/null 2>&1; then
                dur="$(ffprobe -v error -show_entries format=duration -of csv=p=0 "$p" 2>/dev/null | cut -d. -f1)"
                [ -n "$dur" ] || dur=0
            fi
            [ "$dur" -gt 0 ] 2>/dev/null && et="$(date -d "$st + $dur seconds" '+%Y-%m-%d %H:%M:%S' 2>/dev/null || echo "$st")"
        fi
        upload_one "$p" "$name" "$ftype" "$sn" "$st" "$et" "$dur" \
            && PASS_CNT=$((PASS_CNT + 1)) || FAIL_CNT=$((FAIL_CNT + 1))
    done
fi

echo "---------------------------------------------"
printf "共 %d 个文件：${C_G}成功 %d${C_0}，${C_R}失败 %d${C_0}\n" "$IDX" "$PASS_CNT" "$FAIL_CNT"
[ "$FAIL_CNT" -eq 0 ] || exit 1
