// ============================================================================
/* 注释规则：二字词语，四字成语，五字短语，极简明了，只述所为，不作解释。 */
// AuraOS CPU初始化模块
// 功能: GDT/TSS/MSR/特征启用
// 适配Aura调度引擎
// ============================================================================

#include <stdint.h>
#include <stddef.h>
#include <string.h>
#include "Aura内核唯一总契约头.h"

// GDT条目结构
struct gdt_entry {
    uint16_t limit_low;
    uint16_t base_low;
    uint8_t base_middle;
    uint8_t access;
    uint8_t granularity;
    uint8_t base_high;
} __attribute__((packed));

/* ============================================================================
 * x86-64 TSS（任务状态段）—— 必须逐字节匹配 Intel SDM 的 64 位布局。
 *
 * 【布局修正】原结构体首个成员写的是 `uint32_t reserved0;` 后接
 *   `uint64_t rsp0;` —— 看起来对，但 C 的 uint64_t 成员会对齐到 8 字节，
 *   于是 rsp0 落在偏移 8 而不是规范的偏移 4，其后每个字段都顺移 4 字节：
 *     规范: rsp0@4  rsp1@12 rsp2@20  reserved1@28  ist1@36 ... ist7@84
 *                                 ->  iomap_base@94
 *     原码: rsp0@8  rsp1@16 rsp2@24  reserved1@32  ist1@40 ... ist7@88
 *                                 ->  iomap_base@102   ← 整体错位 4 字节
 *   后果：① 硬件读到的 rsp0/IST 全不是我们写的值；② 描述符 limit 与实际
 *   布局不符。之所以此前没暴露，是因为 ltr 从未执行（见下方说明），
 *   TSS 形同不存在 —— 一旦要启用 IST，这个布局错误会立刻致命。
 *   修法：用显式偏移与 packed 结构精确表达规范，不再依赖编译器对齐。
 * ==========================================================================*/
struct tss {
    uint32_t reserved0;     /* offset 0  */
    uint64_t rsp0;          /* offset 4  */
    uint64_t rsp1;          /* offset 12 */
    uint64_t rsp2;          /* offset 20 */
    uint64_t reserved1;     /* offset 28 */
    uint64_t ist1;          /* offset 36 */
    uint64_t ist2;          /* offset 44 */
    uint64_t ist3;          /* offset 52 */
    uint64_t ist4;          /* offset 60 */
    uint64_t ist5;          /* offset 68 */
    uint64_t ist6;          /* offset 76 */
    uint64_t ist7;          /* offset 84 */
    uint64_t reserved2;     /* offset 92 */
    uint16_t reserved3;     /* offset 100*/
    uint16_t iomap_base;    /* offset 102*/
} __attribute__((packed));
/* 编译期自检：is1 偏移必须是 36、iomap_base 必须是 102（规范值）。
   若有人改结构体破坏布局，构建即失败 —— 让"布局正确"成为可执行检查。 */
_Static_assert(sizeof(struct tss) == 104, "x86-64 TSS 必须是 104 字节");
_Static_assert(__builtin_offsetof(struct tss, rsp0) == 4, "TSS.rsp0 必须在偏移 4");
_Static_assert(__builtin_offsetof(struct tss, ist1) == 36, "TSS.ist1 必须在偏移 36");
_Static_assert(__builtin_offsetof(struct tss, iomap_base) == 102, "TSS.iomap_base 必须在偏移 102");

// GDT指针
struct gdt_ptr {
    uint16_t limit;
    uint64_t base;
} __attribute__((packed));

/* ============================================================================
 * 每核一个 TSS
 *
 * 为什么必须每核一份：TSS.rsp0 是"从 CPL3 进入 CPL0"时硬件自动装载的栈指针。
 *   若 AP 核与 BSP 共用同一个 rsp0，两个核同时接 ring3 中断就会往同一个栈上
 *   压 iretq 帧 ⇒ 栈互相覆盖、返回地址变垃圾 ⇒ 三崩。
 *   这是 AP 核开中断之前绕不过去的前提。
 *
 * GDT 布局：0..4 固定段选择子，5..6 = BSP TSS(0x28)，其后每 2 项一个 AP TSS：
 *   第 i 个 AP TSS 在 gdt[7+2i .. 8+2i]，选择子 = 0x38 + i*16。
 *   同一个描述符不能被 ltr 两次（busy 位），所以每核必须各用一项。
 * ==========================================================================*/
