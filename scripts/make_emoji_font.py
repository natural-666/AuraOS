#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""生成 Aura 彩色表情字库(Aura表情.hdf, HDFC1) —— Twemoji 72x72 PNG → ARGB 位图。

为什么需要单独格式
------------------
HDFNT1 是 1bpp 单色点阵（像素只有"亮/不亮"），做不出彩色表情。
HDFC1 每个字形是 w*h*4 字节的 ARGB8888，内核按 alpha 混合贴到 32bpp 帧缓冲，
桌面/终端都能显示与手机同源的彩色图形（Twemoji 15.1.0，CC-BY 4.0）。

格式（小端）：
  头 36 字节：
    char     magic[8]    "HDFC1\\0\\0\\0"
    uint32   version     1
    uint32   count       字形数
    uint32   index_off   36
    uint32   data_off    36 + count*16
    uint32   width       默认字形宽（32）
    uint32   height      默认字形高（32）
    uint32   reserved    0
  索引 16 字节 × count（按码点升序）：
    uint32   codepoint
    uint32   offset      相对 data_off
    uint16   width
    uint16   height
    uint32   reserved
  数据：每个字形 width*height*4 字节，uint32 小端 = 0xAARRGGBB
        （内存字节序 B,G,R,A；A=0 完全透明）

用法：
    python3 scripts/make_emoji_font.py AuraOS生成/twemoji72 字库源/Aura表情.hdf
