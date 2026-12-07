// ============================================================================
/* 注释规则：二字词语，四字成语，五字短语，极简明了，只述所为，不作解释。 */
// AuraOS中断初始化模块
// 功能: IDT/PIC/APIC初始化
// 适配Aura调度引擎
// ============================================================================

#include <stdint.h>
#include <stddef.h>
#include <string.h>
#include "Aura内核唯一总契约头.h"

// IDT条目结构 (64位)
struct idt_entry {
    uint16_t offset_low;
    uint16_t selector;
    uint8_t ist;
    uint8_t type_attr;
    uint16_t offset_mid;
    uint32_t offset_high;
    uint32_t zero;
} __attribute__((packed));

// IDT指针
struct idt_ptr {
    uint16_t limit;
    uint64_t base;
} __attribute__((packed));

// IDT (256个中断向量)
static struct idt_entry idt[256];
/* 去 static —— AP 核 trampoline 需要 lidt 加载同一套 IDT */
struct idt_ptr idt_pointer;

// PIC端口
#define PIC1_CMD    0x20
#define PIC1_DATA   0x21
#define PIC2_CMD    0xA0
#define PIC2_DATA   0xA1

// ICW命令
#define ICW1_INIT   0x10
#define ICW1_ICW4   0x01
#define ICW4_8086   0x01

// 中断属性
#define IDT_TYPE_INTERRUPT  0x8E  // 中断门，DPL=0，存在
#define IDT_TYPE_TRAP       0x8F  // 陷阱门，DPL=0，存在
#define IDT_TYPE_SYSCALL    0xEE  // 中断门，DPL=3，存在

// 外部中断处理函数声明 (来自中断控制与架构)
extern void isr_0(void);   // 除零错误
extern void isr_1(void);   // 调试
extern void isr_2(void);   // NMI
extern void isr_3(void);   // 断点
extern void isr_4(void);   // 溢出
extern void isr_5(void);   // 边界检查
extern void isr_6(void);   // 无效操作码
extern void isr_7(void);   // 设备不可用
extern void isr_8(void);   // 双重故障
extern void isr_10(void);  // 无效TSS
extern void isr_11(void);  // 段不存在
extern void isr_12(void);  // 栈段错误
extern void isr_13(void);  // 一般保护错误
extern void isr_14(void);  // 页错误
extern void isr_16(void);  // x87浮点错误
extern void isr_17(void);  // 对齐检查
extern void isr_18(void);  // 机器检查
extern void isr_19(void);  // SIMD浮点错误

// IRQ处理函数
extern void irq_0(void);   // 定时器
extern void irq_1(void);   // 键盘
extern void irq_2(void);   // 级联
extern void irq_3(void);   // COM2
extern void irq_4(void);   // COM1
extern void irq_5(void);   // LPT2
extern void irq_6(void);   // 软盘
extern void irq_7(void);   // LPT1
extern void irq_8(void);   // RTC
extern void irq_9(void);   // 可用
extern void irq_10(void);  // 可用
extern void irq_11(void);  // 可用
extern void irq_12(void);  // 鼠标
extern void irq_13(void);  // FPU
extern void irq_14(void);  // 主IDE
extern void irq_15(void);  // 次IDE

/* 异常/中断入口【不能】用普通 C 函数实现。
   普通 C 函数以 `ret` 收尾，而异常/中断帧不会被 `ret` 弹出 ——
   于是 `ret` 弹回故障指令，形成永久风暴；同时必须发 LAPIC EOI，
   只发 8259 EOI 会让 IO-APIC 下该向量永久阻塞。
   故入口统一用 运行库桩.c 的 exc_noerr / exc_err（naked，正确收尾 + 发 LAPIC EOI）。 */

/* 设置 IDT 条目。
 * 新增 ist 参数：原实现把 `idt[index].ist = 0` 写死，
 * 于是 IST 机制在结构上就没有入口 —— 即使 TSS 里填了 IST 指针也永远用不上。
 * 让调用方【必须显式给出】ist（0=不用 IST，1..7=TSS.ist1..7），
 * 使"该不该用独立栈"成为每个向量的一处显式决策，而不是被默认值吞掉。 */
