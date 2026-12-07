#!/usr/bin/env python3
# -*- coding: utf-8 -*-
# check_abi_sign.py - ABI declaration-level consistency check.
#
# Third layer of ABI checking:
#   check_exports.py    counts the export table only, compares nothing.
#   check_aura_syms.py  compares symbol NAMES against .aua references.
#   this tool           verifies every exported symbol actually HAS a
#                       function declaration in some kernel header, and
#                       that no name is registered twice.
# Goal: catch interface drift at BUILD time instead of runtime
#       (relocation failure / infinite reload).

import os
import re
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
KERN = os.path.dirname(HERE)
REPO = os.path.dirname(KERN)
EXPORT_C = os.path.join(KERN, '内核导出符号.c')
SKIP = ('limine_src', 'build', 'iso', 'limine', '.git', '_backup')

# Headers to scan. BOTH trees matter:
#   - kernel headers declare kmalloc, window_create, fbcon_*, ...
#   - user headers (app_framework.h / ulib.h / uextra.h) declare gc_*, disk_*,
#     app_*, desktop_* ... because kernel and userland are two independent
#     builds (different CFLAGS, different link base). The kernel reaches the
#     user headers through -I, so a missing declaration there is just as
#     fatal -- it is exactly the drift this tool exists to catch.
HEADER_ROOTS = (KERN, os.path.join(REPO, '用户态源码'))

# Build identifier pattern from parts, so the raw bracket expression never
# appears literally (some shells choke on it when this file is regenerated).
_LETTER = 'A-Za-z'
_UNDER = '_'
IDENT = '[' + _LETTER + _UNDER + '][' + _LETTER + '0-9' + _UNDER + ']*'

# A function declaration: optional extern/static/inline/const/volatile, a return
# type (possibly a pointer, possibly with a tag like 'struct Foo'), a name, a
# parameter list, then ';'. Only the NAME is captured -- this tool checks
# existence and uniqueness, not type compatibility.
#
# The return type is matched loosely on purpose: it may be 'void', 'int',
# 'struct Window*', 'unsigned long', 'char* const*', ... Requiring an exact
# shape here produced ~170 false positives on the first run.
#
# The parameter list tolerates nested parens so function-pointer parameters
# match: 'void keyboard_set_callback(void (*cb)(uint8_t, char, bool));' has an
# inner ')' that a flat '[^;)]*' trips on. Newlines are allowed because
# several prototypes wrap their parameters across lines.
DECL_RE = re.compile(
    r'^[ \t]*(?:extern[ \t]+)?'
    r'(?:static[ \t]+|inline[ \t]+|const[ \t]+|volatile[ \t]+|struct[ \t]+|'
    r'unsigned[ \t]+|signed[ \t]+|long[ \t]+|short[ \t]+)*'
    + IDENT + r'[ \t*]+'
    + '(' + IDENT + r')[ \t]*\(([^;{}]*)\)[ \t]*;',
    re.MULTILINE)

# A data declaration: extern int g_fb_height;  (no parentheses)
DATA_RE = re.compile(
    r'^[ \t]*(?:extern[ \t]+)?'
    r'(?:static[ \t]+|const[ \t]+|volatile[ \t]+|struct[ \t]+|'
    r'unsigned[ \t]+|signed[ \t]+|long[ \t]+|int[ \t]+|char[ \t]+)*'
    + IDENT + r'[ \t*]+'
    + '(' + IDENT + r')[ \t]*(?:=[^;]*)?;',
    re.MULTILINE)

# An export-table entry:  {"name", (void *)impl},
EXPORT_RE = re.compile(r'\{[ \t]*"(' + IDENT + r')"[ \t]*,')

# A forwarding shell:  static int svc_shell_foo(void) {
SHELL_RE = re.compile(r'(' + IDENT + r')[ \t]*\([ \t]*void[ \t]*\)[ \t]*\{')

# The service name it dispatches to:  svc_lookup("foo")
LOOKUP_RE = re.compile(r'svc_lookup\([ \t]*"(' + IDENT + r')"')


def strip_comments(s):
    """Remove block and line comments so commented-out code is not parsed."""
    s = re.sub(r'/\*.*?\*/', ' ', s, flags=re.DOTALL)
    s = re.sub(r'//[^\n]*', ' ', s)
    return s


