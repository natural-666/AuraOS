# ============================================================================
# as/Makefile — AuraOS 用户态应用软件 构建
# ----------------------------------------------------------------------------
# 目标: 把 as/ 下的应用软件编译成独立 ELF, 不链入内核 chaos-kernel.elf。
#       应用对内核服务(window_/gc_/wm_/fbcon_/kbd 等)的调用在加载期由内核
#       ELF加载器 用"内核导出符号表"重定位(bind)到内核真实地址。
#       内核侧通过 run_user_app() 加载运行这些 ELF。
#
# 用法 (WSL, 中文路径): make -f Makefile
# ============================================================================

CC      = gcc
LD      = ld
OBJCOPY = objcopy

# 用户态编译标志: freestanding, 不用内核模型, 不用 PIC/PIE(走绝对地址)
# K140: -mcmodel=large —— 用户态对内核导出符号的引用必须编成 64 位绝对寻址。
#   原因: 内核符号在高半区(0xffffffff81xxxxxx), 加载器对 PC32/PLT32 只写 32 位补丁
#   (val=S+A-P), CPU 执行 call rel32 时对位移做符号扩展 —— 只有补丁点 P 小于
#   最靠下的内核符号偏移(≈16MB)才落得回高半区, 否则跳到 0x81xxxxxx 幻影地址 → #UD。
#   large 模型把外部符号访问编成 movabs $sym,%rax + call *%rax, 重定位类型是
#   R_X86_64_64 —— 加载器唯一"全宽写入、零地址假设"的类型, 故应用基址/镜像尺寸
#   与正确性彻底无关(等价于 Linux/KDE 用 GOT 装 64 位绝对地址)。
#   注: 不能用 -fno-plt —— ld 会发 R_X86_64_GOTPCREL, 加载器不支持该类型会拒绝加载。
# K45: 强制纯整数/通用指令, 禁用 SSE/MMX/AVX/浮点。原因:
#   终端模块在 ring0 跑, 而 VirtualBox 默认模拟 CPU 的 SSE 状态(CR0.TS/CR4.OSFXSR)
#   与 QEMU 不同, gcc -O1 生成的 movaps/movups 会在 VBox 上触发 #UD(未定义操作码)
#   导致 "非syscall #GP/#UD at RIP=... op=0x34" 崩溃。禁用 SIMD 后代码全为整数指令,
#   在任何虚拟化 CPU 上都能跑(已验证 QEMU + VirtualBox 双跑通过)。
CFLAGS  = -ffreestanding -fno-builtin -fno-stack-protector \
          -mno-red-zone -m64 -fno-pic -fno-pie -fno-exceptions \
          -fno-asynchronous-unwind-tables \
          -mno-sse -mno-mmx -mno-avx -mno-avx2 -mno-avx512f -mno-avx512vl \
          -mno-avx512bw -mno-avx512dq -mno-avx512cd \
          -msoft-float -mno-80387 -mno-fp-ret-in-387 \
          -mcmodel=large \
          -Wall -Wextra -Wno-unused-function -Wno-unused-variable \
          -Wno-format -Wno-int-conversion -Wno-implicit-function-declaration \
          -Wno-builtin-declaration-mismatch \
          -O1 -I. -Ilibc -I../内核源码 -I../内核源码/Aura内核/Aura头文件

# -I../内核源码 -I../内核源码/Aura内核/Aura头文件 的用途：
#   用户态与内核共享唯一接口契约 内核源码/Aura内核接口.h（类型/常量/238 条原型）。
#   为什么必须共享一份：同一接口在多个头文件各写一遍，必然漂移 ——
#   例如 disk_enum_cb_t 的第 5 参数内核写 bool、用户态写 int（回调类型不一致=UB）。
#   故用户态统一 include 契约头，不再自己抄声明。

