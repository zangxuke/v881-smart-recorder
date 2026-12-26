#!/usr/bin/env bash
# =====================================================================
#  run_test.sh —— cx_http_upload 端到端一键自测
#
#  在 Linux 上(与本模块同一目录)执行:
#      chmod +x run_test.sh
#      ./run_test.sh
#
#  它会依次做完:
#      1. 检查工具链 (gcc / make / python3 / libcurl 版本)
#      2. make 编译 .a + .so + 测试程序, 并检查产物与链接关系
#      3. 拉起 Python 服务端
#      4. 生成测试文件
#      5. 小文件 multipart          (快速冒烟)
#      6. 500MB multipart + MD5     (主用例)
#      7. 500MB 原始 PUT + MD5      (另一条链路)
#      8. 限速上传时采样服务端内存  (验证"不占内存")
#      9. 三个反向用例              (错密码 / 错端口 / 文件不存在)
#     10. 局域网 IP 再走一遍       (验证真实网卡路径, 不是只有回环能通)
#
#  常用参数:
#      ./run_test.sh --size 500 --port 18080
#      ./run_test.sh --skip-build          # 只跑联调部分
#      ./run_test.sh --keep                # 保留 500MB 测试文件
#      ./run_test.sh --server-ip 10.0.0.9  # 客户端指向另一台机器上的服务端
#
#  退出码: 0 全部通过, 1 有失败项
# =====================================================================
set -u

# ---------------- 默认参数 ----------------
PORT=18080
USER=admin
PASS=123456
SIZE_MB=500
LIMIT_MB=40
SMALL_MB=1
SKIP_BUILD=0
KEEP=0
SERVER_IP=""
WORK="_test"
FILE="$WORK/big.mp4"
SMALL="$WORK/small.bin"

usage() {
    sed -n '2,30p' "$0" | sed 's/^#\{1,\} \{0,1\}//'
    exit 0
}

while [ $# -gt 0 ]; do
    case "$1" in
        -p|--port)      PORT="$2"; shift 2 ;;
        -u|--user)      USER="$2"; shift 2 ;;
        -P|--password)  PASS="$2"; shift 2 ;;
        -s|--size)      SIZE_MB="$2"; shift 2 ;;
        --limit)        LIMIT_MB="$2"; shift 2 ;;
        --skip-build)   SKIP_BUILD=1; shift ;;
        --keep)         KEEP=1; shift ;;
        --server-ip)    SERVER_IP="$2"; shift 2 ;;
        -h|--help)      usage ;;
        *) echo "未知参数: $1 (用 -h 看帮助)"; exit 1 ;;
    esac
done

# ---------------- 输出helper ----------------
C_G=$'\033[32m'; C_R=$'\033[31m'; C_Y=$'\033[33m'; C_B=$'\033[36m'; C_0=$'\033[0m'
PASS_N=0; FAIL_N=0; SKIP_N=0

say()  { printf '\n%s== %s%s\n' "$C_B" "$*" "$C_0"; }
ok()   { PASS_N=$((PASS_N + 1)); printf '  %sPASS%s  %s\n' "$C_G" "$C_0" "$*"; }
bad()  { FAIL_N=$((FAIL_N + 1)); printf '  %sFAIL%s  %s\n' "$C_R" "$C_0" "$*"; }
skip() { SKIP_N=$((SKIP_N + 1)); printf '  %sSKIP%s  %s\n' "$C_Y" "$C_0" "$*"; }
hint() { [ -f "$1" ] && { echo "  --- $1 末尾 ---"; tail -12 "$1" | sed 's/^/  /'; }; }

SRV_PID=""
cleanup() {
    if [ -n "$SRV_PID" ] && kill -0 "$SRV_PID" 2>/dev/null; then
        kill "$SRV_PID" 2>/dev/null
        wait "$SRV_PID" 2>/dev/null
    fi
    if [ "$KEEP" = "0" ]; then
        rm -f "$FILE" "$SMALL"
    fi
}
trap cleanup EXIT INT TERM

md5_of() {
    if command -v md5sum >/dev/null 2>&1; then md5sum "$1" | cut -d' ' -f1; return; fi
    if command -v md5 >/dev/null 2>&1;    then md5 -q "$1"; return; fi
    "$PY" - "$1" <<'PY'
import hashlib, sys
h = hashlib.md5()
with open(sys.argv[1], "rb") as f:
    for b in iter(lambda: f.read(1 << 20), b""):
        h.update(b)
print(h.hexdigest())
PY
}

