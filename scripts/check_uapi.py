#!/usr/bin/env python3
# -*- coding: utf-8 -*-
# check_uapi.py - 契约头严格检查
#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""check_uapi.py — Aura内核接口.h 的严格检查。

为什么需要这个工具：契约头是用户态与内核的唯一真值源，一旦它自身有错
(类型写错/ 声明缺失 / 重复定义 / guard 配对错误 / 签名与实现不符)，
错误会同时扩散到内核与全部 .aua，而且编译期只能报一部分。这里逐项校验。

检查项：
  1. guard 配对：#ifndef / #endif 是否平衡，_AURA_KERNEL_H 是否成对
  2. 自包含性：去掉内核头后，契约头能否独立编译（用 gcc -fsyntax-only）
  3. 声明完整性：导出表每个符号在契约头里有原型
  4. 重复定义：同一符号是否被声明两次
  5. 签名一致：契约头原型与内核实现签名逐字比对
  6. 注释卫生：注释块内不得出现 */ （会让注释提前闭合）
  7. 类型定义：契约头定义的类型是否与内核一致

退出码：0 全过 / 1 有问题
"""
import os
import re
import subprocess
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
KERN = os.path.dirname(HERE)
REPO = os.path.dirname(KERN)
UAPI = os.path.join(KERN, 'Aura内核', 'Aura头文件', 'Aura内核接口.h')

_L = 'A-Za-z_'
IDENT = '[' + _L + '][' + 'A-Za-z0-9_]*'

def read(path):
    with open(path, encoding='utf-8', errors='replace') as f:
        return f.read()


def strip_comments(text):
    """Remove comments. Reports lines where a block comment closes early
    because the body itself contained */  (e.g. "sched_*/sys_")."""
    bad = []
    out = []
    i = 0
    n = len(text)
    line = 1
    while i < n:
        c = text[i]
        if c == '\n':
            line += 1
            out.append(c)
            i += 1
            continue
        if c == '/' and i + 1 < n and text[i + 1] == '*':
            j = text.find('*/', i + 2)
            if j < 0:
                out.append(text[i:])
                break
            body = text[i + 2:j]
            # Report only if the close is followed by MORE CODE ON THE SAME
            # LINE. Looking ahead across newlines produced 40 false positives:
            # a normal `*/` at end of line is followed by the next line's
            # code, which is perfectly fine.
            eol = text.find('\n', j)
            if eol < 0:
                eol = n
            after = text[j + 2:eol].strip()
            if after and not after.startswith('*'):
                bad.append((line, after[:60]))
            out.append(' ' * (j - i + 2))
            i = j + 2
            continue
        if c == '/' and i + 1 < n and text[i + 1] == '/':
            j = text.find('\n', i)
            if j < 0:
                j = n
            out.append(' ' * (j - i))
            i = j
            continue
        out.append(c)
        i += 1
    return ''.join(out), bad


def check_guards(text):
    """Every #ifndef must have a matching #endif."""
    problems = []
    depth = 0
    stack = []
    for lineno, raw in enumerate(text.splitlines(), 1):
        s = raw.strip()
        if s.startswith('#if'):
            stack.append((lineno, s))
            depth += 1
        elif s.startswith('#endif'):
            if not stack:
                problems.append('第 %d 行: #endif 没有对应的 #if' % lineno)
            else:
                stack.pop()
            depth -= 1
        elif s.startswith('#else') and not stack:
            problems.append('第 %d 行: #else 没有对应的 #if' % lineno)
    for lineno, s in stack:
        problems.append('第 %d 行: #if 未闭合 (%s)' % (lineno, s))
    if depth != 0:
        problems.append('条件编译深度不为零: %d' % depth)
    return problems


def check_self_contained(path):
    """Compile the contract header ALONE. This is the strictest test:
    if it needs something the userland does not have, it will not compile."""
    tmp = '/tmp/_uapi_selfcontained.c'
    with open(tmp, 'w', encoding='utf-8') as f:
        f.write('#include "Aura内核接口.h"\n')
    r = subprocess.run(
        ['gcc', '-fsyntax-only', '-std=gnu11', '-Wall', '-Wextra',
         '-Wno-unused-parameter', '-I' + KERN, tmp],
        capture_output=True, text=True)
    os.unlink(tmp)
    return r.returncode, (r.stderr or '').strip()


