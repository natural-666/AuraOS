#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""把 GNU Unifont 的 .hex 点阵字库转成AuraOS 全量字库 .hdf。

来源：GNU Unifont 18.0.01（https://unifoundry.com/unifont/），16x16 点阵，
      覆盖 Unicode 18.0 全码点空间（Plane 0-15，约 12.7 万字形），
      是最适合终端位图显示的全量字库。
      许可：GNU GPL v2+ with font embedding exception（可随程序分发）。

用法：
    # 首次：下载字库源（约 1.7MB 压缩，含全平面）
    curl -L -o AuraOS生成/unifont_all.hex.gz \\
      https://unifoundry.com/pub/unifont/unifont-18.0.01/font-builds/unifont_all-18.0.01.hex.gz
    gunzip -f AuraOS生成/unifont_all.hex.gz

    # 转换（默认覆盖 <= U+10FFFF 全码点空间）
    python3 scripts/make_utf8_font.py AuraOS生成/unifont_all.hex 字库源/unicode.hdf

HDF 文件格式（小端）：
    头 28 字节：
        char     magic[8]    "HDFNT1\\0\\0"
        uint32   version     1
        uint32   count       字形数
        uint32   index_off   索引区偏移（28）
        uint32   data_off    数据区偏移（28 + count*8）
        uint32   reserved    0
    索引项 8 字节 × count：
        uint32   codepoint   Unicode 码点（升序）
        uint32   off_flags   低 1 位 = 是否双列(1=16px宽, 0=8px宽)；其余位 = 数据区字节偏移
    数据区 32 字节 × count：
        16 行 × 2 字节，逐行高位在前（与 fbcon 现有 16x16 字模一致）
"""

import argparse
import os
import struct
import sys

MAGIC = b"HDFNT1\x00\x00"
HEADER_SIZE = 28
GLYPH_SIZE = 32


def parse_unifont_hex(path):
    """解析 unifont.hex，返回 [(codepoint, bmp32, wide_flag)]，按码点升序。"""
    items = []
    skipped = 0
    with open(path, "r", encoding="utf-8", errors="replace") as f:
        for line in f:
            line = line.strip()
            if not line or ":" not in line:
                continue
            code, _, data = line.partition(":")
            data = data.strip()
            try:
                cp = int(code, 16)
            except ValueError:
                skipped += 1
                continue
            n = len(data)
            if n == 64:                       # 16x16 → 双列
                bmp = bytes.fromhex(data)
                wide = 1
            elif n == 32:                     # 8x16 → 左对齐塞进 16x16，占单列
                raw = bytes.fromhex(data)
                buf = bytearray(GLYPH_SIZE)
                for r in range(16):
                    buf[r * 2] = raw[r]       # 高字节 = 左 8 像素
                bmp = bytes(buf)
                wide = 0
            else:
                skipped += 1
                continue
            items.append((cp, bmp, wide))
    items.sort(key=lambda x: x[0])
    # 去重（同一码点重复出现时保留首条）
    dedup = []
    last = -1
    for it in items:
        if it[0] == last:
            continue
        dedup.append(it)
        last = it[0]
    return dedup, skipped


def build_hdf(items, out_path):
    count = len(items)
    index_off = HEADER_SIZE
    data_off = index_off + count * 8
    total = data_off + count * GLYPH_SIZE

    with open(out_path, "wb") as f:
        hdr = bytearray(HEADER_SIZE)
        hdr[0:8] = MAGIC
        struct.pack_into("<IIIII", hdr, 8, 1, count, index_off, data_off, 0)
        f.write(hdr)

        idx = bytearray(count * 8)
        for i, (cp, _bmp, wide) in enumerate(items):
            off = i * GLYPH_SIZE
            struct.pack_into("<II", idx, i * 8, cp, off | (1 if wide else 0))
        f.write(idx)

        for _cp, bmp, _wide in items:
            f.write(bmp)

    return total, count


def main():
    ap = argparse.ArgumentParser(description="GNU Unifont .hex → AuraOS .hdf 全量字库")
    ap.add_argument("hex", help="unifont.hex 路径")
    ap.add_argument("out", help="输出 .hdf 路径")
    ap.add_argument("--max-cp", type=lambda s: int(s, 0), default=0x10FFFF,
                    help="最大码点（默认 0x10FFFF，全 Unicode 码点空间）")
    args = ap.parse_args()

    if not os.path.isfile(args.hex):
        print("!! 找不到字库源: %s" % args.hex, file=sys.stderr)
        print("   请先下载: curl -L -o AuraOS生成/unifont_all.hex.gz \\", file=sys.stderr)
        print("     https://unifoundry.com/pub/unifont/unifont-18.0.01/font-builds/unifont_all-18.0.01.hex.gz",
              file=sys.stderr)
        return 1

    items, skipped = parse_unifont_hex(args.hex)
    items = [it for it in items if it[0] <= args.max_cp]
    if not items:
        print("!! 没有解析出任何字形", file=sys.stderr)
        return 1

    os.makedirs(os.path.dirname(os.path.abspath(args.out)) or ".", exist_ok=True)
    total, count = build_hdf(items, args.out)

    wide_n = sum(1 for it in items if it[2])
    print("字库生成: %s" % args.out)
    print("  字形数: %d（双列 %d / 单列 %d）" % (count, wide_n, count - wide_n))
    print("  码点范围: U+%04X - U+%04X" % (items[0][0], items[-1][0]))
    print("  文件大小: %d 字节 (%.2f MB)" % (total, total / 1048576.0))
    if skipped:
        print("  跳过异常行: %d" % skipped)
    return 0


if __name__ == "__main__":
    sys.exit(main())
