# ============================================================================
/* 注释规则：二字词语，四字成语，五字短语，极简明了，只述所为，不作解释。 */
# AuraOS启动引导代码 (x86_64)
# 参考: 通用内核启动流程 + GRUB multiboot2规范
# 功能: CPU模式切换、页表设置、GDT设置、跳转到C代码
# 帧缓冲模式: 通过multiboot2请求1024x768x32图形帧缓冲
# 适配Aura调度器
# ============================================================================

# 多引导2头 (Multiboot2 Header)
# 让GRUB能够识别并加载这个内核
.section .multiboot2
.align 8

multiboot2_header:
    .long 0xe85250d6                    # 魔数 (Multiboot2)
    .long 0                             # 架构 (0=i386)
    .long multiboot2_header_end - multiboot2_header  # 头长度
    .long -(0xe85250d6 + 0 + (multiboot2_header_end - multiboot2_header))  # 校验和

    # 信息请求标签 (请求Limine提供的信息)
    #   注意: Limine 12.5.2 在 UEFI 模式下不支持 mmap (tag 5), 它用
    #   EFI memory map (tag 17) 替代, 所以这里不请求 tag 5。
    #   mbi_tag_types 数组由 size 字段定义长度, 无需额外 0 结束标记
    #   (错误地加 0 结束标记会被 Limine 当作 tag 0 请求并拒绝)
    .align 8
    .short 1                            # 类型: 信息请求
    .short 0                            # 标志
    .long 24                            # 大小 (8字节头 + 4×4字节请求)
    .long 4                             # 基本信息
    .long 6                             # BIOS启动设备
    .long 8                             # 帧缓冲信息
    .long 9                             # ELF段

    # 帧缓冲标签 - 不指定分辨率（宽度/高度=0 表示由 GRUB 选默认模式，
    # 兼容 UEFI GOP——UEFI 下 GRUB 无法提供固定的 1024x768x32，
    # 指定固定模式会触发 "no suitable video mode found"）
    .align 8
    .short 5                            # 类型: 帧缓冲
    .short 0                            # 标志
    .long 20                            # 大小
    .long 0                             # 首选宽度 (0=由GRUB决定)
    .long 0                             # 首选高度 (0=由GRUB决定)
    .long 32                            # 首选深度

    # 结束标签
    .align 8
    .short 0                            # 类型: 结束
    .short 0                            # 标志
    .long 8                             # 大小

multiboot2_header_end:

# ============================================================================
# 启动代码 (32位保护模式)
# ============================================================================
.section .text.boot, "ax"
.code32

.global _start
_start:
    # GRUB/multiboot2加载我们到这里
    # 此时处于32位保护模式，分页未开启
    # EAX = 0x36d76289 (multiboot2魔数)
    # EBX = multiboot2信息结构指针

    # 保存multiboot2信息
    movl %eax, %edi                     # 保存魔数
    movl %ebx, %esi                     # 保存信息指针

    # 设置临时栈 (在.bss段)
    movl $stack_top, %esp
    # K131f: 高半区 .bss 的清零移到 long_mode_start(分页+高半区映射就绪后)。
    # 此处 32 位模式下 __bss_start 是高半区地址, movl 会截断低32位 → 不能在此清零。

    # 保存multiboot2信息到全局变量
    # Multiboot2规范: bootloader把信息指针放在EBX中
    movl %ebx, mb2_info_ptr       # 低32位 (EBX = multiboot2 info pointer)
    movl $0, mb2_info_ptr + 4     # 高32位 (在32位模式下EBX只有32位)

    # 检查是否支持64位长模式
    movl $0x80000000, %eax
    cpuid
    cmpl $0x80000001, %eax
    jb no_long_mode                     # 不支持长模式

    movl $0x80000001, %eax
    cpuid
    testl $(1 << 29), %edx              # 检查LM位
    jz no_long_mode

    # 设置页表 (用于长模式)
    call setup_page_tables

    # 启用PAE (物理地址扩展)
    movl %cr4, %eax
    orl $(1 << 5), %eax                 # PAE位
    orl $((1 << 9) | (1 << 10)), %eax   # K16: OSFXSR+OSXMMEXCPT —— 启用 SSE。
                                        # x86-64 ABI 要求; 否则 gcc 生成的 pxor/movaps
                                        # (如 memset 大结构) 执行即 #UD.
    movl %eax, %cr4

    # 设置CR3 (页表基址)
    movl $pml4_table, %eax
    movl %eax, %cr3

    # 启用长模式 (EFER MSR)
    movl $0xC0000080, %ecx              # EFER MSR
    rdmsr
    orl $(1 << 8), %eax                 # LME位 (长模式使能)
    wrmsr

    # 启用分页
    movl %cr0, %eax
    orl $(1 << 31), %eax                # PG位
    movl %eax, %cr0

    # 加载GDT (64位)
    lgdt gdt64_descriptor

    # 跳转到64位代码
    ljmp $0x08, $long_mode_start