#define MAX_CPU_TSS 8
static struct gdt_entry gdt[5 + 2 * (1 + MAX_CPU_TSS)];
static struct tss tss;                    /* BSP（TR = 0x28） */
static struct tss tss_ap[MAX_CPU_TSS];    /* AP（TR = 0x38 + i*16） */
static struct gdt_ptr gdt_pointer;

/* AP 从 ring3 进中断时的独立栈。不能复用运行栈：中断帧会覆盖正在执行的任务栈。 */
#define AP_IRQ_STACK_SIZE 8192
static uint8_t ap_irq_stack[MAX_CPU_TSS][AP_IRQ_STACK_SIZE] __attribute__((aligned(16)));

/* ============================================================================
 * 【#PF 独立栈（IST2）】* 原实现 #PF 走 ist=0，即"用当前栈压异常帧"。而最常见的内核 #PF 恰恰来自
 * 栈本身出问题（深递归/栈溢出/栈指针被写坏）：这时再往坏栈上压帧，
 * 会立刻触发第二次 #PF ⇒ #DF，现场只剩"[DF-PANIC]"，永远看不到真正的 CR2。
 * 给 #PF 一段永远可用的独立栈，故障现场才留得住（#DF 早就用了 IST1）。
 * ==========================================================================*/
#define PF_IST_STACK_SIZE 16384
static uint8_t g_pf_ist_bsp[PF_IST_STACK_SIZE] __attribute__((aligned(16)));
static uint8_t g_pf_ist_ap[MAX_CPU_TSS][PF_IST_STACK_SIZE / 2] __attribute__((aligned(16)));

/* 供 tss_init/tss_ap_init 填 TSS.ist2（栈向下增长，填栈顶） */
static uint64_t pf_ist_top_bsp(void) {
    return (uint64_t)(uintptr_t)(g_pf_ist_bsp + PF_IST_STACK_SIZE);
}
static uint64_t pf_ist_top_ap(uint32_t cpu0) {
    if (cpu0 >= MAX_CPU_TSS) return 0;
    return (uint64_t)(uintptr_t)(g_pf_ist_ap[cpu0] + PF_IST_STACK_SIZE / 2);
}

// GDT访问标志
#define GDT_ACCESS_PRESENT     0x80
#define GDT_ACCESS_RING0       0x00
#define GDT_ACCESS_RING3       0x60
#define GDT_ACCESS_CODE        0x18
#define GDT_ACCESS_DATA        0x10
#define GDT_ACCESS_EXECUTABLE  0x08
#define GDT_ACCESS_RW          0x02

// GDT粒度标志
#define GDT_GRANULARITY_4K     0x80
#define GDT_GRANULARITY_32BIT  0x40
#define GDT_GRANULARITY_64BIT  0x20

// 设置GDT条目
void gdt_set_entry(int index, uint64_t base, uint32_t limit, uint8_t access, uint8_t granularity) {
    gdt[index].base_low = base & 0xFFFF;
    gdt[index].base_middle = (base >> 16) & 0xFF;
    gdt[index].base_high = (base >> 24) & 0xFF;
    gdt[index].limit_low = limit & 0xFFFF;
    gdt[index].granularity = ((limit >> 16) & 0x0F) | granularity;
    gdt[index].access = access;
}

