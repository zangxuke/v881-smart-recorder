#!/usr/bin/env python3
"""分析 webrtc_aec 模块 dump 出来的 (render, capture) 成对 PCM。

文件格式 (由 scripts/aec_patch/aec.cpp: webrtc_aec_dump_block() 写):
    S16LE, 8kHz, 交错双声道
    ch0 (L) = render  —— 送进 ProcessReverseStream 的参考(即远端过来的声音)
    ch1 (R) = capture —— 送进 ProcessStream 的麦克风采集(尚未做 AEC)

用法:
    python scripts/analyze_aec_dump.py aecdump.pcm
    python scripts/analyze_aec_dump.py aecdump.pcm --win 1.0 --maxlag 0.5 --csv dly.csv

输出: 每个窗口的"参考→采集"最佳对齐延迟(ms)、相关系数、两路 RMS。
判据:
    - 延迟列基本恒定  → 参考时间轴是对的，问题在 AEC3 收敛/发散策略
    - 延迟列在跳/单调漂 → 参考与播放错位，调 AEC 参数无用，得改对齐方式
"""

import argparse
import sys

import numpy as np


def load_pairs(path):
    raw = np.fromfile(path, dtype="<i2")
    if raw.size < 4:
        sys.exit(f"{path}: 文件太小 ({raw.size} 个样本)")
    if raw.size % 2:
        raw = raw[:-1]
    fr = raw.reshape(-1, 2).astype(np.float32) / 32768.0
    return fr[:, 0], fr[:, 1]


def xcorr_lag(ref, cap, maxlag, srate):
    """返回 (lag_ms, peak_coef)。peak_coef 是归一化互相关的峰值。"""
    n = len(ref)
    size = 1
    while size < 2 * n:
        size <<= 1
    # 直接用 FFT 做互相关: r[k] = sum ref[i] * cap[i+k]
    fr = np.fft.rfft(ref, size)
    fc = np.fft.rfft(cap, size)
    cc = np.fft.irfft(fr.conj() * fc, size)
    # 取正 lag 段 [0, maxlag]，外加负 lag 段尾部
    ml = min(int(maxlag * srate), n - 1)
    head = cc[: ml + 1]
    tail = cc[size - ml:]
    seg = np.concatenate([tail, head])
    idx = int(np.argmax(np.abs(seg)))
    lag = idx - ml
    peak = float(np.abs(seg[idx]))

    # 归一化: 用两路能量，便于跨窗口比较
    denom = np.sqrt(np.sum(ref * ref) * np.sum(cap * cap)) + 1e-12
    return lag * 1000.0 / srate, peak / denom


def rms_db(x):
    e = float(np.mean(np.square(x)))
    return 10.0 * np.log10(e + 1e-12)


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("pcm")
    ap.add_argument("--srate", type=int, default=8000)
    ap.add_argument("--win", type=float, default=1.0, help="分析窗口秒数")
    ap.add_argument("--maxlag", type=float, default=0.5, help="最大搜索延迟秒数")
    ap.add_argument("--minref", type=float, default=-45.0,
                    help="参考 RMS 低于该 dBFS 时跳过(远端静音，算不出延迟)")
    ap.add_argument("--csv", help="把逐窗结果写成 csv")
    a = ap.parse_args()

    ref, cap = load_pairs(a.pcm)
    dur = len(ref) / a.srate
    print(f"文件 {a.pcm}: {len(ref)} 样本 = {dur:.2f}s @{a.srate}Hz")
    print(f"整体 rms: render {rms_db(ref):.1f} dBFS, capture {rms_db(cap):.1f} dBFS")

    w = max(1, int(a.win * a.srate))
    rows = []
    print()
    print(" 时间(s)   ref(dB)  cap(dB)  延迟(ms)  相关   判定")
    print("-" * 58)
    for i in range(0, len(ref) - w + 1, w):
        r = ref[i:i + w]
        c = cap[i:i + w]
        rr, cc_ = rms_db(r), rms_db(c)
        t0 = i / a.srate
        if rr < a.minref:
            print(f"{t0:7.1f}   {rr:7.1f}  {cc_:7.1f}      -       -    远端静音")
            continue
        lag, peak = xcorr_lag(r, c, a.maxlag, a.srate)
        rows.append((t0, rr, cc_, lag, peak))
        flag = "ok" if peak > 0.3 else "弱相关"
        print(f"{t0:7.1f}   {rr:7.1f}  {cc_:7.1f}   {lag:7.1f}  {peak:5.2f}   {flag}")

    if not rows:
        print("\n没有有效窗口 —— 远端全程静音，这次录音不能用。")
        return

    lags = np.array([r[3] for r in rows])
    peaks = np.array([r[4] for r in rows])
    strong = lags[peaks > 0.3]
    print()
    print(f"有效窗口 {len(rows)} 个，其中相关>0.3 的 {len(strong)} 个")
    if len(strong):
        print(f"延迟: 中位 {np.median(strong):.1f}ms  "
              f"均值 {strong.mean():.1f}ms  标准差 {strong.std():.1f}ms  "
              f"范围 {strong.min():.1f}~{strong.max():.1f}ms")
        d = np.diff(strong)
        if len(d):
            big = np.sum(np.abs(d) > 5.0)
            print(f"相邻窗口延迟跳变>5ms 的次数: {big} / {len(d)}   "
                  f"累计漂移 {strong[-1] - strong[0]:+.1f}ms")
            if big <= max(1, len(d) // 10):
                print("→ 延迟稳定: 参考时间轴正确，问题在 AEC3 收敛/发散策略")
            else:
                print("→ 延迟在跳/漂: 参考与播放错位，调 AEC 参数无效，须改对齐方式")
    else:
        print("相关系数都很低 —— 采集里几乎没有参考成分(或几乎无回声)。")

    if a.csv:
        with open(a.csv, "w", encoding="utf-8") as f:
            f.write("t,ref_db,cap_db,lag_ms,peak\n")
            for t, rr, cc_, lag, peak in rows:
                f.write(f"{t:.2f},{rr:.2f},{cc_:.2f},{lag:.2f},{peak:.4f}\n")
        print(f"逐窗结果已写入 {a.csv}")


if __name__ == "__main__":
    main()