no_long_mode:
    # 不支持64位，显示错误信息并停机
    # 使用帧缓冲地址（如果已设置），否则直接停机
    cli
    hlt

# 设置页表 (4级页表)
setup_page_tables:
    # 清空页表
    movl $pml4_table, %edi
    movl $4096 * 6 / 4, %ecx            # PML4 + PDP + 4个PD (按DWORD计数)
    xorl %eax, %eax
    rep stosl

    # 设置PML4[0] -> PDPT
    movl $pdpt_table, %eax
    orl $0x03, %eax                     # 存在 + 可写
    movl %eax, pml4_table

    # K8 修复：PDPT[0..3] 全部指向 PDT0..3（映射 0-4GB）。
    # 原实现只设置 PDPT[0]/PDPT[1] → 虚拟 2-4GB 未映射：
    #   帧缓冲(0xfd000000)/APIC(0xfee00000) 等 PCI MMIO 高位访问必然 #PF；
    #   且 PDT0/PDT1 各填 1024 条(2GB) 但一个 PDPT 条目只映射 1GB，
    #   虚拟 1-2GB 被错位映射到物理 2-3GB。
    movl $pd_table0, %eax
    orl $0x03, %eax
    movl %eax, pdpt_table
    movl $pd_table1, %eax
    orl $0x03, %eax
    movl %eax, pdpt_table + 8
    movl $pd_table2, %eax
    orl $0x03, %eax
    movl %eax, pdpt_table + 16
    movl $pd_table3, %eax
    orl $0x03, %eax
    movl %eax, pdpt_table + 24

    # 设置PDT0[0..511] -> 2MB页 (0-1GB) 恒等映射
    movl $0x00000083, %eax              # 起始: 地址0 + PS/RW/P标志
    movl $512, %ecx                     # 512个2MB页 = 1GB
    movl $pd_table0, %edi
.set_pd0:
    movl %eax, (%edi)                   # 写PDE低32位
    movl $0, 4(%edi)                    # 写PDE高32位 = 0 (地址<4GB)
    addl $8, %edi
    addl $0x00200000, %eax              # 下一个2MB页
    decl %ecx
    jnz .set_pd0

    # 设置PDT1[0..511] -> 2MB页 (1-2GB) 恒等映射
    movl $0x40000083, %eax              # 起始: 1GB
    movl $512, %ecx
    movl $pd_table1, %edi
.set_pd1:
    movl %eax, (%edi)
    movl $0, 4(%edi)
    addl $8, %edi
    addl $0x00200000, %eax
    decl %ecx
    jnz .set_pd1

    # 设置PDT2[0..511] -> 2MB页 (2-3GB) 恒等映射
    movl $0x80000083, %eax              # 起始: 2GB
    movl $512, %ecx
    movl $pd_table2, %edi
.set_pd2:
    movl %eax, (%edi)
    movl $0, 4(%edi)
    addl $8, %edi
    addl $0x00200000, %eax
    decl %ecx
    jnz .set_pd2

    # 设置PDT3[0..511] -> 2MB页 (3-4GB) 恒等映射
    movl $0xC0000083, %eax              # 起始: 3GB
    movl $512, %ecx
    movl $pd_table3, %edi