void idt_set_entry(int index, uint64_t handler, uint16_t selector, uint8_t type,
                   uint8_t ist) {
    idt[index].offset_low = handler & 0xFFFF;
    idt[index].selector = selector;
    idt[index].ist = (uint8_t)(ist & 0x7);
    idt[index].type_attr = type;
    idt[index].offset_mid = (handler >> 16) & 0xFFFF;
    idt[index].offset_high = (handler >> 32) & 0xFFFFFFFF;
    idt[index].zero = 0;
}

// IDT初始化
// 串口输出辅助宏
#define COM1_OUTB(val, port) \
    __asm__ __volatile__ ("outb %%al, %%dx" :: "a"(val), "d"(port))

void idt_init(void) {
    // 串口调试: 通过 COM1 (0x3F8) 输出字符
    COM1_OUTB(0x00, 0x3F9); // IER = 0 (禁用中断)
    COM1_OUTB(0x80, 0x3FB); // LCR = 0x80 (DLAB)
    COM1_OUTB(0x01, 0x3F8); // DLL = 1 (115200 baud)
    COM1_OUTB(0x00, 0x3F9); // DLM = 0
    COM1_OUTB(0x03, 0x3FB); // LCR = 0x03 (8N1)
    COM1_OUTB(0xC7, 0x3FA); // FCR = 0xC7
    COM1_OUTB(0x0B, 0x3FC); // MCR = 0x0B

    // 清空IDT
    memset(idt, 0, sizeof(idt));
    
    /* ==========================================================================
     * 【异常入口收尾】原实现把 0-31 全挂到 `default_handler`（普通 C
     * 函数，`ret` 收尾，且只发 8259 EOI）—— 异常帧不被弹出 ⇒ `ret` 弹回故障指令
     * ⇒ 永久异常风暴且零打印；IO-APIC 下 LAPIC ISR 永不清 ⇒ 该向量永久阻塞。
     *
     * 现按 x86 的【帧布局】分两类挂两个正确的 naked 入口（见 运行库桩.c）：
     *   · 无错误码异常（#DE 等）：exc_noerr —— 自己补压占位错误码，使帧形如带码；
     *   · 带错误码异常（#TS/#NP/#SS/#GP/#PF/#AC/#DF 等）：exc_err。
     * 门类型一律用 INTERRUPT（清 IF）：异常处理期间不得被中断重入，
     * 这也是 #UD/#GP 既有注释里记录的教训（trap 门不清 IF → 嵌套切换 → iretq 跳垃圾）。
     * ======================================================================== */
    extern void exc_noerr(void);
    extern void exc_err(void);
    for (int i = 0; i < 32; i++) {
        /* x86-64 上【不压错误码】的异常：0(#DE) 1(#DB) 2(NMI) 3(#BP) 4(#OF)
           5(#BR) 6(#UD) 7(#NM) 16(#MF) 19(#XM) 其余(8,10-14,17,21,29,30)带码。
           注: 6/13/14 等下面会单独覆盖为专用处理器。 */
        bool has_err = (i == 8 || i == 10 || i == 11 || i == 12 ||
                        i == 13 || i == 14 || i == 17 || i == 21 ||
                        i == 29 || i == 30);
        idt_set_entry(i, (uint64_t)(has_err ? exc_err : exc_noerr),
                      0x08, IDT_TYPE_INTERRUPT, 0);
    }

    // 设置特定异常（以下三者有专用处理器，覆盖上面的通用入口）
    idt_set_entry(0, (uint64_t)exc_noerr, 0x08, IDT_TYPE_INTERRUPT, 0);  // #DE（无码）
    extern void aura_ud_asm(void);
    /* #UD/#GP → syscall 模拟。用 INTERRUPT gate（清 IF）——trap gate
       不清 IF，syscall 处理期间定时器中断嵌套 sched_run 会切换任务、
       破坏异常帧 → iretq 到垃圾地址（UD1/UD2 递归刷屏）。 */
    idt_set_entry(6, (uint64_t)aura_ud_asm, 0x08, IDT_TYPE_INTERRUPT, 0);  // #UD
    idt_set_entry(8, (uint64_t)isr_8, 0x08, IDT_TYPE_INTERRUPT, 1);   // #DF
    extern void aura_gp_asm(void);
    idt_set_entry(13, (uint64_t)aura_gp_asm, 0x08, IDT_TYPE_INTERRUPT, 0); // #GP
    /* #PF 改用 IST2 独立栈：最常见的致命 #PF 就是栈自己坏了，
       再往坏栈上压帧会立刻 #DF，真实现场（CR2/RIP）全部丢失。 */
    idt_set_entry(14, (uint64_t)isr_14, 0x08, IDT_TYPE_INTERRUPT, 2); // #PF

    // 设置IRQ处理 (32-47)
    /* 未单独设置的 IRQ 挂 exc_err：IRQ 向量【没有错误码】，但 exc_err 的
       帧偏移(336=RIP)是按"带错误码"算的 —— 故此处必须挂 exc_noerr 才是正确偏移。
       仍选它而非原 default_handler，因为后者根本不以 iretq 收尾（栈失衡）。 */
    for (int i = 32; i < 48; i++) {
        idt_set_entry(i, (uint64_t)exc_noerr, 0x08, IDT_TYPE_INTERRUPT, 0);
    }
    
    // 设置特定IRQ
    idt_set_entry(32, (uint64_t)irq_0, 0x08, IDT_TYPE_INTERRUPT, 0);  // 定时器
    idt_set_entry(33, (uint64_t)irq_1, 0x08, IDT_TYPE_INTERRUPT, 0);  // 键盘
    idt_set_entry(44, (uint64_t)irq_12, 0x08, IDT_TYPE_INTERRUPT, 0); // 鼠标

    /* int 0x80 syscall 门（DPL=3，ring0 也可用）——
       ELF 加载器运行的用户程序经此进入Aura OS ABI 兼容层。 */
    extern void aura_syscall_asm(void);
    idt_set_entry(0x80, (uint64_t)aura_syscall_asm, 0x08, IDT_TYPE_SYSCALL, 0);
    
    // 加载IDT
    idt_pointer.limit = sizeof(idt) - 1;
    idt_pointer.base = (uint64_t)&idt;
    
    __asm__ __volatile__ ("lidt %0" : : "m"(idt_pointer));
}

