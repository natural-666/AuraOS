// ============================================================================
/* 注释规则：二字词语，四字成语，五字短语，极简明了，只述所为，不作解释。 */
// AuraOS 中断控制与架构 v12.1：IRQ 分发 + 底半部 + tasklet + 软中断
// ============================================================================

#include <stdint.h>

/* 模块总线注册（定义在文件末尾） */
int 中断模块注册总线(void);
#include <stdbool.h>
#include <stdatomic.h>
#include <string.h>
#include "Aura内核唯一总契约头.h"

static inline int test_and_set_bit(int nr, volatile void *addr) {
    volatile atomic_ulong *p = addr;
    unsigned long mask = 1UL << nr;
    unsigned long old = atomic_fetch_or_explicit(p, mask, memory_order_relaxed);
    return (old & mask) != 0;
}

// 与 Aura调度引擎 集成：任务唤醒、底半部延后、嵌套计数

// ==================== 常量定义 ====================
#define NR_IRQS                     256         // 最大中断向量数
#define IRQ_NAME_LEN                32          // 中断名称长度
#define MAX_IRQ_ACTIONS             8           // 每个IRQ最多处理程序数
#define MAX_SOFTIRQ                 10          // 软中断类型数
#define MAX_TASKLET                 64          // 最大tasklet数

// 中断标志
#define IRQF_DISABLED               0x00000020  // 禁用中断
#ifndef IRQF_SHARED
#define IRQF_SHARED                 0x00000080  // 共享中断
#endif
#define IRQF_PROBE_SHARED           0x00000100  // 探测共享
#define IRQF_TIMER                  0x00000200  // 定时器中断
#define IRQF_PERCPU                 0x00000400  // 每CPU中断
#define IRQF_NOBALANCING            0x00000800  // 不平衡
#define IRQF_IRQPOLL                0x00001000  // 中断轮询
#define IRQF_ONESHOT                0x00002000  // 单次触发
#define IRQF_NO_SUSPEND             0x00004000  // 不挂起
#define IRQF_FORCE_RESUME           0x00008000  // 强制恢复
#define IRQF_NO_THREAD              0x00010000  // 不线程化
#define IRQF_EARLY_RESUME           0x00020000  // 早期恢复
#define IRQF_COND_SUSPEND           0x00040000  // 条件挂起

// 中断触发类型
#define IRQ_TYPE_NONE               0x00000000
#define IRQ_TYPE_EDGE_RISING        0x00000001
#define IRQ_TYPE_EDGE_FALLING       0x00000002
#define IRQ_TYPE_EDGE_BOTH          (IRQ_TYPE_EDGE_RISING | IRQ_TYPE_EDGE_FALLING)
#define IRQ_TYPE_LEVEL_HIGH         0x00000004
#define IRQ_TYPE_LEVEL_LOW          0x00000008
#define IRQ_TYPE_LEVEL_MASK         (IRQ_TYPE_LEVEL_HIGH | IRQ_TYPE_LEVEL_LOW)
#define IRQ_TYPE_SENSE_MASK         0x0000000f
#define IRQ_TYPE_PROBE              0x00000010

// 软中断类型
enum {
    HI_SOFTIRQ = 0,         // 高优先级tasklet
    TIMER_SOFTIRQ,          // 定时器
    NET_TX_SOFTIRQ,         // 网络发送
    NET_RX_SOFTIRQ,         // 网络接收
    BLOCK_SOFTIRQ,          // 块设备
    IRQ_POLL_SOFTIRQ,       // 中断轮询
    TASKLET_SOFTIRQ,        // 普通tasklet
    软中断,          // 调度
    HRTIMER_SOFTIRQ,        // 高精度定时器
    RCU_SOFTIRQ,            // RCU
    NR_SOFTIRQS
};

// 中断状态（位标志：可独立置位/测试）
enum {
    IRQ_STATUS_NONE      = 0,
    IRQ_STATUS_PENDING   = 1u << 0,     // 等待处理
    IRQ_STATUS_RUNNING   = 1u << 1,     // 正在处理
    IRQ_STATUS_DISABLED  = 1u << 2,     // 已禁用
    IRQ_STATUS_SUSPENDED = 1u << 3,     // 已挂起
};

// ==================== 前向声明 ====================
struct irq_desc;
struct irq_chip;
struct irq_data;
struct irqaction;
struct softirq_action;
struct tasklet_struct;

// ==================== 中断芯片操作 ====================
struct irq_chip {
    const char          *name;
    
    // 启动/关闭中断
    int (*irq_startup)(struct irq_data *data);
    void (*irq_shutdown)(struct irq_data *data);
    
    // 使能/禁用中断
    void (*irq_enable)(struct irq_data *data);
    void (*irq_disable)(struct irq_data *data);
    
    // 应答中断
    void (*irq_ack)(struct irq_data *data);
    void (*irq_mask)(struct irq_data *data);
    void (*irq_mask_ack)(struct irq_data *data);
    void (*irq_unmask)(struct irq_data *data);
    void (*irq_eoi)(struct irq_data *data);
    
    // 设置中断类型
    int (*irq_set_type)(struct irq_data *data, unsigned int flow_type);
    
    // 设置唤醒
    int (*irq_set_wake)(struct irq_data *data, unsigned int on);
    
    // 其他操作
    void (*irq_bus_lock)(struct irq_data *data);
    void (*irq_bus_sync_unlock)(struct irq_data *data);
};

// ==================== 中断数据 ====================
struct irq_data {
    uint32_t            irq;            // 中断号
    unsigned long       hwirq;          // 硬件中断号
    uint32_t            mask;           // 掩码
    struct irq_chip     *chip;          // 中断芯片
    void                *chip_data;     // 芯片私有数据
    struct irq_desc     *desc;          // 中断描述符
};

