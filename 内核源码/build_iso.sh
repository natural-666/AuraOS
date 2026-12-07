#!/bin/bash
# ============================================================================
# AuraOS ISO 构建脚本
# 产出: AuraOS生成/AuraOS.iso          (桌面版, 含 Desktop 菜单项)
#       AuraOS生成/AuraOS-console.iso  (CONSOLE_ONLY=1, 纯命令行)
# 引导: GRUB2 (grub-mkrescue, 同时产出 BIOS + UEFI 两条引导链)
#   - boot/AuraOS-kernel.elf   完整内核 (multiboot2)
#   - boot/grub/grub.cfg       菜单(multiboot2 + module2 逐个挂载用户态模块)
#   - run/ rootfs/          与内核 VFS 目录树一模一样的真实文件布局
#     (VFS 根下的一切由 rootfs/rootfs.pack 决定: 目录/账户/模块 .bin/配置,
#      内核不再有任何目录名硬编码 —— 树是什么, 取决于包里有什么)
# ============================================================================

set -e

# K62d: 强制 UTF-8 locale——中文 .aua 文件名(basename/cp/环境变量)在 C locale 下
#   会乱码, 导致 limine.conf 的 module_string 丢中文 → 内核 VFS 注册失败。
export LC_ALL=zh_CN.UTF-8 LANG=zh_CN.UTF-8

SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
cd "$SCRIPT_DIR"

KERNEL="AuraOS生成/AuraOS-kernel.elf"
ISO_DIR="iso"
ISO="${ISO_OUT:-AuraOS生成/AuraOS.iso}"
MANIFEST="AuraOS生成/fs_manifest.h"

# [瘦身] 纯命令行版开关: 设为 1 时, ISO 只含 内核 + cm/终端模块(含 cm/命令 命令包),
#   不收集 as/ 桌面应用、limine.conf 只留 Console(term=1) 单条目、不进桌面。
#   用法: make iso-console   (等价 CONSOLE_ONLY=1 bash build_iso.sh)
CONSOLE_ONLY="${CONSOLE_ONLY:-0}"
export CONSOLE_ONLY          # python 段(limine.conf 生成)也要读它

# 【2026-11-07】第 1 代 dt HTML 桌面（C 引擎 + Aura桌面.html + 图标/壁纸）已彻底退休。
#   桌面由 Rust 的 run/Aura图形引擎2.0/ 承担。旧 dt 渲染引擎**既不编译、也不进镜像**：
#     · Aura渲染引擎.aua（旧 HTML 桌面宿主）—— 见下方 run/ 收集循环的硬排除
#     · dt 素材（HTML/图标/壁纸/软件页/limine 壁纸）默认不进 ISO，DT_ASSETS=1 才拷素材
#   dt/ 源码保留在工作区供查阅，但 Makefile 不再有任何生成旧引擎 ELF/.aua 的规则。
DT_ASSETS="${DT_ASSETS:-0}"

# 【产物隔离 2026-11-05】console 版不再覆盖桌面版。
#   以前 make iso 与 make iso-console 都写 AuraOS生成/AuraOS.iso, 谁后构建谁生效 ——
#   症状是"同一个 ISO 一会儿有 Desktop 一会儿只有 Console", 排查很久才发现是被
#   上一次 iso-console 覆盖了。现在按用途分名, 挂载时不会再张冠李戴。
if [ "$CONSOLE_ONLY" = "1" ]; then
    ISO="${ISO_OUT:-AuraOS生成/AuraOS-console.iso}"
fi

if [ ! -f "$KERNEL" ]; then
    echo "!! 内核不存在: $KERNEL，请先 make"
    exit 1
fi
if [ ! -f "$MANIFEST" ]; then
    echo "!! 清单不存在: $MANIFEST，请先 make (生成 fs_manifest.h)"
    exit 1
fi

echo "=== 正在生成 ISO 镜像 (含 VFS 目录树) ==="

rm -rf "$ISO_DIR"

# ---------- 1. boot/ (GRUB2 引导) ----------
# 【2026-11-13 引导器切换】原 Limine 已完全移除, 改为 GRUB2:
#   · 配置为 boot/grub/grub.cfg (GRUB 标准位置), 内核用 multiboot2 协议加载,
#     用户态模块用 module2 逐个挂上 (MB2 module tag 的字符串 = VFS 路径, 与
#     内核 install_iso_apps 的约定完全一致, 内核侧无需任何改动);
#   · ISO 由 grub-mkrescue 生成, 同时带 i386-pc(BIOS) 与 x86_64-efi(UEFI)
#     两条引导链 —— 不再依赖任何外部引导器二进制;
#   · 依赖包 (Ubuntu/WSL): grub-pc-bin grub-efi-amd64-bin grub-common mtools xorriso
mkdir -p "$ISO_DIR/boot/grub" "$ISO_DIR/EFI/BOOT"
cp "$KERNEL" "$ISO_DIR/boot/AuraOS-kernel.elf"

GRUB_MKRESCUE="$(command -v grub-mkrescue || command -v grub2-mkrescue || true)"
if [ -z "$GRUB_MKRESCUE" ]; then
    echo "!! 未找到 grub-mkrescue —— 请安装: apt install grub-pc-bin grub-efi-amd64-bin mtools xorriso"
    exit 1
fi

# ---------- 6x. 预收集 用户态源码/ 命令行源码/ 下 .aua 包（供 Limine module 行 + ISO 拷贝共用） ----------
# 2026-09-22 目录重组: 原 as/ → 用户态源码/, 原 cm/ → 命令行源码/ (内为终端模块)。
# 【2026-10-03】同上：用户态源码目录名探测（历史名 用户态源码 → 现名 用户态源码）
AS_SRC_ROOT=""
for _c in "$SCRIPT_DIR/../用户态源码" "$SCRIPT_DIR/../用户态源码"; do
    [ -d "$_c" ] && { AS_SRC_ROOT="$_c"; break; }
done
if [ -z "$AS_SRC_ROOT" ]; then
    echo "!! 找不到用户态源码目录（已尝试 用户态源码 / 用户态源码）" >&2
    exit 1