def collect_decls():
    """Walk every kernel header, return {func_name: [header_relpath, ...]}.

    Declarations for exported symbols are NOT all in one header -- e.g.
    kmalloc is in Aura内核唯一总契约头.h, fbcon_draw_char is in 驱动文件/fbcon.h,
    window_create is in Aura内核唯一总契约头.h but grouped under app_framework.h.
    So the scan must cover all headers, not just the main one.

    .c files are scanned as well, and that is not cosmetic: 162 extern
    prototypes for exported symbols live directly in 内核导出符号.c, right
    next to the table that exports them. Restricting the scan to headers
    made all of them look "undeclared" when they are in fact declared
    exactly where the export table is built. That was a false positive in
    the first version of this tool.
    """
    decls = {}
    for root in HEADER_ROOTS:
        if not os.path.isdir(root):
            continue
        for dirpath, dirs, files in os.walk(root):
            dirs[:] = [d for d in dirs if d not in SKIP]
            for fn in files:
                if not (fn.endswith('.h') or fn.endswith('.c')):
                    continue
                path = os.path.join(dirpath, fn)
                try:
                    with open(path, encoding='utf-8',
                              errors='replace') as f:
                        text = strip_comments(f.read())
                except OSError:
                    continue
                rel = os.path.relpath(path, REPO)
                # Exported symbols come in two flavours: functions AND data
                # (apps read/write g_fb_width, g_boot_info directly). Both
                # need a declaration; collect each with its own pattern.
                for rx in (DECL_RE, DATA_RE):
                    for m in rx.finditer(text):
                        # group(1) = name (return type/params non-capturing)
                        name = m.group(1)
                        if name in ('if', 'for', 'while', 'switch',
                                    'return', 'sizeof'):
                            continue
                        lst = decls.setdefault(name, [])
                        if rel not in lst:
                            lst.append(rel)
    return decls


def collect_exports():
    """Return (names_in_order, duplicated_names) from g_kernel_exports[].

    Only the table body is scanned, not the forwarding shells above it --
    otherwise every svc_shell_* would look like a duplicate entry.
    """
    with open(EXPORT_C, encoding='utf-8', errors='replace') as f:
        src = f.read()
    m = re.search(r'g_kernel_exports' + r'\[\]' + r'[ \t]*=[ \t]*\{(.*?)\n\};',
                  src, re.DOTALL)
    body = m.group(1) if m else src
    names = EXPORT_RE.findall(body)
    dup = set()
    for i, n in enumerate(names):
        if n in names[:i]:
            dup.add(n)
    return names, dup


def collect_shells():
    """Return [(shell_func_name, service_name_or_None), ...] for svc_shell_*."""
    with open(EXPORT_C, encoding='utf-8', errors='replace') as f:
        src = f.read()
    out = []
    for fm in SHELL_RE.finditer(src):
        fn = fm.group(1)
        if not fn.startswith('svc_shell_'):
            continue
        lm = LOOKUP_RE.search(src[fm.end():fm.end() + 400])
        out.append((fn, lm.group(1) if lm else None))
    return out


def main():
    quiet = '--quiet' in sys.argv

    if not os.path.exists(EXPORT_C):
        print('cannot find %s' % EXPORT_C)
        return 2

    decls = collect_decls()
    names, dup = collect_exports()
    shells = collect_shells()
    exported = set(names)
    shell_set = set(fn for fn, _ in shells)

    if not quiet:
        print('导出表条目: %d (去重后 %d)' % (len(names), len(exported)))
        print('内核头文件函数声明: %d' % len(decls))
        print('svc_shell_ 转发口: %d' % len(shells))
        print('-' * 68)

    problems = 0

    # Check 1: every exported symbol must have a function declaration.
    missing = sorted(n for n in exported if n not in decls)
    if missing:
        problems += 1
        print('[声明缺失] 以下导出符号在头文件里没有函数声明 (%d 个):' % len(missing))
        for n in missing:
            hint = ''
            if ('svc_shell_' + n) in shell_set:
                hint = '  <- svc_shell_ 转发口, 本体不导出, 属正常'
            print('    %-34s%s' % (n, hint))
        print()

    # Check 2: no name may be registered twice in the table.
    if dup:
        problems += 1
        print('[重名登记] 以下符号在导出表中登记了多次 (%d 个):' % len(dup))
        for n in sorted(dup):
            print('    %s' % n)
        print()

    # Check 3: svc_shell_foo should dispatch to svc_lookup("foo").
    # A mismatch is not necessarily wrong (some are deliberately renamed),
    # so this one only reports, never fails the build.
    odd = []
    for fn, svc in shells:
        if svc is None:
            continue
        expect = fn[len('svc_shell_'):]
        if svc != expect:
            odd.append((fn, svc, expect))
    if odd and not quiet:
        print('[转发名不一致] 薄壳名与 svc_lookup 的服务名不同 (%d 个, 仅提示):'
              % len(odd))
        for fn, svc, expect in odd:
            print('    %-36s lookup("%s")  期望 "%s"' % (fn, svc, expect))
        print()

    if not quiet:
        print('-' * 68)

    if problems:
        print('结果: %d 类问题 -- 接口声明层已漂移, 用户态可能拿不到声明, '
              '或加载期重定位失败。' % problems)
        return 1

    print('结果: 导出表 %d 条全部有对应声明, 且无重名登记。' % len(exported))
    return 0


if __name__ == '__main__':
    sys.exit(main())