// ==================== 中断动作 ====================
struct irqaction {
    irq_handler_t       handler;        // 处理函数
    void                *dev_id;        // 设备ID
    void                *percpu_dev_id; // 每CPU设备ID
    struct irqaction    *next;          // 下一个处理程序
    uint32_t            flags;          // 标志
    const char          *name;          // 名称
    struct irq_desc     *desc;          // 所属中断描述符
    
    // [适配Aura调度引擎] 等待此中断的任务
    uint32_t            wait_tid;
    atomic_bool         triggered;
};

// ==================== 中断描述符 ====================
struct irq_desc {
    struct irq_data     irq_data;       // 中断数据
    struct irqaction    *action;        // 处理程序链表
    atomic_uint         status;         // 状态（原子读改写：handler 与 disable_irq 并发不丢位）
    uint32_t            trigger;        // 触发类型（IRQ_TYPE_*，0=未指定）
    uint32_t            depth;          // 禁用深度
    uint32_t            wake_depth;     // 唤醒深度
    uint32_t            irq_count;      // 中断计数
    uint32_t            irqs_unhandled; // 未处理计数
    spinlock_t          lock;           // 锁
    atomic_flag         threads_active; // 线程活跃标志
    
    // 统计
    uint64_t            last_unhandled;
    atomic_uint         handled_count;
    
    // [适配Aura调度引擎] 底半部任务
    uint32_t            bh_tid;         // 底半部任务ID (保留字段)
    void                *bh_work;       // 底半部回调对象指针 (原 bh_tid 存指针会 64→32 截断)
    atomic_bool         bh_pending;     // 底半部待处理
};

// ==================== 软中断动作 ====================
struct softirq_action {
    void (*action)(struct softirq_action *);
    void *data;
};

// ==================== Tasklet结构 ====================
struct tasklet_struct {
    struct tasklet_struct *next;
    unsigned long state;
    atomic_int count;
    void (*func)(unsigned long);
    unsigned long data;
};

// Tasklet状态
enum {
    TASKLET_STATE_SCHED = 0,    // 已调度
    TASKLET_STATE_RUN = 1,      // 正在运行
};

// ==================== 全局变量 ====================
static struct irq_desc irq_desc[NR_IRQS];
static struct softirq_action softirq_vec[NR_SOFTIRQS];
static atomic_uint softirq_pending = 0;

/* P1: per-CPU 中断嵌套状态（原全局单份会让他核误判上下文）。
   槽索引取本核 LAPIC ID（IA32_APIC_BASE+0x20 的 bits24-31）；APIC 未就绪回退槽 0。
   槽按 64 字节对齐，避免核间伪共享。 */
#define IRQ_CPU_SLOTS 256   /* xAPIC ID 是 8 位 ⇒ 0..255 */
struct irq_cpu_state {
    atomic_int  nested;   /* 本核中断嵌套深度（>0 即中断上下文） */
    atomic_int  serving;  /* 本核正在服务的中断号 +1；0=不在中断中（静态零初始化即正确） */
} __attribute__((aligned(64)));  /* sizeof 取整到 64 ⇒ 一核一缓存行 */
static struct irq_cpu_state g_irq_cpu[IRQ_CPU_SLOTS];

/* 本核槽索引。rdmsr 只在 enter/exit 各调一次，不是热路径。 */
static inline unsigned int irq_cpu_slot(void) {
    uint32_t lo, hi;
    __asm__ __volatile__("rdmsr" : "=a"(lo), "=d"(hi) : "c"(0x1Bu));  /* IA32_APIC_BASE */
    /* 【稳定性】判据必须是"APIC 全局使能位(bit11)已置且基址非零":
       原来只判 lo==0, 在"APIC 已使能但未映射/走 x2APIC"的真机上判据不成立,
       会去读 0xFEE0_0020 → 未映射页错误, 且此函数在中断路径里, 直接三重故障。
       与 irq_lapic_eoi 使用同一判据。 */
    if ((lo & 0x800u) == 0 || (lo & 0xFFFFF000u) == 0) return 0;
    volatile uint32_t *id_reg = (volatile uint32_t *)(uintptr_t)((lo & 0xFFFFF000u) + 0x20u);
    uint32_t id = (*id_reg >> 24) & 0xFFu;
    return id < IRQ_CPU_SLOTS ? id : 0;
}

// Tasklet
static struct tasklet_struct *tasklet_vec = NULL;
static struct tasklet_struct *tasklet_hi_vec = NULL;
static spinlock_t tasklet_lock;

// [适配Aura调度引擎] 中断等待表
static struct {
    uint32_t tid;
    atomic_bool waiting;
    atomic_bool completed;
} irq_wait_table[NR_IRQS];

// ==================== 中断芯片默认操作 ====================

/* 前向声明；非 x86 提供空桩，保证用户态测试可编译。 */
#ifdef ARCH_X86_64
static inline void pic_send_eoi(unsigned int irq);
#else
static inline void pic_send_eoi(unsigned int irq) { (void)irq; }
#endif

static void default_irq_enable(struct irq_data *data) { }
static void default_irq_disable(struct irq_data *data) { }
static void default_irq_ack(struct irq_data *data) { }
static void default_irq_mask(struct irq_data *data) { }
static void default_irq_unmask(struct irq_data *data) { }
/* 默认挂 PIC EOI；ack/eoi 为 NULL 会使 EOI 永不发，同源中断无限重入。 */
/* EOI 统一出口：LAPIC EOI 必须发，否则 in-service 位不清、该向量永不再来
   （“网卡中断只来一次”即此症状）。8259 EOI 仅在 irq<8 时补发，顺序先 LAPIC 后 PIC。 */
static void pic_send_eoi(unsigned int irq);      /* 前向声明 */

/* 早应答：进入 handler 前发 LAPIC EOI。长跳会抛弃 ISR 栈帧，尾部 EOI 不执行；
   结束时不得重复 EOI，否则会清掉嵌套中断的 in-service 位。 */