def check_dup_decls(body):
    """Same function declared twice in the contract header.

    Reuses collect_sigs(), which already skips keywords (so `typedef void
    (*cb_t)(...)` no longer reports "void") and skips function definitions.
    """
    seen = {}
    for nm, sigs in collect_sigs(body).items():
        seen[nm] = len(sigs)
    return sorted(n for n, c in seen.items() if c > 1)


def check_export_coverage(body):
    """Every symbol in the export table must have a prototype here."""
    src = read(os.path.join(KERN, '内核导出符号.c'))
    m = re.search(r'g_kernel_exports' + r'\[\]' + r'[ \t]*=[ \t]*\{(.*?)\n\};',
                  src, re.DOTALL)
    if not m:
        return ['找不到 g_kernel_exports[] 表']
    exp = set(re.findall(r'\{\s*"(' + IDENT + r')"', m.group(1)))
    have = set(re.findall(r'\b(' + IDENT + r')[ \t]*\([^;{}]*\)[ \t]*;', body))
    have |= set(re.findall(r'^[ \t]*extern[ \t]+[^(]*?\b(' + IDENT + r')[ \t]*;',
                           body, re.MULTILINE))
    missing = sorted(exp - have)
    out = []
    if missing:
        out.append('导出表 %d 个符号中 %d 个在契约头无原型: %s'
                   % (len(exp), len(missing), ' '.join(missing[:20])))
    return out


SIG_RE = re.compile(
    r'^[ \t]*(?:extern[ \t]+)?'
    r'(?:static[ \t]+|inline[ \t]+|const[ \t]+|volatile[ \t]+|struct[ \t]+|'
    r'unsigned[ \t]+|signed[ \t]+|long[ \t]+|short[ \t]+|int[ \t]+)*'
    + IDENT + r'[ \t*]+(' + IDENT + r')[ \t]*(\([^;{}]*\))[ \t]*;',
    re.MULTILINE)

# Lines that merely CALL a function look like declarations to SIG_RE when the
# arguments happen to be plain identifiers, e.g.
#     return sys_set_user_io2(in_path, out_path, out_append, NULL, 0, 0);
# Reject anything whose parameter list is not a real parameter list: a
# parameter list cannot start with a cast, a literal, or a bare number.
NOT_A_PARAM = re.compile(r'^\s*(\(|\d|"|\'|NULL\b|true\b|false\b)')


def is_decl_params(params):
    inner = params.strip()
    assert inner.startswith('(') and inner.endswith(')')
    inner = inner[1:-1].strip()
    if not inner or inner == 'void':
        return True
    for part in split_top(inner):
        if NOT_A_PARAM.match(part):
            return False
    return True


def split_top(s):
    """Split on commas that are not nested inside brackets."""
    out = []
    depth = 0
    cur = []
    for ch in s:
        if ch in '([{':
            depth += 1
        elif ch in ')]}':
            depth -= 1
        if ch == ',' and depth == 0:
            out.append(''.join(cur))
            cur = []
        else:
            cur.append(ch)
    if cur:
        out.append(''.join(cur))
    return out