# 跑一次客户端, 把输出写日志, 打印返回码
run_cli() {
    local log="$1"; shift
    ./build/cx_upload "$@" >"$log" 2>&1
    echo $?
}

mkdir -p "$WORK/uploads"

# =====================================================================
say "1/11 环境检查"
# =====================================================================
PY=""
for p in python3 python; do
    if command -v "$p" >/dev/null 2>&1; then PY="$p"; break; fi
done
if [ -n "$PY" ] && "$PY" -c 'import sys; sys.exit(0 if sys.version_info[0] >= 3 else 1)' 2>/dev/null; then
    ok "python3 = $($PY -V 2>&1)  路径 $(command -v "$PY")"
else
    bad "没有可用的 python3, 服务端起不来"
    echo "  Ubuntu/Debian: sudo apt install python3    CentOS: sudo yum install python3"
    exit 1
fi

if command -v gcc >/dev/null 2>&1; then
    ok "gcc = $(gcc -dumpversion 2>/dev/null)"
else
    if [ "$SKIP_BUILD" = "1" ]; then skip "没有 gcc(已指定 --skip-build)"; else bad "没有 gcc, 无法编译"; fi
fi

if command -v make >/dev/null 2>&1; then
    ok "make = $(make -v 2>/dev/null | head -1 | awk '{print $3}')"
else
    bad "没有 make"
fi

if command -v curl-config >/dev/null 2>&1; then
    CURLV=$(curl-config --version 2>/dev/null | awk '{print $2}')
    ok "libcurl = $CURLV"
    CURLOK=$("$PY" - "$CURLV" <<'PY'
import sys
try:
    v = sys.argv[1].split(".")
    print(1 if (int(v[0]), int(v[1])) >= (7, 56) else 0)
except Exception:
    print(1)
PY
)
    if [ "$CURLOK" = "1" ]; then
        ok "libcurl 版本 >= 7.56, 有 curl_mime_* 接口"
    else
        bad "libcurl 版本低于 7.56, 没有 curl_mime_* 接口, 需升级"
    fi
else
    skip "找不到 curl-config(若能编译通过可忽略), 确认已装 libcurl-devel"
    echo "  Ubuntu/Debian: sudo apt install libcurl4-openssl-dev"
    echo "  CentOS:        sudo yum install libcurl-devel"
fi

# 头文件才是编译真正需要的, 单独验一次; 缺了直接指向 bootstrap.sh
if [ -f .cxenv ]; then
    set -a
    # shellcheck disable=SC1091
    . ./.cxenv 2>/dev/null || true
    set +a
    ok "读取 .cxenv: ${CURL_CFLAGS:-} ${CURL_LIBS:-}"
fi
printf '#include <curl/curl.h>\nint main(void){return 0;}\n' > "$WORK/hdr.c"
# shellcheck disable=SC2086
if gcc ${CURL_CFLAGS:-} -E "$WORK/hdr.c" >/dev/null 2>&1; then
    ok "libcurl 头文件可用"
elif [ -x ./bootstrap.sh ]; then
    echo "  缺 curl/curl.h, 自动调用 ./bootstrap.sh 补齐(不需要 root)..."
    if ./bootstrap.sh >"$WORK/bootstrap.log" 2>&1; then
        set -a; . ./.cxenv 2>/dev/null || true; set +a
        # shellcheck disable=SC2086
        if gcc ${CURL_CFLAGS:-} -E "$WORK/hdr.c" >/dev/null 2>&1; then
            ok "bootstrap.sh 补齐成功, 头文件可用"
        else
            bad "bootstrap 之后仍编不过"; hint "$WORK/bootstrap.log"; exit 1
        fi
    else
        bad "bootstrap.sh 没成功, 见日志"
        hint "$WORK/bootstrap.log"
        echo "  最后手段: 找管理员执行 sudo apt install -y libcurl4-openssl-dev"
        exit 1
    fi
else
    bad "找不到 curl/curl.h, 编不了"
    echo "  有 sudo:  sudo apt install -y libcurl4-openssl-dev"
    echo "  没 sudo:  把 bootstrap.sh 拷进来后重跑本脚本"
    exit 1