"""

import os
import struct
import sys
import zlib

MAGIC = b'HDFC1\x00\x00\x00'
HEADER_SIZE = 36
INDEX_SIZE = 16
GLYPH = 32          # 输出 32x32


# ============================================================================
# 最小 PNG 解码器（8bit、非隔行；支持调色板/灰度/RGB/RGBA）
# ============================================================================

def _paeth(a, b, c):
    p = a + b - c
    pa, pb, pc = abs(p - a), abs(p - b), abs(p - c)
    if pa <= pb and pa <= pc:
        return a
    if pb <= pc:
        return b
    return c


def png_decode(path):
    """返回 (w, h, [(r,g,b,a), ...])。"""
    d = open(path, 'rb').read()
    if d[:8] != b'\x89PNG\r\n\x1a\n':
        raise ValueError('not png')
    pos = 8
    w = h = depth = ctype = inter = -1
    plte = None
    trns = None
    idat = bytearray()
    while pos + 8 <= len(d):
        ln = struct.unpack('>I', d[pos:pos + 4])[0]
        typ = d[pos + 4:pos + 8]
        body = d[pos + 8:pos + 8 + ln]
        pos += 12 + ln
        if typ == b'IHDR':
            w, h, depth, ctype, comp, filt, inter = struct.unpack('>IIBBBBB', body)
        elif typ == b'PLTE':
            plte = body
        elif typ == b'tRNS':
            trns = body
        elif typ == b'IDAT':
            idat += body
        elif typ == b'IEND':
            break
    if inter != 0:
        raise ValueError('unsupported png interlace: %d' % inter)
    if ctype == 3:
        if depth not in (1, 2, 4, 8):
            raise ValueError('unsupported palette depth %d' % depth)
    elif depth != 8:
        raise ValueError('unsupported png depth %d' % depth)

    # filter 按"每像素字节数上取整"，depth<8 的调色板图按 1 字节处理
    bpp = 1 if depth < 8 else {0: 1, 2: 3, 3: 1, 4: 2, 6: 4}[ctype]
    bits_pp = depth if ctype == 3 else bpp * 8
    stride = (w * bits_pp + 7) // 8
    raw = zlib.decompress(bytes(idat))
    out = bytearray(h * stride)
    prev = bytearray(stride)
    p = 0
    for y in range(h):
        ft = raw[p]
        p += 1
        line = bytearray(raw[p:p + stride])
        p += stride
        if ft == 1:
            for i in range(bpp, stride):
                line[i] = (line[i] + line[i - bpp]) & 0xFF
        elif ft == 2:
            for i in range(stride):
                line[i] = (line[i] + prev[i]) & 0xFF
        elif ft == 3:
            for i in range(stride):
                a = line[i - bpp] if i >= bpp else 0
                line[i] = (line[i] + ((a + prev[i]) >> 1)) & 0xFF
        elif ft == 4:
            for i in range(stride):
                a = line[i - bpp] if i >= bpp else 0
                b = prev[i]
                c = prev[i - bpp] if i >= bpp else 0
                line[i] = (line[i] + _paeth(a, b, c)) & 0xFF
        elif ft != 0:
            raise ValueError('bad filter %d' % ft)
        out[y * stride:(y + 1) * stride] = line
        prev = line

    px = []
    if ctype == 3:
        if plte is None:
            raise ValueError('palette png without PLTE')
        mask = (1 << depth) - 1
        for y in range(h):
            base = y * stride
            for x in range(w):
                if depth == 8:
                    idx = out[base + x]
                else:
                    bit = x * depth
                    idx = (out[base + (bit >> 3)] >> (8 - depth - (bit & 7))) & mask
                r, g, b = plte[idx * 3:idx * 3 + 3]
                a = trns[idx] if trns is not None and idx < len(trns) else 255
                px.append((r, g, b, a))
    elif ctype == 6:
        for i in range(w * h):
            r, g, b, a = out[i * 4:i * 4 + 4]
            px.append((r, g, b, a))
    elif ctype == 2:
        for i in range(w * h):
            r, g, b = out[i * 3:i * 3 + 3]
            px.append((r, g, b, 255))
    elif ctype == 0:
        for i in range(w * h):
            v = out[i]
            px.append((v, v, v, 255))
    else:
        raise ValueError('unsupported png color type %d' % ctype)
    return w, h, px


def resize_alpha(px, w, h, nw, nh):
    """面积平均缩放；RGB 按 alpha 加权，避免透明边缘发黑。"""
    out = []
    for y in range(nh):
        y0 = y * h // nh
        y1 = max(y0 + 1, (y + 1) * h // nh)
        for x in range(nw):
            x0 = x * w // nw
            x1 = max(x0 + 1, (x + 1) * w // nw)
            rs = gs = bs = asum = n = 0
            for yy in range(y0, y1):
                row = yy * w
                for xx in range(x0, x1):
                    r, g, b, a = px[row + xx]
                    rs += r * a
                    gs += g * a
                    bs += b * a
                    asum += a
                    n += 1
            if asum > 0:
                out.append((rs // asum, gs // asum, bs // asum, asum // n))
            else:
                out.append((0, 0, 0, 0))
    return out


def build(pngdir, outpath):
    files = sorted(f for f in os.listdir(pngdir) if f.endswith('.png'))
    items = []
    skipped = 0
    for fn in files:
        stem = fn[:-4]
        if '-' in stem:                 # 多码点组合(ZWJ/键帽/旗帜)暂不做
            skipped += 1
            continue
        try:
            cp = int(stem, 16)
        except ValueError:
            skipped += 1
            continue
        # 只收符号区，避免 ASCII 数字/字母被彩色图标覆盖
        if cp < 0x2000 or 0x1F1E6 <= cp <= 0x1F1FF:
            skipped += 1
            continue
        w, h, px = png_decode(os.path.join(pngdir, fn))
        small = resize_alpha(px, w, h, GLYPH, GLYPH)
        items.append((cp, small))
    items.sort(key=lambda it: it[0])

    count = len(items)
    index_off = HEADER_SIZE
    data_off = index_off + count * INDEX_SIZE
    hdr = bytearray(HEADER_SIZE)
    hdr[0:8] = MAGIC
    struct.pack_into('<IIIIIII', hdr, 8, 1, count, index_off, data_off,
                     GLYPH, GLYPH, 0)

    idx = bytearray(count * INDEX_SIZE)
    data = bytearray()
    for i, (cp, px) in enumerate(items):
        struct.pack_into('<IIHHI', idx, i * INDEX_SIZE, cp, len(data), GLYPH, GLYPH, 0)
        for r, g, b, a in px:
            data += bytes((b, g, r, a))      # 小端 uint32 = 0xAARRGGBB

    os.makedirs(os.path.dirname(os.path.abspath(outpath)) or '.', exist_ok=True)
    with open(outpath, 'wb') as f:
        f.write(hdr)
        f.write(idx)
        f.write(data)

    total = data_off + len(data)
    print('Aura 彩色表情字库: %s' % outpath)
    print('  字形: %d 个 (%dx%d)  码点 U+%04X..U+%04X' %
          (count, GLYPH, GLYPH, items[0][0], items[-1][0]))
    print('  文件: %d 字节 (%.2f MB)  跳过: %d' % (total, total / 1048576.0, skipped))


def main():
    if len(sys.argv) < 3:
        print('用法: make_emoji_font.py <twemoji-72x72目录> <输出.hdf>')
        return 2
    build(sys.argv[1], sys.argv[2])
    return 0


if __name__ == '__main__':
    sys.exit(main())