static void irq_lapic_eoi(void) {
    uint32_t lo, hi;
    __asm__ __volatile__("rdmsr" : "=a"(lo), "=d"(hi) : "c"(0x1Bu));  /* IA32_APIC_BASE */
    if (!(lo & 0x800u)) return;  /* bit11=APIC 全局使能；未使能时基址不可信，禁止写 */
    volatile uint32_t *lapic_eoi = (volatile uint32_t *)(uintptr_t)((lo & 0xFFFFF000u) + 0xB0u);
    *lapic_eoi = 0;
}
static void default_irq_eoi(struct irq_data *data) { (void)data; }  /* 已由入口统一早应答 */
static void pic_irq_ack(struct irq_data *data) {
    /* 仅应答 IRQ0-15；对 LAPIC 向量写 8259 会误清 in-service 位。 */
    if (data && data->irq < 16) pic_send_eoi(data->irq);
}

static struct irq_chip no_irq_chip = {
    .name           = "none",
    .irq_startup    = NULL,
    .irq_shutdown   = NULL,
    .irq_enable     = default_irq_enable,
    .irq_disable    = default_irq_disable,
    .irq_ack        = pic_irq_ack,
    .irq_mask       = default_irq_mask,
    .irq_unmask     = default_irq_unmask,
    .irq_eoi        = default_irq_eoi,
};

// ==================== 中断描述符管理 ====================

struct irq_desc *irq_to_desc(unsigned int irq) {
    return (irq < NR_IRQS) ? &irq_desc[irq] : NULL;
}

static void init_irq_desc(struct irq_desc *desc, int irq) {
    memset(desc, 0, sizeof(*desc));
    desc->irq_data.irq = irq;
    desc->irq_data.desc = desc;
    desc->irq_data.chip = &no_irq_chip;
    desc->status = IRQ_STATUS_NONE;
    desc->depth = 1;  // 默认禁用
    spin_lock_init(&desc->lock);
    atomic_init(&desc->handled_count, 0);
    atomic_init(&desc->bh_pending, false);
    desc->bh_tid = 0;
}

// ==================== 中断使能/禁用 ====================

/* 临界区原语：desc->lock 不关中断，任务上下文持锁会被本核时钟中断自死锁。 */
static inline unsigned long irq_ctrl_save(void);
static inline void irq_ctrl_restore(unsigned long f);

static void __disable_irq(struct irq_desc *desc) {
    desc->depth++;
    if (desc->depth == 1) {
        /* 位标志一律原子读改写：handler 侧不持 desc->lock，
           普通 |= 与之并发会互相覆盖（丢掉 DISABLED 位）。 */
        atomic_fetch_or(&desc->status, IRQ_STATUS_DISABLED);
        if (desc->irq_data.chip->irq_disable)
            desc->irq_data.chip->irq_disable(&desc->irq_data);
    }
}

static void __enable_irq(struct irq_desc *desc) {
    if (desc->depth == 0) {
        WARN_ON(1);
        return;
    }
    
    desc->depth--;
    if (desc->depth == 0) {
        atomic_fetch_and(&desc->status, ~(uint32_t)IRQ_STATUS_DISABLED);
        if (desc->irq_data.chip->irq_enable)
            desc->irq_data.chip->irq_enable(&desc->irq_data);
    }
}

void disable_irq(unsigned int irq) {
    struct irq_desc *desc = irq_to_desc(irq);
    if (!desc) return;
    
    unsigned long f = irq_ctrl_save();
    spin_lock(&desc->lock);
    __disable_irq(desc);
    spin_unlock(&desc->lock);
    irq_ctrl_restore(f);
}

void enable_irq(unsigned int irq) {
    struct irq_desc *desc = irq_to_desc(irq);
    if (!desc) return;
    
    unsigned long f = irq_ctrl_save();
    spin_lock(&desc->lock);
    __enable_irq(desc);
    spin_unlock(&desc->lock);
    irq_ctrl_restore(f);
}

void disable_irq_nosync(unsigned int irq) {
    disable_irq(irq);
}

/* 显式设置触发类型：先交给 chip（若实现），成功后更新描述符。
   电平线在 handle_irq 中按此先 mask 再 EOI，防止 handler 执行期间重投递。 */
int irq_set_type(unsigned int irq, unsigned int flow_type) {
    struct irq_desc *desc = irq_to_desc(irq);
    if (!desc) return -EINVAL;
    int ret = 0;
    unsigned long f = irq_ctrl_save();
    spin_lock(&desc->lock);
    if (desc->irq_data.chip && desc->irq_data.chip->irq_set_type)
        ret = desc->irq_data.chip->irq_set_type(&desc->irq_data, flow_type);
    if (ret == 0)
        desc->trigger = flow_type & IRQ_TYPE_SENSE_MASK;
    spin_unlock(&desc->lock);
    irq_ctrl_restore(f);
    return ret;
}

// ==================== 中断注册/注销 ====================

static int __setup_irq(struct irq_desc *desc, struct irqaction *new) {
    struct irqaction *old, **p;
    unsigned long flags = new->flags;
    
    // 共享需双方都声明 IRQF_SHARED
    old = desc->action;
    if (old) {
        if (!(old->flags & IRQF_SHARED) || !(flags & IRQF_SHARED)) {
            return -EBUSY;
        }
    }
    /* 触发类型：IRQF_TRIGGER_* 与 IRQ_TYPE_* 同编码，记录在 desc 供分发判定。
       共享线以任一 action 指定的类型为准（先到先设）。 */
    if ((flags & IRQ_TYPE_SENSE_MASK) && desc->trigger == IRQ_TYPE_NONE)
        desc->trigger = flags & IRQ_TYPE_SENSE_MASK;
    
    // 追加 action。链长上限即分发快照上限：第 9 个必须注册失败，
    // 否则"注册成功但永远收不到中断"（分发端只能截断）。
    p = &desc->action;
    int n = 0;
    while (*p) {
        p = &(*p)->next;
        n++;
    }
    if (n >= MAX_IRQ_ACTIONS) return -ENOMEM;
    *p = new;
    new->desc = desc;
    
    // 等待标志
    atomic_init(&new->triggered, false);
    new->wait_tid = 0;
    
    return 0;
}

