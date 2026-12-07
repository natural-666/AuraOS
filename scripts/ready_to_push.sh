#!/bin/bash
# ready_to_push.sh -- 推送前最终确认
set -u
cd "$(dirname "$0")/.." || exit 1

echo "=== 提交 ==="
echo -n "  SHA      : "; git rev-parse HEAD
echo -n "  短 SHA   : "; git rev-parse --short HEAD
echo -n "  分支     : "; git branch --show-current
echo -n "  作者     : "; git log -1 --format='%an <%ae>'
echo -n "  文件数   : "; git ls-files | wc -l
echo -n "  提交数   : "; git rev-list --count HEAD

echo
echo "=== 工作区 ==="
n=$(git status --porcelain | wc -l)
if [ "$n" -eq 0 ]; then
    echo "  干净 ✓"
else
    echo "  $n 项未提交："
    git status --porcelain | head -8 | sed 's/^/    /'
fi

echo
echo "=== 隐私 ==="
echo -n "  .git 里真实邮箱出现: "; (grep -rl 'finnwq' .git/ 2>/dev/null | wc -l)
echo -n "  .git 体积          : "; du -sh .git | cut -f1

echo
echo "=== 可执行位 ==="
git ls-files -s '*.sh' | awk '{print $1}' | sort -u | sed 's/^/  /'

echo
echo "=== remote ==="
r=$(git remote -v 2>/dev/null | head -1)
if [ -z "$r" ]; then echo "  (未配置)"; else echo "  $r"; fi
