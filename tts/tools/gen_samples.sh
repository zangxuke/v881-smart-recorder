#!/usr/bin/env bash
# ============================================================================
#  用本项目自己重新生成 samples/audio/ 下那批示例音频 (wav + amr)
#
#  走的完全是库里的链路: txt -> edge 引擎合成 -> 16k PCM -> 降采样 8k
#  -> AMR-NB 落盘. 和 samples/audio/README.txt 里写的一致.
#
#  用法:  ./tools/gen_samples.sh            (默认用 edge 引擎)
#         ENGINE=espeak ./tools/gen_samples.sh   (纯离线, 声音是机械的)
# ============================================================================
set -u

cd "$(dirname "$0")/.." || exit 1

ENGINE="${ENGINE:-edge}"
OUT=samples/audio
TOOL=build/cx_tts_txt_test

make -s tools || { echo "构建失败"; exit 1; }
mkdir -p "$OUT"

gen() { # gen <名字> <txt> <speed>
    local name=$1
    local txt=$2
    local speed=$3

    printf '%-9s ' "$name"
    if "$TOOL" "$txt" "$OUT/$name.amr" --engine "$ENGINE" --speed "$speed" \
            --wav "$OUT/$name.wav" > /tmp/gen_$name.log 2>&1; then
        printf 'ok   %s\n' "$(grep -E '^RESULT ' /tmp/gen_$name.log | head -1)"
    else
        printf 'FAIL\n'
        sed -n '1,15p' /tmp/gen_$name.log | sed 's/^/    /'
        return 1
    fi
}

bad=0
gen zh      samples/zh.txt     0   || bad=$((bad + 1))
gen en      samples/en.txt     0   || bad=$((bad + 1))
gen mixed   samples/mixed.txt  0   || bad=$((bad + 1))
gen zh_gbk  samples/zh_gbk.txt 0   || bad=$((bad + 1))
gen zh_gb2312 samples/zh_gb2312.txt 0 || bad=$((bad + 1))
gen long    samples/long.txt   0   || bad=$((bad + 1))
gen zh_fast samples/zh.txt     60  || bad=$((bad + 1))
gen zh_slow samples/zh.txt     -40 || bad=$((bad + 1))

echo
if [ "$bad" -eq 0 ]; then
    echo "全部完成 -> $OUT/"
    ls -l "$OUT"/*.amr
else
    echo "有 $bad 个失败, 看上面的报错"
fi
exit "$bad"