int request_irq(unsigned int irq, irq_handler_t handler, 
                unsigned long flags, const char *name, void *dev_id) {
    struct irq_desc *desc;
    struct irqaction *action;
    
    if (irq >= NR_IRQS || !handler) return -EINVAL;
    
    desc = irq_to_desc(irq);
    if (!desc) return -EINVAL;
    
    action = kcalloc(1, sizeof(struct irqaction), GFP_KERNEL);
    if (!action) return -ENOMEM;
    
    action->handler = handler;
    action->flags = flags;
    action->name = name;
    action->dev_id = dev_id;
    
    unsigned long f = irq_ctrl_save();
    spin_lock(&desc->lock);
    int ret = __setup_irq(desc, action);
    if (ret) {
        spin_unlock(&desc->lock);
        irq_ctrl_restore(f);
        kfree(action);
        return ret;
    }
    
    // 首次使能
    if (desc->depth > 0)
        __enable_irq(desc);
    spin_unlock(&desc->lock);
    irq_ctrl_restore(f);
    
    return 0;
}

void free_irq(unsigned int irq, void *dev_id) {
    struct irq_desc *desc = irq_to_desc(irq);
    struct irqaction **p, *action;
    
    if (!desc) return;
    
    unsigned long f = irq_ctrl_save();
    spin_lock(&desc->lock);
    
    p = &desc->action;
    while ((action = *p)) {
        if (action->dev_id == dev_id) {
            *p = action->next;
            kfree(action);
            break;
        }
        p = &action->next;
    }
    
    // 如果没有处理程序了，禁用中断
    if (!desc->action && desc->depth == 0)
        __disable_irq(desc);
    
    spin_unlock(&desc->lock);
    irq_ctrl_restore(f);
}

// ==================== [适配Aura调度引擎] 中断等待机制 ====================

// 等待中断发生 (阻塞当前任务)
int wait_for_irq(unsigned int irq, uint32_t timeout_ms) {
    struct irq_desc *desc = irq_to_desc(irq);
    if (!desc) return -EINVAL;
    
    uint32_t tid = sched_current_tid();
    if (tid == 0) return -EINVAL;  // 不在任务上下文
    
    // 登记等待
    /* 【稳定性】顺序必须是"先清完成标志, 最后置 waiting":
       若先置 waiting 再清 completed, 中断恰落在这两行之间(另一核置 completed=true),
       会被下一行清掉 → 已到达的事件被当成未到达, 白等整超时并返回 -ETIMEDOUT。 */
    atomic_store(&irq_wait_table[irq].completed, false);
    irq_wait_table[irq].tid = tid;
    atomic_store(&irq_wait_table[irq].waiting, true);
    
    /* 必须持 desc->lock 遍历：free_irq 在锁内摘链 kfree，无锁遍历会 UAF。 */
    struct irqaction *action;
    {
        unsigned long lf = irq_ctrl_save();
        spin_lock(&desc->lock);
        for (action = desc->action; action; action = action->next) {
            action->wait_tid = tid;
            atomic_store(&action->triggered, false);
        }
        spin_unlock(&desc->lock);
        irq_ctrl_restore(lf);
    }
    
    // 按真实毫秒睡眠；勿用 tick 数（旧实现会放大 10 倍）
    /* 登记与入睡之间可能已到达：先复查 completed，避免白等整超时。 */
    if (!atomic_load(&irq_wait_table[irq].completed))
        sched_sleep_ms(timeout_ms ? timeout_ms : 1);
    
    // 读取完成标志
    bool completed = atomic_load(&irq_wait_table[irq].completed);
    
    // 清理等待
    atomic_store(&irq_wait_table[irq].waiting, false);
    irq_wait_table[irq].tid = 0;

    /* 超时也清 action->wait_tid；持锁与 free_irq 互斥。 */
    {
        unsigned long lf = irq_ctrl_save();
        spin_lock(&desc->lock);
        for (action = desc->action; action; action = action->next)
            action->wait_tid = 0;
        spin_unlock(&desc->lock);
        irq_ctrl_restore(lf);
    }
    
    return completed ? 0 : -ETIMEDOUT;
}

// 唤醒等待中断的任务
static void irq_wake_task(unsigned int irq) {
    if (irq >= NR_IRQS) return;
    
    if (atomic_load(&irq_wait_table[irq].waiting)) {
        atomic_store(&irq_wait_table[irq].completed, true);
        sched_wake(irq_wait_table[irq].tid);
    }
}

// ==================== 中断处理 ====================

/* 中断安全临界区：desc->action 读侧需"关中断+自旋"（裸 spin_lock 不关中断，
   会被本核时钟中断重入自死锁）。读侧锁内只做快照，锁外调用 handler，
   避免与 free_irq 锁内摘链 kfree 的 UAF。 */
static inline unsigned long irq_ctrl_save(void) {
    unsigned long f;
    __asm__ __volatile__("pushfq\n\tpopq %0\n\tcli" : "=r"(f) : : "memory");
    return f;
}
static inline void irq_ctrl_restore(unsigned long f) {
    __asm__ __volatile__("pushq %0\n\tpopfq" : : "r"(f) : "memory");
}

static void handle_irq_event(struct irq_desc *desc) {
    /* 定长快照：上限即注册上限 MAX_IRQ_ACTIONS，无需动态分配 */
    struct { irq_handler_t handler; void *dev_id; } snap[MAX_IRQ_ACTIONS];
    int n = 0;

    unsigned long f = irq_ctrl_save();
    spin_lock(&desc->lock);
    /* 常见情形是每线一个 handler：直接取一组指针，省掉链表遍历。 */
    struct irqaction *first = desc->action;
    if (first && !first->next) {
        snap[0].handler = first->handler;
        snap[0].dev_id  = first->dev_id;
        n = 1;
    } else {
        for (struct irqaction *a = first; a && n < MAX_IRQ_ACTIONS; a = a->next) {
            snap[n].handler = a->handler;
            snap[n].dev_id  = a->dev_id;
            n++;
        }
    }
    spin_unlock(&desc->lock);
    irq_ctrl_restore(f);

    /* 锁外调用：快照已脱离链表，与 free_irq 的 kfree 无 UAF 窗口。 */
    for (int i = 0; i < n; i++) {
        if (!snap[i].handler) continue;
        int ret = snap[i].handler(desc->irq_data.irq, snap[i].dev_id);
        if (ret == IRQ_HANDLED)
            atomic_fetch_add(&desc->handled_count, 1);
    }

    // 唤醒等待者
    irq_wake_task(desc->irq_data.irq);
}