// PIC初始化 (8259A)
void pic_init(void) {
    // ICW1: 开始初始化
    __asm__ __volatile__ (
        "movb $0x11, %al\n"      // ICW1_INIT | ICW1_ICW4
        "outb %al, $0x20\n"
        "outb %al, $0xA0\n"
    );
    
    // ICW2: 向量偏移
    __asm__ __volatile__ (
        "movb $0x20, %al\n"      // 主PIC: 0x20-0x27 (32-39)
        "outb %al, $0x21\n"
        "movb $0x28, %al\n"      // 从PIC: 0x28-0x2F (40-47)
        "outb %al, $0xA1\n"
    );
    
    // ICW3: 级联
    __asm__ __volatile__ (
        "movb $0x04, %al\n"      // 主PIC: IRQ2有从片
        "outb %al, $0x21\n"
        "movb $0x02, %al\n"      // 从PIC: 连接到主片IRQ2
        "outb %al, $0xA1\n"
    );
    
    // ICW4: 8086模式
    __asm__ __volatile__ (
        "movb $0x01, %al\n"      // 8086模式
        "outb %al, $0x21\n"
        "outb %al, $0xA1\n"
    );
    
    // OCW1: 屏蔽所有中断 (除了级联)
    __asm__ __volatile__ (
        "movb $0xFB, %al\n"      // 主PIC: 只保留IRQ2
        "outb %al, $0x21\n"
        "movb $0xFF, %al\n"      // 从PIC: 全部屏蔽
        "outb %al, $0xA1\n"
    );
}