# 关键: 必须保留节头表/符号表/重定位节(.rela), 内核 ELF加载器 elf_relocate()
# 才能在加载期把应用对内核导出符号(内核导出符号.c)的调用 bind 到真实地址。
# 若用 --gc-sections + --unresolved-symbols=ignore-all, .symtab/.rela 会被丢弃,
# elf_relocate 因 e_shnum==0 直接跳过 → 所有内核调用跳垃圾地址 → #GP 死机。
# 因此去掉 --gc-sections, 且 --unresolved-symbols=ignore-all 仅用于链接期不报错
# (运行时由内核解析), 节信息必须保留。
# 注意: 封包成 .aua 时【禁止 strip】, 否则内嵌 ELF 的 .symtab/.rela 丢失同样死机。
# -q/--emit-relocs: 强制 ld 在 ET_EXEC 输出中保留 .rela 重定位节。
# 否则 ld 对不可解析的 undefined 符号(内核导出符号 kbd_read_char 等)直接置 0
# 并丢弃 .rela 节 → elf_relocate 无重定位可扫描 → 内核调用跳垃圾地址 → #GP 死机。
# 保留 .rela 后, 加载期 elf_relocate 才能用内核导出符号表 bind 这些调用到真实地址。
LDFLAGS = -nostdlib -static -T link_user.ld -z max-page-size=0x1000 \
          -e _start --unresolved-symbols=ignore-all -q --emit-relocs

# ==================== .aua 封包 ====================
# AuraOS 应用软件包格式: 自描述包(头部魔数 + 元数据 + 内嵌标准 ELF)。
# 加载时内核剥壳直接执行内嵌 ELF, 元数据供桌面/任务栏动态展示(无需硬编码)。
# 元数据文本(key=value): name=拼音token display=中文显示名 icon=内置图标type
#                        color=ARGB颜色 version=版本 [deps=依赖,逗号分隔]
PACK_AURA = ./pack_aura.sh

# 公共运行库 (crt0 + ulib + fortify stub)
# K62c: term_kernel_stub.o 提供 _FORTIFY_SOURCE 检查函数(__printf_chk/__snprintf_chk/
#        __strncpy_chk/__memcpy_chk/__strncat_chk), 缺失时应用 .aua 会 bind 失败跳 0 崩溃。
# usys.o = 用户态 syscall 垫片：
#   提供 kapi_puts/kapi_msleep/kapi_exit/kapi_gettime_ms 与【用户侧 kmalloc/kfree】。
#   —— 那在 ring0 下可用，但在 CPL3 下不成立（内核函数内有 cli 等特权指令 ⇒ #GP）。
#   有了本文件的定义，链接期即满足这些符号，加载器不再 bind 它们，应用只经 int 0x80。
LIBC_OBJS = crt0.o libc/ulib.o libc/usys.o libc/term_kernel_stub.o

# 示范应用：debin 是本地 deb 安装器（纯用户态，验证"deb → 目录树 → 动态查找 → 安装"）
USR_APPS = debin

# Aura终端tty (独立 ELF: 基础命令行交互核心, 不依赖桌面/GUI)
TERM_MOD_OBJS = 终端模块/Aura终端tty.o
# 终端软件 (GUI 应用: 桌面里的"终端"软件, 独立 ELF)
TERM_APP_OBJS = ZDJR/终端软件.o

# 文件管理器 / 任务管理器 / 设置 由 as/桌面.html 里的 HTML 应用承担 ——
#   同一套 UI 语言、零原生绘制，故不需要独立的原生 GUI .aua。
#   应用运行地址由内核地址空间分配器按窗分配（统一链接基址 BASE_LINK），
#   不需要人工排布基址。
# ==================== 媒体库(用户态) ====================
# 由 内核源码/ 迁入 媒体/ 并在用户态启用:
#   视频解码器.c = baseline JPEG + MJPEG AVI 解码(定点整数 IDCT: 无浮点/无 SIMD)
#   图像解码器.c = PNG/BMP 解码(复用 解压.c 的 inflate_raw)
#   解压.c       = DEFLATE/gzip(图像解码器 PNG 与浏览器网页 gzip 共用)
#   媒体部署.c   = 内嵌演示素材落盘 + 解码自检  媒体素材.c = 内嵌演示数据
# 这些模块 include 内核头并调用内核导出符号(kmalloc/kfree/sys_*), 加载期由
# 内核导出符号表绑定; printk 宏在应用侧映射为本地 printf(-Dprintk_impl=printf)。
MEDIA_CFLAGS = $(CFLAGS) $(KDIR_INC) -Dprintk_impl=printf
媒体/%.o: 媒体/%.c
	$(CC) $(MEDIA_CFLAGS) -c $< -o $@