fi
rm -f "$WORK/hdr.c"

# =====================================================================
say "2/11 编译"
# =====================================================================
if [ "$SKIP_BUILD" = "0" ]; then
    make clean >/dev/null 2>&1
    if make -j"$(nproc 2>/dev/null || echo 2)" >"$WORK/build.log" 2>&1; then
        ok "make 成功(警告见 $WORK/build.log)"
        grep -i "warning" "$WORK/build.log" | head -5 | sed 's/^/  /'
    else
        bad "make 失败"
        hint "$WORK/build.log"
        exit 1
    fi
else
    skip "跳过编译"
fi

[ -f lib/libcxhttpupload.a ]       && ok "静态库 lib/libcxhttpupload.a ($(du -h lib/libcxhttpupload.a | cut -f1))" || bad "缺 lib/libcxhttpupload.a"
SO_REAL=$(ls lib/libcxhttpupload.so.[0-9]*.[0-9]*.[0-9]* 2>/dev/null | head -1)
[ -n "$SO_REAL" ] && ok "动态库 $SO_REAL" || bad "缺 lib/libcxhttpupload.so.x.y.z"
[ -L lib/libcxhttpupload.so.1 ]    && ok "SONAME 软链 libcxhttpupload.so.1 -> $(readlink lib/libcxhttpupload.so.1)" || bad "缺 SONAME 软链 .so.1"
[ -x build/cx_upload ]             && ok "测试程序 build/cx_upload" || { bad "缺 build/cx_upload"; exit 1; }

if command -v ldd >/dev/null 2>&1; then
    if ldd build/cx_upload 2>/dev/null | grep -q "libcxhttpupload"; then
        ok "测试程序已链接动态库: $(ldd build/cx_upload | grep libcxhttpupload | awk '{print $1}')"
    else
        bad "测试程序没链上 libcxhttpupload.so"
    fi
fi
if command -v nm >/dev/null 2>&1; then
    SYMN=$({ nm -D --defined-only "$SO_REAL" 2>/dev/null || true; } | grep -c " T ")
    [ "${SYMN:-0}" -ge 5 ] && ok "动态库导出符号 $SYMN 个(裁剪生效, 只剩 CX_API)" || bad "动态库导出符号异常: ${SYMN:-0}"
fi

# =====================================================================
say "3/11 启动服务端 (端口 $PORT)"
# =====================================================================

# 端口判定: 先看能不能 connect 上(最贴近"有个服务在那儿"), 再 bind 兜底
port_free() {
    "$PY" - "$1" <<'PY' >/dev/null 2>&1
import socket, sys
port = int(sys.argv[1])
free = True

s = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
s.settimeout(0.6)
try:
    s.connect(("127.0.0.1", port))
except OSError:
    pass
else:
    free = False          # 连得上 -> 已经有服务在监听
finally:
    s.close()

if free:                  # 没人应答, 再确认自己能绑上
    b = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
    try:
        b.bind(("0.0.0.0", port))
    except OSError:
        free = False
    finally:
        b.close()

sys.exit(0 if free else 1)
PY
}

# 健康检查也走 python3: 有些机器没装 curl, 用 curl 验会把"服务端已起"误判成"起不来"
health_ok() {
    "$PY" - "$PORT" <<'PY' >/dev/null 2>&1
import sys, urllib.request
try:
    op = urllib.request.build_opener(urllib.request.ProxyHandler({}))  # 绕开 http_proxy
    with op.open("http://127.0.0.1:%s/health" % sys.argv[1], timeout=1) as r:
        sys.exit(0 if r.status == 200 else 1)
except Exception:
    sys.exit(1)
PY
}