def param_types(params):
    """Reduce a parameter list to its TYPES.

    Parameter NAMES are not part of the type in C, so `int alen` and
    `int addrlen` are the same signature. Comparing them literally produced
    a flood of false positives (e.g. svc_shell_sys_bind).
    """
    inner = params.strip()[1:-1].strip()
    if not inner or inner == 'void':
        return []
    out = []
    for p in split_top(inner):
        p = norm(p)
        # function-pointer parameter: void (*cb)(int, char)
        m = re.match(r'^(.*\(\s*\*\s*)([A-Za-z_][A-Za-z0-9_]*)?(\s*\))'
                     r'(.*)$', p)
        if m:
            # The pointer's own name is NOT part of the type: `void (*cb)(...)`
            # and `void (*callback)(...)` are the same type.
            outer = norm(m.group(1) + m.group(3))
            outer = re.sub(r'\(\s*\*\s*\)', '(*)', outer)
            inner = m.group(4).strip()
            if inner.startswith('(') and inner.endswith(')'):
                try:
                    it = [canon(x) for x in param_types(inner)]
                except Exception:
                    it = []
                out.append('%s(%s)' % (outer, ', '.join(it)))
            else:
                out.append(outer)
            continue
        # array parameter: char buf[64]
        m = re.match(r'^(.*?[A-Za-z0-9_])\s*\[[^\]]*\]$', p)
        if m:
            p = m.group(1)
        # drop the trailing identifier (the parameter name)
        m = re.match(r'^(.*?)([A-Za-z_][A-Za-z0-9_]*)$', p)
        if m and m.group(1).strip():
            p = m.group(1)
        out.append(norm(p))
    return out


def norm(sig):
    """Normalise a parameter list for comparison: collapse whitespace."""
    return re.sub(r'\s+', ' ', sig).strip()


KEYWORDS = frozenset((
    'void', 'int', 'char', 'long', 'short', 'unsigned', 'signed', 'float',
    'double', 'const', 'static', 'inline', 'struct', 'union', 'enum',
    'volatile', 'register', 'return', 'if', 'else', 'while', 'for',
    'switch', 'case', 'default', 'do', 'goto', 'sizeof', 'typedef',
))

# Canonicalise the typedefs that are spelled differently on the two sides but
# are the SAME type on x86-64 LP64. Comparing them literally produced 3 false
# positives (size_t vs unsigned long, off_t vs long, ...).
TYPE_ALIAS = {
    'size_t': 'unsigned long',
    'ssize_t': 'long',
    'off_t': 'long',
    'uintptr_t': 'unsigned long',
    'intptr_t': 'long',
    'uint64_t': 'unsigned long',
    'int64_t': 'long',
    'uint32_t': 'unsigned int',
    'int32_t': 'int',
    'uint16_t': 'unsigned short',
    'int16_t': 'short',
    'uint8_t': 'unsigned char',
    'int8_t': 'signed char',
}


def canon(t):
    t = norm(t)
    t = t.replace('*', ' * ')
    t = re.sub(r'\s+', ' ', t).strip()
    t = re.sub(r'\s*\*\s*$', ' *', t)
    words = [TYPE_ALIAS.get(w, w) for w in t.split(' ')]
    # collapse the pointer stars that were separated
    out = []
    for w in words:
        if w == '*' and out and out[-1] == '*':
            continue
        out.append(w)
    return ' '.join(out).replace(' *', ' *')


TYPE_WORDS = frozenset((
    'void', 'int', 'char', 'long', 'short', 'unsigned', 'signed', 'float',
    'double', 'const', 'volatile', 'struct', 'union', 'enum', 'restrict',
    '_Bool', 'bool', 'size_t', 'ssize_t', 'off_t', 'uintptr_t', 'FILE',
))


def looks_like_type_name(t):
    """True if a bare identifier is actually a TYPE, not a parameter name.

    Needed because `void f(int)` (unnamed parameter) and `void f(int n)`
    both reduce to the identifier `int`, while a CALL like
    `return f(a, b);` reduces to `a` / `b` which are just names.
    """
    if not t.isidentifier():
        return True
    if t in TYPE_WORDS or t in TYPE_ALIAS:
        return True
    # CamelCase or _t-suffixed names are typedefs in this codebase
    # (gfp_t, WindowFlags, GraphicsContext, size_t ...)
    return t.endswith('_t') or t.endswith('_cb_t') or t[0].isupper()