// 设置TSS条目 (需要两个条目)
void gdt_set_tss_entry(int index, uint64_t base, uint32_t limit) {
    // 低32位
    gdt[index].base_low = base & 0xFFFF;
    gdt[index].base_middle = (base >> 16) & 0xFF;
    gdt[index].base_high = (base >> 24) & 0xFF;
    gdt[index].limit_low = limit & 0xFFFF;
    gdt[index].granularity = ((limit >> 16) & 0x0F) | 0x00;
    gdt[index].access = 0x89;  // 存在、ring0、TSS
    
    // 高32位 (64位TSS描述符第二quadword: base[32:63] 占字节[8..11],
    //   即第二个 gdt_entry 的 limit_low(16位) + base_low(16位) 共4字节;
    //   字节[12..15]保留必须为0。修复: 旧代码误把 base[32:63] 拆到
    //   base_low/base_middle/base_high 三个字段, 使 base[32:47] 落入保留位(=0),
    //   TSS 基址变成 0xFFFF000081088020(非规范) → ltr #GP)
    gdt[index + 1].limit_low = (base >> 32) & 0xFFFF;   // base[32:47]
    gdt[index + 1].base_low = (base >> 48) & 0xFFFF;    // base[48:63]
    gdt[index + 1].base_middle = 0;
    gdt[index + 1].access = 0;
    gdt[index + 1].granularity = 0;
    gdt[index + 1].base_high = 0;
}

// 加载GDT
extern void gdt_flush(uint64_t gdt_ptr, uint16_t code_sel, uint16_t data_sel);

// 加载TSS
extern void tss_flush(uint16_t tss_sel);

// GDT初始化
void gdt_init(void) {
    // 清空GDT
    for (int i = 0; i < 7; i++) {
        gdt_set_entry(i, 0, 0, 0, 0);
    }
    
    // 0: 空描述符
    gdt_set_entry(0, 0, 0, 0, 0);
    
    // 1: 内核代码段 (0x08)
    gdt_set_entry(1, 0, 0xFFFFFFFF, 
                  GDT_ACCESS_PRESENT | GDT_ACCESS_RING0 | GDT_ACCESS_CODE | 
                  GDT_ACCESS_EXECUTABLE | GDT_ACCESS_RW,
                  GDT_GRANULARITY_4K | GDT_GRANULARITY_64BIT);
    
    // 2: 内核数据段 (0x10)
    gdt_set_entry(2, 0, 0xFFFFFFFF,
                  GDT_ACCESS_PRESENT | GDT_ACCESS_RING0 | GDT_ACCESS_DATA | GDT_ACCESS_RW,
                  GDT_GRANULARITY_4K | GDT_GRANULARITY_64BIT);
    
    // 3: 用户代码段 (0x18)
    gdt_set_entry(3, 0, 0xFFFFFFFF,
                  GDT_ACCESS_PRESENT | GDT_ACCESS_RING3 | GDT_ACCESS_CODE | 
                  GDT_ACCESS_EXECUTABLE | GDT_ACCESS_RW,
                  GDT_GRANULARITY_4K | GDT_GRANULARITY_64BIT);
    
    // 4: 用户数据段 (0x20)
    gdt_set_entry(4, 0, 0xFFFFFFFF,
                  GDT_ACCESS_PRESENT | GDT_ACCESS_RING3 | GDT_ACCESS_DATA | GDT_ACCESS_RW,
                  GDT_GRANULARITY_4K | GDT_GRANULARITY_64BIT);
    
    // 5-6: BSP TSS (0x28)
    gdt_set_tss_entry(5, (uint64_t)&tss, sizeof(tss));
    // 7..: 每个 AP 一个 TSS 描述符（各占 2 项），选择子 0x38 + i*16
    for (int i = 0; i < MAX_CPU_TSS; i++) {
        gdt_set_tss_entry(7 + i * 2, (uint64_t)&tss_ap[i], sizeof(struct tss));
    }
    
    // 加载GDT
    gdt_pointer.limit = sizeof(gdt) - 1;
    gdt_pointer.base = (uint64_t)&gdt;
    
    // 使用内联汇编加载GDT
    __asm__ __volatile__ (
        "lgdt %0\n"
        "movb $'a', %%al\n"
        "movw $0x3F8, %%dx\n"
        "outb %%al, %%dx\n"
        "mov $0x10, %%ax\n"
        "mov %%ax, %%ds\n"
        "mov %%ax, %%es\n"
        "mov %%ax, %%fs\n"
        "mov %%ax, %%gs\n"
        "mov %%ax, %%ss\n"
        "pushq $0x08\n"
        "pushq $1f\n"
        "lretq\n"
        "1:\n"
        "movb $'b', %%al\n"
        "movw $0x3F8, %%dx\n"
        "outb %%al, %%dx\n"
        :
        : "m"(gdt_pointer)
        : "ax", "dx", "memory"
    );
    
    // 加载 TSS 不在这里做：由 tss_init() 填好 TSS 内容后调用 tss_load() 完成。
    // 真正的 ltr 在下方 tss_load() 里 —— 少了它，IDT 的 ist 字段填什么都不生效。
}

