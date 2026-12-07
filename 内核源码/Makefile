# ============================================================================
# AuraOS Makefile (AuraOS)
# ============================================================================

CC      = gcc
LD      = ld
OBJCOPY = objcopy

SRC_DIR = .
BUILD_DIR = AuraOS生成
ISO_DIR  = iso

# 核容量宏不在这里配：SCHED_STATIC_CPUS 全仓没有任何源码使用（调度器用的是
#   Aura调度引擎.c 内的 SCHED_MAX_CPUS，且不由 Makefile 覆盖）——
#   传了也不生效，只会让人以为核容量可在此调。
#   SCHED_STATIC_TASKS 是真实生效的：Aura调度引擎.c 用它给静态堆定容
#   (默认 512)，此处显式定为 1024 —— 会线性增大 .bss，调整时注意 linker.ld 的余量。
CFLAGS  = -ffreestanding -fno-builtin -fno-stack-protector \
          -mno-red-zone -m64 -mcmodel=kernel -DARCH_X86_64 \
          -DSCHED_STATIC_TASKS=1024 \
          -fno-pic -fno-pie -fno-exceptions \
          -Wall -Wextra -Wno-address-of-packed-member \
          -Wno-unused-function -Wno-unused-variable \
          -Wno-incompatible-pointer-types \
          -Wno-discarded-qualifiers -Wno-int-conversion \
          -Wno-shift-count-overflow -Wno-format \
          -I$(SRC_DIR) -I"$(SRC_DIR)/Aura内核/Aura头文件" -I"$(SRC_DIR)/驱动文件(x86-64)" -I$(BUILD_DIR) -I$(APP_DIR) -O1 \
          -MMD -MP

# ============================================================================
# 头文件依赖（-MMD -MP + -include *.d）
# ----------------------------------------------------------------------------
# 为什么这条不能省：以前全树【没有任何头文件依赖】——唯一的头依赖规则是给
#   文件系统模块.o 挂 fs_manifest.h，其余 36 个 .o 只依赖各自的 .c。
#   后果（不是理论风险，是本项目反复发作的实际故障）：
#     · 改 Aura内核唯一总契约头.h（894 行的总契约头，被所有 TU 包含）之后 make
#       什么都不做，产出的内核里【一半 TU 用新契约、一半用旧契约】，
#       既没有编译期也没有链接期信号；
#     · 更糟的是"旧 .o 一直在"会掩盖【源文件已经不存在】这类问题 ——
#       Makefile 曾引用不存在的 驱动文件/输入法.c，靠旧 .o 遮掩了很久，
#       直到有人 make clean 才暴露（干净构建本来就是坏的）。
#     · build_desktop_iso.sh 里甚至写了手工 `rm -f` 强制重编，
#       并注释"Makefile 无头文件依赖 → 旧 ABI 风险"——那是把已知缺陷
#       当流程绕过，而不是修掉它。
#   Linux 的 Kbuild 用 if_changed_dep 对每个目标记录完整依赖（含头文件），
#   "改了不重编"在 Linux 里属于不可接受的正确性缺陷。
# ============================================================================
CFLAGS  += -ffunction-sections -fdata-sections
ASFLAGS += -ffunction-sections

# ============================================================================
# --gc-sections 只有在配了 -ffunction-sections -fdata-sections 时才真正生效
# ----------------------------------------------------------------------------
# 原来 LDFLAGS 有 --gc-sections，而 CFLAGS/ASFLAGS 【没有】分节选项，
# 于是 GC 只能按整段回收（每个 .o 一个 .text），段内单个函数一律回收不掉。
# 实测后果：125 个函数在全树除定义处外零引用，却仍留在镜像里
#   （VGA初始化.c 的 10 个 vga_*、驱动接口与管理.c 的 18 个 class_*/device_*/
#    dma_pool_*、内核入口.c 的两个 *_main_elf 等）。
# 现在补上分节选项，让 --gc-sections 名副其实。
# 注意：这会让"未被引用但确实需要（例如只从汇编/IDT 表引用）"的函数被回收 ——
#   故对这类函数必须加 __attribute__((used))。本项目已有该约定。
# ============================================================================

