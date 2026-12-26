#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
给 webrtc 的公共头补 #include <cstdint>。

背景
----
GCC 13 起 libstdc++ 逐步去掉了头文件之间那些"顺带"的传递 include。webrtc 1.3 是
2022 年的代码, 好几个公共头用了 int64_t / uint32_t 却只 include
<stddef.h> / <stdio.h> / <string>, 靠 <string> 顺带把 <cstdint> 带进来。
在 Xuantie GCC 14.3.0 上就报:

    rtc_base/system/file_wrapper.h:86:21: error: 'int64_t' has not been declared

为什么必须在头文件上治本
------------------------
file_wrapper.h 不是内部文件 —— modules/audio_processing/include/audio_processing.h
第 37 行就 include 了它。也就是说**任何**链接这个库的下游代码 (baresip 的
webrtc_aec 模块就是) 在 GCC 13+ 上都会编不过。

给某一个工程加 -include cstdint 只能糊住那一处; 上游代码自己缺 include,
就改上游代码。这个改动提交给上游也是同样的一行。

用法
----
    python3 patch_webrtc_stdint.py <file.h> [<file.h> ...]

幂等: 已经 include 了 <cstdint> / <stdint.h> 的直接跳过。
"""

import re
import sys

STDINT = re.compile(r"#\s*include\s*[<\"](?:cstdint|stdint\.h|inttypes\.h|cinttypes)[>\"]")
SYS_INC = re.compile(r"^([ \t]*#\s*include[ \t]*<[^>\n]+>[^\n]*)$", re.M)
ANY_INC = re.compile(r"^([ \t]*#\s*include[ \t]*\"[^\"\n]+\"[^\n]*)$", re.M)


def patch(path: str) -> int:
    try:
        with open(path, "r", encoding="utf-8", newline="") as f:
            src = f.read()
    except OSError as e:
        print("  ! 读不到 %s: %s" % (path, e), file=sys.stderr)
        return 0        # 文件不在不算错, 上游版本变了可能是这个原因

    if STDINT.search(src):
        print("  = 已有 <cstdint>: %s" % path)
        return 0

    m = SYS_INC.search(src) or ANY_INC.search(src)
    if not m:
        print("  X %s 里连一个 #include 都没有, 不敢乱插" % path, file=sys.stderr)
        return 1

    line_end = m.end()
    src2 = src[:line_end] + "\n#include <cstdint>  // GCC13+ 不再传递包含, 少了它 int64_t 未声明" + src[line_end:]
    with open(path, "w", encoding="utf-8", newline="") as f:
        f.write(src2)
    print("  + 补上 <cstdint>: %s" % path)
    return 0


def main() -> int:
    if len(sys.argv) < 2:
        print("用法: patch_webrtc_stdint.py <file.h> [<file.h> ...]", file=sys.stderr)
        return 2
    rc = 0
    for p in sys.argv[1:]:
        rc |= patch(p)
    return rc


if __name__ == "__main__":
    sys.exit(main())