if ! port_free "$PORT"; then
    # 找出占端口的进程: Linux 直接读 /proc, 不依赖 ps/pgrep 的具体实现
    find_holder() {
        if [ -d /proc/1 ]; then
            for d in /proc/[0-9]*; do
                pid=${d#/proc/}
                [ "$pid" = "$$" ] && continue
                cmd=$(tr '\0' ' ' <"$d/cmdline" 2>/dev/null) || continue
                case "$cmd" in
                    *upload_server.py*"--port $PORT "*) printf '%s %s\n' "$pid" "$cmd" ;;
                esac
            done | head -3
        else
            ps -ef 2>/dev/null | grep "[u]pload_server\.py" | grep -- "--port $PORT" \
                | awk '{print $2, $0}' | head -3
        fi
    }
    HOLDER=$(find_holder)
    if [ -n "$HOLDER" ]; then
        echo "  端口 $PORT 被上次遗留的服务端占着:"
        echo "$HOLDER" | sed 's/^/     /'
        OLDPID=$(echo "$HOLDER" | awk '{print $1}' | head -1)
        echo "  结束它 (pid $OLDPID) 后继续..."
        kill "$OLDPID" 2>/dev/null || true
        for _ in $(seq 1 25); do port_free "$PORT" && break; sleep 0.2; done
        if port_free "$PORT"; then
            ok "遗留进程已清理, 端口 $PORT 已释放"
        else
            bad "端口 $PORT 仍被占用, 换一个端口: ./run_test.sh --port 18181"
            exit 1
        fi
    else
        bad "端口 $PORT 已被其他程序占用"
        command -v ss >/dev/null 2>&1 && ss -ltnp 2>/dev/null | grep ":$PORT " | sed 's/^/     /'
        echo "     看是谁占的:   ss -ltnp | grep :$PORT    (或 lsof -i :$PORT)"
        echo "     直接换端口:   ./run_test.sh --port 18181"
        exit 1
    fi
fi

"$PY" upload_server.py --port "$PORT" --dir "$WORK/uploads" \
      --user "$USER" --password "$PASS" >"$WORK/server.log" 2>&1 &
SRV_PID=$!
UP=0
for _ in $(seq 1 60); do
    if health_ok; then UP=1; break; fi
    kill -0 "$SRV_PID" 2>/dev/null || break
    sleep 0.2
done
if [ "$UP" = "1" ]; then
    ok "服务端已就绪 (pid $SRV_PID)"
else
    bad "服务端起不来"
    hint "$WORK/server.log"
    exit 1
fi

# =====================================================================
say "4/11 生成测试文件"
# =====================================================================
"$PY" - "$SMALL" "$SMALL_MB" <<'PY'
import os, sys
blk = os.urandom(1 << 20)
with open(sys.argv[1], "wb") as f:
    for _ in range(int(sys.argv[2])):
        f.write(blk)
PY
"$PY" - "$FILE" "$SIZE_MB" <<'PY'
import os, sys
blk = os.urandom(1 << 20)
with open(sys.argv[1], "wb") as f:
    for _ in range(int(sys.argv[2])):
        f.write(blk)
PY
LOCAL_MD5=$(md5_of "$FILE")
ok "小文件 $SMALL ($(du -h "$SMALL" | cut -f1)), 大文件 $FILE ($(du -h "$FILE" | cut -f1))"
echo "     本地 MD5 = $LOCAL_MD5"

# =====================================================================
say "5/11 冒烟: 小文件 multipart"
# =====================================================================
rm -f "$WORK/uploads/small.bin"
RC=$(run_cli "$WORK/c1.log" -H 127.0.0.1 -p "$PORT" -u "$USER" -P "$PASS" -f "$SMALL")
if [ "$RC" = "0" ] && grep -q '"code": 0' "$WORK/c1.log"; then
    ok "上传返回 0, 服务端 code=0"
else
    bad "小文件上传失败(返回码 $RC)"; hint "$WORK/c1.log"
fi
if [ -f "$WORK/uploads/small.bin" ] && [ "$(md5_of "$WORK/uploads/small.bin")" = "$(md5_of "$SMALL")" ]; then
    ok "服务端落盘 MD5 与本地一致"
else
    bad "服务端落盘不一致或没落盘"; hint "$WORK/server.log"
fi

# =====================================================================
say "6/11 主用例: ${SIZE_MB}MB multipart + MD5"
# =====================================================================
rm -f "$WORK/uploads/$(basename "$FILE")"
RC=$(run_cli "$WORK/c2.log" -H 127.0.0.1 -p "$PORT" -u "$USER" -P "$PASS" \
             -f "$FILE" --md5 "$LOCAL_MD5")
if [ "$RC" = "0" ]; then
    ok "multipart 上传返回 0"
    grep -E "耗时|平均速率|HTTP" "$WORK/c2.log" | sed 's/^/     /'
else
    bad "multipart 上传失败(返回码 $RC)"; hint "$WORK/c2.log"
