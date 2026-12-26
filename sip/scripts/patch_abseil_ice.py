#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
把 abseil 的 absl/profiling/internal/periodic_sampler.cc 从 meson 构建里摘掉。

为什么
------
这套 Xuantie-900 GCC 14.3.0 编这个文件时会自己段错误:

    absl/profiling/internal/periodic_sampler.cc:53:1:
      internal compiler error: Segmentation fault

崩溃点在 cc1plus 的 __libc_free() 里, 是编译器内部堆被踩坏, 跟我们的代码无关,
换优化级别/单编重试都可能反复。与其跟编译器较劲, 不如看清这个文件有没有用。

结论: 在本工程里它是**死代码**
  * 整个 webrtc/ 目录没有任何地方引用 PeriodicSampler / absl/profiling;
  * abseil 内部也只有 periodic_sampler_test.cc / _benchmark.cc 用它,
    测试和 benchmark 都不参与本次构建。
它编进 libabsl_profiling.a 之后永远不会被链接进来。

真要是哪天有人用到, 链接期会直接报
    undefined reference to absl::...PeriodicSampler...
一眼就能看出来, 不会变成运行期的幽灵问题。

用法
----
    python3 patch_abseil_ice.py <abseil 源码根>/meson.build

幂等: 已经摘掉过会直接退出 0。
"""

import re
import sys

MARK = "# ABSEIL_ICE_DROPPED:"


def main() -> int:
    if len(sys.argv) != 2:
        print("用法: patch_abseil_ice.py <abseil 源码根>/meson.build", file=sys.stderr)
        return 2

    path = sys.argv[1]
    try:
        with open(path, "r", encoding="utf-8", newline="") as f:
            src = f.read()
    except OSError as e:
        print("X 读不到 %s: %s" % (path, e), file=sys.stderr)
        return 1

    # meson.build 里是 absl_profiling_sources = files(... 'xxx.cc', ...) 中的一行
    pat = re.compile(
        r"^([ \t]*)(['\"])absl/profiling/internal/periodic_sampler\.cc\2,?[ \t]*$",
        re.M,
    )
    if not pat.search(src):
        if MARK in src:
            print("  已经从构建里摘掉了, 跳过: %s" % path)
            return 0
        print("X 没找到 periodic_sampler.cc 那一行, meson.build 结构可能变了: %s" % path,
              file=sys.stderr)
        print("  手动看看: grep -n periodic_sampler %s" % path, file=sys.stderr)
        return 1

    src2 = pat.sub(
        lambda m: m.group(1) + MARK + " GCC14 编它就段错误, 且全工程无人引用",
        src,
        count=1,
    )
    with open(path, "w", encoding="utf-8", newline="") as f:
        f.write(src2)

    print("  + 已从 abseil 构建里摘掉 absl/profiling/internal/periodic_sampler.cc")
    print("      它在本工程里是死代码, 摘掉不影响链接")
    return 0


if __name__ == "__main__":
    sys.exit(main())
