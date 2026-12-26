#!/bin/sh
# ============================================================================
#  无 root 权限安装 espeak-ng
#
#  原理: apt-get download 只下载 deb (不装), dpkg-deb -x 解包到自己目录,
#        再写一个 wrapper 设置 LD_LIBRARY_PATH / ESPEAK_DATA_PATH。
#        全程不碰系统目录, 不需要 sudo。
#
#  用法: sh tools/install_espeak_local.sh
#        装好后: ./build/cx_tts_txt_test samples/zh.txt -v \
#                    --engine ~/opt/espeak-ng/bin/espeak
# ============================================================================
set -u

PREFIX="${ESPEAK_PREFIX:-$HOME/opt/espeak-ng}"
BIN="$PREFIX/bin/espeak"
ROOT="$PREFIX/root"
DEBDIR="$PREFIX/deb"
TMPWAV="$PREFIX/.selfcheck.wav"
ERRTXT=""

say()  { printf '%s\n' "$*"; }
warn() { printf '警告: %s\n' "$*" >&2; }
die()  { printf '错误: %s\n' "$*" >&2; exit 1; }

# 试合成一句英文: 0=成功 (wav 非空); 失败时把引擎 stderr 留在 ERRTXT
try_en() {
    rm -f "$TMPWAV"
    ERRTXT=$(printf 'Hello, this is a test.\n' | "$BIN" -v en -w "$TMPWAV" --stdin 2>&1 >/dev/null)
    [ -s "$TMPWAV" ]
}

# 按给定的 ESPEAK_DATA_PATH 重写 wrapper
write_wrapper() {
    mkdir -p "$PREFIX/bin" || return 1
    cat > "$BIN" <<EOF
#!/bin/sh
# espeak-ng 本地版包装 (由 install_espeak_local.sh 生成)
LD_LIBRARY_PATH="$LIBDIR\${LD_LIBRARY_PATH:+:\$LD_LIBRARY_PATH}"
ESPEAK_DATA_PATH="$1"
export LD_LIBRARY_PATH ESPEAK_DATA_PATH
exec "$BINREAL" "\$@"
EOF
    chmod +x "$BIN" 2>/dev/null
}

# ---------------------------------------------------------------- 0. 已装?
if command -v espeak-ng >/dev/null 2>&1; then
    say "系统里已经有 espeak-ng: $(command -v espeak-ng)"
    say "直接用即可, 不需要本脚本。"
    exit 0
fi
if [ -x "$BIN" ] && try_en; then
    say "本地版已就绪且可用: $BIN"
    rm -f "$TMPWAV"
    say "用法: ./build/cx_tts_txt_test <in.txt> -v --engine $BIN"
    exit 0
fi
if [ -x "$BIN" ]; then
    warn "已有 $BIN 但自检失败, 重新生成包装脚本"
    rm -f "$TMPWAV"
fi

command -v apt-get  >/dev/null 2>&1 || die "不是 apt 系系统, 请手动装 espeak-ng"
command -v dpkg-deb >/dev/null 2>&1 || die "缺 dpkg-deb (dpkg 包)"

mkdir -p "$DEBDIR" "$ROOT" || die "无法创建 $PREFIX"

# ---------------------------------------------------------------- 1. 下载
if ls "$DEBDIR"/*.deb >/dev/null 2>&1; then
    say "== 复用已下载的 deb ($(ls "$DEBDIR"/*.deb | wc -l) 个)"
else
    # 不同发行版/版本里这几个包名不一样, 全都试一遍, 能下到哪个算哪个
    PKGS="espeak-ng espeak-ng-data libespeak-ng1 libespeak-ng1t64 libpcaudio0 libpcaudio0t64 libsonic0"
    say "== 下载 deb 到 $DEBDIR (不需要 root)"
    got=0
    cd "$DEBDIR" || die "无法进入 $DEBDIR"
    for p in $PKGS; do
        if apt-get download "$p" >/dev/null 2>&1; then
            say "   ok  $p"
            got=$((got + 1))
        fi
    done
    [ "$got" -gt 0 ] || die "一个包都没下载成功: 检查网络或 apt 源"
fi

# ---------------------------------------------------------------- 2. 解包
say "== 解包到 $ROOT"
n=0
cd "$DEBDIR" || die "无法进入 $DEBDIR"
for d in *.deb; do
    [ -f "$d" ] || continue
    dpkg-deb -x "$d" "$ROOT" || die "解包失败: $d"
    n=$((n + 1))
done
say "   ok  $n 个包"

# ---------------------------------------------------------------- 3. 定位
# 二进制: 优先按 deb 里的标准位置找, 退而求其次按名字找
BINREAL=$(find "$ROOT" -type f -path '*/usr/bin/espeak-ng' 2>/dev/null | head -1)
[ -n "${BINREAL:-}" ] || BINREAL=$(find "$ROOT" -type f -name 'espeak-ng' 2>/dev/null | head -1)
[ -n "${BINREAL:-}" ] || die "解包后找不到 espeak-ng 可执行文件"