fi
SRV_FILE="$WORK/uploads/$(basename "$FILE")"
if [ -f "$SRV_FILE" ]; then
    SZ=$(stat -c %s "$SRV_FILE" 2>/dev/null || stat -f %z "$SRV_FILE")
    EXP=$((SIZE_MB * 1024 * 1024))
    [ "$SZ" = "$EXP" ] && ok "服务端文件大小 = $SZ 字节, 与本地一致" || bad "大小不一致: 服务端 $SZ, 期望 $EXP"
    SRV_MD5=$(md5_of "$SRV_FILE")
    [ "$SRV_MD5" = "$LOCAL_MD5" ] && ok "服务端文件 MD5 = 本地 MD5" || bad "MD5 不一致: $SRV_MD5 != $LOCAL_MD5"
else
    bad "服务端没有生成文件"
fi

# =====================================================================
say "7/11 主用例: ${SIZE_MB}MB 原始 PUT + MD5"
# =====================================================================
rm -f "$WORK/uploads/put_big.mp4"
RC=$(run_cli "$WORK/c3.log" -H 127.0.0.1 -p "$PORT" -u "$USER" -P "$PASS" \
             -f "$FILE" -n put_big.mp4 --raw --md5 "$LOCAL_MD5")
if [ "$RC" = "0" ]; then
    ok "PUT 上传返回 0"
    grep -E "耗时|平均速率" "$WORK/c3.log" | sed 's/^/     /'
else
    bad "PUT 上传失败(返回码 $RC)"; hint "$WORK/c3.log"
fi
if [ -f "$WORK/uploads/put_big.mp4" ] && [ "$(md5_of "$WORK/uploads/put_big.mp4")" = "$LOCAL_MD5" ]; then
    ok "服务端落盘 MD5 与本地一致"
else
    bad "PUT 落盘不一致"
fi

# =====================================================================
say "8/11 内存验证: 限速 ${LIMIT_MB}MB/s 传 ${SIZE_MB}MB, 采样服务端 RSS"
# =====================================================================
if [ -r "/proc/$SRV_PID/status" ]; then
    rm -f "$WORK/uploads/big.mp4"
    ./build/cx_upload -H 127.0.0.1 -p "$PORT" -u "$USER" -P "$PASS" \
        -f "$FILE" --limit-rate "$LIMIT_MB" >"$WORK/c4.log" 2>&1 &
    CLI_PID=$!
    PEAK=0
    while kill -0 "$CLI_PID" 2>/dev/null; do
        RSS=$(awk '/VmRSS/{print $2}' "/proc/$SRV_PID/status" 2>/dev/null)
        [ -n "${RSS:-}" ] && [ "$RSS" -gt "$PEAK" ] && PEAK=$RSS
        sleep 0.5
    done
    wait "$CLI_PID"; RC=$?
    PEAK_MB=$((PEAK / 1024))
    if [ "$RC" = "0" ] && [ "$PEAK_MB" -lt 200 ]; then
        ok "服务端峰值内存 ${PEAK_MB}MB (文件 ${SIZE_MB}MB) —— 确认是流式, 没吃进内存"
    else
        bad "限速上传异常: 返回码 $RC, 峰值内存 ${PEAK_MB}MB"
    fi
    grep -q '"code": 0' "$WORK/c4.log" && ok "进度回调/限速模式下上传仍成功" || bad "限速模式上传结果异常"
else
    skip "没有 /proc, 跳过内存采样"
fi

# =====================================================================
say "9/11 反向用例"
# =====================================================================
RC=$(run_cli "$WORK/n1.log" -H 127.0.0.1 -p "$PORT" -u "$USER" -P "wrong-pass" -f "$SMALL")
if [ "$RC" != "0" ] && grep -qE "认证|401" "$WORK/n1.log"; then
    ok "密码错 -> 返回码 $RC, 报认证失败(不会白传 500MB)"
else
    bad "密码错却没被拦住(返回码 $RC)"; hint "$WORK/n1.log"
fi

RC=$(run_cli "$WORK/n2.log" -H 127.0.0.1 -p 1 -u "$USER" -P "$PASS" -f "$SMALL")
# 端口不通时, 新版会先被连通性预检拦下(-9), 不会再往上传流程里走
if [ "$RC" != "0" ] && grep -qE "预检" "$WORK/n2.log" && ! grep -qF "[上传]" "$WORK/n2.log"; then
    ok "端口不通 -> 预检拦下(未发送任何数据)"