ASFLAGS = -c -x assembler-with-cpp -ffunction-sections

LDFLAGS = -nostdlib -static -T linker.ld -z max-page-size=0x1000 \
          --gc-sections

# 只编译系统核心文件，排除测试文件和草案文件
# K32: 驱动类模块统一放入"驱动文件/"子目录（物理归组）
# K38f: 应用软件源码统一放入 软件/<应用名>/ 子目录（用户决定：应用别挤系统）
# [瘦身] 窗口管理模块已迁用户态, 不再编进内核:
#   源码 = 用户态源码/dt/Aura图形渲染引擎/窗口管理模块.c(光栅化/窗口/GC 原语),
#   现随 as/桌面.aua 常驻(桌面进程内的图形栈), 内核只留 svc_shell_* 转发口。
# 目录布局：八卦仍在 Aura内核/，驱动仍在 驱动文件(x86-64)/；
#   全部机制源与八卦模块同置于 Aura内核/ 一层（不建子目录），列出如下：
#     启动与入口 —— 启动引导.S / 内核入口 / CPU初始化 / 中断初始化 / 时钟初始化
#     内存管理   —— 内存探测(E820+位图) / 内存区域(真实 VMA/mmap) / 页表管理 / 内核堆 / 地址空间
#     文件系统   —— 磁盘FAT(FAT) / 块设备层(块层)
#     加载与接口 —— aura加载器 / 内核导出符号 / 服务注册表
#     运行库     —— 运行库桩(真 slab + printf)
#   契约层头文件已归入 Aura头文件/（-I"$(SRC_DIR)/Aura内核/Aura头文件" 引入；用户态同名路径见各构建脚本）。
#   【链接顺序保持原样】运行库桩 先于 内存管理模块 等，避免弱符号/重复定义的解析顺序发生变化。
C_SOURCES = $(SRC_DIR)/Aura内核/CPU初始化.c \
            $(SRC_DIR)/驱动文件(x86-64)/Aura显示.c \
            $(SRC_DIR)/驱动文件(x86-64)/time_rt.c \
            $(SRC_DIR)/Aura内核/运行库桩.c \
            $(SRC_DIR)/Aura内核/中断初始化.c \
            $(SRC_DIR)/Aura内核/中断控制与架构.c \
            $(SRC_DIR)/Aura内核/Aura调度引擎.c \
            $(SRC_DIR)/Aura内核/模块总线.c \
            $(SRC_DIR)/Aura内核/模块登记表.c \
            $(SRC_DIR)/Aura内核/模块任务.c \
            $(SRC_DIR)/Aura内核/用户服务宿主.c \
            $(SRC_DIR)/Aura内核/驱动用户态支持.c \
            $(SRC_DIR)/Aura内核/内存探测.c \
            $(SRC_DIR)/Aura内核/页表管理.c \
            $(SRC_DIR)/Aura内核/内核堆.c \
            $(SRC_DIR)/Aura内核/内存管理模块.c \
            $(SRC_DIR)/Aura内核/内核入口.c \
$(SRC_DIR)/Aura内核/用户态引导.c \
            $(SRC_DIR)/Aura内核/时钟初始化.c \
            $(SRC_DIR)/Aura内核/文件系统模块.c \
            $(SRC_DIR)/驱动文件(x86-64)/设备枚举.c \
            $(SRC_DIR)/Aura内核/驱动接口与管理.c \
            $(SRC_DIR)/驱动文件(x86-64)/usb_xhci.c \
            $(SRC_DIR)/驱动文件(x86-64)/usb_msc.c \
            $(SRC_DIR)/驱动文件(x86-64)/ahci.c \
            $(SRC_DIR)/驱动文件(x86-64)/nvme.c \
            $(SRC_DIR)/驱动文件(x86-64)/virtio_blk.c \
            $(SRC_DIR)/驱动文件(x86-64)/virtio_net.c \
            $(SRC_DIR)/驱动文件(x86-64)/acpi.c \
            $(SRC_DIR)/驱动文件(x86-64)/e1000e.c \
            $(SRC_DIR)/驱动文件(x86-64)/ps2_km.c \
            $(SRC_DIR)/Aura内核/aura加载器.c \
            $(SRC_DIR)/Aura内核/IPC与进程管理.c \
            $(SRC_DIR)/Aura内核/内存区域.c \
            $(SRC_DIR)/Aura内核/地址空间.c \
            $(SRC_DIR)/Aura内核/自检与安全权限.c \
            $(SRC_DIR)/Aura内核/磁盘FAT.c \
            $(SRC_DIR)/Aura内核/块设备层.c \
            $(SRC_DIR)/Aura内核/内核导出符号.c \
            $(SRC_DIR)/Aura内核/服务注册表.c \
            $(SRC_DIR)/Aura内核/网络协议栈模块.c
