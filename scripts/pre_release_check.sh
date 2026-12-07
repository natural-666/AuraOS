#!/bin/bash
# pre_release_check.sh -- 上传前最后确认
set -u
cd "$(dirname "$0")/.." || exit 1

echo "=== 1) 各目录规模 ==="
for d in 内核源码 用户态源码 命令行源码 scripts tests .github; do
    [ -d "$d" ] || continue
    n=$(find "$d" -type f 2>/dev/null | wc -l)
    s=$(du -sh "$d" 2>/dev/null | cut -f1)
    printf '  %-14s %5s 文件  %s\n' "$d" "$n" "$s"
done

echo
echo "=== 2) vendored 第三方目录（应为空）==="
v=$(find . -type d \( -name 'limine_src' -o -name 'vendor' -o -name 'third_party' -o -name '第三方' \) \
      -not -path './.git/*' 2>/dev/null)
[ -z "$v" ] && echo "  无" || echo "$v"

echo
echo "=== 3) .gitignore 有效条目数 ==="
grep -v '^#' .gitignore | grep -v '^$' | wc -l

echo
echo "=== 4) README 是否有构建/运行说明 ==="
for k in '构建' 'make' '运行' 'QEMU' 'VirtualBox'; do
    c=$(grep -c "$k" README.md 2>/dev/null || echo 0)
    printf '  %-12s %s 次\n' "$k" "$c"
done

echo
echo "=== 5) 干净构建可行性（干跑，不实际编译）==="
cd 内核源码 || exit 1
if make -n > /tmp/kn.log 2>&1; then
    echo "  内核 make 解析 OK（$(wc -l < /tmp/kn.log) 条命令）"
else
    echo "  !! 内核 make 解析失败:"; tail -8 /tmp/kn.log
fi
