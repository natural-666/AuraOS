#!/bin/bash
# push_to_github.sh -- 配置 remote 并推送到 GitHub
#
# 认证方式：WSL 自带的 ssh，配合 ~/.ssh/config 里把 github.com 指向
# ssh.github.com:443（本机网络封了 22 端口）。见 scripts/setup_wsl_ssh.sh。
set -u
cd "$(dirname "$0")/.." || exit 1

OWNER="${1:-natural-666}"
NAME="${2:-AuraOS}"
URL="git@github.com:${OWNER}/${NAME}.git"

echo "=== 1) 探测仓库 ==="
out=$(git ls-remote "$URL" 2>&1)
rc=$?
if [ $rc -ne 0 ]; then
    echo "  !! 失败："
    echo "$out" | head -4 | sed 's/^/    /'
    exit 1
fi
if [ -z "$out" ]; then
    echo "  仓库存在且为空 ✓"
else
    echo "  仓库已有内容："
    echo "$out" | head -3 | sed 's/^/    /'
fi

echo
echo "=== 2) 配置 remote ==="
if git remote get-url origin >/dev/null 2>&1; then
    git remote set-url origin "$URL"
    echo "  已更新 origin -> $URL"
else
    git remote add origin "$URL"
    echo "  已添加 origin -> $URL"
fi

echo
echo "=== 3) 推送 ==="
git push -u origin main 2>&1 | sed 's/^/  /'
rc=${PIPESTATUS[0]}

echo
if [ $rc -eq 0 ]; then
    echo "=== 推送完成 ==="
    git log -1 --format='  提交: %h  %an <%ae>'
    echo "  远程: $URL"
else
    echo "!! 推送失败（rc=$rc）"
    exit 1
fi
