#!/bin/bash
# 只打包 ISO（前提：内核与应用都已构建）：bash scripts/build_iso.sh
set -eu
ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
MINI_GUI="${MINI_GUI:-1}" MINI_GUI_EXTRA="${MINI_GUI_EXTRA:-}" \
    make -C "$ROOT/内核源码" iso
ls -lh "$ROOT/内核源码/AuraOS生成/AuraOS.iso"
