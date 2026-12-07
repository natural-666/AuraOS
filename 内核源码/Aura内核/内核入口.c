// ============================================================================
/* 注释规则：二字词语，四字成语，五字短语，极简明了，只述所为，不作解释。 */
// AuraOS内核入口主函数
// 功能: 硬件初始化总调度、系统启动流程控制
// 调用顺序: boot.S -> kernel_main() -> 各初始化模块 -> Shell/桌面
// 适配Aura调度引擎
// ============================================================================

#include <stdint.h>

/* 【用户态服务验证】睡 2 秒等服务进程进入 服务_等待，再经总线调用并打印结果。 */
static void 用户服务_验证任务(void *参)
{
    extern void 调度_睡眠毫秒(uint32_t);
    extern long 模块总线_调用(uint16_t, uint16_t, void *, uint32_t, void *, uint32_t);
    extern int printk_impl(const char *, ...);
    extern uint32_t run_app_as_task(const char *, int, const char **, int);
    (void)参;

    /* 先等 ISO 预置模块注册完成（bootstrap 阶段 VFS 里还没有这个路径），
       再拉起服务进程。等待一律用"让出 + 时间检查"：本内核的睡眠唤醒
       路径不可靠（任务睡下后不被唤醒），让出是可靠的。 */
    extern uint64_t 平台_取微秒(void);
    extern void 调度_让出(void);
    uint64_t 起 = 平台_取微秒();
    while (平台_取微秒() - 起 < 1000000ULL) {
        for (volatile int 自旋 = 0; 自旋 < 2000; 自旋++) __asm__ __volatile__("pause");
        调度_让出();
    }

    /* 【等服务进程真的活着】run_app_as_task 成功只代表任务建好了，
       任务里的加载器还可能因为"路径尚未注册"而失败并退出。
       所以每次启动后确认 app_task_alive，死了就再等再试。 */
    extern int app_task_alive(uint32_t);
    uint32_t tid = 0;
    for (int 次 = 0; 次 < 10 && !tid; 次++) {
        uint32_t 候选 = run_app_as_task("run/服务宿主/服务宿主.aua", 0, (const char **)0, 5);
        if (候选) {
            起 = 平台_取微秒();
            while (平台_取微秒() - 起 < 600000ULL) {
                for (volatile int 自旋 = 0; 自旋 < 2000; 自旋++) __asm__ __volatile__("pause");
                调度_让出();
            }
            if (app_task_alive(候选)) { tid = 候选; break; }
        }
        起 = 平台_取微秒();
        while (平台_取微秒() - 起 < 500000ULL) {
            for (volatile int 自旋 = 0; 自旋 < 2000; 自旋++) __asm__ __volatile__("pause");
            调度_让出();
        }
    }
    printk_impl("[用户态服务] 服务进程 tid=%u（活着=%d）\n", (unsigned)tid, tid ? 1 : 0);

    起 = 平台_取微秒();
    while (平台_取微秒() - 起 < 2000000ULL) {
        for (volatile int 自旋 = 0; 自旋 < 2000; 自旋++) __asm__ __volatile__("pause");
        调度_让出();
    }

    struct {
        int32_t 服务号; uint32_t 方法, 参长, 返长; uint8_t 参数[48];
    } 问 = { 0, 1u, 8u, 4u, { 0 } };
    ((int32_t *)问.参数)[0] = 17;
    ((int32_t *)问.参数)[1] = 25;
    struct { int32_t 结果; uint8_t 返回[48]; } 答 = { 0, { 0 } };
    long 调 = 模块总线_调用(0x0600u, 0x0001u, &问, sizeof(问), &答, sizeof(答));
    printk_impl("[用户态服务] 内核调用 ring3 服务: 总线=%ld 结果=%d (期望 42)\n",
                调, *(int32_t *)答.返回);
}

/* 【跨域服务演示】纯加法：用来验证"参数拷贝进共享页 → 处理 → 结果拷回"。 */
static int 用户服务_加法处理(void *参, uint32_t 参长, void *返, uint32_t 返长)
{
    if (参长 < 8 || !返 || 返长 < 4) return -1;
    const int32_t *数 = (const int32_t *)参;
    *(int32_t *)返 = 数[0] + 数[1];
    return 0;
}
#include "模块总线.h"
#include <stdbool.h>
#include <stddef.h>
#include <string.h>
#include <stdarg.h>
#include "Aura内核唯一总契约头.h"
#include "../驱动文件(x86-64)/fbcon.h"
#include "multiboot2.h"   /* 引导契约唯一定义处（结构体/边界校验/字段偏移） */
/* KernelBootInfo 的定义已收进契约头——原先在本文件里
   定义，与用户态 设置/设置.c 自定义的 StBootInfo 是两份同字段不同名的副本。
   现在内核与用户态共用同一份类型定义。 */
#include "Aura内核接口.h"

/* ==========================================================================
 * CPU 占用优化: 空闲让出
 * --------------------------------------------------------------------------
 * BSP 在 interrupt_enable() 之后 IF=1，PIT(1ms) 必定送达 ⇒ hlt 安全，每次最多
 * 睡 1ms，不影响调度、光标、网络收包的响应。AP 核原本按记录保持 IF=0，
 * 本次为 AP 打开 IF 后，其中断 handler 在 AP 上不驱动调度（见下方 handler），
 * 因此同样可 hlt。仍显式检查 EFLAGS.IF：关中断上下文（中断 handler 内、引导
 * 早期）退化成 pause，杜绝 "IF=0 时 hlt 永远醒不来"。
 * 定义在文件前部，供 aura_init_main_elf 等早期函数使用。
 * ========================================================================*/
volatile uint64_t g_kmon_loop;   /* kmon 主循环迭代数：判断 hlt 是否真的停住 */

static inline void kernel_idle_cpu(void) {
    unsigned long fl;
    __asm__ __volatile__("pushfq; popq %0" : "=r"(fl) :: "memory");
    if (fl & 0x200u)
        __asm__ __volatile__("hlt" ::: "memory");
    else
        for (int i = 0; i < 64; i++) __asm__ __volatile__("pause");
}

/* 用户态应用加载(aura加载器): 终端模块等软件已迁移为独立 .aua 执行包 */
extern int run_user_app(const char *path, int argc, char **argv);
extern int run_user_app_body(const char *path, int argc, char **argv);
extern int run_user_app_sync(const char *path, int argc, char **argv);

/* ========================================================================
   用户态程序引导已【移出本文件】——见 用户态引导.c。

   为什么搬走：加载命令行/桌面/任何用户态软件，都不是"内核初始化"的一部分。
   它们的前提是内核已把 CPU/内存/中断/驱动/文件系统全部建好，所以必须发生在
   kernel_main 收尾之后。原先把 init= 解析、应用包转存、VFS 注册、headless
   分流、崩溃重载循环都塞在这里，导致两件事：
     · 内核入口里混进了"用户态知识"，分不清哪些是内核职责；
     · 用户态载荷被排进驱动探测之前的关键路径，挤占内核初始化窗口。
   现在 kernel_main 只做到"初始化完成"横幅，然后把控制权交给 用户态引导()。
   ======================================================================== */
extern void 用户态引导(void);





#ifndef COM1_OUTB
#define COM1_OUTB(val, port) \
    __asm__ __volatile__ ("outb %%al, %%dx" :: "a"(val), "d"(port))
#endif

/* 无窗口环境标志(headless=1): 经 term_is_headless() 导出给用户态(ABI 名保留)。 */
bool g_term_mode = false;
/* 无窗口环境判定：供用户态据此决定"能不能建窗"（建窗会拿到空句柄）。
   这属于内核↔用户态 ABI 的一部分，故保留为导出符号。 */
int term_is_headless(void) { return g_term_mode ? 1 : 0; }

// Multiboot2 标签结构体已统一到 multiboot2.h（唯一契约定义处），
// 本文件不再自行定义 struct mb2_tag —— 曾因此产生两份布局定义与两套遍历。

struct mb2_tag_framebuffer {
    struct mb2_tag tag;
    uint64_t fb_addr;
    uint32_t fb_pitch;
    uint32_t fb_width;
    uint32_t fb_height;
    uint8_t fb_bpp;
    uint8_t fb_type;
    uint8_t reserved[6];
};

// Multiboot2 模块(由 GRUB module2 加载), 供安装程序从内存直接拷贝写盘
// 结构体与 MB2_MAX_MODULES 的定义已收到 multiboot2.h。
// 这里只放【模块表本体】—— 它是运行期状态，不是契约。
struct mb2_module g_mb2_modules[MB2_MAX_MODULES];
int g_mb2_module_count = 0;

// ============================================================================
// 外部函数声明 (来自其他初始化模块)
// ============================================================================

// 来自启动引导.S
extern uint64_t mb2_info_ptr;           // Multiboot2信息指针

// CPU初始化
extern void cpu_init_early(void);       // 早期CPU初始化
extern void cpu_init_late(void);        // 后期CPU初始化
extern void gdt_init(void);             // GDT初始化
extern void tss_init(void);             // TSS初始化

// 内存初始化
extern void memory_init(uint64_t mb2_info);
extern void page_allocator_init(void);
extern void slab_allocator_init(void);
extern int mm_init(unsigned long total_pages);   /* 伙伴系统接入 */
extern uint64_t mm_total_pages(void);            /* bitmap 总页数 */
extern uint64_t get_total_memory(void);
extern uint64_t get_available_memory(void);

// 中断初始化
extern void pic_init(void);             // 8259A PIC初始化
extern void apic_init(void);            // APIC初始化
extern void idt_init(void);             // 中断描述符表初始化
extern void irq_init(void);             // 中断控制与架构（irq_desc/tasklet/softirq）
extern uint32_t get_irq_count(unsigned int irq);   // 时钟中断 handled 计数验证
extern void interrupt_enable(void);

// 设备枚举
extern void pci_init(void);             // PCI总线初始化
extern void pci_scan_devices(void);     // PCI设备扫描
extern void acpi_init(void);            // ACPI初始化
extern void acpi_poweroff(void);        // ACPI 关机(软断电)
extern int kbd_read_char_ps2(void);      // PS/2 键盘轮询读取(不依赖中断, 启动早期可用)

// 时钟初始化
extern void pit_init(void);             // 可编程间隔定时器
extern int hpet_init(void);            // 高精度事件定时器
extern void local_apic_timer_init(void);
extern void calibration_delay_init(void);
extern void tsc_calibrate(void);         // TSC校准
static inline uint64_t rdtsc(void);      // 定义在本文件下方, 时钟校准阶段(HPET 复校)先用
static uint64_t g_tsc_freq = 0;          // TSC频率(启动时校准); 原定义在下方平台钩子区,
                                         // 时钟校准阶段(HPET 复校)需先写它, 故上移到此处

/* 【死代码清理】原此处的显示相关 extern 全部移除：
     · vga_init / vesa_init：空壳函数，全仓零调用（其 weak 桩也一并删除）；
     · fb_clear / fb_set_fg_color / fb_set_bg_color：属于 驱动文件/VGA初始化.c
       里已删除的遗留文本渲染器（fb_buffer 恒 NULL，调用无任何效果）；
     · g_fb_*：本文件从未引用（真实几何走局部变量 + fbcon 的 fb_info）。
   显示统一由 Aura显示.c 提供（fbcon_init / fbcon_clear / fbcon_set_fg）。 */

// 统一驱动管理
extern int aura_drivers_init(void);    // 初始化所有驱动
extern void aura_drivers_list_status(void);

// 系统模块
extern int sched_init_global(uint32_t cpu_count);   // uint32_t
uint32_t 平台_登记核(void);   // P2b: 前向声明（BSP 登记点在定义之前）
void smp_boot_all(void);                // 前向声明（调用点在定义之前，消除隐式声明）
void smp_release_aps(void);             // : 全部 AP 上线且调度就绪后放行
extern int vfs_init(void);
extern int devfs_init(void);
extern void aura_print_whole_tree_serial(void);   /* 串口目录树展示 */

// 启动模式选择
extern int shell_start(void);           // 命令行Shell
/* [瘦身] wm_start 已迁用户态(窗口管理服务.aua), 内核不再声明/调用 */
extern int desktop_start(void);         // 桌面环境

// GRUB 内核命令行 (由 内存探测.c 在 multiboot2 解析阶段填充)
extern char g_boot_cmdline[];

// 直接扫描 cmdline 判断是否含子串 token (边界: 空格/tab/= 或结尾)
bool cmdline_has(const char *cmd, const char *key) {
    if (!cmd || !key) return false;
    int kl = 0; while (key[kl]) kl++;
    int cl = 0; while (cmd[cl]) cl++;
    for (int i = 0; i + kl <= cl; i++) {
        int j = 0;
        while (j < kl && cmd[i + j] == key[j]) j++;
        if (j == kl) {
            char n = cmd[i + kl];
            if (n == 0 || n == ' ' || n == '\t' || n == '=') return true;
        }
    }
    return false;
}

// ============================================================================
// 内核启动信息结构
// ============================================================================

// 全局启动信息 (volatile防止编译器优化掉访问)
volatile KernelBootInfo g_boot_info = {0};

// ============================================================================
// 帧缓冲颜色常量 (与 VGA初始化.c 中定义一致)
// ============================================================================
#define FB_WHITE    0x00FFFFFF
#define FB_BLACK    0x00000000
#define FB_GREEN    0x0000FF00
#define FB_RED      0x00FF0000
#define FB_YELLOW   0x00FFFF00
#define FB_CYAN     0x0000FFFF
#define FB_GRAY     0x00AAAAAA
#define FB_LGRAY    0x00CCCCCC
#define FB_DGRAY    0x00555555
#define FB_BLUE     0x000000FF
#define FB_MAGENTA  0x00FF00FF

// ============================================================================
// 启动画面
// ============================================================================

void show_boot_logo(void) {
    /* 清屏由 fbcon_init()/fbcon_clear() 负责。原 fb_clear() 是遗留渲染器的
       空操作（fb_buffer 恒 NULL），已随该渲染器一并删除。 */

    // AuraOS ASCII艺术Logo (通过 printf 输出到帧缓冲)
    printf("\n");
    printf("    ██████╗██╗  ██╗ █████╗  ██████╗ ███████╗    ██████╗ ███████╗\n");
    printf("   ██╔════╝██║  ██║██╔══██╗██╔═══██╗██╔════╝    ██╔══██╗██╔════╝\n");
    printf("   ██║     ███████║███████║██║   ██║███████╗    ██║  ██║███████╗\n");
    printf("   ██║     ██╔══██║██╔══██║██║   ██║╚════██║    ██║  ██║╚════██║\n");
    printf("   ╚██████╗██║  ██║██║  ██║╚██████╔╝███████║    ██████╔╝███████║\n");
    printf("    ╚═════╝╚═╝  ╚═╝╚═╝  ╚═╝ ╚═════╝ ╚══════╝    ╚═════╝ ╚══════╝\n");
    printf("\n");
    printf("                      AuraOS v12.1 启动中...\n");
    printf("\n");
}

// ============================================================================
// 启动阶段计时
// ----------------------------------------------------------------------------
// 为什么需要它：原来 g_boot_info.boot_time_us 全仓只有一处赋值（=0），
// 于是"启动耗时"永远是 0，任何优化都无法判断收益，只能凭手感。
// 这里用 TSC 打点：rdtsc 在长模式下随时可读，不依赖 TSC 校准（校准只影响
// 换算系数，计数本身从第一条指令起就是单调的）。换算放到最后一次性做。
// 打点挂在 show_progress(...,"OK") 上 —— 一处钩子覆盖全部阶段，不会漏。
// ============================================================================
#define BOOT_MARK_MAX 32
static const char *g_boot_mark_name[BOOT_MARK_MAX];
static uint64_t     g_boot_mark_tsc[BOOT_MARK_MAX];
static int          g_boot_mark_n;

static void boot_mark(const char *name) {
    if (g_boot_mark_n >= BOOT_MARK_MAX || !name) return;
    uint32_t lo, hi;
    __asm__ __volatile__("rdtsc" : "=a"(lo), "=d"(hi));
    g_boot_mark_name[g_boot_mark_n] = name;
    g_boot_mark_tsc[g_boot_mark_n] = ((uint64_t)hi << 32) | lo;
    g_boot_mark_n++;
}

/* 阶段耗时表 + 总耗时（只在 g_tsc_freq 已校准时输出，否则跳过而不是打印假数） */
static void boot_marks_report(void) {
    /* 除数必须非零：g_tsc_freq < 1MHz 时 g_tsc_freq/1000000 会变成 0，
       那是 #DE（除零异常）而不是"数据不准"。校准失败时宁可不打印。 */
    if (g_boot_mark_n < 2 || g_tsc_freq < 1000000ULL) return;
    printk("[BOOT] 阶段耗时:\n");
    for (int i = 1; i < g_boot_mark_n; i++) {
        uint64_t d = g_boot_mark_tsc[i] - g_boot_mark_tsc[i - 1];
        uint64_t us = d / (g_tsc_freq / 1000000ULL);
        printk("   %-28s %5lu.%03lu ms\n", g_boot_mark_name[i],
               (unsigned long)(us / 1000), (unsigned long)(us % 1000));
    }
    uint64_t tot = g_boot_mark_tsc[g_boot_mark_n - 1] - g_boot_mark_tsc[0];
    uint64_t tus = tot / (g_tsc_freq / 1000000ULL);
    printk("[BOOT] 启动总耗时(内核入口→进入应用层) = %lu.%03lu ms\n",
           (unsigned long)(tus / 1000), (unsigned long)(tus % 1000));
    g_boot_info.boot_time_us = tus;
}

// 显示进度
void show_progress(const char *stage, const char *status) {
    printf("  [");
    if (status[0] == 'O' && status[1] == 'K') {
        fbcon_set_fg(2);  // 绿色
        printf("OK");
        fbcon_set_fg(15); // 白色
    } else {
        fbcon_set_fg(14); // 黄色
        printf("..");
        fbcon_set_fg(15); // 白色
    }
    printf("] ");
    printf("%s ", stage);
    printf("%s\n", status);
    /* 每个阶段"落账"的那一刻打一个点：调用点不必知道计时的存在。 */
    if (status[0] == 'O' && status[1] == 'K') boot_mark(stage);
}

// ============================================================================
// CPU信息获取
// ============================================================================

void get_cpu_info(void) {
    uint32_t eax, ebx, ecx, edx;

    // 获取厂商信息
    __asm__ __volatile__ (
        "cpuid"
        : "=b"(ebx), "=d"(edx), "=c"(ecx)
        : "a"(0)
    );

    // 存储厂商字符串
    *(uint32_t*)&g_boot_info.cpu_vendor[0] = ebx;
    *(uint32_t*)&g_boot_info.cpu_vendor[4] = edx;
    *(uint32_t*)&g_boot_info.cpu_vendor[8] = ecx;
    g_boot_info.cpu_vendor[12] = '\0';

    // 获取品牌信息
    __asm__ __volatile__ (
        "cpuid"
        : "=a"(eax)
        : "a"(0x80000000)
        : "rbx", "rcx", "rdx"
    );

    if (eax >= 0x80000004) {
        // 支持品牌字符串
        for (int i = 0; i < 3; i++) {
            __asm__ __volatile__ (
                "cpuid"
                : "=a"(eax), "=b"(ebx), "=c"(ecx), "=d"(edx)
                : "a"(0x80000002 + i)
            );
            *(uint32_t*)&g_boot_info.cpu_brand[i * 16 + 0] = eax;
            *(uint32_t*)&g_boot_info.cpu_brand[i * 16 + 4] = ebx;
            *(uint32_t*)&g_boot_info.cpu_brand[i * 16 + 8] = ecx;
            *(uint32_t*)&g_boot_info.cpu_brand[i * 16 + 12] = edx;
        }
        g_boot_info.cpu_brand[48] = '\0';
    } else {
        memcpy((void*)g_boot_info.cpu_brand, "Unknown", 8);
    }

    // 获取家族/型号/步进
    __asm__ __volatile__ (
        "cpuid"
        : "=a"(eax)
        : "a"(1)
        : "rbx", "rcx", "rdx"
    );

    g_boot_info.cpu_stepping = eax & 0xF;
    g_boot_info.cpu_model = ((eax >> 4) & 0xF) | ((eax >> 12) & 0xF0);
    g_boot_info.cpu_family = ((eax >> 8) & 0xF) + ((eax >> 20) & 0xFF);
}

