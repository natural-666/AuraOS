#!/bin/bash
# git_preview.sh -- 预览这次 git add 会提交什么（上传前核对）
set -u
cd "$(dirname "$0")/.." || exit 1

git add -A > /tmp/gitadd.log 2>&1
rc=$?
echo "git add rc=$rc"
[ $rc -ne 0 ] && { tail -20 /tmp/gitadd.log; exit 1; }

echo
echo "=== 暂存文件总数 ==="
git diff --cached --name-only | wc -l

echo
echo "=== 按扩展名统计 ==="
git diff --cached --name-only | awk -F. '
  NF > 1 { print $NF }
  NF == 1 { print "(noext)" }
' | sort | uniq -c | sort -rn | head -20

echo
echo "=== 被忽略的顶层条目（.gitignore 生效情况）==="
git status --ignored --porcelain 2>/dev/null | grep '^!!' | head -12

echo
echo "=== 暂存内容体积 ==="
git diff --cached --name-only -z | xargs -0 -r du -ch 2>/dev/null | tail -1

echo
echo "=== 是否混入构建产物（应为空）==="
git diff --cached --name-only | grep -E '\.(o|elf|iso|aua|img|ppm|log|hba)$|AuraOS生成/|/build/' | head -10
echo "  (以上为空则无产物)"