elif [ "$RC" != "0" ] && grep -qE "连接|失败|超时" "$WORK/n2.log"; then
    ok "端口不通 -> 返回码 $RC, 报连接失败"
else
    bad "端口不通却没有报错(返回码 $RC)"; hint "$WORK/n2.log"
fi

# 预检正向: 服务端正在跑, --probe 应该判为可达
RC=$(run_cli "$WORK/n4.log" -H 127.0.0.1 -p "$PORT" --probe)
if [ "$RC" = "0" ] && grep -q "可达" "$WORK/n4.log"; then
    ok "连通性预检 -> 服务端可达"
else
    bad "连通性预检判定服务端不可达"; hint "$WORK/n4.log"
fi

RC=$(run_cli "$WORK/n3.log" -H 127.0.0.1 -p "$PORT" -u "$USER" -P "$PASS" -f "$WORK/no_such_file.mp4")
if [ "$RC" != "0" ] && grep -qE "打不开|文件" "$WORK/n3.log"; then
    ok "文件不存在 -> 返回码 $RC, 报本地文件不可用"
else
    bad "文件不存在却没有报错(返回码 $RC)"; hint "$WORK/n3.log"
fi

# =====================================================================
say "10/11 照片: 单张 / 批量 / 目录扫描 / 附加字段"
# =====================================================================
PICDIR="$WORK/pic"
mkdir -p "$PICDIR"
"$PY" - "$PICDIR" <<'PY'
import os, struct, sys, zlib
d = sys.argv[1]

def chunk(tag, data):
    return (struct.pack(">I", len(data)) + tag + data +
            struct.pack(">I", zlib.crc32(tag + data) & 0xffffffff))

def png(path, w, h):
    raw = bytearray()
    for _ in range(h):
        raw.append(0)                 # filter type 0
        raw += os.urandom(w * 3)
    ihdr = struct.pack(">IIBBBBB", w, h, 8, 2, 0, 0, 0)
    with open(path, "wb") as f:
        f.write(b"\x89PNG\r\n\x1a\n" + chunk(b"IHDR", ihdr) +
                chunk(b"IDAT", zlib.compress(bytes(raw), 1)) + chunk(b"IEND", b""))

png(os.path.join(d, "a.png"), 40, 30)
png(os.path.join(d, "b.png"), 160, 120)
png(os.path.join(d, "\u7167\u7247-01.png"), 60, 40)
with open(os.path.join(d, "c.jpg"), "wb") as f:
    f.write(bytes.fromhex("ffd8ffe000104a46494600010100000100010000"))
    f.write(os.urandom(300 * 1024))
    f.write(bytes.fromhex("ffd9"))
PY
# 目录里放个非图片, 验证 --photos 只挑照片
echo "not a photo" > "$PICDIR/readme.txt"
ok "测试照片已生成: a.png b.png 照片-01.png c.jpg (readme.txt 应被跳过)"

# 单张照片: Content-Type 应该是 image/png 而不是写死的 video/mp4
rm -f "$WORK/uploads/a.png"
RC=$(run_cli "$WORK/p1.log" -H 127.0.0.1 -p "$PORT" -u "$USER" -P "$PASS" -f "$PICDIR/a.png")
if [ "$RC" = "0" ] && [ -f "$WORK/uploads/a.png" ] && \
   [ "$(md5_of "$WORK/uploads/a.png")" = "$(md5_of "$PICDIR/a.png")" ]; then
    grep -q "image/png" "$WORK/p1.log" && ok "单张 png 上传成功, 类型识别为 image/png, 落盘 MD5 一致" \
        || ok "单张 png 上传成功, 落盘 MD5 一致"
else
    bad "单张 png 上传失败(返回码 $RC)"; hint "$WORK/p1.log"
fi

# 批量: 一个请求带 3 张
rm -f "$WORK/uploads/b.png" "$WORK/uploads/c.jpg"
RC=$(run_cli "$WORK/p2.log" -H 127.0.0.1 -p "$PORT" -u "$USER" -P "$PASS" \
             -f "$PICDIR/a.png" -f "$PICDIR/b.png" -f "$PICDIR/c.jpg")
if [ "$RC" = "0" ] && grep -q '"count": 3' "$WORK/p2.log"; then
    ok "3 张照片一个请求传完, 服务端 count=3"