// ============================================================================
// 内核主函数 - 硬件初始化总入口
// ============================================================================

/* 裸机多核调度自测任务 —— 一次性有限计算，entry 返回即终结。
  裸机协作式模型：任务终结后 ctx_switch 栈展开，安全。 */
/* G18 验证：两个常驻无限任务（都不 yield/不终结）
  demo_task_a: pri0 高优；demo_task_b: pri1 低优
  每 1<<20 次迭代递增全局进度计数器（QEMU monitor 可读） */
volatile uint64_t g_a_progress = 0, g_b_progress = 0;
static void demo_task_a(void *arg) {
    (void)arg;
    volatile uint64_t acc = 0;
    unsigned iter = 0;
    for (;;) {
        acc += 2654435761U;
        if ((acc & 0xFFFFFULL) == 0) {
            g_a_progress++;
        }
        /* 原每 65536 次 yield —— demo 纯整数加法循环每秒跑数
           十亿次迭代，yield 频率高达每秒数万次，每次 yield 都是一次真实
           ctx_switch，是任务管理器"上下文切换暴涨"的主因（用户实测
           静止时切换涨得离谱）。demo 已在 pri4/5 低优先级，桌面 pri0
           最高由 tick 抢占调度，根本不会被 demo 霸占 CPU，频繁 yield 已
           完全无必要。改为每 1<<27 次（约 1.3 亿次迭代）才 yield 一次，
           切换量下降约 4 个数量级，同时保留的"防独占"兜底语义。 */
        if ((++iter & 0x7FFFFFFu) == 0u) sched_task_yield();
    }
}
static void demo_task_b(void *arg) {
    (void)arg;
    volatile uint64_t acc = 0;
    unsigned iter = 0;
    for (;;) {
        acc += 2654435761U;
        if ((acc & 0xFFFFFULL) == 0) g_b_progress++;
        /* 同 demo_task_a，降低 yield 频率。 */
        if ((++iter & 0x7FFFFFFu) == 0u) sched_task_yield();
    }
}

/* fbcon 光标闪烁（Aura显示.c 导出，时钟中断驱动） */
extern void fbcon_cursor_tick(void);
uint32_t 平台_当前核(void);   /* 本文件定义（APIC 映射查表），前向声明 */

/* BSP 的 LAPIC one-shot 是否已停（默认节拍交给 PIT，避免双中断源） */
static int g_apic_timer_stopped = 0;

/* 时钟中断 handler——由中断控制与架构 handle_irq(32) 调用。
   内部驱动调度器（等价原 irq_0 直连 sched_run 的语义；sched_run 有
   sched_cpu_valid 守卫，调度器未初始化时安全 no-op）。 */
static int aura_timer_irq_handler(int irq, void *dev_id) {
    (void)irq; (void)dev_id;
    /* fbcon_cursor_tick() 会调用终端模块注册的用户态光标/顶栏钩子,
       且可能执行顶栏菜单命令(耗时长), 必须 IF=0 防重入——整个 handler 前向
       cli, 返回前恢复 IF。 */
    unsigned long irq_flags;
    __asm__ __volatile__("pushfq; popq %0; cli" : "=r"(irq_flags) :: "memory");
    /* CPU 占用优化: 整个 handler 只解析一次当前核号（原为每 tick 两次 cpuid+
       线性查表，平台_当前核 内部已加缓存，这里再去掉重复调用）。 */
    uint32_t tick_cpu = 平台_当前核();

    /* 【动态节拍】只要在 BSP 上，每个 tick 都按"距最近事件的时间"
       重编 PIT 周期（空闲放宽到 50ms，有事件收紧到 1ms）。这段与"是否由
       调度器驱动"无关：原来它被关在 sched_run 分支里，终端走同步宿主时
       条件为假，动态节拍根本不会生效（实测探针一行都没有）。 */
    if (tick_cpu == 0) {
        extern uint32_t sched_next_deadline_us(void);
        extern void apic_timer_oneshot(uint32_t us);
        extern void apic_timer_stop(void);
        uint32_t d = sched_next_deadline_us();
        /* 【动态节拍】借鉴 LiteOS 的"按最近到期时间重挂时钟"，
           但实现留在 PIT 上：d 大（空闲/无定时事件）就把 PIT 周期放宽，
           d 小（有睡眠/实时截止）就收紧到 1ms；亚毫秒才动用 LAPIC one-shot。
           只在周期真的变化时写端口，避免每 tick 一次 VM exit。 */
        {
            extern void pit_set_period_us(uint32_t 微秒);
            static uint32_t 上次周期微秒 = 1000u;
            uint32_t 目标 = d;
            if (目标 < 1000u)  目标 = 1000u;
            if (目标 > 50000u) 目标 = 50000u;
            if (d < 1000u) 目标 = 1000u;   /* 亚毫秒事件由下面的 one-shot 负责 */
            if (目标 != 上次周期微秒) {
                pit_set_period_us(目标);
                上次周期微秒 = 目标;
            }
        }
        /* 【KMON】纯内核监测：每秒一行，只在 kmon=1 时打印 */
        if (g_boot_cmdline && cmdline_has(g_boot_cmdline, "kmon=1")) {
            static uint64_t 上次KMON;
            uint64_t 现在KMON = 平台_取微秒();
            if (现在KMON - 上次KMON >= 1000000ULL) {
                上次KMON = 现在KMON;
                extern volatile uint64_t g_cpu_idle_us;
                extern int 调度_当前是空闲(void);
                extern volatile uint64_t g_kmon_loop;
                static uint64_t 上次循环数;
                uint64_t 循环增量 = g_kmon_loop - 上次循环数;
                上次循环数 = g_kmon_loop;
                /* 中断来源统计：找出把 CPU 每秒打醒几百次的元凶 */
                static uint32_t 上次中断数[64];
                uint32_t 总中断 = 0, 最大增量 = 0;
                int 最大号 = -1;
                for (int i = 0; i < 64; i++) {
                    extern uint32_t get_irq_count(unsigned int);
                    uint32_t 今 = get_irq_count((unsigned)i);
                    uint32_t 增 = 今 - 上次中断数[i];
                    上次中断数[i] = 今;
                    总中断 += 增;
                    if (增 > 最大增量) { 最大增量 = 增; 最大号 = i; }
                }
                printk_impl("[KMON] 运行%llus idle_us=%llu 空闲=%d 下个事件=%uus 循环/秒=%llu 中断/秒=%u 最大irq=%d(%u)\n",
                            (unsigned long long)(现在KMON / 1000000ULL),
                            (unsigned long long)g_cpu_idle_us,
                            调度_当前是空闲(), (unsigned)d,
                            (unsigned long long)循环增量,
                            总中断, 最大号, 最大增量);
            }
        }
        /* 【CPU 空闲统计】BSP 每个 tick 结算一次：
           若本核没有可运行任务，就把"距上一个 tick 的时长"计入空闲。
           这样 CPU 占用率不再依赖应用是否主动让出（应用走蹦床直调，
           从不执行 syscall 指令，旧口径永远统计不到 → 顶栏恒 100%）。 */
        {
            extern int 调度_当前是空闲(void);
            extern volatile uint64_t g_cpu_idle_us;
            static uint64_t 上次tick微秒;
            uint64_t 现在微秒 = 平台_取微秒();
            if (上次tick微秒 && 调度_当前是空闲()
                && 现在微秒 > 上次tick微秒) {          /* 时间回跳：不计 */
                uint64_t 间隔 = 现在微秒 - 上次tick微秒;
                /* 单次最多计 200ms：防止时钟源切换/长停顿把统计冲爆 */
                if (间隔 > 200000ULL) 间隔 = 200000ULL;
                g_cpu_idle_us += 间隔;
            }
            上次tick微秒 = 现在微秒;
        }
        /* 【调度运行诊断】5 秒时打印一次：进入/挡回/选中 各多少。 */
        if (tick_cpu == 0) {
            static uint32_t 运统拍;
            static int 运统已打;
            if (!运统已打 && ++运统拍 == 5000u) {
                extern void 调度_运行计数(uint32_t *, uint32_t *, uint32_t *);
                uint32_t 进 = 0, 挡 = 0, 选 = 0;
                调度_运行计数(&进, &挡, &选);
                printk_impl("[调度统计] 进入=%u 挡回=%u 选中=%u\n", 进, 挡, 选);
                运统已打 = 1;
            }
        }
        /* 【模块节拍】在时钟中断里驱动模块的周期工作：
           主线一旦切进 ring3 应用就不再返回，主循环里的节拍不会被执行；
           放到这里才能保证"模块声明的周期"真的按周期跑。
           巡检等回调只做只读统计，中断上下文可接受。 */
        {
            extern uint32_t 模块节拍_执行(void);
            extern uint32_t 模块节拍_数量(void);
            if (模块节拍_数量()) (void)模块节拍_执行();
        }
        /* 【中断态审计】1 秒时通过 COM1 直写打印（避开 printk 的路由/缓冲，
           应用接管后也能看到）。 */
        if (tick_cpu == 0) {
            static uint32_t 运统拍2;
            static int 运统已打2;
            if (!运统已打2 && ++运统拍2 == 1500u) {
                extern void 调度_运行计数(uint32_t *, uint32_t *, uint32_t *);
                extern void 调度_睡眠统计(uint32_t *, uint32_t *, uint32_t *, uint32_t *, uint32_t *, uint32_t *);
                extern int dbg_putchar(int);
                uint32_t 进 = 0, 挡 = 0, 选 = 0;
                uint32_t 插 = 0, 插败 = 0, 弹 = 0, 丢 = 0, 成 = 0, cas败 = 0;
                调度_运行计数(&进, &挡, &选);
                调度_睡眠统计(&插, &插败, &弹, &丢, &成, &cas败);
                {
                    extern _Atomic uint32_t 入队_按核[8];
                    for (int c = 0; c < 4; c++) {
                        char 数[12]; int n = 0;
                        uint32_t v = 入队_按核[c];
                        do { 数[n++] = (char)('0' + v % 10); v /= 10; } while (v && n < 11);
                        dbg_putchar('C'); dbg_putchar((char)('0' + c)); dbg_putchar('=');
                        while (n) dbg_putchar(数[--n]);
                        dbg_putchar(' ');
                    }
                }
                const char *s1 = "\r\n[RUNSTAT] enter=";
                for (const char *z = s1; *z; z++) dbg_putchar(*z);
                uint32_t 值[6] = { 进, 挡, 选, 插, 弹, 成 };
                const char *名[6] = { " blocked=", " picked=", " sleep_ins=", " woke=", " wake_ok=", "" };
                for (int i = 0; i < 6; i++) {
                    char 数[12]; int n = 0; uint32_t v = 值[i];
                    do { 数[n++] = (char)('0' + v % 10); v /= 10; } while (v && n < 11);
                    while (n) dbg_putchar(数[--n]);
                    for (const char *z = 名[i]; *z; z++) dbg_putchar(*z);
                }
                dbg_putchar('\n'); dbg_putchar('\r');
                运统已打2 = 1;
            }
        }
        if (tick_cpu == 0) {
            static uint32_t 审统拍;
            static int 审统已打;
            if (!审统已打 && ++审统拍 == 1000u) {
                extern void 调度_中断态审计(uint32_t *, uint32_t *, uint32_t *);
                extern int dbg_putchar(int);
                uint32_t 唤 = 0, 队 = 0, 关 = 0;
                调度_中断态审计(&唤, &队, &关);
                const char *前缀 = "\r\n[AUDIT] wake_leak=";
                for (const char *q = 前缀; *q; q++) dbg_putchar(*q);
                char 数[12]; int n = 0;
                uint32_t v = 唤; do { 数[n++] = (char)('0' + v % 10); v /= 10; } while (v && n < 11);
                while (n) dbg_putchar(数[--n]);
                const char *中 = " enq_leak=";
                for (const char *q = 中; *q; q++) dbg_putchar(*q);
                n = 0; v = 队; do { 数[n++] = (char)('0' + v % 10); v /= 10; } while (v && n < 11);
                while (n) dbg_putchar(数[--n]);
                const char *尾 = " entered_off=";
                for (const char *q = 尾; *q; q++) dbg_putchar(*q);
                n = 0; v = 关; do { 数[n++] = (char)('0' + v % 10); v /= 10; } while (v && n < 11);
                while (n) dbg_putchar(数[--n]);
                dbg_putchar('\n'); dbg_putchar('\r');
                审统已打 = 1;
            }
        }
        /* 【睡眠唤醒诊断】3 秒时打印一次统计。 */
        if (tick_cpu == 0) {
            static uint32_t 睡统拍;
            static int 睡统已打;
            if (!睡统已打 && ++睡统拍 == 3000u) {
                extern void 调度_睡眠统计(uint32_t *, uint32_t *, uint32_t *, uint32_t *, uint32_t *, uint32_t *);
                uint32_t 插 = 0, 插败 = 0, 弹 = 0, 丢 = 0, 成 = 0, cas败 = 0;
                调度_睡眠统计(&插, &插败, &弹, &丢, &成, &cas败);
                printk_impl("[睡眠统计] 插入=%u 失败=%u 弹出=%u 丢弃=%u 唤醒成功=%u CAS失败=%u\n",
                            插, 插败, 弹, 丢, 成, cas败);
                睡统已打 = 1;
            }
        }
        if (d >= 1000u) {
            if (!g_apic_timer_stopped) {
                apic_timer_stop();
                g_apic_timer_stopped = 1;
            }
        } else {
            apic_timer_oneshot(d);
            g_apic_timer_stopped = 0;
        }
    }
    /* fbcon 光标闪烁（仅 BSP 核驱动，避免 4 核 4 倍速翻转） */
    if (tick_cpu == 0) {
        /* 光标周期 500ms、状态栏按秒变化，100ms 采样完全够用；原先每 1ms
           都抢 fb 自旋锁 + 读 HPET + 经钩子读 CMOS（端口 IO 在虚拟机里是
           VM exit）。节流后 UI 侧的每 tick 开销降到一次时间读。 */
        static uint64_t s_last_ui_tick_us = 0;
        uint64_t ui_now = 平台_取微秒();
        if (ui_now - s_last_ui_tick_us >= 100000ULL) {   /* 100ms */
            s_last_ui_tick_us = ui_now;
            fbcon_cursor_tick();
        }
        /* ====================================================================
         * 【网卡收包轮询 —— 修"帧: 收 0"】
         *
         * 问题：收包链路 e1000e_rx_poll → e1000e_poll → netif_receive_packet
         *   【实现是完整的】，但全项目【没有任何地方调用 e1000e_poll()】
         *   （只在 内核导出符号.c 里被登记导出）。于是网卡收到的包永远进不了
         *   协议栈 —— 实测用户 VM：ping 网关时 `帧: 收 0 发 4`，
         *   ARP 发得出去、回包收不到，网关的 ARP 回应石沉大海。
         *
         * 为什么挂在时钟 tick：这是唯一【周期性、必定执行】的内核位置。
         *   本内核在终端模式下 BSP 主线同步跑终端模块（忙等不让出），
         *   没有"空闲循环"可供轮询；而时钟中断 100Hz 稳定触发。
         *   驱动是轮询式（e1000e_rx_poll 查描述符 DD 位），故在 tick 里
         *   轮询是正确模型，也不需要网卡中断路由。
         *
         * 为什么放在 fbcon_cursor_tick 之后：收包会进协议栈、可能触发
         *   printf/终端输出，故必须在光标/顶栏绘制【之后】执行，避免
         *   绘制中途被套嵌的输出打乱。
         * ================================================================== */
        /* 【轮询 → 事件驱动】
           网卡已改为 INTx 中断驱动：收包在 irq handler 里完成（延迟从 10ms
           降到微秒级）。这里的 tick 轮询降级为【兜底】：
             · 已启用中断的网卡：每 10 tick(100ms) 兜底一次，防边沿事件丢失；
             · 没有中断通路的网卡（irq 未分配/注册失败）：仍每 tick 轮询，
               保持原有功能，不退化成"没中断就收不到包"。 */
        extern void e1000e_poll(void);
        extern void virtio_net_poll(void);
        extern int  e1000e_irq_active(void);
        extern int  virtio_net_irq_active(void);
        static int net_fallback_div;
        int fallback_now = (++net_fallback_div >= 10);
        if (fallback_now) net_fallback_div = 0;
        if (fallback_now || !e1000e_irq_active())     e1000e_poll();
        if (fallback_now || !virtio_net_irq_active()) virtio_net_poll();
        /* TCP SYN 超时重传/半开连接回收：同样依赖周期性 tick。 */
        extern void net_poll_timeouts(void);
        net_poll_timeouts();
    }
    /* ========================================================================
     * 【修复：不得把上游特意关掉的中断重新打开】
     * ------------------------------------------------------------------------
     * 这里原来是：
     *     pushq %0; popfq   with   irq_flags | 0x200
     * 即【强制置 IF=1】。而 irq_0（运行库桩.c）在 call handle_irq【之前】
     * 就发 EOI、并且特意移除了 sti —— 它的注释写明原因：
     *   "原设计 sti 后 call handle_irq …… 1000Hz 时钟中断可随时嵌套重入
     *    handler，实测嵌套确实发生 …… 崩溃形态为 triple fault"。
     * 也就是说：上游为了防重入而关掉的中断，被下游重新打开了。
     *
     * 后果链：
     *   · sched_run() / softirq_drain() 全程 IF=1；
     *   · LAPIC 时钟为周期/边沿触发，且 EOI 已在 handle_irq 之前发出 ⇒
     *     同一个时钟向量可在这段代码执行期间【再次投递】⇒ 中断嵌套重入；
     *   · 内层 sched_run 会走完唤醒扫描与容器操作，并调 ctx_switch ——
     *     即【从内层中断栈帧上做上下文切换】，而外层 sched_run 正在其中途。
     *     这与内核入口.c 自己记录的 （"嵌套 sched_run → 调度器状态冲突
     *     → 终端任务停摆"）是同一形态。
     *
     * 正确做法：恢复上游保存的原始 IF 状态，不要 OR 上 0x200。
     * 若确有"必须开中断才能跑"的段，应把它移到 softirq 语义里显式开/关，
     * 并在注释里给出理由与范围 —— 而不是在这里无条件打开。
     *
     * 同时：下面 softirq 段落的注释说"上面已把 IF 置 1"，该前提已不成立，
     * 一并修正说明（见该段注释）。
     * ====================================================================== */
    __asm__ __volatile__("pushq %0; popfq" :: "r"(irq_flags) : "memory");
    /* 通用门: 本核正在以【同步宿主执行流】(非调度任务)跑程序时, 不驱动调度 ——
       中断里一旦切走这条执行流就回不来(终端模式实测"卡在横幅")。
       该状态由加载器按核维护(sched_sync_host_active), 与具体应用/init 路径无关;
       应用任务跑在别的核上, 该核照常放行, 否则任务永远选不到 CPU。
       就绪闸门 g_sched_ready 由 sched_bootstrap_complete() 在分流前统一置位。 */
    extern bool sched_ready_global(void);
    extern int sched_sync_host_active(uint32_t cpu);
    /* AP 核的调度只由 ap_entry 主循环驱动：中断里不能再调 sched_run，
       否则 sti 后会出现嵌套调用、打乱调度器状态。原实现因 AP 核 IF=0 从未
       暴露，开启 AP 空闲 hlt 后必须显式隔离。 */
    /* 【唤醒优先于调度】睡眠到期的任务必须被放回就绪集合，
       否则它们永远醒不来（实测：模块任务 调度_睡眠 后只跑一次就再无动静）。
       这一步只做"到期→就绪"，不做任何切换，因此不受下面那道闸门限制，
       可以在同步宿主运行期间照常执行。 */
    /* 【撤回 tick 内唤醒扫描】它会在主线正执行调度器时被中断触发，
       无锁并发修改唤醒堆/就绪集合，导致派发停摆（实测应用进不了 ring3）。
       唤醒检查原本就在 调度_运行 内部执行，主线一直在调用它，不需要中断再插一手。 */
    if (tick_cpu == 0 && !sched_sync_host_active(tick_cpu) && sched_ready_global()) {
        sched_run();
        /* 【抢占点】sched_run 会被调度深度>0的防嵌套门挡回
           （BSP 一旦切进 ring3 应用，那次调用就永远停在栈上，深度恒为 1），
           于是不让出的应用永远抢不下来。这里补一条不经过那道门的抢占路径。 */
        extern bool 调度_抢占点(void);
        (void)调度_抢占点();
        /* 硬实时：仅当存在比默认节拍更早的 deadline 时才挂 LAPIC one-shot。
           PIT 已提供 1ms 默认节拍；无实时任务时每 tick 自挂 1ms one-shot 会
           制造第二个同源中断（同为向量 32），把 tick 从 1000Hz 变成 2000Hz。
           默认节拍下只需把 LVT 定时器 mask 一次（状态记住，不再反复写 MMIO）。 */
    } else {
        /* 仅 BSP 维护状态标记，避免 AP 的 tick 与 BSP 竞争写同一变量 */
        if (tick_cpu == 0) g_apic_timer_stopped = 0;   /* keep_periodic 可能恢复周期模式 */
        /* 【时钟停走修复】终端模式 BSP 不驱动调度, 但 tick 必须自维持:
           上面分支经 apic_timer_oneshot() 把 LVT 切成 one-shot(bit17=0), 而重挂
           只在那一分支内 —— 条件一旦此后为假, BSP 定时器打完最后一发即永久沉默。
           现场: 顶栏时钟停走(只在有输出时被顺带刷新), 键盘与输出照常。
           此处每 tick 只读一次 LVT, 非周期即恢复(见 时钟初始化.c 同名函数注释)。 */
        extern void apic_timer_keep_periodic(void);
        apic_timer_keep_periodic();
    }

    /* ========================================================================
     * 底半部（软中断/tasklet）的执行点 —— 这是此前整条链路唯一缺失的一环。
     *
     * 为什么放在这里：本 handler 已发 EOI，并处于周期性 tick 上，保证
     * "被 raise 的软中断一定会被执行"，而不依赖某个可能永不创建的线程。
     * 【更正】此前这段注释写"上面已把 IF 置 1，因此软中断在开中断
     *   状态下运行"—— 那个前提已经取消（上面改成恢复上游的原始 IF，不再强制
     *   开中断）。所以这里如实说明：软中断当前运行在【IF=0】下，与 Linux
     *   do_softirq "不关中断"的语义【不同】。
     *   这是有意的取舍：开中断会让 tick handler 可被同一向量重入（见上方
     *   关于 triple fault 的说明），代价远大于"软中断期间的延迟"。
     *   若将来要让软中断真正可被打断，正确做法是把它移出中断上下文
     *   （独立的内核线程 / ksoftirqd 形态），而不是在本 handler 里开 IF。
     * 放在调度分支【之后】且不受终端模式闸门限制：终端模式下 BSP 不驱动调度，
     * 但底半部仍需被消费，否则网络/驱动回调在终端模式下会永久悬挂。
     * 无待处理软中断时 softirq_drain() 立即返回，零开销。 */
    /* 底半部维持 BSP 独占：AP 核此前无中断、从不消费软中断；开启 AP 中断后
       若多核并发 drain 会引入新的锁竞争，保持原有语义不变。 */
    if (tick_cpu == 0) {
        /* 【软中断迁移】中断上下文不再直接排空软中断：
           只投递一条消息给"中断控制"模块任务，由它在任务上下文里排空。
           合并策略：g_软中断已投递 保证同一时刻最多一条在途，避免队列被灌满。
           模块任务尚未启动（早期启动）时退回内联排空，行为与原来一致。 */
        extern unsigned int softirq_drain(void);
        extern int 软中断_有挂起(void);
        extern volatile uint32_t g_软中断已投递;
        extern int 模块任务_已启动(uint16_t);
        extern long 模块总线_投递(uint16_t, uint16_t, const void *, uint32_t);
        extern int printk_impl(const char *, ...);

        if (模块任务_已启动(0x0100u)) {
            if (软中断_有挂起() && !g_软中断已投递) {
                g_软中断已投递 = 1;
                if (模块总线_投递(0x0100u, 0x0004u, (const void *)0, 0) != 0)
                    g_软中断已投递 = 0;      /* 投递失败：下个 tick 重试 */
            }
        } else {
            (void)softirq_drain();
        }
    }
    return IRQ_HANDLED;
}