LIBFILE=$(find "$ROOT" -type f -name 'libespeak-ng.so*' 2>/dev/null | head -1)
[ -n "${LIBFILE:-}" ] || die "解包后找不到 libespeak-ng.so (libespeak-ng1 没下到? 试 rm -rf $PREFIX 后重跑)"
LIBDIR=$(dirname "$LIBFILE")

# 数据目录: 必须用标志文件 phontab 反查。
# 注意 espeak-ng-data 包会把文档装到 usr/share/doc/espeak-ng-data,
# 目录名和真正的数据目录一模一样, 按名字 find 很容易先命中那个空壳。
PHONTAB=$(find "$ROOT" -type f -name 'phontab' 2>/dev/null | head -1)
[ -n "${PHONTAB:-}" ] || PHONTAB=$(find "$ROOT" -type f -name 'phondata' 2>/dev/null | head -1)
[ -n "${PHONTAB:-}" ] || PHONTAB=$(find "$ROOT" -type f -name 'en_dict'  2>/dev/null | head -1)
[ -n "${PHONTAB:-}" ] || die "解包后找不到 phontab/phondata (espeak-ng-data 没下到? 试 rm -rf $PREFIX 后重跑)"
DATADIR=$(dirname "$PHONTAB")
DATA_PARENT=$(dirname "$DATADIR")

# ---------------------------------------------------------------- 4. wrapper
# espeak-ng 会在 ESPEAK_DATA_PATH 后面再拼 "espeak-ng-data/",
# 所以正常应指向 *父目录*; 个别版本/发行版打包方式不同, 再退回 data 目录本身。
say "== 定位结果"
say "   引擎: $BINREAL"
say "   库  : $LIBDIR"
say "   数据: $DATADIR ($(ls "$DATADIR" 2>/dev/null | wc -l) 个文件)"
say "== 生成包装脚本"
write_wrapper "$DATA_PARENT" || die "写不了 $BIN"

if try_en; then
    say "   ok  ESPEAK_DATA_PATH=$DATA_PARENT"
else
    warn "父目录方式不行, 改试 data 目录本身"
    printf '  引擎报错: %s\n' "${ERRTXT:-无输出}" >&2
    write_wrapper "$DATADIR" || die "写不了 $BIN"
    if try_en; then
        say "   ok  ESPEAK_DATA_PATH=$DATADIR"
    else
        printf '  引擎报错: %s\n' "${ERRTXT:-无输出}" >&2
        die "两种 ESPEAK_DATA_PATH 都不行, 请把上面的报错发给我"
    fi
fi

# ---------------------------------------------------------------- 5. 验证
say "== 验证"
say "   $("$BIN" --version 2>&1 | head -1)"

zh_ok=0
for v in cmn zh zh-cn; do
    rm -f "$TMPWAV"
    if printf '%s\n' '测试中文语音。' | "$BIN" -v "$v" -w "$TMPWAV" --stdin >/dev/null 2>&1 \
       && [ -s "$TMPWAV" ]; then
        say "   ok  中文音色 -v $v ($(wc -c < "$TMPWAV") 字节 wav)"
        zh_ok=1
        break
    fi
done
if [ "$zh_ok" = 0 ]; then
    warn "中文音色不可用, 中文会按英文音色念(能出声但读法不对)"
    warn "多半是 espeak-ng-data 版本和 libespeak-ng 不匹配, 试删掉 $PREFIX 重跑本脚本"
fi
rm -f "$TMPWAV"

# ---------------------------------------------------------------- 6. 完成
say ""
say "装好了: $BIN"
say ""
say "用法 (注意 --engine 指向本地版):"
say "   ./build/cx_tts_txt_test samples/zh.txt -v --engine $BIN"
say "   ./build/cx_tts_txt_test samples/en.txt out/en.amr --speed 60 --engine $BIN"
say ""
say "嫌长可以加个 alias 到 ~/.bashrc:"
say "   alias cx-tts='./build/cx_tts_txt_test --engine $BIN'"
