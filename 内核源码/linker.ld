/* ============================================================================
 * AuraOS链接脚本
 * K131f 阶段2(高半区内核): 启动代码/数据/页表/栈留在低半区(物理=虚拟),
 *   内核主体(.text/.data/.bss)链接到高半区 0xffffffff81000000(-2GB 偏移),
 *   用 AT() 把物理加载地址标回低半区 16MB+(与 boot 段物理连续)。
 * ============================================================================
 */

OUTPUT_FORMAT(elf64-x86-64)
OUTPUT_ARCH(i386:x86-64)

ENTRY(_start)

MEMORY
{
    /* 启动代码/数据/页表/栈: 低半区(物理=虚拟), 1MB-16MB */
    BOOT   (rwx) : ORIGIN = 0x100000,            LENGTH = 0xF00000
    /* 内核主体: 高半区虚拟地址(-2GB 偏移), 物理 16MB+。
       【2026-10-24 扩到 76MB(物理 16~92MB)】桌面引擎(Aura渲染引擎.aua, BASE=35MB)
       的静态 RW 段约 42.3MB, 镜像延伸到 ~77.5MB —— 超出旧 63MB region 的物理上界
       79MB 之上的暂存区不存在。暂存区扩到 64MB 后 _kernel_end≈87.8MB, 引擎镜像
       全程躺在"预留但已死亡"的暂存区内(分配器永不发放), 故 region 必须同步扩到
       能容纳 _kernel_end, 否则 ld 报 "region KERNEL overflowed"。 */
    KERNEL (rwx) : ORIGIN = 0xffffffff81000000,  LENGTH = 0x4C00000
}

SECTIONS
{
    /* =========================================================================
     * 启动段: 低半区(物理=虚拟)
     * ========================================================================= */
    . = 0x100000;

    .text.boot : ALIGN(4K)
    {
        KEEP(*(.multiboot2))
        *(.text.boot)
        *(.text.ap)
    } > BOOT

    .data.boot : ALIGN(4K)
    {
        *(.data.boot)
    } > BOOT

    .bss.boot (NOLOAD) : ALIGN(4K)
    {
        *(.bss.boot)
    } > BOOT

    /* =========================================================================
     * 内核段: 高半区虚拟地址(-2GB 偏移), 物理 = VMA - 0xffffffff80000000
     * ========================================================================= */
    . = 0xffffffff81000000;

    _kernel_start = .;

    .text : AT(0x1000000) ALIGN(4K)
    {
        KEEP(*(.text.start))
        *(.text.interrupt)
        *(.text.irq)
        *(.text)
        *(.text.*)
        *(.rodata)
        *(.rodata.*)
        *(.eh_frame)
        *(.eh_frame_hdr)
    } > KERNEL

    _text_end = .;

    /* K131f: .data 物理加载 = 虚拟地址低31位, 直接匹配高半区线性映射
       (virt = phys + 0xffffffff80000000 ⇒ phys = virt & 0x7fffffff)。
       用 ADDR(.data)&0x7fffffff 而非 SIZEOF(.text) 累加, 避免 .text 段
       未对齐导致的物理/虚拟错位(.data 加载地址差 0x6b4)。 */
    .data : AT(ADDR(.data) & 0x7fffffff) ALIGN(4K)
    {
        *(.data)
        *(.data.*)

        __ctors_start = .;
        *(.ctors)
        *(.ctors.*)
        __ctors_end = .;

        __dtors_start = .;
        *(.dtors)
        *(.dtors.*)
        __dtors_end = .;

        *(.percpu)
        *(.percpu.*)
    } > KERNEL

    _data_end = .;

    /* K131f: .bss 是 NOLOAD 段, 不占文件空间, AT 无意义(去掉)。 */
    .bss (NOLOAD) : ALIGN(4K)
    {
        bss_start = .;
        _bss_start = .;
        __bss_start = .;

        *(.bss)
        *(.bss.*)
        *(COMMON)

        . = ALIGN(4K);
        *(.bss.page_tables)

        . = ALIGN(4K);
        *(.bss.stack)

        . = ALIGN(4K);
        bss_end = .;
        _bss_end = .;
        __bss_end = .;

        . = ALIGN(4K);
        __mb2_stage = .;
        /* 【2026-10-24 32MB→64MB】原 32MB 只把 _kernel_end 抬到 55.83MB, 而桌面
           引擎(BASE=35MB)镜像延伸到 ~77.5MB, 超出部分会落进分配器可发放的 RAM,
           kmalloc/mmap 物理页一发进来就覆盖引擎代码。暂存区是 boot 结束后
           "已排空的死区", 加长它 = 免费扩大应用可用区, 分配器预留自动跟随
           _kernel_end 延伸, 无需任何分配器改动。 */
        /* 【2026-11-13 暂存区维持 64MB】
           实测把它缩到 32MB 会让应用镜像区与实际可用窗口错位, 512MB 下终端起屏后
           整屏错色(下半屏纯绿) —— 说明"改小一个数字"不等于缩小占用: 暂存区同时被
           multiboot2 模块深拷贝区(g_stage_cursor) 与应用镜像区(__mb2_stage..
           __mb2_stage_end) 共用, 且 pt_app_arena_* 与加载器的物理上界都按它推算。
           要真正瘦身必须按"对齐 Linux"重构(模块直接从引导器地址取/进堆、应用镜像
           走页分配器), 见待办方案; 在那之前保留原值以免破坏可用性。 */
        . += 0x4000000;   /* 64MB 暂存区 */
        __mb2_stage_end = .;
    } > KERNEL

    _kernel_end = .;
    __kernel_end = .;

    /DISCARD/ :
    {
        *(.comment)
        *(.comment.*)
        *(.debug_*)
        *(.zdebug_*)
        *(.note)
        *(.note.*)
        *(.gnu.*)
    }

    _kernel_size = _kernel_end - _kernel_start;
    _text_size = _text_end - _kernel_start;
    _data_size = _data_end - _text_end;
    _bss_size = _bss_end - _bss_start;
}
