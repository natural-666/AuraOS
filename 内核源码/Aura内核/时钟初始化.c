// ============================================================================
/* 注释规则：二字词语，四字成语，五字短语，极简明了，只述所为，不作解释。 */
// AuraOS时钟初始化模块
// 功能: PIT/HPET/APIC定时器初始化
// 适配Aura调度引擎
// ============================================================================

#include <stdint.h>
#include <stddef.h>
#include "Aura内核唯一总契约头.h"

// PIT端口
#define PIT_CMD     0x43
#define PIT_DATA0   0x40
#define PIT_DATA1   0x41
#define PIT_DATA2   0x42

// PIT频率
#define PIT_FREQ    1193182
#define PIT_HZ      1000  // 1KHz

// HPET寄存器
#define HPET_BASE       0xFED00000
#define HPET_GEN_CAP    0x00
#define HPET_GEN_CFG    0x10
#define HPET_MAIN_CNT   0xF0
#define HPET_TIMER0_CFG 0x100
#define HPET_TIMER0_CMP 0x108

// TSC频率
static uint64_t tsc_freq = 0;
// APIC 定时器分频后真实频率（Hz），启动时用 HPET 校准（µs 级 one-shot 的前提）
static uint64_t apic_timer_hz = 0;

// 延时函数 (粗略)
void io_wait(void) {
    __asm__ __volatile__ ("outb %%al, $0x80" : : "a"(0));
}

// PIT初始化
void pit_init(void) {
    uint16_t divisor = PIT_FREQ / PIT_HZ;
    
    // 设置模式: 通道0, 模式3(方波), 二进制计数
    __asm__ __volatile__ (
        "movb $0x36, %%al\n"  // 00110110
        "outb %%al, $0x43\n"
        :
        :
        : "al"
    );
    
    io_wait();
    
    // 设置分频器
    __asm__ __volatile__ (
        "movb %b0, %%al\n"
        "outb %%al, $0x40\n"
        "movb %b1, %%al\n"
        "outb %%al, $0x40\n"
        :
        : "r"((uint8_t)(divisor & 0xFF)), "r"((uint8_t)(divisor >> 8))
        : "al"
    );
}

/* 【动态节拍】按"距下一个事件的微秒数"重编 PIT 通道0。
   借鉴 LiteOS 的 OsSchedSetNextExpireTime + 时钟重挂思路，但实现是自研的：
   不去换中断源，只改 PIT 的分频值 —— 空闲时把节拍放宽到 50ms（20Hz），
   有事件时收紧到 1ms（1kHz）。PIT 计数上限 65536，故 50ms 是安全上限。
   注意：时间基准仍是 HPET（平台_取微秒），节拍变慢不影响计时精度。 */
void pit_set_period_us(uint32_t 微秒) {
    if (微秒 < 1000u)  微秒 = 1000u;      /* 最细节拍 1ms */
    if (微秒 > 50000u) 微秒 = 50000u;     /* 通道0 计数上限内 */
    uint32_t 分频 = (uint32_t)((uint64_t)PIT_FREQ * (uint64_t)微秒 / 1000000ULL);
    if (分频 == 0u)     分频 = 1u;
    if (分频 > 65535u)  分频 = 65535u;

    __asm__ __volatile__ (
        "movb $0x36, %%al\n"
        "outb %%al, $0x43\n"
        :
        :
        : "al"
    );
    io_wait();
    __asm__ __volatile__ (
        "movb %b0, %%al\n"
        "outb %%al, $0x40\n"
        "movb %b1, %%al\n"
        "outb %%al, $0x40\n"
        :
        : "r"((uint8_t)(分频 & 0xFFu)), "r"((uint8_t)(分频 >> 8))
        : "al"
    );
}

// 读取PIT计数器
uint16_t pit_read_count(void) {
    /* 补 "al" clobber 声明 + 修复 %al 未转义（%%al）——原内联汇编
       改写了 al 却未声明 clobber（规范缺陷），且 %al 被 GCC 当操作数占位符
       解析（无操作数时报 "operand number missing"）。 */
    __asm__ __volatile__ ("movb $0x00, %%al; outb %%al, $0x43" : : : "al");
    
    uint8_t low, high;
    __asm__ __volatile__ (
        "inb $0x40, %0"
        : "=a"(low)
    );
    __asm__ __volatile__ (
        "inb $0x40, %0"
        : "=a"(high)
    );
    
    return (high << 8) | low;
}