fi
CMD_SRC_ROOT="$SCRIPT_DIR/../命令行源码"   # 命令包(终端模块)
# 英文名中转目录 (避免中文名 cp 乱码)
STAGE_DIR="$(mktemp -d "${TMPDIR:-/tmp}/aura_stage.XXXXXX")"
cleanup_stage() { rm -rf "$STAGE_DIR"; }
trap cleanup_stage EXIT
# 中文名 → 英文名 映射 (仅中转用英文名, 内核按原中文名加载)
declare -A AURA_RENAME=(
    ["任务管理器.aua"]="taskmgr.aua"
    ["文件管理器.aua"]="filemgr.aua"
    ["浏览器.aua"]="browser.aua"
    ["Aura终端tty.aua"]="auratty.aua"
    ["视频播放器.aua"]="videoplayer.aua"
    ["设置.aua"]="settings.aua"
)
shopt -s nullglob
# 【用途分类 · 2026-10-04】不是所有 .aua 都该进桌面 as/。
#   原实现 `aura_files=("$AS_SRC_ROOT"/*.aua)` 一律打包，于是：
#     · 测试程序 hello_usr(ring3 验证) / debin(ABI 验证) 出现在桌面图标里；
#     · 已弃用的 浏览器/视频播放器/终端 仍被打包，白占 ISO 体积。
#   这里按"用途"排除，而不是靠"改了 Makefile 就当它不存在"—— 残留的 .aua
#   文件仍在源码树里，不显式排除就会被重新打进镜像。
#   需要某个包时：EXCLUDE_AS 覆盖，或把它从本列表移走。
# 【架构合并 2026-10-09】窗口管理服务.aua 也排除: 其实现体(Aura图形渲染引擎/窗口管理模块.o)
#   已链进 桌面.aua, 独立服务不再启动; 但源码树里可能残留旧的 .aua 文件,
#   不显式排除就会被打进 as/ 并出现在开始菜单里。
# 【同一批】文件管理器/任务管理器/设置 三个原生 GUI 应用已退休(源码删除),
#   功能改由 dt/Aura桌面/Aura桌面.html 内的 HTML 应用承担 —— 同样排除残留包。
# 【2026-11-07】Aura渲染引擎.aua 也排除：第 1 代 dt HTML 桌面宿主，源码树里
#   还留着旧产物 run/Aura渲染引擎/Aura渲染引擎.aua，不排除就会被 glob 重新打进镜像。
EXCLUDE_AS_DEFAULT="hello_usr.aua debin.aua 浏览器.aua 视频播放器.aua 终端.aua 窗口管理服务.aua 文件管理器.aua 任务管理器.aua 设置.aua Aura任务管理器.aua 文件管理器2.0.aua Aura渲染引擎.aua"
EXCLUDE_AS="${EXCLUDE_AS:-$EXCLUDE_AS_DEFAULT}"
# 2026-11-06 应用分包：产物统一落在仓库根 run/<应用名>/<应用名>.aua，
#   本脚本只从这里收集；旧的 用户态源码/*.aua、命令行源码/*.aua 扁平产物不再读取。
APP_RUN_ROOT="$SCRIPT_DIR/../run"
aura_files=()
for _f in "$APP_RUN_ROOT"/*/*.aua; do
    _b=$(basename "$_f")
    _d=$(basename "$(dirname "$_f")")
    # 【2026-11-07 硬排除】第 1 代 dt 渲染引擎：按**目录名**拦，
    #   不受 EXCLUDE_AS 环境变量覆盖影响，也不受将来产物改名影响。
    #   源码保留在 用户态源码/dt/，但本编译链不再产出、不再装载它。
    if [ "$_d" = "Aura渲染引擎" ]; then
        echo "  [跳过 run/] $_d/$_b  (第 1 代 dt 渲染引擎，已退休)"
        continue
    fi
    case " $EXCLUDE_AS " in
        *" $_b "*) echo "  [跳过 run/] $_b  (测试程序或已弃用)"; continue;;
    esac
    aura_files+=("$_f")
done
# K71/K74: cm/命令/ 下的独立命令包(通用惯例: 一命令一文件, 执行包后缀 .ml)
cmd_dir_aura_files=("$CMD_SRC_ROOT"/命令/*.ml)
shopt -u nullglob
# [瘦身] 纯命令行版: 不收集 as/ 桌面应用(空数组 → 下方 module 行/as 拷贝循环自然为空)
if [ "$CONSOLE_ONLY" = 1 ]; then
    # [2026-10-02 修复] 原数组含 "$AS_SRC_ROOT/bb.aua", 但 bb.aua 在源码树中
    #   【不存在】(仅 AuraOS生成/bb 一个 1.1MB 的旧测试产物), 数组里的它会让下方拷贝循环
    #   在 `set -e` 下立即中止 ⇒ `make iso-console` 必然失败。
    #   软件包服务是用户态服务, 与"纯命令行版"无冲突, 故仅保留它。
    aura_files=()
    [ -f "$APP_RUN_ROOT/软件包服务/软件包服务.aua" ] \
        && aura_files+=("$APP_RUN_ROOT/软件包服务/软件包服务.aua")
    # 【2026-11-09 修复】Console 菜单项的 init= 就是终端 tty，精简集必须无条件带上；
    #   否则开机即刷 "[AURA] 读取失败: run/Aura终端tty/Aura终端tty.aua"。
    TTY_APP="$APP_RUN_ROOT/Aura终端tty/Aura终端tty.aua"
    if [ -f "$TTY_APP" ]; then
        aura_files+=("$TTY_APP")
    else
        echo "  [CONSOLE_ONLY] 警告: 缺少 $TTY_APP —— Console 菜单项将无法启动" >&2
    fi
    # [B 阶段] CONSOLE_EXTRA="名字1 名字2" 可把 run/ 下的额外应用打进命令行 ISO。
    #   用途：把 ring3 迁移的验证应用（如 hello_usr）单独放进精简镜像做实测，
    #   而不必打包整个桌面 —— 保持测试镜像小、启动快。
    for _x in ${CONSOLE_EXTRA:-}; do
        [ -f "$APP_RUN_ROOT/$_x/$_x.aua" ] && aura_files+=("$APP_RUN_ROOT/$_x/$_x.aua") \
            && echo "  [CONSOLE_EXTRA] 追加应用: $_x/$_x.aua"
    done
fi

# MINI_GUI: 最小 GUI 组合 —— 只收集 桌面(图形栈/gc_* 已并入桌面, 见 2026-10-09 架构合并)(其余 as/ 应用不参与
#   module 行与 ISO 拷贝), 用于"内核 + 终端 + 桌面 + 窗口管理服务"的极简桌面验证。
#   用法: MINI_GUI=1 bash build_iso.sh
#         MINI_GUI=1 MINI_GUI_EXTRA="视频播放器" bash build_iso.sh   # 按需追加应用(空格分隔)
if [ "${MINI_GUI:-0}" = 1 ]; then
    # 【2026-11-06】桌面换代为 Aura图形引擎2.0（Rust）。旧 dt HTML 引擎
    #   (Aura渲染引擎.aua) 不再参与构建与打包。
    aura_files=()
    DESKTOP_APP="$APP_RUN_ROOT/Aura图形引擎2.0/Aura图形引擎2.0.aua"
    if [ -f "$DESKTOP_APP" ]; then
        aura_files+=("$DESKTOP_APP")
    else
        echo "  [MINI_GUI] 未找到 $DESKTOP_APP —— 本次镜像不带桌面（只出终端）"
    fi
    # 【2026-11-07 修复】终端 tty 必须常驻精简集：
    #   · limine 的 Console 菜单项 cmdline 是 init=run/Aura终端tty/Aura终端tty.aua；
    #   · 桌面里的"终端"应用也从同一个包加载。
    #   精简集漏掉它的表现（实测）：进 Console 后无限刷
    #     "[AURA] 读取失败: run/Aura终端tty/Aura终端tty.aua"
    #     "[应用层] ... 异常(码 -1), 已重载 1330 次"
    #   所以不能只靠 MINI_GUI_EXTRA 追加，必须无条件带上。
    TTY_APP="$APP_RUN_ROOT/Aura终端tty/Aura终端tty.aua"
    if [ -f "$TTY_APP" ]; then
        aura_files+=("$TTY_APP")
    else
        echo "  [MINI_GUI] 警告: 缺少 $TTY_APP —— Console 菜单项将无法启动" >&2
    fi
    for extra in ${MINI_GUI_EXTRA:-}; do
        [ -f "$APP_RUN_ROOT/${extra}/${extra}.aua" ] && aura_files+=("$APP_RUN_ROOT/${extra}/${extra}.aua")
    done
    echo "[MINI_GUI] 精简应用集: ${aura_files[*]##*/}"
fi

# 【R15】BRIDGE_TEST=1：交界层严格自检 B8 要真跑一个"main 直接返回"的既有包，
#   run/debin/debin.aua 是唯一满足条件的（tty/图形引擎/软件包服务都是常驻主循环）。
#   它在默认 EXCLUDE_AS 里，这里按需追加，不污染日常镜像。
if [ "${BRIDGE_TEST:-0}" = 1 ] && [ -f "$APP_RUN_ROOT/debin/debin.aua" ]; then
    _have=0
    for _f in "${aura_files[@]}"; do
        [ "$(basename "$_f")" = "debin.aua" ] && _have=1
    done
    if [ "$_have" = 0 ]; then
        aura_files+=("$APP_RUN_ROOT/debin/debin.aua")
        echo "  [BRIDGE_TEST] 追加 run/debin/debin.aua (完整加载链路用)"
    fi
fi