/* 登记本核正在服务的中断号。长跳抛弃 ISR 栈帧会使尾部 EOI 不执行，
   该向量永久 in-service、时钟停走；收口见 irq_abandon_ctx。 */
/* 长跳前调用：清 RUNNING、恢复电平屏蔽、退嵌套；服务登记必须 per-CPU。 */
void irq_abandon_ctx(void) {
    struct irq_cpu_state *st = &g_irq_cpu[irq_cpu_slot()];
    int v = atomic_exchange(&st->serving, 0);
    if (v == 0) return;                        /* 不在中断上下文: 无需收口 */
    struct irq_desc *desc = irq_to_desc((unsigned int)(v - 1));
    if (desc) {
        atomic_fetch_and(&desc->status, ~(uint32_t)IRQ_STATUS_RUNNING);
        /* 电平线在入口被 mask；长跳跳过正常收尾，必须在这里补 unmask，
           否则该线永久静默。 */
        if ((desc->trigger & IRQ_TYPE_LEVEL_MASK) &&
            desc->irq_data.chip && desc->irq_data.chip->irq_unmask)
            desc->irq_data.chip->irq_unmask(&desc->irq_data);
    }
    atomic_fetch_sub(&st->nested, 1);
}

// 顶层中断处理入口
void handle_irq(unsigned int irq) {
    struct irq_desc *desc = irq_to_desc(irq);
    
    /* 先判 desc==NULL，避免解引用空指针。 */
    if (!desc) return;

    /* 槽只取一次（rdmsr 读 LAPIC ID 不便宜）。 */
    struct irq_cpu_state *st = &g_irq_cpu[irq_cpu_slot()];
    struct irq_chip *chip = desc->irq_data.chip;

    /* 【稳定性】正处于 disable 状态的向量仍会到达(电平线尤其如此): 原实现照样
       执行 handler, 等于 disable_irq 语义失效; 且空桩 chip 不撤线, EOI 后线仍有效
       → 反复重投形成中断风暴。这里只应答+EOI, 不跑 handler。 */
    if (desc->status & IRQ_STATUS_DISABLED) {
        desc->irqs_unhandled++;
        if (chip && chip->irq_ack)
            chip->irq_ack(&desc->irq_data);
        irq_lapic_eoi();
        return;
    }

    /* 无 handler 也必须 ack/EOI，否则该向量永久静默。 */
    if (!desc->action) {
        desc->irqs_unhandled++;
        if (chip && chip->irq_ack)
            chip->irq_ack(&desc->irq_data);
        irq_lapic_eoi();
        return;
    }

    /* 重入挡板：电平线在本核 handler 执行期间再次投递时丢弃本次。
       源线仍有效时，handler 返回后（unmask/EOI 之后）会正常重投，不丢事件。 */
    if (desc->status & IRQ_STATUS_RUNNING) {
        desc->irqs_unhandled++;
        if (chip && chip->irq_ack)
            chip->irq_ack(&desc->irq_data);
        irq_lapic_eoi();
        return;
    }
    
    // 只计本核嵌套
    atomic_fetch_add(&st->nested, 1);
    /* 【稳定性】serving 必须"先存旧值、退出时写回"而不是退出时直接置 0:
       若本核在 handler 里重新开中断并发生嵌套中断 B, B 会把 serving 改成 B+1,
       B 返回后置 0 —— 此时外层 A 尚未结束, irq_abandon_ctx 看到 0 就直接 return,
       于是 nested 不减(该核 in_irq() 永久为真)、RUNNING 残留、电平线不 unmask,
       该中断从此永久静默。 */
    int prev_serving = atomic_exchange(&st->serving, (int)irq + 1);
    
    /* 早应答须在 handler 前：长跳抛弃栈帧，尾部 EOI 不执行。
       电平触发必须先 mask 再 EOI，否则 handler 执行期间线仍有效，会立即重投。 */
    int level = (desc->trigger & IRQ_TYPE_LEVEL_MASK) != 0;
    if (level) {
        if (chip && chip->irq_mask_ack) {
            chip->irq_mask_ack(&desc->irq_data);
        } else {
            if (chip && chip->irq_mask) chip->irq_mask(&desc->irq_data);
            if (chip && chip->irq_ack)  chip->irq_ack(&desc->irq_data);
        }
    } else if (chip && chip->irq_ack) {
        chip->irq_ack(&desc->irq_data);
    }
    irq_lapic_eoi();
    
    // 执行 handler
    /* 用原子位操作：本路径不持 desc->lock，普通读改写会覆盖 disable_irq
       在锁内置的 DISABLED 位（表现为"已禁用仍派发"或计数永久偏移）。 */
    atomic_fetch_or(&desc->status, IRQ_STATUS_RUNNING);
    handle_irq_event(desc);
    atomic_fetch_and(&desc->status, ~(uint32_t)IRQ_STATUS_RUNNING);
    
    /* 电平线收尾再放行；边沿线无需 unmask。 */
    if (level && chip && chip->irq_unmask)
        chip->irq_unmask(&desc->irq_data);
    
    // 撤登记、退嵌套；结束不重复 EOI（serving 写回进入前的值，见上）
    atomic_store(&st->serving, prev_serving);
    atomic_fetch_sub(&st->nested, 1);
}

// ==================== 软中断 ====================