# 网络协议栈模块源码位于 $(SRC_DIR)/Aura内核/，编译进内核（内核入口.c 调用 net_stack_init()）。
#   注意不要写成 $(APP_DIR)/服务/... —— 那会让 make 报 "No rule to make target"。
#   协议栈迁往用户态（网络服务.aua）尚未落地，故此处保持编入内核。
# 软件包管理.c + deb_payload.c 不编入内核：包管理属用户态。
#   内核导出表的 deb_* 是 svc_shell 薄壳：服务未注册时软失败(-38)。
#   软件包服务.aua 以用户态打进 ISO 注册这些服务后，deb 能力即可用。
# 汇编源只显式列真正要链接的那一个（不靠目录 wildcard）：
ASM_SOURCES = $(SRC_DIR)/Aura内核/启动引导.S
C_OBJECTS = $(patsubst $(SRC_DIR)/%.c,$(BUILD_DIR)/%.o,$(C_SOURCES))
ASM_OBJECTS = $(patsubst $(SRC_DIR)/%.S,$(BUILD_DIR)/%.o,$(ASM_SOURCES))
# K62: Aura终端tty外壳(顶栏/边框/滚动条/状态栏/光标) 属于命令行终端范畴, 统一置于 cm/ 目录,
#       物理上从 Aura显示.c 迁出, 仍编译进内核 .bin。
# Aura终端tty外壳在用户态：fbcon 经 fbcon_register_shell_hooks 钩子调用，
#       由终端模块 .aua 加载时注册装饰；不硬编码链入内核。

# 桌面 GUI(桌面主程序/任务栏/桌面右键) 在用户态：由 用户态源码/Makefile 编为
#       桌面.aua；内核任务经 run_user_app 加载，内核侧经 g_dt_* 可空钩子
#       (wm_register_desktop_hooks) 回调桌面。

