#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
生成 compile_commands.json —— clangd 的编译数据库。

为什么需要它
------------
clangd 在没有 compile_commands.json 时用回退模式（"clang <源文件>"），其
工作目录是【工作区根目录】，于是内核源码里的相对 -I 全部指错位置，
总契约头 Aura内核唯一总契约头.h 找不到 → 头里的类型/宏/函数声明全部"消失" →
每个用到它们的行都报一条错，一个根因炸出二十几条误报。

有 compile_commands.json 时，clangd 直接用它给出的编译命令，include 路径
由构建系统决定，搬家 / 改目录都不会再坏。

用法（在 内核源码 目录下，Windows Python）：
    py -3 scripts/gen_compile_db.py
    py -3 scripts/gen_compile_db.py --out AuraOS生成/compile_commands.json

实现说明
--------
直接解析 Makefile 里的 C_SOURCES / CFLAGS（而不是硬编码一份旗标），
避免"旗标在两处各写一遍、漂移后没人知道"的老问题。
"""

import json
import os
import re
import shlex
import sys

# ============================================================================
# 路径定位 —— 【2026-12-07 改为向上搜索】
# ----------------------------------------------------------------------------
# 本脚本原先放在 内核源码/ 下的一个子目录里，用 `dirname(dirname(__file__))`
# 得到 内核源码/。并入仓库根 scripts/ 后，同样的写法得到的是【仓库根】，
# 而本脚本需要的是【内核源码/】—— 于是 Makefile 找不到、生成的
# compile_commands.json 里 -I 路径全错（IDE 会满屏误报）。
# 改为：先向上找到仓库根（同时含 内核源码/ 与 用户态源码/），再定位 内核源码/。
# 这样脚本放哪都能用。
# ============================================================================
def _find_repo_root(start):
    cur = start
    for _ in range(8):
        if (os.path.isdir(os.path.join(cur, '内核源码')) and
                os.path.isdir(os.path.join(cur, '用户态源码'))):
            return cur
        parent = os.path.dirname(cur)
        if parent == cur:
            break
        cur = parent
    return ''


WORKSPACE = _find_repo_root(os.path.dirname(os.path.abspath(__file__)))
if not WORKSPACE:
    sys.stderr.write("FAIL: 找不到仓库根（应从 scripts/ 向上找到含 内核源码/ 与 用户态源码/ 的目录）\n")
    sys.exit(1)
ROOT = os.path.join(WORKSPACE, '内核源码')       # 内核源码/
USER_DIR = os.path.join(WORKSPACE, '用户态源码')

# 用户态通用旗标（取自 用户态源码/build_real.sh 的真机编译标志；
# 不加 -w —— 真实构建静默告警，IDE 应当把真实问题显示出来）。
USER_CFLAGS = [
    '-ffreestanding', '-fno-builtin', '-fno-stack-protector', '-mno-red-zone', '-m64',
    '-fno-pic', '-fno-pie', '-fno-exceptions', '-fno-asynchronous-unwind-tables',
    '-mcmodel=large', '-O1',
]
USER_INCLUDE_DIRS = ['libc', 'dt/Aura图形渲染引擎']
# 与内核一致的噪音抑制项
NOISE_FLAGS = [
    '-Wno-unused-function', '-Wno-unused-variable', '-Wno-int-conversion',
    '-Wno-incompatible-pointer-types', '-Wno-discarded-qualifiers',
    '-Wno-address-of-packed-member', '-Wno-format',
]
# 扫描用户态时跳过的目录
SKIP_DIRS = {'第三方', 'build', 'node_modules', '__pycache__', '.git', 'deb包'}


def strip_comments(text):
    """去掉整行注释（Makefile 里注释以 # 开头）。"""
    return '\n'.join(l for l in text.splitlines() if not l.strip().startswith('#'))


def read_makefile():
    path = os.path.join(ROOT, 'Makefile')
    with open(path, 'r', encoding='utf-8', errors='replace') as f:
        return f.read()


def get_var(text, name):
    """取 Makefile 里 VAR = ... 的值（取最后一次赋值）。"""
    val = None
    pat = r'^\s*' + re.escape(name) + r'\s*:?=\s*(.*)$'
    for m in re.finditer(pat, text, re.M):
        val = m.group(1).strip()
    return val


def get_list(text, name):
    """取 Makefile 里的续行列表（C_SOURCES / CFLAGS）。"""
    out = []
    collecting = False
    pat = r'^\s*' + re.escape(name) + r'\s*:?=\s*'
    for line in text.splitlines():
        if not collecting:
            if re.match(pat, line):
                collecting = True
                out.append(re.sub(pat, '', line))
            continue
        out.append(line)
        if not out[-1].rstrip().endswith('\\'):
            collecting = False
    # 去掉每行末尾的续行反斜杠（它是 Makefile 的续行语法，不是内容的一部分）
    return '\n'.join(l.rstrip().rstrip('\\').rstrip() for l in out)


