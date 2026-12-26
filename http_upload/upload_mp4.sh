#!/usr/bin/env bash
# =====================================================================
#  upload_mp4.sh —— 上传一个视频文件
#  版本 v1.2
#
#  三种用法, 任选一种:
#
#  ① 什么都不改, 直接给参数(最省事):
#       ./upload_mp4.sh -f ~/smart-recorder/http_upload/test.mp4 -n abd.mp4
#
#  ② 改同目录下的 upload.conf (纯文本 KEY=VALUE, 写错也不会导致脚本报语法错误):
#       FILE=/home/.../test.mp4
#       NAME=abd.mp4
#       ./upload_mp4.sh
#
#  ③ 直接改下面"默认配置"那几行(注意: 如果 upload.conf 存在, 它会覆盖这里)
#
#  优先级: 命令行参数 > upload.conf > 脚本内默认值
#
#  其它参数:  -H IP  -p 端口  -u 账号  -P 密码  -d 保存目录  -h 帮助
# =====================================================================
VER="1.2"

# ---------------- 默认配置(会被 upload.conf / 命令行覆盖) ----------------
SERVER_IP="127.0.0.1"      # 服务器 IP
PORT="18181"               # 端口
USER="admin"               # 账号
PASS="123456"              # 密码
FILE=""                    # 要上传的文件(完整路径); 留空会提示
NAME=""                    # 服务端保存名; 留空=用本地文件名
SAVE_DIR="uploads"         # 文件存到哪: 相对本脚本目录, 也可写绝对路径
# ------------------------------------------------------------------------

CONF="upload.conf"
CONF_USED="无(用脚本内默认值)"

set -u
cd "$(dirname "$0")" || exit 1

C_G=$'\033[32m'; C_R=$'\033[31m'; C_Y=$'\033[33m'; C_B=$'\033[36m'; C_0=$'\033[0m'
ok()   { printf '  %sOK%s   %s\n'   "$C_G" "$C_0" "$*"; }
bad()  { printf '  %sERR%s  %s\n'   "$C_R" "$C_0" "$*"; }
warn() { printf '  %sWARN%s %s\n'   "$C_Y" "$C_0" "$*"; }
info() { printf '       %s\n' "$*"; }
step() { printf '\n%s== %s%s\n' "$C_B" "$*" "$C_0"; }

usage() {
    sed -n '3,22p' "$0" | sed 's/^#\{1,\} \{0,1\}//'
}

PY=$(command -v python3 || command -v python)
[ -z "${PY:-}" ] && { echo "ERR 找不到 python3"; exit 1; }

# ---------------------------------------------------------------- 读配置
# 只做 KEY=VALUE 解析, 不用 source, 所以 conf 写成什么样都不会把脚本搞崩
load_conf() {
    local f="$1" line k v n=0
    [ -f "$f" ] || return 1
    while IFS= read -r line || [ -n "$line" ]; do
        line=${line%$'\r'}                       # 兼容 Windows 记事本的 CRLF
        case "$line" in ''|'#'*) continue ;; esac
        case "$line" in *=*) ;; *) continue ;; esac
        k=${line%%=*}
        v=${line#*=}
        k=$(printf '%s' "$k" | tr -d ' \t')
        v=$(printf '%s' "$v" | sed 's/^[[:space:]]*//; s/[[:space:]]*$//')
        v=${v#\"}; v=${v%\"}
        v=${v#\'}; v=${v%\'}
        case "$k" in
            SERVER_IP|PORT|USER|PASS|FILE|NAME|SAVE_DIR)
                if [ "$k" = "NAME" ] || [ -n "$v" ]; then
                    printf -v "$k" '%s' "$v"      # printf -v 赋值, 不走 eval
                    n=$((n + 1))
                fi ;;
            *) warn "$CONF: 不认识的配置项 [$k], 已忽略" ;;
        esac
    done <"$f"
    CONF_USED="$f ($n 项)"
    return 0
}

load_conf "$CONF" || true

# ---------------------------------------------------------------- 命令行
while [ $# -gt 0 ]; do
    case "$1" in
        -f|--file) FILE="$2"; shift 2 ;;
        -n|--name) NAME="$2"; shift 2 ;;
        -d|--dir)  SAVE_DIR="$2"; shift 2 ;;
        -H|--host) SERVER_IP="$2"; shift 2 ;;
        -p|--port) PORT="$2"; shift 2 ;;
        -u|--user) USER="$2"; shift 2 ;;
        -P|--pass) PASS="$2"; shift 2 ;;
        -h|--help) usage; exit 0 ;;
        *) bad "未知参数: $1  (用 -h 看帮助)"; exit 1 ;;
    esac
done

[ -n "${SAVE_DIR:-}" ] || SAVE_DIR="uploads"

# ---------------------------------------------------------------- 1. 检查文件
step "1/4 检查要上传的文件  (脚本 v$VER)"
info "配置来源: $CONF_USED"
if [ -z "${FILE:-}" ]; then
    bad "还没指定要上传的文件"
    info "方式一: ./upload_mp4.sh -f /路径/xxx.mp4"
    info "方式二: 在 $CONF 里写 FILE=/路径/xxx.mp4"
    exit 1
fi
if [ ! -f "$FILE" ]; then
    bad "文件不存在: $FILE"
    info "用 ls 确认一下路径(要 Linux 路径, 不是 \\\\192.168.x.x 或 Z: 盘)"
    exit 1