void open_softirq(int nr, void (*action)(struct softirq_action *), void *data) {
    if (nr >= NR_SOFTIRQS) return;
    softirq_vec[nr].action = action;
    softirq_vec[nr].data = data;
}

void raise_softirq(unsigned int nr) {
    if (nr >= NR_SOFTIRQS) return;
    atomic_fetch_or(&softirq_pending, BIT(nr));
}

/* 软中断执行点：原 tasklet 挂链后无人消费（softirq_task_entry 零调用者）。
   现由时钟 tick 有界 drain：最多 MAX_SOFTIRQ_RESTART 轮，避免软中断饥饿。
   drain 在开中断状态执行，与 Linux do_softirq 语义一致。 */
#define MAX_SOFTIRQ_RESTART 4u

/* 执行一轮待处理软中断。返回本轮实际执行的动作数。 */
static unsigned int softirq_drain_once(void)
{
    uint32_t pending = atomic_exchange(&softirq_pending, 0);
    if (!pending) return 0;
    unsigned int ran = 0;
    for (int i = 0; i < NR_SOFTIRQS; i++) {
        if (!(pending & BIT(i))) continue;
        if (softirq_vec[i].action) {
            softirq_vec[i].action(&softirq_vec[i]);
            ran++;
        }
    }
    return ran;
}

/* tick 处调用：有界 drain，raise 过的动作至少执行一次。 */
unsigned int softirq_drain(void)
{
    unsigned int total = 0;
    for (unsigned int round = 0; round < MAX_SOFTIRQ_RESTART; round++) {
        unsigned int ran = softirq_drain_once();
        if (ran == 0) break;
        total += ran;
    }
    return total;
}

/* 兼容入口：单次有界 drain 后返回；used 防死代码删除。 */
__attribute__((used))
static void softirq_task_entry(void *arg)
{
    (void)arg;
    // 有界返回
    (void)softirq_drain();
}


// ==================== Tasklet ====================

void tasklet_init(struct tasklet_struct *t, void (*func)(unsigned long), unsigned long data) {
    t->next = NULL;
    t->state = 0;
    atomic_init(&t->count, 0);
    t->func = func;
    t->data = data;
}

void tasklet_schedule(struct tasklet_struct *t) {
    if (!test_and_set_bit(TASKLET_STATE_SCHED, &t->state)) {
        /* 【稳定性】必须关中断再取锁：消费端在 IF=0 的中断上下文
           （tick 的 softirq_drain）里取同一把锁；本侧若开中断持锁，
           PIT 落在持锁窗口内，中断侧就自旋等自己 —— 整核硬死锁。 */
        unsigned long f = irq_ctrl_save();
        spin_lock(&tasklet_lock);
        t->next = tasklet_vec;
        tasklet_vec = t;
        spin_unlock(&tasklet_lock);
        irq_ctrl_restore(f);
        
        raise_softirq(TASKLET_SOFTIRQ);
    }
}

void tasklet_hi_schedule(struct tasklet_struct *t) {
    if (!test_and_set_bit(TASKLET_STATE_SCHED, &t->state)) {
        /* 同上：生产者一律关中断持锁，避免与中断侧消费者同核自死锁。 */
        unsigned long f = irq_ctrl_save();
        spin_lock(&tasklet_lock);
        t->next = tasklet_hi_vec;
        tasklet_hi_vec = t;
        spin_unlock(&tasklet_lock);
        irq_ctrl_restore(f);
        
        raise_softirq(HI_SOFTIRQ);
    }
}

static void tasklet_action(struct softirq_action *a) {
    (void)a;
    struct tasklet_struct *list;
    
    /* 摘链与置 RUN 必须在同一临界区：注销侧持同一把锁判"是否在链/在跑"，
       否则存在"已摘链但 RUN 未置"的空档，会把马上要执行的对象释放掉。 */
    unsigned long f = irq_ctrl_save();
    spin_lock(&tasklet_lock);
    list = tasklet_vec;
    tasklet_vec = NULL;
    for (struct tasklet_struct *p = list; p; p = p->next)
        set_bit(TASKLET_STATE_RUN, &p->state);
    spin_unlock(&tasklet_lock);
    irq_ctrl_restore(f);
    
    while (list) {
        struct tasklet_struct *t = list;
        list = list->next;
        
        /* 先清 SCHED 再执行：否则执行期间 tasklet_schedule(t) 会因
           "已调度" 判定被吞，count>0 的重排也必然失败。 */
        clear_bit(TASKLET_STATE_SCHED, &t->state);
        if (atomic_load(&t->count) == 0) {
            t->func(t->data);
        } else {
            // count>0：留待 enable 后重排
            tasklet_schedule(t);
        }
        clear_bit(TASKLET_STATE_RUN, &t->state);
    }
}

/* 高优先级消费者；原 HI_SOFTIRQ 无消费者，回调永不执行。 */
static void tasklet_hi_action(struct softirq_action *a) {
    (void)a;
    struct tasklet_struct *list;

    /* 同 tasklet_action：摘链与置 RUN 同一临界区。 */
    unsigned long f = irq_ctrl_save();
    spin_lock(&tasklet_lock);
    list = tasklet_hi_vec;
    tasklet_hi_vec = NULL;
    for (struct tasklet_struct *p = list; p; p = p->next)
        set_bit(TASKLET_STATE_RUN, &p->state);
    spin_unlock(&tasklet_lock);
    irq_ctrl_restore(f);

    while (list) {
        struct tasklet_struct *t = list;
        list = list->next;

        /* 同 tasklet_action：先清位，否则本分支的重排被 state 位挡住。 */
        clear_bit(TASKLET_STATE_SCHED, &t->state);
        if (atomic_load(&t->count) == 0) {
            t->func(t->data);
        } else {
            tasklet_hi_schedule(t);  /* 保持高优先级队列，不回落到普通 vec */
        }
        clear_bit(TASKLET_STATE_RUN, &t->state);
    }
}