// 延时 (微秒级，使用PIT)
/* 修复 16 位回绕——原 target = start - delta 直接 uint16 减法，
   当 delta > 0xFFFF（us > 54.9ms）回绕两次错乱；且 PIT 模式0 计数到 0 停止
   （current 恒 0 < 下溢的 target）时提前退出。改为分段等待（每段 ≤ 0xFFFF tick）
   + 计数器停在 0 时重装模式2 继续。 */
void pit_delay_us(uint32_t us) {
    uint64_t total = (uint64_t)us * PIT_FREQ / 1000000;   /* 所需 PIT tick 总数 */
    while (total > 0) {
        uint32_t chunk = (total > 0xFFFF) ? 0xFFFF : (uint32_t)total;
        uint16_t start = pit_read_count();
        for (;;) {
            uint16_t cur = pit_read_count();
            if (cur == 0) {
                /* 模式0 到期计数器停住：重装模式2（0xFFFF）继续计时 */
                __asm__ __volatile__ ("outb %0, $0x43" : : "a"((uint8_t)0x34));
                __asm__ __volatile__ ("outb %0, $0x40" : : "a"((uint8_t)0xFF));
                __asm__ __volatile__ ("outb %0, $0x40" : : "a"((uint8_t)0xFF));
                start = 0;   /* 重装后自 0xFFFF 递减：(start-cur) 自 1 递增 */
                continue;
            }
            if ((uint16_t)(start - cur) >= (uint16_t)chunk) break;
        }
        total -= chunk;
    }
}

// HPET周期（飞秒）——hpet_init 保存，供 hpet_delay_ns 换算
static uint64_t hpet_period_fs = 0;

// HPET初始化
int hpet_init(void) {
    /* 页表默认未映射 HPET MMIO（0xFED00000），直接读会 #PF
       （QEMU 实测 v=0e CR2=fed00000）。先做 2MB 恒等映射。*/
    map_page_2m(HPET_BASE, HPET_BASE);

    // 检查HPET是否存在 (通过ACPI)
    // 简化: 直接尝试访问HPET寄存器
    
    volatile uint64_t *hpet_cap = (volatile uint64_t *)HPET_BASE;
    uint64_t cap = *hpet_cap;
    
    /* 存在性校验加强——无 HPET 硬件时 MMIO 总线回读 0xFFFFFFFF/0，
       原实现只判 0，0xFFFFFFFF 会误判"存在" → 返回 0（成功），
       平台_取微秒 等读假 HPET 计数得到垃圾时间。 */
    uint32_t rev_vendor = (uint32_t)cap;   /* [31:16]=VendorID, [15:0]=RevID */
    if (rev_vendor == 0 || rev_vendor == 0xFFFFFFFF) {
        hpet_period_fs = 0;
        return -1;  // HPET不存在
    }
    
    // 获取HPET频率
    uint64_t hpet_period = (cap >> 32) & 0xFFFFFFFF;
    if (hpet_period == 0) { hpet_period_fs = 0; return -1; }
    hpet_period_fs = hpet_period;
    
    // 启用HPET主计数器
    volatile uint64_t *hpet_cfg = (volatile uint64_t *)(HPET_BASE + HPET_GEN_CFG);
    *hpet_cfg |= 0x01;  // 启用位
    
    return 0;
}

// 读取HPET计数器
uint64_t hpet_read(void) {
    volatile uint64_t *hpet_cnt = (volatile uint64_t *)(HPET_BASE + HPET_MAIN_CNT);
    return *hpet_cnt;
}

// 延时 (使用HPET)
/* 修复单位错误——主计数器每 tick 耗时 hpet_period 飞秒（约 10-100ns），
   原实现把计数差直接当 ns 比较（差 ~10^4 倍，延时虚短），且未保存 period。
   现按保存的 period 正确换算：所需计数 = ns × 10^6 / period。 */
void hpet_delay_ns(uint64_t ns) {
    if (hpet_period_fs == 0) { io_wait(); return; }   /* HPET 未就绪：退化为 I/O 延时 */
    uint64_t start = hpet_read();
    uint64_t target = ns * 1000000ULL / hpet_period_fs;
    while (hpet_read() - start < target);
}

// 读取TSC
uint64_t rdtsc(void) {
    uint32_t low, high;
    __asm__ __volatile__ (
        "rdtsc"
        : "=a"(low), "=d"(high)
    );
    return ((uint64_t)high << 32) | low;
}

// 校准窗口：等待的 PIT tick 数（10000 tick ≈ 8.38ms；PIT 计数值 0xFFFF=54.9ms 周期内不回绕）
#define CAL_PIT_TICKS 10000

