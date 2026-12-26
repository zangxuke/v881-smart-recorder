#!/usr/bin/env bash
# ============================================================================
#  cx_tts_file 端到端自测
#
#  没装 espeak-ng 也能跑: 用内置假引擎(正弦音)验证 "文本->PCM->AMR->wav" 链路;
#  装了 espeak-ng 时会额外验证语速差异(真的会读快/读慢).
#
#  用法: ./run_test.sh
# ============================================================================
set -u

cd "$(dirname "$0")" || exit 1

OUT=build/test
PASS=0
FAIL=0
TOOL=build/cx_tts_txt_test
PROBE=build/amr_probe

mkdir -p "$OUT"

c_red()   { printf '\033[31m%s\033[0m\n' "$*"; }
c_green() { printf '\033[32m%s\033[0m\n' "$*"; }

ok() {
    PASS=$((PASS + 1))
    printf '  \033[32mPASS\033[0m  %s\n' "$*"
}

bad() {
    FAIL=$((FAIL + 1))
    printf '  \033[31mFAIL\033[0m  %s\n' "$*"
    if [ -f "$OUT/last.log" ]; then
        sed -n '1,30p' "$OUT/last.log" | sed 's/^/        /'
    fi
}

need_eq() { # need_eq <说明> <期望> <实际>
    if [ "$2" = "$3" ]; then
        ok "$1"
    else
        bad "$1 (期望 [$2], 实际 [$3])"
    fi
}

# 取 RESULT 行里的字段
res() { # res <log> <key>
    grep -E '^RESULT ' "$1" 2>/dev/null | head -1 | tr ' ' '\n' | sed -n "s/^$2=//p"
}

# 数值大于判断: ngt <log> <key> <n> -> 回显 1/0
ngt() {
    local v
    v=$(res "$1" "$2")
    [ "${v:-0}" -gt "$3" ] && echo 1 || echo 0
}

# 跑一次转换, 回显退出码
gen() { # gen <in> <out> [args...]
    local in=$1
    local out=$2

    shift 2
    "$TOOL" "$in" "$out" "$@" > "$OUT/last.log" 2>&1
    echo $?
}

echo "== 0. 构建 =="
if ! make -s tools > "$OUT/build.log" 2>&1; then
    c_red "构建失败:"
    sed -n '1,40p' "$OUT/build.log"
    exit 1
fi
ok "make tools"

if [ ! -x "$TOOL" ] || [ ! -x "$PROBE" ]; then
    c_red "产物缺失: $TOOL / $PROBE"
    exit 1
fi

ENGINE=""
# 虚拟环境里的 python 优先 (PEP 668 下 edge-tts 一般装在这里)
PYPROBE=python3
[ -x .venv/bin/python ] && PYPROBE=.venv/bin/python
if "$PYPROBE" tools/edge_tts_bridge.py --probe >/dev/null 2>&1; then
    ENGINE="edge-tts"
elif command -v espeak-ng >/dev/null 2>&1; then
    ENGINE="espeak-ng"
elif command -v espeak >/dev/null 2>&1; then
    ENGINE="espeak"
fi
if [ -n "$ENGINE" ]; then
    echo "  检测到合成引擎: $ENGINE (会验证真实语速差异)"
else
    echo "  未检测到 edge-tts/espeak-ng -> 用内置假引擎(正弦音)验证链路"
    echo "  想听清中文: bash tools/setup_edge.sh"
fi

# ---------------------------------------------------------------------------
echo
echo "== 1. 编码 / 语言探测 =="
for f in zh en mixed zh_gbk zh_gb2312; do
    "$TOOL" "samples/$f.txt" --detect > "$OUT/detect_$f.log" 2>&1
    need_eq "探测 samples/$f.txt rc=0" 0 "$(res "$OUT/detect_$f.log" rc)"
done