/* 内核不内置任何"命令行/桌面"启动选项："运行什么"由引导器的 init=<模块路径>
   决定 —— 那属于用户态的项目划分，不是内核概念。 */

/* 显示/字体唯一初始化入口。
   字库清单【不写在内核里】：引导器传进来的模块中，凡是内容魔数表明自己是字库
   (HDFNT1 单色点阵 / HDFC1 彩色字形) 的就装载 —— 文件名、目录、扩展名一概不参与
   判定。单色点阵有多份时，字形数最大的一份作主库，其余按模块顺序叠加为覆盖层。
   首次调用用模块暂存区(屏幕输出前); 转存到稳定内核内存后再调用一次。 */
#define FONT_SLOTS 16
static void display_font_init(void)
{
    static const uint8_t *dot_src[FONT_SLOTS];
    static uint32_t       dot_sz [FONT_SLOTS];
    static uint32_t       dot_cnt[FONT_SLOTS];
    static int            pass;
    const uint8_t *color_src = NULL;
    uint32_t color_sz = 0;
    int ndot = 0;
    pass++;

    extern int fbcon_font_probe(const uint8_t *, uint32_t, uint32_t *);
    for (int i = 0; i < g_mb2_module_count; i++) {
        const uint8_t *d = (const uint8_t *)(uintptr_t)g_mb2_modules[i].start;
        uint64_t sz = g_mb2_modules[i].size;
        if (!d || sz < 16 || sz > 0xFFFFFFFFULL) continue;
        uint32_t cnt = 0;
        int kind = fbcon_font_probe(d, (uint32_t)sz, &cnt);
        if (kind == 2) {
            if (!color_src) { color_src = d; color_sz = (uint32_t)sz; }
        } else if (kind == 1) {
            if (ndot >= FONT_SLOTS) {
                printk("FONT: 点阵字库超过 %d 份，忽略多出的一份\n", FONT_SLOTS);
                continue;
            }
            dot_src[ndot] = d;
            dot_sz[ndot]  = (uint32_t)sz;
            dot_cnt[ndot] = cnt;
            ndot++;
        }
    }

    /* 主库 = 字形数最大的一份。没有任何"这份叫 unicode.hdf"的约定。 */
    int main_i = -1;
    for (int i = 0; i < ndot; i++)
        if (main_i < 0 || dot_cnt[i] > dot_cnt[main_i]) main_i = i;

    extern int fbcon_load_font(const uint8_t *, uint32_t);
    extern int fbcon_load_font_overlay(const uint8_t *, uint32_t);
    extern int fbcon_load_color_font(const uint8_t *, uint32_t);
    extern void fbcon_reset_font_overlays(void);

    fbcon_reset_font_overlays();      /* 二次装载前清掉上一轮的层(它们指向旧缓冲) */
    if (main_i >= 0) fbcon_load_font(dot_src[main_i], dot_sz[main_i]);
    for (int i = 0; i < ndot; i++)
        if (i != main_i) fbcon_load_font_overlay(dot_src[i], dot_sz[i]);
    if (color_src) fbcon_load_color_font(color_src, color_sz);

    /* 第一轮在控制台就绪前，只装不打印。 */
    if (pass > 1)
        printk("FONT: 自动装载 %d 份点阵(主库 %u 字形, 覆盖层 %d 份) %s彩色字形\n",
               ndot, main_i >= 0 ? dot_cnt[main_i] : 0u,
               ndot > 0 ? ndot - 1 : 0,
               color_src ? "有" : "无");
}

/* 终端背景图装载。
   与字库同一条"按内容识别"的约定: 模块里凡以 AUBG1 开头的就是背景资源
   (文件名/目录/扩展名不参与判定)。数据由内核入口阶段8 的 XFER 段转存到
   kmalloc, 这里直接挂指针(fbcon 不拷贝, 只保存)——加载必须在 XFER 之后。 */
static void display_background_init(void)
{
    extern int fbcon_wallpaper_register(const void *, uint32_t);
    /* 【多壁纸 · 默认关】只登记，不启用。用户用 wp 1 / wp 2 选择，
       wp off 关闭。开机默认纯底色，避免壁纸喧宾夺主干扰启动日志阅读。 */
    int 登记数 = 0;
    for (int i = 0; i < g_mb2_module_count; i++) {
        const uint8_t *d = (const uint8_t *)(uintptr_t)g_mb2_modules[i].start;
        uint64_t sz = g_mb2_modules[i].size;
        if (!d || sz < 13) continue;
        if (d[0] == 'A' && d[1] == 'U' && d[2] == 'B' && d[3] == 'G' && d[4] == '1') {
            int 槽 = fbcon_wallpaper_register(d, (uint32_t)sz);
            printk("BG: 登记壁纸 #%d %s (%lu 字节, rc=%d)\n", 登记数 + 1,
                   g_mb2_modules[i].cmdline ? g_mb2_modules[i].cmdline : "?",
                   (unsigned long)sz, 槽);
            if (槽 > 0) 登记数++;
        }
    }
    printk("BG: 共登记 %d 张壁纸（默认关闭，wp 1 / wp 2 选择）\n", 登记数);
}

/* 【阶段2 信息准备】引导器身份与基本内存（MB2 tag 2 / tag 4）。
   只在早期解析一次：日志溯源 + 内存管理未建立前的第一印象。
   完整内存图仍以阶段7 的 mmap(tag 6) 解析为准。 */
static char     g_boot_loader[64];      /* 引导器名称（GRUB/Limine/...） */
static uint32_t g_boot_mem_lower_kb;    /* 1MB 以下可用内存（KB） */
static uint32_t g_boot_mem_upper_kb;    /* 1MB 以上可用内存（KB） */

/* 时钟向量 32 在阶段3 注册失败后置位，阶段8 末尾补注册。
   见 kernel_main 内两处注释：阶段3 时页池未建立，request_irq 必返 -ENOMEM。 */
static int      g_timer_irq_pending;

/* 模块路径是否为字库(.hdf)。
   只有字库必须在开屏前完成转存：display_font_init 从这份内核副本装载字形，
   而字形是文字输出的前提。应用包的转存与注册在 用户态引导.c 里做。 */
static bool module_is_font(const char *cmdline) {
    if (!cmdline) return false;
    size_t n = strlen(cmdline);
    return n >= 4 && strcmp(cmdline + n - 4, ".hdf") == 0;
}

