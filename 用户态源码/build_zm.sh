#!/bin/sh
# ============================================================================
# 构建三个整屏应用入口 → run/<名>/<名>.aua
# ----------------------------------------------------------------------------
# 任务管理器 / 设置 / 文件管理器共用一套 Rust 工具链开关（与 build_aura2.sh 相同）：
#   -C relocation-model=static  不要 GOT/PLT（加载器不支持 GOTPCREL）
#   -C code-model=large         绝对地址一律 64 位（加载器不支持 R_X86_64_32）
#   -Z build-std=core           rustup 自带的 core 是 PIC 的，必须重编
# 链接 BASE=0x1800000，保留 .rela.*（--emit-relocs）供加载器重定位。
# ============================================================================
set -e

ROOT="$(cd "$(dirname "$0")" && pwd)"
CARGO="${CARGO:-$HOME/.cargo/bin/cargo}"
TARGET=x86_64-unknown-linux-gnu
BASE=0x1800000
LIBDIR="Aura桌面2.0/target/$TARGET/release"

echo "[zm] rustc: $($CARGO --version 2>/dev/null || echo missing)"

cd "$ROOT/Aura桌面2.0"
RUSTFLAGS="-C relocation-model=static -C code-model=large" \
CARGO_PROFILE_RELEASE_LTO=false \
    "$CARGO" +nightly build -Z build-std=core \
    --target "$TARGET" --release \
    -p aura-taskman-2-entry -p aura-settings-2-entry -p aura-files-2-entry

cd "$ROOT"

# pack <入口静态库名> <ELF 名> <aua 相对路径> <包元信息> [图标.bgra]
pack() {
    OUT_ELF="$2"
    OUT_AUA="../run/$3.aua"
    ld -nostdlib -static -T link_user.ld -z max-page-size=0x1000 -e _start \
        --unresolved-symbols=ignore-all -q --emit-relocs --defsym=BASE=$BASE \
        -o "$OUT_ELF" crt0.o "$LIBDIR/$1"
    # 保险：加载器只认 64/PC32/PLT32/RELATIVE/IRELATIVE/GLOB_DAT/JUMP_SLOT。
    if readelf -rW "$OUT_ELF" | grep -qE 'R_X86_64_(GOTPCREL|GOTPCRELX|32S?)'; then
        echo "[zm] 错误: $OUT_ELF 里还有加载器不支持的重定位类型" >&2
        exit 1
    fi
    mkdir -p "$(dirname "$OUT_AUA")"
    # 第 5 参数 = 图标素材：pack_aura.sh 把它追加到包尾并把 icon 改写为 "宽,高"。
    ./pack_aura.sh "$OUT_ELF" "$OUT_AUA" "$4" "$5"
    echo "[zm] 完成: $OUT_AUA"
}

pack libaura_taskman_2_entry.a \
    Aura任务管理器2.0.elf "Aura任务管理器/Aura任务管理器" \
    "name=Aura任务管理器;display=Aura任务管理器;icon=0;color=0xFFE95420;version=2.0" \
    "icons/任务管理器.bgra"

pack libaura_settings_2_entry.a \
    设置2.0.elf "设置/设置" \
    "name=设置;display=设置;icon=0;color=0xFF3584E4;version=2.0" \
    "icons/设置.bgra"

pack libaura_files_2_entry.a \
    文件管理器2.0.elf "文件管理器/文件管理器" \
    "name=文件管理器;display=文件管理器;icon=0;color=0xFFFFC94A;version=2.0" \
    "icons/文件管理器.bgra"