# 应用软件源码在各应用子目录，由 用户态源码/Makefile 编为 .aua 自描述执行包，
#       经 ISO 预置/动态安装注册到 VFS，运行时由 run_user_app 加载。
#       不链入内核（各 app main 会与内核符号冲突）。
# 用户态源码目录名由探测得出，不硬编码：硬编码会在目录改名后直接报
#   "app_framework.h: 没有那个文件"，而真实原因只是目录名 —— 从编译错误里
#   反推这件事很浪费时间。不存在时给出可执行的提示。
APP_DIR := $(firstword $(wildcard $(SRC_DIR)/../用户态源码))
ifeq ($(APP_DIR),)
$(error 找不到 用户态源码 目录（期望 <仓库根>/用户态源码 存在，\
  且其中含 libc/AuraABI.h）
endif
ALL_OBJECTS = $(ASM_OBJECTS) $(C_OBJECTS)

# 默认目标必须是最先定义的目标，且其依赖变量必须已定义
# （GNU make 规则依赖在读取时立即展开；K9 曾把 all 放 KERNEL 定义前
#   导致依赖为空，make "对 all 无需做任何事"）
KERNEL = $(BUILD_DIR)/AuraOS-kernel.elf
KERNEL_BIN = $(BUILD_DIR)/Aura-kernel.bin   # 纯二进制镜像(反汇编/符号调试用)
ISO    = $(BUILD_DIR)/AuraOS.iso

# ============================================================================
# clangd 编译数据库（IDE 静态分析用）
#   没有它，clangd 走回退模式（"clang <源文件>"，工作目录=工作区根），本目录的
#   相对 -I 全部指错位置，总契约头 Aura内核唯一总契约头.h 找不到 → 头里的类型/宏/函数声明
#   全部"消失"，一个根因炸出二十几条级联误报。
#   输出放在【工作区根】：clangd 从源文件目录逐级向上查找，根目录那一份对
#   整个工作区生效（内核 + 用户态），也只存在这一份，不会出现两份漂移。
#   依赖 C_SOURCES 与本 Makefile：源文件或旗标一变就自动重生成。
#   详见 ../scripts/gen_compile_db.py。
#
# 【注意：本规则必须写在 all 之后】
#   GNU make 的默认目标是【文件中第一个目标】。若把 compile_commands.json 的规则
#   放在 all 之前，`make` 就变成"只重生成编译数据库"，内核根本不编译 ——
#   表象是 make 永远成功、却没有任何 CC/ASM/Kernel linked 输出。
#
# 构建脚本统一放在仓库根的 scripts/（本 Makefile 在 内核源码/ 下执行，
#   故路径写作 ../scripts/）。
# ============================================================================

.PHONY: all clean iso abi-check abi-sync
all: abi-check $(KERNEL_BIN) ../compile_commands.json

../compile_commands.json: $(C_SOURCES) Makefile ../scripts/gen_compile_db.py
	@python3 ../scripts/gen_compile_db.py || true

# ============================================================================
# ABI 契约校验
# ----------------------------------------------------------------------------
# 放在 all 的前置依赖里：ABI 号是内核与用户态之间的【契约】，一旦两侧漂移，
# 症状是"应用发的号内核不认"（或反过来），极难定位。做成构建期断言，
# 漂移就无法构建，而不是等到运行期才发现。
#
# 【写法说明】不要写成 `cmd || (echo ...; exit 1)`：
#   退出码能否传播依赖 shell 对 `||` + 子 shell 的处理，不同 make/shell 版本
#   行为不一致 —— 而一条【不会失败的检查】比没有检查更糟，它给出虚假的安全感。
#   （Linux 用 BUILD_BUG_ON/_Static_assert，失败即编译不过。）
#   这里直接让脚本退出码成为 recipe 退出码：脚本失败 → 非零 → make 中止。
#   脚本自己会打印中文失败原因，无需在此二次包装。
# ============================================================================
abi-check:
	@python3 ../scripts/sync_abi.py --check

abi-sync:
	@python3 ../scripts/sync_abi.py

# 内核纯二进制(反汇编/符号排查用; ISO 引导走 ELF, 不依赖此文件)
$(KERNEL_BIN): $(KERNEL)
	$(OBJCOPY) -O binary $< $@
	@echo "Kernel bin: $@ ($$(stat -c%s $@ 2>/dev/null) bytes)"

# ============================================================================
# K9/K10: 构建时自感应——内核核心系统清单
# 文件系统"系统"目录从此清单生成（不再是 文件系统模块.c 里的写死数组）。
# 改 CORE_MODULES → 重新 make → 文件系统目录自动反映，无需改 C 代码。
# 只列【运行时确定可用】的模块：
#   - 内存管理模块.c：Linux 风格伙伴系统，K10 已真正接入启动链（mm_init 在
#     kernel_main 中调用，mem_map 从 bitmap 借连续内存，空闲页转交伙伴系统，
#     slab 大对象/页分配统一走伙伴系统 mm_is_ready()=true）
#   - 内存探测.c：E820 探测 + bitmap 页分配器（memory_init/page_allocator_init
#     仍真实运行，负责启动早期与 mm_init 的自举）
# ============================================================================
CORE_MODULES = Aura调度引擎 文件系统模块 内存管理模块 内存探测 \
               aura加载器

# K71: 桌面 GUI(桌面主程序/任务栏/桌面右键) 已迁用户态(as/桌面.aua, 由 as/Makefile
#      构建); 窗口管理模块是内核服务(os/系统配置/窗口管理模块.c)。原 DT_MODULES 清单
#      窗口管理模块是内核服务。桌面 UI 的 VFS 展示归 用户态，故内核不建 os/dt/ 占位。

# K15: 支撑组件清单——静态链接进内核但非"系统服务"的底层模块
# (中断初始化/中断控制/运行库桩/启动引导/内核入口等)。
# 文件系统在"系统/内核组件/"子目录下创建它们（用户决定：单开文件夹）。
# 软件/ 目录保留给未来应用软件，不占用。
SUPPORT_MODULES = 中断初始化 中断控制与架构 运行库桩 \
                  CPU初始化 时钟初始化 启动引导 内核入口 \
                  磁盘FAT

# K32: 驱动模块清单——统一归入"系统/驱动文件/"子目录（用户决定：
# 各种驱动都扔进"驱动文件"文件夹，编译产物/运行时目录结构同步归组）。
# 驱动接口与管理(驱动管理核心)/设备枚举(PCI扫描)/Aura显示(模式+绘制+帧缓冲控制台)
DRIVER_MODULES = 驱动接口与管理 设备枚举 Aura显示

# K37m2: 系统配置模块——统一归入"系统/系统配置/"子目录。
# 设置应用移入"软件/设置/"（应用归应用文件夹）。
# [瘦身] 壁纸引擎/壁纸素材已迁用户态(壁纸服务.aua, 见 as/服务/壁纸服务.c)——
#       不再编进内核, 故清单为空(用户态服务持有唯一壁纸状态, 桌面/设置薄壳转发)。
CONFIG_MODULES =

# 应用目录不在这里维护清单：VFS 目录内容全部动态产生
#       （ISO 预置注册 + 运行时安装），内核不预创建 <应用>.bin 占位。

$(BUILD_DIR)/fs_manifest.h: Makefile
	@mkdir -p $(BUILD_DIR)
	@printf '/* 自动生成: 内核系统清单 (构建时自感应, 勿手改) */\n' > $@
	@printf '#ifndef _FS_MANIFEST_H\n#define _FS_MANIFEST_H\n' >> $@
	@printf '#define FS_CORE_COUNT $(words $(CORE_MODULES))\n' >> $@
	@printf 'static const char *const fs_core_names[FS_CORE_COUNT] = {\n' >> $@
	@for m in $(CORE_MODULES); do printf '    "%s",\n' "$$m"; done >> $@
	@printf '};\n' >> $@
	@printf '#define FS_SUPPORT_COUNT $(words $(SUPPORT_MODULES))\n' >> $@
	@printf 'static const char *const fs_support_names[FS_SUPPORT_COUNT] = {\n' >> $@
	@for m in $(SUPPORT_MODULES); do printf '    "%s",\n' "$$m"; done >> $@
	@printf '};\n' >> $@
	@printf '#define FS_DRIVER_COUNT $(words $(DRIVER_MODULES))\n' >> $@
	@printf 'static const char *const fs_driver_names[FS_DRIVER_COUNT] = {\n' >> $@
	@for m in $(DRIVER_MODULES); do printf '    "%s",\n' "$$m"; done >> $@
	@printf '};\n' >> $@
	@printf '#define FS_CONFIG_COUNT $(words $(CONFIG_MODULES))\n' >> $@
	@printf 'static const char *const fs_config_names[FS_CONFIG_COUNT] = {\n' >> $@
	@for m in $(CONFIG_MODULES); do printf '    "%s",\n' "$$m"; done >> $@
	@printf '};\n' >> $@
	@printf '#endif /* _FS_MANIFEST_H */\n' >> $@
	@echo "fs_manifest.h: $(words $(CORE_MODULES)) core + $(words $(SUPPORT_MODULES)) support + $(words $(DRIVER_MODULES)) driver + $(words $(CONFIG_MODULES)) config"

$(KERNEL): $(ALL_OBJECTS) linker.ld
	@mkdir -p $(BUILD_DIR)
	$(LD) $(LDFLAGS) -o "$@" $(foreach o,$(ALL_OBJECTS),"$(o)")
	@echo "=== Kernel linked: $@ ==="
	@ls -lh $@


$(BUILD_DIR)/%.o: $(SRC_DIR)/%.S
	@mkdir -p $(dir $@)
	$(CC) $(ASFLAGS) -o $@ $<
	@echo "ASM: $<"

# 内核入口.c 用 -O0 编译，防止编译器优化掉串口调试代码 (必须放在通用规则之前)
# 目标路径必须与源所在目录一致（Aura内核/ 下），否则会回落到通用 -O1 规则。
$(BUILD_DIR)/Aura内核/内核入口.o: $(SRC_DIR)/Aura内核/内核入口.c
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS) -O0 -c -o $@ $<
	@echo "CC:  $< (debug, -O0)"