.set_pd3:
    movl %eax, (%edi)
    movl $0, 4(%edi)
    addl $8, %edi
    addl $0x00200000, %eax
    decl %ecx
    jnz .set_pd3

    # K131f 阶段2: 高半区映射 —— PML4[511] 覆盖 0xffffffff80000000+(-2GB 偏移)
    # 物理 0-2GB 映射到 0xffffffff80000000, 供"高半区内核"跳转后访问物理内存。
    movl $pdpt_high, %eax
    orl $0x03, %eax
    movl %eax, pml4_table + 511*8

    movl $pd_high0, %eax
    orl $0x03, %eax
    movl %eax, pdpt_high + 510*8
    movl $pd_high1, %eax
    orl $0x03, %eax
    movl %eax, pdpt_high + 511*8

    # pd_high0: 物理 0-1GB -> 高半区 0xffffffff80000000-0xffffffffbfffffff
    movl $0x00000083, %eax
    movl $512, %ecx
    movl $pd_high0, %edi
.set_pd_high0:
    movl %eax, (%edi)
    movl $0, 4(%edi)
    addl $8, %edi
    addl $0x00200000, %eax
    decl %ecx
    jnz .set_pd_high0

    # pd_high1: 物理 1-2GB -> 高半区 0xffffffffc0000000-0xffffffffffffffff
    movl $0x40000083, %eax
    movl $512, %ecx
    movl $pd_high1, %edi
.set_pd_high1:
    movl %eax, (%edi)
    movl $0, 4(%edi)
    addl $8, %edi
    addl $0x00200000, %eax
    decl %ecx
    jnz .set_pd_high1

    ret

# ============================================================================
# 64位长模式代码
# ============================================================================
.code64

long_mode_start:
    # 加载数据段选择子
    movw $0x10, %ax
    movw %ax, %ds
    movw %ax, %es
    movw %ax, %fs
    movw %ax, %gs
    movw %ax, %ss

    # 初始化 COM1 串口 (0x3F8)
    movb $0x00, %al
    movw $0x3F9, %dx
    outb %al, %dx          # IER = 0 (禁用中断)
    movb $0x80, %al
    movw $0x3FB, %dx
    outb %al, %dx          # LCR = 0x80 (DLAB)
    movb $0x01, %al
    movw $0x3F8, %dx
    outb %al, %dx          # DLL = 1 (115200 baud)
    movb $0x00, %al
    movw $0x3F9, %dx
    outb %al, %dx          # DLM = 0
    movb $0x03, %al
    movw $0x3FB, %dx
    outb %al, %dx          # LCR = 0x03 (8N1)
    movb $0xC7, %al
    movw $0x3FA, %dx
    outb %al, %dx          # FCR = 0xC7
    movb $0x0B, %al
    movw $0x3FC, %dx
    outb %al, %dx          # MCR = 0x0B

    # 串口调试: 发送 '6' 表示成功进入64位模式
    movb $'6', %al
    movw $0x3F8, %dx
    outb %al, %dx

    # 设置64位栈
    movq $stack_top64, %rsp

    # 保存multiboot2信息到64位寄存器
    movq mb2_info_ptr, %rsi

    # 调试: 输出mb2_info_ptr的值 (4位十六进制)
    # 先输出低16位的高4位
    movq mb2_info_ptr, %rax
    shrl $12, %eax
    andl $0xF, %eax
    cmpb $10, %al
    jl .hex1_low
    addb $'A'-10, %al
    jmp .hex1_done
.hex1_low:
    addb $'0', %al
.hex1_done:
    movw $0x3F8, %dx
    outb %al, %dx

    # 输出低16位的低4位
    movq mb2_info_ptr, %rax
    andl $0xF, %eax
    cmpb $10, %al
    jl .hex2_low
    addb $'A'-10, %al
    jmp .hex2_done
.hex2_low:
    addb $'0', %al
.hex2_done:
    movw $0x3F8, %dx
    outb %al, %dx

    # K131f: 清零高半区 .bss(分页+高半区映射已就绪, 64位地址正确)
    movb $'A', %al
    movw $0x3F8, %dx
    outb %al, %dx
    movq $__bss_start, %rdi
    movq $__bss_end, %rcx
    subq %rdi, %rcx
    xorq %rax, %rax
    rep stosb
    movb $'B', %al
    movw $0x3F8, %dx
    outb %al, %dx

    # 调用内核主函数(高半区: 跨 2GB, RIP相对 call 不够, 用绝对地址)
    movb $'C', %al
    movw $0x3F8, %dx
    outb %al, %dx
    # K131f 验证: 读高半区 .data 0xffffffff810870e0(volatile_dbg_putchar), 低字节=0xa1(dbg_putchar)则 'D'
    movq $0xffffffff810870e0, %rax
    movzbq (%rax), %rax
    cmpq $0xa1, %rax
    je 1f
    movb $'L', %al
    jmp 2f
