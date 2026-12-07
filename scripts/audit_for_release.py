#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""audit_for_release.py —— 开源前体检

检查项（每一项都对应一次真实踩坑或 GitHub 的硬性要求）：
  1. 绝对路径泄漏（含本机用户名）—— 别人克隆后必然失效
  2. 敏感信息（密钥/token/密码）
  3. 超大文件（GitHub 单文件 100MB 硬限、仓库 1GB 建议上限）
  4. 构建产物残留
  5. 根 LICENSE / README / .gitignore / .gitattributes
  6. CI 配置是否指向真实存在的目标
"""
import os, re, sys

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(HERE)
SKIP_DIR = {'.git', 'node_modules', '__pycache__'}

TEXT_EXT = {'.c', '.h', '.md', '.sh', '.py', '.ps1', '.yaml', '.yml', '.rs',
            '.json', '.txt', '.S', '.ld', '.toml', '.cfg', '.conf', '.ts', '.js'}

def walk_files():
    for dp, dns, fns in os.walk(ROOT):
        dns[:] = [d for d in dns if d not in SKIP_DIR]
        for fn in fns:
            yield os.path.join(dp, fn)

# ---------- 1. 绝对路径泄漏 ----------
ABS_PATTERNS = [
    re.compile(r'/mnt/[a-z]/Users/[A-Za-z0-9._-]+'),
    re.compile(r'[A-Za-z]:[\\/]Users[\\/][A-Za-z0-9._-]+'),
    re.compile(r'/home/[A-Za-z0-9._-]+/'),
]
abs_hits = {}
for p in walk_files():
    ext = os.path.splitext(p)[1].lower()
    if ext not in TEXT_EXT:
        continue
    try:
        s = open(p, encoding='utf-8').read()
    except (UnicodeDecodeError, OSError):
        continue
    for pat in ABS_PATTERNS:
        for m in pat.finditer(s):
            abs_hits.setdefault(os.path.relpath(p, ROOT), []).append(m.group(0))

# ---------- 2. 敏感信息 ----------
SECRET_PATTERNS = [
    (re.compile(r'(?i)(api[_-]?key|secret|token|password|passwd)\s*[:=]\s*["\'][^"\']{8,}["\']'), '可能的密钥'),
    (re.compile(r'ghp_[A-Za-z0-9]{20,}'), 'GitHub token'),
    (re.compile(r'sk-[A-Za-z0-9]{20,}'), 'API key'),
    (re.compile(r'-----BEGIN [A-Z ]*PRIVATE KEY-----'), '私钥'),
]
secret_hits = []
for p in walk_files():
    ext = os.path.splitext(p)[1].lower()
    if ext not in TEXT_EXT:
        continue
    try:
        s = open(p, encoding='utf-8').read()
    except (UnicodeDecodeError, OSError):
        continue
    for pat, label in SECRET_PATTERNS:
        if pat.search(s):
            secret_hits.append((os.path.relpath(p, ROOT), label))

# ---------- 3. 大文件 ----------
BIG = 5 * 1024 * 1024
big = []
total = 0
for p in walk_files():
    try:
        n = os.path.getsize(p)
    except OSError:
        continue
    total += n
    if n >= BIG:
        big.append((os.path.relpath(p, ROOT), n))
big.sort(key=lambda x: -x[1])

# ---------- 4. 构建产物 ----------
ART_EXT = {'.o', '.d', '.elf', '.iso', '.aua', '.hba', '.img', '.ppm', '.log'}
arts = [os.path.relpath(p, ROOT) for p in walk_files()
        if os.path.splitext(p)[1].lower() in ART_EXT]

# ---------- 5. 必备文件 ----------
def has(name):
    return os.path.exists(os.path.join(ROOT, name))

# ---------- 6. CI 目标 ----------
ci = os.path.join(ROOT, '.github', 'workflows', 'build.yml')
ci_ok = None
if os.path.exists(ci):
    txt = open(ci, encoding='utf-8').read()
    ci_ok = ('make kernel' in txt or 'make -C' in txt)

# ============ 输出 ============
print("=" * 70)
print("开源前体检")
print("=" * 70)

print("\n【1】绝对路径泄漏（含本机用户名）")
if abs_hits:
    for f, ms in sorted(abs_hits.items()):
        print("  %-52s %d 处  例: %s" % (f, len(ms), ms[0]))
else:
    print("  无 ✓")

print("\n【2】敏感信息")
if secret_hits:
    for f, label in sorted(set(secret_hits)):
        print("  %-52s %s" % (f, label))
else:
    print("  无 ✓")

print("\n【3】大文件（>=5MB，GitHub 单文件硬限 100MB）")
if big:
    for f, n in big:
        print("  %-52s %6.1f MB" % (f, n / 1048576))
else:
    print("  无 ✓")
print("  仓库总大小: %.2f MB" % (total / 1048576))

print("\n【4】构建产物残留")
print("  %d 个%s" % (len(arts), "" if not arts else " 例: " + ", ".join(arts[:3])))

print("\n【5】必备文件")
for n in ('LICENSE', 'README.md', '.gitignore', '.gitattributes',
          'CONTRIBUTING.md', 'CODE_OF_CONDUCT.md'):
    print("  %-22s %s" % (n, "有" if has(n) else "缺"))

print("\n【6】CI")
if ci_ok is None:
    print("  无 .github/workflows/build.yml")
elif ci_ok:
    print("  构建目标存在 ✓")
else:
    print("  !! CI 里未见构建命令")

print("\n【7】分目录 LICENSE")
for d in ('内核源码', '命令行源码', '用户态源码'):
    p = os.path.join(ROOT, d, 'LICENSE')
    print("  %-12s %s" % (d, "有" if os.path.exists(p) else "缺"))
