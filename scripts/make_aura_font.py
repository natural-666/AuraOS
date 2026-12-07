#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""生成 Aura 自有字库(Aura字体.hdf) —— 官方 unicode.hdf 的【覆盖层】。

为什么单独一个文件
------------------
官方字库(GNU Unifont)是外部数据, 只读不改; 系统个性化字形(界面图标、
单位符号、品牌符号等)统一放这里。内核 fbcon 的查找顺序是:

    Aura字体.hdf(覆盖层)  ->  unicode.hdf(官方主库)  ->  无字形

未覆盖的码点照常走官方字库, 覆盖层里没有的字形也不会丢字。
新增字形: 在 GLYPHS 里加一行 (码点: (点阵, 是否双列)), 重跑本工具即可。

格式与 unicode.hdf 完全一致(HDFNT1), 内核复用同一套解析/二分查找:
    头 28 字节: "HDFNT1\\0\\0" + version(1) + count + index_off(28)
                + data_off + reserved(0)
    索引 8 字节 × count: codepoint, off | (wide ? 1 : 0)
    数据 32 字节 × count: 16 行 × 2 字节(高位=左)

用法:
    python3 scripts/make_aura_font.py 字库源/Aura字体.hdf
    python3 scripts/make_aura_font.py --preview        # 只打印点阵预览
"""

import os
import struct
import sys

MAGIC = b"HDFNT1\x00\x00"
HEADER_SIZE = 28
GLYPH_SIZE = 32
SIZE = 16


# ============================================================================
# 16x16 点阵绘制原语（只在生成期使用，不进入内核）
# ============================================================================

def new_rows():
    return [0] * SIZE


def put(rows, x, y):
    if 0 <= x < SIZE and 0 <= y < SIZE:
        rows[y] |= 0x8000 >> x


def line(rows, x0, y0, x1, y1):
    """Bresenham 直线（1px）"""
    dx = abs(x1 - x0)
    dy = -abs(y1 - y0)
    sx = 1 if x0 < x1 else -1
    sy = 1 if y0 < y1 else -1
    err = dx + dy
    while True:
        put(rows, x0, y0)
        if x0 == x1 and y0 == y1:
            break
        e2 = 2 * err
        if e2 >= dy:
            err += dy
            x0 += sx
        if e2 <= dx:
            err += dx
            y0 += sy


def fill_rect(rows, x0, y0, x1, y1):
    for y in range(y0, y1 + 1):
        for x in range(x0, x1 + 1):
            put(rows, x, y)


def border_rect(rows, x0, y0, x1, y1):
    for x in range(x0, x1 + 1):
        put(rows, x, y0)
        put(rows, x, y1)
    for y in range(y0, y1 + 1):
        put(rows, x0, y)
        put(rows, x1, y)


def disc(rows, cx, cy, rad):
    for y in range(SIZE):
        for x in range(SIZE):
            if (x - cx) ** 2 + (y - cy) ** 2 <= rad * rad:
                put(rows, x, y)


def art(text):
    """16 行点阵文本 → rows。'#'=亮, '.'=空。字符串内容须顶格书写。"""
    rows = []
    for ln in text.strip('\n').split('\n'):
        v = 0
        for x, ch in enumerate(ln[:SIZE]):
            if ch != '.' and ch != ' ':
                v |= 0x8000 >> x
        rows.append(v)
    while len(rows) < SIZE:
        rows.append(0)
    return rows[:SIZE]


# ============================================================================
# 系统界面图标（桌面托盘 / 控制中心）
# ============================================================================

def _arc_band(rows, cx, cy, rad, x_half, thick=1):
    """向上凸的圆弧：逐列取 y；`thick` > 1 时向下加厚。"""
    for x in range(SIZE):
        dx = x - cx
        if abs(dx) > x_half:
            continue
        t = rad * rad - dx * dx
        if t <= 0:
            continue
        root = t ** 0.5
        yi = int(round(cy - root))
        k = 0
        while k < thick:
            put(rows, x, yi + k)
            k += 1
        if abs(dx) / root > 0.5:
            k = 0
            while k < thick:
                put(rows, x, yi + 1 + k)
                k += 1


def ico_wifi():
    """U+1F6DC 无线网络: 底部圆点 + 两条向上张开的粗弧。"""
    return art("""
