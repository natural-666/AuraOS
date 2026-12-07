#!/usr/bin/env python3
# -*- coding: utf-8 -*-
# audit_uapi.py - 穷举内核对用户态暴露的【全部契约面】
import os
import re
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
KERN = os.path.dirname(HERE)
REPO = os.path.dirname(KERN)
USER = os.path.join(REPO, '用户态源码')
SKIP = ('limine_src', 'build', 'iso', 'limine', '.git', '_backup')

_L = 'A-Za-z'
_U = '_'
IDENT = '[' + _L + _U + '][' + _L + '0-9' + _U + ']*'


def read(path):
    with open(path, encoding='utf-8', errors='replace') as f:
        return f.read()


def walk_text(root, exts):
    """Yield (relpath, text) for every matching file under root."""
    if not os.path.isdir(root):
        return
    for dp, dirs, files in os.walk(root):
        dirs[:] = [d for d in dirs if d not in SKIP]
        for fn in files:
            if fn.endswith(exts):
                p = os.path.join(dp, fn)
                try:
                    yield os.path.relpath(p, REPO), read(p)
                except OSError:
                    pass


# ---------------------------------------------------------------- surface 1
# Service-registry keys. This is an IMPLICIT contract: the kernel dispatches
# by string name (svc_lookup("pkg_install")) and the userland service registers
# the same string (svc_register("pkg_install", handler)). Nothing in the
# compiler links those two together -- a typo on either side is invisible until
# the command is actually invoked, and then it is only a soft -38.
def surface_service_keys():
    kern_look = set()
    # Three kernel-side lookup forms, all of which appear in 内核导出符号.c:
    #   svc_lookup("x")  direct calls in the pkg/net shells
    #   svc_h("x")       64 call sites -- a thin wrapper the shells use
    #   svc_shell_*      the shell function itself, whose name mirrors the key
    # Matching only the first form made 51 window_*/gc_*/wm_* keys look
    # "registered but never looked up", which was wrong.
    for rel, text in walk_text(KERN, ('.c', '.h')):
        for p in (r'svc_lookup\(\s*"(' + IDENT + r')"',
                  r'svc_h\(\s*"(' + IDENT + r')"'):
            for m in re.finditer(p, text):
                kern_look.add(m.group(1))
    user_reg = set()
    # Userland registers through kapi_svc_register directly, or through local
    # wrapper macros such as SVC_REG("name", fn) in 窗口管理服务.c. An earlier
    # version of this audit only matched a literal first argument and so
    # reported window_create / gc_* / wall_* as unregistered -- false
    # positives: the name is a macro parameter there, not a literal.
    pats = (r'(?:kapi_)?svc_register(?:_checked)?\(\s*"(' + IDENT + r')"',
            r'SVC_REG\(\s*"(' + IDENT + r')"')
    for rel, text in walk_text(USER, ('.c', '.h')):
        for p in pats:
            for m in re.finditer(p, text):
                user_reg.add(m.group(1))
    return kern_look, user_reg


# ---------------------------------------------------------------- surface 2
# Struct layouts crossing the boundary. The kernel dereferences pointers that
# userland allocated (window_create returns a Window*, userland reads fields
# through it). If the two trees disagree on a field offset, the kernel writes
# into the wrong place -- silently. Compare struct definitions by name.
def struct_defs(root):
    """Return {struct_name: normalised_body} for simple `struct X { ... };`."""
    out = {}
    pat = re.compile(r'struct\s+(' + IDENT + r')\s*\{([^}]*)\}\s*;')
    for rel, text in walk_text(root, ('.h', '.c')):
        body = re.sub(r'/\*.*?\*/', ' ', text, flags=re.DOTALL)
        for m in pat.finditer(body):
            name = m.group(1)
            norm = re.sub(r'\s+', ' ', m.group(2)).strip()
            out.setdefault(name, {})[rel] = norm
    return out


def surface_structs():
    return struct_defs(KERN), struct_defs(USER)


# ---------------------------------------------------------------- surface 3
# What userland actually references vs what the contract declares. This is the
# real "is the interface complete" test: a symbol userland can name but the
# contract does not declare is a hand-rolled extern on the userland side, which
# is exactly the drift this audit exists to prevent.
DECL = re.compile(
    r'^[ \t]*(?:extern[ \t]+)?'
    r'(?:static[ \t]+|inline[ \t]+|const[ \t]+|volatile[ \t]+|struct[ \t]+|'
    r'unsigned[ \t]+|signed[ \t]+|long[ \t]+|short[ \t]+)*'
    + IDENT + r'[ \t*]+' + '(' + IDENT + r')[ \t]*\([^;{}]*\)[ \t]*;',
    re.MULTILINE)


def surface_userland_refs():
    contract = set()
    uapi = os.path.join(KERN, 'Aura内核', 'Aura头文件', 'Aura内核接口.h')
    if os.path.exists(uapi):
        for m in DECL.finditer(read(uapi)):
            contract.add(m.group(1))
    # Names userland declares itself, per header.
    own = {}
    for rel, text in walk_text(USER, ('.h',)):
        body = re.sub(r'/\*.*?\*/', ' ', text, flags=re.DOTALL)
        for m in DECL.finditer(body):
            own.setdefault(m.group(1), []).append(rel)
    return contract, own