// 校准延时循环
/* 两处修复——
   ① 自足化：显式初始化 PIT 通道 0（模式2 速率发生器, 计数值 0xFFFF）。
      原实现依赖 BIOS/SeaBIOS 已初始化 PIT；若 PIT 通道 0 复位后计数值为 0
      （UEFI 路径/部分模拟器），pit_read_count 恒 0 → (start-cur) 恒 0 < 1000
      → 死循环卡死（QEMU 上因 SeaBIOS 已配 mode3 而未暴露）。
   ② 换算系数修正：1000 tick = 1000/1193182 s ≈ 0.838ms，不是 1ms。
      原 ×1000 使 tsc_freq 偏小 16.2% → local_apic_timer_init 初始计数
      = tsc_freq/16/100 偏小 → APIC 定时器实际 ~119Hz 而非 100Hz
      （注：该 19% 失真仅作用于已停用的 LAPIC 100Hz 路径；当前启动走 PIT 1ms，
       平台_拍间隔 已改为 1000，sched_sleep 不再偏短）。
      正确换算: tsc_freq = tsc_delta × PIT_FREQ / 实测tick数。 */
void calibration_delay_init(void) {
    /* 显式初始化 PIT 通道 0: 模式2(速率发生器), 二进制计数, 计数值 0xFFFF */
    __asm__ __volatile__ ("outb %0, $0x43" : : "a"((uint8_t)0x34));
    __asm__ __volatile__ ("outb %0, $0x40" : : "a"((uint8_t)0xFF));
    __asm__ __volatile__ ("outb %0, $0x40" : : "a"((uint8_t)0xFF));

    uint16_t start_count = pit_read_count();
    uint64_t start_tsc = rdtsc();

    // 等待PIT计数器减少 CAL_PIT_TICKS 个tick (约8.38ms)
    while ((uint16_t)(start_count - pit_read_count()) < CAL_PIT_TICKS) { }

    uint64_t end_tsc = rdtsc();
    uint16_t cur_count = pit_read_count();

    // 计算TSC频率 (Hz): delta_tsc / (elapsed_tick / PIT_FREQ)
    uint64_t elapsed = (uint16_t)(start_count - cur_count);
    if (elapsed == 0) elapsed = 1;
    tsc_freq = (end_tsc - start_tsc) * PIT_FREQ / elapsed;

    /* 校准失败兜底（同 tsc_calibrate 的 2GHz 默认值） */
    if (tsc_freq == 0 || tsc_freq > 10000000000ULL) {
        tsc_freq = 2000000000ULL;
    }
}

// TSC延时 (微秒)
void tsc_delay_us(uint32_t us) {
    /* 未校准（tsc_freq==0）时 target=0 会立即返回（假延时），
       与 平台_自旋等 的 g_tsc_freq==0 守卫保持一致。 */
    if (tsc_freq < 1000000) return;
    uint64_t start = rdtsc();
    uint64_t target = (tsc_freq / 1000000) * us;
    while (rdtsc() - start < target);
}

// 获取TSC频率
uint64_t get_tsc_freq(void) {
    return tsc_freq;
}

/* 硬实时：用 HPET 校准 APIC timer 分频后的真实频率。
   不能用 tsc_freq 近似总线频率 —— TSC 会睿频，且总线频率与 TSC 未必相等；
   one-shot 要达到 µs 级绝对精度，必须实测 APIC timer 计数速率。
   方法：设最大初始计数，用 HPET 测一段真实时间，读当前计数差值换算出频率。 */