1:  movb $'D', %al
2:  movw $0x3F8, %dx
    outb %al, %dx
    movabs $kernel_main, %rax
    call *%rax

    # 如果kernel_main返回，停机
    cli
.halt:
    hlt
    jmp .halt

# ============================================================================
# 数据段
# ============================================================================

.section .data.boot, "aw"

# Multiboot2信息指针 (全局符号，供C代码引用)
.global mb2_info_ptr
mb2_info_ptr:
    .quad 0

# 64位GDT
gdt64:
    .quad 0                             # 空描述符
    # 代码段 (64位)
    .word 0xFFFF                        # 限制 (低16位)
    .word 0                             # 基址 (低16位)
    .byte 0                             # 基址 (中8位)
    .byte 0b10011010                    # 访问字节 (代码段、可执行、可读)
    .byte 0b10101111                    # 标志 + 限制 (高4位)
    .byte 0                             # 基址 (高8位)
    # 数据段
    .word 0xFFFF
    .word 0
    .byte 0
    .byte 0b10010010                    # 访问字节 (数据段、可写)
    .byte 0b10101111
    .byte 0
gdt64_end:

gdt64_descriptor:
    .word gdt64_end - gdt64 - 1         # 限制
    .quad gdt64                         # 基址

# ============================================================================
# BSS段 (未初始化数据)
# ============================================================================
.section .bss.boot, "aw"
.align 4096

# 页表 (4KB对齐)
pml4_table:
    .skip 4096
pdpt_table:
    .skip 4096
pd_table0:
    .skip 4096
pd_table1:
    .skip 4096
pd_table2:
    .skip 4096
pd_table3:
    .skip 4096
# K131f 阶段2: 高半区映射页表(物理 0-2GB -> 0xffffffff80000000+, 供高半区内核跳转后用)
pdpt_high:
    .skip 4096
pd_high0:
    .skip 4096
pd_high1:
    .skip 4096

# 32位临时栈 (16KB)
.align 16
stack_bottom:
    .skip 16384
stack_top:

# 64位栈 (128KB——K40: 原 16KB 在 deb 安装链 inflate_stream(2.5KB)+printf 深调用下栈溢出，
# 返回地址被覆盖 → ret 垃圾 → #GP 递归刷屏；扩至 128KB 富余)
.align 16
stack_bottom64:
    .skip 131072
stack_top64:

# BSS段标记 (用于清空)
bss_start:
    .quad 0
bss_end:
    .quad 0

# ============================================================================
# AP 核启动 trampoline —— 由 BSP 复制到 0x8000 执行（位置无关，K2 多核启动）
# 路径: 实模式 → 保护模式(临时GDT) → 长模式(共享BSP页表/GDT) → ap_entry()
# 注意: 所有跨段跳转与数据引用必须用"运行时地址"(0x8000+偏移)或绝对地址，
#       绝不能用链接地址(RIP相对)——本代码运行在 0x8000 而非链接地址。
# ============================================================================

# ============================================================================
# AP 核启动 trampoline —— BSP 复制到 0x10000 执行（位置无关，K2 多核启动）
# 为何 0x10000 而非 0x8000: SeaBIOS 在 INIT 复位后会把自己的 AP 跳板写回
#   0x8000（QEMU 实测），必须避开。
# 16 位实模式寻址 0x10000: 用段基址 0x1000（0x1000<<4 = 0x10000）+ 段内偏移。
# 注意: 所有跨段跳转/数据引用用"运行时地址"(0x10000+偏移)或绝对地址，
#       绝不能用链接地址(RIP相对)——本代码运行在 0x10000 而非链接地址。
# ============================================================================
# K3: AP 每核栈尺寸宏（必须在 trampoline 代码前定义，供 shl/addq 使用）
#ifndef AP_STACK_SIZE
#define AP_STACK_SIZE 8192
#endif
#ifndef AP_MAX_CPUS
#define AP_MAX_CPUS 1024
#endif
.set AP_STACK_SHIFT, 13               # log2(8192)

