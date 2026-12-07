/* ============================================================================
 * as/link_user.ld — AuraOS 用户态应用软件 链接脚本
 * ----------------------------------------------------------------------------
 * 应用软件(ELF)不链入内核, 由内核 ELF加载器 加载到恒等映射区(0x1A00000 起)
 * 运行。布局与内核一致(恒等映射), 但不含 multiboot 头 / mb2 暂存区 / 内核栈,
 * 且自带 16KB 用户栈(.bss.user_stack), 通过 _start 进入 C 的 main。
 *
 * 与内核 linker.ld 的关键区别:
 *   - 无 ENTRY(_start) 强制(由 ld -e _start 指定)
 *   - 无 KEEP(*(.multiboot2)) (应用不是内核)
 *   - 自带用户栈, 不占用内核栈
 *   - .bss 末尾留一页给 brk 堆(加载器 g_brk = PROG_HEAP_BASE)
 * ==========================================================================*/

OUTPUT_FORMAT(elf64-x86-64)
OUTPUT_ARCH(i386:x86-64)

SECTIONS
{
    /* 【2026-11-05 动态地址】链接基址只作为重定位基准（各包统一 0x1000）。
       实际运行地址由内核在装载时向地址空间分配器申请镜像窗，段地址 = p_vaddr + lbase，
       由 elf_relocate 逐条修正 .rela。因此:
         · 不再需要"每个包一个基址"来避免父子包互相覆盖 —— 窗由分配器保证不相交；
         · 包可以被搬到任意对齐窗（含 0 附近的链接结果），不再声明"住在哪"。 */
    . = BASE;

    _user_start = .;

    .text : ALIGN(0x1000)
    {
        KEEP(*(.text.start))
        *(.text)
        *(.text.*)
        *(.rodata)
        *(.rodata.*)
        *(.eh_frame)
        *(.eh_frame_hdr)
    }

    _text_end = .;

    .data : ALIGN(0x1000)
    {
        *(.data)
        *(.data.*)
        *(.ctors)
        *(.ctors.*)
        *(.dtors)
        *(.dtors.*)
    }

    _data_end = .;

    .bss : ALIGN(0x1000)
    {
        bss_start = .;
        _bss_start = .;
        __bss_start = .;
        *(.bss)
        *(.bss.*)
        *(COMMON)

        /* 用户态运行栈 (16KB) */
        . = ALIGN(16);
        . += 0x4000;
        _user_stack_top = .;

        /* 一页 brk 堆空间(加载器从 PROG_HEAP_BASE 起分配) */
        . = ALIGN(0x1000);
        . += 0x1000;

        . = ALIGN(0x1000);
        bss_end = .;
        _bss_end = .;
    }

    _user_end = .;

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
}