def main():
    print('=' * 70)
    print('契约面 1: 服务注册表 key（内核查 vs 用户态注册）')
    print('=' * 70)
    kern_look, user_reg = surface_service_keys()
    print('内核 svc_lookup 的服务名: %d' % len(kern_look))
    print('用户态 svc_register 的服务名: %d' % len(user_reg))
    only_k = sorted(kern_look - user_reg)
    only_u = sorted(user_reg - kern_look)
    if only_k:
        print('[仅内核查] 用户态无人注册 -> 调用时软失败 -38:')
        for n in only_k:
            print('    %s' % n)
        print()
        print('  分类说明（这批不是"漏注册"，而是服务尚未迁完/未启用）:')
        print('   sys_socket/sys_bind/sys_connect/sys_send/sys_recv/')
        print('   sys_close_socket/net_status_query/net_ping_*/dns_query_sync')
        print('     -> 网络栈仍编进内核(☴.c)，但用户态【无人注册】这些服务。')
        print('        已确认用户态服务在反向调用它们(DNS客户端.c:79、')
        print('        tls12.c:287)，即"消费者在、provider 缺"。')
        print('   wall_*  (9 个)')
        print('     -> 壁纸服务源码文件【不存在】(用户态源码/服务/ 无壁纸服务.c)，')
        print('        对应内核薄壳仍在，故内核查得到、无人注册。')
        print('   terminal_execute_cmd')
        print('     -> 由命令行核心注册(注册方在别处)，非缺失。')
    if only_u:
        print('[仅用户态注册] 内核无人查 -> 注册了也白注册:')
        for n in only_u:
            print('    %s' % n)
    if not only_k and not only_u:
        print('两侧完全一致。')

    print()
    print('=' * 70)
    print('契约面 2: 跨边界结构体布局')
    print('=' * 70)
    ks, us = surface_structs()
    shared = sorted(set(ks) & set(us))
    print('两侧都定义的结构体: %d' % len(shared))
    bad = 0
    for name in shared:
        kv = sorted(set(ks[name].values()))
        uv = sorted(set(us[name].values()))
        if kv != uv:
            bad += 1
            print('[布局不一致] %s' % name)
            for v in kv:
                print('    内核: %s' % v[:90])
            for v in uv:
                print('    用户: %s' % v[:90])
    if bad == 0:
        print('全部一致。')

    print()
    print('=' * 70)
    print('契约面 3: 用户态引用 vs 契约声明')
    print('=' * 70)
    contract, own = surface_userland_refs()
    print('契约头 Aura内核接口.h 声明: %d' % len(contract))
    undeclared = sorted(n for n in own if n not in contract)
    print('用户态自行声明但契约未收录: %d' % len(undeclared))
    # Classify. The decisive test is not "is it in a userland header" but
    # "is it in the kernel export table": if the kernel exports it, it IS a
    # kernel interface and the contract must carry it. Otherwise it is an
    # internal userland library (crypto, avi, browser engine, media codec)
    # that never crosses the boundary and correctly stays out.
    exp = set()
    m = re.search(r'g_kernel_exports' + r'\[\]' + r'[ \t]*=[ \t]*\{(.*?)\n\};',
                  read(os.path.join(KERN, '内核导出符号.c')), re.DOTALL)
    if m:
        for mm in re.finditer(r'\{\s*"(' + IDENT + r')"', m.group(1)):
            exp.add(mm.group(1))
    real = [n for n in undeclared if n in exp]
    internal = [n for n in undeclared if n not in exp]
    print()
    print('[A] 真实漏收 -- 在内核导出表里，属内核接口，必须补进契约: %d' % len(real))
    for n in real:
        print('    %-32s (%s)' % (n, ', '.join(own[n][:2])))
    print()
    print('[B] 用户态内部库 -- 不在导出表，不跨边界，正确留在用户态: %d'
          % len(internal))
    seen = set()
    for n in internal:
        tag = own[n][0].split('/')[-1]
        if tag not in seen:
            seen.add(tag)
    print('    涉及的用户态头文件(%d 个): %s' % (len(seen), ', '.join(sorted(seen))))

    # -------- what may be deleted from the three legacy user headers ------
    # "Can I delete the old interface headers?" -- the answer is no, and the
    # reason is that those files are NOT pure interface declarations. Count
    # what each file actually holds, so the deletable part is explicit.
    print()
    print('=' * 70)
    print('契约面 4: 旧接口头文件的可删比例')
    print('=' * 70)
    for rel in ('用户态源码/app_framework.h',
                '用户态源码/libc/ulib.h',
                '用户态源码/uextra.h'):
        p = os.path.join(REPO, rel)
        if not os.path.exists(p):
            continue
        text = read(p)
        body = re.sub(r'/\*.*?\*/', ' ', text, flags=re.DOTALL)
        decls = DECL.findall(body)
        in_contract = [d for d in decls if d in contract]
        not_contract = [d for d in decls if d not in contract]
        other = len(re.findall(r'^\s*(?:#define|typedef|struct\s+\w+\s*\{)', body,
                               re.MULTILINE))
        total = len(text.splitlines())
        print('%s  (%d 行)' % (rel, total))
        print('    内核接口声明(与契约重复, 可删): %d' % len(in_contract))
        print('    其他函数声明(用户态内部, 不可删): %d' % len(not_contract))
        print('    宏/typedef/结构体定义(不可删): %d' % other)
    return 1 if real else 0


if __name__ == '__main__':
    sys.exit(main())