// ============================================================================
// IO-APIC 编程 (VirtualBox/QEMU 默认把中断路由到 IO-APIC，而非 8259)
//   把全局 IRQ 重定向到 BSP Local APIC 的固定交付向量。PS/2 键鼠:
//   IRQ1(键盘)->向量33、IRQ12(鼠标)->向量44，与 IDT 中 irq_1/irq_12 对应。
// ============================================================================
#define IOAPIC_BASE_DEFAULT 0xFEC00000ULL  /* 无 MADT 时的惯例值（不可信，仅兜底） */
#define IOAPIC_REGSEL 0x00   // IOREGSEL 偏移
#define IOAPIC_WIN    0x10   // IOWIN 偏移

/* 运行期从 ACPI MADT 取到的 IO-APIC 窗口与重定向表基号。
   真机上基址未必是 0xFEC00000，重定向表索引也不等于 IRQ 号
   （Interrupt Source Override 会把 ISA 的 IRQ 挪到别的 GSI）。 */
static uint64_t g_ioapic_base;
static uint32_t g_ioapic_gsi_base;

static uint64_t ioapic_win_base(void) {
    return g_ioapic_base ? g_ioapic_base : IOAPIC_BASE_DEFAULT;
}

static void ioapic_write(uint32_t reg, uint32_t val) {
    uint64_t b = ioapic_win_base();
    volatile uint32_t *sel = (volatile uint32_t *)(b + IOAPIC_REGSEL);
    volatile uint32_t *win = (volatile uint32_t *)(b + IOAPIC_WIN);
    *sel = reg;
    *win = val;
}

static uint32_t ioapic_read(uint32_t reg) {
    uint64_t b = ioapic_win_base();
    volatile uint32_t *sel = (volatile uint32_t *)(b + IOAPIC_REGSEL);
    volatile uint32_t *win = (volatile uint32_t *)(b + IOAPIC_WIN);
    *sel = reg;
    return *win;
}

/* 把【GSI】重定向到 BSP LAPIC 的固定向量(33=键盘,44=鼠标)。
   参数已由调用方经 acpi_irq_gsi() 转换，不再假设 GSI == IRQ。
   delivery=fixed(0), active-high, edge, dest=BSP LAPIC ID。
   mask=1 时该 GSI 不产生中断(数据改由主循环 poll 消费,避免 PS/2
   鼠标中断触发模式/风暴问题)。 */
static void ioapic_route_gsi(uint32_t gsi, uint8_t vector, uint8_t bsp_lapic_id, int mask) {
    uint32_t idx = (gsi >= g_ioapic_gsi_base) ? (gsi - g_ioapic_gsi_base) : gsi;
    uint32_t reg = 0x10 + idx * 2;             // 重定向表项低字
    uint32_t lo = (uint32_t)vector          // bits 0-7: 交付向量
                | (0 << 8)                   // bits 8-10: delivery=fixed
                | (0 << 11)                  // bit 11: 0=active-high
                | (0 << 13)                  // bit 13: 0=edge
                | ((mask ? 1u : 0u) << 16);  // bit 16: 1=masked(不中断)
    uint32_t hi = (uint32_t)bsp_lapic_id << 24;  // bits 24-31: 目标 LAPIC ID
    ioapic_write(reg + 1, hi);
    ioapic_write(reg, lo);
}

/* 【轮询↔事件驱动的根因修复】IO-APIC 路由的通用入口。
   ------------------------------------------------------------------
   现状（改造前）：program_ioapic() 只硬编码路由 IRQ0/1/12，而 8259 的
   IRQ1-15 已被 mask —— 也就是说，除 PIT/键盘/鼠标之外的所有设备
   （e1000e、virtio-net、xHCI、AHCI…）在内核里【没有任何中断通路】。
   于是这些驱动只能由时钟 tick 轮询（e1000e_poll / virtio_net_poll），
   直接后果：
     · 收包延迟被量化成 tick 周期（100Hz → 10ms），突发时丢包；
     · 空闲时每个 tick 都白读一次设备 MMIO；
     · 驱动侧想"正确地"注册中断也做不到 —— 没有可用的路由接口。
   这不是驱动懒，而是缺基础设施。本函数补上它：
     irq     —— 传统 IRQ 号（内部经 MADT 的 Interrupt Source Override 转 GSI）
     vector  —— 交付向量（约定 = 32 + irq，与 request_irq 对齐）
     unmask  —— 0=仅建立路由但保持掩码（默认安全），1=立即解掩开始投递
   返回 0 成功；-1 = 无 IO-APIC/MADT 或参数非法（调用方应退回轮询）。 */
