#!/usr/bin/env bash
# ============================================================================
#  把随模块附带的 Paho 1.3.13 源码交叉编译成 RISC-V 静态库
#
#  用法 (编译机上):
#      bash build_paho.sh            # 全量
#      CC=/path/gcc bash build_paho.sh
#      SDK_ROOT=/path/to/sdk bash build_paho.sh
#
#  产物:
#      third_party/paho-mqtt-c/lib/libpaho-mqtt3c.a   (含 SSL 的同步客户端)
#      third_party/paho-mqtt-c/include/*.h
#
#  说明: 编同步客户端 (libpaho-mqtt3c) + SSLSocket.c (-DOPENSSL)，
#        因此同一个库既支持 tcp:// 明文也支持 ssl:// / mqtts:// TLS。
#        链接时需加 -lssl -lcrypto (见 build_board.sh)。
#        编成静态库链进 cx_mqtt_test，板上只需系统已有 libssl.so.1.1/
#        libcrypto.so.1.1 (SDK 默认 rootfs 已带)。
# ============================================================================
set -eu

ROOT=$(cd "$(dirname "$0")" && pwd)
SDK=${SDK_ROOT:-/opt/v881-sdk/tina-v861}
SRC="$ROOT/third_party/paho-mqtt-c/src"
OUT="$ROOT/third_party/paho-mqtt-c/lib"
INC="$ROOT/third_party/paho-mqtt-c/include"
BLD="$ROOT/third_party/paho-mqtt-c/build"

if [ ! -f "$SRC/MQTTClient.c" ]; then
    echo "找不到 Paho 源码: $SRC/MQTTClient.c" >&2
    exit 1
fi

# ---- 交叉 gcc: 与 build_board.sh 同一套探测逻辑 ----
CC_BIN=${CC:-}
if [ -z "$CC_BIN" ]; then
    for c in "$SDK"/out/*/*/openwrt/staging_dir/toolchain/bin/riscv32-unknown-linux-musl-gcc \
             "$SDK"/prebuilt/rootfsbuilt/riscv/*/bin/riscv32-unknown-linux-musl-gcc; do
        if [ -x "$c" ]; then CC_BIN=$c; break; fi
    done
fi
if [ -z "${CC_BIN:-}" ] || [ ! -x "$CC_BIN" ]; then
    echo "找不到 riscv32-unknown-linux-musl-gcc, 用 CC=/path/to/gcc 指定" >&2
    exit 1
fi
AR_BIN=$(dirname "$CC_BIN")/riscv32-unknown-linux-musl-ar
if [ ! -x "$AR_BIN" ]; then
    AR_BIN=$(command -v ar)
fi

echo "CC  = $CC_BIN"
echo "AR  = $AR_BIN"
echo "SRC = $SRC"
echo

rm -rf "$BLD" "$OUT" "$INC"
mkdir -p "$BLD" "$OUT" "$INC"

# Paho 的 MQTTClient.c 会 include 生成的 VersionInfo.h
cat > "$BLD/VersionInfo.h" <<'EOF'
#ifndef VERSIONINFO_H
#define VERSIONINFO_H
#define BUILD_TIMESTAMP "2026-12-04"
#define CLIENT_VERSION  "1.3.13"
#endif
EOF

# OpenSSL 路径: 优先 SDK staging, 找不到就靠交叉 gcc 默认 sysroot
SSL_INC=""
for d in "$SDK"/out/*/*/openwrt/staging_dir/target/usr; do
    if [ -f "$d/include/openssl/ssl.h" ] && [ -f "$d/lib/libssl.so" ]; then
        SSL_INC="-I$d/include"
        echo "OpenSSL: $d"
        break
    fi
done
if [ -z "$SSL_INC" ]; then
    echo "警告: 未在 SDK staging 找到 openssl/ssl.h, 依赖交叉 gcc 默认 sysroot" >&2
fi

# 同步客户端源文件 = src 下所有 .c 减去 async / version (保留 SSLSocket.c)
skip="MQTTAsync.c MQTTAsyncUtils.c MQTTVersion.c"
objs=""
for f in "$SRC"/*.c; do
    base=$(basename "$f")
    case " $skip " in
        *" $base "*) continue ;;
    esac
    o="$BLD/${base%.c}.o"
    echo "  CC $base"
    "$CC_BIN" -O2 -Os -fPIC -Wall -D_GNU_SOURCE -DPAHO_MQTT_EXPORTS=1 -DOPENSSL \
        $SSL_INC -I"$SRC" -I"$BLD" -c "$f" -o "$o"
    objs="$objs $o"
done
echo "  (已编入 SSLSocket.c, -DOPENSSL)"

echo "  AR libpaho-mqtt3c.a"
"$AR_BIN" rcs "$OUT/libpaho-mqtt3c.a" $objs

# 同步客户端需要的公开头
for h in MQTTClient.h MQTTClientPersistence.h MQTTExportDeclarations.h \
         MQTTProperties.h MQTTReasonCodes.h MQTTSubscribeOpts.h; do
    cp "$SRC/$h" "$INC/$h"
done

echo
echo "完成: $OUT/libpaho-mqtt3c.a"
echo "      $INC/"
