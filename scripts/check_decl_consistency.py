#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""跨文件声明/定义一致性检查器（AuraOS 内核）

背景：本项目反复因「同一函数在不同文件里的声明不一致」而编译失败：
  · kmalloc 第三参在头文件是 gfp_t(unsigned long)，某文件又声明为 int
  · sys_mkdir 参数个数与调用处不符
  · map_page_4k 在某处省略参数表
这类问题应在【写代码时】就被工具发现，而不是等编译器报错。

做法：不依赖第三方解析器（环境里未必有 pycparser），用词法级扫描：
  1. 找出所有 .c/.h 里「看起来像函数声明」的语句：
        [存储类] 返回类型 名字 (参数表) ;
     以及「函数定义」：
        [存储类] 返回类型 名字 (参数表) {
  2. 按 (名字 -> [(文件, 行号, 规范化参数表, 是否定义)]) 归并
  3. 报告：
        - 同一函数被声明成【不同签名】（P0，会编译失败）
        - 同一函数被【重复定义】（P0，链接失败）
        - 声明了但从未定义且从未使用（P1，可能是死声明）
"""
import os, re, sys, collections

HERE = os.path.dirname(os.path.abspath(__file__))
SRC = os.path.dirname(HERE)

FUNC_RE = re.compile(
    r'^[ \t]*'                                   # 行首空白
    r'(?P<pre>(?:static|extern|inline|__attribute__\s*\(\([^)]*\)\)|'
    r'const|unsigned|signed|struct\s+\w+|enum\s+\w+|union\s+\w+|'
    r'void|char|short|int|long|float|double|bool|size_t|ssize_t|'
    r'uint\w*_t|int\w*_t|gfp_t|loff_t|ino_t|pid_t|atomic_int|'
    r'[A-Za-z_]\w*|[\*\s])*)'                    # 返回类型（宽松）
    r'\b(?P<name>[A-Za-z_]\w*)\s*'               # 函数名
    r'\((?P<args>[^;{)]*(?:\([^)]*\)[^;{)]*)*)\)'  # 参数表（允许函数指针参数）
    r'\s*(?P<end>[;{])',                         # 以 ; 或 { 结束
    re.M)

# 这些名字看起来像函数调用或宏，不像声明，跳过
SKIP_NAMES = {
    'if','for','while','switch','return','sizeof','_Static_assert','static_assert',
    'defined','else','do','case','break','continue','goto','extern','typedef',
}

TYPES = {
    'void','char','short','int','long','float','double','bool','size_t','ssize_t',
    'unsigned','signed','const','struct','enum','union','static','extern','inline',
    'volatile','register','_Bool','gfp_t','loff_t','ino_t','pid_t','u8','u16','u32','u64',
    's8','s16','s32','s64','atomic_int','uint8_t','uint16_t','uint32_t','uint64_t',
    'int8_t','int16_t','int32_t','int64_t','uintptr_t','intptr_t','__attribute__','used',
    'noreturn','packed','aligned','__asm__','__volatile__','va_list','FILE','FILEP',
}


def norm_type(t: str) -> str:
    """规范化类型串：去多余空白、统一空格，便于比较。"""
    t = re.sub(r'\s+', ' ', t.strip())
    return t


def norm_args(a: str) -> str:
    """规范化参数表：去参数名（只留类型），因为声明与定义的参数名常不同。"""
    a = a.strip()
    if a in ('', 'void'):
        return 'void'
    parts = split_args(a)
    out = []
    for p in parts:
        p = re.sub(r'\s+', ' ', p.strip())
        if not p:
            continue
        # 去掉末尾的参数名（若最后一个词不是类型关键字且不是 * 结尾）
        toks = p.split(' ')
        if len(toks) >= 2 and toks[-1] and not toks[-1].endswith('*') \
           and toks[-1] not in TYPES and re.match(r'^[A-Za-z_]\w*$', toks[-1]):
            # 保留数组形式 [] 
            if '[' in toks[-1]:
                pass
            else:
                toks = toks[:-1]
        out.append(' '.join(toks))
    return ','.join(out) if out else 'void'


def split_args(a: str):
    """按顶层逗号切分参数表（忽略括号里的逗号，以支持函数指针参数）。"""
    parts, depth, cur = [], 0, ''
    for ch in a:
        if ch == '(':
            depth += 1
        elif ch == ')':
            depth -= 1
        if ch == ',' and depth == 0:
            parts.append(cur); cur = ''
        else:
            cur += ch
    if cur.strip():
        parts.append(cur)
    return parts


def strip_comments(text: str) -> str:
    """去注释，但用等长空白替换，以保持行号与列位置。"""
    out = []
    i, n = 0, len(text)
    while i < n:
        if text.startswith('/*', i):
            j = text.find('*/', i + 2)
            j = n if j < 0 else j + 2
            out.append(re.sub(r'[^\n]', ' ', text[i:j]))
            i = j
        elif text.startswith('//', i):
            j = text.find('\n', i)
            j = n if j < 0 else j
            out.append(' ' * (j - i))
            i = j
        elif text[i] == '"' or text[i] == "'":
            q = text[i]
            j = i + 1
            while j < n and text[j] != q:
                if text[j] == '\\':
                    j += 1
                j += 1
            j = min(j + 1, n)
            out.append(re.sub(r'[^\n]', ' ', text[i:j]))
            i = j
        else:
            out.append(text[i]); i += 1
    return ''.join(out)


def scan(path: str):
    raw = open(path, encoding='utf-8', errors='replace').read()
    text = strip_comments(raw)
    found = []
    for m in FUNC_RE.finditer(text):
        name = m.group('name')
        if name in SKIP_NAMES:
            continue
        pre = norm_type(m.group('pre'))
        # 若 pre 只含类型关键字或为空，说明像声明；否则很可能是语句（如 a = b(c)）
        if not pre:
            continue
        # 排除明显是语句的：pre 以 ; 或 ) 结尾，或含 =
        if '=' in pre or pre.endswith(';'):
            continue
        # 排除宏定义的续行
        if raw[max(0, m.start()-1):m.start()] == '#':
            continue
        line = text.count('\n', 0, m.start()) + 1
        found.append((name, pre, norm_args(m.group('args')), m.group('end') == '{', path, line))
    return found


def main():
    entries = collections.defaultdict(list)
    for root, _dirs, files in os.walk(SRC):
        if 'limine_src' in root or os.sep + 'build' in root or '.git' in root:
            continue
        for f in files:
            if f.endswith(('.c', '.h')):
                p = os.path.join(root, f)
                for e in scan(p):
                    entries[e[0]].append(e)

    p0_sig, p0_dup, p1_decl = [], [], []
    for name, lst in sorted(entries.items()):
        sigs = collections.defaultdict(list)
        for (n, pre, args, is_def, path, line) in lst:
            sigs[(pre, args)].append((path, line, is_def))
        if len(sigs) > 1:
            # 排除"定义与声明参数名不同"已由 norm_args 处理；
            # 但 static 与 extern 的差别不算冲突
            keys = list(sigs.keys())
            # 若某个签名是 static 定义、另一些是非 static 声明，属正常
            bases = set()
            for (pre, args) in keys:
                bases.add((pre.replace('static ', '').replace('extern ', ''), args))
            if len(bases) > 1:
                p0_sig.append((name, sigs))
        defs = [(p, l) for (n, pre, args, d, p, l) in lst if d]
        if len(defs) > 1:
            p0_dup.append((name, defs))
        if not defs:
            p1_decl.append((name, lst))

    def rel(p):
        try:
            return os.path.relpath(p, SRC)
        except Exception:
            return p

    print("=" * 72)
    print("跨文件声明/定义一致性检查")
    print("=" * 72)
    print("扫描到有名函数条目: %d 个" % len(entries))

    print("\n--- P0: 同一函数存在【不同签名】(%d) ---" % len(p0_sig))
    for name, sigs in p0_sig[:40]:
        print("  %s:" % name)
        for (pre, args), locs in sigs.items():
            loc = locs[0]
            print("      %s %s(%s)   <- %s:%d%s" % (
                pre, name, args, rel(loc[0]), loc[1], "  [定义]" if loc[2] else ""))
    if not p0_sig:
        print("  （无）")

    print("\n--- P0: 同一函数被【重复定义】(%d) ---" % len(p0_dup))
    for name, defs in p0_dup[:40]:
        print("  %s:" % name)
        for p, l in defs:
            print("      %s:%d" % (rel(p), l))
    if not p0_dup:
        print("  （无）")

    print("\n--- P1: 只有声明、从未定义 (%d) ---" % len(p1_decl))
    for name, lst in p1_decl[:30]:
        loc = lst[0]
        print("  %-30s %s:%d" % (name, rel(loc[4]), loc[5]))
    if not p1_decl:
        print("  （无）")
    print()
    return 0


if __name__ == '__main__':
    sys.exit(main())