/* ============================================================================
 * 加载任务寄存器（TR）—— x86-64 上 IST 指针【只能经 TR → TSS 读取】，
 * 因此没有这一步，IDT 里的 ist 字段填什么都不生效。
 * 选择子 0x28 = GDT 索引 5（TSS 描述符占 gdt[5..6] 两个条目）。
 * 前提：gdt_init() 已把 TSS 描述符写入 GDT，且 TSS 结构布局符合规范
 *       （本文件顶部有 _Static_assert 保证）。
 * 失败即 #GP —— 故不要在这之前"静默忽略"任何布局错误。
 * ==========================================================================*/
void tss_load(uint16_t sel) {
    __asm__ __volatile__("ltr %0" : : "r"(sel) : "memory");
}

/* 设置 TSS.rsp0（ring3 → ring0 的入口栈）。
 * rsp0 是 CPU 在【从 CPL3 进入 CPL0】时自动加载的栈指针（中断/异常/int n）。
 * 它【不】用于 ring0→ring0 的中断（那种情况沿用当前 RSP 不换栈）——
 * 这正是此前"tss.rsp0 只写不读"的原因：系统一直跑在 ring0。
 * 一旦把应用放进 ring3，rsp0 立刻变成【致命前提】：若无效，应用的第一次
 * int 0x80 或第一个时钟中断就会让 CPU 在错误地址压栈 ⇒ 三重故障。 */
void tss_set_rsp0(uint64_t rsp0) {
    tss.rsp0 = rsp0;
}


/* TSS 初始化 —— 填充 TSS 并【真正加载】它。
 *
 * 【修复】原实现有两个致命遗漏：
 *   ① `tss_load()`（含 `ltr` 的那段汇编）在整个内核中【从未被调用】——
 *      gdt_init() 里那段自称"加载TSS"的汇编其实只往串口打了字符。
 *      没有 ltr 就没有有效的 TR 寄存器，而 x86-64 的 IST 指针【只能经 TR * 找到 TSS 才能读到】⇒ 即使 IDT 里填了 ist 号也完全无效。
 *   ② IST 字段从不设置。
 *
 * 现在：填 IST1（#DF 专用栈，定义在 启动引导.S 的 .bss.boot）+ 调用 tss_load。
 * 顺序要点：gdt_init() 必须先把 TSS 描述符装进 GDT（它已用 gdt[5..6] 表达
 * 64 位 TSS 描述符），tss_init() 再填 TSS 内容并 ltr —— 调用顺序
 * （内核入口.c: gdt_init(); tss_init();）与此一致，不可颠倒。 */
void tss_init(void) {
    // 清空TSS
    memset(&tss, 0, sizeof(tss));

    // 设置内核栈 (RSP0)
    // 说明: 本系统用户态运行在 ring0（无 CPL 变化），故 rsp0 实际不会被硬件读取；
    //   保留它是为将来若真上 ring3 时有一个已初始化的值（届时还需每核 TSS）。
    extern char stack_top64[];
    tss.rsp0 = (uint64_t)stack_top64;

    /* IST1 = #DF 专用栈顶（栈向下增长，故填栈顶地址）。
       该栈静态预留于 .bss.boot，不参与任何分配、不影响 _kernel_end。 */
    extern char ist1_stack_top[];
    tss.ist1 = (uint64_t)ist1_stack_top;

    /* IST2 = #PF 专用栈（见上方 R9 说明）：栈坏了也能把 CR2/RIP 打出来。 */
    tss.ist2 = pf_ist_top_bsp();

    // IO映射基址 (超出TSS长度表示无IO权限位图)
    tss.iomap_base = sizeof(tss);

    // 【真正加载 TSS】—— 这一步此前完全缺失
    tss_load(0x28);
}