MEDIA_DECODE_OBJS = 媒体/视频解码器.o          # JPEG/AVI 解码(浏览器与播放器共用)

# 浏览器能力已收编进 dt/Aura图形渲染引擎（与窗口系统无关，任何"窗口内显示 HTML"
#   的场景直接调用即可）：
#     · <style> 块提取(喂 engine_parse_stylesheet)   → aura_parse_styles_in_html()
#     · 行式文档绘制(标题/段落/列表/对齐/链接/图片占位/滚动条) → aura_paint_doc()
#     · 滚动与滚动条命中几何                          → aura_rows_fit/aura_scroll_max/
#                                                      aura_clamp_scroll/aura_scrollbar_hit()
# 视频播放器(含内嵌演示素材与落盘)
PLAYER_OBJS  = SPBFQ/视频播放器.o $(MEDIA_DECODE_OBJS) 媒体/媒体部署.o 媒体/媒体素材.o
# 桌面包：内核 → as/桌面.aua(转发器 + 渲染引擎 + 显示栈) → as/桌面.html(界面本体)
#   本目标 = 转发器 + 引擎 + 显示栈，产物名为 桌面.aua：
#   · dt/转发.c        —— 引导/输入/帧转发/启动桥(不含任何界面决定)
#   · Aura.../服务导出.c —— 显示栈胶水: libc 垫片 + gc_/wm_/window_ handler 注册
#   · Aura.../窗口管理模块.c —— 光栅化 + 窗口合成 + present
#   · engine/engine_js/paint/doc/view —— 纯渲染(解析/布局/JS/绘制/命中/页面流水线)
#
#   窗口管理模块直接链进桌面.aua（不单独起服务进程）：桌面进程自己持有
#   光栅化 + offscreen/present，于是链路是
#       内核 → 桌面(引擎+光栅化) → as/桌面.html
#   比"独立窗口管理服务"少一个进程与一次注册表跳转。
#   dt/Aura图形渲染引擎/服务导出.c 提供该模块需要的 libc 垫片
#   (abs/strdup/printk_impl)，并把 handler 注册进内核服务表。


# DESKTOP_OBJS 是历史变量：没有任何目标依赖它（见文件尾部说明），保留供查阅。
DESKTOP_OBJS = dt/转发.o dt/Aura图形渲染引擎/服务导出.o dt/Aura图形渲染引擎/窗口管理模块.o \
               dt/Aura图形渲染引擎/engine.o \
               dt/Aura图形渲染引擎/paint.o dt/Aura图形渲染引擎/doc.o \
               dt/Aura图形渲染引擎/view.o \
               dt/Aura图形渲染引擎/图像解码器.o dt/Aura图形渲染引擎/解压.o \
               dt/Aura图形渲染引擎/svg.o dt/Aura图形渲染引擎/raster.o
# 用户态服务：软件包服务（服务/软件包管理.c + 服务/deb_payload.c）
#   目前接 pkg_list_installed 转发口，其余待接入。
SVC_PKG_OBJS = 服务/软件包服务.o 服务/软件包管理.o 服务/deb_payload.o
# 用户态服务：窗口管理服务。承载 窗口管理模块.c（定义 window_/wm_/gc_/desktop_
#   系列全部 handler）+ 本服务主程序（注册+驻留）。
#   该服务默认不启动 —— 实现体已随 桌面.aua 常驻；本变量与规则保留，
#   便于需要时按"服务模式"单独验证。
SVC_WM_OBJS = dt/Aura图形渲染引擎/窗口管理模块.o dt/Aura图形渲染引擎/窗口管理服务.o

