#!/usr/bin/env python3
# -*- coding: utf-8 -*-
# gen_uapi.py - 从各头文件提取导出符号原型, 生成 Aura内核接口.h 的内容
import os
import re
import sys
from collections import defaultdict

HERE = os.path.dirname(os.path.abspath(__file__))
KERN = os.path.dirname(HERE)
REPO = os.path.dirname(KERN)
EXPORT_C = os.path.join(KERN, '内核导出符号.c')
SKIP = ('limine_src', 'build', 'iso', 'limine', '.git', '_backup')

_L = 'A-Za-z'
_U = '_'
IDENT = '[' + _L + _U + '][' + _L + '0-9' + _U + ']*'

RX_FUN = re.compile(
    r'^[ \t]*(?:extern[ \t]+)?'
    r'(?:static[ \t]+|inline[ \t]+|const[ \t]+|volatile[ \t]+|struct[ \t]+|'
    r'unsigned[ \t]+|signed[ \t]+|long[ \t]+|short[ \t]+)*'
    + IDENT + r'[ \t*]+'
    + '(' + IDENT + r')([ \t]*\([^;{}]*\))[ \t]*;',
    re.MULTILINE)

RX_DAT = re.compile(
    r'^[ \t]*(?:extern[ \t]+)?'
    r'(?:static[ \t]+|const[ \t]+|volatile[ \t]+|struct[ \t]+|'
    r'unsigned[ \t]+|signed[ \t]+|long[ \t]+|int[ \t]+|char[ \t]+)*'
    + IDENT + r'[ \t*]+'
    + '(' + IDENT + r')[ \t]*(?:=[^;]*)?;',
    re.MULTILINE)

RX_EXP = re.compile(r'\{[ \t]*"(' + IDENT + r')"[ \t]*,')

# Section mapping: exported symbol -> partition name, in the order they should
# appear in Aura内核接口.h. Derived from the分区 markers already present in
# 内核导出符号.c, so the new header mirrors the table's own organisation.
SECTIONS = [
    ('内存', ('kmalloc', 'kfree', 'snprintf')),
    ('帧缓冲与显示 (fbcon)', ('fbcon_', 'g_fb_')),
    ('磁盘与文件系统', ('disk_', 'fd_')),
    ('桌面 GUI', ('desktop_', 'gc_')),
    ('窗口管理 (window_/wm_)', ('window_', 'wm_')),
    ('网络与DNS', ('net_', 'sys_', 'dns_', 'e1000e_')),
    ('软件包管理', ('pkg_', 'deb_')),
    ('应用与任务', ('app_', 'task_', 'aura_', 'elf_')),
    ('系统与电源', ('halt', 'get_irq_count', 'kbd_', 'mouse_', 'api_')),
]


def strip_comments(s):
    s = re.sub(r'/\*.*?\*/', ' ', s, flags=re.DOTALL)
    return re.sub(r'//[^\n]*', ' ', s)


def partition_of(name):
    for title, prefixes in SECTIONS:
        for p in prefixes:
            if name.startswith(p):
                return title
    return '其它'


def collect():
    with open(EXPORT_C, encoding='utf-8', errors='replace') as f:
        src = f.read()
    m = re.search(r'g_kernel_exports' + r'\[\]' + r'[ \t]*=[ \t]*\{(.*?)\n\};',
                  src, re.DOTALL)
    exported = RX_EXP.findall(m.group(1) if m else src)
    exported = list(dict.fromkeys(exported))
    want = set(exported)

    decls = {}
    for root in (KERN, os.path.join(REPO, '用户态源码')):
        if not os.path.isdir(root):
            continue
        for dp, dirs, files in os.walk(root):
            dirs[:] = [d for d in dirs if d not in SKIP]
            for fn in files:
                if not (fn.endswith('.h') or fn.endswith('.c')):
                    continue
                p = os.path.join(dp, fn)
                try:
                    with open(p, encoding='utf-8', errors='replace') as f:
                        text = strip_comments(f.read())
                except OSError:
                    continue
                for rx in (RX_FUN, RX_DAT):
                    for mm in rx.finditer(text):
                        nm = mm.group(1)
                        if nm not in want or nm in decls:
                            continue
                        # Reconstruct a clean prototype line.
                        # Rebuild a clean prototype. The source may already
                        # carry 'extern'; strip it first so we never emit
                        # 'extern extern', and normalise the gap between the
                        # return type and the function name.
                        raw = mm.group(0).strip()
                        raw = re.sub(r'^extern[ \t]+', '', raw)
                        params = mm.group(2) if rx is RX_FUN else ''
                        decls[nm] = 'extern ' + raw.split(nm, 1)[0].strip() \
                            + ' ' + nm + params + ';'
    return exported, decls


def main():
    exported, decls = collect()

    groups = defaultdict(list)
    for nm in exported:
        if nm in decls:
            groups[partition_of(nm)].append((nm, decls[nm]))

    have = set(decls)
    missing = [nm for nm in exported if nm not in have]

    print('导出符号: %d  有声明: %d  无声明: %d'
          % (len(exported), len(have & set(exported)), len(missing)))
    print('=' * 68)
    for title, _pfx in SECTIONS:
        items = groups.get(title)
        if not items:
            continue
        print('/* ---- %s ---- */' % title)
        for nm, line in items:
            print(line)
        print()
    other = groups.get('其它')
    if other:
        print('/* ---- 其它 ---- */')
        for nm, line in other:
            print(line)
        print()
    return 0


def dump_only():
    """Print just the prototype block, ready to paste into the header."""
    exported, decls = collect()
    groups = defaultdict(list)
    for nm in exported:
        if nm in decls:
            groups[partition_of(nm)].append((nm, decls[nm]))
    for title, _pfx in SECTIONS:
        items = groups.get(title)
        if not items:
            continue
        print('/* ================= %s ================= */' % title)
        for nm, line in items:
            print(line)
        print()
    other = groups.get('其它')
    if other:
        print('/* ================= 其它 ================= */')
        for nm, line in other:
            print(line)
        print()
    print('/* ---- 未声明的 %d 个（需人工补）: %s ---- */'
          % (len([n for n in exported if n not in decls]),
             ' '.join(n for n in exported if n not in decls)))


if __name__ == '__main__':
    if '--dump' in sys.argv:
        dump_only()
    else:
        sys.exit(main())