static uint8_t g_ioapic_bsp_lapic;   /* program_ioapic 保存的 BSP LAPIC ID */
static int     g_ioapic_ready;       /* 1 = IO-APIC 已编程，可安全改写表项 */

static void ioapic_set_gsi_mask(uint32_t gsi, int mask) {
    uint32_t idx = (gsi >= g_ioapic_gsi_base) ? (gsi - g_ioapic_gsi_base) : gsi;
    uint32_t reg = 0x10 + idx * 2;
    uint32_t lo = ioapic_read(reg);
    if (mask) lo |= (1u << 16);
    else      lo &= ~(1u << 16);
    ioapic_write(reg, lo);
}

int ioapic_route_irq(uint8_t irq, uint8_t vector, int unmask) {
    /* vector 是 uint8_t，上界 255 天然成立，只需挡住低于 32 的（异常向量区）。 */
    if (!g_ioapic_ready || vector < 32) return -1;
    extern uint32_t acpi_irq_gsi(uint32_t irq);
    uint32_t gsi = acpi_irq_gsi(irq);
    ioapic_route_gsi(gsi, vector, g_ioapic_bsp_lapic, unmask ? 0 : 1);
    return 0;
}

int ioapic_mask_irq(uint8_t irq, int mask) {
    if (!g_ioapic_ready) return -1;
    extern uint32_t acpi_irq_gsi(uint32_t irq);
    ioapic_set_gsi_mask(acpi_irq_gsi(irq), mask);
    return 0;
}

static void program_ioapic(uint8_t bsp_lapic_id) {
    /* VirtualBox 默认 ioapic=on，中断源路由到 IO-APIC；OS 此前只
       启用 LAPIC + LVT0 ExtINT 收 8259，而 8259 在该模式下无 IRQ 源
       → 键鼠中断永不送达 → 光标不动。改为编程 IO-APIC 重定向表。
       键盘 IRQ1 unmask 交付向量33；鼠标 IRQ12 保持 masked——鼠标数据由
       桌面主循环 ps2_input_poll() 每帧主动排空 8042(见 )，这样
       鼠标字节仅有【单一消费源】: 既避免 IRQ12 与 poll 争抢无锁 m_stage
       撕裂鼠标包(歪扭/不动根因), 又避免 VirtualBox 宿主侧因 IRQ12 集成
       HID 引发的 PNP_DETECTED_FATAL_ERROR(0xCA) 蓝屏。 */
    /* 基址与 IRQ→GSI 映射来自固件 ACPI MADT。
       原先写死 0xFEC00000 与 "IRQ1=键盘"，在 GSI 被 Interrupt Source
       Override 重映射的真机上会把中断送到错误引脚。MADT 缺失时回退惯例值。 */
    extern uint64_t acpi_ioapic_base(void);
    extern uint32_t acpi_ioapic_gsi_base(void);
    extern uint32_t acpi_irq_gsi(uint32_t irq);
    uint64_t madt_base = acpi_ioapic_base();
    g_ioapic_base     = madt_base ? madt_base : IOAPIC_BASE_DEFAULT;
    g_ioapic_gsi_base = madt_base ? acpi_ioapic_gsi_base() : 0;
    map_page_2m(g_ioapic_base & ~0x1FFFFFULL, g_ioapic_base & ~0x1FFFFFULL);
    /* 补齐 PIT 时钟中断路由。原实现只路由 IRQ1/IRQ12，而 apic_init
       已 mask 8259(禁用 PIC)且 mask LVT0(不再 ExtINT)——导致 PIT(IRQ0)时钟
       中断【没有任何送达路径】→ aura_timer_irq_handler 永不触发 → sched_run
       从未被时钟驱动 → 调度器空转、fbcon_cursor_tick/顶栏时间不刷新、光标不闪。
       现把 IRQ0(PIT) 路由到向量32(与 IDT irq_0 / request_irq(32,timer) 对齐),
       使 100Hz 时钟中断重新驱动调度器与顶栏状态刷新。 */
    uint32_t g_irq0  = acpi_irq_gsi(0);
    uint32_t g_kbd   = acpi_irq_gsi(1);
    uint32_t g_mouse = acpi_irq_gsi(12);
    ioapic_route_gsi(g_irq0,  32, bsp_lapic_id, 0);   // PIT 时钟: unmask → 向量32
    /* 键盘：默认仍走 poll（单一消费源）。
       理由不是"懒"，而是实测缺陷：VirtualBox 下 IRQ1 与 8042 的 OBF 置位
       存在竞态，中断里读到 status 但数据未就绪 → 丢字节；且 IRQ1 与
       ps2_input_poll 并存时会争抢同一字节。真机（无此竞态）可用
       cmdline kbd_irq=1 切到事件驱动。 */
    extern bool cmdline_has(const char *cmd, const char *key);
    extern char g_boot_cmdline[];
    int kbd_irq_en = cmdline_has(g_boot_cmdline, "kbd_irq=1") ? 1 : 0;
    ioapic_route_gsi(g_kbd,   33, bsp_lapic_id, kbd_irq_en ? 0 : 1);
    if (kbd_irq_en) printk("[KBD] 事件驱动模式：IRQ1 已解掩 -> 向量33\n");
    ioapic_route_gsi(g_mouse, 44, bsp_lapic_id, 1);   // 鼠标: masked(单一消费源=桌面每帧 ps2_input_poll 排空, 禁 IRQ12 避免与 poll 争抢撕裂鼠标包)
    /* 保存上下文并标记就绪：此后 ioapic_route_irq()/ioapic_mask_irq()/
       irq_unmask() 才允许改写重定向表（设备驱动 probe 期调用它们）。 */
    g_ioapic_bsp_lapic = bsp_lapic_id;
    g_ioapic_ready = 1;
    printk("IO-APIC@0x%lx: IRQ0(gsi%u)->32 IRQ1(gsi%u)->33 IRQ12(gsi%u)->44 (masked) LAPIC=%u\n",
           (unsigned long)g_ioapic_base, (unsigned)g_irq0, (unsigned)g_kbd,
           (unsigned)g_mouse, (unsigned)bsp_lapic_id);
}