/* ============================================================================
 * AP 核加载【内核正式 GDT】
 *
 * 现象：AP 进 ap_entry 后卡在 tss_ap_init 的 ltr 上（阶段标记停在 7），
 *   BSP 逐核点名全部 20ms 超时 —— 多核从未真正起来过的直接原因。
 *
 * 原因：AP 的 trampoline（启动引导.S 的 ap_lm64）为切长模式加载的是
 *   【它自己那份 3 项临时 GDT】（gdt64：NULL/code64/data64，限长 23）。
 *   该表里没有内核 GDT（本文件 gdt[]）里的 TSS 描述符，于是
 *   ltr $0x38（索引 7）越界 ⇒ #GP ⇒ AP 停在异常入口，永远到不了报到。
 *
 * 修复：AP 进 C 世界的第一步就切回内核正式 GDT（本函数），
 *   之后 tss_ap_init 的 ltr 才有有效描述符。两种表里 0x08/0x10 的语义
 *   一致（64 位代码/数据），故重载 CS/SS 后可原地继续执行。
 * ==========================================================================*/
void gdt_reload_kernel(void) {
    struct gdt_ptr p;
    p.limit = (uint16_t)(sizeof(gdt) - 1);
    p.base  = (uint64_t)(uintptr_t)&gdt;
    /* 只换 GDTR + 重载数据段寄存器，【不重载 CS】：
       跳板已用同一语义的 64 位代码段（0x08, DPL0）进入长模式，CS 的
       描述符缓存完全可继续使用；而 lretq 重载 CS 在 AP 早期上下文里
       依赖"返回地址/栈可写"，是这套路径上唯一不可控的一步（实测 AP
       停在重载后不再推进）。lt r 走的是 GDTR 查表，与 CS 缓存无关，
       所以换表即可满足 tss_ap_init 的前提。 */
    __asm__ __volatile__(
        "lgdt %0\n\t"
        "movw $0x10, %%ax\n\t"
        "movw %%ax, %%ds\n\t"
        "movw %%ax, %%es\n\t"
        "movw %%ax, %%ss\n\t"
        : : "m"(p) : "ax", "memory");
}

/* ============================================================================
 * AP 核 TSS 初始化
 *
 * cpu0 = 平台_当前核() - 1 （BSP 是 0，AP 从 1 起）。
 * 每核填自己的 TSS 并 ltr 自己的选择子 —— 一旦 AP 全程开中断，
 * ring3 任务在该核被时钟打断时，硬件才会切到【本核】的独立中断栈。
 * 失败(核号越界)时直接返回：调用方据此保持 IF=0，退回 run-to-completion。
 * 前提：调用方必须先 gdt_reload_kernel()，否则 GDTR 仍是跳板的 3 项临时表，
 *   ltr 的选择子越界 ⇒ #GP。
 * ==========================================================================*/
int tss_ap_init(uint32_t cpu0, uint64_t rsp0) {
    if (cpu0 >= MAX_CPU_TSS || rsp0 == 0) return -1;
    struct tss *t = &tss_ap[cpu0];
    memset(t, 0, sizeof(*t));
    t->rsp0 = rsp0;
    extern char ist1_stack_top[];
    t->ist1 = (uint64_t)ist1_stack_top;   /* #DF 仍走全局专用栈（异常即停机） */
    t->ist2 = pf_ist_top_ap(cpu0);        /* #PF 每核独立栈（R9） */
    t->iomap_base = sizeof(struct tss);
    tss_load((uint16_t)(0x38 + cpu0 * 16));
    return 0;
}

/* 第 cpu0 个 AP 的中断栈顶（栈向下增长，故填最高地址） */
uint64_t tss_ap_stack_top(uint32_t cpu0) {
    if (cpu0 >= MAX_CPU_TSS) return 0;
    return (uint64_t)(uintptr_t)&ap_irq_stack[cpu0][AP_IRQ_STACK_SIZE];
}