.section .text.ap, "ax"
.global ap_trampoline_start
.global ap_trampoline_end
ap_trampoline_start:
    .code16
    cli
    movw $0x1000, %ax                  # 段基址 0x1000 -> 物理 0x10000
    movw %ax, %ds
    movw %ax, %es
    xorw %bx, %bx                      # 段内偏移 0
    lgdtl ap_gdt_desc - ap_trampoline_start(%bx)   # ds:bx+off = 0x10000+off
    movl %cr0, %eax
    orl $1, %eax                       # PE 位
    movl %eax, %cr0
    # 16位模式下 far jmp 的 imm16 放不下 0x10000+off，改用 32 位 far return:
    # 栈低->高 = [CS=0x08][EIP=0x10000+off]，lretl 弹 EIP 再弹 CS
    movl $(0x10000 + (ap_pm32 - ap_trampoline_start)), %eax
    pushl $0x08
    pushl %eax
    lretl

    .code32
ap_pm32:
    movw $0x10, %ax
    movw %ax, %ds
    movw %ax, %es
    movw %ax, %ss
    movw %ax, %fs
    movw %ax, %gs
    movl $pml4_table, %eax             # 共享 BSP 页表(0-4GB恒等映射)
    movl %eax, %cr3
    movl %cr4, %eax
    orl $(1 << 5), %eax                # PAE
    orl $((1 << 9) | (1 << 10)), %eax  # K16: OSFXSR+OSXMMEXCPT (SSE, 同 BSP)
    movl %eax, %cr4
    movl $0xC0000080, %ecx             # EFER
    rdmsr
    orl $(1 << 8), %eax                # LME
    wrmsr
    movl %cr0, %eax
    orl $(1 << 31), %eax               # PG
    movl %eax, %cr0
    # K13: ljmp 目标段 0x08→0x18 —— 0x18 是 ap_gdt 新增的 64 位代码段。
    #       原 0x08 是 code32, far jump 后 CS 仍 32 位(兼容模式), 执行
    #       ap_lm64 的 64 位指令(movabs/cpuid/leaq)必 #UD.
    ljmp $0x18, $(0x10000 + (ap_lm64 - ap_trampoline_start))

    .code64
ap_lm64:
    movabs $gdt64_descriptor, %rax     # 绝对寻址加载内核64位GDT
    lgdt (%rax)
    # K13c: 必须先设有效栈！ap_pm32 只设了 SS 未设 ESP(实模式遗留=0),
    #       此时 RSP=0, 任何 push 写 RSP-8 → CR2=-8 → #PF.
    #       把 cpuid+设栈提前到重载 CS 之前(cpuid 无副作用, 顺序等价).
    movl $1, %eax                      # 读 APIC ID
    cpuid
    shrl $24, %ebx                     # ebx = APIC ID (QEMU: 0..n-1)
    movl %ebx, %ecx
    shll $AP_STACK_SHIFT, %ecx         # * AP_STACK_SIZE（K3: 8KB=2^13）
    movabs $ap_stacks, %rax
    leaq (%rax, %rcx), %rsp            # rsp = ap_stacks + id*AP_STACK_SIZE
    addq $AP_STACK_SIZE, %rsp          # 栈顶（栈向下增长）
    # K13: 重载 CS=0x08(内核 GDT code64) —— 当前 CS=0x18 是 ap_gdt 的选择子,
    #       换到内核 GDT 后 0x18 越界(内核 GDT 只有 0x08/0x10), 中断返回 iret
    #       会用无效 CS → #GP. 用 lretq 重载(标准指令, 比手编 far jump 可靠):
    #       栈低->高 = [RIP=0x10000+off][CS=0x08], lretq 弹 RIP 再弹 CS.
    #       K13b: 不能用手编 far jump (EA)——64 位模式 EA 在 QEMU 实测 #UD
    #             (GNU objdump 也标 (bad)), 改用 lretq.
    movabs $0x10000 + (ap_lm64_cs_ok - ap_trampoline_start), %rax
    pushq $0x08
    pushq %rax
    lretq