# 引导配置模块行收集（最终写成 grub.cfg 的 module2 行）
#   MODULE_LINES 仍沿用"module_path / module_string"两行的中间格式:
#   生成 grub.cfg 时只取 module_string 作为路径, 输出
#       module2 /<路径> <路径>
# 2026-10-31 系统目录树改造：ISO 内程序统一放 run/（原 as/ + cm/ 合并），
#   module_string 统一带 "run/" 前缀，install_iso_apps 据此注册到 VFS run/。
SW_DIR_NAME="run"
USER_DIR_NAME="usr"
MODULE_LINES=""
if [ ${#aura_files[@]} -gt 0 ]; then
    for hf in "${aura_files[@]}"; do
        bn="$(basename "$hf")"
        # 每个应用在自己的子目录：run/<应用名>/<应用名>.aua
        sub="$(basename "$(dirname "$hf")")"
        MODULE_LINES="${MODULE_LINES}    module_path: odd(1:):/${SW_DIR_NAME}/${sub}/${bn}"$'\n'
        MODULE_LINES="${MODULE_LINES}    module_string: ${SW_DIR_NAME}/${sub}/${bn}"$'\n'
    done
fi

# ---------- 6x2. 快捷方式目录 usr/root/zm/ ----------
# 桌面启动时扫描 /usr/root/zm 下的 .aua 生成图标：目录里放什么就显示什么。
# rootfs.pack 已建好 usr/root/zm（AURA_ACCOUNTS=root + AURA_USER_SUBDIRS 含 zm），
# 这里只把包按模块注册进该目录；不再放 run/ 下，避免同一包在镜像里出现两份。
if [ "$CONSOLE_ONLY" != 1 ]; then
    ZM_SUBDIR="usr/root/zm"
    mkdir -p "$ISO_DIR/$ZM_SUBDIR"
    _zm_n=0
    for _z in "Aura任务管理器" "设置" "文件管理器"; do
        _src="$APP_RUN_ROOT/$_z/$_z.aua"
        if [ ! -f "$_src" ]; then
            echo "  [zm] 缺少 $_src —— 桌面不会显示该快捷方式"
            continue
        fi
        _zm_n=$((_zm_n + 1))
        _stage="zm_${_zm_n}.aua"
        cp "$_src" "$STAGE_DIR/$_stage"
        cp "$STAGE_DIR/$_stage" "$ISO_DIR/$ZM_SUBDIR/$_z.aua"
        MODULE_LINES="${MODULE_LINES}    module_path: odd(1:):/${ZM_SUBDIR}/${_z}.aua"$'\n'
        MODULE_LINES="${MODULE_LINES}    module_string: ${ZM_SUBDIR}/${_z}.aua"$'\n'
        echo "  快捷方式: $ZM_SUBDIR/$_z.aua"
    done
fi

# 桌面菜单项只在桌面包真的进镜像时才生成 —— 否则 limine 会引导一个不存在的
# init=run/... 模块，内核只能报"读取失败"。
HAS_DESKTOP=0
for hf in "${aura_files[@]}"; do
    case "$(basename "$hf")" in
        Aura图形引擎2.0.aua) HAS_DESKTOP=1 ;;
    esac
done
export HAS_DESKTOP
# HTML 桌面外壳源文件（第 1 代 dt 桌面已退休，仅在 DT_ASSETS=1 时保留）

DT_HTML_SRC="$AS_SRC_ROOT/dt/Aura桌面/Aura桌面.html"
if [ "$DT_ASSETS" = 1 ] && [ -f "$DT_HTML_SRC" ]; then
    MODULE_LINES="${MODULE_LINES}    module_path: odd(1:):/${SW_DIR_NAME}/Aura桌面.html"$'\n'
    MODULE_LINES="${MODULE_LINES}    module_string: ${SW_DIR_NAME}/Aura桌面.html"$'\n'
fi
# 终端模块(Aura终端tty)已并入 run/ 分包收集，不再单独列出。
# K93: 独立命令包打包为单个"命令包仓库" run/命令.pack ——
#   引导器(limine)对单个菜单条目的模块解析存在截断(约第 30 个模块后丢弃),
#   129 个 .ml 逐个作模块会导致 ls/tar 等字典序靠后的命令包全部丢失
#   (终端报 "读取失败" 并回退内置实现)。改为打包成单个模块, 由内核
#   install_iso_apps 按内部目录解包注册到 VFS run/命令/。
#   包格式: "HDPK1\n" + 目录行("文件名 长度\n" × N) + 空行 + 数据区(顺序拼接)
if [ ${#cmd_dir_aura_files[@]} -gt 0 ]; then
    CMD_PACK="$ISO_DIR/${SW_DIR_NAME}/命令.pack"
    mkdir -p "$(dirname "$CMD_PACK")"
    python3 - "$CMD_PACK" "${cmd_dir_aura_files[@]}" << 'PKEOF'
import sys, os
out = sys.argv[1]
files = sys.argv[2:]
dirs = []
data = b''
for f in files:
    name = os.path.basename(f)
    with open(f, 'rb') as fh:
        c = fh.read()
    # 条目自带相对路径: 内核按路径解包到 run/ 之下(不再认识"命令"这种业务目录)
    dirs.append(('命令/%s %d' % (name, len(c))).encode())
    data += c
with open(out, 'wb') as fh:
    fh.write(b'HDPK1\n')
    fh.write(b'\n'.join(dirs))
    fh.write(b'\n\n')
    fh.write(data)
PKEOF
    MODULE_LINES="${MODULE_LINES}    module_path: odd(1:):/${SW_DIR_NAME}/命令.pack"$'\n'
    MODULE_LINES="${MODULE_LINES}    module_string: ${SW_DIR_NAME}/命令.pack"$'\n'
fi

# ---------- 5y. 全量 UTF-8 点阵字库 → run/utf-8字库/unicode.hdf ----------
#   来源 GNU Unifont 18.0.01（Unicode 18.0 全码点空间，126743 字形 16x16），由
#   scripts/make_utf8_font.py 转成 .hdf（4.8MB）。不编进内核，运行时由
#   install_iso_apps 交给 fbcon 作为 GB2312 之外的字形来源。
FONT_SRC="$SCRIPT_DIR/字库源/unicode.hdf"
if [ -f "$FONT_SRC" ]; then
    MODULE_LINES="${MODULE_LINES}    module_path: odd(1:):/${SW_DIR_NAME}/utf-8字库/unicode.hdf"$'\n'
    MODULE_LINES="${MODULE_LINES}    module_string: ${SW_DIR_NAME}/utf-8字库/unicode.hdf"$'\n'
else
    echo "   (跳过字库: 未找到 字库源/unicode.hdf，可用 scripts/make_utf8_font.py 生成)"
fi
# ---------- 5z. Aura 自有字库覆盖层 → run/utf-8字库/Aura字体.hdf ----------
#   官方 unicode.hdf 保持只读不改；个别自定义字形（如 U+262F 太极图）放这里，
#   内核 fbcon 按【覆盖层优先、官方主库兜底】查找。由 scripts/make_aura_font.py 生成。
AURA_FONT_SRC="$SCRIPT_DIR/字库源/Aura字体.hdf"
if [ -f "$AURA_FONT_SRC" ]; then
    MODULE_LINES="${MODULE_LINES}    module_path: odd(1:):/${SW_DIR_NAME}/utf-8字库/Aura字体.hdf"$'\n'
    MODULE_LINES="${MODULE_LINES}    module_string: ${SW_DIR_NAME}/utf-8字库/Aura字体.hdf"$'\n'
else
    echo "   (跳过 Aura 覆盖字库: 未找到 字库源/Aura字体.hdf，可用 scripts/make_aura_font.py 生成)"
fi
# ---------- 5z2. Aura 彩色表情字库 → run/utf-8字库/Aura表情.hdf ----------
#   HDFC1 彩色位图(ARGB8888)，内核按文件头魔数识别为彩色字库，与单色点阵并存：
#   文字仍走 unicode.hdf，emoji 等彩色图标走这里(glyph 优先)。由 scripts/make_emoji_font.py 生成。
EMOJI_FONT_SRC="$SCRIPT_DIR/字库源/Aura表情.hdf"
if [ -f "$EMOJI_FONT_SRC" ]; then
    MODULE_LINES="${MODULE_LINES}    module_path: odd(1:):/${SW_DIR_NAME}/utf-8字库/Aura表情.hdf"$'\n'
    MODULE_LINES="${MODULE_LINES}    module_string: ${SW_DIR_NAME}/utf-8字库/Aura表情.hdf"$'\n'
else
    echo "   (跳过 Aura 表情字库: 未找到 字库源/Aura表情.hdf，可用 scripts/make_emoji_font.py 生成)"
fi
# ---------- 5z3. 终端背景图 → run/Aura终端tty/背景.bin ----------
#   AUBG1 资源(5字节魔数 + u32 宽 + u32 高 + RGB565 小端)，由
#   命令行源码/工具/png_to_bg.py 从 终端背景.png 生成。内核安装时按魔数识别
#   (不认文件名)，fbcon 按当前分辨率最近邻采样 —— 分辨率/缩放变化自动适配。
TTY_BG_SRC="$SCRIPT_DIR/../命令行源码/终端模块/背景.bin"
if [ -f "$TTY_BG_SRC" ]; then
    mkdir -p "$ISO_DIR/${SW_DIR_NAME}/Aura终端tty"
    cp -f "$TTY_BG_SRC" "$ISO_DIR/${SW_DIR_NAME}/Aura终端tty/背景.bin"
    MODULE_LINES="${MODULE_LINES}    module_path: odd(1:):/${SW_DIR_NAME}/Aura终端tty/背景.bin"$'\n'
    MODULE_LINES="${MODULE_LINES}    module_string: ${SW_DIR_NAME}/Aura终端tty/背景.bin"$'\n'
    echo "  终端背景: 背景.bin ($(stat -c%s "$TTY_BG_SRC") 字节)"
else
    echo "   (跳过终端背景: 未找到 命令行源码/终端模块/背景.bin, 用 工具/png_to_bg.py 生成)"
fi
# ---------- 5z4. 第二张终端背景图 → run/Aura终端tty/背景2.bin ----------
TTY_BG2_SRC="$SCRIPT_DIR/../命令行源码/终端模块/背景2.bin"
if [ -f "$TTY_BG2_SRC" ]; then
    mkdir -p "$ISO_DIR/${SW_DIR_NAME}/Aura终端tty"
    cp -f "$TTY_BG2_SRC" "$ISO_DIR/${SW_DIR_NAME}/Aura终端tty/背景2.bin"
    MODULE_LINES="${MODULE_LINES}    module_path: odd(1:):/${SW_DIR_NAME}/Aura终端tty/背景2.bin"$'\n'
    MODULE_LINES="${MODULE_LINES}    module_string: ${SW_DIR_NAME}/Aura终端tty/背景2.bin"$'\n'
    echo "  终端背景2: 背景2.bin ($(stat -c%s "$TTY_BG2_SRC") 字节)"
else
    echo "   (跳过第二张终端背景: 未找到 命令行源码/终端模块/背景2.bin)"
fi

# ---------- 6y. 根文件系统包 rootfs/rootfs.pack ----------
# 【2026-11-02 单一真值源】VFS 根下的目录树全部来自这里:
#   · 一级目录(auraos/run/usr/boot)、账户目录与标准子目录、/etc 配置
#   · auraos 下的模块 .bin(真实构建产物字节，不再是只有名字的空壳)
#   · 动态链接链(lib64/ld.so、libc)、预置 deb
# 内核只按条目路径建树，不含任何目录名/账户名 —— 与 Linux 的根文件系统一致。
# 目录条目用 "路径/ 0" 表达空目录(pack 格式扩展, 见 register_pack_tree)。
# ROOTFS=0 可关闭(内核将得到空根, 终端无家目录 —— 仅供调试)。
ROOTFS_SRC="$SCRIPT_DIR/../用户态源码/rootfs"
ROOTFS_ITEMS="${ROOTFS_ITEMS:-lib64/ld-linux-x86-64.so.2 lib/x86_64-linux-gnu/libc.so.6 tmp/hello}"
EXTRA_ASSET_ROOT="$AS_SRC_ROOT/dt/Aura桌面"
DEB_SRC="$SCRIPT_DIR/../用户态源码/deb包"
# 账户真值源: "用户名|显示名" 列表；标准子目录顺序即 桌面/文档/下载/图片/视频/音乐
# 2026-11-02: 账户/目录名统一小写 —— 管理员账户 = root，子目录 = zm/wd/xz/tp/sp/yy。
AURA_ACCOUNTS="${AURA_ACCOUNTS:-root|管理员}"
AURA_USER_SUBDIRS="${AURA_USER_SUBDIRS:-zm wd xz tp sp yy}"

if [ "${ROOTFS:-1}" = 1 ]; then
    ROOTFS_PACK="$ISO_DIR/rootfs/rootfs.pack"
    mkdir -p "$(dirname "$ROOTFS_PACK")"
    # ROOTFS_ALL=1: 打包 用户态源码/rootfs/ 整棵树(含 XFCE), 用相对路径。慎用: 体积大。
    if [ "${ROOTFS_ALL:-0}" = 1 ]; then
        ROOTFS_ITEMS="$(cd "$ROOTFS_SRC" && find . -type f -printf '%P\n' | sort)"
    fi
    AURA_ACCOUNTS="$AURA_ACCOUNTS" AURA_USER_SUBDIRS="$AURA_USER_SUBDIRS" \
    ROOTFS_ITEMS="$ROOTFS_ITEMS" \
    python3 - "$ROOTFS_PACK" "$SCRIPT_DIR" "$ROOTFS_SRC" "$EXTRA_ASSET_ROOT" "$DEB_SRC" << 'RPEOF'
import sys, os, re, glob

out, kdir, src, extra, debsrc = sys.argv[1:6]
items = os.environ.get('ROOTFS_ITEMS', '').split()
accounts = os.environ.get('AURA_ACCOUNTS', 'root|管理员').split()
subdirs = os.environ.get('AURA_USER_SUBDIRS', 'zm wd xz tp sp yy').split()

files = []      # (相对路径, 字节)
dirs = []       # 相对路径(空目录)

def add_dir(p):
    p = p.strip('/')
    if p and p not in dirs:
        dirs.append(p)

def add_file(p, b):
    files.append((p.strip('/'), b))

# --- 1) 账户树: usr/<账户>/<标准子目录>/ (空目录如实表达) ---
add_dir('usr')
for acct in accounts:
    name = acct.split('|')[0].strip()
    if not name:
        continue
    add_dir('usr/%s' % name)
    for sub in subdirs:
        add_dir('usr/%s/%s' % (name, sub))

# --- 2) 系统目录骨架 + 真实模块字节(名字取自构建期清单, 内容取真实 .o) ---
for d in ('auraos', 'auraos/aurakl', 'auraos/aurakl/内核组件',
          'auraos/驱动', 'auraos/系统配置',
          'run', 'run/命令', 'run/软件', 'boot', 'etc'):
    add_dir(d)

manifest = os.path.join(kdir, 'build', 'fs_manifest.h')
groups = [('fs_core_names', 'auraos/aurakl'),
          ('fs_support_names', 'auraos/aurakl/内核组件'),
          ('fs_driver_names', 'auraos/驱动'),
          ('fs_config_names', 'auraos/系统配置')]
names = {k: [] for k, _ in groups}
if os.path.isfile(manifest):
    txt = open(manifest, encoding='utf-8').read()
    for key, _ in groups:
        m = re.search(r'%s\[[^\]]*\]\s*=\s*\{(.*?)\};' % key, txt, re.S)
        if m:
            names[key] = re.findall(r'"([^"]*)"', m.group(1))

obj_index = {}
for root, _, fs in os.walk(os.path.join(kdir, 'build')):
    for f in fs:
        if f.endswith('.o'):
            obj_index.setdefault(f[:-2], os.path.join(root, f))

mod_missing = []
for key, dest in groups:
    for name in names.get(key, []):
        p = obj_index.get(name)
        if not p:
            mod_missing.append(name)
            continue
        add_file('%s/%s.bin' % (dest, name), open(p, 'rb').read())

# --- 3) /etc: 账户与标准路径(内核只读这两份数据, 不认识账户名) ---
pw = []
for acct in accounts:
    parts = acct.split('|')
    name = parts[0].strip()
    if not name:
        continue
    disp = parts[1].strip() if len(parts) > 1 else name
    pw.append('%s|/usr/%s|%s' % (name, name, disp))
add_file('etc/passwd', ('\n'.join(pw) + '\n').encode('utf-8'))

paths = [
    'system=/auraos',
    'apps=/run',
    'users=/usr',
    'commands=/run/命令',
    'software=/run/软件',
    'desktop=%s' % (subdirs[0] if len(subdirs) > 0 else 'ZM'),
    'documents=%s' % (subdirs[1] if len(subdirs) > 1 else 'WD'),
    'downloads=%s' % (subdirs[2] if len(subdirs) > 2 else 'XZ'),
]
add_file('etc/paths', ('\n'.join(paths) + '\n').encode('utf-8'))

# --- 4) 预置 deb -> 默认账户的文档目录(不再作为独立模块走 basename) ---
default_user = accounts[0].split('|')[0].strip() if accounts else ''
doc = subdirs[1] if len(subdirs) > 1 else 'WD'
if default_user and os.path.isdir(debsrc):
    for d in sorted(glob.glob(os.path.join(debsrc, '*.deb'))):
        add_file('usr/%s/%s/%s' % (default_user, doc, os.path.basename(d)),
                 open(d, 'rb').read())

# --- 5) 动态链接链与额外素材(原有 ROOTFS_ITEMS 语义保留) ---
missing = []
for rel in items:
    full = os.path.join(src, rel)
    if not os.path.isfile(full):
        full = os.path.join(extra, rel)
    if not os.path.isfile(full):
        missing.append(rel)
        continue
    add_file(rel, open(full, 'rb').read())

# --- 6) 写包: HDPK1 + 目录行("路径/ 0") + 文件行("路径 长度") + 空行 + 数据 ---
lines, data = [], b''
for d in dirs:
    lines.append(('%s/ 0' % d).encode())
for rel, b in files:
    lines.append(('%s %d' % (rel, len(b))).encode())
    data += b
with open(out, 'wb') as fh:
    fh.write(b'HDPK1\n')
    fh.write(b'\n'.join(lines))
    fh.write(b'\n\n')
    fh.write(data)
print('  rootfs.pack: %d 目录 + %d 文件, %d 字节' % (len(dirs), len(files), len(data)))
if mod_missing:
    sys.stderr.write('!! 缺少模块构建产物(未进树): %s\n' % ', '.join(mod_missing))
if missing:
    sys.stderr.write('!! 根文件系统条目缺失: %s\n' % ', '.join(missing))
if mod_missing or missing:
    sys.exit(2)
RPEOF
    MODULE_LINES="${MODULE_LINES}    module_path: odd(1:):/rootfs/rootfs.pack"$'\n'
    MODULE_LINES="${MODULE_LINES}    module_string: rootfs/rootfs.pack"$'\n'
else
    echo "  (跳过 rootfs.pack: ROOTFS=$ROOTFS 源目录=$ROOTFS_SRC)"
fi

# ---------- 6z. 桌面页面素材: run/Aura桌面图标/*.png ----------
#   Aura桌面.html 用【文档相对路径】引用图标(src="Aura桌面图标/此电脑.png")。
#   浏览器语义下这些路径相对文档所在目录, 即 ISO 的 run/ —— 所以素材就按原样
#   放在 Aura桌面.html 旁边, 逐文件作为 limine module 传入; 内核只做"模块 → VFS 文件"
#   的通用搬运(不按后缀过滤、不认识任何具体目录名), 由宿主按文档目录解析相对路径。
#   ASSETS=0 可关闭(只打页面本身)。
if [ "$DT_ASSETS" = 1 ] && [ -d "$EXTRA_ASSET_ROOT/Aura桌面图标" ]; then
    ICON_DIR="$ISO_DIR/${SW_DIR_NAME}/Aura桌面图标"
    mkdir -p "$ICON_DIR"
    _icon_n=0
    for _ai in "$EXTRA_ASSET_ROOT/Aura桌面图标"/*.png; do
        [ -f "$_ai" ] || continue
        _bn="$(basename "$_ai")"
        cp -f "$_ai" "$ICON_DIR/$_bn"
        MODULE_LINES="${MODULE_LINES}    module_path: odd(1:):/${SW_DIR_NAME}/Aura桌面图标/${_bn}"$'\n'
        MODULE_LINES="${MODULE_LINES}    module_string: ${SW_DIR_NAME}/Aura桌面图标/${_bn}"$'\n'
        _icon_n=$((_icon_n + 1))
    done
    echo "  桌面素材: ${_icon_n} 张图标 → ${SW_DIR_NAME}/Aura桌面图标/"
fi

# ---------- 6z3. 桌面壁纸: run/Aura壁纸/*.png ----------
#   桌面本体用 CSS 引用 url("Aura壁纸/壁纸N.png")（控制中心可切换 4 张）。
#   与图标同理走 run/ 相对路径；缺失时 #wall 退回多层渐变底，不会黑屏。
if [ "$DT_ASSETS" = 1 ] && [ -d "$EXTRA_ASSET_ROOT/Aura壁纸" ]; then
    WP_DIR="$ISO_DIR/${SW_DIR_NAME}/Aura壁纸"
    mkdir -p "$WP_DIR"
    _wp_n=0
    for _wi in "$EXTRA_ASSET_ROOT/Aura壁纸"/*.png; do
        [ -f "$_wi" ] || continue
        _bn="$(basename "$_wi")"
        cp -f "$_wi" "$WP_DIR/$_bn"
        MODULE_LINES="${MODULE_LINES}    module_path: odd(1:):/${SW_DIR_NAME}/Aura壁纸/${_bn}"$'\n'
        MODULE_LINES="${MODULE_LINES}    module_string: ${SW_DIR_NAME}/Aura壁纸/${_bn}"$'\n'
        _wp_n=$((_wp_n + 1))
    done
    echo "  桌面壁纸: ${_wp_n} 张 → ${SW_DIR_NAME}/Aura壁纸/"
fi

# ---------- 6z2. 桌面应用: run/软件/*.html ----------
#   桌面启动时用 FS.list 扫描该目录, 目录里每个 .html 自动多出一个桌面图标;
#   点击 → location.assign("软件/名字.html") → 转发器把当前视图换成该页面。
if [ "$DT_ASSETS" = 1 ] && [ -d "$EXTRA_ASSET_ROOT/软件" ]; then
    APPDIR="$ISO_DIR/${SW_DIR_NAME}/软件"
    mkdir -p "$APPDIR"
    _app_n=0
    for _ah in "$EXTRA_ASSET_ROOT/软件"/*.html; do
        [ -f "$_ah" ] || continue
        _bn="$(basename "$_ah")"
        cp -f "$_ah" "$APPDIR/$_bn"
        MODULE_LINES="${MODULE_LINES}    module_path: odd(1:):/${SW_DIR_NAME}/软件/${_bn}"$'\n'
        MODULE_LINES="${MODULE_LINES}    module_string: ${SW_DIR_NAME}/软件/${_bn}"$'\n'
        _app_n=$((_app_n + 1))
    done
    echo "  桌面应用: ${_app_n} 个页面 → ${SW_DIR_NAME}/软件/"
fi

# ---------- 7. 本地 deb 包 -> ISO usr/<默认账户>/<文档>/ ----------
# 2026-11-02: deb 已随 rootfs.pack 进 VFS(条目路径就是 usr/<账户>/<文档>/<deb>),
#   不再作为独立 limine 模块 —— 旧做法会被 basename 处理成 /run/<deb>, 路径错误。
#   这里仅保留 ISO 内的实体副本, 便于光盘检查; VFS 内容以 rootfs.pack 为准。
# 【2026-11-06】测试 deb(aura-hello) 无实际用途，默认不再进 ISO；
#   需要时 DEB_ASSETS=1。
DEB_ASSETS="${DEB_ASSETS:-0}"
DEBSRC="$SCRIPT_DIR/../用户态源码/deb包"
_ACCT0="${AURA_ACCOUNTS%%|*}"
_DOC0="$(echo "$AURA_USER_SUBDIRS" | awk '{print $2}')"
ISODEB="$ISO_DIR/usr/${_ACCT0}/${_DOC0:-WD}"
if [ "$DEB_ASSETS" = 1 ] && [ -d "$DEBSRC" ]; then
    ndeb=0
    for d in "$DEBSRC"/*.deb; do
        [ -e "$d" ] || continue
        bn="$(basename "$d")"
        mkdir -p "$ISODEB"
        cp -f "$d" "$ISODEB/"
        echo "  预置本地 deb: $bn ($(stat -c%s "$d") 字节) -> ISO usr/${_ACCT0}/${_DOC0:-WD}/"
        ndeb=$((ndeb+1))
    done
    [ "$ndeb" -gt 0 ] || echo "  (deb包/ 下没有 .deb 文件)"
else
    echo "  (跳过: 无 $DEBSRC 目录)"
fi

# ---------- Limine 菜单外观：壁纸 ----------
# Limine 12 的图形菜单支持 PNG/JPEG/BMP/QOI 壁纸。这里复用桌面的"夜空"壁纸,
# 让引导界面与进入系统后是同一套视觉。找不到文件就退化成纯色主题。
# 【壁纸 2026-11-05】按用户要求换回 壁纸2.png（1920×1080 / 1.6MB）。
#   之前试过 壁纸3（2560×1440 / 4.2MB），Limine 在 UEFI 下解码要 ~15MB 固件堆，
#   实测会让随后读内核时 VirtualBox 的 EnhancedFatDxe 报 #PF（菜单后卡住）。
#   壁纸2 尺寸/内存都更小，且已有实测可用记录，故回到它。
# 壁纸取"内核源码/主题/"目录（引导界面素材目录），找不到再回退桌面壁纸。
#   GRUB 主题文件（theme.txt / background.png / select_*.png）由下面 python 段
#   生成到 boot/grub/themes/auraos/；此处只定位源图。
# 排查开关: NO_WALLPAPER=1 bash build_iso.sh —— 纯色背景。
WALLPAPER_SRC=""
for _wp in "$SCRIPT_DIR/主题/壁纸2.png" \
            "$SCRIPT_DIR/主题/壁纸.png" \
            "$AS_SRC_ROOT/dt/Aura桌面/Aura壁纸/壁纸2.png"; do
    if [ -f "$_wp" ]; then WALLPAPER_SRC="$_wp"; break; fi
done
if [ "${NO_WALLPAPER:-0}" = "1" ]; then
    WALLPAPER_SRC=""
    echo "  (NO_WALLPAPER=1: 不启用启动壁纸)"
fi
if [ -n "$WALLPAPER_SRC" ]; then
    echo "  启动菜单壁纸: $WALLPAPER_SRC ($(stat -c%s "$WALLPAPER_SRC") 字节)"
fi
export WALLPAPER_SRC

# 用 python3 生成 boot/grub/grub.cfg (标准 multiboot2 菜单)。
# MODULE_LINES 仍是"module_path/module_string"两行一组, 这里只取 module_string
#   作为模块的 VFS 路径, 再用 GRUB 的 module2 挂载:
#     module2 /<路径> <路径>
#   第二个参数即 MB2 module tag 的字符串, 与内核 install_iso_apps 的约定一致。
# K62d 仍适用: 中文模块名不能经环境变量传递, 一律走临时文件按字节读取。
MODULE_FILE="$(mktemp)"
printf '%s' "$MODULE_LINES" > "$MODULE_FILE"
export MODULE_FILE
python3 - "$ISO_DIR/boot/grub/grub.cfg" << 'PYEOF'
import os, sys, time
mf = os.environ.get('MODULE_FILE', '')
mods = []
if mf:
    try:
        with open(mf, 'rb') as _f:
            for _line in _f:
                _line = _line.strip()
                if _line.startswith(b'module_string:'):
                    mods.append(_line.split(b':', 1)[1].strip())
    except OSError:
        mods = []
# CMDLINE_EXTRA: 追加内核命令行(诊断用, 如 noterm=1 / r3diag=1)
_extra = ''
if os.environ.get('CMDLINE_EXTRA'):
    _extra = ' ' + os.environ['CMDLINE_EXTRA']
# 【内核契约】cmdline 只描述通用事实, 不含任何业务概念:
#   init=<模块路径>  要加载并循环重启的用户态模块
#   headless=1       无窗口环境(BSP 主线同步运行), 缺省则作为调度任务
#   poweroff=1       内核执行关机(ACPI)
# 【菜单默认项 2026-11-05】桌面放在第一项: 开机 10 秒无操作直接进图形桌面,
#   命令行退到第二项(原来的默认)。要回到"默认命令行"就跟 Console 行对调。
#   注意: Limine 用 CP437 点阵字库, 标题必须是 ASCII —— 写中文会变乱码,
#   所以中文说明放在 comment 之外用英文(comment 同样是 CP437)。
_has_desktop = os.environ.get('HAS_DESKTOP') == '1'
# 【2026-11-09 ring3 灰度】终端 tty 已在 CPL3 跑通（页表 U 位 + LSTAR 入口 + 蹦床导出）:
#   这两项 Console 默认带 ring3=1，ring3path 限定只有 tty 进 CPL3；
#   桌面/文件管理器等仍是 ring0，逐个迁移。要临时关掉: CMDLINE_EXTRA='ring3=0' 不生效
#   —— cmdline_has 只认 ring3=1，直接改这两行或临时注释。
_r3 = ' ring3=1 ring3path=Aura终端tty'
if os.environ.get('CONSOLE_ONLY') == '1' or not _has_desktop:
    entries = [
        ('AuraOS  终端tty [dynmap]', 'mouse=1 init=run/Aura终端tty/Aura终端tty.aua headless=1 bootlog=1 dynmap=1' + _r3 + _extra,
         'Text terminal  -  dynmap (default)'),
        # 灰度项：不带 headless=1 → 内核走 sched_add_task(1003) 的任务化链路，
        # tty 由 TCB 承载、可被调度器抢占；同步宿主项保留作回归基线/回退。
        ('AuraOS  终端tty [task]', 'mouse=1 init=run/Aura终端tty/Aura终端tty.aua bootlog=1' + _extra,
         'Text terminal  -  TCB task, ring0 static map'),
        ('关机', 'mouse=1 poweroff=1' + _extra,
         'Shut down the machine (ACPI)'),
    ]
    _default = 0
else:
    # 【2026-11-13 菜单重排】用户态程序交给内核调度管理已打通(任务化 + ring3 隔离),
    #   命令行升为第一项: tty 作为 TCB 调度任务跑在 CPL3, 可被调度器抢占。
    #   桌面第二项; 原 Console [dynmap](headless 同步宿主)已移除(能力被任务化项覆盖)。
    # 【2026-11-18】BRIDGE-TEST/STRICT-SMOKE/KTEST 三个内核态自检菜单项已撤下,
    #   测试源文件同步移出内核构建(用户要求: 菜单不出现、内容不编进 ISO)。
    entries = [
        ('AuraOS  终端tty', 'mouse=1 init=run/Aura终端tty/Aura终端tty.aua bootlog=1 ring3=1 ring3path=Aura终端tty' + _extra,
         'Text terminal  -  TCB task, ring3 isolated'),
        ('AuraOS  桌面2.0', 'mouse=1 init=run/Aura图形引擎2.0/Aura图形引擎2.0.aua headless=1' + _extra,
         'Graphical desktop  -  Rust engine 2.0, window manager, applications'),
        ('关机', 'mouse=1 poweroff=1' + _extra,
         'Shut down the machine (ACPI)'),
    ]
    # 开机默认进第一项(终端 tty)。用户 2026-11-13 明确要求默认第一个。
    # 桌面项仍带 headless=1 —— 桌面直启走 run_user_app_sync(BSP 主线同步宿主)。
    _default = 0

# 生成时间写进菜单注释：磁盘上常有多个旧 ISO，看清时间才能确认读到本次构建的配置。
stamp = time.strftime('%Y-%m-%d %H:%M:%S')
# SERIAL=1: GRUB 的菜单/日志同步输出到 COM1（串口是引导黑屏时唯一能穿透的通道）。
_serial = os.environ.get('SERIAL') == '1'

# ---------------- GRUB 主题（壁纸 + 选中项高亮条） ----------------
# 选中项用纯色半透明九宫格 PNG —— 手写 PNG（仅 zlib+struct，不依赖 PIL）。
grub_dir = os.path.dirname(os.path.abspath(sys.argv[1]))
theme_dir = os.path.join(grub_dir, 'themes', 'auraos')
os.makedirs(theme_dir, exist_ok=True)

import struct, zlib
def _png(path, w, h, rgba):
    row = bytes(rgba) * w
    raw = (b'\x00' + row) * h          # 每像素行: filter=0 + RGBA
    def _chunk(tag, data):
        return (struct.pack('>I', len(data)) + tag + data
                + struct.pack('>I', zlib.crc32(tag + data) & 0xffffffff))
    hdr = struct.pack('>IIBBBBB', w, h, 8, 6, 0, 0, 0)
    with open(path, 'wb') as f:
        f.write(b'\x89PNG\r\n\x1a\n')
        f.write(_chunk(b'IHDR', hdr))
        f.write(_chunk(b'IDAT', zlib.compress(raw, 9)))
        f.write(_chunk(b'IEND', b''))

_sel = (79, 195, 247, 70)          # AuraOS 主色 #4fc3f7，半透明
_png(os.path.join(theme_dir, 'select_c.png'),  8, 8, _sel)
_png(os.path.join(theme_dir, 'select_n.png'),  8, 2, _sel)
_png(os.path.join(theme_dir, 'select_s.png'),  8, 2, _sel)
_png(os.path.join(theme_dir, 'select_e.png'),  2, 8, _sel)
_png(os.path.join(theme_dir, 'select_w.png'),  2, 8, _sel)
_png(os.path.join(theme_dir, 'select_ne.png'), 2, 2, _sel)
_png(os.path.join(theme_dir, 'select_nw.png'), 2, 2, _sel)
_png(os.path.join(theme_dir, 'select_se.png'), 2, 2, _sel)
_png(os.path.join(theme_dir, 'select_sw.png'), 2, 2, _sel)

# 壁纸按字节拷贝（中文路径不经 shell，避免转义/编码问题）
_wp = os.environ.get('WALLPAPER_SRC', '')
_has_bg = False
if _wp and os.path.isfile(_wp):
    with open(_wp, 'rb') as _s:
        _blob = _s.read()
    with open(os.path.join(theme_dir, 'background.png'), 'wb') as _d:
        _d.write(_blob)
    _has_bg = True

# 顶部标题用的大号粗体字：grub-mkfont 从系统自带 DejaVu Sans Bold 生成 32px PF2。
# 生成失败(缺工具/缺字体)时自动退化为默认 16px 字体，不至于让主题加载失败。
import subprocess
_font_ok = False
for _ttf in ('/usr/share/fonts/truetype/dejavu/DejaVuSans-Bold.ttf',
             '/usr/share/fonts/truetype/dejavu/DejaVuSans.ttf'):
    if os.path.isfile(_ttf):
        try:
            subprocess.check_call(['grub-mkfont', '-s', '32', '-b',
                                   '-n', 'AuraOS-Title',
                                   '-o', os.path.join(theme_dir, 'auraos-title.pf2'),
                                   _ttf],
                                  stdout=subprocess.DEVNULL,
                                  stderr=subprocess.DEVNULL)
            _font_ok = True
        except Exception:
            _font_ok = False
        break

# title-text 置空：否则 GRUB 会在顶部自己画一行 "GNU GRUB version 2.12"。
_theme = ['# AuraOS GRUB2 theme (generated ' + stamp + ')\n',
          'title-text: ""\n']
if _has_bg:
    _theme.append('desktop-image: "background.png"\n')
_theme += [
    'desktop-color: "#000000"\n',
    '\n',
    # ---- 顶部大标题 AuraOS-2.0（32px 粗体，字体由 grub-mkfont 生成） ----
    '+ label {\n',
    '    top = 2%\n',
]
if _font_ok:
    _theme.append('    font = "AuraOS-Title Bold 32"\n')
_theme += [
    '    left = 0\n',
    '    width = 100%\n',
    '    align = center\n',
    '    text = "AuraOS-2.0"\n',
    '    color = "#ffffff"\n',
    '}\n',
    '\n',
    '+ boot_menu {\n',
    '    left = 18%\n',
    '    top = 32%\n',
    '    width = 64%\n',
    '    height = 46%\n',
    # 【必须显式指定正文字体】GRUB 的"默认字体"是最后 loadfont 的那个：
    # 加载 32px 标题字体后，未指定 item_font 的菜单项会全部变成大粗字，
    # 撑破高亮条、与中文小字混排。这里固定回 unicode.pf2（含 CJK）。
    '    item_font = "GNU Unifont Regular 16"\n',
    '    item_height = 30\n',
    '    item_padding = 8\n',
    '    item_spacing = 8\n',
    '    item_color = "#c8d6e5"\n',
    '    selected_item_color = "#ffffff"\n',
    '    selected_item_pixmap_style = "select_*.png"\n',
    '}\n',
    '\n',
    # ---- 底部操作提示 ----
    '+ label {\n',
    '    top = 88%\n',
    '    left = 0\n',
    '    width = 100%\n',
    '    align = center\n',
    '    font = "GNU Unifont Regular 16"\n',
    '    text = "↑ ↓ 选择      Enter 启动      e 编辑      c 命令行"\n',
    '    color = "#8fa3b8"\n',
    '}\n',
]
with open(os.path.join(theme_dir, 'theme.txt'), 'w') as _f:
    _f.write(''.join(_theme))

lines = [
    b'# AuraOS GRUB2 config (generated ' + stamp.encode() + b')\n',
    b'set timeout=10\n',
    b'set default=' + str(_default).encode() + b'\n',
    b'set gfx_ok=0\n',
    b'set gfxmode=1024x768x32,800x600x32,auto\n',
    b'insmod all_video\n',
    b'insmod gfxterm\n',
    b'insmod png\n',
]
if _serial:
    # 【只输出、不加入输入终端】VirtualBox 的 uartmode=file 串口没有输入源,
    # GRUB 把串口当输入终端时读到的字节会被解释成方向键 —— 实测菜单高亮会在
    # 倒计时中途从 Desktop 跳到 Console, 于是"默认项"形同失效。
    lines += [b'serial --unit=0 --speed=115200\n']
# 图形菜单（gfxterm）+ 主题。字体缺失时保持固件控制台，不至于菜单全黑。
lines += [
    b'if loadfont $prefix/fonts/unicode.pf2 ; then\n',
    b'    set gfx_ok=1\n',
    b'    terminal_output gfxterm\n',
    b'fi\n',
]
if _serial:
    lines += [b'if [ "$gfx_ok" = "1" ] ; then\n',
              b'    terminal_output gfxterm serial\n',
              b'else\n',
              b'    terminal_output console serial\n',
              b'fi\n']
# 主题只在 gfxterm 可用时启用（console 模式下主题不生效也无害）
lines += [b'if [ "$gfx_ok" = "1" ] ; then\n',
          b'    loadfont $prefix/themes/auraos/auraos-title.pf2\n',
          b'    set theme=$prefix/themes/auraos/theme.txt\n',
          b'fi\n']
lines += [b'\n']

# 每个菜单项: multiboot2 内核 + cmdline, 随后 module2 逐个挂载模块。
# module2 的第二个参数 = MB2 module tag 字符串 = 内核眼里的 VFS 路径。
for title, cmd, note in entries:
    lines.append(b"\n# " + note.encode() + b"\n")
    lines.append(b"menuentry '" + title.encode() + b"' {\n")
    lines.append(b'    multiboot2 /boot/AuraOS-kernel.elf ' + cmd.encode() + b'\n')
    for _m in mods:
        lines.append(b'    module2 /' + _m + b' ' + _m + b'\n')
    lines.append(b'    boot\n')
    lines.append(b'}\n')

with open(sys.argv[1], 'wb') as f:
    f.write(b''.join(lines))
PYEOF
rm -f "$MODULE_FILE"

# ---------- 2. 从 fs_manifest.h 解析清单 ----------
# 用法: manifest_list "fs_core_names"
#   提取对应数组里的所有引号字符串, 逐行输出
manifest_list() {
    local key="$1"
    awk -v k="$key" '
        index($0, k"[") > 0 { in_block=1; next }
        in_block && index($0, "}") > 0 { in_block=0; next }
        in_block {
            line = $0
            gsub(/[", \t]/, "", line);
            if (length(line) > 0) print line;
        }
    ' "$MANIFEST"
}

# ---------- 4. run/ (终端模块与命令包) ----------
# 2026-10-31: 原 cm/ 与 as/ 合并为 run/，ISO 内也只保留一个程序目录。
CMD="$ISO_DIR/${SW_DIR_NAME}"
mkdir -p "$CMD"
# 4.1 应用自描述包统一在第 6 段拷入 run/<应用名>/<应用名>.aua（含终端模块），此处不重复拷贝。

# 4.2 K71: 独立命令包 run/命令/*.ml (通用惯例: 一命令一文件;
#     终端 execute_command 未命中内置命令时按名查找 run/命令/<name>.ml 执行)
CMD2="$ISO_DIR/${SW_DIR_NAME}/命令"
mkdir -p "$CMD2"
if [ ${#cmd_dir_aura_files[@]} -gt 0 ]; then
    for hf in "${cmd_dir_aura_files[@]}"; do
        bn="$(basename "$hf")"
        cp "$hf" "$CMD2/$bn"
        echo "  嵌入命令包: $CMD2/$bn"
    done
else
    echo "!! 警告: ${SW_DIR_NAME}/命令/ 下没有任何 .ml（请先运行 命令行源码/build_cmds.sh）"
fi

# 4.3 全量 UTF-8 点阵字库 → run/utf-8字库/unicode.hdf（内核装载为 fbcon 扩展字库）
FONTDIR="$ISO_DIR/${SW_DIR_NAME}/utf-8字库"
mkdir -p "$FONTDIR"
if [ -f "$FONT_SRC" ]; then
    cp -f "$FONT_SRC" "$FONTDIR/unicode.hdf"
    echo "  嵌入全量字库: $FONTDIR/unicode.hdf ($(stat -c%s "$FONT_SRC") 字节)"
fi
if [ -f "$AURA_FONT_SRC" ]; then
    cp -f "$AURA_FONT_SRC" "$FONTDIR/Aura字体.hdf"
    echo "  嵌入 Aura 覆盖字库: $FONTDIR/Aura字体.hdf ($(stat -c%s "$AURA_FONT_SRC") 字节)"
fi
if [ -f "$EMOJI_FONT_SRC" ]; then
    cp -f "$EMOJI_FONT_SRC" "$FONTDIR/Aura表情.hdf"
    echo "  嵌入 Aura 表情字库: $FONTDIR/Aura表情.hdf ($(stat -c%s "$EMOJI_FONT_SRC") 字节)"
fi

# ---------- 6. run/ (应用软件 .aua 真实包) ----------
#     [瘦身] 纯命令行版(CONSOLE_ONLY=1)不打包 桌面应用——ISO 只含内核 + 终端模块。
SW="$ISO_DIR/${SW_DIR_NAME}"
mkdir -p "$SW"
# 6.0 应用自描述包: 每个应用拷入 ISO 的 run/<应用名>/<应用名>.aua
#     (内核走 run_user_app("run/Aura图形引擎2.0/Aura图形引擎2.0.aua") 按路径加载)。
#     K44: 内核经 multiboot2 module 把 .aua 注册进 VFS 的对应子目录。
#     【关键】中文名 .aua 在 WSL/PowerShell 中文 locale 下经 cp 易乱码 → 先用英文名
#     中转拷到临时目录, 再拷入 ISO, 彻底绕开中文名传输损坏问题。
#     (STAGE_DIR/AURA_RENAME/aura_files 已在上方 6x 段收集)
if [ ${#aura_files[@]} -gt 0 ]; then
    for hf in "${aura_files[@]}"; do
        bn="$(basename "$hf")"
        sub="$(basename "$(dirname "$hf")")"
        # 英文名中转 (未登记的英文名包保持原名)
        stage_name="${AURA_RENAME[$bn]:-$bn}"
        mkdir -p "$SW/$sub"
        cp "$hf" "$STAGE_DIR/$stage_name"
        # 用原名拷入 ISO (内核按原中文名加载)
        cp "$STAGE_DIR/$stage_name" "$SW/$sub/$bn"
        echo "  嵌入应用包: $SW/$sub/$bn (中转: $stage_name)"
    done
# HTML 桌面外壳源文件: 拷入 ISO run/(内核注册为 VFS 普通文件, 桌面.aua 运行时读取)
if [ "$DT_ASSETS" = 1 ] && [ -f "$AS_SRC_ROOT/dt/Aura桌面/Aura桌面.html" ]; then
    cp -f "$AS_SRC_ROOT/dt/Aura桌面/Aura桌面.html" "$SW/Aura桌面.html"
    echo "  嵌入桌面外壳: $SW/Aura桌面.html"
fi
elif [ "$CONSOLE_ONLY" != 1 ]; then
    echo "!! 警告: ${SW_DIR_NAME}/ 下没有任何 .aua 包（请先 make -C 用户态源码 生成）"
fi

# ---------- 7. 用户/ (账户 + 标准子目录) ----------
USR="$ISO_DIR/${USER_DIR_NAME}"
mkdir -p "$USR"
# 2026-11-02: 与 rootfs.pack 同一份数据源(AURA_ACCOUNTS / AURA_USER_SUBDIRS),
# 不再在脚本里抄一遍账户名与子目录名 —— 改名只需改上面两个变量。
for _spec in $AURA_ACCOUNTS; do
    _acc="${_spec%%|*}"
    [ -n "$_acc" ] || continue
    adir="$USR/$_acc"
    for _sub in $AURA_USER_SUBDIRS; do
        mkdir -p "$adir/$_sub"
    done
done

# ---------- 7b. 本地 deb 包 → 用户态文件目录 ----------
# 为什么需要这一步：网络接收侧尚未打通，无法在线下载 deb。把 deb 作为
#   【本地包】预置进用户目录（/usr/root/wd = 管理员"我的文档"），
#   这样可以在不依赖网络的前提下验证 "deb 装载 → 解包 → 安装 → 运行" 全链路。
#   来源固定为仓库内 用户态源码/deb包/，避免产物被清理后丢失。
#   【已上移到 limine.conf 生成之前】—— 模块行必须参与配置生成，
#   放在这里（生成之后）会无效。此处保留说明以免后人再放错位置。

echo "=== 目录树已生成, 结构如下 ==="
( cd "$ISO_DIR" && find . -type d | sort | sed 's|[^/]*/|  |g' )

# ---------- 8. 打包 ISO (GRUB2 + grub-mkrescue) ----------
#   grub-mkrescue 直接吃"目录树 + boot/grub/grub.cfg":
#     · i386-pc  (BIOS/El Torito no-emul) 与 x86_64-efi (UEFI) 一次生成;
#     · 不再需要任何预编译引导器镜像 (原 limine-uefi-cd.bin / BOOTX64.EFI 已删除);
#     · grub-mkrescue 会自行调用 xorriso, 参数经 "--" 透传给 xorriso。
echo "  使用引导器: $GRUB_MKRESCUE ($("$GRUB_MKRESCUE" --version 2>/dev/null | head -1))"
rm -f "$ISO"
"$GRUB_MKRESCUE" \
    --compress=xz \
    -o "$ISO" \
    "$ISO_DIR" \
    -- -volid "AuraOS" 2>&1 | tail -5

echo "=== ISO 镜像生成完成: $ISO ==="
ls -lh "$ISO"