// APIC初始化
void apic_init(void) {
    /* 只屏蔽 8259 的 IRQ1-15(键鼠等改走 IO-APIC), 保留 IRQ0(PIT 时钟)。
       0xFE=1111 1110 → 只 mask IRQ1-7; 0xFF mask 从片 IRQ8-15 全部。
       PIT 中断经 8259 IRQ0 → LVT0(ExtINT) 送达向量32, 驱动调度器/顶栏。 */
    __asm__ __volatile__ (
        "movb $0xFE, %al\n"
        "outb %al, $0x21\n"
        "movb $0xFF, %al\n"
        "outb %al, $0xA1\n"
    );
    
    // 启用Local APIC (通过MSR)
    uint32_t eax, edx;
    __asm__ __volatile__ (
        "rdmsr"
        : "=a"(eax), "=d"(edx)
        : "c"(0x1B)  // IA32_APIC_BASE MSR
    );
    
    // 设置APIC使能位
    eax |= (1 << 11);
    
    __asm__ __volatile__ (
        "wrmsr"
        :
        : "a"(eax), "d"(edx), "c"(0x1B)
    );
    
    // 获取APIC基址
    /* 只取低32位——APIC 物理地址恒 <4GB；高 32 位保留位全 1会让基址
       飞到 0xfffffffe_fee00000 → map_page_2m/SVR #PF。BSP 高 32 位=0。 */
    uint64_t apic_base = (uint64_t)(eax & 0xFFFFF000);

    /* 页表默认未映射 APIC MMIO（0xfee00000），先做 2MB 恒等映射。*/
    map_page_2m(apic_base, apic_base);

    // 启用APIC (写入SVR寄存器)
    volatile uint32_t *svr = (volatile uint32_t *)(apic_base + 0xF0);
    *svr = (*svr & ~0x1FF) | 0x100 | 0xFF;  // 使能APIC，设置Spurious Vector

    /* 恢复 LVT0 = ExtINT(delivery=111=0x700, unmasked), 接收 8259 INTR。
       这样 PIT(IRQ0) 经 8259 → LVT0 ExtINT 以向量32 送达 CPU, 驱动时钟中断。
       键鼠走 IO-APIC(IRQ1->33/IRQ12->44), 8259 的 IRQ1-15 已 mask 不冲突。 */
    volatile uint32_t *lvt0 = (volatile uint32_t *)(apic_base + 0x350);
    volatile uint32_t *lvt1 = (volatile uint32_t *)(apic_base + 0x360);
    *lvt0 = 0x700;     // ExtINT, unmasked (接收 8259 的 PIT 时钟)
    *lvt1 = 0x400;     // NMI，unmasked

    // 读取 BSP LAPIC ID 用于 IO-APIC 目标
    volatile uint32_t *lapic_id = (volatile uint32_t *)(apic_base + 0x20);
    uint8_t bsp_id = (uint8_t)(*lapic_id >> 24);

    // 编程 IO-APIC: 键盘 IRQ1->33、鼠标 IRQ12->44
    program_ioapic(bsp_id);
}

