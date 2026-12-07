#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""audit_comments.py —— 注释质量审查

开源后注释的读者从"项目作者本人"变成"陌生人"，判据完全不同：
  · 公开代码的注释应该解释【为什么】，而不是记录【我什么时候改过什么】
  · 开发期的"踩坑日记"对作者有用，对读者是噪声
  · 带日期的变更记录属于 git log 的职责，不该堆在源文件里

本脚本按这几类给每个文件打分，找出最需要收拾的地方。
"""
import os, re, sys
from collections import defaultdict

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))

# ---- 要检查的代码类型 ----
TARGETS = {
    '内核C': ('内核源码', ('.c', '.h')),
    '用户态C': ('用户态源码', ('.c', '.h')),
    '命令行C': ('命令行源码', ('.c', '.h')),
    'Rust': ('用户态源码', ('.rs',)),
}

# ---- 注释行的识别 ----
LINE_COMMENT = re.compile(r'^\s*(//|/\*|\*|\*/)')
HAS_CJK = re.compile(r'[\u4e00-\u9fff]')

# ---- "开发期痕迹"特征（开源后应弱化/改写）----
PATTERNS = [
    ('日期变更标记', re.compile(r'【\s*20\d\d[-年]\d{1,2}')),
    ('"之前/原先"叙事', re.compile(r'之前|原先|原来|此前|早先|曾经')),
    ('踩坑/教训叙事', re.compile(r'踩坑|踩过|教训|误判|坑：|翻车|吃过亏')),
    ('实测/测量叙事', re.compile(r'实测|测量得|亲测|统计下来')),
    ('TODO/FIXME', re.compile(r'\b(TODO|FIXME|XXX|HACK)\b')),
    ('"我"叙事', re.compile(r'我(?:们)?(?:当时|之前|原来|原以为)')),
    ('临时/暂', re.compile(r'临时(?:方案|改法|补)|暂时(?:这样|先)')),
]


def scan_file(path):
    try:
        text = open(path, encoding='utf-8', errors='ignore').read()
    except OSError:
        return None
    lines = text.splitlines()
    total = len(lines)
    if total == 0:
        return None
    comment = sum(1 for ln in lines if LINE_COMMENT.match(ln))
    cjk_comment = sum(1 for ln in lines if LINE_COMMENT.match(ln) and HAS_CJK.search(ln))
    hits = defaultdict(int)
    for label, pat in PATTERNS:
        for ln in lines:
            if LINE_COMMENT.match(ln) and pat.search(ln):
                hits[label] += 1
    tags = sum(hits.values())
    return {
        'path': path, 'total': total, 'comment': comment,
        'cjk': cjk_comment, 'hits': dict(hits), 'tags': tags,
        'ratio': comment / total,
    }


def main():
    results = defaultdict(list)
    for label, (sub, exts) in TARGETS.items():
        base = os.path.join(ROOT, sub)
        if not os.path.isdir(base):
            continue
        for dp, dns, fns in os.walk(base):
            dns[:] = [d for d in dns if d not in {'target', 'node_modules', '.git'}]
            for fn in fns:
                if fn.endswith(exts):
                    r = scan_file(os.path.join(dp, fn))
                    if r:
                        results[label].append(r)

    grand_total = grand_comment = grand_tags = 0
    for label in TARGETS:
        rs = results.get(label, [])
        if not rs:
            continue
        files = len(rs)
        total = sum(r['total'] for r in rs)
        comment = sum(r['comment'] for r in rs)
        tags = sum(r['tags'] for r in rs)
        grand_total += total
        grand_comment += comment
        grand_tags += tags
        print("=" * 78)
        print("【%s】%d 个文件, %d 行, 注释 %d 行 (%.1f%%), 开发期痕迹 %d 处"
              % (label, files, total, comment, 100.0 * comment / total, tags))

        # 痕迹最多的文件（Top 6）
        ranked = sorted(rs, key=lambda r: -r['tags'])[:6]
        if tags:
            print("  开发期痕迹最多的文件:")
            for r in ranked:
                if r['tags'] == 0:
                    continue
                rel = os.path.relpath(r['path'], ROOT)
                detail = ", ".join("%s %d" % (k, v) for k, v in
                                   sorted(r['hits'].items(), key=lambda x: -x[1]))
                print("    %-46s %3d 处  (%s)" % (rel[:46], r['tags'], detail))

        # 注释密度异常高的文件
        dense = [r for r in rs if r['ratio'] > 0.5 and r['total'] > 150]
        dense.sort(key=lambda r: -r['ratio'])
        if dense:
            print("  注释占比 >50%% 的文件:")
            for r in dense[:5]:
                rel = os.path.relpath(r['path'], ROOT)
                print("    %-46s %.0f%%  (%d 行)" % (rel[:46], 100 * r['ratio'], r['total']))
        print()

    print("=" * 78)
    print("合计: %d 行, 注释 %d 行 (%.1f%%), 开发期痕迹 %d 处"
          % (grand_total, grand_comment,
             100.0 * grand_comment / grand_total if grand_total else 0, grand_tags))


if __name__ == '__main__':
    main()