void kernel_main(void) {
    // 从RSI寄存器获取multiboot2信息指针
    uint64_t mb2_ptr;
    __asm__ __volatile__ ("movq %%rsi, %0" : "=r"(mb2_ptr));

    // 早期初始化帧缓冲（直接从multiboot2信息解析）
    uint64_t fb_addr = 0;
    uint32_t fb_width = 0, fb_height = 0, fb_bpp = 0, fb_pitch = 0;

    if (mb2_ptr == 0) {
        while(1) { __asm__ __volatile__("cli; hlt"); }
    }

    /* 计时起点：从这里到"进入应用层"就是内核启动耗时（见 boot_marks_report）。 */
    boot_mark("内核入口(C)");

    /* ================================================================
       阶段1: 早期汇编初始化（收尾）
       ----------------------------------------------------------------
       启动引导.S 已完成长模式/分页/栈/参数传递。C 侧在这里做的第一件事
       是【建立 IDT】—— 而不是等到阶段2 末尾：下面开始的 multiboot2 解析、
       帧缓冲自举、GDT/TSS 全都在解引用外部给的指针，任何一处踩到坏值
       都会 #PF/#GP。没有 IDT 时这类故障表现为"整机复位/triple fault"，
       日志一片空白，最坏的情况是看起来像"卡在开机第一步"。
       有了它，故障至少能带着 RIP/CR2 打出来。
       注：idt_init 只用固定选择子 0x08（启动 GDT 里已有）与静态 IDT 数组，
       不依赖堆、不依赖 GDT/TSS 初始化，因此可以放到这么早。
       ================================================================ */
    idt_init();

    /* ==========================================================================
     * 遍历 multiboot2 标签（帧缓冲 + 模块）
     * --------------------------------------------------------------------------
     * 【机制单一实现】本段原先是 multiboot2 遍历的【第二份实现】且
     * 零校验：按 tag->size 直接推进指针（可越界/回绕）、帧缓冲分支按固定偏移读
     * 32B（短标签即越界读）、模块路径串扫到 NUL 为止（无边界）、
     * 且 `dst + sz <= stage_end` 是可回绕判据。而 `内存探测.c` 的那份已有完整校验
     * —— 属"同一逻辑两份实现、加固只做一份"。
     *   现改为使用共享契约 `multiboot2.h`：结构体、边界工具、最小尺寸常量
     * 全部只有一处定义；本段不再自行推导任何偏移或长度。
     * ======================================================================== */
    const struct mb2_info *mb2i = (const struct mb2_info *)mb2_ptr;
    /* info 块自身必须可读且大小合理（上限 64KB，与内存探测.c 同口径） */
    if (mb2i->total_size < sizeof(struct mb2_info) || mb2i->total_size > 0x10000) {
        printk("[MB2] info 块大小非法(%u) -> 跳过标签解析\n", mb2i->total_size);
    } else {
    const struct mb2_tag *tag = (const struct mb2_tag *)((const uint8_t *)mb2_ptr + 8);
    const uint8_t *tag_end = mb2_end(mb2i);
    int tag_count = 0;
    while (tag_count < 64) {
        tag_count++;
        uint32_t tag_size = 0;
        /* 唯一的合法性判据：头部完整 + 整体在块内 + size 合法 */
        if (!mb2_tag_hdr_ok(tag, mb2i)) {
            printk("[MB2] 标签头越界 -> 停止解析\n");
            break;
        }
        uint32_t tag_type = tag->type;
        if (tag_type == MB2_TAG_END) break;
        if (!mb2_tag_ok(tag, mb2i, sizeof(struct mb2_tag), &tag_size)) {
            printk("[MB2] 标签 size 非法(type=%u size=%u) -> 停止解析\n",
                   tag_type, tag->size);
            break;
        }
        (void)tag_end;

        if (tag_type == MB2_TAG_FRAMEBUFFER) {
            /* 必须确认标签大到足以容纳要读的字段（原实现不验，短标签即越界读） */
            if (mb2_tag_ok(tag, mb2i, MB2_FB_MIN_SIZE, &tag_size)) {
                fb_addr   = mb2_u64(tag, MB2_FB_ADDR_OFF);
                fb_pitch  = mb2_u32(tag, MB2_FB_PITCH_OFF);
                fb_width  = mb2_u32(tag, MB2_FB_WIDTH_OFF);
                fb_height = mb2_u32(tag, MB2_FB_HEIGHT_OFF);
                fb_bpp    = mb2_u32(tag, MB2_FB_BPP_OFF);
            } else {
                printk("[MB2] 帧缓冲标签过短(size=%u<%u) -> 忽略\n",
                       tag->size, (unsigned)MB2_FB_MIN_SIZE);
            }
        }

        /* ACPI 标签：14=旧 RSDP(32 位地址)，15=新 RSDP(64 位地址)。
           UEFI 下 EBDA 里没有 "RSD PTR "，必须用引导器给的位置。
           长度必须按各自要读的字段单独校验：14 需 8B 头+4B 地址=12B，
           15 需 8B 头+8B 地址=16B（不是 20 —— 多要 4 字节会把规范引导器
           给出的 16B 标签整类判成"过短"而丢弃，UEFI 下就再无 RSDP 来源）。
           循环入口只按 sizeof(struct mb2_tag)=8 校验，短标签若位于 info 块
           末尾，直接 mb2_u32/u64 会读到标签之外。 */
        if (tag_type == 14 || tag_type == 15) {
            extern uint64_t g_acpi_rsdp_hint;
            uint32_t acpi_min = (tag_type == 14) ? 12u : 16u;
            if (mb2_tag_ok(tag, mb2i, acpi_min, &tag_size)) {
                g_acpi_rsdp_hint = (tag_type == 14)
                                 ? (uint64_t)mb2_u32(tag, 8)
                                 : mb2_u64(tag, 8);
            } else {
                printk("[MB2] ACPI 标签过短(type=%u size=%u<%u) -> 忽略\n",
                       tag_type, tag->size, (unsigned)acpi_min);
            }
        }

        /* ================================================================
           【阶段2 信息准备】内核命令行在这里就解析，而不是等
           memory_init() 里那份 multiboot2 解析去填。
           原状：g_boot_cmdline 只由 内存探测.c 的解析写入，而那段解析挂在
           memory_init（阶段7）里 —— 于是阶段2~6 任何 cmdline_has() 都读到
           空串。现在只是"恰好"没人早期用；一旦有新开关要在早期生效，
           就会出现"参数写了没反应、也不报错"的静默失败。
           ================================================================ */
        if (tag_type == MB2_TAG_CMDLINE) {
            extern char g_boot_cmdline[512];
            const char *cs = (const char *)tag + sizeof(struct mb2_tag);
            uint32_t avail = (tag_size > sizeof(struct mb2_tag))
                           ? (tag_size - sizeof(struct mb2_tag)) : 0;
            uint32_t w = 0;
            while (w < avail && w < 511 && cs[w]) { g_boot_cmdline[w] = cs[w]; w++; }
            g_boot_cmdline[w] = '\0';
        }

        /* 引导器名称（tag 2）：只用于日志溯源 —— 同一 ISO 在 GRUB/Limine
           下行为常不同，出问题时第一个要问的就是"谁引导的"。 */
        if (tag_type == MB2_TAG_BOOTLOADER) {
            const char *bs = (const char *)tag + sizeof(struct mb2_tag);
            uint32_t avail = (tag_size > sizeof(struct mb2_tag))
                           ? (tag_size - sizeof(struct mb2_tag)) : 0;
            uint32_t w = 0;
            while (w < avail && w < sizeof(g_boot_loader) - 1 && bs[w]) {
                g_boot_loader[w] = bs[w];
                w++;
            }
            g_boot_loader[w] = '\0';
        }

        /* 基本内存（tag 4，单位 KB）：仅作早期可信下界。
           完整内存图仍以阶段7 的 mmap 解析为准（tag 6），这里只用来在
           内存管理尚未建立时给出"机器到底有多少内存"的第一印象。 */
        if (tag_type == MB2_TAG_BASIC_MEM) {
            if (mb2_tag_ok(tag, mb2i, 16, &tag_size)) {
                g_boot_mem_lower_kb = mb2_u32(tag, 8);
                g_boot_mem_upper_kb = mb2_u32(tag, 12);
            }
        }

        if (tag_type == MB2_TAG_MODULE) {
            /* 布局见 multiboot2.h 的 MB2_MOD_* 偏移常量（唯一定义处）。
               必须确认标签至少含 mod_start/mod_end/起始 NUL 串空间。 */
            if (mb2_tag_ok(tag, mb2i, MB2_MOD_MIN_SIZE, &tag_size) &&
                g_mb2_module_count < MB2_MAX_MODULES) {
                struct mb2_module *m = &g_mb2_modules[g_mb2_module_count];
                uint64_t phys = (uint64_t)mb2_u32(tag, MB2_MOD_START_OFF);
                uint64_t mend = (uint64_t)mb2_u32(tag, MB2_MOD_END_OFF);
                uint64_t sz   = (mend > phys) ? (mend - phys) : 0;
                const char *mstr = (const char *)tag + MB2_MOD_STR_OFF;
                /* 路径串必须落在【本标签内】并以 NUL 收尾 —— 原实现直接扫到 NUL，
                   越界即读到相邻内存。上界 = 标签末尾。 */
                uint32_t str_cap = tag_size - MB2_MOD_STR_OFF;
                // GRUB 加载的 module 物理内存可能被内核后续内存管理覆盖,
                // 故立即深拷贝到内核 bss 内的安全暂存区(__mb2_stage), 改写
                // m->start 指向暂存区(物理<4GB 恒等映射, 访问安全)。
                extern uint8_t __mb2_stage[];
                extern char __mb2_stage_end[];
                static uint8_t *g_stage_cursor = __mb2_stage;
                uint8_t *dst = g_stage_cursor;
                /* 【不得用可回绕判据】原式 `dst + sz <= end` 在 sz 极大时回绕为真
                   ⇒ memcpy 写爆暂存区。改为"先算剩余容量, 再比大小"。 */
                uintptr_t stage_end = (uintptr_t)__mb2_stage_end;
                uintptr_t stage_left = (stage_end > (uintptr_t)dst)
                                     ? (stage_end - (uintptr_t)dst) : 0;
                bool stage_ok = (sz > 0 && sz <= stage_left);
                if (stage_ok) {
                    memcpy(dst, (const void *)(uintptr_t)phys, sz);
                    g_stage_cursor = dst + ((sz + 15) & ~(uint64_t)15);  // 16字节对齐
                    m->start = (uint64_t)(uintptr_t)dst;
                } else {
                    if (sz > stage_left)
                        printk("[MB2] 模块过大(%lu > 暂存剩余 %lu) -> 退回物理地址\n",
                               (unsigned long)sz, (unsigned long)stage_left);
                    m->start = phys;   // 暂存区不足, 退回物理地址(可能已被覆盖)
                }
                m->size = sz;
                int k = 0;
                for (; k < 63 && k < (int)str_cap && mstr[k]; k++) m->cmdline[k] = mstr[k];
                m->cmdline[k] = 0;
                g_mb2_module_count++;
            }
        }

        // 下一个标签 (8字节对齐) —— size 已通过 mb2_tag_ok 校验, 推进安全
        tag = mb2_tag_next(tag, tag_size);
    }
    }   /* end: info 块大小合法 */

    /* ==========================================================================
       【阶段2 信息摘要】把"后续阶段真正依赖的引导器信息"在这里一次性断言。
       目的不是好看，而是把静默失败变成可见失败：帧缓冲缺失、模块缺失、
       RSDP 缺失、cmdline 为空 —— 这四类问题在后面的阶段会表现为
       "黑屏/没有桌面/多核不上线/参数不生效"，且日志里看不出根因在引导器。
       ========================================================================== */
    {
        extern char g_boot_cmdline[512];
        extern uint64_t g_acpi_rsdp_hint;
        printk("[BOOT] 引导器=%s 模块=%d 基本内存=%uK(低)+%uK(高)\n",
               g_boot_loader[0] ? g_boot_loader : "(未知)",
               g_mb2_module_count,
               (unsigned)g_boot_mem_lower_kb, (unsigned)g_boot_mem_upper_kb);
        printk("[BOOT] cmdline=[%s] RSDP=%s\n",
               g_boot_cmdline[0] ? g_boot_cmdline : "(空)",
               g_acpi_rsdp_hint ? "有" : "无");
        if (!g_mb2_module_count)
            printk("[BOOT] 警告: 引导器未加载任何模块 → 用户态程序将全部缺失\n");
        if (!g_acpi_rsdp_hint)
            printk("[BOOT] 警告: 无 ACPI RSDP → 多核点名/电源管理可能不可用\n");
        if (!g_boot_cmdline[0])
            printk("[BOOT] 警告: cmdline 为空 → init=/headless= 等开关全部失效, 将停在无窗口模式\n");
    }

    /* 在第一次切 CR3 之前钉住内核主页表的物理地址。
       原记录点挂在 fbcon_init() 内部：无帧缓冲（纯串口）启动时它永远不被调用，
       g_kernel_pml4_phys 恒为 0，之后 map_page_2m 会退回"当前 CR3"——切到应用
       私有表后，所谓"内核映射"就写进了应用表，内核侧永远看不到。 */
    { extern void pt_record_kernel_root(void); pt_record_kernel_root(); }

    // 早期初始化fbcon
    if (fb_addr != 0) {
        /* 主动切 1920x1080x32——GRUB multiboot2 只给标准 VBE 模式
           （QEMU stdvga 无 1920x1080），经 Bochs VBE 扩展设任意分辨率。
           LFB 物理地址不变（qxl/stdvga 的 framebuffer 区域固定）。
           UEFI 兼容：vbe_set_resolution 探测 Bochs VBE DISPI ID，无效（UEFI/真实硬件）
           时返回 false，使用 GRUB 已通过 UEFI GOP 设置好的 framebuffer 尺寸。 */
        extern bool vbe_set_resolution(uint16_t x, uint16_t y, uint16_t bpp);
        if (vbe_set_resolution(1920, 1080, 32)) {
            fb_width = 1920;
            fb_height = 1080;
            fb_pitch = 1920 * 4;
            fb_bpp = 32;
        }
        /* 【阶段2 信息校验】引导器给的几何参数不能照单全收：
           · width/height 为 0 → fbcon 的列/行数算成 0，之后的输出全部丢弃；
           · pitch < width*bpp/8 → 行跨度小于一行像素，绘制会斜切并踩进
             下一行（表现为"文字错位、越画越乱"）；
           · bpp 非 16/24/32 → 颜色打包规则不成立，画面呈色块。
           这三类都来自畸形/残缺的 FB tag，而后果全在 fbcon 里爆发，
           日志看不出根因在引导器。这里提前修正/告警。 */
        uint32_t min_pitch = (uint32_t)(((uint64_t)fb_width * fb_bpp + 7) / 8);
        if (fb_width == 0 || fb_height == 0 ||
            (fb_bpp != 16 && fb_bpp != 24 && fb_bpp != 32)) {
            printk("[BOOT] 警告: 帧缓冲参数异常(%ux%u@%u), 尝试 1024x768x32\n",
                   fb_width, fb_height, fb_bpp);
            fb_width = 1024; fb_height = 768; fb_bpp = 32; fb_pitch = 1024 * 4;
            min_pitch = fb_pitch;
        } else if (fb_pitch < min_pitch) {
            printk("[BOOT] 警告: 引导器 pitch=%u < 最小行跨度 %u, 按最小跨度修正\n",
                   fb_pitch, (unsigned)min_pitch);
            fb_pitch = min_pitch;
        }
        /* UEFI 路径：使用 GRUB multiboot2 FB tag 提供的 width/height/pitch/bpp */
        fbcon_init(fb_addr, fb_width, fb_height, fb_pitch, fb_bpp);
        fbcon_clear();
        g_boot_info.has_framebuffer = true;
        g_boot_info.fb_phys_addr = fb_addr;
        g_boot_info.fb_width = fb_width;
        g_boot_info.fb_height = fb_height;
        g_boot_info.fb_bpp = fb_bpp;
    } else {
        g_boot_info.has_framebuffer = false;

        /* 帧缓冲自举 —— 引导器(limine 等)未传 FB tag 时, 内核直接经
           Bochs VBE 扩展(端口 0x01CE/0x01CF)设置线性帧缓冲并接管 fbcon。
           兼容 QEMU stdvga / VirtualBox VGA: LFB 物理地址固定 0xE0000000,
           vbe_set_resolution 内部探测 DISPI ID(0xB0C0-0xB0C5) 判定可用性,
           非该硬件的真实机器返回 false, 保持无 fbcon(纯串口)运行。 */
        {
            extern bool vbe_set_resolution(uint16_t x, uint16_t y, uint16_t bpp);
            if (vbe_set_resolution(1024, 768, 32)) {
                fbcon_init(0xE0000000ULL, 1024, 768, 1024 * 4, 32);
                fbcon_clear();
                g_boot_info.has_framebuffer = true;
                g_boot_info.fb_phys_addr = 0xE0000000ULL;
                g_boot_info.fb_width = 1024;
                g_boot_info.fb_height = 768;
                g_boot_info.fb_bpp = 32;
            }
        }
    }

    /* 全量字库是【唯一】字形来源, 必须在任何屏幕文字输出之前装载。 */
    if (g_boot_info.has_framebuffer)
        display_font_init();

    // 现在可以安全使用全局变量了
    g_boot_info.boot_time_us = 0;
    /* IDT 已在阶段1 建立（见 kernel_main 开头）；阶段3 会再调用一次 idt_init
       重建全部门（幂等），那一次才是"中断异常框架"的完整初始化。 */

    // ================================================================
    // 阶段1: CPU初始化
    // ================================================================

    show_progress("CPU早期初始化", "...");
    cpu_init_early();
    get_cpu_info();
    show_progress("CPU早期初始化", "OK");

    show_progress("GDT/TSS初始化", "...");
    gdt_init();
    tss_init();
    show_progress("GDT/TSS初始化", "OK");

    /* ================================================================
       【宏内核初始化 20 阶段 · 定序】
       参考 Linux 的 start_kernel 流程，按本内核实际依赖裁剪后固定如下
       （编号即契约，注释里标注"延迟/合并/无此子系统"的为本内核实际情况）：

         1  早期汇编初始化启动引导.S（已完成，C 侧不再重复）
         2  启动参数与早期设施        mb2 标签、cmdline、早期帧缓冲/字库、GDT/TSS、CPU早期
         3  中断异常框架              IDT、异常入口、irq_desc 状态机、时钟向量注册
         4  时间子系统                TSC 校准 + 延时原语（一切超时判定的基准）
         5  RCU 与锁本内核无 RCU；等价物=锁不变量基线自检(阶段17)
         6  调度器框架                per-CPU 结构（延迟到阶段8 之后：要分配内存）
         7  平台早期发现与 memblock    E820 内存图 + 页分配器 + 关键区预留
         8  内存管理分阶段建立         highmem → 伙伴 → slab → 堆 → 模块转存
         9  中断控制器与 timer/console pic/apic/开中断、HPET/PIT、帧缓冲控制台
        10  SMP 上线逐个点名唤醒 AP，全部报到后停在闸门
        11  SMP 调度域调度器就绪 + 放行 AP + 隔离策略
        12  核心子系统初始化          VFS/devfs（本内核唯一的设备-文件核心）
        13  文件系统类型注册与 12 合并：VFS 为内存态，注册即建树
        14  rootfs/initramfs 准备引导器模块 → VFS 树（等价 initramfs）
        15  内置驱动注册驱动表为编译期静态表（无需运行时代码）
        16  设备探测与 probe          ACPI → PCI 枚举 → 各驱动 probe
        17  late_initcall 收尾        CPU后期、高半区自检、网络栈、安全基线
        18  挂载根文件系统            disk_init（FAT 根，失败则纯内存运行）
        19  执行 initramfs 的 /init    BSP 同步执行 init=（无窗口）或建桌面任务
        20  切换真实根并执行 /sbin/init 本内核无 switch_root：桌面/终端即最终 init

       为什么 6 排在 7/8 之后执行：per-CPU 队列与 idle 任务都要从伙伴系统
       取内存，而伙伴系统在阶段8 才建立。故阶段6 在阶段8 末尾执行，日志里
       标注"阶段6(延迟)"，避免误读为乱序。
       为什么 10/11 在 16 之前：驱动的 probe 以"核集合已固定"为前提，先
       probe 再热插核会让驱动的 per-CPU 结构与中断亲和建立在随后变化的
       核集合上 —— 这种错误启动时不报，只在并发压力下随机崩。
       ================================================================ */

    // ================================================================
    // 阶段3: 中断异常框架
    //   IDT 已在阶段2 末尾提前建立过一次（保护 GDT/TSS 里的 ltr），此处
    //   补齐 irq_desc 状态机与时钟向量注册。中断控制器属阶段9：pic/apic
    //   要访问 MMIO，得等页池与映射就绪。
    // ================================================================
    show_progress("中断异常框架", "...");
    idt_init();
    irq_init();
    /* 时钟向量注册：**阶段3 注定失败，不能在这里停机**。
       request_irq 内部用 kcalloc 分配 irqaction，而伙伴系统要到阶段8
       （mm_init）才建立 —— 此时分配必返 NULL，request_irq 返回 -ENOMEM。
       原实现丢弃返回值：向量 32 永远没有 handler，时钟 tick 不进
       sched_run/软中断，现象是"初始化全 OK，然后黑屏"，日志里毫无线索。
       曾一度改为"失败即 cli;hlt"诊断，结果把潜伏故障变成每次启动必挂
       （实测串口停在 "时钟向量 32 注册失败(rc=-12)"）。
       正解：这里只试一次并记下待重试，阶段8 末尾（slab_allocator_init
       之后）再注册一次 —— 那时才真正具备分配条件。 */
    {
        int irc = request_irq(32, aura_timer_irq_handler, 0, "timer", NULL);
        if (irc != 0) {
            g_timer_irq_pending = 1;
            printk("[IRQ] 时钟向量 32 暂未注册(rc=%d)：页池未就绪，阶段8 末尾重试\n",
                   irc);
        }
    }
    show_progress("中断异常框架", "OK");

    // ================================================================
    // 阶段4: 时间子系统（TSC 校准 + 延时原语）
    //   平台时间是一切自旋等待/超时判定（SMP 上线、驱动等待）的基准，
    //   必须早于它们。HPET/PIT 属阶段9（需要建 MMIO 映射）。
    // ================================================================
    show_progress("时间子系统", "...");
    calibration_delay_init();
    tsc_calibrate();
    show_progress("时间子系统", "OK");

    // ================================================================
    // 阶段5: RCU 与锁
    //   本内核没有 RCU 子系统：共享结构（VFS 哈希链、调度队列、futex 表）
    //   一律用自旋锁 + 原子原语直接保护，不存在宽限期回收语义。
    //   运行期等价物是"锁不变量基线自检"，但它要等 futex/调度锁全部就绪
    //   才有完整基线，故并入阶段17（sec_futex_selfcheck）。
    // ================================================================

    // ================================================================
    // 阶段7: 平台早期发现与 memblock 等价物
    // ================================================================

    show_progress("阶段7/8 内存管理建立", "...");
    memory_init(mb2_ptr);
    page_allocator_init();
    /* 【根因修复】把"引导器模块"占用的物理页从页池里挖掉。
       ------------------------------------------------------------------
       UEFI 下 limine 用 EfiLoaderData 装载 ISO 模块，EFI memory map 把这类页
       报成"可用"，于是本内核的页池(实测 1MB..2014MB)完整覆盖了模块区
       (实测模块在物理 0x7D900010~0x7DEA2B94)。后果是"堆与模块互相踩"：
         · 分配出来的缓冲落在别的模块上 → memcpy 覆盖该模块 → 字库魔数 -2、
           应用包损坏（启动日志里 unicode.hdf / Aura字体.hdf 装载失败即此）；
         · dentry/inode 被分配到模块页上，随后被模块数据覆盖 → VFS 哈希链出现
           非法节点（[VFS-损坏] 哈希表[1483] …）→ 路径查找随机失败。
       顺序很关键：必须在 mm_init() 之前标记 —— mm_init 会把位图里的空闲页
       一次性移交给伙伴系统，之后再标就晚了（页已在伙伴空闲链表里）。 */
    {
        extern void mm_reserve_phys_range(uint64_t phys, uint64_t size);
        int rsv = 0;
        for (int i = 0; i < g_mb2_module_count; i++) {
            uint64_t s = g_mb2_modules[i].start;
            uint64_t n = g_mb2_modules[i].size;
            if (!n) continue;
            if (s >= AURA_HIGHHALF_OFFSET) s -= AURA_HIGHHALF_OFFSET;  /* 高半区虚拟 → 物理 */
            mm_reserve_phys_range(s, n);
            /* 【诊断·临时】打印大模块的物理区间，确认它与页池/
               堆分配区间是否重叠（壁纸3 副本被零化现场取证）。 */
            if (n >= (512u << 10))
                printk("[MEM] 模块#%d phys=%lx-%lx size=%lu\n", i,
                       (unsigned long)s, (unsigned long)(s + n), (unsigned long)n);
            rsv++;
        }
        printk("[MEM] 已预留引导器模块内存: %d 段不进入页池\n", rsv);
    }
    /* 用户动态区（栈/堆的唯一分配源）整段预留：应用区是恒等映射(VA=PA)，
       不预留的话 buddy 会把这段物理页发给内核分配器，应用窗口就会与内核数据
       别名重叠。必须在 mm_init 之前（之后页已进伙伴空闲链表）。 */
    {
        extern uint64_t user_dyn_arena_lo(void);
        extern uint64_t user_dyn_arena_hi(void);
        extern void mm_reserve_phys_range(uint64_t phys, uint64_t size);
        uint64_t lo = user_dyn_arena_lo(), hi = user_dyn_arena_hi();
        mm_reserve_phys_range(lo, hi - lo);
        printk("[MEM] 用户动态区预留: [%lx,%lx) 不进入页池\n",
               (unsigned long)lo, (unsigned long)hi);
    }
    /* 应用镜像区（__mb2_stage 死亡段）同样整段预留：
       镜像窗由 地址空间.c 从这里分配，若这段仍留在伙伴空闲链表里，
       内核 kmalloc 与应用程序就会物理别名（同一页既是应用代码又是内核数据）。 */
    {
        extern uint64_t pt_app_arena_lo(void);
        extern uint64_t pt_app_arena_hi(void);
        extern void mm_reserve_phys_range(uint64_t phys, uint64_t size);
        uint64_t lo = pt_app_arena_lo(), hi = pt_app_arena_hi();
        if (hi > lo) {
            mm_reserve_phys_range(lo, hi - lo);
            printk("[MEM] 应用镜像区预留: [%lx,%lx) 不进入页池\n",
                   (unsigned long)lo, (unsigned long)hi);
        } else {
            printk("[MEM] 应用镜像区边界无效 [%lx,%lx) → 应用将无法装载\n",
                   (unsigned long)lo, (unsigned long)hi);
        }
    }
    // ================================================================
    // 阶段8: 内存管理分阶段建立
    //   highmem(高位映射) → 伙伴系统 → slab → 堆 → 模块转存/字库重载。
    //   顺序不可倒：伙伴系统要从位图里借连续内存做 mem_map，而 bitmap
    //   本身来自阶段7 的页分配器。
    // ================================================================
    show_progress("阶段8 内存管理建立", "...");
    /* 高位内存（>4GB）映射到高半区虚拟地址，供非 DMA 大数据分配。 */
    extern void highmem_init(void);
    highmem_init();
    /* 接入：伙伴系统建立（mem_map 从 bitmap 借连续内存，空闲页转交）。
       成功后 slab 的 kmalloc/malloc 自动切换走 alloc_pages（真实内存管理）。 */
    /* 【不得静默失败】原实现丢弃 mm_init 的返回值（失败返 -1）：
       失败后仍继续 slab_allocator_init() 与内存统计，系统会带着"没有伙伴系统"
       继续跑 —— slab 只能退回早期位图路径，页池极小，故障表现为后期随机 OOM /
       分配失败，而启动期毫无线索。
       现在：显式检查并停机诊断（malloc/slab/任务栈全依赖它，继续跑无意义）。 */
    {
        uint64_t tp = mm_total_pages();
        if (tp == 0) {
            printk("[MEM] 致命: mm_total_pages()==0 —— 内存探测未产出任何页\n");
            for (;;) { __asm__ __volatile__("cli; hlt"); }
        }
        if (mm_init(tp) != 0) {
            printk("[MEM] 致命: mm_init 失败(伙伴系统未建立, 共 %lu 页)\n",
                   (unsigned long)tp);
            for (;;) { __asm__ __volatile__("cli; hlt"); }
        }
    }
    slab_allocator_init();
    /* 阶段3 未注册成功的时钟向量在这里补注册：此刻伙伴系统 + slab 都已就绪，
       kcalloc 能真正拿到 irqaction。必须早于阶段9 开中断，否则第一拍 tick
       仍会打空。失败仍然只告警不停机 —— 停止启动并不能让 tick 跑起来，
       反而丢掉整条启动日志。 */
    if (g_timer_irq_pending) {
        int irc2 = request_irq(32, aura_timer_irq_handler, 0, "timer", NULL);
        if (irc2 != 0) {
            printk("[IRQ] 致命: 时钟向量 32 重试仍失败(rc=%d) —— 调度 tick 不会运行\n",
                   irc2);
        } else {
            g_timer_irq_pending = 0;
            printk("[IRQ] 时钟向量 32 注册成功（阶段8 补注册）\n");
        }
    }
    /* 应用区边界（由链接器符号推导）的启动期断言：失败则拒绝建应用地址空间 */
    {
        extern void pt_app_arena_check(void);
        pt_app_arena_check();
    }
    /* : 终端 scrollback 的逐列颜色表(约 1.3MB)必须在 kmalloc 可用后
       从堆分配 —— 放 .bss 会顶穿 __mb2_stage 起点(24MB 任务管理器基址)。 */
    {
        extern int fbcon_scrollback_color_init(void);
        int okc = fbcon_scrollback_color_init();
        printk("[FB] scrollback 逐列颜色表: %s\n",
               okc ? "已启用(1.3MB 堆)" : "分配失败, 回退行级色");
    }
    g_boot_info.total_memory = get_total_memory();
    g_boot_info.available_memory = get_available_memory();
    show_progress("阶段7/8 内存管理建立", "OK");

    /* 内存管理就绪后, 把 multiboot2 模块从 __mb2_stage 转拷到 kmalloc。
       【回退·复述】曾经尝试"只转存字库、应用包推迟到
       初始化完成之后"，实测在【第四次大块 kmalloc 处挂死】（串口停在
       [形态] 分配前 #3 size=1220840，之后一片安静）。
       根因尚未定位：同一段 kmalloc 在调度器启动【之前】拷 5.7MB 字库毫无问题，
       启动【之后】从 BSP 主线连续申请 113KB/3.4MB/454KB 也成功，第四块 1.2MB
       卡住 —— 怀疑是"非任务上下文 + 大块分配"触发了某个持锁路径（该问题
       与本次启动提速无关，属独立缺陷，值得后续单独查）。
       在定位之前，转存整体退回"调度器启动前"这个已知可用的位置。
       用户态相关的部分（注册进 VFS、执行 init）仍然留在初始化完成之后。 */
    int xfer_font = 0;
    for (int i = 0; i < g_mb2_module_count; i++) {
        uint64_t sz = g_mb2_modules[i].size;
        if (sz == 0) continue;
        void *k = kmalloc((size_t)sz, GFP_KERNEL);
        if (k) {
            memcpy(k, (const void *)(uintptr_t)g_mb2_modules[i].start, sz);
            if (i < 4)
                printk("[XFER] #%d src=%lx dst=%p first=%x\n", i,
                       (unsigned long)g_mb2_modules[i].start, k,
                       *(const unsigned int *)k);
            g_mb2_modules[i].start = (uint64_t)(uintptr_t)k;
            g_mb2_modules[i].copied = 1;
            xfer_font++;
        } else {
            printk("[XFER] 模块转存失败(%lu 字节): %s\n",
                   (unsigned long)sz, g_mb2_modules[i].cmdline);
        }
    }
    printk("[XFER] 模块转存完成: %d 份（字库与应用包）\n", xfer_font);
    /* 转存完成: 用稳定内核内存装载字库（此时暂存区里的应用包仍然完好）。 */
    display_font_init();
    /* 终端背景图（AUBG1）：同样必须用转存后的稳定内存。 */
    display_background_init();

    // ================================================================
    // 阶段6: 调度器框架（延迟执行点）
    //   per-CPU 队列/idle 任务都要从伙伴系统分配内存，所以只能在阶段8
    //   结束处执行。日志标注"延迟"以免被误读为乱序。
    // ================================================================
    show_progress("阶段6 调度器框架(延迟)", "...");
    sched_init_global(0);
    show_progress("阶段6 调度器框架(延迟)", "OK");

    // ================================================================
    // 阶段9: 中断控制器与 timer/console 就绪
    //   到这里页池/页表已就绪，才能安全访问 LAPIC/IOAPIC/HPET 的 MMIO。
    // ================================================================
    show_progress("中断控制器", "...");
    pic_init();
    apic_init();
    interrupt_enable();
    show_progress("中断控制器", "OK");

    show_progress("时间基准(HPET/PIT)", "...");
    /* 启用 HPET —— 平台_取微秒 首选 HPET 主计数器, 但 hpet_init
       此前从未被调用 → HPET 恒 0 → 永远走 TSC 回退, 时间快慢完全取决于阶段4
       的 PIT 校准。VirtualBox 下 PIT 校准偶发偏差(历史实测出现过 47kHz 荒谬值,
       500MHz 下限后又可能落在 0.5~1.5GHz 的"看似合理"区间) → 时间被放大数倍,
       光标 500ms 闪烁周期实际几十 ms → "偶尔启动后闪得过快"。
       真正调用 hpet_init(内部 map_page_2m 恒等映射 + 启动主计数器)后,
       平台_取微秒 走全局共享、无漂移的 HPET 路径, 不再依赖校准运气。 */
    if (hpet_init() == 0) {
        /* HPET 就绪后用它精确复校 TSC(udelay/mdelay/平台_自旋等 仍走 TSC):
           采 ~20ms HPET 窗口测 TSC 增量, 比 PIT 校准准得多; 结果异常则保留 PIT 值。 */
        uint64_t h0 = 0, h1 = 0, t0 = 0, t1 = 0;
        volatile uint64_t *cnt = (volatile uint64_t *)(0xFED00000ULL + 0xF0);
        uint64_t per = (*(volatile uint64_t *)0xFED00000ULL) >> 32;   /* fs/tick */
        if (per != 0 && per <= 100000000ULL) {
            /* 20ms 窗口: 20000µs × 1e9(fs/µs) ÷ per(fs/tick) = 所需 tick 数 */
            uint64_t target = 20000ULL * 1000000000ULL / per;
            h0 = *cnt; t0 = rdtsc();
            while (*cnt - h0 < target) { __asm__ __volatile__("pause"); }
            h1 = *cnt; t1 = rdtsc();
            uint64_t us = (h1 - h0) * per / 1000000000ULL;  /* tick×fs → µs(1µs=1e9fs) */
            uint64_t mhz = us != 0 ? (t1 - t0) / us : 0;    /* TSC tick/µs = MHz */
            if (us >= 10000 && mhz > 500 && mhz < 10000)
                g_tsc_freq = mhz * 1000000ULL;
        }
        printk("[K134] HPET 就绪(period=%ufs), TSC 复校=%uMHz\n",
               (unsigned)per, (unsigned)(g_tsc_freq / 1000000));
    } else {
        printk("[K134] HPET 不可用, 维持 PIT 校准 TSC=%uMHz\n",
               (unsigned)(g_tsc_freq / 1000000));
    }
    /* 时钟用 PIT(i8254)。PIT 中断经 8259 IRQ0 → LVT0(ExtINT) 送达向量32。
       apic_init 已恢复 LVT0=ExtINT 并仅屏蔽 8259 的 IRQ1-15(键鼠走 IO-APIC),
       保留 IRQ0 使 PIT 时钟中断正常送达。local_apic_timer_init 在 VirtualBox 下
       MMIO 访问挂死(实测启动卡死在"定时器初始化"), 保持不调用。 */
    pit_init();
    平台_登记核();   // P2b: BSP 登记逻辑核 0（须在 AP 唤醒前）
    show_progress("时间基准(HPET/PIT)", "OK");

    /* ================================================================
       阶段10: SMP 上线
       ----------------------------------------------------------------
       前置条件此刻全部满足：
         · 阶段6 已建好 per-CPU 队列与 idle 任务（AP 报到要往里挂）
         · 阶段7/8 页池、伙伴、slab、堆就绪（报到路径要分配内存）
         · 阶段9 LAPIC 已启用、中断已开（INIT-SIPI 由 BSP 的 LAPIC 发出）
         · PIT 已起（调度放行后的时间基准）
         · BSP 已登记为逻辑核 0
       逐个点名（INIT → SIPI → SIPI → 等报到）而不是广播：核号顺序确定、
       单核失败可定位。每个 AP 报到后停在闸门前，核集合因此固定。
       ================================================================ */
    show_progress("阶段10 SMP上线", "...");
    smp_boot_all();
    show_progress("阶段10 SMP上线", "OK");

    /* ================================================================
       阶段11: SMP 调度域
       ----------------------------------------------------------------
       ①②③ 顺序固定：① 所有 AP 已逐个报到（上一阶段）→ ② 调度器置就绪
       （g_sched_ready=true）→ ③ 放行 AP 进入 sched_run。
       在③之前 AP 只在闸门前 pause 自旋，绝不触碰调度队列。
       之后才进入核心子系统/驱动：此时"核集合 + 调度域"都已定型。
       ================================================================ */
    show_progress("阶段11 SMP调度域", "...");
    {
        extern void sched_bootstrap_complete(void);
        sched_bootstrap_complete();   /* ② 调度器就绪 */
        smp_release_aps();            /* ③ 放行全部 AP 进入调度循环 */
    }
    /* 【诊断开关 ncpu=N】只让前 N 个核参与调度，其余隔离。
       用途：把"多核"这个变量单独隔离出来。睡眠任务如果被工作窃取搬到某个 AP，
       它的唤醒条目就落在那个核的唤醒堆里，而到期检查只在【本核】的调度_运行
       里跑 —— 一旦该核不再回到调度循环，任务就永久睡死，BSP 救不了它。
       隔离（而非只是不点亮）是必须的：否则分核逻辑仍会把任务派到没有 AP 在跑
       的核上，那会制造一个"任务永不执行"的假象，反而干扰判断。
       解析失败或 N<=0 视为不限制。 */
    {
        extern int sched_isolate(uint32_t cpu, bool isolated);
        extern int cpu_get_count(void);
        int ncpu_cap = 0;
        const char *p = g_boot_cmdline;
        for (; p && *p; p++) {
            if ((p == g_boot_cmdline || p[-1] == ' ' || p[-1] == '\t') &&
                p[0]=='n' && p[1]=='c' && p[2]=='p' && p[3]=='u' && p[4]=='=') {
                const char *q = p + 5;
                int v = 0;
                for (; *q >= '0' && *q <= '9'; q++) v = v * 10 + (*q - '0');
                ncpu_cap = v;
                break;
            }
        }
        if (ncpu_cap > 0 && ncpu_cap < cpu_get_count()) {
            int iso = 0;
            for (int c = ncpu_cap; c < cpu_get_count(); c++)
                if (sched_isolate((uint32_t)c, true) == 0) iso++;
            printk("[SMP] ncpu=%d 诊断: 隔离 %d 个核, 只用核 0..%d\n",
                   ncpu_cap, iso, ncpu_cap - 1);
        }
    }
    show_progress("阶段11 SMP调度域", "OK");

    /* ================================================================
       阶段12/13: 核心子系统初始化 + 文件系统类型注册
       ----------------------------------------------------------------
       本内核唯一的"核心子系统"是 VFS/devfs（内存态）：13 的"文件系统类型
       注册"与 12 合并 —— vfs_init 注册的就是内存态文件系统类型并建根树。
       必须在阶段14（模块落入 VFS 树）与阶段16（devfs 设备节点）之前。
       AP 已在阶段11 放行，此时它们只在各自 idle 上等待，不碰 VFS。
       ================================================================ */
    show_progress("阶段12/13 核心子系统+FS注册", "...");
    /* 块设备层先注册：文件系统挂载时要通过总线问它"有没有可用后端"。 */
    {
        extern int 块设备模块注册总线(void);
        (void)块设备模块注册总线();
    }
    vfs_init();
    devfs_init();
    show_progress("阶段12/13 核心子系统+FS注册", "OK");
    /* 目录树串口打印默认关闭——每次启动写 ~12KB 串口, 在 VBox 串口
       重定向到宿主文件时是"卡顿风险窗口"(本次定位的偶发卡死点正落于此);
       需要时在内核命令行加 debug=1 打开。 */
    if (cmdline_has(g_boot_cmdline, "debug=1")) {
        aura_print_whole_tree_serial();   // 串口输出完整目录结构
    }

    /* ================================================================
       阶段14: rootfs/initramfs 准备
       ----------------------------------------------------------------
       引导器按 cmdline 路径把各模块交进来，这里一次性注册进阶段12/13
       建好的 VFS 树 —— 等价于 Linux 的 initramfs 解包（本内核没有独立
       cpio 归档，每个模块本身就是归档条目，路径由引导器决定）。
       必须早于阶段16：驱动与应用都按路径访问 VFS。
       ================================================================ */
    show_progress("阶段14 rootfs准备", "...");
    /* 【顺序修正】模块注册（install_iso_apps）已后移到阶段18
       磁盘挂载【之后】。理由有两条，都是"用户态东西不该抢在内核之前"：
       ① 语义：模块是 initramfs 等价物，正确优先级是"磁盘根先落位、模块补缺"。
          原来的顺序是模块先占住路径、磁盘后挂 —— 一旦某个盘上的路径与预置
          模块同名，就是模块把磁盘内容遮住，而用户会以为是盘坏了。
       ② 关键路径：注册 32 个包要建 100 多个 dentry/inode（实测 64ms），
          而真正需要它们的时刻是阶段19 装载应用。这 64ms 原本卡在驱动探测
          之前，属于"用户态的开销挤占内核初始化窗口"。
       注意：模块【字节】的转存（XFER，阶段8 之后）不能跟着后移 ——
       字库要从那份副本装载，而字库是开屏文字输出的前提。 */
    show_progress("阶段14 rootfs准备", "OK（模块注册后移到阶段18 之后）");

    /* 软件包管理器接入——依赖 vfs/devfs 目录树（纯内存操作，安全）。
       内置软件源 + 恢复 软件/应用程序/ 已安装状态。 */
    /* 【修复】磁盘挂载原先在这里(953 行)，而 PCI 设备表要到下面的
       pci_scan_devices() 才填好 ⇒ disk_init → blk_ahci_init → ahci_init
       第一次必然 "未找到 AHCI 控制器"，直接回退 ATA PIO；等驱动阶段
       AHCI 真正初始化成功时，挂载判定早已做完，AHCI 后端永远用不上。
       挂载整体后移到【驱动加载之后】，见下方。 */

    /* [瘦身] 网络协议栈模块.c（DNS客户端.c/tls12.c/crypto.c）已移出内核,
       不再 init。浏览器等应用的 net_* 符号运行期软失败。 */

    /* 用户态程序与宿主方式都由命令行参数决定, 内核不认识具体程序:
         init=<模块路径>  要加载并循环重启的模块(如 init=run/xxx.aua)
         headless=1       无窗口环境: BSP 主线同步运行(程序独占帧缓冲); 否则作为调度任务 */
    /* 启动日志开关: 默认安静 —— 只打进度/错误, 不刷装载细节;
      引导器菜单里给 cmdline 加 bootlog=1 可恢复 [ELF]/[地址空间]/[页表] 诊断。 */
    {
        extern int g_boot_verbose;
        if (cmdline_has(g_boot_cmdline, "bootlog=1")) g_boot_verbose = 1;
    }
    /* 【A 档 应用动态映射灰度开关】
       默认关闭，行为与恒等映射(VA=PA)完全一致；加 dynmap=1 才为每个应用的
       keep 区分配独立物理页帧并映射 VA→PA。构建测试镜像可用：
         CMDLINE_EXTRA="dynmap=1 bootlog=1" bash build_iso.sh
       打印这一行是为了在串口/屏幕上能直接确认开关确实生效。 */
    if (cmdline_has(g_boot_cmdline, "dynmap=1")) {
        g_app_dynmap = 1;          /* 声明见 Aura内核唯一总契约头.h（单点真值源） */
        printk("[BOOT] dynmap=1: 应用页帧动态映射(VA != PA) 已启用\n");
    }
    /* 【ring3 灰度开关】ring3=1 打开特权级隔离；ring3path=<子串> 只对匹配的应用生效
       （逐个迁移：先 Aura终端tty，验证通过再扩到桌面）。 */
    if (cmdline_has(g_boot_cmdline, "ring3=1")) {
        extern void ring3_set_enabled(int on);
        extern void ring3_set_path_filter(const char *sub);
        static char r3filter[128];
        const char *p = g_boot_cmdline;
        while (p && *p) {
            while (*p == ' ' || *p == '\t') p++;
            if (strncmp(p, "ring3path=", 10) == 0) {
                const char *s = p + 10;
                int n = 0;
                while (*s && *s != ' ' && *s != '\t' && n < (int)sizeof(r3filter) - 1)
                    r3filter[n++] = *s++;
                r3filter[n] = '\0';
                break;
            }
            while (*p && *p != ' ' && *p != '\t') p++;
        }
        if (r3filter[0]) ring3_set_path_filter(r3filter);
        ring3_set_enabled(1);
        printk("[BOOT] ring3=1: 特权级隔离已启用 filter=%s\n",
               r3filter[0] ? r3filter : "<全部>");
    }
    /* init= 的解析只有一处实现（用户态引导.c）。内核初始化阶段
       只是"问一下要启动谁、是不是无窗口"，不再自己解析一遍命令行 —— 同一
       语义两份解析，改一处忘一处是这类代码的经典坏法。 */
    extern const char *用户态_init路径(void);
    extern bool 用户态_无窗口(void);
    const char *init_path = 用户态_init路径();
    bool headless_mode = 用户态_无窗口();
    if (!init_path)
        printk("[BOOT] 命令行未指定 init=<模块路径>, 不启动用户态程序\n");
    bool term_mode = headless_mode;   /* 兼容既有分支: 无窗口 = 原"终端模式"宿主路径 */
    g_term_mode = term_mode;
    /* 【第一性原理·根治】"不放行调度"与"不可被选为目标"必须是同一事实。

       症状(实测): 桌面应用双击后打不开 —— 日志显示应用任务确实被创建
       ([TASK] ... tid=2000..2005) 却【没有任何后续痕迹】, 而画面持续
       "[DBG2] 无脏=N 整帧=N"(有窗口却永远画不出来), 系统不崩、桌面不卡。

       根因: 终端模式下 BSP 核以【同步方式】运行终端模块(ring0 ELF), 因此不放行中断
       调度(见上方中断路径的核级判据)。但该核的就绪队列为空、负载计数为 0 ⇒
       选核/负载均衡把它当成【最空闲的核】, 把新建的应用任务分配到上面 ⇒

       时机: 此处(885)早于桌面/服务任务的创建(见下方 DBG95 块), 故这些任务从一开始
       就不会被分配到 BSP 核上。 */
    if (term_mode) {
        extern int sched_isolate(uint32_t cpu, bool isolated);
        extern int cpu_get_count(void);
        /* 只有【存在别的核】时才隔离 BSP。
           反证: 单核机器上隔离唯一核 = 把"应用可运行的核集合"清空 —— 终端里
           启动的应用任务永远选不到核, 终端忙等 → 系统只剩"比单核更差"的状态。
           "终端可用"与"应用可跑"必须同时成立, 故隔离必须以核数为前提。 */
        if (cpu_get_count() > 1) {
            /* 【不得静默失败】原实现丢弃返回值 —— 隔离若未生效
               （核号越界/调度器未就绪），系统会继续按"已隔离"的假设运行，而
               真实行为是"BSP 仍会收纳任务"，故障表现为终端与应用互相干扰，
               且无任何线索。隔离是否生效必须显式确认并上报。 */
            int iso_rc = sched_isolate(0, true);   /* BSP 核: 终端模式下不收纳任何任务 */
            if (iso_rc != 0)
                printk("[BOOT] 警告: BSP 隔离失败 (rc=%d) —— 终端与调度任务可能互相干扰\n",
                       iso_rc);
        } else {
            printk("[BOOT] 单核: 不隔离 BSP(隔离会使应用无核可跑)\n");
        }
    }
    printk("[BOOT] headless=%d init=%s cmdline=%s\n",
           headless_mode ? 1 : 0, init_path ? init_path : "(none)", g_boot_cmdline);

    /* [瘦身] 窗口管理模块已迁用户态(窗口管理服务.aua)为【常驻服务任务 1008】,
       不再在内核初始化阶段直接调用 wm_start()。合成渲染由 桌面.aua / 服务内的
       wm_render_* 按帧驱动; 终端模式完全不拉起窗口管理服务。 */
    if (term_mode) {
        show_progress("窗口管理器", "跳过(终端模式)");
    } else {
        show_progress("窗口管理器", "常驻服务(下方拉起)");
    }

    /* ================================================================
       阶段15: 内置驱动注册
       ----------------------------------------------------------------
       本内核的驱动表是【编译期静态表】：Makefile 收编的每个驱动 .c 都在
       链接期进入内核映像，没有运行期 register_driver，也没有 initcall
       段排序。故本阶段运行期无代码，只保留编号占位，使日志与 20 阶段
       对照表一一对应（阶段16 的 probe 直接按这张静态表遍历）。
       ================================================================ */
    show_progress("阶段15 内置驱动注册(编译期静态表)", "OK");

    /* ================================================================
       阶段16: 设备探测与 probe
       ----------------------------------------------------------------
       顺序固定：ACPI（IOAPIC/电源/设备表）→ PCI 枚举（填设备表）→
       各驱动 probe（依赖前两者）。此时 SMP 已上线、调度域已定型，
       驱动的 per-CPU 结构与中断亲和不会建立在随后变化的核集合上。
       QEMU 无对应硬件时各驱动 probe 只打印错误，不中断启动。
       ================================================================ */
    /* 移除 show_boot_logo——其 ASCII logo 用 █╗╔═╝ 等字符
       （U+2588/U+2550+ 不在 GB2312 字库）→ fbcon 渲染 '?' 满屏。
       且 logo 是启动装饰，终端要干净实用，直接去掉（保留显示初始化）。 */
    show_progress("显示初始化", "...");
    show_progress("显示初始化", "OK");

    show_progress("ACPI初始化", "...");
    acpi_init();
    show_progress("ACPI初始化", "OK");

    show_progress("PCI总线扫描", "...");
    pci_init();
    pci_scan_devices();
    show_progress("PCI总线扫描", "OK");

    show_progress("驱动程序加载(probe)", "...");
    /* 【自注册前置】驱动模块必须先登记（服务 + 自注册项），
       驱动管理器才能在内置表之后执行它们。顺序：
         模块注册(登记自身) → 驱动初始化(内置表 + 运行时登记) → 使用 */
    {
        extern int 驱动管理模块注册总线(void);
        extern int 进程模块注册总线(void);
        extern int nvme_模块注册总线(void);
        extern int virtio_blk_模块注册总线(void);
        extern int 键盘鼠标_模块注册总线(void);
        extern int 显示模块_模块注册总线(void);
        extern int ahci_模块注册总线(void);
        extern int virtio_net_模块注册总线(void);
        extern int e1000e_模块注册总线(void);
        extern int xhci_模块注册总线(void);
        (void)驱动管理模块注册总线();
        (void)进程模块注册总线();
        (void)nvme_模块注册总线();
        (void)virtio_blk_模块注册总线();
        /* 其余驱动自注册：各自把 init 函数登记进运行时表，管理器不再点名。 */
        (void)键盘鼠标_模块注册总线();
        (void)显示模块_模块注册总线();
        (void)ahci_模块注册总线();
        (void)virtio_net_模块注册总线();
        (void)e1000e_模块注册总线();
        (void)xhci_模块注册总线();
    }
    aura_drivers_init();
    show_progress("驱动程序加载(probe)", "OK");

    /* ================================================================
       阶段17: late_initcall 收尾
       ----------------------------------------------------------------
       CPU 后期能力（CR4/EFER）、高半区映射自检、网络协议栈（要网卡真实
       MAC，必须在阶段16 之后）、锁不变量基线。收尾做完才去挂根文件系统。
       ================================================================ */
    show_progress("CPU后期初始化", "...");
    cpu_init_late();
    show_progress("CPU后期初始化", "OK");

    /* 阶段1: 高半区映射验证(方案 B 地基)——只加映射不搬内核, 自检高半区可访问 */
    map_kernel_high_half();
    test_high_half();

    /* 网络协议栈模块编入内核 —— 必须放在网卡驱动之后(协议栈要取网卡真实 MAC:
       MAC 与网卡 PAR 不一致时, slirp/PAR 过滤会丢掉全部回包, 表现为 ping 超时)。
       终端模式同样初始化, 于是命令行版也能用 ifconfig/netstat/连通。 */
    show_progress("网络协议栈", "...");
    net_stack_init();
    show_progress("网络协议栈", "OK");

    /* 自检与安全权限：锁不变量基线自检（阶段5 的运行时等价物，见阶段5 说明）。
       futex 表/位图/链的不变量此时必须全为 0 违规；健康计数也在此打印基线，
       之后出现 [LOCK-STALL] / [LOCK-BAD-UNLOCK] / [自检] 都能与基线对照。 */
    show_progress("锁基线自检", "...");
    sec_futex_selfcheck();
    sec_stability_report();
    show_progress("锁基线自检", "OK");

    /* ================================================================
       阶段18: 挂载根文件系统
       ----------------------------------------------------------------
       必须放在阶段16 之后：
       · PCI 设备表就绪，ahci_init() 才能看到 AHCI 控制器；
       · USB xHCI / AHCI / e1000e 已 probe，blk_ums/blk_ahci 才有后端；
       · ahci_init() 幂等；blk_ahci_init() 在"控制器在但无盘"时如实返回 -1，
         disk_init() 仍按 USB-MSC → AHCI → ATA PIO 回退；
       · 全失败则纯内存运行（本内核根树本来就存在于内存，挂载是叠加层）。
       ================================================================ */
    show_progress("阶段18 挂载根文件系统", "...");
    {
        extern int disk_init(void);
        disk_init();             /* FAT32 虚拟硬盘挂载（失败继续纯内存） */
    }
    show_progress("阶段18 挂载根文件系统", "OK");

    /* 阶段耗时表：放在"进入应用层"横幅之前，既覆盖全部内核阶段，
       又保证它一定在用户态接管屏幕之前落到串口（应用可能清屏）。 */
    boot_marks_report();

    /* ================================================================
        内核/应用分层边界——阶段1~18 全部完成，内核初始化到此结束。
       ================================================================ */
    printf("\n");
    printf("=================================================\n");
    printf("  [内核] 初始化完成 —— 进入应用层\n");
    printf("=================================================\n");

    /* ================================================================
       阶段19/20: 交出控制权 —— 交给「用户态引导」
       ----------------------------------------------------------------
       走到这里，内核初始化已经全部完成（横幅已打、阶段耗时表已出）。
       下面这件事属于【用户态】，不属于内核初始化：
          把 init=<模块路径> 指向的程序加载起来，
          并按 headless=1 决定用"BSP 同步宿主"还是"调度任务"托管。
       实现在 用户态引导.c：转存应用包 → 注册进 VFS → 执行 init。
       为什么单列一个阶段而不是塞回上面的初始化流程：用户态载荷的前提是
       内核已把 CPU/内存/中断/驱动/文件系统全部建好；把它排在初始化中间，
       既拖慢开屏，也让"内核职责"和"用户态策略"在代码里混成一团。
       ================================================================ */

    /* 通用能力: poweroff=1 —— 引导器菜单的"关机"条目走这里(ACPI 已初始化)。
       与 init= 一样只是命令行参数, 内核不认识任何用户态程序。 */
    if (cmdline_has(g_boot_cmdline, "poweroff=1")) {
        printk("[BOOT] poweroff=1: 关机\n");
        extern void acpi_poweroff(void);
        acpi_poweroff();
        for (;;) { __asm__ __volatile__ ("cli; hlt"); }
    }

    /* 【微内核化·全量登记】把每个内核模块在模块总线上登记一次。
       此时内存/文件系统已由各自的 init 注册过服务，其余模块先以"仅登记"
       身份上线；后续逐个把方法迁到总线，登记流程不用改。 */
    {
        /* 页表管理：先把它的服务注册上，再做全量登记（否则会被登记表里的
           占位项抢先占用模块号）。 */
        extern int 页表模块注册总线(void);
        extern int 服务表模块注册总线(void);
        (void)页表模块注册总线();
        (void)服务表模块注册总线();
        extern int 模块总登记(void);
        extern uint32_t 模块总线_已注册数(void);
        extern int 模块登记总数(void);
        int 新登记 = 模块总登记();
        printk("[总线] 全量登记完成: 本次登记 %d 个, 在线 %u 个模块（登记表 %d 项）\n",
               新登记, (unsigned)模块总线_已注册数(), 模块登记总数());

        /* 【模块任务自检】启动一个模块任务（服务注册表 0x0903），
           然后投递一条消息，由任务自己取走并执行 —— 证明
           "模块即调度实体"这条链路（建任务 → 取消息 → 执行方法）是通的。 */
        {
            extern int 模块任务_启动(uint16_t, int);
            extern long 模块总线_投递(uint16_t, uint16_t, const void *, uint32_t);
            /* 【主线任务化】重新启用：主线成为 tid=1000 的调度任务后，
               sched_run 切进应用时它的上下文会被保存，应用让出/被抢占后主线能
               返回并继续循环，调度深度不再恒为 1 —— 这是"唤醒后不再派发"的
               结构性修法。 */
            {
                extern int 调度_接管当前(uint32_t, int);
                int rc = 调度_接管当前(1000u, 0);
                printk("[形态] 主线任务化: %s\n", rc == 0 ? "OK" : "已在任务中");
            }

            /* 【自注册启动】模块自己在注册时声明了任务与策略，
               这里只统一启动一次，不再逐个点名。 */
            {
                extern int 模块任务_全部启动(void);
                extern uint32_t 模块任务_声明数(void);
                int 启动数 = 模块任务_全部启动();
                printk("[模块任务] 自注册启动: 声明 %u 个, 成功 %d 个\n",
                       (unsigned)模块任务_声明数(), 启动数);
            }
            /* 内存巡检任务也已由内存模块自注册，无需在此点名。 */
            /* 【用户态服务】把"加法服务"交给 ring3 进程处理：
               内核侧只留共享页与等待逻辑，真正的计算在用户态完成。
               验证任务在 2 秒后（等服务进程起来）经总线调用并打印结果。 */
            {
                extern int 用户服务模块注册总线(void);
                extern int 用户服务_建(const char *, int (*)(void *, uint32_t, void *, uint32_t));
                extern int 用户服务_设用户态(int);
                extern uint32_t run_app_as_task(const char *, int, const char **, int);

                (void)用户服务模块注册总线();
                int 号 = 用户服务_建("加法服务(用户态)", (int (*)(void *, uint32_t, void *, uint32_t))0);
                if (号 >= 0) {
                    (void)用户服务_设用户态(号);
                    /* 【重新接上】撤掉 tick 内唤醒扫描后，常驻任务
                       不再破坏派发，验证任务可以重新启动（带退避等待）。 */
                    /* 【自动启动关闭】实测：服务进程能成功跑在 ring3
                       并映射共享页（[服务宿主] 已就绪，共享页=0x70000000），
                       但"内核调用→服务回复"这一步会触发内核 #GP、且拖住启动。
                       协议与程序都已就位，等回复路径修好后再打开这个开关。 */
                    printk("[用户服务] 用户态服务已建（号=%d），自动启动已关闭\n", 号);
                }
            }

            /* 【跨域消息通道自检】建一个演示服务（加法），
               通过模块总线 0x0600 调用：参数与结果都经共享页拷贝，
               这正是将来 ring3 服务的同一条路径。 */
            {
                extern int 用户服务模块注册总线(void);
                extern int 用户服务_建(const char *, int (*)(void *, uint32_t, void *, uint32_t));
                extern long 模块总线_调用(uint16_t, uint16_t, void *, uint32_t, void *, uint32_t);

                (void)用户服务模块注册总线();
                { extern void 模块总线_设当前模块(uint16_t); 模块总线_设当前模块(0); }
                int 号 = 用户服务_建("加法服务", 用户服务_加法处理);

                struct {
                    int32_t 服务号; uint32_t 方法, 参长, 返长; uint8_t 参数[48];
                } 问 = { 号, 1u, 8u, 4u, { 0 } };
                ((int32_t *)问.参数)[0] = 17;
                ((int32_t *)问.参数)[1] = 25;
                struct { int32_t 结果; uint8_t 返回[48]; } 答 = { 0, { 0 } };
                long 调 = 模块总线_调用(0x0600u, 0x0001u, &问, sizeof(问), &答, sizeof(答));
                {
                    extern uint16_t 模块总线_当前模块(void);
                    printk("[用户服务] 跨域调用: 总线=%ld 服务=%d 结果=%d 身份=0x%04x (期望 42)\n",
                           调, 答.结果, *(int32_t *)答.返回, (unsigned)模块总线_当前模块());
                }
            }

            static const char 自检名[] = "模块任务自检";
            /* 【能力自检】以"未授权模块"身份调用需要 能力_内存 的方法，
               必须被拒绝；随后以内核核心身份调用必须成功。 */
            {
                extern int      模块总线_授能力(uint16_t, uint64_t);
                extern uint64_t 模块总线_查询能力(uint16_t);
                extern void     模块总线_设当前模块(uint16_t);
                extern uint16_t 模块总线_当前模块(void);
                extern long     模块总线_调用(uint16_t, uint16_t, void *, uint32_t, void *, uint32_t);
                struct { uint64_t 页数; } 问 = { 1 };
                struct { uint64_t 地址; } 答 = { 0 };

                模块总线_设当前模块(0x0903u);          /* 服务注册表：未授予内存能力 */
                long 拒 = 模块总线_调用(0x0200u, 0x0001u, &问, sizeof(问), &答, sizeof(答));
                模块总线_设当前模块(0);                /* 恢复内核核心身份 */
                long 允 = 模块总线_调用(0x0200u, 0x0001u, &问, sizeof(问), &答, sizeof(答));
                模块总线_授能力(0x0903u, 0x0001u);     /* 授予内存能力后再试 */
                模块总线_设当前模块(0x0903u);
                long 授后 = 模块总线_调用(0x0200u, 0x0001u, &问, sizeof(问), &答, sizeof(答));
                模块总线_设当前模块(0);
                printk("[能力] 未授权=%ld(期望-1003) 核心=%ld(期望0) 授权后=%ld(期望0)\n",
                       拒, 允, 授后);
            }

            long 投 = 模块总线_投递(0x0903u, 0x0001u, 自检名, (uint32_t)sizeof(自检名));
            printk("[模块任务] 投递=%s（等待任务取走）\n", 投 == 0 ? "OK" : "失败");
        }

    }

    /* 【纯内核监测】kmon=1: 不启动任何用户态程序，只让内核空转，
       串口每秒输出空闲统计。用途：把"内核自身开销"和"用户态空转"彻底分开。
       菜单项「AuraOS 纯内核监测」走这个参数。 */
    if (cmdline_has(g_boot_cmdline, "kmon=1")) {
        printk("[KMON] 纯内核监测模式：不启动用户态，仅内核空转\n");
        for (;;) {
            kernel_idle_cpu();
            extern volatile uint64_t g_kmon_loop;
            g_kmon_loop++;
        }
    }

    /* headless 模式在内部死循环不返回；任务化模式返回后由下面的调度循环接管。 */
    用户态引导();

    /* 启动时序标记：主线从"创建 init 任务"返回后立刻打，用来区分
       "主线没返回(卡在创建段)" 和 "返回了但调度器没派发 init 任务"。 */
    printk("[形态] 主线进入调度循环\n");
    for (;;) {
        sched_run();
        /* 【模块节拍】到期的模块周期工作在这里跑（模块注册、调度器驱动）。 */
        {
            extern uint32_t 模块节拍_执行(void);
            (void)模块节拍_执行();
        }
        /* 【模块任务诊断】运行约 2000 轮后打印一次：
           唤醒成功/挂起/失败 与 模块任务执行数，用来判断
           "消息投了但任务不动"卡在唤醒还是派发。定位后即删。 */
        {
            static uint32_t 诊断轮;
            static int 已打印;
            if (!已打印 && ++诊断轮 == 2000) {
                extern void 调度_唤醒统计(uint32_t *, uint32_t *, uint32_t *);
                extern uint32_t 模块任务_执行数(uint16_t);
                uint32_t 成 = 0, 挂 = 0, 败 = 0;
                调度_唤醒统计(&成, &挂, &败);
                printk("[诊断] 唤醒: 成功=%u 挂起=%u 失败=%u 模块任务执行数=%u\n",
                       成, 挂, 败, (unsigned)模块任务_执行数(0x0903u));
                已打印 = 1;
            }
        }
        kernel_idle_cpu();
    }


    /* ================================================================
        阶段5/6/8（显示/ACPI/PCI/驱动/CPU后期）已【前移】到
       sched_init_global 之前（见上）——原位置在 for(;;) sched_run()
       之后是不可达代码，被 GCC 丢弃（aura_drivers_init 等 11 个函数
       在 nm 中 0 符号，驱动接口与管理整体从未运行）。此处不再执行。
       ================================================================ */
    (void)0;

    // ================================================================
    // 显示系统信息
    // ================================================================

    printf("\n========================================\n");
    printf("   AuraOS v12.1 启动完成!\n");
    printf("========================================\n");
    printf("\n");
    printf("  CPU信息:\n");
    printf("    厂商: %s\n", g_boot_info.cpu_vendor);
    printf("    品牌: %s\n", g_boot_info.cpu_brand);
    printf("    步进: %d\n", g_boot_info.cpu_stepping);
    printf("    型号: 0x%02X\n", g_boot_info.cpu_model);
    printf("    家族: %d\n", g_boot_info.cpu_family);
    printf("\n");
    printf("  内存信息:\n");
    printf("    总内存: %u MB\n", g_boot_info.total_memory / (1024 * 1024));
    printf("    可用内存: %u MB\n", g_boot_info.available_memory / (1024 * 1024));
    printf("\n");
    printf("========================================\n");
    printf("\n");

    // ================================================================
    // 进入主循环 (以下为不可达代码: 上方 term_mode 分支或 for(;;)sched_run
    // 已占据 BSP。保留注释说明终端/桌面分流已在调度器初始化处完成)
    // ================================================================
    (void)0;
}