// 启用中断
void interrupt_enable(void) {
    __asm__ __volatile__ ("sti");
}

// 禁用中断
void interrupt_disable(void) {
    __asm__ __volatile__ ("cli");
}

// 发送EOI (End of Interrupt)
void send_eoi(uint8_t irq) {
    if (irq >= 8) {
        // 从PIC
        __asm__ __volatile__ ("movb $0x20, %al; outb %al, $0xA0");
    }
    // 主PIC
    __asm__ __volatile__ ("movb $0x20, %al; outb %al, $0x20");
    /* IO-APIC/LAPIC 模式下，处理完中断必须向 LAPIC 写 EOI 寄存器
       (0xFEE000B0) 清"in-service"，否则 LAPIC 认为该向量仍在处理，
       后续同/低优先级中断被永久阻塞（键鼠只触发一次就卡死）。
       纯 PIC 模式下 LAPIC 可能未启用，该写被硬件忽略，无害。 */
    __asm__ __volatile__ (
        "movl $0, %%eax\n"
        "movl $0xFEE000B0, %%edx\n"
        "movl %%eax, (%%rdx)\n"
        ::: "%eax", "%edx", "memory"
    );
}

// 屏蔽IRQ
/* 【修正】原来只写 8259 的 IMR。但 apic_init 之后 8259 的
   IRQ1-15 已整体 mask，中断实际走 IO-APIC，于是"只改 8259"等于什么都没做
   —— 调用者以为屏蔽/解除了，设备依然按旧状态投递（或干脆永远不来）。
   现在：IO-APIC 就绪时改重定向表掩码位，否则退回 8259 旧行为。 */
void irq_mask(uint8_t irq) {
    if (g_ioapic_ready) {
        if (ioapic_mask_irq(irq, 1) == 0) return;
    }
    uint16_t port = (irq < 8) ? PIC1_DATA : PIC2_DATA;
    uint8_t line = irq % 8;
    
    uint8_t mask;
    __asm__ __volatile__ (
        "inb %1, %0"
        : "=a"(mask)
        : "d"(port)
    );
    
    mask |= (1 << line);
    
    __asm__ __volatile__ (
        "outb %0, %1"
        :
        : "a"(mask), "d"(port)
    );
}

// 解除IRQ屏蔽
/* 同上：IO-APIC 就绪时改重定向表掩码位；8259 已被 apic_init 整体屏蔽，
   只写它的 IMR 不会让任何设备中断真正送达。 */
void irq_unmask(uint8_t irq) {
    if (g_ioapic_ready) {
        if (ioapic_mask_irq(irq, 0) == 0) return;
    }
    uint16_t port = (irq < 8) ? PIC1_DATA : PIC2_DATA;
    uint8_t line = irq % 8;
    
    uint8_t mask;
    __asm__ __volatile__ (
        "inb %1, %0"
        : "=a"(mask)
        : "d"(port)
    );
    
    mask &= ~(1 << line);
    
    __asm__ __volatile__ (
        "outb %0, %1"
        :
        : "a"(mask), "d"(port)
    );
}
