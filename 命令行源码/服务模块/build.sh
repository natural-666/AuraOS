#!/bin/bash
# ============================================================================
# 命令行源码/服务模块/build.sh — 构建「服务宿主.aua」（用户态服务进程）
# 与 终端 build.sh 同一套工具链：crt0 + ulib + 本模块，link_user.ld，pack_aura.sh
# ============================================================================
set -e
cd "$(dirname "$0")"
AS_DIR=../../用户态源码
CC=gcc
LD=ld

CFLAGS="-ffreestanding -fno-builtin -fno-stack-protector -mno-red-zone -m64 \
-fno-pic -fno-pie -fno-exceptions -fno-asynchronous-unwind-tables \
-mno-sse -mno-mmx -mno-avx -mno-avx2 -mno-avx512f -mno-avx512vl -mno-avx512bw \
-mno-avx512dq -mno-avx512cd -msoft-float -mno-80387 -mno-fp-ret-in-387 \
-mcmodel=large \
-Wall -Wextra -Wno-unused-function -Wno-unused-variable -Wno-format \
-Wno-int-conversion -Wno-implicit-function-declaration -Wno-builtin-declaration-mismatch \
-Wno-missing-field-initializers \
-O1 -I$AS_DIR -I$AS_DIR/libc -I$AS_DIR/../内核源码 -I$AS_DIR/../内核源码/Aura内核/Aura头文件"

LDFLAGS="-nostdlib -static -T $AS_DIR/link_user.ld -z max-page-size=0x1000 \
-e _start --unresolved-symbols=ignore-all -q --emit-relocs"

echo "[1/4] crt0.o"
$CC $CFLAGS -c $AS_DIR/crt0.c -o build_crt0.o
echo "[2/4] ulib.o"
$CC $CFLAGS -c $AS_DIR/libc/ulib.c -o build_ulib.o
echo "[3/4] 服务宿主.o"
$CC $CFLAGS -c 服务宿主.c -o build_服务宿主.o
echo "[4/4] link + pack"
$LD $LDFLAGS --defsym=BASE=0x1000 -o build_服务宿主.elf \
    build_服务宿主.o build_crt0.o build_ulib.o
RUN_DIR=../../run/服务宿主
mkdir -p "$RUN_DIR"
bash $AS_DIR/pack_aura.sh build_服务宿主.elf "$RUN_DIR/服务宿主.aua" \
    "name=AURASVC;display=服务宿主;icon=1;color=0xFF1E1E1E;version=1.0"
rm -f build_服务宿主.elf build_crt0.o build_ulib.o build_服务宿主.o
echo "DONE: $RUN_DIR/服务宿主.aua $(stat -c%s "$RUN_DIR/服务宿主.aua") bytes"