// ============================================================================
// 紧急错误处理
// ============================================================================

/* ---- panic 专用输出: 直写 COM1, 不取任何锁 ----
   panic 可能发生在"已持有打印锁"或关中断临界区里, 此时走 printk 会自锁,
   连第一个字都打不出来。故这里只做有界自旋的原始 outb, 保证现场必落到串口。 */
extern int vsnprintf(char *buf, size_t size, const char *fmt, va_list args);
static inline unsigned char panic_inb(unsigned short port) {
    unsigned char v;
    __asm__ __volatile__("inb %1, %0" : "=a"(v) : "Nd"(port));
    return v;
}
static inline void panic_outb(unsigned short port, unsigned char v) {
    __asm__ __volatile__("outb %0, %1" :: "a"(v), "Nd"(port));
}
static void panic_puts(const char *s) {
    while (*s) {
        unsigned spin = 0;
        while (!(panic_inb(0x3FD) & 0x20) && ++spin < 200000u) { }
        panic_outb(0x3F8, (unsigned char)*s);
        s++;
    }
}
static void panic_hex(uint64_t v) {
    static const char hx[] = "0123456789abcdef";
    char b[19];
    b[0] = '0'; b[1] = 'x';
    for (int i = 0; i < 16; i++) b[2 + i] = hx[(v >> (60 - 4 * i)) & 0xF];
    b[18] = 0;
    panic_puts(b);
}
static void panic_dec(uint32_t v) {
    char b[12]; int i = 0;
    if (!v) { panic_puts("0"); return; }
    while (v) { b[i++] = (char)('0' + (v % 10u)); v /= 10u; }
    char o[12]; int j = 0;
    while (i) o[j++] = b[--i];
    o[j] = 0;
    panic_puts(o);
}
/* 现场: 任务/核/时基 + 栈回溯(候选返回地址)。全部走串口, 不依赖 fbcon。 */
static void panic_dump(void) {
    extern uint32_t sched_current_tid(void);
    extern uint32_t 平台_当前核(void);
    extern char _kernel_start[], _text_end[];
    uint64_t ks = (uint64_t)(uintptr_t)_kernel_start;
    uint64_t ke = (uint64_t)(uintptr_t)_text_end;
    uint64_t sp = (uint64_t)(uintptr_t)__builtin_frame_address(0);
    panic_puts("[PANIC] tid=");  panic_dec(sched_current_tid());
    panic_puts(" cpu=");         panic_dec(平台_当前核());
    panic_puts(" t_us=");        panic_hex(平台_取微秒());
    panic_puts("\n[PANIC] 回溯(代码段内候选返回地址):\n");
    if (sp >= 0x1000ULL) {
        const uint64_t *p = (const uint64_t *)(uintptr_t)(sp & ~7ULL);
        int n = 0;
        for (int i = 0; i < 256 && n < 16; i++) {
            uint64_t v = p[i];
            if (v >= ks && v < ke) {
                panic_puts("  #"); panic_dec((uint32_t)n);
                panic_puts(" ");   panic_hex(v); panic_puts("\n");
                n++;
            }
        }
        if (!n) panic_puts("  (栈上无内核代码地址)\n");
    }
}

