#!/bin/bash
# fresh_clone_test.sh -- 用【暂存区内容】导出到临时目录并【完整构建】，验证"克隆即可构建"
#
# 为什么必须做这一步：
#   .gitignore 漏排除 → 仓库里有产物（脏）；漏纳入 → 克隆后缺文件（构建失败）。
#   只有把"即将提交的那棵树"单独导出来构建，才能证明后者。
#
# 2026-12-07：改为跑【仓库根 make】（应用 → 终端 → 内核 → ISO），
#   因为删掉了部分图片资产，必须确认 ISO 打包路径仍能优雅降级。
set -u
cd "$(dirname "$0")/.." || exit 1

TMP="${TMPDIR:-/tmp}/aura-fresh-$$"
rm -rf "$TMP"; mkdir -p "$TMP"

echo "=== 1) 导出暂存区内容 ==="
git checkout-index -a -f --prefix="$TMP/"
echo -n "  文件数: "; find "$TMP" -type f | wc -l
echo -n "  体积  : "; du -sh "$TMP" | cut -f1

echo
echo "=== 2) 在导出树里完整构建（根 make）==="
cd "$TMP" || { rm -rf "$TMP"; exit 1; }
if timeout 900 make > /tmp/fresh_build.log 2>&1; then
    echo "  OK  完整构建成功"
    # 关键产物
    for f in "内核源码/AuraOS生成/AuraOS-kernel.elf" "内核源码/AuraOS生成/AuraOS.iso"; do
        if [ -f "$f" ]; then
            printf '  %-46s %s\n' "$f" "$(du -h "$f" | cut -f1)"
        else
            printf '  %-46s 缺失\n' "$f"
        fi
    done
    echo
    echo "  --- 资产缺失时的降级信息 ---"
    grep -aE '跳过|壁纸|背景|字库' /tmp/fresh_build.log | head -8 | sed 's/^/    /'
else
    echo "  !! 构建失败，日志尾部："
    tail -25 /tmp/fresh_build.log | sed 's/^/  /'
    cd /; rm -rf "$TMP"
    exit 1
fi

echo
echo "=== 3) 清理 ==="
cd /
rm -rf "$TMP"
echo "  已删除临时树"
echo
echo "=== 结论：暂存区这棵树可以独立完整构建 ==="
