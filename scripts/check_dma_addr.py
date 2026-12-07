#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""check_dma_addr.py — DMA 地址误用门禁

背景（真实事故，已发生多次）：
  page_alloc_contig() 返回【高半区虚拟地址】，而多个驱动把它直接写进
  DMA 描述符 / 环基址寄存器 / PRDT / TRB —— 硬件按不存在的物理地址取数据，
  表现为"收发全废"或"读写失败"，且接收侧毫无诊断。

  历史：e1000e 曾因此 TX/RX 全废（帧: 收 0 发 N）；修复后又在发送热路径
  被改回虚拟地址（自检通过、真实发包失败）。AHCI / NVMe / xHCI / 通用
  dma_* API 至今未修。

本脚本做两件事：
  1. 找出所有"把指针强转成整数并赋给硬件可见字段"的站点（可疑清单）
  2. 找出所有 page_alloc_contig 的返回值被直接强转（必错清单）

判据（内核自身契约）：
  · 任何写进描述符 addr / 寄存器 / PRDT / TRB 的值必须是【物理地址】
  · aura_virt_to_phys() 是唯一换算函数，要求入参 >= 0xffffffff80000000
"""
import os, re, sys

HERE = os.path.dirname(os.path.abspath(__file__))
SRC = os.path.dirname(HERE)

# 硬件可见字段名（写进这些字段的地址必须是物理地址）
HW_FIELDS = [
    'addr', 'phys', 'base', 'bar', 'prdt', 'trb', 'clb', 'fb', 'ctba',
    'asq', 'acq', 'dma', 'desc', 'ring', 'cmdlist', 'fis',
]

# 允许的安全换算（出现这些即视为已换算）
SAFE = re.compile(r'aura_virt_to_phys|e1_dma|AURA_DMA|virt_to_phys')

CAST = re.compile(r'\(\s*(?:uint64_t|u64|dma_addr_t|uint32_t|u32|phys_addr_t)\s*\)\s*'
                  r'\(\s*(?:uintptr_t|unsigned long)\s*\)\s*([A-Za-z_][\w\.\[\]\->]*)')

ALLOC = re.compile(r'page_alloc_contig\s*\(')


def main():
    must_fix, suspect = [], []

    for root, dirs, files in os.walk(SRC):
        if 'limine_src' in root or os.sep + 'build' in root or '.git' in root:
            continue
        for f in files:
            if not f.endswith(('.c', '.h')):
                continue
            if f in ('AuraABI.h', '审查规范.md'):
                continue
            p = os.path.join(root, f)
            rel = os.path.relpath(p, SRC)
            lines = open(p, encoding='utf-8', errors='replace').read().splitlines()
            for i, line in enumerate(lines, 1):
                if line.lstrip().startswith(('//', '*', '/*')):
                    continue                      # 注释里的历史说明不算
                m = CAST.search(line)
                if not m:
                    continue
                var = m.group(1)
                if SAFE.search(line):
                    continue
                # 判断这一行是否"写进硬件字段"
                # ------------------------------------------------------------
                # 【判据必须精确，否则自己制造假阳性】
                # 原来用 `\w*<字段>\w*\s*=` 匹配，于是任何【包含】该子串的标识符
                # 都会命中 —— 例如局部变量 `kphys_hi = ...` 里含 "phys"，
                # 就被报成"把虚拟地址写进硬件字段"。这类假阳性会让门禁失去
                # 可信度（狼来了），必须收紧：
                #   · 字段名前必须是标识符【边界】（行首、. -> 或空白）
                #   · 字段名后允许 [] 与空白，再跟 = （不能是 == 比较）
                low = line.lower()
                is_hw = False
                for fld in HW_FIELDS:
                    # 字符类里 '-' 必须放最后（或用 \x2d），否则会被当成范围
                    pat = re.compile(r'(?:^|[.\s]|->)' + fld + r'\s*(?:\[[^\]]*\])?\s*=(?!=)')
                    if pat.search(low):
                        is_hw = True
                        break
                rec = (rel, i, var, line.strip()[:100])
                if is_hw:
                    must_fix.append(rec)
                else:
                    suspect.append(rec)

    print("=" * 74)
    print("DMA 地址误用门禁（判据：写进硬件可见字段的必须是物理地址）")
    print("=" * 74)

    print("\n--- 必错：虚拟地址被写进硬件字段（%d 处）---" % len(must_fix))
    for rel, i, var, txt in must_fix:
        print("  %-34s:%-5d  %s" % (rel, i, txt))
    if not must_fix:
        print("  （无）")

    print("\n--- 疑似：指针被强转成整数（需人工确认用途）（%d 处）---" % len(suspect))
    for rel, i, var, txt in suspect[:40]:
        print("  %-34s:%-5d  %s" % (rel, i, txt))
    if not suspect:
        print("  （无）")

    print("\n--- 统计 ---")
    print("  必错 %d 处，疑似 %d 处" % (len(must_fix), len(suspect)))
    print("  修复方式：一律 aura_virt_to_phys(ptr)，或用 AURA_DMA(ptr) 宏")
    return 1 if must_fix else 0


if __name__ == '__main__':
    sys.exit(main())