static void apic_timer_calibrate(uint64_t apic_base) {
    volatile uint32_t *timer_div  = (volatile uint32_t *)(apic_base + 0x3E0);
    volatile uint32_t *timer_init = (volatile uint32_t *)(apic_base + 0x380);
    volatile uint32_t *timer_cur  = (volatile uint32_t *)(apic_base + 0x390);
    volatile uint32_t *timer_cfg  = (volatile uint32_t *)(apic_base + 0x320);

    *timer_div  = 0x03;          // 分频 16
    *timer_cfg  = 32;            // one-shot（停住，不触发中断）
    *timer_init = 0xFFFFFFFFu;   // 最大初始计数

    // HPET 测时（与 平台_取微秒 同源：0xFED00000 主计数器）
    volatile uint64_t *hpet_cnt = (volatile uint64_t *)(0xFED00000ULL + 0xF0);
    volatile uint64_t *hpet_cap = (volatile uint64_t *)0xFED00000ULL;
    uint64_t period = *hpet_cap >> 32;
    /* : 同 平台_取微秒 的单位修正——1 微秒 = 1e9 飞秒(非 1e15) */
    uint64_t ticks_per_us = (period != 0 && period <= 100000000ULL)
                          ? (1000000000ULL / period) : 0;

    uint64_t h0 = ticks_per_us ? *hpet_cnt : 0;
    tsc_delay_us(10000);                       // 等 10ms（TSC 延时，独立于 HPET）
    uint32_t cur = *timer_cur;
    uint64_t us_elapsed = 10000;
    if (ticks_per_us) {
        uint64_t h1 = *hpet_cnt;
        uint64_t du = (h1 - h0) / ticks_per_us;
        if (du != 0) us_elapsed = du;
    }
    uint32_t elapsed = 0xFFFFFFFFu - cur;      // 这 10ms 内递减的计数值
    apic_timer_hz = (uint64_t)elapsed * 1000000ULL / us_elapsed;
    if (apic_timer_hz == 0) apic_timer_hz = (tsc_freq ? tsc_freq : 2000000000ULL) / 16;  // 兜底
}

/* Local APIC 定时器初始化
 * ----------------------------------------------------------------------------
 * 【调用现状 · 核实】不是"未接入"：
 *   · AP 核：ap_entry()（内核入口.c:1466）在启用本核 LAPIC 后调用 → 每核自有
 *     100Hz 定时器中断（向量 32）。这是本函数的实际调用点。
 *   · BSP 主线：不调用它 —— BSP 的节拍由 PIT(IRQ0) 提供（内核入口.c:907 附近
 *     的说明）。AP 核在 INIT-SIPI 复位后 RFLAGS.IF=0，定时器中断实际被屏蔽，
 *     这是已知的 AP 抢占未生效问题，属调度器中断嵌套安全课题，
 *     不在本模块强行"接上 BSP"。
 * 结论：保留现状，只把调用关系写清楚，避免被误读为死代码。 */
void local_apic_timer_init(void) {
    // 获取Local APIC基址
    uint32_t eax, edx;
    __asm__ __volatile__ (
        "rdmsr"
        : "=a"(eax), "=d"(edx)
        : "c"(0x1B)
    );
    
    /* 只取低32位——AP 的 IA32_APIC_BASE 高32位是 0xfffffffe（保留位全1），
       保留 EDX 会让基址飞到 0xfffffffe_fee00000 → #PF。APIC 物理地址恒 <4GB。 */
    uint64_t apic_base = (uint64_t)(eax & 0xFFFFF000);
    
    /* UEFI/OVMF 已映射 LAPIC MMIO(0xFEE00000), 不再重复映射以免页表冲突。
       直接访问物理地址(virt=phys 恒等映射)。 */
    
    // 定时器寄存器偏移
    volatile uint32_t *timer_div = (volatile uint32_t *)(apic_base + 0x3E0);
    volatile uint32_t *timer_init = (volatile uint32_t *)(apic_base + 0x380);
    volatile uint32_t *timer_cfg = (volatile uint32_t *)(apic_base + 0x320);
    
    // 设置分频器 (除以16)
    *timer_div = 0x03;
    // 先校准 APIC timer 真实频率（HPET 实测），再据此设 100Hz
    apic_timer_calibrate(apic_base);
    
    // 设置定时器模式 (周期性)
    *timer_cfg = 0x20000 | 32;  // 周期性模式，向量32
    
    // 设置初始计数 (100Hz)，用校准后的真实频率
    uint64_t hz = apic_timer_hz ? apic_timer_hz : ((tsc_freq ? tsc_freq : 2000000000ULL) / 16);
    *timer_init = (uint32_t)(hz / 100);
}

/* 硬实时：one-shot 定时器 —— us 微秒后触发一次中断（向量 32）。
   把固定周期 tick（10ms）换成「指向最近 deadline」的精确唤醒，使实时任务的
   调度延迟进入 100µs 以内，而不是 10ms 的粒度。
   注意：APIC timer 分频后频率 = 总线频率/16；此处用 tsc_freq 近似总线频率
   （与 local_apic_timer_init 同口径）。真机若总线频率与 TSC 明显不同，需单独
   校准 APIC timer 频率才能保证 µs 级绝对精度。 */
