#!/bin/bash
# 只编译内核（快，25 秒左右）：bash scripts/build_kernel.sh
set -eu
ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
make -C "$ROOT/内核源码"
ls -lh "$ROOT/内核源码/AuraOS生成/AuraOS-kernel.elf"