................
................
.....######.....
...##......##...
..##........##..
.##..........##.
.##..........##.
................
....########....
....##....##....
................
.......##.......
.......##.......
................
................
................
""")


def ico_bluetooth():
    """U+16D2 蓝牙: 竖线 + 上下两个三角(标准 Bluetooth 标)。"""
    rows = new_rows()
    line(rows, 7, 1, 7, 13)
    line(rows, 7, 1, 11, 5)
    line(rows, 11, 5, 3, 13)
    line(rows, 7, 13, 11, 9)
    line(rows, 11, 9, 3, 1)
    return rows


def ico_plane():
    """U+2708 飞行模式: 机头向上, 后掠机翼 + 尾翼。"""
    return art("""
.......##.......
.......##.......
.......##.......
.......##.......
.......##.......
...#...##...#...
..##...##...##..
.##....##....##.
##.....##.....##
.##....##....##.
..##...##...##..
...#...##...#...
.......##.......
.......##.......
......####......
.....######.....
""")


def ico_battery():
    """U+1F50B 电池: 横向外壳 + 右侧正极 + 三格电量。"""
    rows = new_rows()
    border_rect(rows, 1, 5, 12, 10)
    fill_rect(rows, 13, 7, 14, 8)         # 正极
    fill_rect(rows, 3, 7, 4, 8)           # 电量格
    fill_rect(rows, 6, 7, 7, 8)
    fill_rect(rows, 9, 7, 10, 8)
    return rows


def ico_bell():
    """U+1F514 通知: 铃身 + 铃口 + 铃锤。"""
    return art("""
................
.......##.......
......####......
.....######.....
.....######.....
....########....
....########....
....########....
...##########...
..############..
.##############.
................
.......##.......
......####......
................
................
""")


def ico_moon():
    """U+1F319 夜间模式: 左侧开口的月牙。"""
    return art("""
................
.........######.
.......########.
......#####.....
.....####.......
....####........
...####.........
...####.........
...####.........
...####.........
....####........
.....####.......
......####......
.......####.....
........##......
................
""")


def ico_sun():
    """U+2600 护眼模式: 实心太阳 + 八方向光芒。"""
    return art("""
................
.......##.......
.......##.......
...#...##...#...
...#..####..#...
....########....
....########....
..############..
....########....
....########....
...#..####..#...
...#...##...#...
.......##.......
.......##.......
................
................
""")


def ico_inbox():
    """U+1F4E5 收纳: 上方开口箱体 + 下方托盘。"""
    return art("""
................
................
................
..############..
..#..........#..
..#..........#..
..#..........#..
..#..........#..
.##############.
.#............#.
.#............#.
.#............#.
..############..
................
................
................
""")


def ico_folder():
    """U+E000 文件夹: 线条勾勒(左上标签页 + 主体方框)。
    终端"文件预览"面板里作为目录条目图标, 绘制时用蓝色前景。"""
    rows = new_rows()
    # 标签页(左上凸起)
    line(rows, 1, 1, 6, 1)          # 顶边
    line(rows, 6, 1, 6, 3)          # 右侧下折
    # 主体方框
    line(rows, 1, 1, 1, 13)         # 左边(与标签页共用)
    line(rows, 6, 3, 14, 3)         # 上边
    line(rows, 14, 3, 14, 13)       # 右边
    line(rows, 1, 13, 14, 13)       # 底边
    return rows


# ============================================================================
# 单位符号
# ============================================================================

def unit_degree():
    """U+00B0 度: 5x4 空心圆（官方只有 3x4，太小）。"""
    return art("""
