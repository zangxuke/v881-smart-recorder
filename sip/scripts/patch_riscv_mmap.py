#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
修 abseil 的 absl/base/internal/direct_mmap.h 在 riscv32 上的两个问题。

背景
----
abseil 20230125.1 把 riscv32 和 i386/arm 归到同一组, 走 mmap2 系统调用:

    #if defined(__i386__) || ... || (defined(__riscv) && __riscv_xlen == 32) || ...
      ...
      return syscall(SYS_mmap2, start, length, prot, flags, fd, offset / pagesize);

但 riscv 从设计上就没有 mmap2: RV32 的 syscall 222 就是 mmap, 最后一个参数是
**64 位的字节偏移**, 不是页数。后果分两种, 都不可接受:

  * __NR_mmap2 未定义 -> 编译期报 'SYS_mmap2' was not declared
  * 若某个头文件恰好把 __NR_mmap2 定义成 222 -> 编译通过, 但运行期把
    "偏移/页大小" 当字节偏移传给 mmap, 映射到完全错误的物理页,
    是那种最难查的内存踩踏

  实测: 这套 Xuantie-900 GCC 14.3.0 musl32 工具链就属于后一种 ——
  sysroot/usr/include/bits/syscall.h:197 明写 `#define __NR_mmap2 222`。
  所以之前 low_level_alloc.cc 能编过, 纯属侥幸: 它在 abseil 里是给
  MAP_ANONYMOUS 分配页用的, 偏移量恒为 0, 0/pagesize 还是 0 才没炸。
  任何一次带文件偏移的调用都会踩到错误的页。

修法
----
把 riscv32 从 mmap2 分支里摘出来, 给它单独一支, 直接调 libc 的 mmap()。
musl 的 off_t 在任何架构上都是 64 位, 所以偏移量语义天然正确。

注意: 不能简单删掉 riscv32 那行就完事 —— 它会掉到最后的
`#else  // Remaining 64-bit aritectures.` 分支, 那里有
`static_assert(sizeof(unsigned long) == 8)`, 在 32 位上直接编译失败。

用法
----
    python3 patch_riscv_mmap.py <path/to/direct_mmap.h>

幂等: 已经打过补丁会直接退出 0, 可以重复执行。
"""

import re
import sys

MARK = "ABSL_RV32_MMAP_FIX"
ELSE_MARK = "#else  // Remaining 64-bit aritectures."   # 源码里就是这个拼写(aritectures)


def main() -> int:
    if len(sys.argv) != 2:
        print("用法: patch_riscv_mmap.py <direct_mmap.h>", file=sys.stderr)
        return 2

    path = sys.argv[1]
    with open(path, "r", encoding="utf-8", newline="") as f:
        src = f.read()

    if MARK in src:
        print("  已经打过补丁, 跳过: %s" % path)
        return 0

    orig = src

    # 1) 补上 <sys/mman.h>, 后面要直接调 mmap()
    if "#include <sys/mman.h>" not in src:
        anchor = "#include <unistd.h>"
        if anchor not in src:
            print("X 找不到 #include <unistd.h>, 源码结构与预期不符", file=sys.stderr)
            return 1
        src = src.replace(anchor,
                          anchor + "\n#include <sys/mman.h>  // " + MARK,
                          1)

    # 2) 从 mmap2 分支里摘掉 riscv32
    pat = re.compile(r"[ \t]*\(defined\(__riscv\)\s*&&\s*__riscv_xlen\s*==\s*32\)\s*\|\|?[^\n]*\n")
    src, n = pat.subn("", src, count=1)
    if n != 1:
        print("X 没找到 riscv32 的 mmap2 条件行, 可能 abseil 版本变了", file=sys.stderr)
        print("  请检查 %s 里是否还有 `__riscv_xlen == 32`" % path, file=sys.stderr)
        return 1

    # 3) 在 64 位 #else 之前插入 riscv32 专属分支
    if ELSE_MARK not in src:
        print("X 没找到 `%s`, 无法定位插入点" % ELSE_MARK, file=sys.stderr)
        return 1

    branch = (
        "#elif defined(__riscv) && __riscv_xlen == 32\n"
        "  // " + MARK + ": RV32 没有 mmap2 系统调用; riscv 的 mmap 直接收 64 位字节偏移。\n"
        "  // musl 的 off_t 恒为 64 位, 所以这里语义与 Linux 其他 64 位架构一致。\n"
        "  return mmap(start, length, prot, flags, fd, offset);\n"
    )
    src = src.replace(ELSE_MARK, branch + ELSE_MARK, 1)

    if src == orig:
        print("X 补丁没有产生任何改动", file=sys.stderr)
        return 1

    with open(path, "w", encoding="utf-8", newline="") as f:
        f.write(src)

    print("  + 已打补丁: %s" % path)
    print("      riscv32 -> 走 libc mmap(), 不再用 mmap2")
    return 0


if __name__ == "__main__":
    sys.exit(main())
