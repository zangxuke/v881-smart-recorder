#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""量手机截图里视频画面的黑电平。

判断依据:
  编码器在 SPS VUI 里声明了 video_full_range=1 (0-255 全范围)。
  如果 ISP 实际给的是 limited (16-235), 那视频画面里最黑的地方
  不可能低于 16 —— 会卡在 16~24 一带, 表现为"暗部不死黑、像蒙了层灰"。
  如果最黑能压到 0~6, 说明数据确实是全范围, 声明没错, 问题在别处。
"""
import sys
import numpy as np
from PIL import Image


def luma(arr):
    return 0.299 * arr[:, :, 0] + 0.587 * arr[:, :, 1] + 0.114 * arr[:, :, 2]


def main(path):
    im = Image.open(path).convert("RGB")
    a = np.asarray(im).astype(np.float32)
    h, w, _ = a.shape
    print("图片 %s  %dx%d" % (path.split("\\")[-1], w, h))

    row_mean = luma(a).mean(axis=1)

    # 视频条带 = 行均值明显高于上下黑边的连续区间
    # 用"像素行标准差"更稳: 黑边几乎是纯色, 视频行方差大
    row_std = luma(a).std(axis=1)
    active = np.where(row_std > 8)[0]
    if len(active) == 0:
        print("  没找到有内容的区域")
        return
    y0, y1 = int(active[0]), int(active[-1])
    print("  有内容的行区间: y=%d..%d" % (y0, y1))

    # 去掉顶部状态栏/通知 (前 200 行) 再找最长连续段
    segs = []
    start = None
    for y in range(h):
        if row_std[y] > 8:
            if start is None:
                start = y
        else:
            if start is not None and y - start > 40:
                segs.append((start, y - 1))
            start = None
    if start is not None and h - start > 40:
        segs.append((start, h - 1))
    if not segs:
        print("  没找到连续的视频条带")
        return
    print("  连续条带: " + ", ".join("y=%d..%d" % s for s in segs))

    # 取最长的条带当作视频画面 (通知栏那一条通常较矮)
    vy0, vy1 = max(segs, key=lambda s: s[1] - s[0])
    print("  判定视频区域: y=%d..%d  (高 %d)" % (vy0, vy1, vy1 - vy0 + 1))

    vid = a[vy0:vy1 + 1, :, :]
    L = luma(vid)

    print("  --- 视频区域内亮度分布 ---")
    for p in (0.0, 0.1, 1, 5, 10, 50, 90, 99, 100):
        print("    %5.1f%% 分位: %.1f" % (p, float(np.percentile(L, p))))

    lo = float(np.percentile(L, 0.5))
    print("  --- 判定 ---")
    print("    视频最暗 0.5%% 分位 = %.1f" % lo)
    if lo < 8:
        print("    -> 黑电平能压到 0 附近, 数据是全范围, SPS 声明正确")
    elif 12 <= lo <= 30:
        print("    -> 黑电平卡在 %d 附近, 强烈提示 limited(16-235) 被当成 full 渲染" % int(lo))
        print("       (16/255 = 6.3%%, 表现为暗部发灰、对比度被压平)")
    else:
        print("    -> 说不准, 需要结合像素直方图看")

    # 顺带对比: 画面里的纯色区域 (大块平墙) 饱和度
    mx = vid.max(axis=2)
    mn = vid.min(axis=2)
    sat = np.where(mx > 0, (mx - mn) / np.maximum(mx, 1), 0)
    print("    平均饱和度 (max-min)/max = %.3f" % float(sat.mean()))


if __name__ == "__main__":
    for p in sys.argv[1:]:
        main(p)
        print()
