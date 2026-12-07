#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""核对已发布 .aua 执行包引用的内核导出符号是否仍在导出表中。

背景（2026-10-03 事故）：
  清理装载探针时删除了导出符号 g_aura_verbose，而已编译好的
  cm/Aura终端tty.aua 在链接期引用了它。.aua 是预编译二进制，不会因内核
  改头文件而自动重编，于是启动即失败：
      [ELF] 未解析符号: g_aura_verbose (类型 1) @1e005ac
      [ELF] 重定位不完整(未解析符号/不支持类型/IRELATIVE 失败) → 拒绝加载
      [应用层] 终端模块异常(码 -1), 已重载 70 次, 继续尝试...
  编译期毫无提示，只有运行时才暴露。scripts/check_exports.py 只统计导出表
  自身（条数/强弱符号），【不检查 .aua 实际引用】，因此拦不住这个坑。

本工具做反向核对：.aua 符号表里的 UND 符号 ⊆ 导出表符号集。
删任何导出符号前先跑本工具。

用法：
    python3 scripts/check_aura_syms.py            # 扫描 ../命令行源码 与 ../用户态源码
    python3 scripts/check_aura_syms.py <包路径…>   # 指定 .aua
退出码：0 = 全部满足；1 = 有缺失符号。
"""
import os
import re
import struct
import sys

SHT_SYMTAB = 2
SHT_DYNSYM = 11
SHN_UNDEF = 0

HDR = '内核源码'          # 内核源码目录名
REL = '..'                # 仓库根（内核源码的上一级）


def elf_undef(path):
    """返回 .aua/.elf 中未定义(外部引用)的符号名集合；解析失败返回 None。"""
    with open(path, 'rb') as f:
        data = f.read()
    # .aua = 自描述包(aura_header_t + meta + ELF)，直接搜 ELF 魔数定位段起点
    off = data.find(b'\x7fELF')
    if off < 0:
        return None
    d = data[off:]
    if len(d) < 64 or d[4] != 2 or d[5] != 1:   # 必须是 ELF64 / little-endian
        return None
    e_shoff = struct.unpack_from('<Q', d, 0x28)[0]
    e_shentsize, e_shnum = struct.unpack_from('<HH', d, 0x3A)
    if e_shoff == 0 or e_shnum == 0 or e_shoff + e_shnum * e_shentsize > len(d):
        return set()

    secs = []
    for i in range(e_shnum):
        b = e_shoff + i * e_shentsize
        (nm, typ, _fl, _ad, soff, ssize, link, _inf, _al, entsize) = \
            struct.unpack_from('<IIQQQQIIQQ', d, b)
        secs.append({'typ': typ, 'off': soff, 'size': ssize,
                     'link': link, 'entsize': entsize})

    undef = set()
    for s in secs:
        if s['typ'] not in (SHT_SYMTAB, SHT_DYNSYM) or s['entsize'] == 0:
            continue
        if s['link'] >= len(secs):
            continue
        strtab = secs[s['link']]
        for i in range(s['size'] // s['entsize']):
            b = s['off'] + i * s['entsize']
            if b + 24 > len(d):
                break
            st_name, _info, _other, st_shndx = struct.unpack_from('<IBBH', d, b)
            if st_shndx != SHN_UNDEF or not st_name:
                continue
            sb = strtab['off'] + st_name
            if sb >= len(d):
                continue
            end = d.find(b'\x00', sb)
            name = d[sb:end].decode('ascii', 'replace')
            if name:
                undef.add(name)
    return undef


def exported_symbols(src_path):
    """从 内核导出符号.c 的导出表字面量里取出全部符号名。"""
    with open(src_path, encoding='utf-8', errors='replace') as f:
        src = f.read()
    return set(re.findall(r'\{\s*"([A-Za-z_][A-Za-z0-9_]*)"\s*,', src))


def main():
    here = os.path.dirname(os.path.abspath(__file__))
    kern = os.path.dirname(here)
    repo = os.path.dirname(kern)

    exp_path = os.path.join(kern, '内核导出符号.c')
    if not os.path.exists(exp_path):
        print('找不到 %s' % exp_path)
        return 2
    exported = exported_symbols(exp_path)

    if len(sys.argv) > 1:
        packs = sys.argv[1:]
    else:
        packs = []
        for sub in ('命令行源码', '用户态源码', '用户态源码', os.path.join('内核源码', 'iso')):
            root = os.path.join(repo, sub)
            for dirpath, _dirs, files in os.walk(root):
                for fn in files:
                    if fn.endswith('.aua'):
                        packs.append(os.path.join(dirpath, fn))
        packs.sort()

    if not packs:
        print('未找到任何 .aua 包')
        return 0

    print('导出表符号数: %d' % len(exported))
    print('扫描 .aua 包 %d 个' % len(packs))
    print('-' * 60)

    bad = 0
    for p in packs:
        u = elf_undef(p)
        rel = os.path.relpath(p, repo)
        if u is None:
            print('[跳过] %s (非 ELF64 或解析失败)' % rel)
            continue
        missing = sorted(u - exported)
        if missing:
            bad += 1
            print('[缺失] %s' % rel)
            for m in missing:
                print('         %s' % m)
        else:
            print('[OK  ] %-40s 外部引用 %d 个，全部已导出' % (rel, len(u)))

    print('-' * 60)
    if bad:
        print('结果: %d 个包存在未导出符号 —— 内核删这些符号会让对应 .aua 拒绝加载。' % bad)
        return 1
    print('结果: 全部 .aua 的外部引用均已在导出表中。')
    return 0


if __name__ == '__main__':
    sys.exit(main())