# K9: 文件系统模块.c 依赖构建时自感应清单（改 CORE_MODULES 自动重编）
# 目标路径必须写全 $(BUILD_DIR)/Aura内核/文件系统模块.o ——
#   只写 $(BUILD_DIR)/文件系统模块.o 会让规则失配：改 CORE_MODULES 不会触发
#   该文件重编，清单与 VFS 目录树就不一致了。
$(BUILD_DIR)/Aura内核/文件系统模块.o: $(SRC_DIR)/Aura内核/文件系统模块.c $(BUILD_DIR)/fs_manifest.h

# 注: 源/产路径里的目录名可能含 shell 特殊字符(如 驱动文件(x86-64) 的圆括号),
#     故 recipe 中 $@/$< 一律加引号 —— make 的依赖解析不受影响, 交给 shell 时才安全。
$(BUILD_DIR)/%.o: $(SRC_DIR)/%.c
	@mkdir -p "$(dir $@)"
	$(CC) $(CFLAGS) -c -o "$@" "$<"
	@echo "CC:  $<"

# 应用不由本 Makefile 编译：应用一律编成 .aua，走 用户态源码/Makefile。


iso: $(KERNEL_BIN)
	@bash build_iso.sh

# [瘦身] 纯命令行版 ISO: 只含 内核 + 终端模块(含命令包), 不打包桌面应用,
#   limine 只留 Console 单条目。
#   产物是 AuraOS生成/AuraOS-console.iso —— 【不再覆盖】AuraOS生成/AuraOS.iso,
#   否则"同一路径一会儿有桌面一会儿没有", 极容易挂错 ISO 排查半天。
iso-console: $(KERNEL_BIN)
	@CONSOLE_ONLY=1 bash build_iso.sh

