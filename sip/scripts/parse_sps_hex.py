#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""把一段 SPS/PPS 的 hex 逐位解析出来, 重点是 VUI 里的色彩参数。

用法:
    python3 parse_sps_hex.py "00 00 00 01 67 42 00 1f 89 89 ..."

关心的字段:
    video_full_range_flag  0=limited(16-235) 1=full(0-255)
    colour_primaries / transfer_characteristics / matrix_coefficients
    num_units_in_tick / time_scale   -> 帧率
"""
import sys


class Bits:
    def __init__(self, data):
        self.d = data
        self.pos = 0

    def u(self, n):
        v = 0
        for _ in range(n):
            if self.pos // 8 >= len(self.d):
                raise EOFError("bitstream exhausted")
            byte = self.d[self.pos // 8]
            bit = (byte >> (7 - (self.pos % 8))) & 1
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

    def left(self):
        return len(self.d) * 8 - self.pos


def unescape(rbsp):
    """去掉防竞争字节 00 00 03"""
    out = bytearray()
    i = 0
    while i < len(rbsp):
        if i + 2 < len(rbsp) and rbsp[i] == 0 and rbsp[i + 1] == 0 and rbsp[i + 2] == 3:
            out += b"\x00\x00"
            i += 3
        else:
            out.append(rbsp[i])
            i += 1
    return bytes(out)


def split_nals(buf):
    """按 00 00 01 / 00 00 00 01 切分"""
    out = []
    i, n = 0, len(buf)
    starts = []
    while i + 2 < n:
        if buf[i] == 0 and buf[i + 1] == 0 and buf[i + 2] == 1:
            starts.append(i + 3)
            i += 3
        else:
            i += 1
    for k, s in enumerate(starts):
        e = starts[k + 1] - 3 if k + 1 < len(starts) else n
        while e > s and buf[e - 1] == 0:
            e -= 1
        out.append(buf[s:e])
    return out


SCALING_4x4 = [6, 4, 2]

MATRIX = {
    0: "GBR (identity)",
    1: "BT.709",
    2: "unspecified",
    4: "FCC",
    5: "BT.470BG (BT.601 PAL)",
    6: "SMPTE170M (BT.601 NTSC)",
    7: "SMPTE240M",
    9: "BT.2020 non-constant",
    10: "BT.2020 constant",
}
PRIMARIES = {1: "BT.709", 4: "BT.470M", 5: "BT.470BG", 6: "SMPTE170M",
             7: "SMPTE240M", 8: "film", 9: "BT.2020", 2: "unspecified"}
TRANSFER = {1: "BT.709", 4: "gamma2.2", 5: "gamma2.8", 6: "SMPTE170M",
            7: "SMPTE240M", 8: "linear", 11: "IEC61966-2-1", 13: "sRGB",
            14: "BT.2020 10bit", 16: "PQ", 18: "HLG", 2: "unspecified"}


def parse_sps(nal):
    b = Bits(unescape(nal[1:]))          # 跳过 1 字节 NAL header
    profile_idc = nal[1]
    constraint = nal[2]
    level_idc = nal[3]
    # 上面 3 个是明文, 但 Bits 已从 nal[1] 开始, 先把它们读掉
    b.u(8)
    b.u(8)
    b.u(8)

    sps_id = b.ue()
    chroma_format_idc = 1
    separate_colour_plane = 0
    bit_depth_luma = 8
    bit_depth_chroma = 8
    if profile_idc in (100, 110, 122, 244, 44, 83, 86, 118, 128, 138, 139, 134, 135):
        chroma_format_idc = b.ue()
        if chroma_format_idc == 3:
            separate_colour_plane = b.u(1)
        bit_depth_luma = b.ue() + 8
        bit_depth_chroma = b.ue() + 8
        b.u(1)                       # qpprime_y_zero_transform_bypass
        if b.u(1):                   # seq_scaling_matrix_present
            cnt = 8 if chroma_format_idc != 3 else 12
            for i in range(cnt):
                if b.u(1):
                    size = 16 if i < 6 else 64
                    last = 8
                    nxt = 8
                    for _ in range(size):
                        if nxt:
                            nxt = (last + b.se() + 256) % 256
                        last = nxt if nxt else last

    log2_max_frame_num = b.ue() + 4
    poc_type = b.ue()
    log2_max_poc_lsb = None
    if poc_type == 0:
        log2_max_poc_lsb = b.ue() + 4
    elif poc_type == 1:
        b.u(1)
        b.se()
        b.se()
        for _ in range(b.ue()):
            b.se()

    max_num_ref_frames = b.ue()
    b.u(1)                           # gaps_in_frame_num_value_allowed
    width_mbs = b.ue() + 1
    height_map = b.ue() + 1
    frame_mbs_only = b.u(1)
    if not frame_mbs_only:
        b.u(1)
    b.u(1)                           # direct_8x8_inference
    crop = [0, 0, 0, 0]
    if b.u(1):
        crop = [b.ue(), b.ue(), b.ue(), b.ue()]

    crop_x = 2 if chroma_format_idc != 0 else 1
    crop_unit_y = (1 if frame_mbs_only else 2) * (2 if chroma_format_idc != 0 else 1)
    width = width_mbs * 16 - crop_x * (crop[0] + crop[1])
    height = (2 - frame_mbs_only) * height_map * 16 - crop_unit_y * (crop[2] + crop[3])

    print("  profile_idc    : %d (%s)" % (
        profile_idc, {66: "Baseline", 77: "Main", 88: "Extended",
                      100: "High", 122: "High10", 244: "High444"}.get(profile_idc, "?")))
    print("  constraint     : 0x%02x" % constraint)
    print("  level_idc      : %d (%.1f)" % (level_idc, level_idc / 10.0))
    print("  分辨率         : %dx%d" % (width, height))
    print("  max_num_ref    : %d" % max_num_ref_frames)
    print("  poc_type       : %d, log2_max_frame_num=%d, log2_max_poc=%s"
          % (poc_type, log2_max_frame_num, log2_max_poc_lsb))

    if not b.u(1):
        print("  VUI            : 无 (解码器按规范默认: limited range + BT.601 矩阵)")
        return

    print("  VUI            : 有")
    if b.u(1):                       # aspect_ratio_info_present
        ar = b.u(8)
        if ar == 255:
            b.u(16)
            b.u(16)
    if b.u(1):                       # overscan_info_present
        b.u(1)
    if b.u(1):                       # video_signal_type_present
        fmt = b.u(3)
        full = b.u(1)
        print("    video_format        : %d" % fmt)
        print("    video_full_range    : %d  (%s)" % (
            full, "full 0-255" if full else "limited 16-235"))
        if b.u(1):
            p = b.u(8)
            t = b.u(8)
            m = b.u(8)
            print("    colour_primaries    : %d (%s)" % (p, PRIMARIES.get(p, "?")))
            print("    transfer_char       : %d (%s)" % (t, TRANSFER.get(t, "?")))
            print("    matrix_coefficients : %d (%s)" % (m, MATRIX.get(m, "?")))
    else:
        print("    video_signal_type   : 未声明 (默认 limited range, BT.709/601 由分辨率决定)")
    if b.u(1):                       # chroma_loc_info_present
        b.ue()
        b.ue()
    if b.u(1):                       # timing_info_present
        num = b.u(32)
        ts = b.u(32)
        fixed = b.u(1)
        print("    num_units_in_tick   : %d" % num)
        print("    time_scale          : %d" % ts)
        if num:
            print("    推算帧率            : %.2f fps" % (ts / (2.0 * num)))
        print("    fixed_frame_rate    : %d" % fixed)


def main():
    if len(sys.argv) < 2:
        print(__doc__)
        return 1
    raw = bytes.fromhex(sys.argv[1].replace("0x", " ").replace(",", " "))
    nals = split_nals(raw)
    if not nals:
        print("没找到起始码")
        return 1
    for nal in nals:
        t = nal[0] & 0x1f
        name = {7: "SPS", 8: "PPS", 5: "IDR", 1: "slice"}.get(t, "type%d" % t)
        print("NAL %s (%d 字节)" % (name, len(nal)))
        if t == 7:
            parse_sps(nal)
    return 0


if __name__ == "__main__":
    sys.exit(main())
