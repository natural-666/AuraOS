#!/bin/bash
# shot_vm.sh — boot the ISO under QEMU, wait, then grab a screenshot via the
# QEMU monitor. Useful for "what does the screen actually show" when the
# serial log is not enough.
#
# Usage:
#   scripts/shot_vm.sh [seconds] [output.ppm]
#
# Environment overrides (all optional):
#   ISO        path to the ISO (default: auto-detect below)
#   OVMF_PATH  path to OVMF firmware (default: /usr/share/qemu/OVMF.fd)
#   MEM_MB     RAM in MB (default: 2048)
#
# CHANGED 2026-12-07 -- no longer tied to one layout/machine:
#   · ISO path is auto-detected (the real output is 内核源码/AuraOS生成/AuraOS.iso,
#     the old script pointed at AuraOS生成/AuraOS.iso which does not exist)
#   · RAM and firmware are overridable instead of hardcoded
set -u

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
SECS="${1:-25}"
OUT="${2:-/tmp/vm_shot.ppm}"
OVMF="${OVMF_PATH:-/usr/share/qemu/OVMF.fd}"
MEM_MB="${MEM_MB:-2048}"

# --- locate the ISO (same candidate order as scripts/vm-common.ps1) ---
if [ -z "${ISO:-}" ]; then
    for c in \
        "$ROOT/内核源码/AuraOS生成/AuraOS.iso" \
        "$ROOT/内核源码/build/AuraOS.iso" \
        "$ROOT/build/AuraOS.iso" \
        "$ROOT/AuraOS.iso"
    do
        [ -f "$c" ] && ISO="$c" && break
    done
fi
if [ -z "${ISO:-}" ] || [ ! -f "$ISO" ]; then
    echo "错误: 找不到 AuraOS.iso，请先构建 (make iso)。" >&2
    echo "      可用 ISO=/path/to.iso 显式指定。" >&2
    exit 1
fi
if ! command -v qemu-system-x86_64 >/dev/null 2>&1; then
    echo "错误: 找不到 qemu-system-x86_64（本脚本仅适用于 Linux/WSL 环境）。" >&2
    echo "      在 Windows 上请改用 scripts/run_qemu.ps1。" >&2
    exit 1
fi
if [ ! -r "$OVMF" ]; then
    echo "错误: 找不到 OVMF 固件: $OVMF" >&2
    echo "      可用 OVMF_PATH=/path/to/OVMF.fd 指定。" >&2
    exit 1
fi

# Serial log + monitor socket go next to the ISO's build dir when possible.
OUTDIR="$(dirname "$ISO")"
SER="$OUTDIR/vm_serial.log"
MON="${TMPDIR:-/tmp}/aura_mon.sock"

rm -f "$MON"; : > "$SER"
VARS="$(mktemp "${TMPDIR:-/tmp}/ovmf_vars_XXXX.fd")"
dd if=/dev/zero of="$VARS" bs=1M count=1 status=none
trap 'rm -f "$VARS" "$MON"' EXIT

ACCEL="tcg"; CPU="max"
if [ -r /dev/kvm ] && [ -w /dev/kvm ]; then ACCEL="kvm"; CPU="host"; fi

echo "ISO    : $ISO"
echo "OVMF   : $OVMF"
echo "RAM    : ${MEM_MB} MB   accel=$ACCEL"
echo "serial : $SER"

qemu-system-x86_64 \
  -machine q35,accel="$ACCEL" -cpu "$CPU" -m "$MEM_MB" -smp 1 \
  -drive if=pflash,format=raw,unit=0,readonly=on,file="$OVMF" \
  -drive if=pflash,format=raw,unit=1,file="$VARS" \
  -cdrom "$ISO" -boot order=d \
  -vga std -display none \
  -serial "file:$SER" \
  -monitor "unix:$MON,server,nowait" \
  -no-reboot &
QPID=$!

sleep "$SECS"
# Screenshot via monitor: socat if available, else python3.
if command -v socat >/dev/null 2>&1; then
  printf 'screendump %s\n' "$OUT" | socat - UNIX-CONNECT:"$MON" >/dev/null 2>&1
  sleep 2
else
  python3 - "$MON" "$OUT" <<'PY'
import socket, sys, time
s = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
s.connect(sys.argv[1]); time.sleep(0.3)
s.sendall(("screendump %s\n" % sys.argv[2]).encode()); time.sleep(1.5)
try: s.recv(4096)
except Exception: pass
s.close()
PY
  sleep 1
fi

kill $QPID 2>/dev/null; wait $QPID 2>/dev/null
echo "screenshot -> $OUT ($( [ -f "$OUT" ] && stat -c%s "$OUT" || echo missing ) 字节)"
echo "serial     -> $SER ($(stat -c%s "$SER") 字节)"