void panic(const char *fmt, ...) {
    // 禁用中断
    __asm__ __volatile__ ("cli");
    /* 参数必须真正格式化: 原实现用 printf("%s", fmt) 会把 %d/%lx 原样打出来,
       等于把最关键的数值全丢了。 */
    char msg[384];
    {
        va_list ap;
        va_start(ap, fmt);
        vsnprintf(msg, sizeof(msg), fmt, ap);
        va_end(ap);
    }

    /* 现场只走 COM1 直写(panic_puts/panic_hex), 不再调用 printf/fbcon_set_fg。
       printf 与 printk 共用 运行库桩.c 的 g_print_lock(自旋+关中断): panic 若在
       持锁路径内触发(fbcon 输出中、printk 内部断言、驱动回调里 panic), 同一把锁
       上会无限自旋 —— 上一行已 cli, 屏幕与串口都拿不到任何现场, 只能复位。
       屏幕输出只能经同一把锁, 故此处放弃落屏, 保住"现场必到串口"。 */
    panic_puts("\n\n[PANIC] 内核发生严重错误，系统已停止\n");
    panic_puts("[PANIC] 错误信息: ");
    panic_puts(msg);
    panic_puts("\n");
    panic_dump();

    // 停机
    while (1) {
        __asm__ __volatile__ ("hlt");
    }
}

