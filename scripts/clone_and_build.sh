#!/bin/bash
# clone_and_build.sh -- 真正 git clone 一份已提交的仓库，并在其中完整构建
#
# 这是最贴近"别人从 GitHub 克隆后第一次构建"的验证：
#   · 走 git clone（而非导出暂存区）—— 会经过 .gitattributes 的检出转换
#   · 可执行位由 git 模式决定 —— 能验证 100755 是否真的生效
#   · 构建产物不在树里 —— 能验证 .gitignore 与 make clean 是否到位
set -u
cd "$(dirname "$0")/.." || exit 1
REPO="$(pwd)"

TMP="${TMPDIR:-/tmp}/aura-clone-$$"
rm -rf "$TMP"

echo "=== 1) git clone ==="
if git clone -q --no-hardlinks "$REPO" "$TMP" 2>/tmp/clone.log; then
    echo "  clone 成功"
else
    echo "  !! clone 失败:"; cat /tmp/clone.log; exit 1
fi
echo -n "  文件数: "; find "$TMP" -type f -not -path '*/.git/*' | wc -l

echo
echo "=== 2) 检出后的可执行位（关键）==="
bad=0
while IFS= read -r f; do
    rel="${f#$TMP/}"
    if [ -x "$f" ]; then
        :
    else
        echo "  !! 不可执行: $rel"
        bad=$((bad + 1))
    fi
done < <(find "$TMP" -name '*.sh' -not -path '*/.git/*')
[ "$bad" -eq 0 ] && echo "  所有 .sh 均可执行 ✓"
# 特别验证 pack_aura.sh（它是用 ./ 调用的）
[ -x "$TMP/用户态源码/pack_aura.sh" ] && echo "  pack_aura.sh 可执行 ✓" || echo "  !! pack_aura.sh 不可执行"

echo
echo "=== 3) 构建 ==="
cd "$TMP" || exit 1
if timeout 900 make > /tmp/clone_build.log 2>&1; then
    echo "  OK 完整构建成功"
    for f in "内核源码/AuraOS生成/AuraOS-kernel.elf" "内核源码/AuraOS生成/AuraOS.iso"; do
        [ -f "$f" ] && printf '  %-44s %s\n' "$f" "$(du -h "$f" | cut -f1)"
    done
else
    echo "  !! 构建失败，日志尾部："
    tail -25 /tmp/clone_build.log | sed 's/^/  /'
    cd /; rm -rf "$TMP"; exit 1
fi

echo
echo "=== 4) 清理 ==="
cd /
rm -rf "$TMP"
echo "  已删除克隆目录"
echo
echo "=== 结论：从已提交仓库克隆后可以完整构建 ==="
