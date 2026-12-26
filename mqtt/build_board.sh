#!/usr/bin/env bash
# ============================================================================
#  板端交叉编译封装: 自动找 riscv32-musl gcc + Tina SDK 里的 Paho, 出测试程序
#
#  用法 (编译机上):
#      bash build_board.sh          # 全量重编
#      bash build_board.sh fast     # 增量编
#
#  可选环境变量:
#      SDK_ROOT      Tina SDK 根, 默认 /opt/v881-sdk/tina-v861
#      CC           交叉 gcc, 给了就不自动探测
#      MPP_STAGING   staging_dir/target, 默认自动找
# ============================================================================
set -eu

ROOT=$(cd "$(dirname "$0")" && pwd)
SDK=${SDK_ROOT:-/opt/v881-sdk/tina-v861}

STAGING=${MPP_STAGING:-$SDK/out/v861/bga_foxpi/openwrt/staging_dir/target}
if [ ! -d "$STAGING/usr/lib" ]; then
    STAGING=$(ls -d "$SDK"/out/*/*/openwrt/staging_dir/target 2>/dev/null | head -1 || true)
fi
if [ -z "${STAGING:-}" ] || [ ! -d "$STAGING/usr/lib" ]; then
    echo "找不到 staging_dir/target (SDK_ROOT=$SDK)" >&2
    echo "用 MPP_STAGING=/path/to/openwrt/staging_dir/target 指定" >&2
    exit 1
fi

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

# Paho 优先用本模块随附的静态库 (带 OPENSSL, 同时支持 tcp:// 和 ssl://);
# SDK 的 libpaho-mqtt3c.so 通常是不带 SSL 的版本 (SSL 版叫 libpaho-mqtt3cs),
# 用它会让 MQTTS 报 MQTTCLIENT_SSL_NOT_SUPPORTED, 所以只作兜底。
# 先跑 bash build_paho.sh 生成静态库。
LOCAL_ROOT="$ROOT/third_party/paho-mqtt-c"
if [ -f "$LOCAL_ROOT/lib/libpaho-mqtt3c.a" ] && \
     [ -f "$LOCAL_ROOT/include/MQTTClient.h" ]; then
    PAHO_INC="-I$LOCAL_ROOT/include"
    PAHO_LIBDIR="-L$LOCAL_ROOT/lib"
    PAHO_LIBS="-lpaho-mqtt3c"      # 静态链接, 板上不用放 .so
    echo "Paho 来源: 本模块静态库 (third_party/paho-mqtt-c, 含 SSL)"
elif [ -f "$STAGING/usr/lib/libpaho-mqtt3cs.so" ]; then
    PAHO_INC="-I$STAGING/usr/include"
    PAHO_LIBDIR="-L$STAGING/usr/lib -Wl,-rpath,/usr/lib"
    PAHO_LIBS="-lpaho-mqtt3cs"     # SDK 的 SSL 版
    echo "Paho 来源: SDK staging_dir (libpaho-mqtt3cs, 含 SSL)"
else
    echo "没有可用的带 SSL 的 Paho: 本模块静态库未编, SDK 也没有 libpaho-mqtt3cs.so。" >&2
    echo "先在 $ROOT 下执行: bash build_paho.sh" >&2
    exit 1
fi

echo "CC      = $CC_BIN"
echo "STAGING = $STAGING"
echo "PAHO    = $PAHO_INC / $PAHO_LIBDIR / $PAHO_LIBS"
if [ -f "$STAGING/usr/include/alsa/asoundlib.h" ] && \
   [ -f "$STAGING/usr/lib/libasound.so" ]; then
    echo "ALSA    = $STAGING/usr/{include,lib} (麦克风音量可用)"
else
    echo "ALSA    = 未找到, cx_rec_ctl 音量接口将返回失败"
fi
if [ -f "$STAGING/usr/lib/libssl.so" ] && \
   [ -f "$STAGING/usr/lib/libcrypto.so" ]; then
    echo "OpenSSL = $STAGING/usr/{include,lib} (MQTTS 可用)"
else
    echo "OpenSSL = 未在 staging 找到 libssl/libcrypto (MQTTS 可能不可用)"
fi
echo

[ "${1:-}" = "fast" ] || make -C "$ROOT" clean

exec make -C "$ROOT" \
    CC="$CC_BIN" \
    PAHO_INC="$PAHO_INC" \
    PAHO_LIBDIR="$PAHO_LIBDIR" \
    PAHO_LIBS="$PAHO_LIBS" \
    MPP_STAGING="$STAGING"