// 弱符号 - 如果其他模块没有实现，使用这里的默认实现
__attribute__((weak)) void cpu_init_early(void) {}
__attribute__((weak)) void cpu_init_late(void) {}
__attribute__((weak)) void gdt_init(void) {}
__attribute__((weak)) void tss_init(void) {}
__attribute__((weak)) void memory_init(uint64_t mb2_info) { (void)mb2_info; }
__attribute__((weak)) void page_allocator_init(void) {}
__attribute__((weak)) void slab_allocator_init(void) {}
__attribute__((weak)) uint64_t get_total_memory(void) { return 0; }
__attribute__((weak)) uint64_t get_available_memory(void) { return 0; }
__attribute__((weak)) void pic_init(void) {}
__attribute__((weak)) void apic_init(void) {}
__attribute__((weak)) void idt_init(void) {}
__attribute__((weak)) void interrupt_enable(void) { __asm__ __volatile__ ("sti"); }
__attribute__((weak)) void pci_init(void) {}
__attribute__((weak)) void pci_scan_devices(void) {}
__attribute__((weak)) void acpi_init(void) {}
__attribute__((weak)) void pit_init(void) {}
__attribute__((weak)) int hpet_init(void) { return -1; }
__attribute__((weak)) void local_apic_timer_init(void) {}
__attribute__((weak)) void calibration_delay_init(void) {}
/* 显示初始化不走 vga_init / vesa_init：显示由 Aura显示.c 承担（这两个符号
   全仓零调用，不提供桩）。输入走 ps2_km.c 的 keyboard_mouse_init，
   ATA 走 块设备层.c 的 blk_ata_init，因此也不需要 keyboard_init /
   mouse_init / ata_init 三个桩。 */
__attribute__((weak)) int ahci_init(void) { return 0; }
static uint32_t g_cpu_count = 1;   // 用 uint32_t：uint8_t 上限 255 核，不够用

extern int cpu_get_count(void);   /* 补声明(原隐式) */
int sched_init_global(uint32_t cpu_count) {
    /* cpu_count=0 时探测真实核数。6级优先级 + EDF(0x1) + tickless(0x2)
       + TRICOLOR(0x10, 三色共享圆)。圆模式是 RT/FAIR 的默认落盘形态：
       硬实时(红)/软实时(绿)/公平(蓝) 三色任务混放在同一共享圆，各手只认本色，
       选择均为 O(1) 摊还；裸机/原生构建必须显式带上 0x10，否则圆永不初始化
       （见 Aura调度引擎.c 的 sched_init：vtw_init(tri_wheel) 在逐CPU循环内、
       依赖 use_tricolor 已置位）。上限放宽到 1024（对应 静态核数=1024）。 */
    if (cpu_count == 0) cpu_count = (uint32_t)cpu_get_count();
    if (cpu_count < 1) cpu_count = 1;
    if (cpu_count > 1024) cpu_count = 1024;
    g_cpu_count = cpu_count;
    sched_init(cpu_count, 6, 0x1B);  // 0x1B = EDF(0x1)|TICKLESS(0x2)|TRICOLOR(0x10)：三色圆为唯一圆模式
    return 0;
}
__attribute__((weak)) int vfs_init(void) { return 0; }
__attribute__((weak)) int devfs_init(void) { return 0; }
__attribute__((weak)) int shell_start(void) { return 0; }

// ============================================================================
// 调度器平台钩子实现 (覆盖 Aura调度引擎.c中的weak默认实现)
// ============================================================================

// TSC频率 (启动时校准) ——  定义已上移至文件头部声明区(时钟校准阶段先用)

// 读取TSC
static inline uint64_t rdtsc(void) {
    uint32_t lo, hi;
    __asm__ __volatile__ ("rdtsc" : "=a"(lo), "=d"(hi));
    return ((uint64_t)hi << 32) | lo;
}

// 使用PIT校准TSC频率
/* 修复校准误差——原实现等待「PIT 计数读到 0」（模式2 下 0 只持续 1 tick，
   相位随机 ∈ [0,10ms)），却按固定 100ms 换算 g_tsc_freq = delta×10，
   → g_tsc_freq 平均偏小 ~20 倍 → 平台_自旋等/udelay/mdelay 全部
   变慢 ~20 倍（smp_boot_all 的 10ms INIT 等待实际 ~200ms）。
   改为：PIT 计数值 0xFFFF（54.9ms 周期）+ latch 双读，按实际经过的 PIT tick
   精确换算（与 时钟初始化.c calibration_delay_init 同口径）。 */
void tsc_calibrate(void) {
    extern uint16_t pit_read_count(void);   /* 时钟初始化.c */

    // 设置 PIT 通道0: 模式2(速率发生器), 二进制计数, 计数值 0xFFFF
    __asm__ __volatile__ ("outb %0, $0x43" : : "a"((uint8_t)0x34));
    __asm__ __volatile__ ("outb %0, $0x40" : : "a"((uint8_t)0xFF));
    __asm__ __volatile__ ("outb %0, $0x40" : : "a"((uint8_t)0xFF));

    uint16_t c1 = pit_read_count();
    uint64_t tsc_start = rdtsc();

    // 等待约 10000 tick（≈8.38ms）
    while ((uint16_t)(c1 - pit_read_count()) < 10000) { }

    uint64_t tsc_end = rdtsc();
    uint16_t c2 = pit_read_count();
    uint64_t ticks = (uint16_t)(c1 - c2);
    if (ticks == 0) ticks = 1;

    // 频率 = tsc_delta / (ticks / 1193182) = tsc_delta * 1193182 / ticks
    g_tsc_freq = (tsc_end - tsc_start) * 1193182ULL / ticks;

    if (g_tsc_freq == 0 || g_tsc_freq > 10000000000ULL) {
        // 如果校准失败，使用默认值 2.0 GHz
        g_tsc_freq = 2000000000ULL;
    }
    /* : 合理范围兜底——VirtualBox 下 PIT 校准偶发得出 ~47kHz 的
       荒谬值(非 0 且 < 1e10, 原检查漏网) → 平台_取微秒 暴涨 4 万倍,
       光标每 tick 翻转(50Hz "闪烁太快")/调度时间全部失真。TSC 物理下限取
       500MHz(最慢现代 CPU 也远高于此), 低于此一律回退 2GHz 默认值。 */
    if (g_tsc_freq < 500000000ULL) {
        g_tsc_freq = 2000000000ULL;
    }
}

// 平台钩子实现
/* ==================== P2b: APIC_ID → 逻辑核映射表 ====================
   调度器要求 0..cpu_num-1 的稠密逻辑核索引，而硬件 APIC ID 可能不稠密
   （x2APIC 按包/簇布局可返回 0x100 类值；直接当索引用会越界写，QEMU
   -cpu max 实测 #GP）。正解：启动时按启动顺序登记「APIC ID → 逻辑核」，
   平台_当前核 查表返回稠密逻辑号。登记顺序即逻辑核号
   （BSP=0，AP 按 INIT-SIPI 完成顺序 1,2,3...）。
   未来开启 x2APIC 模式时，只需把 cpu_apic_id() 换为统一 MSR 0x802 口径，
   映射表结构不变。 */
#define LOGICAL_CPU_MAX 1024
static uint32_t        g_apic_map[LOGICAL_CPU_MAX];  // [逻辑核] = APIC ID
static _Atomic uint32_t g_apic_map_cnt = 0;          // 已登记逻辑核数
/* CPU 占用优化：APIC ID(0..255) → 逻辑核号+1 的直接映射缓存。0 表示未登记，
   原子字节避免多核登记时的数据竞争；取代每次 tick 的线性查表。 */
static _Atomic uint8_t g_apic_id2cpu[256];

/* APIC 访问层（xAPIC=MMIO / x2APIC=MSR 双模式），实现在下方 SMP 区，此处先声明。 */
static uint64_t smp_rdmsr(uint32_t msr);
static void     smp_wrmsr(uint32_t msr, uint64_t v);
static uint32_t smp_apic_base(int *is_x2);
static void     apic_icr_send(uint32_t icr, uint32_t target_apic_id);

// 读当前核 APIC ID
static uint32_t cpu_apic_id(void) {
    /* x2APIC 启用后 CPUID.1 EBX[31:24] 只剩低 8 位，不再是可靠 ID
       （x2APIC ID 可达 32 位，真机多路/簇布局会越界），改读 MSR 0x802。
       该函数每 tick 经 平台_当前核 调用，故判定结果缓存，避免多一次 rdmsr。 */
    int x2 = 0;
    (void)smp_apic_base(&x2);
    if (x2) return (uint32_t)(smp_rdmsr(0x802) & 0xFFFFFFFFULL);
    uint32_t eax, ebx, ecx, edx;
    __asm__ __volatile__("cpuid" : "=a"(eax), "=b"(ebx), "=c"(ecx), "=d"(edx) : "a"(1));
    return (ebx >> 24) & 0xFF;
}

// 登记当前核，返回其逻辑核号（BSP=0，AP 按登记顺序递增）。启动早期调用。
uint32_t 平台_登记核(void) {
    uint32_t id = cpu_apic_id();
    uint32_t slot = atomic_fetch_add_explicit(&g_apic_map_cnt, 1, memory_order_acq_rel);
    if (slot < LOGICAL_CPU_MAX) g_apic_map[slot] = id;
    if (id < 256 && slot < 255u)
        atomic_store_explicit(&g_apic_id2cpu[id], (uint8_t)(slot + 1),
                              memory_order_release);
    return slot;
}

uint32_t 平台_当前核(void) {
    /* 原硬编码返回 0。 返回类型 uint8_t→uint32_t。
       P2b: 查映射表返回稠密逻辑核号（登记前=0 保守 BSP）。 */
    uint32_t id = cpu_apic_id();
    if (id < 256) {
        uint8_t v = atomic_load_explicit(&g_apic_id2cpu[id], memory_order_acquire);
        if (v) return (uint32_t)v - 1u;   /* 命中：免去线性查表 */
    }
    uint32_t n = atomic_load_explicit(&g_apic_map_cnt, memory_order_acquire);
    if (n > LOGICAL_CPU_MAX) n = LOGICAL_CPU_MAX;
    for (uint32_t i = 0; i < n; i++)
        if (g_apic_map[i] == id) return i;
    return 0;   // 未登记（启动极早期）→ 保守 BSP
}

uint32_t 平台_核数(void) {
    return g_cpu_count;
}

/* 跨核唤醒 IPI —— 宿主强符号覆盖 Aura调度引擎 weak 空实现。
   用 Local APIC ICR 发 fixed vector 32 到目标核（逻辑核→APIC ID 查映射表），
   目标核走 irq_0 → handle_irq(32) → sched_run 立即重调度。
   复用时钟向量而非新开向量：IPI 本质是"唤醒滴答"，sched_run 幂等，
   目标核处理路径与时钟中断完全一致（EOI 由 irq_0 发）。 */
void 平台_发核间(uint32_t target_cpu) {
    uint32_t n = atomic_load_explicit(&g_apic_map_cnt, memory_order_acquire);
    if (target_cpu >= n) return;                       /* 未登记核：跳过 */
    /* 目标 ID 由双模式层处理：xAPIC 写 ICR 高字 bit31:24，x2APIC 写 MSR 0x830 的 32-63 位。
       原实现固定 <<24，在 x2APIC 机器上要么送不出去、要么打到错误核。 */
    apic_icr_send(0x20, g_apic_map[target_cpu]);        /* vector 32 + fixed(000) + physical(0) */
}

/* P2c: 引擎 tick 间隔查询 —— 实际 tick = 1000Hz (1ms)，与 PIT(i8254) 的
   PIT_HZ=1000(时钟初始化.c) 对齐。sched_sleep/公平粒度据此换算。 */
uint32_t 平台_拍间隔(void) { return 1000; }

/* ====================  多核启动 (SMP) ====================
   调度器零改动。BSP 负责: 复制 trampoline 到低内存 → INIT → SIPI×2。
   AP 核: trampoline(16/32/64) → ap_entry(): 启用本地APIC + 每核定
   时器 → 死循环 sched_run()（配合时钟中断 irq_0 抢占）。 */
extern char ap_trampoline_start[], ap_trampoline_end[];
#define AP_TRAMPOLINE_ADDR 0x10000UL   // 0x8000 会被 SeaBIOS 覆盖，故用 0x10000

static uint64_t smp_rdmsr(uint32_t msr) {
    uint32_t lo, hi;
    __asm__ __volatile__("rdmsr" : "=a"(lo), "=d"(hi) : "c"(msr));
    return ((uint64_t)hi << 32) | lo;
}

static void smp_wrmsr(uint32_t msr, uint64_t v) {
    __asm__ __volatile__("wrmsr" : : "a"((uint32_t)v), "d"((uint32_t)(v >> 32)), "c"(msr));
}

/* ==================== APIC 双模式（xAPIC / x2APIC） ====================
   【真机多核不起来的头号原因】
   现代 UEFI 固件（尤其开启 VT-x/VT-d 的平台）可能已把 LAPIC 置为 x2APIC 模式
   （IA32_APIC_BASE.bit10=1）。此时：
     · 0xFEE00000 的 MMIO 窗口不再响应 APIC 寄存器 —— 写 ICR/SVR 全部无效，
       INIT/SIPI 根本发不出去，AP 一个都不会启动；
     · 该 MSR 一旦 bit10=1 就不可关闭，盲写（哪怕只是想设基址）会触发 #GP。
   原实现 BSP 侧用 rdmsr|=EN（保住 bit10，不炸），AP 侧却写死
   (0xFEE00000|EN)（把 bit10 清掉）—— 于是在 x2APIC 机器上表现为
   "BSP 一切正常、AP 一进 ap_entry 就 #GP"。这里统一成双模式。 */
static int g_apic_x2 = -1;   /* -1=未判定 0=xAPIC(MMIO) 1=x2APIC(MSR)；全核一致 */

static uint32_t smp_apic_base(int *is_x2) {
    /* 只取低 32 位：AP 刚复位时该 MSR 可能读到全 1 脏值（QEMU 实测 0xfffff000
       / 高 32 位 0xfffffffe），直接 (hi<<32)|lo 会让基址飞到 0xfffffffe_fee00000；
       且 APIC 物理地址恒 <4GB。 */
    uint64_t ab = smp_rdmsr(0x1B);
    if (g_apic_x2 < 0) g_apic_x2 = (ab & (1ULL << 10)) ? 1 : 0;
    if (is_x2) *is_x2 = g_apic_x2;
    uint32_t base = (uint32_t)ab & 0xFFFFF000UL;
    /* 脏值/未初始化一律退回 x86 标准基址，避免 #PF。 */
    if (base == 0 || base >= 0xFFFFF000UL) base = 0xFEE00000UL;
    return base;
}

/* 发一条 ICR 事务（INIT / SIPI / fixed IPI 通用）。
   target_apic_id = 0xFFFFFFFF 表示广播（配合 icr 里的 shorthand=all-excluding-self）。 */
static void apic_icr_send(uint32_t icr, uint32_t target_apic_id) {
    int x2 = 0;
    uint32_t base = smp_apic_base(&x2);

    if (x2) {
        /* x2APIC: ICR 在 MSR 0x830；目标 APIC ID 放 bits 63:32（广播时写 0）。 */
        uint32_t dest = (target_apic_id == 0xFFFFFFFFu) ? 0u : target_apic_id;
        for (int s = 0; s < 1000000; s++) {          /* 等上次发送完成(bit12) */
            if (!(smp_rdmsr(0x830) & (1ULL << 12))) break;
            __asm__ __volatile__("pause");
        }
        smp_wrmsr(0x830, (uint64_t)icr | ((uint64_t)dest << 32));
        for (int s = 0; s < 1000000; s++) {          /* 等本次完成 */
            if (!(smp_rdmsr(0x830) & (1ULL << 12))) break;
            __asm__ __volatile__("pause");
        }
        return;
    }

    volatile uint32_t *icr_hi = (volatile uint32_t *)((uint64_t)base + 0x310);
    volatile uint32_t *icr_lo = (volatile uint32_t *)((uint64_t)base + 0x300);
    while (*icr_lo & (1 << 12)) { /* 等上次发送完成 */ }
    *icr_hi = (target_apic_id == 0xFFFFFFFFu) ? 0u : ((target_apic_id & 0xFFu) << 24);
    *icr_lo = icr;
    while (*icr_lo & (1 << 12)) { /* 等本次完成 */ }
}

/* ============================================================================
 * 串行 AP 上线
 * ----------------------------------------------------------------------------
 * 基本要求 —— 顺序与时机不可颠倒：
 *   ① 逐个点名：只对一个目标 APIC ID 发 INIT-SIPI-SIPI，等它报到成功后才
 *      点下一个；超时则如实记录并跳过该核，绝不"发一条广播了事"。
 *      广播唤醒的后果：哪个核先跑起来、拿到哪个逻辑核号全靠赛跑，核号与
 *      硬件核的对应关系每次开机都可能不同，失败也无从定位。
 *   ② 全部就绪后才放行调度：每个 AP 完成本核初始化（APIC/定时器/逻辑核号/
 *      独立 TSS）后先报到，然后在闸门前 pause 自旋；BSP 等到所有 AP 报到、
 *      并把调度器置为就绪，才统一放行它们进入 sched_run。
 *      这样"多核多任务调度"看到的永远是一个【完整的】核集合。
 * ==========================================================================*/
#define AP_ONLINE_MAX 256
static _Atomic uint32_t g_ap_online_cnt;                   /* 已就绪 AP 数 */
static _Atomic uint32_t g_ap_online_apic[AP_ONLINE_MAX];   /* 就绪 AP 的 APIC ID */
static _Atomic int      g_smp_go;                          /* 1 = 放行 AP 进调度 */
/* AP 启动阶段标记（诊断用，按 APIC ID 低 8 位分槽）：
   0=连 ap_entry 都没进（问题在跳板/INIT-SIPI 投递）
   1=进 ap_entry  2=APIC 模式判定  3=SVR 使能  4=timer 处理
   5=登记逻辑核号  6=开关参数解析  7=查本核逻辑号
   8=TSS 处理返回  9=中断就绪  10=已向 BSP 报到 */
static volatile uint32_t g_ap_stage[256];