def expand(text, variables):
    """展开 $(VAR) 引用。"""
    def repl(m):
        return variables.get(m.group(1), '')
    prev = None
    while prev != text:
        prev = text
        text = re.sub(r'\$\((\w+)\)', repl, text)
    return text


def split_flags(flags_text):
    """把旗标串切成参数列表（保留带引号路径的完整性）。"""
    out = []
    for chunk in flags_text.split('\n'):
        chunk = chunk.strip().rstrip('\\').strip()
        if not chunk:
            continue
        try:
            out.extend(shlex.split(chunk, posix=True))
        except ValueError:
            out.extend(chunk.split())
    return out


def win_path(path):
    """把 WSL 路径 /mnt/c/... 转成 Windows 风格 C:/...。

    构建在 WSL 下、IDE 在 Windows 时，若数据库里是 WSL 路径，Windows 版
    clangd 读不了（它按 Windows 路径去找源文件）。因此不管从哪边生成，
    统一输出 Windows 风格路径。
    """
    if os.name == 'nt':
        return path
    m = re.match(r'^/mnt/([a-zA-Z])/(.*)$', path.replace('\\', '/'))
    if m:
        return m.group(1).upper() + ':/' + m.group(2)
    return path


def user_entries():
    """用户态：按通用旗标登记。

    用户态没有统一 Makefile（多个 build_*.sh 脚本，旗标略有差异），因此这里
    统一登记一份可用旗标 —— 目的是让 IDE 能解析 include、不再报"头文件找不到"
    这类假错，而不是逐字复刻每个脚本的旗标。
    """
    if not os.path.isdir(USER_DIR):
        return []
    includes = ['-I' + win_path(USER_DIR), '-I' + win_path(ROOT)]
    for d in USER_INCLUDE_DIRS:
        p = os.path.join(USER_DIR, d)
        if os.path.isdir(p):
            includes.append('-I' + win_path(p))

    entries = []
    for root, dirs, files in os.walk(USER_DIR):
        dirs[:] = [d for d in dirs if d not in SKIP_DIRS]
        for fn in sorted(files):
            if not fn.endswith('.c'):
                continue
            src_abs = os.path.join(root, fn)
            obj = os.path.splitext(src_abs)[0] + '.o'
            cmd = ' '.join(['gcc'] + USER_CFLAGS + includes + NOISE_FLAGS +
                           ['-c', '-o', '"%s"' % win_path(obj), '"%s"' % win_path(src_abs)])
            entries.append({
                'directory': win_path(root),
                'file': win_path(src_abs),
                'command': cmd,
            })
    return entries


def main():
    text = strip_comments(read_makefile())

    src_dir = get_var(text, 'SRC_DIR') or '.'
    build_dir = get_var(text, 'BUILD_DIR') or 'build'
    cc = get_var(text, 'CC') or 'gcc'

    # APP_DIR 在 Makefile 里是 := $(firstword $(wildcard ...))，按实际存在性判定
    app_dir = os.path.normpath(os.path.join(ROOT, '..', '用户态源码'))
    app_dir = app_dir.replace('\\', '/') if os.path.isdir(app_dir) else ''

    variables = {
        'SRC_DIR': src_dir,
        'BUILD_DIR': build_dir,
        'APP_DIR': app_dir,
        'CC': cc,
    }

    sources = [s.strip() for s in expand(get_list(text, 'C_SOURCES'), variables).split('\n')]
    sources = [s for s in sources if s.endswith('.c')]
    if not sources:
        print('解析失败：没有从 Makefile 取到源文件列表')
        return 1

    cflags = split_flags(expand(get_list(text, 'CFLAGS'), variables))

    entries = []
    for src in sources:
        src_abs = os.path.normpath(os.path.join(ROOT, src))
        rel = os.path.relpath(src_abs, ROOT)
        obj_rel = os.path.join(build_dir, os.path.splitext(rel)[0] + '.o')
        obj_abs = os.path.normpath(os.path.join(ROOT, obj_rel))
        cmd = ' '.join([cc] + cflags +
                       ['-c', '-o', '"%s"' % win_path(obj_abs), '"%s"' % win_path(src_abs)])
        entries.append({
            'directory': win_path(ROOT),
            'file': win_path(src_abs),
            'command': cmd,
        })

    entries += user_entries()

    # 输出到【工作区根】：clangd 从源文件目录逐级向上查找 compile_commands.json，
    # 根目录这一份对工作区内所有目录生效（内核 / 用户态 / as 全部覆盖）。
    # 只保留这一份 —— 内核源码下再放一份会出现"两份不一致"，clangd 取最近的
    # 那份，反而更难维护。
    out = os.path.join(WORKSPACE, 'compile_commands.json')
    if len(sys.argv) > 2 and sys.argv[1] == '--out':
        out = os.path.abspath(sys.argv[2])
    with open(out, 'w', encoding='utf-8') as f:
        json.dump(entries, f, ensure_ascii=False, indent=1)

    print('已生成 %s（%d 个编译单元）' % (out, len(entries)))
    return 0


if __name__ == '__main__':
    sys.exit(main())