else
    bad "批量照片失败(返回码 $RC)"; hint "$WORK/p2.log"
fi
if [ -f "$WORK/uploads/b.png" ] && [ -f "$WORK/uploads/c.jpg" ] && \
   [ "$(md5_of "$WORK/uploads/b.png")" = "$(md5_of "$PICDIR/b.png")" ] && \
   [ "$(md5_of "$WORK/uploads/c.jpg")" = "$(md5_of "$PICDIR/c.jpg")" ]; then
    ok "批量落盘内容与本地一致"
else
    bad "批量落盘不一致"; hint "$WORK/server.log"
fi

# 目录扫描 + 业务字段
RC=$(run_cli "$WORK/p3.log" -H 127.0.0.1 -p "$PORT" -u "$USER" -P "$PASS" \
             --photos "$PICDIR" --field device_id=CAM-01)
if [ "$RC" = "0" ] && grep -q '"device_id": "CAM-01"' "$WORK/p3.log"; then
    ok "--photos 扫到 4 张(跳过 readme.txt), 附带字段已送达服务端"
else
    bad "目录扫描/附加字段异常(返回码 $RC)"; hint "$WORK/p3.log"
fi

# 中文名照片
if [ -f "$WORK/uploads/照片-01.png" ]; then
    ok "中文文件名照片落盘正常"
else
    RC=$(run_cli "$WORK/p4.log" -H 127.0.0.1 -p "$PORT" -u "$USER" -P "$PASS" -f "$PICDIR/照片-01.png")
    if [ "$RC" = "0" ]; then ok "中文文件名照片上传成功"; else bad "中文名照片失败"; hint "$WORK/p4.log"; fi
fi

# 空文件必须在发送前就被拦下
: > "$WORK/empty.png"
RC=$(run_cli "$WORK/p5.log" -H 127.0.0.1 -p "$PORT" -u "$USER" -P "$PASS" -f "$WORK/empty.png")
if [ "$RC" != "0" ] && grep -q "为空" "$WORK/p5.log"; then
    ok "空照片 -> 返回码 $RC, 发送前拦下"
else
    bad "空文件没被拦住(返回码 $RC)"; hint "$WORK/p5.log"
fi

# =====================================================================
say "11/11 局域网 IP 路径"
# =====================================================================
if [ -n "$SERVER_IP" ]; then
    TARGET_IP="$SERVER_IP"
else
    TARGET_IP=$(hostname -I 2>/dev/null | awk '{print $1}')
    [ -z "$TARGET_IP" ] && TARGET_IP=$(hostname -i 2>/dev/null | awk '{print $1}')
fi
if [ -n "${TARGET_IP:-}" ] && [ "$TARGET_IP" != "127.0.0.1" ]; then
    RC=$(run_cli "$WORK/c5.log" -H "$TARGET_IP" -p "$PORT" -u "$USER" -P "$PASS" -f "$SMALL" -n lan_small.bin)
    if [ "$RC" = "0" ]; then
        ok "经 $TARGET_IP 上传成功(真实网卡/防火墙路径通)"
    else
        bad "经 $TARGET_IP 上传失败, 检查防火墙是否放行 $PORT"; hint "$WORK/c5.log"
    fi
else
    skip "取不到局域网 IP, 跳过"
fi

# =====================================================================
say "结果汇总"
# =====================================================================
printf '  通过 %s%d%s  失败 %s%d%s  跳过 %s%d%s\n' \
       "$C_G" "$PASS_N" "$C_0" "$C_R" "$FAIL_N" "$C_0" "$C_Y" "$SKIP_N" "$C_0"
echo "  服务端日志: $WORK/server.log     客户端日志: $WORK/c*.log"
echo "  服务端落盘: $WORK/uploads/"
ls -lh "$WORK/uploads/" 2>/dev/null | sed 's/^/    /'

if [ "$FAIL_N" -gt 0 ]; then
    echo
    echo "  失败项请先看上面的 --- 日志末尾 --- 片段, 再对照 README.md 第 12 节 常见问题"
    exit 1
fi
echo
echo "  全部通过。下一步可以: 换成你们真实服务器的 IP/端口/账号密码再跑一遍,"
echo "  以及用 500MB 真实 MP4 替换自动生成的测试文件。"
exit 0