# 终端构建：Aura终端tty.elf/.aua 由 命令行源码/build.sh 构建（源码在
#   命令行源码/终端模块/），本 Makefile 不承担该规则。
#
# 默认清单之外的组件（源码保留，需要时把目标名加回对应变量即可）：
#   · 窗口管理服务.elf —— 实现体已并入 桌面.elf，不作为独立服务进程随开机启动
#   · 文件管理器 / 任务管理器 / 设置 —— 功能由 as/桌面.html 内的 HTML 应用承担
#   · 旧 dt HTML 桌面引擎(Aura渲染引擎) —— 桌面已换为 Rust 的 Aura图形引擎2.0.aua
ELFS = $(addsuffix .elf,$(USR_APPS)) 软件包服务.elf

# .aua 执行包(自描述包): 编译后由内核/桌面直接执行, 无需硬编码路径
# 每个应用在自己的子目录：run/<应用名>/<应用名>.aua（仓库根 run/ 唯一产物目录）。
APP_RUN = ../run
AURAS_STD = $(ELFS:.elf=.aua)
AURAS = $(foreach a,$(AURAS_STD),$(APP_RUN)/$(basename $(a))/$(a))

# 各应用自描述元数据(name=拼音token display=中文显示名 icon=内置图标type color=ARGB version=版本)
# icon 0~9 与 as/dt/任务栏.c 内置图标枚举一致; color 为 ARGB 磁贴背景色
define meta_Aura终端tty
name=AURATTY;display=Aura终端tty;icon=1;color=0xFF2C2C2C;version=1.0
endef
define meta_终端
name=ZDJR;display=终端;icon=1;color=0xFF2C2C2C;version=1.0
endef
# 文件管理器 / 任务管理器 / 设置 的元数据不在本文件：它们由 as/桌面.html
#   内的 HTML 应用承担；桌面包的元数据在下方 meta_桌面 里。
# 浏览器与任务管理器同理（引擎能力见 dt/Aura图形渲染引擎/paint.c）。
define meta_视频播放器
name=SPBFQ;display=视频播放器;icon=4;color=0xFF26A69A;version=1.0
endef
# debin: 本地 deb 安装器（纯用户态）。hidden=1 —— 它不是给用户点的图标应用，
#   而是用来验证"本地 deb → 目录树 → 动态查找 → 安装"链路的工具。
define meta_debin
name=DEBIN;display=本地deb安装;icon=2;color=0xFF8D6E63;version=1.0;hidden=1
endef
# hidden=1 = 内部组件/服务 —— 不作为用户应用出现在桌面图标、开始菜单、
#   任务栏里（桌面主程序读元数据里的这个标记后跳过，不硬编码包名）。
# 桌面宿主统一由 Rust 的 Aura图形引擎2.0 承担（见 用户态源码/build_aura2.sh），
#   第 1 代 dt HTML 桌面宿主不再编包，故无 meta_Aura渲染引擎。
define meta_软件包服务
name=YHBR;display=软件包服务;icon=2;color=0xFF58736b;version=1.0;hidden=1
endef
define meta_窗口管理服务
name=CKGL;display=窗口管理服务;icon=3;color=0xFF3E5F8A;version=1.0;hidden=1
endef

# ==================== 链接基址（唯一，且不再有运行期含义） ====================
# 应用运行地址由内核在装载时向地址空间分配器申请镜像窗，
# 段实际地址 = p_vaddr + lbase（lbase = 窗内对齐起点 - 最低链接地址），
# 由 elf_relocate 逐条修正 .rela（绝对重定位 +lbase，PC 相对不变）。
# ⇒ 链接基址只是"重定位基准偏移"，不是"应用住在哪"的声明：
#   · 所有包可以共用同一个基准，互不冲突（运行期由分配器保证窗不相交 + 隔离页）；
#   · 不需要按包维护地址表，也不会出现"表里 32MB 被内核 .bss 占用"这类事故；
#   · 镜像区边界由 __mb2_stage 死亡段推导（内核侧），本文件无需地址表。
BASE_LINK = 0x1000


.PHONY: all clean
all: $(AURAS)

%.o: %.c
	$(CC) $(CFLAGS) -c $< -o $@