fi
[ -n "$NAME" ] || NAME=$(basename "$FILE")
SZ=$(stat -c %s "$FILE" 2>/dev/null || stat -f %z "$FILE")
ok "$FILE"
info "$(awk -v s="$SZ" 'BEGIN{printf "%.2f MB", s/1048576}')  ->  服务端名: $NAME"
case "$NAME" in
    *.*) ;;
    *) warn "保存名没扩展名, 上传后播放器可能认不出类型(建议 NAME=\"$NAME.mp4\")" ;;
esac

mkdir -p "$SAVE_DIR" 2>/dev/null || true
SRCDIR=$(cd "$(dirname "$FILE")" 2>/dev/null && pwd)
DSTDIR=$(cd "$SAVE_DIR" 2>/dev/null && pwd)
if [ -n "${SRCDIR:-}" ] && [ -n "${DSTDIR:-}" ] && [ "$SRCDIR" = "$DSTDIR" ]; then
    warn "源文件就在保存目录 $SAVE_DIR 里, 同名上传会覆盖它, 建议挪到上层目录"
fi
if command -v df >/dev/null 2>&1 && [ -n "${DSTDIR:-}" ]; then
    AVAIL_KB=$(df -Pk "$DSTDIR" 2>/dev/null | awk 'NR==2{print $4}')
    NEED_KB=$((SZ / 1024))
    if [ -n "${AVAIL_KB:-}" ] && [ "$AVAIL_KB" -lt $((NEED_KB + NEED_KB / 10)) ]; then
        warn "保存目录剩余 $((AVAIL_KB / 1024))MB, 落盘需要约 $((NEED_KB / 1024))MB"
    else
        info "保存目录剩余 $(( ${AVAIL_KB:-0} / 1024 ))MB, 够用"
    fi
fi

# ---------------------------------------------------------------- 2. 编译
step "2/4 准备客户端"
if [ -x build/cx_upload ]; then
    ok "已有 build/cx_upload, 跳过编译"
else
    info "第一次跑, 先 make ..."
    if make >make.log 2>&1; then
        ok "编译完成"
    else
        bad "make 失败, 见 make.log"; tail -15 make.log | sed 's/^/       /'; exit 1
    fi
fi

# ---------------------------------------------------------------- 3. 服务端
step "3/4 确认 $PORT 上有服务端在跑"
port_has_server() {
    "$PY" - "$PORT" <<'PY' >/dev/null 2>&1
import sys, urllib.request
try:
    op = urllib.request.build_opener(urllib.request.ProxyHandler({}))
    with op.open("http://127.0.0.1:%s/health" % sys.argv[1], timeout=1) as r:
        sys.exit(0 if r.status == 200 else 1)
except Exception:
    sys.exit(1)
PY
}

if port_has_server; then
    ok "端口 $PORT 已有服务端, 直接用它"
else
    mkdir -p "$SAVE_DIR"
    info "后台启动: python3 upload_server.py --port $PORT --dir $SAVE_DIR"
    nohup "$PY" upload_server.py --port "$PORT" --dir "$SAVE_DIR" \
          --user "$USER" --password "$PASS" >.server.log 2>&1 &
    echo $! >.server.pid
    UP=0
    for _ in $(seq 1 50); do
        port_has_server && { UP=1; break; }
        kill -0 "$(cat .server.pid)" 2>/dev/null || break
        sleep 0.2
    done
    if [ "$UP" = "1" ]; then
        ok "服务端就绪 (pid $(cat .server.pid))"
    else
        bad "服务端起不来, 见 .server.log"; tail -15 .server.log | sed 's/^/       /'; exit 1
    fi
fi

# ---------------------------------------------------------------- 4. 上传
step "4/4 上传"
MD5=$(md5sum "$FILE" 2>/dev/null | cut -d' ' -f1)
[ -n "${MD5:-}" ] || MD5=$(md5 -q "$FILE" 2>/dev/null || true)
info "本地 MD5: ${MD5:-(未取到, 不影响上传)}"

ARGS=(-H "$SERVER_IP" -p "$PORT" -u "$USER" -P "$PASS" -f "$FILE" -n "$NAME")
[ -n "${MD5:-}" ] && ARGS+=(--md5 "$MD5")

if ./build/cx_upload "${ARGS[@]}" >upload.log 2>&1; then
    ok "上传成功"
else
    RC=$?
    bad "上传失败(返回码 $RC), 见 upload.log"
    tail -15 upload.log | sed 's/^/       /'
    exit "$RC"
fi
grep -E "HTTP|耗时|平均速率" upload.log | sed 's/^/       /'

echo
BDIR=$(cd "$SAVE_DIR" 2>/dev/null && pwd)
[ -n "${BDIR:-}" ] || BDIR="$SAVE_DIR"
DEST="$BDIR/$NAME"
if [ -f "$DEST" ]; then
    printf '%s文件已保存到:%s %s\n' "$C_G" "$C_0" "$DEST"
    ls -lh "$DEST" | sed 's/^/       /'
    if [ -n "${MD5:-}" ]; then
        SRV=$(md5sum "$DEST" 2>/dev/null | cut -d' ' -f1)
        [ "$SRV" = "$MD5" ] && ok "服务端 MD5 与本地一致: $SRV" || bad "MD5 不一致: 本地 $MD5 / 服务端 $SRV"
    fi
else
    printf '%s上传返回成功, 但 %s 下没看到文件%s\n' "$C_Y" "$SAVE_DIR" "$C_0"
    info "说明 $PORT 上那个服务端是别的目录起的, 查它的参数:"
    info "  ps -ef | grep [u]pload_server"
fi
echo
echo "服务端日志: .server.log     上传日志: upload.log"
[ -f .server.pid ] && echo "停止后台服务端: kill \$(cat .server.pid)"
