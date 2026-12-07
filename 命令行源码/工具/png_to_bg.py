#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""PNG -> Aura 终端背景资源 (AUBG1, RGB565 小端)

用法: python3 png_to_bg.py <输入.png> <输出.bin> [目标宽] [目标高]

为什么是 RGB565: 内核 fbcon 要按目标分辨率实时采样缩放, 数据必须能直接寻址,
不能是压缩流; RGB565 每像素 2 字节, 1600x900 约 2.7MB, 画质足够且能塞进 kmalloc。
"""
import sys, zlib, struct

def read_png(path):
    d = open(path, 'rb').read()
    assert d[:8] == b'\x89PNG\r\n\x1a\n', '不是 PNG'
    pos = 8
    w = h = bit = ctype = 0
    idat = bytearray()
    while pos < len(d):
        ln, typ = struct.unpack('>I4s', d[pos:pos+8])
        body = d[pos+8:pos+8+ln]
        pos += 12 + ln
        if typ == b'IHDR':
            w, h, bit, ctype, comp, filt, inter = struct.unpack('>IIBBBBB', body)
            assert bit == 8 and inter == 0, '仅支持 8bit 非交错'
            assert ctype in (2, 6), '仅支持 RGB/RGBA'
        elif typ == b'IDAT':
            idat += body
        elif typ == b'IEND':
            break
    raw = zlib.decompress(bytes(idat))
    bpp = 4 if ctype == 6 else 3
    stride = w * bpp
    out = bytearray(h * stride)
    prev = bytearray(stride)
    p = 0
    for y in range(h):
        f = raw[p]; p += 1
        line = bytearray(raw[p:p+stride]); p += stride
        if f == 1:
            for i in range(bpp, stride):
                line[i] = (line[i] + line[i-bpp]) & 0xFF
        elif f == 2:
            for i in range(stride):
                line[i] = (line[i] + prev[i]) & 0xFF
        elif f == 3:
            for i in range(stride):
                a = line[i-bpp] if i >= bpp else 0
                line[i] = (line[i] + ((a + prev[i]) >> 1)) & 0xFF
        elif f == 4:
            for i in range(stride):
                a = line[i-bpp] if i >= bpp else 0
                b = prev[i]
                c = prev[i-bpp] if i >= bpp else 0
                pa, pb, pc = abs(b-c), abs(a-c), abs(a+b-2*c)
                pr = a if (pa <= pb and pa <= pc) else (b if pb <= pc else c)
                line[i] = (line[i] + pr) & 0xFF
        out[y*stride:(y+1)*stride] = line
        prev = line
    return w, h, bpp, out

def main():
    src, dst = sys.argv[1], sys.argv[2]
    tw = int(sys.argv[3]) if len(sys.argv) > 3 else 1600
    th = int(sys.argv[4]) if len(sys.argv) > 4 else 900
    w, h, bpp, px = read_png(src)
    print('源: %dx%d bpp=%d' % (w, h, bpp))
    buf = bytearray(tw * th * 2)
    o = 0
    for ty in range(th):
        sy0 = ty * h // th
        sy1 = max(sy0 + 1, (ty + 1) * h // th)
        for tx in range(tw):
            sx0 = tx * w // tw
            sx1 = max(sx0 + 1, (tx + 1) * w // tw)
            r = g = b = n = 0
            for yy in range(sy0, sy1):
                base = yy * w * bpp
                for xx in range(sx0, sx1):
                    i = base + xx * bpp
                    r += px[i]; g += px[i+1]; b += px[i+2]; n += 1
            r //= n; g //= n; b //= n
            v = ((r >> 3) << 11) | ((g >> 2) << 5) | (b >> 3)
            buf[o] = v & 0xFF; buf[o+1] = v >> 8; o += 2
        if ty % 150 == 0:
            print('  缩放 %d/%d' % (ty, th))
    with open(dst, 'wb') as f:
        f.write(b'AUBG1')                     # 5 字节魔数
        f.write(struct.pack('<II', tw, th))   # 宽/高 各 u32 LE
        f.write(buf)
    print('输出: %s  %d 字节 (头 13 + %dx%d RGB565)' % (dst, 13 + len(buf), tw, th))

main()