ap_lm64_cs_ok:
    movabs $idt_pointer, %rax          # K2: AP 加载 BSP 的 IDT（本地APIC定时器中断必需）
    lidt (%rax)
    movw $0x10, %ax
    movw %ax, %ds
    movw %ax, %es
    movw %ax, %fs
    movw %ax, %gs
    movw %ax, %ss
    movabs $ap_entry, %rax             # 绝对间接调用 C 入口（位置无关）
    call *%rax
1:  hlt
    jmp 1b

.align 8
ap_gdt:
    .quad 0x0000000000000000           # NULL (0x00)
    .quad 0x00cf9a000000ffff           # code32 (0x08) —— 实模式→32位切换用
    .quad 0x00cf92000000ffff           # data32 (0x10)
    .quad 0x00af9a000000ffff           # code64 (0x18) —— K13: 新增 64 位代码段!
                                        # 原 ap_gdt 只有 code32/data32, 缺 64 位段
                                        # → ljmp $0x08 后 AP 停留在兼容模式执行
                                        # ap_lm64 的 64 位指令 → #UD (ap_entry
                                        # endbr64 + CS32, K7 遗留"AP 偶发异常"
                                        # 的真正根因)
ap_gdt_desc:
    .word ap_gdt_desc - ap_gdt - 1
    .long 0x10000 + (ap_gdt - ap_trampoline_start)   # 运行时基址
ap_trampoline_end:

# AP 每核栈（K3: 宏化，8KB x 1024 核 = 8MB bss；真机按需调）
.section .bss.boot, "aw"
.align 16
.global ap_stacks
ap_stacks:
    .skip AP_MAX_CPUS * AP_STACK_SIZE

/* ============================================================================
 * 【IST 独立栈 2026-10-02】给 #DF（双重故障）配专用栈。
 *
 * 第一性原理：IST 机制存在的唯一理由是「当前栈已不可信」——#DF 的定义就是
 *   "处理前一个异常时又发生异常"，其最常见成因正是栈溢出/栈损坏。此时若仍用
 *   原栈压入异常帧，等于在已被破坏的内存上继续写 ⇒ 三重故障、CPU 复位、现场全丢。
 *   故 IST 栈必须在【地址上与原栈无关】且【静态预留、绝不参与分配】。
 *
 * 为什么放在 .bss.boot（低半区 1-16MB）而不是内核 .bss：
 *   内核 .bss 紧邻 __mb2_stage 起点（物理 23.83MB），而后者是应用基址区间
 *   [24MB,56MB) 的依托 —— 内核 .bss 每增长 1 字节都会把 __mb2_stage 与应用
 *   基址一起上推，余量仅 7.17MB（见 linker.ld 与 不变式.md 的 X2）。
 *   BOOT 区 15MB 只用掉约 1MB（含 8MB ap_stacks），余量充足且【不影响
 *   _kernel_end】，因此把 IST 栈放这里既安全又不挤压应用区间。
 *
 * 方向很重要：栈【向下】增长，故 TSS.ist1 必须填【最高地址】。
 *   低地址端 = ist1_stack_base；高地址端 = ist1_stack_top = base + 16KB。
 * ==========================================================================*/
.section .bss.boot, "aw"
.align 16
.global ist1_stack_base
ist1_stack_base:
    .skip 16384                     /* #DF 处理器极简(打印+停机), 16KB 足够 */
.global ist1_stack_top
ist1_stack_top:                     /* = base + 16384，即 TSS.ist1 应填的值 */

/* ============================================================================
 * .note.GNU-stack
 * ---------------------------------------------------------------------------
 * 声明本目标不需要可执行栈（NX 友好）。
 * 缺失时 ld 会报: "missing .note.GNU-stack section implies executable stack"
 * 并在部分工具链上直接把 .text 标为可执行 —— 内核/引导代码从不需要栈可执行，
 * 显式声明可消除该警告并让 NX 策略真正生效。
 * ==========================================================================*/
.section .note.GNU-stack, "", @progbits

