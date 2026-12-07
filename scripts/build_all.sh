#!/bin/bash
# ============================================================================
# 一键构建：用户态应用(.aua) → 终端 → 桌面 → 内核 → ISO
# ----------------------------------------------------------------------------
# 用法：
#   bash scripts/build_all.sh          完整构建
#   bash scripts/build_all.sh --help   显示帮助
#
# 依赖：gcc / ld / make / bash
#       打包 ISO 另需：xorriso、mtools、grub-mkrescue
#       构建 Rust 桌面对需：cargo / rustc（缺失时自动跳过，不阻断 ISO）
# 原则：每一步用**退出码**判定成败；失败立即打印日志尾部并退出，
#       绝不在失败后继续打包（否则 ISO 里会是上一次的旧内核）。
# ============================================================================
set -u

if [ "${1:-}" = "--help" ] || [ "${1:-}" = "-h" ]; then
    sed -n '2,14p' "$0" | sed 's/^# \{0,1\}//'
    exit 0
fi

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
APP="$ROOT/用户态源码"
KRN="$ROOT/内核源码"
CMD="$ROOT/命令行源码"

# ---------- 依赖自检（缺什么直接说清楚，而不是让 make 报天书）----------
need() {
    command -v "$1" > /dev/null 2>&1 && return 0
    echo "!! 缺少依赖：$1   （$2）" >&2
    MISSING=1
}
MISSING=0
need gcc     "安装 build-essential"
need ld      "binutils"
need make    "make"
need xorriso "apt install xorriso"
need mcopy   "apt install mtools"
if [ "$MISSING" != 0 ]; then
    echo "   请先安装缺失依赖后重试。" >&2
    exit 1
fi

step() {   # step <描述> <日志> <命令...>
    local desc="$1"; shift
    local log="$1"; shift
    echo "=== $desc ==="
    if "$@" > "$log" 2>&1; then
        echo "  OK (${log})"
        return 0
    fi
    echo "  !! 失败 —— 日志尾部（${log}）："
    tail -20 "$log"
    exit 1
}

step "1) 用户态应用：构建全部 .aua" /tmp/aura_apps.log make -C "$APP"

step "2) 终端：构建 Aura终端tty.aua" /tmp/aura_term.log bash "$CMD/build.sh"

# 2b) Rust 桌面（可选）：ISO 需要 run/Aura图形引擎2.0/*.aua，缺它会少一个应用包。
if command -v cargo > /dev/null 2>&1; then
    step "2b) Rust 桌面：构建 Aura图形引擎2.0.aua" /tmp/aura_desktop.log \
         bash "$APP/build_aura2.sh"
else
    echo "=== 2b) 跳过 Rust 桌面（未找到 cargo）==="
    echo "  提示：没有 Rust 工具链时 ISO 仍可生成，但桌面包缺失。"
fi

step "3) 内核：编译" /tmp/aura_kernel.log make -C "$KRN"

echo "=== 4) 打包 ISO ==="
if MINI_GUI=1 MINI_GUI_EXTRA='' make -C "$KRN" iso > /tmp/aura_iso.log 2>&1; then
    echo "  OK"
    grep -aE 'ISO 镜像生成完成' /tmp/aura_iso.log | head -3
else
    echo "  !! ISO 构建失败 —— 日志尾部："
    tail -20 /tmp/aura_iso.log
    exit 1
fi

echo
echo "=== 全部完成 ==="
ls -lh "$KRN/AuraOS生成/AuraOS.iso" 2>/dev/null