................
................
..###...........
.#...#..........
.#...#..........
..###...........
................
................
................
................
................
................
................
................
................
................
""")


def unit_celsius():
    """U+2103 摄氏度: 度符号 + 饱满的 C（半角 8px）。"""
    return art("""
................
.###............
.#.#............
.#.#............
.###............
................
..####..........
.#....#.........
.#..............
.#..............
.#..............
.#..............
.#..............
.#....#.........
..####..........
................
""")


def unit_fahrenheit():
    """U+2109 华氏度: 度符号 + F（半角 8px）。"""
    return art("""
................
.###............
.#.#............
.#.#............
.###............
................
..######........
.#..............
.#..............
.####...........
.#..............
.#..............
.#..............
.#..............
.#..............
................
""")


# ============================================================================
# 制表符（个别字形修正）
# ============================================================================

def rule_vline_full():
    """U+FF5C 全角竖线: 2px 宽、16 行满格。官方字形 1px 宽且只占 1..14 行,
    逐行相接会留缝; 终端横幅左右边框用它画实线。"""
    rows = new_rows()
    for y in range(SIZE):
        put(rows, 7, y)
        put(rows, 8, y)
    return rows


# ============================================================================
# 品牌字形
# ============================================================================

def taiji():
    """U+262F 正立太极: 左白右黑, S 形分界, 两只鱼眼。

    官方 Unifont 的该字形分界是一条斜线, 看起来是"斜的"; 这里按标准太极
    的几何定义重新生成: 大圆内, 上半取上小圆为白、下半取下小圆为黑,
    再各点一颗反色鱼眼。

    黑鱼（右半）在终端黑底上会与背景融为一体, 因此给整个大圆勾一圈
    1px 白边（只勾圆内边缘, 不改变黑白面积比例）——这样黑鱼的轮廓
    也能看见, 徽标始终是一个完整的圆。
    """
    R2 = 7.6 * 7.6
    grid = [[0] * SIZE for _ in range(SIZE)]
    for y in range(SIZE):
        for x in range(SIZE):
            dx = x - 7.5
            dy = y - 7.5
            white = 0
            if dx * dx + dy * dy <= R2:
                if dy < 0:                                  # 上半圆
                    ux, uy = x - 7.5, y - 3.75
                    white = 1 if (ux * ux + uy * uy <= 3.8 * 3.8) else (1 if dx < 0 else 0)
                else:                                       # 下半圆
                    ux, uy = x - 7.5, y - 11.25
                    white = 0 if (ux * ux + uy * uy <= 3.8 * 3.8) else (1 if dx < 0 else 0)
                if (x - 7.5) ** 2 + (y - 3.75) ** 2 <= 1.5 * 1.5:   # 白鱼眼(黑点)
                    white = 0
                if (x - 7.5) ** 2 + (y - 11.25) ** 2 <= 1.5 * 1.5:  # 黑鱼眼(白点)
                    white = 1
            grid[y][x] = white

    # 圆内黑像素若与圆外(含画布外)相邻 → 勾白边，黑鱼在黑色背景上也有轮廓
    rows = []
    for y in range(SIZE):
        row = 0
        for x in range(SIZE):
            on = grid[y][x]
            if not on and (x - 7.5) ** 2 + (y - 7.5) ** 2 <= R2:
                for ox, oy in ((1, 0), (-1, 0), (0, 1), (0, -1),
                               (1, 1), (1, -1), (-1, 1), (-1, -1)):
                    nx, ny = x + ox, y + oy
                    if nx < 0 or nx >= SIZE or ny < 0 or ny >= SIZE or \
                       (nx - 7.5) ** 2 + (ny - 7.5) ** 2 > R2:
                        on = 1
                        break
            if on:
                row |= 0x8000 >> x
        rows.append(row)
    return rows


# ============================================================================
# 字形表
# ============================================================================
# 码点 → (16 行点阵, 是否双列)。wide=1 占 16px 宽（图标/全角），
# wide=0 只占 8px 宽（半角符号，用于正文不破坏排版）。
# 新增自定义字形只需在这里加一项。
GLYPHS = {
    # ---- 系统界面图标（桌面托盘 / 控制中心 / 快速设置）----
    0x1F6DC: (ico_wifi(), 1),          # 🛜 无线网络
    0x16D2:  (ico_bluetooth(), 1),     # ᛒ 蓝牙
    0x2708:  (ico_plane(), 1),         # ✈ 飞行模式
    0x1F50B: (ico_battery(), 1),       # 🔋 电池
    0x1F514: (ico_bell(), 1),          # 🔔 通知
    0x1F319: (ico_moon(), 1),          # 🌙 夜间模式
    0x2600:  (ico_sun(), 1),           # ☀ 护眼模式
    0x1F4E5: (ico_inbox(), 1),         # 📥 收纳

    # ---- 终端 UI 图标（PUA 私有区，仅终端内部使用）----
    0xE000:  (ico_folder(), 1),        #  文件夹（文件预览面板的目录条目）

    # ---- 单位符号（半角，正文中使用）----
    0x00B0:  (unit_degree(), 0),       # ° 度
    0x2103:  (unit_celsius(), 0),      # ℃ 摄氏度
    0x2109:  (unit_fahrenheit(), 0),   # ℉ 华氏度

    # ---- 制表符(修正官方字形的断口) ----
    0xFF5C:  (rule_vline_full(), 1),   # ｜ 全角竖线: 满 16 行实线, 供横幅左右边框

    # ---- 品牌字形 ----
    0x262F:  (taiji(), 1),             # ☯ 太极图(正立版)
}


# ============================================================================
# 序列化 / 预览
# ============================================================================

def glyph_from_rows(rows):
    """16 个 16 位整数(bit15 = 最左像素) → 32 字节点阵"""
    b = bytearray(GLYPH_SIZE)
    for y in range(SIZE):
        b[y * 2] = (rows[y] >> 8) & 0xFF
        b[y * 2 + 1] = rows[y] & 0xFF
    return bytes(b)


def preview():
    for cp in sorted(GLYPHS):
        rows, wide = GLYPHS[cp]
        print('U+%04X wide=%d' % (cp, wide))
        for y in range(SIZE):
            print('%2d %s' % (y, ''.join('#' if rows[y] & (0x8000 >> x) else '.'
                                         for x in range(SIZE))))
        print()


def build(path):
    items = [(cp, glyph_from_rows(GLYPHS[cp][0]), GLYPHS[cp][1])
             for cp in sorted(GLYPHS)]
    count = len(items)
    index_off = HEADER_SIZE
    data_off = index_off + count * 8
    hdr = bytearray(HEADER_SIZE)
    hdr[0:8] = MAGIC
    struct.pack_into('<IIIII', hdr, 8, 1, count, index_off, data_off, 0)

    idx = bytearray(count * 8)
    for i, (cp, _bmp, wide) in enumerate(items):
        struct.pack_into('<II', idx, i * 8, cp, i * GLYPH_SIZE | (1 if wide else 0))

    os.makedirs(os.path.dirname(os.path.abspath(path)) or '.', exist_ok=True)
    with open(path, 'wb') as f:
        f.write(hdr)
        f.write(idx)
        for _cp, bmp, _wide in items:
            f.write(bmp)
    total = data_off + count * GLYPH_SIZE
    print('Aura 字库: %s' % path)
    print('  覆盖字形: %d 个 (%s)' % (count, ', '.join('U+%04X' % cp for cp in sorted(GLYPHS))))
    print('  文件大小: %d 字节' % total)


def main():
    if len(sys.argv) >= 2 and sys.argv[1] == '--preview':
        preview()
        return 0
    out = sys.argv[1] if len(sys.argv) >= 2 else '字库源/Aura字体.hdf'
    build(out)
    return 0


if __name__ == '__main__':
    sys.exit(main())
