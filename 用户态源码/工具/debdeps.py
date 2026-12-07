#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""从 Ubuntu Packages 索引解析包的完整依赖闭包（只解析，不安装任何东西）。

背景：内核要走"兼容 Linux 上层"路线，需要真实发行版的预编译二进制。
WSL 里 sudo 需要密码，apt-get install --download-only 走不通，所以自己
解析 Packages 索引 -> 得到包名/池路径/大小 -> 用 curl 按 URL 直下。

用法:
    python3 debdeps.py <索引.gz> [索引2.gz ...] -- <包名> [包名 ...] [--list]
"""
import gzip
import sys
from collections import deque

# 宿主上一定已满足、或对本项目无意义的包：不进闭包。
# libc6/libgcc-s1 等应当用 rootfs 里那份 glibc 2.39，而不是宿主 Ubuntu 的。
SKIP = {
    'libc6', 'libgcc-s1', 'gcc-14-base', 'libstdc++6', 'zlib1g',
    'debconf-2.0', 'dpkg', 'install-info', 'multiarch-support',
    'perlapi-5.38', 'perl-modules-5.38',
    'python3', 'python3.12', 'python3-minimal',
    'tzdata', 'ucf', 'sensible-utils', 'x11-common',
    'shared-mime-info', 'hicolor-icon-theme', 'dconf-service',
    'dbus', 'dbus-bin', 'systemd', 'systemd-sysv', 'libpam0g',
    'adduser', 'passwd',
}


def parse(paths):
    pkgs = {}
    for p in paths:
        opener = gzip.open if p.endswith('.gz') else open
        with opener(p, 'rt', encoding='utf-8', errors='replace') as f:
            name = fn = None
            size = 0
            deps = []
            prov = []
            for line in f:
                if line == '\n':
                    if name:
                        pkgs[name] = {'filename': fn, 'size': size,
                                      'depends': deps, 'provides': prov}
                    name = fn = None
                    size, deps, prov = 0, [], []
                    continue
                if line.startswith('Package: '):
                    name = line[9:].strip()
                elif line.startswith('Filename: '):
                    fn = line[10:].strip()
                elif line.startswith('Size: '):
                    try:
                        size = int(line[6:].strip())
                    except ValueError:
                        pass
                elif line.startswith('Depends: '):
                    deps.append(line[9:].strip())
                elif line.startswith('Provides: '):
                    prov.append(line[10:].strip())
            if name:
                pkgs[name] = {'filename': fn, 'size': size,
                              'depends': deps, 'provides': prov}
    provides = {}
    for n, d in pkgs.items():
        for pr in d['provides']:
            provides.setdefault(pr.split()[0], n)
    return pkgs, provides


def dep_names(field):
    out = []
    for group in field.split(','):
        first = group.split('|')[0].strip()   # alternatives 取第一个
        if not first:
            continue
        name = first.split('(')[0].split(':')[0].split(' ')[0].strip()
        if name:
            out.append(name)
    return out


def main():
    args = sys.argv[1:]
    if '--' not in args:
        print(__doc__)
        return 2
    i = args.index('--')
    idx = [a for a in args[:i] if not a.startswith('--')]
    rest = args[i + 1:]
    do_list = '--list' in rest
    dl_dir = None
    if '--download' in rest:
        k = rest.index('--download')
        dl_dir = rest[k + 1]
        rest = rest[:k] + rest[k + 2:]      # 摘掉 --download 与其目录参数
    roots = [a for a in rest if not a.startswith('--')]

    pkgs, provides = parse(idx)
    print('索引包数: %d' % len(pkgs))

    seen, missing = {}, set()
    q = deque(roots)
    while q:
        n = q.popleft()
        if n in seen or n in missing:
            continue
        if n in SKIP:
            missing.add(n)
            continue
        d = pkgs.get(n) or pkgs.get(provides.get(n, ''))
        if not d:
            missing.add(n)
            continue
        seen[n] = d
        for f in d['depends']:
            for dn in dep_names(f):
                if dn not in seen:
                    q.append(dn)

    total = sum(d['size'] for d in seen.values())
    print('目标: %s' % ' '.join(roots))
    print('闭包包数: %d' % len(seen))
    print('总下载量: %.1f MB' % (total / 1048576.0))
    print('排除/未解析: %d  %s' % (len(missing), ' '.join(sorted(missing)[:12])))

    if do_list:
        print('---')
        for n in sorted(seen):
            print('%s\t%s' % (seen[n]['filename'], n))
    else:
        print('体积 Top10:')
        for n, d in sorted(seen.items(), key=lambda kv: -kv[1]['size'])[:10]:
            print('  %-34s %6.1f MB' % (n, d['size'] / 1048576.0))
    return 0


if __name__ == '__main__':
    sys.exit(main())