// 早期CPU初始化
void cpu_init_early(void) {
    uint64_t cr0, cr4;
    uint32_t eax, ebx, ecx, edx;
    
    // 读取CR0并设置必要标志
    __asm__ __volatile__ ("mov %%cr0, %0" : "=r"(cr0));
    cr0 |= (1 << 1);   // MP (Monitor Coprocessor)
    cr0 |= (1 << 5);   // NE (Numeric Error)
    cr0 |= (1 << 16);  // WP (Write Protect)
    cr0 &= ~(1u << 2); // 清除EM（禁止FPU仿真模式，使用硬件SSE）
    cr0 &= ~(1u << 3); // 清除TS（清除任务切换标记，避免SSE指令触发#NM）
    __asm__ __volatile__ ("mov %0, %%cr0" : : "r"(cr0));
    
    // 读取CR4并启用特性
    __asm__ __volatile__ ("mov %%cr4, %0" : "=r"(cr4));
    cr4 |= (1 << 9);   // OSFXSR (FXSAVE/FXRSTOR)
    cr4 |= (1 << 10);  // OSXMMEXCPT (SSE异常)
    __asm__ __volatile__ ("mov %0, %%cr4" : : "r"(cr4));
    
    // 检查并启用FXSAVE/FXRSTOR
    __asm__ __volatile__ ("cpuid" : "=d"(edx), "=c"(ecx) : "a"(1) : "rbx");
    if (edx & (1 << 24)) {
        // FXSR支持，已在CR4中启用
    }
    
    // 检查SSE支持
    if (edx & (1 << 25)) {
        // SSE支持
    }
    
    // 检查SSE2支持
    if (edx & (1 << 26)) {
        // SSE2支持
    }
    
    // 检查SSE3/SSSE3/SSE4支持
    if (ecx & (1 << 0)) {
        // SSE3支持
    }
    if (ecx & (1 << 9)) {
        // SSSE3支持
    }
    if (ecx & (1 << 19)) {
        // SSE4.1支持
    }
    if (ecx & (1 << 20)) {
        // SSE4.2支持
    }
}

