#!/bin/bash
# set_exec_bits.sh -- 给仓库里所有 .sh 在 git 索引中设置可执行位（100755）
#
# 为什么必须做：git 只记录 100644 / 100755。若脚本在磁盘上可执行、入库却是
# 100644，克隆后就没有执行权限。构建脚本里 pack_aura.sh 是用 ./pack_aura.sh
# 调用的 —— 于是"本机能构建、克隆后 Permission denied"。这是干净克隆测试
# 抓到的真实问题（2026-12-07）。
set -u
cd "$(dirname "$0")/.." || exit 1

n=0
failed=0
while IFS= read -r f; do
    if git update-index --chmod=+x "$f" 2>/dev/null; then
        n=$((n + 1))
    else
        echo "  失败: $f"
        failed=$((failed + 1))
    fi
done < <(git ls-files '*.sh')

echo "已设置 $n 个 .sh 为 100755（失败 $failed）"

echo
echo "=== 复查索引里的模式分布 ==="
git ls-files -s '*.sh' | awk '{print $1}' | sort | uniq -c

echo
echo "=== 仍不是 100755 的 .sh（应为空）==="
git ls-files -s '*.sh' | awk '$1 != "100755" {print "  " $4}'