# 窗口管理模块.o 需 include 内核头(Aura内核唯一总契约头.h 在 ../内核源码,
# fbcon_gb2312.h 在 ../内核源码/驱动文件(x86-64))。仅本模块加内核头路径,
# 不影响其它应用(避免头文件同名冲突)。
# 注意：驱动目录名带括号，路径必须加引号，否则 shell 会把 ( 当语法。
KDIR_INC = -I../内核源码 "-I../内核源码/驱动文件(x86-64)"
dt/Aura图形渲染引擎/窗口管理模块.o: dt/Aura图形渲染引擎/窗口管理模块.c
	$(CC) $(CFLAGS) $(KDIR_INC) -c $< -o $@

# K131c: 软件包管理.c 同样 include 内核头 Aura内核唯一总契约头.h(在 ../内核源码), 加同款路径
服务/软件包管理.o: 服务/软件包管理.c
	$(CC) $(CFLAGS) $(KDIR_INC) -c $< -o $@

# DNS客户端.c include 内核头 Aura内核唯一总契约头.h(用 net_*/socket 接口)，
# 故与窗口管理模块/软件包管理同款加内核头路径。
服务/DNS客户端.o: 服务/DNS客户端.c
	$(CC) $(CFLAGS) $(KDIR_INC) -c $< -o $@

# 图像解码器/解压 在引擎目录内自带（渲染引擎自带图像解码，不借 媒体/）。
# 它们 include 内核头 Aura内核唯一总契约头.h(kmalloc/kfree/inflate_raw), 故加内核头路径。
dt/Aura图形渲染引擎/图像解码器.o: dt/Aura图形渲染引擎/图像解码器.c
	$(CC) $(CFLAGS) $(KDIR_INC) -Dprintk_impl=printf -c $< -o $@

# 转发器 include view.h/engine.h(HTML 渲染流水线), 故给引擎目录头路径
dt/转发.o: dt/转发.c
	$(CC) $(CFLAGS) -Idt/Aura图形渲染引擎 -c $< -o $@

# dt/Aura图形渲染引擎 下的源文件 include 同目录头文件（engine.h 等），故 -I 本目录
dt/Aura图形渲染引擎/%.o: dt/Aura图形渲染引擎/%.c
	$(CC) $(CFLAGS) -Idt/Aura图形渲染引擎 -c $< -o $@

# --- JS 引擎适配层 ---
# js启动.js(DOM 语义的 JS 半边) → engine_qjs_boot.h(字节数组, 免转义)
dt/Aura图形渲染引擎/engine_qjs_boot.h: dt/Aura图形渲染引擎/js启动.js dt/Aura图形渲染引擎/tools/embed_js.py
	python3 dt/Aura图形渲染引擎/tools/embed_js.py $< $@

# 适配层本身只做整数/指针转发, 沿用全局 -mno-sse 即可。
# 若要接回 QuickJS，需要把它上游源码的包含路径加到这里，并在下方补库产出规则。
dt/Aura图形渲染引擎/engine_qjs.o: dt/Aura图形渲染引擎/engine_qjs.c dt/Aura图形渲染引擎/engine_qjs_boot.h
	$(CC) $(CFLAGS) -Idt/Aura图形渲染引擎 -c $< -o $@

# 本文件不构建 lexbor / QuickJS / musl：桌面渲染引擎为自研，不依赖它们。
libc/ulib.o: libc/ulib.c
	$(CC) $(CFLAGS) -c $< -o $@

# 用户态通用堆(malloc/calloc/realloc/free/malloc_usable_size): brk 之上做块管理
libc/堆.o: libc/堆.c
	$(CC) $(CFLAGS) -c $< -o $@

# --- Aura终端tty (独立 ELF: 基础命令行交互核心) ---
Aura终端tty.elf: $(TERM_MOD_OBJS) $(LIBC_OBJS)
	$(LD) $(LDFLAGS) --defsym=BASE=$(BASE_LINK) -o $@ $(TERM_MOD_OBJS) $(LIBC_OBJS)