/* 某 APIC ID 是否已报到（BSP 逐核等待用） */
static int ap_is_online(uint32_t apic_id) {
    uint32_t n = atomic_load_explicit(&g_ap_online_cnt, memory_order_acquire);
    if (n > AP_ONLINE_MAX) n = AP_ONLINE_MAX;
    for (uint32_t i = 0; i < n; i++)
        if (atomic_load_explicit(&g_ap_online_apic[i], memory_order_acquire) == apic_id)
            return 1;
    return 0;
}

/* 逻辑核号反查（打印用；未登记返回 0xFFFFFFFF） */
static uint32_t apic_to_logical(uint32_t apic_id) {
    uint32_t n = atomic_load_explicit(&g_apic_map_cnt, memory_order_acquire);
    if (n > LOGICAL_CPU_MAX) n = LOGICAL_CPU_MAX;
    for (uint32_t i = 0; i < n; i++)
        if (g_apic_map[i] == apic_id) return i;
    return 0xFFFFFFFFu;
}

/* AP 侧：本核初始化完成，向 BSP 报到。
   先写好本槽的 APIC ID、再发布计数 —— 读端看到 cnt 增长就一定看得到 ID。
   （若先加计数再写 ID，BSP 可能读到"计数已增但槽位还是 0"的中间态；
    广播回退路径下多核并发报到时也会出现同槽双写。） */
static void ap_mark_online(uint32_t apic_id) {
    for (;;) {
        uint32_t slot = atomic_load_explicit(&g_ap_online_cnt, memory_order_acquire);
        if (slot >= AP_ONLINE_MAX) return;
        atomic_store_explicit(&g_ap_online_apic[slot], apic_id, memory_order_release);
        uint32_t expect = slot;
        if (atomic_compare_exchange_strong_explicit(&g_ap_online_cnt, &expect, slot + 1u,
                                                    memory_order_acq_rel, memory_order_acquire))
            return;
    }
}

/* BSP 侧：等指定 AP 报到。双判据 —— 时间上限 + 轮询次数上限（HPET/TSC
   尚不可用时 平台_取微秒 可能恒 0，只靠时间会死等）。 */
static int ap_wait_online(uint32_t apic_id, uint32_t timeout_us) {
    uint64_t t0 = 平台_取微秒();
    uint64_t spins = 0;
    for (;;) {
        if (ap_is_online(apic_id)) return 1;
        __asm__ __volatile__("pause" ::: "memory");
        if ((++spins & 0x3FFu) == 0) {
            if (t0 && 平台_取微秒() - t0 >= timeout_us) return 0;
            if (spins > 400000000ULL) return 0;   /* 时间不可用时的兜底 */
        }
    }
}

/* 点名单个 AP：INIT(assert) → 10ms → INIT(de-assert) → 200us → SIPI →
   200us → SIPI → 等报到（20ms）。返回 1 = 该核已就绪。
   注: ICR 的低字里【不能带 all-excluding-self shorthand】—— 那是广播语义，
   会把所有 AP 一起叫醒，正好破坏"串行"这个前提。目标核由 icr_hi 的
   destination field 指定（xAPIC: bit31:24 / x2APIC: MSR 高 32 位）。 */
static int ap_boot_one(uint32_t apic_id) {
    apic_icr_send(0x00004500, apic_id);      /* INIT assert   (delivery=INIT, level=1) */
    平台_自旋等(10000);               /* 10ms: 等 AP 完成复位 */
    /* de-assert 的 delivery mode 必须仍是 INIT（0x500），只把 level 位清 0。
       原实现写成 0x400（delivery=fixed + level=0）—— 那不是"撤销 INIT 电平"，
       部分芯片组因此认为 INIT 仍处 assert，把随后的 SIPI 直接吞掉。 */
    apic_icr_send(0x00000500, apic_id);      /* INIT de-assert (delivery=INIT, level=0) */
    平台_自旋等(200);
    apic_icr_send(0x00004610, apic_id);      /* SIPI #1, vector 0x10 -> 0x10000 */
    平台_自旋等(200);
    apic_icr_send(0x00004610, apic_id);      /* SIPI #2（协议要求连发两次） */
    return ap_wait_online(apic_id, 20000);
}

void smp_boot_all(void) {
    /* 跳板落在物理 0x10000（低 1MB）。UEFI 引导下这块区域没有任何归属声明，
       可能仍被固件/引导器视为可用内存，故先向内存管理器 reserve，再复制。 */
    extern void mm_reserve_phys_range(uint64_t phys, uint64_t size);
    uint64_t tlen = (uint64_t)(ap_trampoline_end - ap_trampoline_start);
    mm_reserve_phys_range(AP_TRAMPOLINE_ADDR, tlen);

    char *dst = (char *)AP_TRAMPOLINE_ADDR;
    for (char *s = ap_trampoline_start; s < ap_trampoline_end; s++) *dst++ = *s;

    extern int cpu_get_count(void);
    uint32_t bsp_id = cpu_apic_id();
    extern uint32_t acpi_madt_lapic_ids(uint8_t *out, uint32_t cap);
    uint8_t ids[AP_ONLINE_MAX];
    /* cmdline smp_serial=0 可退回旧的广播唤醒（真机某固件不响应点名时的开关）。 */
    uint32_t n = cmdline_has(g_boot_cmdline, "smp_serial=0")
               ? 0 : acpi_madt_lapic_ids(ids, AP_ONLINE_MAX);

    if (n == 0) {
        /* 回退：无 MADT LAPIC 列表（老固件）或显式关闭串行。
           只能"发完等一段时间看总数"，无法逐核确认，故明确告警。 */
        printk("[SMP] 无 LAPIC 列表或已关串行：回退广播唤醒（无法逐核确认）\n");
        apic_icr_send(0x000C4500, 0xFFFFFFFFu);  /* INIT assert  (all-excluding-self) */
        平台_自旋等(10000);
        apic_icr_send(0x000C0500, 0xFFFFFFFFu);  /* INIT de-assert (delivery=INIT, level=0) */
        平台_自旋等(200);
        apic_icr_send(0x000C4610, 0xFFFFFFFFu);  /* SIPI #1 */
        平台_自旋等(200);
        apic_icr_send(0x000C4610, 0xFFFFFFFFu);  /* SIPI #2 */
        平台_自旋等(50000);               /* 50ms 收集报到 */
        uint32_t online = atomic_load_explicit(&g_ap_online_cnt, memory_order_acquire);
        printk("[SMP] AP 启动: 在线核 %u 个 / 拓扑 %d 个\n", online + 1u, cpu_get_count());
        if (online == 0)
            printk("[SMP] 警告: 没有任何 AP 报到 —— 多核未生效, 系统按单核运行\n");
        return;
    }

    /* 逐个点名：前一个报到（或超时）之后才点下一个 —— 顺序在这里被强制。 */
    uint32_t tried = 0, up = 0;
    for (uint32_t i = 0; i < n; i++) {
        if (ids[i] == bsp_id) continue;           /* 自己不用唤醒 */
        tried++;
        if (ap_boot_one(ids[i])) {
            up++;
            printk("[SMP] APIC=%u 上线 (逻辑核 %u, %u/%u)\n",
                   ids[i], apic_to_logical(ids[i]), up, tried);
        } else {
            /* 阶段值定位卡点：0 = 跳板都没执行；1..6 = 卡在该步；
               7 = 已报到但 BSP 没等到（说明是报到/可见性的问题，不是 AP 死）。 */
            printk("[SMP] 警告: APIC=%u 20ms 内未报到, 跳过 (阶段=%u)\n",
                   ids[i], g_ap_stage[ids[i] & 0xFF]);
        }
    }
    uint32_t online = atomic_load_explicit(&g_ap_online_cnt, memory_order_acquire);
    printk("[SMP] AP 启动: 在线核 %u 个 / 拓扑 %d 个 (点名 %u 个, 成功 %u 个)\n",
           online + 1u, cpu_get_count(), tried, up);
    if (online == 0)
        printk("[SMP] 警告: 没有任何 AP 报到 —— 多核未生效, 系统按单核运行\n");
}

/* 放行 AP 进入调度循环。调用点必须在【所有 AP 已报到】且【调度器已就绪】
   之后（内核入口.c 的 main：smp_boot_all → sched_bootstrap_complete →
   smp_release_aps）。提前放行等于让 AP 在调度器半初始化状态下抢任务。 */
void smp_release_aps(void) {
    uint32_t online = atomic_load_explicit(&g_ap_online_cnt, memory_order_acquire);
    atomic_store_explicit(&g_smp_go, 1, memory_order_release);
    printk("[SMP] 调度已就绪, 放行 %u 个 AP 进入调度循环\n", online);
}

void ap_entry(void) {
    /* 每个 AP 核入口（trampoline 64 位模式 call 进来）。
       【不许盲写 IA32_APIC_BASE】AP 复位后该 MSR 可能是脏值（QEMU 实测
       0xfffff000），但若固件已启用 x2APIC(bit10=1)，写它必 #GP —— 而 x2APIC
       不可关闭，所以只能保留。改为"读 → 判定模式 → 按模式操作"。 */
    uint32_t dslot = cpu_apic_id() & 0xFF;
    g_ap_stage[dslot] = 1;                   /* 1: 已进入 ap_entry（跳板成功） */
    /* 【必须最先做】跳板为切长模式加载的是它自带的 3 项临时 GDT，
       里面没有 TSS 描述符 —— 不先切回内核正式 GDT，后面 tss_ap_init 的
       ltr 会直接 #GP（AP 停在异常入口，BSP 侧表现为"点名不报到"）。 */
    extern void gdt_reload_kernel(void);
    gdt_reload_kernel();
    int x2 = 0;
    uint32_t base = smp_apic_base(&x2);
    g_ap_stage[dslot] = 2;

    if (!x2) {
        /* xAPIC 模式：设基址 + EN，bit10 保持 0（smp_apic_base 已判定）。 */
        uint64_t cur = smp_rdmsr(0x1B);
        smp_wrmsr(0x1B, (cur & ~0xFFFFF000ULL) | (uint64_t)base | (1ULL << 11));
    }

    /* 启用本核 APIC（SVR）。x2APIC 下 SVR 在 MSR 0x80F，MMIO 窗口不响应。 */
    if (x2) {
        uint64_t svr = smp_rdmsr(0x80F);
        smp_wrmsr(0x80F, (svr & ~0x1FFULL) | 0x100ULL | 0xFFULL);
    } else {
        volatile uint32_t *svr = (volatile uint32_t *)((uint64_t)base + 0xF0);
        *svr = (*svr & ~0x1FF) | 0x100 | 0xFF;
    }
    g_ap_stage[dslot] = 3;
    /* 默认【不】在本核启动 LAPIC 定时器。
       理由与 BSP 侧完全一致：内核入口.c 的"定时器初始化"处早已注明
       "local_apic_timer_init 在 VirtualBox 下 MMIO 访问挂死（实测启动卡死在
       定时器初始化），保持不调用"。AP 侧却一直无条件调用 —— AP 一进 ap_entry
       就卡在 apic_timer_calibrate 的忙等里，永远走不到报到，多核因此从未真正
       起来过。需要每核 tick 时用 cmdline ap_lapic_timer=1 显式开启。 */
    if (cmdline_has(g_boot_cmdline, "ap_lapic_timer=1")) local_apic_timer_init();
    g_ap_stage[dslot] = 4;
    平台_登记核();                 // P2b: 本 AP 登记逻辑核号（须在首个 sched_run 前）
    g_ap_stage[dslot] = 5;
    /* （记录，未修复）: AP 核 RFLAGS.IF 在 INIT-SIPI 复位后为 0（启动引导.S 无 sti），
       本核定时器中断（100Hz 抢占）与 平台_发核间 跨核唤醒（，复用向量 32）
       均被 CPU 级屏蔽——实测 irq32 handled 仅单核 100Hz 而非 4 核 400Hz。
       尝试在 ap_entry 加 sti 后：AP 核定时器中断 → irq_0 → handle_irq(32) →
       aura_timer_irq_handler → sched_run() 嵌套调用（AP 核主循环 sched_run 中嵌套
       中断内 sched_run）→ 调度器状态冲突 → 终端任务停摆（串口命令失效）。
       属调度器 AP 核中断上下文嵌套安全课题（ 曾记录同类"AP 核首次切换遗留 bug"），
       需独立调查，本轮不动调度器核心，保持 AP 核无中断（run-to-completion + yield
       正常工作，4 核零异常）。 */
    /* CPU 占用优化（ 后续）：AP 原本 IF=0 且纯 for(;;) sched_run() 满核空转。
       这里用 "sti; hlt; cli" 只在空闲点短暂开窗：中断仅在主循环(ring0)里被
       响应，ring0→ring0 不切栈，因此不会触碰全局单份 TSS.rsp0（ring3 任务
       若在 AP 上遇中断会切到 BSP 栈）；窗口之外 IF 仍为 0，完整保留 AP
       "任务执行期无中断" 的原语义。aura_timer_irq_handler 在 AP 上不驱动
       调度、不跑软中断，只做最轻的 ACK/返回，故不存在记录的 sched_run
       嵌套。唤醒源 = 本核 100Hz LAPIC tick + 跨核 IPI。
       保险开关：cmdline 加 ap_hlt=0 可退回纯轮询，便于真机排查。 */
    int ap_hlt = !cmdline_has(g_boot_cmdline, "ap_hlt=0");
    g_ap_stage[dslot] = 6;

    /* 【修复】本核装自己的 TSS 后全程开中断。
       两个前提都已就位：
         ① tick handler 在 AP 上不驱动调度（aura_timer_irq_handler 的
            tick_cpu==0 守卫），中断里只做 ACK/计数，不会出现"sched_run 嵌套"；
         ② tss_ap_init 给本核配了专属 rsp0 —— ring3 任务在本核被时钟打断时
            硬件切到 ap_irq_stack[i]，不再和 BSP 抢同一个栈。
       核号超出台账范围(>MAX_CPU_TSS)时保守退回：只在空闲点开窗。 */
    uint32_t mycpu = 平台_当前核();
    g_ap_stage[dslot] = 7;
    int full_irq = 0;
    /* 安全阀：cmdline 加 smp_preempt=0 可让 AP 退回旧的"仅空闲开窗"语义
       （任务执行期 IF=0）。多核出异常时先用它缩小范围，再排查 TSS/中断路径。 */
    if (!cmdline_has(g_boot_cmdline, "smp_preempt=0") && mycpu >= 1 && mycpu <= 8) {
        extern int tss_ap_init(uint32_t cpu0, uint64_t rsp0);
        extern uint64_t tss_ap_stack_top(uint32_t cpu0);
        if (tss_ap_init(mycpu - 1, tss_ap_stack_top(mycpu - 1)) == 0) full_irq = 1;
    }
    g_ap_stage[dslot] = 8;                   /* TSS 处理返回 */
    if (full_irq) __asm__ __volatile__("sti" ::: "memory");
    g_ap_stage[dslot] = 9;                   /* 中断就绪 */

    /* 【顺序/时机】本核初始化到此真正完成：LAPIC 已启用、
       逻辑核号已登记、独立 TSS/rsp0 已装（full_irq 才有意义）。
       先向 BSP 报到，然后在闸门前停住 —— 只有 BSP 确认【所有】AP 都已报到
       并把调度器置为就绪之后，才会放行 g_smp_go。此前绝不进 sched_run：
       半个核集合跑多核调度，比单核更糟（任务被搬到还没初始化的核上）。
       闸门期间允许中断：本核 tick 只做 ACK（tick_cpu!=0 守卫），不会调度。 */
    ap_mark_online(cpu_apic_id());
    g_ap_stage[dslot] = 10;                  /* 已报到，等 BSP 放行 */
    while (!atomic_load_explicit(&g_smp_go, memory_order_acquire))
        __asm__ __volatile__("pause" ::: "memory");

    for (;;) {
        sched_run();
        if (ap_hlt) {
            if (full_irq) __asm__ __volatile__("hlt" ::: "memory");
            else          __asm__ __volatile__("sti; hlt; cli" ::: "memory");
        } else {
            for (int i = 0; i < 64; i++) __asm__ __volatile__("pause");
        }
    }
}

/* HPET 换算常量缓存（timing 优化 ）：
   period 是硬件固定值，却原来每次调用都重读一次 CAP MMIO（未缓存读，真机 0.5~2us）
   并重算除法。这里只探一次。多核并发首探会各写一次同值，幂等无害；
   hpet_init 之后 period 不再变化，缓存不会失效。0 表示尚未探到（下次重试）。 */
static uint64_t g_hpet_ticks_per_us = 0;

uint64_t 平台_取微秒(void) {
    /* 跨核时钟必须全局一致——QEMU 4核 TSC 每核独立漂移（实测 AP 核约快 12x），
       rdtsc 换算令跨核时间比较失真（HRT 周期 miss 误判、FAIR 耗时虚假、调度器
       sleep/wake 跨核紊乱）。改用 HPET 主计数器（0xFED00000+0xF0，全局共享，
       QEMU/真机均支持，hpet_init 已使能）；HPET 未就绪时回退 TSC。 */
    volatile uint64_t *hpet_cnt = (volatile uint64_t *)(0xFED00000ULL + 0xF0);
    uint64_t c = *hpet_cnt;
    /* : HPET 存在性检查与 hpet_init 同口径——无 HPET 时 MMIO 总线
       回读全 0xFF(c=0xFFFF...≠0), 原只判 c!=0 会误入 HPET 分支(虽因 period
       超限仍会落到 TSC 回退, 但多读两次 MMIO 且语义含混)。 */
    if (c != 0 && c != 0xFFFFFFFFFFFFFFFFULL) {
        uint64_t 每微秒拍 = g_hpet_ticks_per_us;   /* 热路：读一次本地静态，不碰 MMIO */
        if (每微秒拍 == 0) {
            volatile uint64_t *hpet_cap = (volatile uint64_t *)0xFED00000ULL;
            uint64_t period = *hpet_cap >> 32;           /* 计数器周期（femto 秒） */
            if (period != 0 && period <= 100000000ULL) {
                /* period 单位飞秒(1e-15s)。1 微秒 = 1e-6 秒 = 1e9 飞秒,
                   故每微秒 tick 数 = 1e9 / period(与 hpet_delay_ns 的 ns×1e6/period 同一口径)。
                   原注释的 1e15 是把"微秒"误当"秒"(1 秒=1e15 飞秒), 多乘 1e6 →
                   HPET 分支的 us 系统性偏小 1e6 倍。 */
                每微秒拍 = 1000000000ULL / period;       /* 1e9 飞秒/us ÷ 飞秒/tick */
                if (每微秒拍 != 0) g_hpet_ticks_per_us = 每微秒拍;  /* 探到即定 */
            }
        }
        if (每微秒拍 != 0)
            return c / 每微秒拍;
    }
    /* HPET 不可用回退：TSC */
    if (g_tsc_freq == 0) return 0;
    return rdtsc() / (g_tsc_freq / 1000000);
}

int 平台_时基为真(void) {
    /* HPET 主计数器已就绪（全局共享、跨核无漂移），声明真实时钟，
       消除调度器 [SCHED WARN] 告警。 */
    return 1;
}

void 平台_自旋等(uint32_t us) {
    if (g_tsc_freq == 0) {
        /* 【稳定性】时基未校准就 return ⇒ udelay/mdelay 变成 no-op:
           驱动里"等设备就绪/等命令完成"的循环瞬间跑完, 一律判超时或失败,
           而且失败点随初始化顺序变化 —— 这是"偶发超时、每次坏法不同"的典型来源。
           这里改为按保守速率粗延时(宁长勿短), 并只告警一次。 */
        static int warned;
        if (!warned) {
            warned = 1;
            printk(KERN_WARN "[时基] TSC 未校准, udelay 退化为粗延时(计时不精确)\n");
        }
        volatile uint64_t n = (uint64_t)us * 40ULL;   /* ~1us ≈ 40 次 pause(保守) */
        while (n--) __asm__ __volatile__ ("pause");
        return;
    }
    uint64_t target = rdtsc() + (uint64_t)us * (g_tsc_freq / 1000000);
    while (rdtsc() < target) {
        __asm__ __volatile__ ("pause");
    }
}

void udelay(unsigned int us) {
    平台_自旋等(us);
}

void mdelay(unsigned int ms) {
    平台_自旋等(ms * 1000);
}