// 后期CPU初始化
void cpu_init_late(void) {
    uint32_t eax, ebx, ecx, edx;
    
    // 检查RDTSCP支持
    __asm__ __volatile__ (
        "cpuid"
        : "=a"(eax), "=b"(ebx), "=c"(ecx), "=d"(edx)
        : "a"(0x80000001)
    );
    
    if (edx & (1 << 27)) {
        // RDTSCP支持，启用
    }

    /* NX 支持必须在启用前捕获：下面的 rdmsr 会覆盖 eax/edx。 */
    int has_nx = (edx >> 20) & 1;   // CPUID.80000001H:EDX[20] = NX
    
    // 设置CR4中的其他有用标志
    uint64_t cr4;
    __asm__ __volatile__ ("mov %%cr4, %0" : "=r"(cr4));
    
    // 启用全局页面 (Global Pages)
    cr4 |= (1 << 7);
    
    // 启用性能监控计数器
    // cr4 |= (1 << 8);
    
    __asm__ __volatile__ ("mov %0, %%cr4" : : "r"(cr4));
    
    // 启用syscall/sysret
    uint64_t efer;
    __asm__ __volatile__ (
        "rdmsr"
        : "=a"(eax), "=d"(edx)
        : "c"(0xC0000080)  // EFER MSR
    );
    efer = ((uint64_t)edx << 32) | eax;
    efer |= (1 << 0);  // SCE (System Call Extensions)
    /* 启用 NX：EFER.NXE(bit11)。没有它，PTE 的 bit63 是保留位，
       写入即 reserved-bit #PF —— 所以页表层用 pt_nx_enabled() 检查后才置 NX。 */
    if (has_nx) efer |= (1ULL << 11);
    eax = efer & 0xFFFFFFFF;
    edx = efer >> 32;
    __asm__ __volatile__ (
        "wrmsr"
        :
        : "a"(eax), "d"(edx), "c"(0xC0000080)
    );
    /* 回读确认。wrmsr 静默失败（老 CPU/虚拟化限制）时 NX 不会被页表层使用，
       但必须如实出声，不能假装已启用。 */
    if (has_nx) {
        uint32_t vlo, vhi;
        __asm__ __volatile__ ("rdmsr" : "=a"(vlo), "=d"(vhi) : "c"(0xC0000080));
        if (!(vlo & (1u << 11)))
            printk("[CPU] 警告: EFER.NXE 写入未生效，NX 保护不可用\n");
    }
    
    // 设置STAR MSR (syscall/sysret的CS/SS)
    /* 硬件语义: SYSCALL 取 CS=STAR[47:32]、SS=STAR[47:32]+8;
       SYSRET 取 CS=STAR[63:48]+16、SS=STAR[63:48]+8 (要求用户数据段在前)。
       本 GDT 顺序为用户代码=0x18、用户数据=0x20(见 gdt_init), 故:
         · SYSCALL: STAR[47:32]=0x08 正确(CS=0x08、SS=0x10);
         · SYSRET 与本 GDT 顺序冲突, 不可用 —— 回 ring3 一律走 iretq
           (硬编码 0x1B/0x23, 见 aura加载器.c), 全内核无 sysret 调用点。
       将来要用 sysret, 必须先把用户段改为 data=0x18/code=0x20 并同步
       0x1B/0x23 的全部使用者, 不可只改本处。 */
    uint64_t star = ((uint64_t)0x18 << 48) | ((uint64_t)0x08 << 32);
    eax = star & 0xFFFFFFFF;
    edx = star >> 32;
    __asm__ __volatile__ (
        "wrmsr"
        :
        : "a"(eax), "d"(edx), "c"(0xC0000081)  // STAR MSR
    );
    
    // 设置LSTAR MSR (syscall入口点)
    /* 此处不写: 入口地址由 aura加载器.c 的 aura_lstar_init() 在每次装载应用前
       写入(幂等), 且该函数回读校验 —— 任何 ring3 执行前 LSTAR 必已就绪。
       故先开 SCE、后配 LSTAR 是安全的; 若日后再出现"分发前先跑 ring3"的路径,
       必须在进入 CPL3 之前补写 LSTAR, 否则 syscall 会跳到 0。 */
    
    // 设置SFMASK MSR (syscall标志掩码)
    // 清除IF标志，使syscall时自动禁用中断
    eax = 0x00000200;  // IF标志位
    edx = 0;
    __asm__ __volatile__ (
        "wrmsr"
        :
        : "a"(eax), "d"(edx), "c"(0xC0000084)  // SFMASK MSR
    );
}

// 获取CPU数量
int cpu_get_count(void) {
    /* 原用 cpuid leaf 1 EBX[23:16]（8 位，上限 255 核）。
       优先 leaf 0xB（x2APIC 拓扑，EBX[15:0]=逻辑处理器数，支持 >255 核）；
       QEMU 需 -cpu max 才暴露 leaf 0xB；不支持则回退 leaf 1。 */
    uint32_t eax, ebx, ecx, edx;
    __asm__ __volatile__("cpuid" : "=a"(eax), "=b"(ebx), "=c"(ecx), "=d"(edx) : "a"(0xB), "c"(0));
    if ((ebx & 0xFFFF) != 0 && (eax & 0xFF) != 0) {
        return (int)(ebx & 0xFFFF);   // leaf 0xB level 0: 逻辑处理器数
    }
    __asm__ __volatile__("cpuid" : "=a"(eax), "=b"(ebx), "=c"(ecx), "=d"(edx) : "a"(1));
    int n = (int)((ebx >> 16) & 0xFF);
    return n > 0 ? n : 1;
}

// 获取当前CPU ID
/* P2b: 与 平台_当前核 同源 —— 统一走 x2APIC 感知路径，
   避免两处 APIC ID 口径不一致（8 位截断）。 */
extern uint32_t 平台_当前核(void);   /* 补声明(原隐式) */
int cpu_get_id(void) {
    return (int)平台_当前核();
}