void apic_timer_oneshot(uint32_t us) {
    uint32_t eax, edx;
    __asm__ __volatile__("rdmsr" : "=a"(eax), "=d"(edx) : "c"(0x1B));
    uint64_t apic_base = (uint64_t)(eax & 0xFFFFF000);
    volatile uint32_t *timer_div  = (volatile uint32_t *)(apic_base + 0x3E0);
    volatile uint32_t *timer_init = (volatile uint32_t *)(apic_base + 0x380);
    volatile uint32_t *timer_cfg  = (volatile uint32_t *)(apic_base + 0x320);
    if (us == 0) us = 1;
    /* 用 HPET 校准后的真实频率（不再是 tsc_freq 近似总线频率），
       µs 级 one-shot 绝对精度才有保证。 */
    uint64_t hz = apic_timer_hz ? apic_timer_hz : ((tsc_freq ? tsc_freq : 2000000000ULL) / 16);
    uint64_t cnt = (uint64_t)us * hz / 1000000ULL;
    if (cnt == 0) cnt = 1;
    *timer_div  = 0x03;      // 分频 16
    *timer_init = (uint32_t)cnt;
    *timer_cfg  = 32;        // one-shot（bit17=0 非周期），向量 32
}

/* 【UI 心跳自愈】把 LVT 定时器恢复为 100Hz 周期模式(若已被切成 one-shot)。
   apic_timer_oneshot() 的语义是"改模式 + 打一发", 重挂只在调用它的那条分支内;
   分支条件一旦此后为假, BSP 定时器打完最后一发就永久沉默 —— 现场表现为
   "顶栏时钟停走, 而键盘(poll)与输出(另一条路径)完全正常"。
   周期模式下本函数零副作用(只读一次 LVT 判断)。 */
void apic_timer_keep_periodic(void) {
    /* 【必须的门槛】校准未完成时(apic_timer_hz==0)一律不碰定时器寄存器:
       apic_timer_calibrate() 正是把 LVT 设成 one-shot + 最大计数来测频率, 此刻若
       被 tick 打断并"顺手恢复周期", 测出的频率与随后写入的初始计数全错 ——
       实测后果: 定时器沉默(顶栏时钟停走/光标停闪)甚至启动卡死。
       自愈的前提是"知道正确值", 而正确值来自校准完成。 */
    if (!apic_timer_hz) return;
    uint32_t eax, edx;
    __asm__ __volatile__("rdmsr" : "=a"(eax), "=d"(edx) : "c"(0x1B));
    uint64_t apic_base = (uint64_t)(eax & 0xFFFFF000);
    volatile uint32_t *timer_div  = (volatile uint32_t *)(apic_base + 0x3E0);
    volatile uint32_t *timer_init = (volatile uint32_t *)(apic_base + 0x380);
    volatile uint32_t *timer_cfg  = (volatile uint32_t *)(apic_base + 0x320);
    if ((*timer_cfg & 0x20000u) == 0) {          /* 不在周期模式 → 恢复 */
        uint64_t hz = apic_timer_hz ? apic_timer_hz : ((tsc_freq ? tsc_freq : 2000000000ULL) / 16);
        *timer_div  = 0x03;
        *timer_cfg  = 0x20000u | 32;             /* 周期, 向量 32 */
        *timer_init = (uint32_t)(hz / 100);      /* 100Hz */
    }
}

/* CPU 占用优化：默认 1ms 节拍已由 PIT 提供，屏蔽本核 LAPIC 定时器，
   消除与 PIT 共用向量 32 造成的第二个周期性中断源（原每 tick 自挂 1ms
   one-shot 会让 tick 数翻倍）。只置 mask 位(bit16)，保留向量与模式；
   硬实时 deadline 出现时 apic_timer_oneshot() 重写 LVT 会自动解除 mask。 */
void apic_timer_stop(void) {
    uint32_t eax, edx;
    __asm__ __volatile__("rdmsr" : "=a"(eax), "=d"(edx) : "c"(0x1B));
    uint64_t apic_base = (uint64_t)(eax & 0xFFFFF000);
    volatile uint32_t *timer_cfg = (volatile uint32_t *)(apic_base + 0x320);
    if (!(*timer_cfg & (1u << 16)))
        *timer_cfg |= (1u << 16);
}

// 平台时间获取 (微秒)
/* P2a 修复: 删除此处重复定义 —— 与 内核入口.c 的 平台_取微秒
   (用 g_tsc_freq + 0 保护) 构成双强符号，靠 Makefile 的
   --allow-multiple-definition 静默取第一个（链接顺序决定，行为不定）。
   实际生效的是 内核入口.c 版本（更健壮），此处为死符号，删除。 */

/* 删除重复 mdelay/udelay（内核入口.c 版生效，用 g_tsc_freq+0 保护）。
   tsc_delay_us 保留供本文件内部使用。 */