need_eq "  中文 -> 语言=中文"   1 "$(res "$OUT/detect_zh.log" lang)"
need_eq "  中文 -> 编码=UTF-8" 1 "$(res "$OUT/detect_zh.log" enc)"
need_eq "  英文 -> 语言=英文"   2 "$(res "$OUT/detect_en.log" lang)"
need_eq "  混排 -> 中英混排"    3 "$(res "$OUT/detect_mixed.log" lang)"
need_eq "  GBK  -> 编码=GBK"    2 "$(res "$OUT/detect_zh_gbk.log" enc)"
need_eq "  GB2312 -> 编码=GB2312" 3 "$(res "$OUT/detect_zh_gb2312.log" enc)"

# ---------------------------------------------------------------------------
echo
echo "== 2. 中文 txt -> amr =="
rc=$(gen samples/zh.txt "$OUT/zh.amr")
need_eq "合成 rc=0" 0 "$rc"
need_eq "  有音频帧" 1 "$(ngt "$OUT/last.log" frames 0)"
need_eq "  至少 1 句" 1 "$(ngt "$OUT/last.log" utt 0)"
need_eq "  文件头 #!AMR" "#!AMR" "$(head -c 5 "$OUT/zh.amr")"
"$PROBE" "$OUT/zh.amr" > "$OUT/probe_zh.log" 2>&1
need_eq "  amr_probe 解码通过" 0 "$?"

# ---------------------------------------------------------------------------
echo
echo "== 3. 英文 txt -> amr =="
rc=$(gen samples/en.txt "$OUT/en.amr")
need_eq "合成 rc=0" 0 "$rc"
need_eq "  有音频帧" 1 "$(ngt "$OUT/last.log" frames 0)"
"$PROBE" "$OUT/en.amr" > "$OUT/probe_en.log" 2>&1
need_eq "  amr_probe 解码通过" 0 "$?"

# ---------------------------------------------------------------------------
echo
echo "== 4. 中英混排 =="
rc=$(gen samples/mixed.txt "$OUT/mixed.amr")
need_eq "合成 rc=0" 0 "$rc"
need_eq "  有音频帧" 1 "$(ngt "$OUT/last.log" frames 0)"
"$PROBE" "$OUT/mixed.amr" > "$OUT/probe_mixed.log" 2>&1
need_eq "  amr_probe 解码通过" 0 "$?"

# ---------------------------------------------------------------------------
echo
echo "== 5. GB2312 / GBK 输入 =="
rc=$(gen samples/zh_gb2312.txt "$OUT/gb2312.amr")
need_eq "GB2312 合成 rc=0" 0 "$rc"
need_eq "  编码识别为 GB2312" 3 "$(res "$OUT/last.log" enc)"
need_eq "  有音频帧" 1 "$(ngt "$OUT/last.log" frames 0)"

rc=$(gen samples/zh_gbk.txt "$OUT/gbk.amr")
need_eq "GBK 合成 rc=0" 0 "$rc"
need_eq "  编码识别为 GBK" 2 "$(res "$OUT/last.log" enc)"
need_eq "  有音频帧" 1 "$(ngt "$OUT/last.log" frames 0)"

rc=$(gen samples/zh_gb2312.txt "$OUT/gb2312_force.amr" --enc gb2312)
need_eq "强制 --enc gb2312 rc=0" 0 "$rc"
need_eq "  有音频帧" 1 "$(ngt "$OUT/last.log" frames 0)"

# ---------------------------------------------------------------------------
echo
echo "== 6. 长文档流式处理 =="
rc=$(gen samples/long.txt "$OUT/long.amr")
need_eq "合成 rc=0" 0 "$rc"
long_utt=$(res "$OUT/last.log" utt)
need_eq "  按标点切出多句(>20)" 1 "$([ "${long_utt:-0}" -gt 20 ] && echo 1 || echo 0)"
"$PROBE" "$OUT/long.amr" > "$OUT/probe_long.log" 2>&1
need_eq "  amr_probe 解码通过" 0 "$?"

