#!/bin/bash
# verify_vm_scripts.sh -- 确认 VM 脚本已无机器相关硬编码
set -u
cd "$(dirname "$0")/.." || exit 1

echo "=== 1) 残留 HunDunOS ==="
h=$(grep -rn 'HunDunOS' scripts/ 2>/dev/null || true)
[ -z "$h" ] && echo "  无" || echo "$h"

echo
echo "=== 2) 残留写死的 VBoxManage 安装路径 ==="
h=$(grep -rn 'Program Files' scripts/ 2>/dev/null || true)
if [ -z "$h" ]; then
    echo "  无"
else
    echo "$h"
fi

echo
echo "=== 3) 各脚本的默认 VM 名 ==="
grep -n "VmName = \|VM = " scripts/*.ps1 2>/dev/null | sed 's/^/  /'

echo
echo "=== 4) ISO 路径是否指向真实构建产物 ==="
for f in scripts/run_vbox_test.ps1 scripts/shot_vm.sh scripts/run_vm.ps1 scripts/run_qemu.ps1; do
    printf '  %-32s ' "$(basename "$f")"
    if grep -qE 'AuraOS生成/AuraOS\.iso|AuraOS生成\\AuraOS\.iso|Resolve-AuraIso' "$f" 2>/dev/null; then
        echo "OK"
    else
        echo "!! 未见正确路径"
    fi
done

echo
echo "=== 5) 共享助手是否被引用 ==="
for f in scripts/run_vbox_test.ps1 scripts/type_in_vm.ps1; do
    printf '  %-32s ' "$(basename "$f")"
    grep -q 'vm-common.ps1' "$f" && echo "已引用" || echo "!! 未引用"
done