// ==================== [适配Aura调度引擎] 底半部机制 ====================

/* 委托 tasklet；原每 IRQ 常驻空转任务浪费调度且与演示 tid 冲突。 */
struct irq_bh_work {
    struct tasklet_struct tlet;
    void (*func)(unsigned long);
    unsigned long data;
};

static void irq_bh_tasklet_func(unsigned long data) {
    struct irq_bh_work *w = (struct irq_bh_work *)data;
    if (w && w->func) w->func(w->data);
}

// 调度底半部
void irq_schedule_bh(unsigned int irq) {
    struct irq_desc *desc = irq_to_desc(irq);
    if (!desc) return;

    /* 回调由 irq_register_bh 提供 */
    /* 取指针与挂链都在 desc->lock 内：锁外取指针会与注销赛跑，
       把已经 kfree 的 tasklet 挂进队列（UAF）。 */
    unsigned long f = irq_ctrl_save();
    spin_lock(&desc->lock);
    struct irq_bh_work *w = (struct irq_bh_work *)desc->bh_work;
    if (w) tasklet_schedule(&w->tlet);
    spin_unlock(&desc->lock);
    irq_ctrl_restore(f);
}

/* 注册 BH 回调；重复注册返回 -EBUSY。 */
int irq_register_bh(unsigned int irq, void (*func)(unsigned long), unsigned long data) {
    struct irq_desc *desc = irq_to_desc(irq);
    if (!desc || !func) return -EINVAL;

    struct irq_bh_work *w = kcalloc(1, sizeof(*w), GFP_KERNEL);
    if (!w) return -ENOMEM;

    w->func = func;
    w->data = data;
    tasklet_init(&w->tlet, irq_bh_tasklet_func, (unsigned long)(uintptr_t)w);

    /* 先分配后判重：判重与登记在锁内，避免两处注册都通过检查后互相覆盖。 */
    unsigned long f = irq_ctrl_save();
    spin_lock(&desc->lock);
    if (desc->bh_work) {
        spin_unlock(&desc->lock);
        irq_ctrl_restore(f);
        kfree(w);
        return -EBUSY;
    }
    desc->bh_work = w;
    spin_unlock(&desc->lock);
    irq_ctrl_restore(f);
    return 0;
}

/* 从两条 tasklet 队列摘除 t（调用方须持 tasklet_lock）。 */
static void tasklet_unlink_locked(struct tasklet_struct *t) {
    struct tasklet_struct **pp;
    for (pp = &tasklet_vec; *pp; pp = &(*pp)->next) {
        if (*pp == t) { *pp = t->next; t->next = NULL; break; }
    }
    for (pp = &tasklet_hi_vec; *pp; pp = &(*pp)->next) {
        if (*pp == t) { *pp = t->next; t->next = NULL; break; }
    }
}

/* 注销专用：摘链 + 等 RUN 清零。返回 0 表示可安全释放，-1 表示回调仍在执行。
   消费端跑在中断上下文（IF=0），此处不可关中断死等：恢复 IF 后空转，
   让本核 tick 有机会把回调跑完。超时宁可泄漏，也不能释放正在使用的对象。 */
static int irq_tasklet_kill(struct tasklet_struct *t) {
    for (unsigned int i = 0; i < 100000u; i++) {
        clear_bit(TASKLET_STATE_SCHED, &t->state);
        unsigned long f = irq_ctrl_save();
        spin_lock(&tasklet_lock);
        tasklet_unlink_locked(t);
        bool running = test_bit(TASKLET_STATE_RUN, &t->state) != 0;
        spin_unlock(&tasklet_lock);
        irq_ctrl_restore(f);
        if (!running) return 0;
        __asm__ __volatile__("pause");
    }
    return -1;
}

void irq_unregister_bh(unsigned int irq) {
    struct irq_desc *desc = irq_to_desc(irq);
    if (!desc) return;

    /* 先在锁内摘除登记：此后不会再有新的 irq_schedule_bh 挂这个 tasklet。 */
    unsigned long f = irq_ctrl_save();
    spin_lock(&desc->lock);
    struct irq_bh_work *w = (struct irq_bh_work *)desc->bh_work;
    desc->bh_work = NULL;
    spin_unlock(&desc->lock);
    irq_ctrl_restore(f);

    if (!w) return;

    /* 直接 kfree 会让仍在队列上（或正在执行）的回调读到已释放内存：
       先摘链、等 RUN 清零再释放。 */
    if (irq_tasklet_kill(&w->tlet) == 0)
        kfree(w);
    else
        printk(KERN_WARN "irq: bh tasklet still running, work leaked\n");
}

// ==================== 初始化 ====================

void irq_init(void) {
    int i;
    
    // 描述符
    for (i = 0; i < NR_IRQS; i++) {
        init_irq_desc(&irq_desc[i], i);
    }
    
    // 等待表
    for (i = 0; i < NR_IRQS; i++) {
        irq_wait_table[i].tid = 0;
        atomic_init(&irq_wait_table[i].waiting, false);
        atomic_init(&irq_wait_table[i].completed, false);
    }
    
    // tasklet 锁
    spin_lock_init(&tasklet_lock);
    
    // 注册软中断
    open_softirq(TASKLET_SOFTIRQ, tasklet_action, NULL);
    open_softirq(HI_SOFTIRQ, tasklet_hi_action, NULL);  /* 高优先级 tasklet 的消费者 */

    /* 软中断由 tick 的 softirq_drain 消费，不需要常驻任务。 */

    /* 不要在这里传 KERN_INFO：契约头里它就是字面量 "[INFO] "，
       printk 自己还会再加一层级别前缀，串口上会变成 "[INFO] [INFO] ..."。 */
    printk("Interrupt controller initialized\n");
    (void)中断模块注册总线();
}

// ==================== 查询函数 ====================

bool in_interrupt(void) {
    /* per-CPU：只回答本核是否在中断上下文。 */
    return atomic_load(&g_irq_cpu[irq_cpu_slot()].nested) > 0;
}

