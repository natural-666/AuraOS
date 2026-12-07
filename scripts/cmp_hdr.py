#!/usr/bin/env python3
# -*- coding: utf-8 -*-
# cmp_hdr.py - compare declarations between the contract header and legacy ones
import os
import re
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
KERN = os.path.dirname(HERE)
REPO = os.path.dirname(KERN)

_L = 'A-Za-z_'
IDENT = '[' + _L + '][' + 'A-Za-z0-9_]*'

DECL = re.compile(
    r'^[ \t]*(?:extern[ \t]+)?'
    r'(?:static[ \t]+|inline[ \t]+|const[ \t]+|volatile[ \t]+|struct[ \t]+|'
    r'unsigned[ \t]+|signed[ \t]+|long[ \t]+|short[ \t]+|int[ \t]+)*'
    + IDENT + r'[ \t*]+(' + IDENT + r')[ \t]*\([^;{}]*\)[ \t]*;',
    re.MULTILINE)


def names(path):
    with open(path, encoding='utf-8', errors='replace') as f:
        t = f.read()
    t = re.sub(r'/\*.*?\*/', ' ', t, flags=re.DOTALL)
    return set(DECL.findall(t))


def main():
    uapi = os.path.join(KERN, 'Aura内核', 'Aura头文件', 'Aura内核接口.h')
    have = names(uapi)
    print('契约头 %s 声明: %d' % (os.path.basename(uapi), len(have)))
    bad = 0
    for rel in sys.argv[1:]:
        p = os.path.join(REPO, rel)
        if not os.path.exists(p):
            print('缺失 %s' % rel)
            continue
        n = names(p)
        miss = sorted(n - have)
        print('-' * 60)
        print('%s  声明 %d  契约头缺 %d' % (rel, len(n), len(miss)))
        for m in miss:
            print('    %s' % m)
        bad += len(miss)
    return 1 if bad else 0


if __name__ == '__main__':
    sys.exit(main())