# --- 终端软件 (独立 ELF: 桌面 GUI 终端应用) ---
终端.elf: $(TERM_APP_OBJS) $(LIBC_OBJS)
	$(LD) $(LDFLAGS) --defsym=BASE=$(BASE_LINK) -o $@ $(TERM_APP_OBJS) $(LIBC_OBJS)

# --- 视频播放器 (独立 ELF) ---
视频播放器.elf: $(PLAYER_OBJS) $(LIBC_OBJS)
	$(LD) $(LDFLAGS) --defsym=BASE=$(BASE_LINK) -o $@ $(PLAYER_OBJS) $(LIBC_OBJS)

# 浏览器没有独立 ELF：其绘制/样式能力已并入 dt/Aura图形渲染引擎/paint.c，
#   由 桌面.elf 链接。
#
# 第 1 代 dt HTML 渲染引擎包（Aura渲染引擎.elf/.aua）不提供构建目标：
#   · 默认清单(ELFS/AURAS)不含它；
#   · 内核源码/build_iso.sh 的 run/ 收集循环按目录名排除残留的旧 .aua；
#   · dt/ 源码保留在工作区供查阅，引擎能力已由 Rust 2.0 重写。
#   DESKTOP_OBJS / SVC_WM_OBJS / dt/%.o 只是历史变量与模式规则，
#   没有任何目标依赖它们，make / make all 不会触碰 dt/ 目录。

# --- [瘦身] 用户态服务程序: 软件包服务 (迁出内核的模块) ---
软件包服务.elf: $(SVC_PKG_OBJS) $(LIBC_OBJS)
	$(LD) $(LDFLAGS) --defsym=BASE=$(BASE_LINK) -o $@ $(SVC_PKG_OBJS) $(LIBC_OBJS)

# --- 本地 deb 安装器（纯用户态，验证"本地 deb → 目录树 → 动态查找 → 安装"）---
# 载荷 deb_local_payload.c 随仓库自带，不依赖 .deb 重新生成（否则 make 会因缺包中断）。
# 若确实要从别的 .deb 重新生成：
#     python3 ../scripts/gen_deb_app_payload.py <deb> 服务/deb_local_payload.c g_local_deb_payload
# .deb 是用户态包，故放在 用户态源码/deb包/（不是内核的一部分）。
服务/deb_local_payload.c:
	@echo "错误: 缺少 服务/deb_local_payload.c（仓库应自带该文件）" >&2; exit 1

debin.elf: as/debin.o 服务/deb_local_payload.o $(LIBC_OBJS)
	$(LD) $(LDFLAGS) --defsym=BASE=$(BASE_LINK) -o $@ as/debin.o 服务/deb_local_payload.o $(LIBC_OBJS)

# --- [瘦身] 用户态服务程序: 窗口管理服务 (迁出内核的模块) ---
窗口管理服务.elf: $(SVC_WM_OBJS) $(LIBC_OBJS)
	$(LD) $(LDFLAGS) --defsym=BASE=$(BASE_LINK) -o $@ $(SVC_WM_OBJS) $(LIBC_OBJS)

# --- .aua 封包 ---
# 标准 ELF + 元数据 -> .aua 自描述执行包; 不得 strip(保留 .symtab/.rela 供内核重定位)
# 产物直接进 run/<应用名>/<应用名>.aua，源码根不再留扁平副本。
define AURA_PACK_RULE
$(APP_RUN)/$(basename $(1))/$(1): $(basename $(1)).elf pack_aura.sh
	@mkdir -p $$(dir $$@)
	@echo "== 封包 .aua: $$@ =="
	$(PACK_AURA) $$< $$@ "$(meta_$(basename $(1)))"
endef
$(foreach a,$(AURAS_STD),$(eval $(call AURA_PACK_RULE,$(a))))

clean:
	rm -f *.o libc/*.o 终端模块/*.o ZDJR/*.o WJGLQ/*.o HHLLQ/*.o LLQYG/*.o RWGLQ/*.o SPBFQ/*.o SZ/*.o dt/*.o 服务/*.o dt/Aura图形渲染引擎/*.o $(ELFS) $(AURAS_STD) $(AURAS)
