#!/usr/bin/env bash
# ============================================================================
#  一次装好 edge-tts (中文能听懂的那条路)
#
#  Debian/Ubuntu 从 12 起不让往系统 Python 里装第三方包 (PEP 668, 报
#  "externally-managed-environment"). 正确做法是给本项目单开一个虚拟环境,
#  不碰系统 Python, 也不需要 root.
#
#  用法:  ./tools/setup_edge.sh
#         PYTHON=python3.11 ./tools/setup_edge.sh     # 指定解释器
#         MIRROR=1 ./tools/setup_edge.sh              # 只用国内镜像
# ============================================================================
set -u

cd "$(dirname "$0")/.." || exit 1

PY="${PYTHON:-python3}"
VENV=".venv"
VPY="$VENV/bin/python"

say() { printf '%s\n' "$*"; }
die() { printf '\033[31m%s\033[0m\n' "$*"; exit 1; }

command -v "$PY" >/dev/null 2>&1 || die "找不到 $PY. 先装 python3: sudo apt install python3"
"$PY" -c 'import sys; sys.exit(0 if sys.version_info >= (3, 7) else 1)' \
    || die "$PY 版本太老, edge-tts 需要 3.7+"

# ---------------------------------------------------------------- 虚拟环境
if [ -x "$VPY" ]; then
    say "== 虚拟环境已存在: $VENV ($("$VPY" -V 2>&1))"
else
    say "== 创建虚拟环境: $VENV"
    if ! "$PY" -m venv "$VENV" 2>/tmp/cx_venv_err.$$; then
        sed -n '1,6p' /tmp/cx_venv_err.$$
        rm -f /tmp/cx_venv_err.$$
        die "建 venv 失败. 两个办法:
  1) 装 venv 支持后重跑本脚本 (推荐, 干净):
         sudo apt install python3-venv
  2) 没有 root 时的兜底 (只装到 ~/.local, 不碰系统包):
         python3 -m pip install --user --break-system-packages edge-tts
     装完库会直接用 PATH 里的 python3, 不用改任何配置."
    fi
    rm -f /tmp/cx_venv_err.$$
fi

# ---------------------------------------------------------------- 装包
say "== 安装 edge-tts"
PYPI_DEFAULT="https://pypi.org/simple"
PYPI_CN="https://pypi.tuna.tsinghua.edu.cn/simple"

install_from() { # install_from <index>
    "$VPY" -m pip install --disable-pip-version-check -q -i "$1" edge-tts
}

ok=0
if [ "${MIRROR:-0}" = "1" ]; then
    say "   用镜像: $PYPI_CN"
    install_from "$PYPI_CN" && ok=1
else
    say "   先试官方源, 慢/超时再换清华镜像"
    install_from "$PYPI_DEFAULT" && ok=1
    if [ "$ok" -eq 0 ]; then
        say "   官方源不行, 换镜像: $PYPI_CN"
        install_from "$PYPI_CN" && ok=1
    fi
fi
[ "$ok" -eq 1 ] || die "装不上. 要么没网, 要么 pypi 被墙. 建议:
    MIRROR=1 ./tools/setup_edge.sh"

# ---------------------------------------------------------------- 自检
say "== 自检"
if "$VPY" tools/edge_tts_bridge.py --probe; then
    say "   edge-tts: OK"
else
    die "edge-tts 装了但依赖不全 (看上面提示, 一般是缺 mp3 解码器)"
fi

if command -v ffmpeg >/dev/null 2>&1; then
    say "   ffmpeg  : OK ($(command -v ffmpeg))"
elif command -v mpg123 >/dev/null 2>&1; then
    say "   mpg123 : OK"
else
    say "   mp3 解码: 缺 ffmpeg, 用 pip 装一个纯 python 的兜底"
    "$VPY" -m pip install --disable-pip-version-check -q miniaudio \
        && say "   miniaudio: OK"
    if ! "$VPY" tools/edge_tts_bridge.py --probe >/dev/null 2>&1; then
        say "   还能装 ffmpeg 更好: sudo apt install ffmpeg"
    fi
fi

# ---------------------------------------------------------------- 实际合成一句
say "== 试合成一句"
if "$VPY" tools/edge_tts_bridge.py --text "中文测试，一二三。" \
        --out /tmp/cx_edge_check.wav >/dev/null 2>&1 \
        && [ -s /tmp/cx_edge_check.wav ]; then
    say "   成功, 产出 $(stat -c %s /tmp/cx_edge_check.wav 2>/dev/null) 字节 wav"
    rm -f /tmp/cx_edge_check.wav
else
    die "合成失败: 网络到不了微软的接口. 换个网络/代理再试,
或者用 CX_TTS_ENGINE=espeak 走离线引擎 (中文听不清字)."
fi

say ""
say "好了. 之后直接跑就行, 库会自动用 $VENV 里的 python:"
say "    make && ./build/cx_tts_txt_test samples/zh.txt out.amr -v"
say "日志里要看到 engine=edge-tts"