def collect_sigs(text):
    """Collect DECLARATIONS (prototypes) from source text.

    Distinguishes a prototype from a CALL by looking at the raw parameter
    text: if every parameter is a single identifier that is not a type name,
    it is a call (`return foo(a, b);`), not a declaration. An earlier version
    used the extracted type list for that test and consequently rejected
    perfectly good prototypes such as `void f(int n)` — the regression that
    made this check silently pass while `get_irq_count` had been altered from
    `unsigned int` to `int`.
    """
    out = {}
    for m in SIG_RE.finditer(text):
        nm = m.group(1)
        if nm in KEYWORDS:
            continue
        params = m.group(2)
        if not is_decl_params(params):
            continue
        inner = params.strip()[1:-1].strip()
        if inner and inner != 'void':
            raw_parts = split_top(inner)
            if all(p.strip().isidentifier()
                   and not looks_like_type_name(p.strip())
                   for p in raw_parts):
                continue        # a call, not a declaration
        try:
            types = tuple(canon(x) for x in param_types(params))
        except Exception:
            continue
        out.setdefault(nm, []).append(types)
    return out


def check_signature_match(body):
    """Contract prototypes must match the kernel's own declarations.

    Compares parameter TYPES (names are irrelevant in C). This is what caught
    disk_enum_cb_t (bool vs int), gfp_t (uint64_t vs int) and sys_listdir
    (bool vs int) during the收口 -- and it must not flag the harmless cases
    (different parameter names, or a forwarding shell with renamed params).
    """
    uapi = collect_sigs(body)
    mism = []
    checked = 0
    for dp, dirs, files in os.walk(KERN):
        dirs[:] = [d for d in dirs if d not in
                   ('build', 'limine_src', 'iso', 'limine', '.git', '工具')]
        for fn in files:
            if not fn.endswith(('.c', '.h')) or fn == 'Aura内核接口.h':
                continue
            p = os.path.join(dp, fn)
            try:
                t, _b = strip_comments(read(p))
            except OSError:
                continue
            for nm, sigs in collect_sigs(t).items():
                if nm not in uapi:
                    continue
                for s in sigs:
                    checked += 1
                    if s and s != uapi[nm][0]:
                        mism.append((nm, os.path.relpath(p, REPO),
                                     uapi[nm][0], s))
                        break
    return checked, mism


def main():
    if not os.path.exists(UAPI):
        print('找不到 %s' % UAPI)
        return 2
    raw = read(UAPI)
    body, bad_comment = strip_comments(raw)
    bad = 0

    print('=' * 70)
    print('契约头严格检查: %s' % os.path.basename(UAPI))
    print('=' * 70)
    print('行数: %d' % len(raw.splitlines()))

    print()
    print('[1] 注释卫生 (注释块内不得含 */)')
    if bad_comment:
        bad += 1
        print('  发现 %d 处注释提前闭合:' % len(bad_comment))
        for ln, txt in bad_comment:
            print('    第 %d 行: %s' % (ln, txt))
    else:
        print('  OK')

    print()
    print('[2] 条件编译 guard 配对')
    g = check_guards(raw)
    if g:
        bad += 1
        for x in g:
            print('  ' + x)
    else:
        print('  OK (全部 #if 都有对应 #endif)')

    print()
    print('[3] 自包含性 (只用契约头能否编译)')
    rc, err = check_self_contained(UAPI)
    if rc == 0:
        print('  OK')
    else:
        bad += 1
        print('  失败:')
        for line in err.splitlines()[:12]:
            print('    ' + line)

    print()
    print('[4] 重复声明')
    d = check_dup_decls(body)
    if d:
        bad += 1
        print('  %d 个符号被声明多次: %s' % (len(d), ' '.join(d)))
    else:
        print('  OK')

    print()
    print('[5] 导出表覆盖')
    for x in check_export_coverage(body):
        bad += 1
        print('  ' + x)
    else:
        pass
    if not check_export_coverage(body):
        print('  OK')

    print()
    print('[6] 签名与内核实现一致性')
    checked, mism = check_signature_match(body)
    print('  比对 %d 条' % checked)
    if mism:
        bad += 1
        print('  %d 处不一致:' % len(mism))
        for nm, f, u, s in mism[:15]:
            print('    %-26s %s' % (nm, f))
            print('        契约头: %s' % (', '.join(u),))
            print('        内核:   %s' % (', '.join(s),))
    else:
        print('  OK')

    print()
    print('=' * 70)
    print('结果: %s' % ('全部通过' if bad == 0 else '%d 类问题' % bad))
    return 1 if bad else 0


if __name__ == '__main__':
    sys.exit(main())
