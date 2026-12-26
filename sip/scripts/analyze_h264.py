#!/usr/bin/env python3
"""分析 Annex-B 裸 H.264 流: NAL 分布 / SPS 参数 / 是否存在可解码的 IDR。

用法: python analyze_h264.py dump.h264 [最大帧数]
"""
import sys
from collections import Counter, OrderedDict


def split_nals(data):
    """按 00 00 01 切 NAL, 返回 [(type, payload_bytes), ...]"""
    out = []
    n = len(data)
    i = 0
    marks = []
    while i + 3 <= n:
        if data[i] == 0 and data[i + 1] == 0 and data[i + 2] == 1:
            marks.append(i + 3)
            i += 3
        else:
            i += 1

    for k, start in enumerate(marks):
        end = marks[k + 1] - 3 if k + 1 < len(marks) else n
        # 去掉 4 字节起始码多出来的那个 0
        while end > start and data[end - 1] == 0 and data[end - 2] == 0:
            break
        if start < end:
            out.append((data[start] & 0x1F, data[start:end]))
    return out


class BitReader:
    def __init__(self, buf):
        self.buf = buf
        self.pos = 0

    def u(self, n):
        v = 0
        for _ in range(n):
            byte = self.buf[self.pos >> 3]
            bit = (byte >> (7 - (self.pos & 7))) & 1
            v = (v << 1) | bit
            self.pos += 1
        return v

    def ue(self):
        zeros = 0
        while self.u(1) == 0:
            zeros += 1
            if zeros > 32:
                raise ValueError("bad exp-golomb")
        return (1 << zeros) - 1 + (self.u(zeros) if zeros else 0)

    def se(self):
        k = self.ue()
        return (k + 1) // 2 if k % 2 else -(k // 2)


def unescape(b):
    """去掉 00 00 03 防竞争字节"""
    out = bytearray()
    i = 0
    while i < len(b):
        if i + 2 < len(b) and b[i] == 0 and b[i + 1] == 0 and b[i + 2] == 3:
            out += b[i:i + 2]
            i += 3
        else:
            out.append(b[i])
            i += 1
    return bytes(out)


PROFILES = {66: "Baseline", 77: "Main", 88: "Extended",
            100: "High", 110: "High10", 122: "High422", 244: "High444"}

NAMES = {1: "slice", 5: "IDR", 6: "SEI", 7: "SPS", 8: "PPS", 9: "AUD",
         10: "END_SEQ", 11: "END_STREAM", 12: "FILLER"}


def parse_sps(payload):
    rb = BitReader(unescape(payload[1:]))
    profile_idc = rb.u(8)
    constraints = rb.u(8)
    level_idc = rb.u(8)
    rb.ue()  # seq_parameter_set_id

    chroma_format_idc = 1
    if profile_idc in (100, 110, 122, 244, 44, 83, 86, 118, 128, 138, 139, 134):
        chroma_format_idc = rb.ue()
        if chroma_format_idc == 3:
            rb.u(1)
        rb.ue()
        rb.ue()
        rb.u(1)
        if rb.u(1):  # seq_scaling_matrix_present
            for _ in range(8 if chroma_format_idc != 3 else 12):
                if rb.u(1):
                    size = 16 if _ < 6 else 64
                    last = nxt = 8
                    for _ in range(size):
                        if nxt != 0:
                            nxt = (last + rb.se() + 256) % 256
                        last = nxt if nxt != 0 else last

    rb.ue()  # log2_max_frame_num_minus4
    poc_type = rb.ue()
    if poc_type == 0:
        rb.ue()
    elif poc_type == 1:
        rb.u(1)
        rb.se()
        rb.se()
        for _ in range(rb.ue()):
            rb.se()
    rb.ue()  # max_num_ref_frames
    rb.u(1)  # gaps_in_frame_num
    w_mbs = rb.ue() + 1
    h_map = rb.ue() + 1
    frame_mbs_only = rb.u(1)
    if not frame_mbs_only:
        rb.u(1)
    rb.u(1)  # direct_8x8

    crop = None
    if rb.u(1):
        crop = (rb.ue(), rb.ue(), rb.ue(), rb.ue())

    width = w_mbs * 16
    height = h_map * 16 * (2 - frame_mbs_only)
    if crop:
        cw, ch = (1, 1) if chroma_format_idc == 1 else (2, 2)
        cl, cr, ct, cb = crop
        width -= (cl + cr) * cw
        height -= (ct + cb) * ch * (2 - frame_mbs_only)

    return {
        "profile_idc": profile_idc,
        "profile": PROFILES.get(profile_idc, f"unknown({profile_idc})"),
        "constraints": constraints,
        "level_idc": level_idc,
        "level": f"{(level_idc / 10):.1f}",
        "width": width,
        "height": height,
        "frame_mbs_only": frame_mbs_only,
    }


def main():
    if len(sys.argv) < 2:
        print(__doc__)
        return 1

    path = sys.argv[1]
    limit = int(sys.argv[2]) if len(sys.argv) > 2 else 0

    with open(path, "rb") as f:
        data = f.read()

    print(f"文件: {path}")
    print(f"总大小: {len(data)} 字节")
    if not data:
        print("空文件!")
        return 1

    print(f"前 16 字节: {' '.join(f'{b:02x}' for b in data[:16])}")

    nals = split_nals(data)
    print(f"NAL 总数: {len(nals)}")

    cnt = Counter(t for t, _ in nals)
    print("\nNAL 类型分布:")
    for t, c in sorted(cnt.items()):
        print(f"  {t:2d} {NAMES.get(t, '?'):12s} {c}")

    if 7 not in cnt:
        print("\n!! 没有 SPS —— 解码器无法初始化, 手机必然黑屏")
    if 8 not in cnt:
        print("!! 没有 PPS —— 解码器无法初始化, 手机必然黑屏")
    if 5 not in cnt:
        print("!! 没有 IDR —— 无法建立参考帧, 手机拿不到关键帧")

    for t, p in nals:
        if t == 7:
            try:
                info = parse_sps(p)
                print("\nSPS 解析:")
                for k, v in info.items():
                    print(f"  {k:16s} {v}")
                c = info["constraints"]
                print(f"  profile-level-id  {info['profile_idc']:02x}{c:02x}{info['level_idc']:02x}")
            except Exception as e:
                print(f"\nSPS 解析失败: {e}")
            break

    print("\n前 40 个 NAL 明细:")
    total = 0
    shown = 0
    for idx, (t, p) in enumerate(nals):
        if limit and idx >= limit:
            break
        if shown < 40:
            print(f"  [{idx:4d}] type={t:2d} {NAMES.get(t, '?'):10s} len={len(p)}")
            shown += 1
        total += len(p)

    sizes = [len(p) for _, p in nals]
    big = [s for s in sizes if s > 500]
    if big:
        print(f"\n大 NAL(>500B): 个数={len(big)} 平均={sum(big)//len(big)} 最大={max(big)}")

    return 0


if __name__ == "__main__":
    sys.exit(main())