bool in_irq(void) {
    return atomic_load(&g_irq_cpu[irq_cpu_slot()].nested) > 0;
}

uint32_t get_irq_count(unsigned int irq) {
    struct irq_desc *desc = irq_to_desc(irq);
    return desc ? atomic_load(&desc->handled_count) : 0;
}

// ==================== x86特定代码 ====================

#ifdef ARCH_X86_64

// PIC端口
#define PIC1_COMMAND    0x20
#define PIC1_DATA       0x21
#define PIC2_COMMAND    0xA0
#define PIC2_DATA       0xA1

#define ICW1_ICW4       0x01
#define ICW1_SINGLE     0x02
#define ICW1_INTERVAL4  0x04
#define ICW1_LEVEL      0x08
#define ICW1_INIT       0x10

#define ICW4_8086       0x01
#define ICW4_AUTO       0x02
#define ICW4_BUF_SLAVE  0x08
#define ICW4_BUF_MASTER 0x0C
#define ICW4_SFNM       0x10

// IO 端口读写
static inline uint8_t aura_inb(uint16_t port) {
    uint8_t ret;
    __asm__ volatile ("inb %w1, %b0" : "=a"(ret) : "Nd"(port));
    return ret;
}

static inline void aura_outb(uint8_t val, uint16_t port) {
    __asm__ volatile ("outb %b0, %w1" : : "a"(val), "Nd"(port));
}

// 发送EOI
static inline void pic_send_eoi(unsigned int irq) {
    if (irq >= 8) {
        __asm__ volatile ("outb %b0, %w1" : : "a"((uint8_t)0x20), "Nd"(PIC2_COMMAND));
    }
    __asm__ volatile ("outb %b0, %w1" : : "a"((uint8_t)0x20), "Nd"(PIC1_COMMAND));
}

// 初始化PIC
/* 删除重复 pic_init（中断初始化.c 版生效，内核入口.c 唯一调用点解析到它） */

#endif /* ARCH_X86_64 */

/* ==================== 模块总线注册 ====================
   把中断服务接上总线：注册/注销/计数。驱动不再直接 extern request_irq。
   注册点放在 irq_init() 末尾，保证早于所有驱动的探测。 */
#include "模块总线.h"

static long 中断_方法_注册(void *参, uint32_t 参长, void *返, uint32_t 返长)
{
    if (!参 || 参长 < sizeof(中断_注册请求) || !返 || 返长 < sizeof(中断_应答))
        return 总线_错_参数;
    中断_注册请求 *问 = (中断_注册请求 *)参;
    中断_应答 *答 = (中断_应答 *)返;
    答->结果 = request_irq(问->中断号,
                           (irq_handler_t)(uintptr_t)问->处理函数,
                           (unsigned long)问->标志,
                           问->名字 ? 问->名字 : "bus",
                           (void *)(uintptr_t)问->设备标识);
    return 总线_成功;
}

static long 中断_方法_注销(void *参, uint32_t 参长, void *返, uint32_t 返长)
{
    if (!参 || 参长 < sizeof(中断_注册请求)) return 总线_错_参数;
    中断_注册请求 *问 = (中断_注册请求 *)参;
    free_irq(问->中断号, (void *)(uintptr_t)问->设备标识);
    if (返 && 返长 >= sizeof(中断_应答)) ((中断_应答 *)返)->结果 = 0;
    return 总线_成功;
}

static long 中断_方法_计数(void *参, uint32_t 参长, void *返, uint32_t 返长)
{
    if (!参 || 参长 < sizeof(uint32_t) || !返 || 返长 < sizeof(中断_计数应答))
        return 总线_错_参数;
    uint32_t 号 = *(uint32_t *)参;
    ((中断_计数应答 *)返)->次数 = get_irq_count(号);
    return 总线_成功;
}

/* 【软中断迁移】排空软中断从"时钟中断里顺手做"改为
   "中断模块任务里做"。tick 只负责投递一条消息（并合并），真正的执行发生
   在任务上下文 —— 中断上下文不再扛软中断的工作量。 */
volatile uint32_t g_软中断已投递;
int 软中断_有挂起(void) { return atomic_load_explicit(&softirq_pending, memory_order_relaxed) != 0; }

static uint32_t g_软中断排空次数;
static long 中断_方法_排空软中断(void *参, uint32_t 参长, void *返, uint32_t 返长)
{
    (void)参; (void)参长;
    unsigned int 数 = softirq_drain();
    g_软中断已投递 = 0;
    g_软中断排空次数++;
    if (g_软中断排空次数 <= 3) {
        extern int printk_impl(const char *, ...);
        printk_impl("[软中断] 模块任务排空 #%u（本轮执行 %u 项）\n",
                    (unsigned)g_软中断排空次数, 数);
    }
    if (返 && 返长 >= sizeof(unsigned int)) *(unsigned int *)返 = 数;
    return 总线_成功;
}

static const 模块方法表项 中断_方法表[] = {
    { 中断方法_注册, 0, "注册", 中断_方法_注册 },
    { 中断方法_注销, 0, "注销", 中断_方法_注销 },
    { 中断方法_计数, 0, "计数", 中断_方法_计数 },
    { 0x0004u, 0, "排空软中断", 中断_方法_排空软中断 },
};

static const 模块服务描述 中断_服务描述 = {
    0x0100u, "中断控制", 中断_方法表,
    (uint32_t)(sizeof(中断_方法表)/sizeof(中断_方法表[0]))
};

int 中断模块注册总线(void)
{
    /* 【模块任务自注册】向调度器声明本模块的调度实体：
       策略=2 周期=2000us 预算=200us。软中断排空要跟得上时钟 */
    {
        extern int 模块任务_自注册(uint16_t, void (*)(void *), int, uint32_t, uint32_t);
        (void)模块任务_自注册(256u, (void (*)(void *))0, 2, 2000u, 200u);
    }
    return 模块总线_注册(&中断_服务描述);
}


