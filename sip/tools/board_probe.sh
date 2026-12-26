#!/bin/sh
# board_probe.sh - FoxPi 1Pro (Allwinner V881 / Tina Linux) 环境体检
# 用法：拷到板子上 sh board_probe.sh  （不需要 root，不修改任何东西）
# 目的：在写 SIP 库之前，把交叉编译和音频通路的前提条件确认清楚。

OUT="probe_$(date +%Y%m%d_%H%M%S).txt"

sec() { echo; echo "===== $1 ====="; }
have() { command -v "$1" >/dev/null 2>&1; }

run_probe() {

sec "系统"
uname -a
[ -f /etc/os-release ] && cat /etc/os-release
[ -f /etc/openwrt_release ] && cat /etc/openwrt_release

sec "CPU"
grep -E 'processor|model name|hart|isa|mmu|fpu|uarch' /proc/cpuinfo 2>/dev/null | head -20
echo "-- 核数: $(grep -c ^processor /proc/cpuinfo 2>/dev/null)"
have nproc && echo "-- nproc: $(nproc)"

sec "内存"
grep -E 'MemTotal|MemFree|MemAvailable|SwapTotal' /proc/meminfo

sec "存储"
df -h / /tmp /mnt/extsd 2>/dev/null

sec "libc / 动态链接器"
LIBC="unknown"
if ls /lib/ld-musl-* >/dev/null 2>&1 || ls /lib/ld-musl-*.so.1 >/dev/null 2>&1; then
    LIBC="musl"
elif ls /lib/ld-linux-* >/dev/null 2>&1; then
    LIBC="glibc"
elif ls /lib64/ld-linux-* >/dev/null 2>&1; then
    LIBC="glibc"
fi
echo "-- 判定: $LIBC"
ls -l /lib/ld-* /lib64/ld-* 2>/dev/null
have ldd && ldd --version 2>&1 | head -2

sec "板端编译环境（有则可在板上直接编，无则必须交叉编译）"
for t in gcc cc make cmake pkg-config git python3; do
    if have $t; then
        printf -- "-- %-10s %s\n" "$t" "$(command -v $t)"
    else
        printf -- "-- %-10s 缺失\n" "$t"
    fi
done
have gcc && gcc -dumpmachine 2>/dev/null && gcc -dumpversion 2>/dev/null

sec "音频：ALSA 设备"
have arecord && arecord -l 2>&1 | head -20
have aplay   && aplay -l   2>&1 | head -20
echo "-- /dev/snd:"; ls -l /dev/snd 2>/dev/null
echo "-- /proc/asound/cards:"; cat /proc/asound/cards 2>/dev/null

sec "音频：采集能力"
have arecord && {
    arecord -D hw:0,0 -f S16_LE -r 16000 -c 1 -d 1 /tmp/probe_mic.wav 2>&1 | tail -3
    ls -l /tmp/probe_mic.wav 2>/dev/null
    echo "-- 采集文件大小（16k/16bit/mono 1 秒应约 32KB）"
}

sec "音频：codec 混音器"
have amixer && amixer contents 2>&1 | head -40

sec "网络"
have ip && { ip -o addr 2>/dev/null; }
have ethtool && ethtool eth0 2>/dev/null | grep -E 'Speed|Duplex|Link detected'

sec "内核模块 / 设备"
lsmod 2>/dev/null | head -20
ls /dev/video* /dev/i2c-* 2>/dev/null | head

sec "结论"
echo "libc            : $LIBC"
if have gcc; then
    echo "编译方式        : 板上可编译（也可交叉编译）"
else
    echo "编译方式        : 必须交叉编译（板端无 gcc）"
fi
if [ -f /proc/asound/cards ]; then
    echo "音频            : ALSA 可用"
else
    echo "音频            : 未见 /proc/asound，需确认内核是否使能 sunxi-codec + ALSA"
fi
echo "内存            : $(grep MemAvailable /proc/meminfo | awk '{printf "%.0f MB 可用", $2/1024}')"

echo
echo "报告已保存到: $(pwd)/$OUT"
echo "把这份文件拷回主机（或直接贴出来），我据此生成交叉编译与音频绑定的配置。"
}

run_probe 2>&1 | tee "$OUT"
echo "完成，报告: $(pwd)/$OUT"
