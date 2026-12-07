#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""check_compile_db.py —— 确认 compile_commands.json 的路径全部有效

注意两点（都踩过）：
  1. JSON 里是 Windows 风格路径（C:/...），而本脚本可能在 WSL 里跑 ——
     需要把 C:/ 映射成 /mnt/c/ 才能校验，否则会误报"全部无效"。
  2. JSON 是 UTF-8，用 PowerShell 的 Get-Content 默认 ANSI 读会乱码，
     所以校验放在 python 里做，不要用 PowerShell 的 ConvertFrom-Json。
"""
import json, os, sys

here = os.path.dirname(os.path.abspath(__file__))
root = os.path.dirname(here)
p = os.path.join(root, 'compile_commands.json')
if not os.path.exists(p):
    print("  编译数据库不存在: %s" % p)
    sys.exit(1)


def native(pth: str) -> str:
    """把 JSON 里的路径转成本平台可校验的形式"""
    pth = pth.replace('\\', '/')
    if os.name == 'posix' and len(pth) > 2 and pth[1] == ':':
        drive = pth[0].lower()
        pth = '/mnt/' + drive + pth[2:]
    return pth


d = json.load(open(p, encoding='utf-8'))
print("  条目数   : %d" % len(d))
print("  directory: %s" % d[0]['directory'])
print("  file     : %s" % d[0]['file'])
incs = [x for x in d[0]['command'].split() if x.startswith('-I')]
print("  -I 示例  : %s" % incs[:3])

bad_dir = bad_file = 0
for e in d:
    if not os.path.isdir(native(e['directory'])):
        bad_dir += 1
    if not os.path.exists(native(e['file'])):
        bad_file += 1

print("  无效 directory: %d" % bad_dir)
print("  无效 file     : %d" % bad_file)
if bad_dir or bad_file:
    print("  => 结果: 有问题")
    sys.exit(1)
print("  => 结果: 正常（全部路径有效）")
