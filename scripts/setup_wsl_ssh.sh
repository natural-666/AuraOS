#!/bin/bash
# setup_wsl_ssh.sh -- 在 WSL 侧配好 GitHub SSH（443 端口）
#
# 为什么需要这一步：
#   1. 本机网络封了 github.com:22，GitHub 官方提供 ssh.github.com:443 作为备用入口
#   2. WSL 的 Windows 互操作当前被关闭，无法借用 Windows 的 ssh.exe
#   3. WSL 的 ssh 要求私钥权限 600，而 /mnt/c（NTFS）上做不到 —— 所以必须
#      把私钥复制进 WSL 的 ext4 文件系统
#
# 安全说明：私钥会同时存在于 Windows 与 WSL 两处（同一台机器）。用完可以删掉
# WSL 这份，命令见脚本末尾输出。
set -u

WSL_SSH_DIR="$HOME/.ssh"
WIN_KEY="/mnt/c/Users/natur/.ssh/id_ed25519"

mkdir -p "$WSL_SSH_DIR"
chmod 700 "$WSL_SSH_DIR"

if [ ! -f "$WIN_KEY" ]; then
    echo "!! 找不到 Windows 侧的私钥: $WIN_KEY"
    exit 1
fi

# 复制私钥并收紧权限（否则 ssh 会拒绝使用："UNPROTECTED PRIVATE KEY FILE"）
cp -f "$WIN_KEY" "$WSL_SSH_DIR/id_ed25519"
chmod 600 "$WSL_SSH_DIR/id_ed25519"

# 公钥也放一份，方便核对
[ -f "/mnt/c/Users/natur/.ssh/id_ed25519.pub" ] && \
    cp -f "/mnt/c/Users/natur/.ssh/id_ed25519.pub" "$WSL_SSH_DIR/id_ed25519.pub"

# 配置：github.com 走 ssh.github.com:443
cat > "$WSL_SSH_DIR/config" <<'EOF'
# GitHub SSH over port 443
# 本机网络封了 github.com:22，这是 GitHub 官方提供的备用入口。
Host github.com
    Hostname ssh.github.com
    Port 443
    User git
    IdentityFile ~/.ssh/id_ed25519

Host ssh.github.com
    Port 443
    User git
    IdentityFile ~/.ssh/id_ed25519
EOF
chmod 600 "$WSL_SSH_DIR/config"

echo "=== 配置完成 ==="
ls -la "$WSL_SSH_DIR" | sed 's/^/  /'

echo
echo "=== 测试认证 ==="
out=$(ssh -o StrictHostKeyChecking=accept-new -o BatchMode=yes -o ConnectTimeout=25 -T git@github.com 2>&1)
echo "$out" | sed 's/^/  /'

echo
echo "=== 用完清理 WSL 侧私钥副本 ==="
echo "  rm -f ~/.ssh/id_ed25519 ~/.ssh/id_ed25519.pub"