clean:
	# K32: 只删编译产物，保留 AuraOS生成/chaos-hd.img（虚拟硬盘是持久数据，非编译产物）
	@echo "【注意】本目标会删除 AuraOS生成/AuraOS.iso；若该 ISO 正被虚拟机挂载为光驱，"
	@echo "         rm 会因权限不足失败 —— 请先在虚拟机里断开光驱再 clean。"
	find $(BUILD_DIR) -name "*.o" -delete 2>/dev/null || true
	find $(BUILD_DIR) -name "*.d" -delete 2>/dev/null || true
	@# 逐个删除且各自容错：任一文件被占用（如 ISO 挂载中）不应中断整个 clean，
	@# 更不应出现"前面的 find 已删光 .o、这里的 rm 却失败"这种半清理状态。
	@for f in $(BUILD_DIR)/*.elf $(BUILD_DIR)/*.bin $(BUILD_DIR)/*.iso \
	          $(BUILD_DIR)/fs_manifest.h; do \
	    [ -e "$$f" ] && rm -f "$$f" 2>/dev/null || true; \
	done
	rm -rf $(ISO_DIR) 2>/dev/null || true
	@echo "=== Clean done (chaos-hd.img 保留) ==="

# ============================================================================
# 头文件依赖文件（由 -MMD 生成，与 .o 同名仅后缀不同）
# ----------------------------------------------------------------------------
# 为什么放在文件末尾：-include 对不存在的文件是【静默忽略】的（这正是我们要的
#   ——首次构建时 .d 还不存在）。放在末尾可确保 C_OBJECTS/ASM_OBJECTS 已定义。
# ============================================================================
-include $(C_OBJECTS:.o=.d)
-include $(ASM_OBJECTS:.o=.d)