# ---------------------------------------------------------------------------
echo
echo "== 7. amr -> wav 导出 =="
rc=$(gen samples/zh.txt "$OUT/zh2.amr" --wav "$OUT/zh.wav")
need_eq "导出 rc=0" 0 "$rc"
need_eq "  wav 头 RIFF" "RIFF" "$(head -c 4 "$OUT/zh.wav")"
need_eq "  wav 头 WAVE" "WAVE" "$(dd if="$OUT/zh.wav" bs=1 skip=8 count=4 2>/dev/null)"

# ---------------------------------------------------------------------------
echo
echo "== 8. 反向用例 =="
rc=$(gen "$OUT/no_such_file.txt" "$OUT/x.amr")
need_eq "输入不存在 -> 退出码 1" 1 "$rc"
need_eq "  错误码 -2" -2 "$(res "$OUT/last.log" rc)"

: > "$OUT/empty.txt"
rc=$(gen "$OUT/empty.txt" "$OUT/x.amr")
need_eq "空文件 -> 退出码 1" 1 "$rc"
need_eq "  错误码 -3" -3 "$(res "$OUT/last.log" rc)"

rc=$(gen samples/zh.txt "/nonexistent_dir_$$/x.amr")
need_eq "输出目录不存在 -> 退出码 1" 1 "$rc"
need_eq "  错误码 -4" -4 "$(res "$OUT/last.log" rc)"

LONGPATH="/tmp/$(head -c 600 /dev/zero | tr '\0' 'a').amr"
"$TOOL" samples/zh.txt "$LONGPATH" > "$OUT/last.log" 2>&1
rc=$?
need_eq "超长路径 -> 退出码 1" 1 "$rc"
need_eq "  错误码 -6" -6 "$(res "$OUT/last.log" rc)"
rm -f "$LONGPATH" 2>/dev/null

# ---------------------------------------------------------------------------
echo
echo "== 9. 引擎相关 =="
if [ -z "$ENGINE" ]; then
    "$TOOL" samples/zh.txt "$OUT/x.amr" --no-stub > "$OUT/last.log" 2>&1
    rc=$?
    need_eq "没装引擎 + --no-stub -> 退出码 1" 1 "$rc"
    need_eq "  错误码 -11" -11 "$(res "$OUT/last.log" rc)"
else
    gen samples/zh.txt "$OUT/fast.amr" --speed 80 > /dev/null
    fast_frames=$(res "$OUT/last.log" frames)
    gen samples/zh.txt "$OUT/slow.amr" --speed -80 > /dev/null
    slow_frames=$(res "$OUT/last.log" frames)
    echo "  语速 +80% -> ${fast_frames:-?} 帧; 语速 -80% -> ${slow_frames:-?} 帧"
    need_eq "语速越快帧数越少" 1 "$([ "${fast_frames:-0}" -lt "${slow_frames:-0}" ] && echo 1 || echo 0)"
fi

# ---------------------------------------------------------------------------
echo
echo "== 10. 句间静音 =="
gen samples/zh.txt "$OUT/gap0.amr" --gap 0 > /dev/null
f0=$(res "$OUT/last.log" frames)
gen samples/zh.txt "$OUT/gap400.amr" --gap 400 > /dev/null
f1=$(res "$OUT/last.log" frames)
echo "  gap=0 -> ${f0:-?} 帧; gap=400 -> ${f1:-?} 帧"
need_eq "加静音后帧数变多" 1 "$([ "${f1:-0}" -gt "${f0:-0}" ] && echo 1 || echo 0)"

# ---------------------------------------------------------------------------
echo
if [ "$FAIL" -eq 0 ]; then
    c_green "全部通过: $PASS 项"
    exit 0
fi
c_red "通过 $PASS 项, 失败 $FAIL 项"
exit 1
