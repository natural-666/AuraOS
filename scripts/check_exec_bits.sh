#!/bin/bash
# check_exec_bits.sh -- 对比磁盘上的可执行位与 git 索引里记录的模式
#
# 为什么重要：git 只记录 100644 / 100755 两种模式。若脚本在磁盘上是可执行的
# 但入库时是 100644，克隆后就没有执行权限；而构建脚本常用 ./xxx.sh 调用，
# 于是"本机能构建、克隆后 Permission denied"——本文件就是为查这个而写。
set -u
cd "$(dirname "$0")/.." || exit 1

echo "=== .sh 脚本：磁盘可执行位 vs git 模式 ==="
printf '  %-46s %-8s %-8s %s\n' "文件" "磁盘" "git" "状态"
bad=0
while IFS= read -r f; do
    [ -f "$f" ] || continue
    if [ -x "$f" ]; then disk="可执行"; else disk="不可执行"; fi
    mode=$(git ls-files -s -- "$f" 2>/dev/null | awk '{print $1}')
    [ -z "$mode" ] && mode="(未跟踪)"
    if [ "$mode" = "100755" ]; then gmode="755"; else gmode="644"; fi
    if [ "$mode" = "(未跟踪)" ]; then
        status="未跟踪"
    elif [ "$disk" = "可执行" ] && [ "$gmode" != "755" ]; then
        status="!! 入库缺执行位"; bad=$((bad+1))
    elif [ "$disk" != "可执行" ] && [ "$gmode" = "755" ]; then
        status="!! 磁盘缺执行位"; bad=$((bad+1))
    else
        status="ok"
    fi
    printf '  %-46s %-8s %-8s %s\n' "$f" "$disk" "$gmode" "$status"
done < <(find . -name '*.sh' -not -path './.git/*' 2>/dev/null | sort)

echo
echo "=== 构建脚本里用 ./xxx.sh 形式调用的文件 ==="
grep -rnoE '\./[A-Za-z0-9_.-]+\.sh' --include='Makefile' --include='*.sh' . 2>/dev/null \
  | grep -v '^./.git/' | sed 's/.*://' | sort -u | head -20

echo
echo "不一致数量: $bad"
