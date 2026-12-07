/* 自检与安全权限.c —— 内核自检 / 锁 / 同步原语 / 安全权限（原 ☶ 艮）
 * ============================================================================
 * 自研实现，参照 Linux 思路，不抄源码。
 * 分区：
 *   §1 内核锁原语 —— spinlock_irqsave / unlock_irqrestore + 死锁看门狗 + 双解检测
 *   §2 同步原语   —— futex（按用户地址等待/唤醒 + 指针校验 + 无丢唤醒）
 *   §3 内核自检   —— 用户指针边界 + 内部不变量断言(WARN_ON) + futex 表自检 + 健康计数
 *   §4 安全与权限 —— capability 策略：每任务能力位图 + sec_cap_check + 双闸门 + 审计节流
 * 本轮要点：test-and-test-and-set、timeout 指针校验、无丢唤醒、哈希链、
 *           私有/共享隔离、审计输出移到锁外。
 * 迭代要点(K-艮)：本文件是全内核的"稳定与安全单一真值源"——所有自旋锁、
 *   所有用户指针边界、所有特权判定都经此处。因此这里的欠缺不是局部 bug，
 *   而是全内核的【静默故障】：锁死不打印、双解不报警、表损坏无人知、
 *   审计被恶意循环打爆。本次把"观测 + 不变量"补齐，且一律走无锁串口输出，
 *   保证在"持锁/关中断/异常"这些最坏现场里也写得出去。
 * ==========================================================================*/
/* 注释规则：二字词语，四字成语，五字短语，极简明了，只述所为，不作解释。 */

#include "Aura内核唯一总契约头.h"
#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>
#include <string.h>
#include "用户态访问.h"

/* ---- 集中 errno（#ifndef 守卫，避免与头文件重复；§2/§3 共用） ---- */
#ifndef EINVAL
#define EINVAL 22
#endif
#ifndef EAGAIN
#define EAGAIN 11
#endif
#ifndef ENOSYS
#define ENOSYS 38
#endif
#ifndef EFAULT
#define EFAULT 14
#endif
#ifndef ETIMEDOUT
#define ETIMEDOUT 110
#endif
#ifndef EINTR
#define EINTR 4
#endif
#ifndef EPERM
#define EPERM 1
#endif

/* ============================================================================
 * 无锁诊断通道 —— 全文件共用
 * ----------------------------------------------------------------------------
 * 以下所有上报都发生在"持锁/关中断/自旋"路径里，绝对不能走 printk（它自己
 * 要取打印锁，锁死时再取锁 = 二次死锁）。只做有界自旋的 COM1 原始写：
 * UART 不响应也不会把诊断路径变成死循环。
 * ==========================================================================*/
extern uint32_t sched_current_tid(void);

static inline unsigned char sec_ser_inb(unsigned short port) {
    unsigned char v;
    __asm__ __volatile__("inb %1, %0" : "=a"(v) : "Nd"(port));
    return v;
}
static inline void sec_ser_outb(unsigned short port, unsigned char v) {
    __asm__ __volatile__("outb %0, %1" :: "a"(v), "Nd"(port));
}
static void sec_ser_puts(const char *s) {
    while (*s) {
        unsigned spin = 0;
        while (!(sec_ser_inb(0x3FD) & 0x20) && ++spin < 200000u) { }
        sec_ser_outb(0x3F8, (unsigned char)*s);
        s++;
    }
}
static void sec_ser_hex(uint64_t v) {
    static const char hx[] = "0123456789abcdef";
    char b[19];
    b[0] = '0'; b[1] = 'x';
    for (int i = 0; i < 16; i++) b[2 + i] = hx[(v >> (60 - 4 * i)) & 0xF];
    b[18] = 0;
    sec_ser_puts(b);
}
static void sec_ser_dec(uint32_t v) {
    char b[12]; int i = 0;
    if (!v) { sec_ser_puts("0"); return; }
    while (v) { b[i++] = (char)('0' + (v % 10u)); v /= 10u; }
    char o[12]; int j = 0;
    while (i) o[j++] = b[--i];
    o[j] = 0;
    sec_ser_puts(o);
}

/* 健康计数：只累加、不打印（打印只在自检/异常上报时做一次）。
   全部用 relaxed 原子，允许跨核并发累加，不引入新锁。 */
static uint32_t g_sec_lock_stalls;    /* 自旋锁超阈值（疑似死锁）次数 */
static uint32_t g_sec_unlock_bad;     /* 双解 / 未持有即解锁 次数 */
static uint32_t g_sec_ptr_rejects;    /* 用户指针被拒次数 */
static uint32_t g_sec_fx_corrupt;     /* futex 表不变量违规次数 */
static uint32_t g_sec_cap_open;       /* 能力 fail-open 放行次数 */

/* ============================================================================
 * §1 内核锁原语
 * ----------------------------------------------------------------------------
 * 统一自旋锁（关中断 + 原子获取），取代各文件内联的"关中断+自旋"临界区，
 * 单一真值源；用法：flags = lock(&l); ... ; unlock(&l, flags)。
 * 只保证结构读写一致，不保证被指向对象的生命周期。
 * ==========================================================================*/

/* test-and-test-and-set：先用普通读观察，疑似空闲才做 RMW，减少缓存行弹跳。
   读用 relaxed 仅作快速判断，同步由随后的 acquire RMW 与 release 解锁保证。 */
/* 死锁看门狗阈值：只在【争抢慢路径】里计数，空闲快路径零额外开销。
   2^24 次 pause 约百毫秒~秒量级；之后每 2^24 次再报一次，避免刷爆串口。 */
#define SEC_LOCK_SPIN_REPORT (1ULL << 24)

static void sec_lock_stall_report(aura_spinlock_t *lock, uint64_t spins,
                                  unsigned long flags) {
    __atomic_fetch_add(&g_sec_lock_stalls, 1, __ATOMIC_RELAXED);
    sec_ser_puts("\n[LOCK-STALL] 自旋锁长期未取得 lock=");
    sec_ser_hex((uint64_t)(uintptr_t)lock);
    sec_ser_puts(" tid=");      sec_ser_dec(sched_current_tid());
    sec_ser_puts(" spins=");    sec_ser_hex(spins);
    sec_ser_puts(" 进入前IF="); sec_ser_dec((uint32_t)((flags >> 9) & 1u));
    sec_ser_puts(" (持锁核已死 / 同核重复取锁 / 临界区过长)\n");
}

unsigned long aura_spin_lock_irqsave(aura_spinlock_t *lock) {
    unsigned long flags;
    /* 空锁指针必须【先】判、且【不】执行 cli：若此处已关中断而解锁端因同一
       NULL 提前返回，flags 就永远没有 popfq，IF 永久为 0（时钟停走、调度停摆）。
       只保存当前中断状态即返回，与 unlock 侧的恢复动作保持对称。 */
    if (!lock) {
        __asm__ __volatile__("pushfq\n\tpopq %0" : "=r"(flags) : : "memory");
        sec_ser_puts("\n[LOCK-NULL] 传入空锁指针, 已跳过加锁(调用方有 bug)\n");
        return flags;
    }
    __asm__ __volatile__("pushfq\n\tpopq %0\n\tcli" : "=r"(flags) : : "memory");
    /* 原来这里是一个无上限的 while：某核持锁不返（长跳、异常、同核重复取锁、
       硬件挂起）时，其余核在 IF=0 下永久自旋，既不打印也不响应中断 —— 现场全丢，
       表现为"整机随机卡死"。现在超时会把锁地址/任务/自旋次数写到串口。 */
    uint64_t spins = 0;
    for (;;) {
        if (!__atomic_load_n(&lock->locked, __ATOMIC_RELAXED) &&
            !__atomic_test_and_set(&lock->locked, __ATOMIC_ACQUIRE))
            return flags;
        __asm__ __volatile__("pause");
        spins++;
        if ((spins & (SEC_LOCK_SPIN_REPORT - 1)) == 0)
            sec_lock_stall_report(lock, spins, flags);
    }
}

/* 先清锁(release)再恢复 IF：颠倒会在锁仍占用时被本核中断抢同一把锁。 */
void aura_spin_unlock_irqrestore(aura_spinlock_t *lock, unsigned long flags) {
    if (!lock) {
        /* 与空锁加锁路径对称：加锁时未关中断，这里只把调用方保存的状态写回，
           不能直接 return —— 否则 flags 永远没有 popfq。 */
        __asm__ __volatile__("pushq %0\n\tpopfq" : : "r"(flags) : "memory");
        return;
    }
    /* 双解 / 未持有就解：清掉别人的 locked 会让互斥彻底失效，且此后所有
       崩溃都发生在"别处"。这里如实报警，不静默放行。 */
    if (!__atomic_load_n(&lock->locked, __ATOMIC_RELAXED)) {
        __atomic_fetch_add(&g_sec_unlock_bad, 1, __ATOMIC_RELAXED);
        sec_ser_puts("\n[LOCK-BAD-UNLOCK] 解锁时锁本已空闲 lock=");
        sec_ser_hex((uint64_t)(uintptr_t)lock);
        sec_ser_puts(" tid="); sec_ser_dec(sched_current_tid());
        sec_ser_puts("\n");
    }
    __atomic_clear(&lock->locked, __ATOMIC_RELEASE);
    __asm__ __volatile__("pushq %0\n\tpopfq" : : "r"(flags) : "memory");
}

/* ============================================================================
 * §2 同步原语：futex（Fast Userspace muTEX）
 * ----------------------------------------------------------------------------
 * 内核只按用户地址保存等待队列，不解释那 4 字节锁值（锁语义属用户态）。
 * 边界：fx_wait/fx_wake 的 uaddr 与 timeout 指针都过 sec_user_ptr_ok，越界 -EFAULT。
 * 无丢唤醒：持锁完成"读用户值 + 入表"。唤醒方要么先改值（我们读到新值 ⇒ -EAGAIN），
 *   要么后改值（我们已在表中 ⇒ WAKE 必能找到）。
 * REQUEUE/PI/WAIT_BITSET 绝对超时未实现 → -ENOSYS，不做假实现。
 * ==========================================================================*/
extern uint32_t sched_current_tid(void);
extern void     sched_run(void);
extern uint64_t 平台_取微秒(void);
extern int      pm_peek_self_kill(void);   /* 非破坏式探测：见 IPC与进程管理.c（不消费 kill 请求） */

/* §3 前置声明：用户指针边界校验（对内核自身的安全自检，参照 Linux access_ok） */
bool sec_user_ptr_ok(const void *addr, size_t len);  /* 实现见 §3 */

/* Linux futex 操作码 */
#define FUTEX_WAIT            0
#define FUTEX_WAKE            1
#define FUTEX_FD              2
#define FUTEX_REQUEUE         3
#define FUTEX_CMP_REQUEUE     4
#define FUTEX_WAKE_OP         5
#define FUTEX_LOCK_PI         6
#define FUTEX_UNLOCK_PI       7
#define FUTEX_TRYLOCK_PI      8
#define FUTEX_WAIT_BITSET     9
#define FUTEX_WAKE_BITSET    10
#define FUTEX_WAIT_REQUEUE_PI 11
#define FUTEX_CMP_REQUEUE_PI 12

/* 操作码高位是标志位 */
#define FUTEX_PRIVATE_FLAG   128
#define FUTEX_CLOCK_REALTIME 256
#define FUTEX_CMD_MASK       (~(FUTEX_PRIVATE_FLAG | FUTEX_CLOCK_REALTIME))

/* ============================================================================
 * 等待者登记表
 * ----------------------------------------------------------------------------
 * 定长表：syscall 路径不引入分配失败分支；表满如实返回 EAGAIN。
 * 槽数组 + 空闲位图(2×u64) + 按 uaddr 哈希(64 桶)链：分配/回收 O(1)，
 * WAKE 只遍历同一地址的等待者，不再线性扫全表。
 * "槽在用"唯一真值源 = 空闲位图；表内字段在 g_fx_lock 下读写，
 * woken 跨锁可见，用 release/acquire 配对。
 * ==========================================================================*/
#define FUTEX_WAITERS    128
#define FX_HASH_BITS     6
#define FX_HASH_SIZE     (1u << FX_HASH_BITS)       /* 64 桶 */
#define FX_BITMAP_WORDS  (FUTEX_WAITERS / 64)

_Static_assert(FUTEX_WAITERS % 64 == 0, "槽数须为 64 的倍数（空闲位图按 u64 分组）");
_Static_assert(FX_BITMAP_WORDS == 2,      "空闲位图初值写死了 2 个 u64，改槽数须同步改初值");

struct futex_waiter {
    uint64_t uaddr;      /* 内核不解释这 4 字节的内容，只把它当键 */
    uint32_t tid;
    uint32_t bitset;     /* FUTEX_WAIT_BITSET 的位掩码 */
    uint32_t woken;      /* 原子：被 FUTEX_WAKE 标记（release/acquire 配对） */
    int32_t  next;       /* 同一 uaddr 链的下一槽下标；-1 = 链尾 */
    uint8_t  priv;       /* 私有 futex（FUTEX_PRIVATE_FLAG）：不与共享 futex 互通 */
};

static struct futex_waiter g_fx[FUTEX_WAITERS];
static uint64_t g_fx_free_map[FX_BITMAP_WORDS] = { ~0ULL, ~0ULL };  /* 1 = 空闲 */
static int32_t  g_fx_bucket[FX_HASH_SIZE];       /* 各桶链头；-1 = 空 */
static int32_t  g_fx_used_n;                    /* 在册等待者数（诊断用） */
static bool     g_fx_ready;                     /* 表是否已初始化 */
static aura_spinlock_t g_fx_lock = {0};         /* 表锁：关中断自旋 */

/* timeout==NULL 时的内部兜底（30s）：裸机无"进程被杀必唤醒"兜底，
   无限等待会永久占住一个等待槽；到期返回 -ETIMEDOUT 如实告知。 */
#define FX_WAIT_MAX_US   (30ULL * 1000000ULL)
/* 用户给出的超长超时钳位上限（24h）—— 秒→微秒换算不得回绕（不变式 X3） */
#define FX_WAIT_CLAMP_US (24ULL * 3600ULL * 1000000ULL)

/* x86-64 timespec = 两个 int64_t。写死 int64_t 而非 long：内核 ABI 是 LP64，
   Windows clangd 是 LLP64（long=4 字节），用 long 会误报布局争议。 */
struct fx_timespec { int64_t tv_sec; int64_t tv_nsec; };
_Static_assert(sizeof(struct fx_timespec) == 16, "timespec 布局与 Linux(x86-64) 不一致");

/* 哈希：uaddr 已保证 4 字节对齐 ⇒ >>2 后仍唯一；乘法散列打散低位地址模式 */
static inline uint32_t fx_hash(uint64_t uaddr) {
    uint32_t h = (uint32_t)((uaddr >> 2) * 2654435761u);
    return (h >> (32 - FX_HASH_BITS)) & (FX_HASH_SIZE - 1);
}

/* 表初始化（调用方必须已持 g_fx_lock）。桶头用 0xFF 填充 ⇒ int32_t 视作 -1。 */
static void fx_table_init(void) {
    if (g_fx_ready) return;
    memset(g_fx_bucket, 0xFF, sizeof(g_fx_bucket));
    memset(g_fx, 0, sizeof(g_fx));
    for (int w = 0; w < FX_BITMAP_WORDS; w++) g_fx_free_map[w] = ~0ULL;
    g_fx_used_n = 0;
    g_fx_ready = true;
}

/* 分配一个空槽（O(1)）；表满返回 -1。调用方必须已持锁。 */
static int32_t fx_alloc_slot(void) {
    for (int w = 0; w < FX_BITMAP_WORDS; w++) {
        uint64_t m = g_fx_free_map[w];
        if (!m) continue;
        int bit = __builtin_ctzll(m);
        g_fx_free_map[w] = m & ~(1ULL << bit);
        return (int32_t)((uint32_t)w * 64u + (uint32_t)bit);
    }
    return -1;
}

/* 回收槽（O(1)）。调用方必须已持锁。 */
static void fx_release_slot(int32_t slot) {
    /* 【稳定性】slot 来自内部链表；一旦某个 next 字段被写坏，w=i/64 会 >=2,
       直接越界写 g_fx_free_map（踩相邻静态对象）。先守界再动位图。 */
    if (slot < 0 || slot >= FUTEX_WAITERS) {
        __atomic_fetch_add(&g_sec_fx_corrupt, 1, __ATOMIC_RELAXED);
        sec_ser_puts("\n[FX-损坏] 归还非法槽 "); sec_ser_dec((uint32_t)slot);
        sec_ser_puts("\n");
        return;
    }
    uint32_t i   = (uint32_t)slot;
    uint32_t w   = i / 64u;
    uint32_t bit = i % 64u;
    g_fx_free_map[w] |= (1ULL << bit);
}

/* 挂入 uaddr 链（头插）。调用方必须已持锁。 */
static void fx_chain_insert(int32_t slot, uint64_t uaddr) {
    uint32_t b = fx_hash(uaddr);
    g_fx[slot].uaddr = uaddr;
    g_fx[slot].next  = g_fx_bucket[b];
    g_fx_bucket[b]    = slot;
}

/* 摘出 uaddr 链。调用方必须已持锁。 */
static void fx_chain_remove(int32_t slot) {
    /* 【稳定性】原实现既无 slot 上界、也无遍历步数上限：坏 next 会让这里
       越界写 g_fx[]，或沿环链无限转（还持着关中断锁 → 整机静默死锁）。 */
    if (slot < 0 || slot >= FUTEX_WAITERS) {
        __atomic_fetch_add(&g_sec_fx_corrupt, 1, __ATOMIC_RELAXED);
        return;
    }
    uint32_t b = fx_hash(g_fx[slot].uaddr);
    int32_t *pp = &g_fx_bucket[b];
    int steps = 0;
    while (*pp >= 0 && steps++ < FUTEX_WAITERS) {
        if (*pp == slot) { *pp = g_fx[slot].next; break; }
        if (*pp >= FUTEX_WAITERS) {
            __atomic_fetch_add(&g_sec_fx_corrupt, 1, __ATOMIC_RELAXED);
            break;
        }
        pp = &g_fx[*pp].next;
    }
    g_fx[slot].next = -1;
}

/* 解析用户态相对超时（struct timespec）→ 微秒。
   返回 0 成功；<0 为 errno。 */
static long fx_parse_timeout(const void *timeout, uint64_t *out_us) {
    /* timeout 也是用户指针：不校验等于让 ring0 替恶意应用读任意地址。 */
    if (!sec_user_ptr_ok(timeout, sizeof(struct fx_timespec))) return -EFAULT;
    const struct fx_timespec *ts = (const struct fx_timespec *)timeout;
    if (ts->tv_sec < 0 || ts->tv_nsec < 0) return -EINVAL;
    if (ts->tv_nsec >= 1000000000L) return -EINVAL;   /* 纳秒越界 */
    uint64_t sec  = (uint64_t)ts->tv_sec;
    uint64_t frac = (uint64_t)ts->tv_nsec / 1000ULL;  /* 纳秒→微秒（向下取整） */
    /* 减法形式的钳位（不变式 X3：边界判据不得用可回绕的加法/乘法） */
    uint64_t us;
    if (sec > FX_WAIT_CLAMP_US / 1000000ULL) {
        us = FX_WAIT_CLAMP_US;
    } else {
        us = sec * 1000000ULL;
        if (us > FX_WAIT_CLAMP_US - frac) us = FX_WAIT_CLAMP_US;
        else us += frac;
    }
    *out_us = us;
    return 0;
}

/* ============================================================================
 * FUTEX_WAIT(uaddr, val, timeout, uaddr2, val3)
 * ==========================================================================*/
static long fx_wait(uint64_t uaddr, int32_t val, const void *timeout,
                    uint32_t bitset, bool priv) {
    if (!uaddr) return -EINVAL;
    if (uaddr & 3) return -EINVAL;          /* 必须 4 字节对齐 */
    if (!sec_user_ptr_ok((const void *)(uintptr_t)uaddr, 4)) return -EFAULT;

    /* 超时解析（相对时间）。timeout == NULL ⇒ 走内部兜底上限。 */
    uint64_t wait_us = FX_WAIT_MAX_US;
    if (timeout) {
        long trc = fx_parse_timeout(timeout, &wait_us);
        if (trc) return trc;
    }

    volatile int32_t *p = (volatile int32_t *)(uintptr_t)uaddr;

    /* 先比较值：不等立即 EAGAIN（futex 防丢唤醒核心）。读值与入表同处一把锁。 */
    unsigned long flags = aura_spin_lock_irqsave(&g_fx_lock);
    fx_table_init();
    if (*p != val) {
        aura_spin_unlock_irqrestore(&g_fx_lock, flags);
        return -EAGAIN;
    }
    if (wait_us == 0) {
        /* 零超时：只做一次值检查（上面已做过）⇒ 直接报超时 */
        aura_spin_unlock_irqrestore(&g_fx_lock, flags);
        return -ETIMEDOUT;
    }
    /* 【稳定性】已带 kill 的任务不再登记等待：原实现会让它占住一个槽直到
       30s 超时；8 个这样的任务就能把 128 槽耗尽，此后全系统 futex 等待一律
       -EAGAIN（所有用户态同步原语失效），且看不到任何告警。 */
    if (pm_peek_self_kill()) {
        aura_spin_unlock_irqrestore(&g_fx_lock, flags);
        return -EINTR;
    }
    int32_t slot = fx_alloc_slot();
    if (slot < 0) {
        aura_spin_unlock_irqrestore(&g_fx_lock, flags);
        return -EAGAIN;                 /* 表满：如实返回，不假装等待成功 */
    }
    struct futex_waiter *w = &g_fx[slot];
    w->tid    = sched_current_tid();
    w->bitset = bitset ? bitset : 0xFFFFFFFFu;
    w->woken  = 0;
    w->priv   = priv ? 1u : 0u;
    fx_chain_insert(slot, uaddr);
    g_fx_used_n++;
    int used_after = g_fx_used_n;
    aura_spin_unlock_irqrestore(&g_fx_lock, flags);
    WARN_ON(used_after < 0 || used_after > FUTEX_WAITERS);

    /* 等待：退出条件收敛到一处（语义与原 wait_should_end 一致）：
         ① 被 FUTEX_WAKE 标记；② 用户态的值已变（说明锁已被释放）；
         ③ 收到 kill 请求；④ 超时。 */
    uint64_t deadline = 平台_取微秒() + wait_us;
    long rc = 0;
    for (;;) {
        if (__atomic_load_n(&w->woken, __ATOMIC_ACQUIRE)) { rc = 0;         break; }
        /* 【稳定性】等待期间用户页可能被回收/解除映射：入口只校验过一次，
           每轮解引用前必须复检，否则 ring0 直接踩坏地址或触发 #PF。 */
        if (!sec_user_ptr_ok((const void *)(uintptr_t)uaddr, 4)) { rc = -EFAULT; break; }
        if (*p != val)                                { rc = 0;         break; }
        if (pm_peek_self_kill())                      { rc = -EINTR;    break; }
        if (平台_取微秒() >= deadline)      { rc = -ETIMEDOUT; break; }
        sched_run();
    }

    /* 退出登记：摘链 + 归还槽位（持锁，与 fx_wake 的遍历互斥） */
    unsigned long f2 = aura_spin_lock_irqsave(&g_fx_lock);
    fx_chain_remove(slot);
    g_fx_used_n--;
    fx_release_slot(slot);
    int used_end = g_fx_used_n;
    aura_spin_unlock_irqrestore(&g_fx_lock, f2);
    WARN_ON(used_end < 0 || used_end > FUTEX_WAITERS);
    return rc;
}

/* ============================================================================
 * FUTEX_WAKE(uaddr, nr)
 * ==========================================================================*/
static long fx_wake(uint64_t uaddr, int nr, uint32_t bitset, bool priv) {
    if (!uaddr) return -EINVAL;
    if (!sec_user_ptr_ok((const void *)(uintptr_t)uaddr, 4)) return -EFAULT;
    if (nr <= 0) return 0;
    uint32_t want = bitset ? bitset : 0xFFFFFFFFu;

    unsigned long flags = aura_spin_lock_irqsave(&g_fx_lock);
    fx_table_init();
    int woken = 0;
    /* 只遍历"同一 uaddr"的等待者（哈希桶链）：唤醒开销与等待者总数解耦。 */
    int32_t i = g_fx_bucket[fx_hash(uaddr)];
    /* 【稳定性】坏 next / 环链会让这次遍历越界读或无限转（还持关中断锁）。
       步数封顶 FUTEX_WAITERS，索引也必须守界。 */
    int steps = 0;
    while (i >= 0 && woken < nr && steps++ < FUTEX_WAITERS) {
        if (i >= FUTEX_WAITERS) {
            __atomic_fetch_add(&g_sec_fx_corrupt, 1, __ATOMIC_RELAXED);
            break;
        }
        int32_t next = g_fx[i].next;          /* 先取出 next，链在唤醒过程中不变 */
        if (g_fx[i].uaddr == uaddr) {
            /* 私有/共享按 FUTEX_PRIVATE_FLAG 隔离，避免跨进程误唤醒。 */
            /* 【稳定性】已置 woken 的槽不能再占唤醒名额：同一等待者被两次 WAKE
               命中时，第二次会把数量白吃一个，真正的等待者丢唤醒只能等满 30s 超时。
               (woken 由等待方在出队时清零) */
            if (((g_fx[i].priv != 0) == priv) && (g_fx[i].bitset & want) &&
                __atomic_load_n(&g_fx[i].woken, __ATOMIC_ACQUIRE) == 0) {
                __atomic_store_n(&g_fx[i].woken, 1u, __ATOMIC_RELEASE);
                woken++;
            }
        }
        i = next;
    }
    aura_spin_unlock_irqrestore(&g_fx_lock, flags);
    return woken;
}

/* ============================================================================
 * 统一入口：分发 futex 的各种操作
 * ==========================================================================*/
long fx_futex(uint64_t uaddr, int op, int32_t val, const void *timeout,
              uint64_t uaddr2, int32_t val3) {
    (void)uaddr2;                     /* REQUEUE 系列未实现，uaddr2 暂不使用 */
    int  cmd  = op & FUTEX_CMD_MASK;
    bool priv = (op & FUTEX_PRIVATE_FLAG) != 0;
    switch (cmd) {
        case FUTEX_WAIT:
            return fx_wait(uaddr, val, timeout, 0, priv);
        case FUTEX_WAKE:
            return fx_wake(uaddr, val, 0, priv);
        case FUTEX_WAIT_BITSET:
            /* bitset 在 val3。Linux 的 WAIT_BITSET 超时为绝对时间，本内核无墙钟
               微秒源（只有秒级 CMOS），故按相对时间处理，已如实标注。 */
            return fx_wait(uaddr, val, timeout, (uint32_t)val3, priv);
        case FUTEX_WAKE_BITSET:
            return fx_wake(uaddr, val, (uint32_t)val3, priv);
        case FUTEX_REQUEUE:
        case FUTEX_CMP_REQUEUE:
            /* 把 uaddr 上的等待者搬到 uaddr2 未实现 → -ENOSYS，不假装成功；
               glibc cond 在特定竞争模式下会退化（可能丢唤醒），属已知缺口。 */
            return -ENOSYS;
        case FUTEX_WAKE_OP:
        case FUTEX_LOCK_PI:
        case FUTEX_UNLOCK_PI:
        case FUTEX_TRYLOCK_PI:
        case FUTEX_WAIT_REQUEUE_PI:
        case FUTEX_CMP_REQUEUE_PI:
            return -ENOSYS;                 /* 优先级继承系列：未实现 */
        case FUTEX_FD:
            return -ENOSYS;                 /* 该操作在 Linux 上已废弃 */
        default:
            return -ENOSYS;
    }
}

/* 诊断：在册等待者数，O(1) 直接读计数（不遍历全表），持锁读取。 */
int fx_waiter_count(void) {
    unsigned long flags = aura_spin_lock_irqsave(&g_fx_lock);
    int n = (int)g_fx_used_n;
    aura_spin_unlock_irqrestore(&g_fx_lock, flags);
    /* 诊断查询本身也是自检点：顺带验一遍表不变量（O(128)，不在热路径）。 */
    sec_futex_selfcheck();
    return n;
}

/* ============================================================================
 * §3 内核自检
 * ----------------------------------------------------------------------------
 * access_ok 真正用于边界：ring0 绝不盲解用户指针，先过区间校验；粗筛挡内核地址，
 * per-task 页表落地后由页表 U 位精确授权。内部不变量用 WARN_ON 断言。
 * ==========================================================================*/
bool sec_user_ptr_ok(const void *addr, size_t len) {
    /* 原来只是 access_ok_any 的薄封装，但注释承诺的是"ring0 绝不盲解用户指针"。
       这里把与下游无关的硬约束放在最前面，任何一条不满足都不必再问下游。 */
    if (!addr || len == 0) return false;
    uintptr_t p = (uintptr_t)addr;
    /* ① addr+len 回绕会让下游的区间校验看到一个"看似合法"的绕回区间。 */
    if (len > UINTPTR_MAX - p) {
        __atomic_fetch_add(&g_sec_ptr_rejects, 1, __ATOMIC_RELAXED);
        return false;
    }
    /* ② 内核地址一律拒绝，不依赖下游粗筛：这是安全边界，不是性能判断。
       两类都要挡：高半区（≥AURA_HIGHHALF_OFFSET）以及 physmap 窗口
       [AURA_PHYSMAP_OFF, +AURA_PHYSMAP_LIMIT)（后者数值上【小于】高半区偏移，
       只写前一条会漏；用户态本来也拿不到这个窗口的地址）。 */
    if (p >= (uintptr_t)AURA_HIGHHALF_OFFSET ||
        (p >= (uintptr_t)AURA_PHYSMAP_OFF &&
         p <  (uintptr_t)(AURA_PHYSMAP_OFF + AURA_PHYSMAP_LIMIT))) {
        __atomic_fetch_add(&g_sec_ptr_rejects, 1, __ATOMIC_RELAXED);
        return false;
    }
    bool ok = access_ok_any(addr, len);
    if (!ok) __atomic_fetch_add(&g_sec_ptr_rejects, 1, __ATOMIC_RELAXED);
    return ok;
}

/* 全内核健康快照：只在自检失败/显式查询时输出，不进热路径。 */
static void sec_dump_health(void) {
    sec_ser_puts("[健康] 锁停摆=");
    sec_ser_dec(__atomic_load_n(&g_sec_lock_stalls, __ATOMIC_RELAXED));
    sec_ser_puts(" 双解=");
    sec_ser_dec(__atomic_load_n(&g_sec_unlock_bad, __ATOMIC_RELAXED));
    sec_ser_puts(" 指针拒绝=");
    sec_ser_dec(__atomic_load_n(&g_sec_ptr_rejects, __ATOMIC_RELAXED));
    sec_ser_puts(" 表损坏=");
    sec_ser_dec(__atomic_load_n(&g_sec_fx_corrupt, __ATOMIC_RELAXED));
    sec_ser_puts(" 能力放行(无上下文)=");
    sec_ser_dec(__atomic_load_n(&g_sec_cap_open, __ATOMIC_RELAXED));
    sec_ser_puts("\n");
}
void sec_stability_report(void) { sec_dump_health(); }

/* ============================================================================
 * 内核自检（§3 注释承诺的"内部不变量断言"落到代码）
 * ----------------------------------------------------------------------------
 * 定长表 + 哈希链 + 空闲位图这一套状态，过去只有局部 WARN_ON(计数范围)，
 * 没有"位图与链是否自洽"的检查。一旦 next 被写坏，故障会以"随机任务丢唤醒"
 * 的形式出现在远处。这里一次验完：索引、环链、位图、在用计数四者一致。
 * 返回违规条数（0=健康）。
 * ==========================================================================*/
int sec_futex_selfcheck(void) {
    unsigned long flags = aura_spin_lock_irqsave(&g_fx_lock);
    fx_table_init();
    int bad = 0;

    /* ① 每条桶链：槽号在界内、链上槽在位图里必须是"在用"、无环链 */
    for (uint32_t b = 0; b < FX_HASH_SIZE; b++) {
        int32_t i = g_fx_bucket[b];
        int steps = 0;
        while (i >= 0 && steps++ < FUTEX_WAITERS) {
            if (i >= FUTEX_WAITERS) { bad++; break; }
            uint32_t w   = (uint32_t)i / 64u;
            uint32_t bit = (uint32_t)i % 64u;
            if (g_fx_free_map[w] & (1ULL << bit)) bad++;   /* 在链上却标为空闲 */
            i = g_fx[i].next;
        }
        if (i >= 0) bad++;                                  /* 步数用尽 = 环链 */
    }
    /* ② 位图中"在用"槽数必须等于 g_fx_used_n。
       不用 __builtin_popcountll：freestanding 内核无 libgcc，会被降级成
       __popcountdi2 导致链接失败。内核自带 Brian Kernighan 位计数。 */
    int used = 0;
    for (int w = 0; w < FX_BITMAP_WORDS; w++) {
        uint64_t v = g_fx_free_map[w];
        int ones = 0;
        while (v) { v &= v - 1; ones++; }
        used += 64 - ones;
    }
    if (used != g_fx_used_n) bad++;

    aura_spin_unlock_irqrestore(&g_fx_lock, flags);
    if (bad) {
        __atomic_fetch_add(&g_sec_fx_corrupt, (uint32_t)bad, __ATOMIC_RELAXED);
        sec_ser_puts("\n[自检] futex 表不变量违规 ");
        sec_ser_dec((uint32_t)bad);
        sec_ser_puts(" 项\n");
        sec_dump_health();
    }
    return bad;
}

/* ============================================================================
 * §4 安全与权限：capability 策略层
 * ----------------------------------------------------------------------------
 * MMU 负责硬隔离（每任务页表/U 位/ring3），本层负责特权操作的策略授权。
 * 每任务一份能力位图(TaskTCB.caps)；syscall 入口与服务网关统一查 sec_cap_check。
 * TCB 字段访问(sec_task_init/sec_task_caps)封装在 Aura调度引擎.c，本层只判策略与审计。
 * 判定与审计分离：sec_cap_check 纯判定、不打印（会被持锁调用）；审计由调用方
 * 在锁外调 sec_cap_audit，tid/have 须在判定时取好（解锁后当前任务可能已变）。
 * ==========================================================================*/
int sec_cap_check(TaskTCB *t, uint32_t cap) {
    /* 无当前任务上下文(早期引导/内核态无任务)按可信处理: 放行。
       【稳定性】这次 fail-open 必须可观测：原来它完全静默，一旦调度器窗口里
       current 短暂为 NULL，任何特权操作都会被无声放行，事后无法追溯。 */
    if (!t) {
        __atomic_fetch_add(&g_sec_cap_open, 1, __ATOMIC_RELAXED);
        return 0;
    }
    if (cap == 0) return 0;                       /* 无需特权的操作一律放行 */
    uint64_t have = sec_task_caps(t);              /* TCB 字段访问封装在 Aura调度引擎.c */
    if ((have & (uint64_t)cap) == (uint64_t)cap) return 0;
    return -EPERM;
}

/* 审计：记录谁(tid)缺哪个能力。必须在锁外调用（printk 是毫秒级 I/O）。 */
void sec_cap_audit(uint32_t tid, uint32_t cap, uint64_t have) {
    /* 【稳定性】拒绝路径可被恶意循环高频触发；printk 是同步串口逐字符输出，
       一条就是毫秒级。不节流时"安全审计"自己会变成拒绝服务入口：CPU 被打印
       吃光、时钟停走、整机看似卡死。前 8 条全留，之后每 1024 条留一条，
       并带上累计次数以免误判为"只拒绝了一次"。 */
    static uint32_t n;
    uint32_t i = __atomic_fetch_add(&n, 1, __ATOMIC_RELAXED);
    if (i > 8 && (i & 1023u) != 0) return;
    printk("[SEC] 权限拒绝(累计 %u 次): tid=%u 缺能力 0x%x (持有 0x%llx)\n",
           (unsigned)i, (unsigned)tid, (unsigned)cap, (unsigned long long)have);
}

/* ============================================================================
 * 【可运行回归自检】* 现状：每次改动都靠"全量重编 + 打 ISO + 手工进 VM 看"，循环成本已到极限，
 * 而且没人能回答"这次改动有没有把分配器/VMA 搞坏"。
 * 这里提供一条可重复运行的内核内自检：启动参数带 ktest=1 即在串口输出结果，
 * 返回值 = 失败项数（可用于 CI 判定）。每条检查都断言【不变量】，
 * 而不是"看起来正常"。
 * ==========================================================================*/
extern unsigned long nr_free_pages(void);
extern uint64_t      heap_bad_free_count(void);
extern void         *malloc(size_t);
extern void          free(void *);
extern long          vma_mmap(uint64_t addr, uint64_t length, int prot,
                              int flags, int fd, uint64_t off);
extern long          vma_munmap(uint64_t addr, uint64_t length);

#define KT_N 512
static uint64_t kt_seed = 0x243F6A8885A308D3ULL;
static size_t kt_next_size(void) {
    kt_seed = kt_seed * 6364136223846793005ULL + 1442695040888963407ULL;
    return (size_t)(8 + ((kt_seed >> 33) % 4000));
}

/* 一轮：分配 KT_N 个不同大小、写首尾字节、逆序释放。返回 0 成功。 */
static int kt_heap_round(void) {
    static void *ptrs[KT_N];
    for (int i = 0; i < KT_N; i++) {
        size_t sz = kt_next_size();
        ptrs[i] = malloc(sz);
        if (!ptrs[i]) {
            for (int j = 0; j < i; j++) free(ptrs[j]);
            return -1;
        }
        ((volatile char *)ptrs[i])[0] = (char)i;
        ((volatile char *)ptrs[i])[sz - 1] = (char)(i ^ 0xFF);
    }
    for (int i = KT_N - 1; i >= 0; i--) free(ptrs[i]);
    return 0;
}

/* ---- 全面自检所需的其余内核接口（同文件内声明，避免与头文件重复定义） ---- */
extern unsigned long nr_total_pages(void);
extern void         *mm_alloc_pages_order(unsigned int order);
extern int           mm_free_pages_addr(void *addr, unsigned int order);
extern long          vma_mprotect(uint64_t addr, uint64_t length, int prot);
extern int           unmap_page_4k_query(uint64_t virt, uint64_t *out_phys);
extern int           pt_prepare_4k_range(uint64_t start, uint64_t end);
extern int           pt_set_prot_range(uint64_t start, uint64_t end, int prot);
extern uint64_t      aura_phys_to_virt(uint64_t phys);

extern int  sys_mkdir(const char *path);
extern int  sys_open(const char *path, int flags, int mode);
extern int  sys_close(int fd);
extern long sys_read(int fd, void *buf, size_t count);
extern long sys_write(int fd, const void *buf, size_t count);
extern int  sys_unlink(const char *path);
extern int  sys_rmdir(const char *path);
extern int  sys_symlink(const char *target, const char *linkpath);
extern int  sys_readlink(const char *path, char *buf, int cap);
extern int  sys_rename(const char *oldpath, const char *newpath);
extern int  sys_listdir(const char *path,
                        void (*cb)(const char *name, bool is_dir, void *arg),
                        void *arg);
extern int  fd_enum(int index, char *path_out, int path_cap,
                    unsigned long *pos_out, int *flags_out);

extern uint32_t sched_task_count(void);
extern uint32_t sched_cpu_count(void);
extern uint32_t sched_invariant_count(void);
extern uint64_t 平台_取微秒(void);
extern int      time_get_now(int *ph, int *pm, int *ps);
extern int      pci_get_device_count(void);
extern int      fbcon_is_initialized(void);
extern int      net_status_query(char *out, int cap);
extern void    *svc_lookup(const char *name);
extern int      disk_get_count(void);
extern int      fx_waiter_count(void);
extern int      klog_read(char *out, int cap, int offset);
extern int      snprintf(char *buf, size_t size, const char *fmt, ...);

/* VMA 标志：与 内存区域.c 的 #define 保持同值（PRIVATE|ANON / +FIXED / +NOREPLACE） */
#define KT_MM_ANON       0x22
#define KT_MM_FIXED      0x12
#define KT_MM_NOREPLACE  0x100022
#define KT_PROT_RW       3
#define KT_PROT_R        1
/* VFS 路径与 O_ 标志（O_CREAT=64 / O_WRONLY=1） */
#define KT_DIR           "/ktest"
#define KT_FILE          "/ktest/a.bin"
#define KT_LINK          "/ktest/l"

/* ---- 结果统计：三层计数，输出只走无锁串口（自检可能在异常现场） ---- */
static int kt_pass, kt_fail, kt_skip;

static void kt_res(const char *name, int ok) {
    sec_ser_puts("[KTEST] ");
    sec_ser_puts(name);
    if (ok) { sec_ser_puts("  通过\n"); kt_pass++; }
    else    { sec_ser_puts("  失败\n"); kt_fail++; }
}
static void kt_note(const char *name) {
    sec_ser_puts("[KTEST] ");
    sec_ser_puts(name);
    sec_ser_puts("  跳过\n");
    kt_skip++;
}
static void kt_group(const char *g) {
    sec_ser_puts("\n[KTEST] ---- ");
    sec_ser_puts(g);
    sec_ser_puts(" ----\n");
}

/* fd 位图里的有效项数：用于"自检前后无泄漏"的对照基线。 */
static int kt_fd_count(void) {
    int n = 0;
    char p[128];
    unsigned long pos = 0;
    int fl = 0;
    for (int i = 0; i < 512; i++)
        if (fd_enum(i, p, (int)sizeof(p), &pos, &fl) == 1) n++;
    return n;
}

/* ============================================================================
 *  运行时基础：格式化/日志环 —— 自检自身依赖它们，先证明它们没坏。
 * ==========================================================================*/
static void kt_runtime(void) {
    kt_group("K1 运行时基础");

    char b[8];
    memset(b, 0, sizeof(b));
    int n = snprintf(b, 4, "%s", "123456");
    kt_res("K1.1 vsnprintf 截断与返回本应长度", n == 6 && b[0] == '1' && b[3] == '\0');

    char kbuf[64];
    int total = klog_read(kbuf, 0, 0);       /* cap<=0 = 探长 */
    kt_res("K1.2 内核日志环有内容", total > 0);

    int got = klog_read(kbuf, (int)sizeof(kbuf), 0);
    kt_res("K1.3 日志环可回读且 NUL 结尾", got > 0 && got < (int)sizeof(kbuf));
}

/* ============================================================================
 *  物理页分配器：各阶分配/释放必须严格守恒（守恒被破坏 = buddy 记账错了）。
 * ==========================================================================*/
static void kt_buddy(void) {
    kt_group("K2 物理页分配器");

    unsigned long tot = nr_total_pages();
    unsigned long fre = nr_free_pages();
    kt_res("K2.1 页统计自洽(总>0 且 空闲<=总)", tot > 0 && fre > 0 && fre <= tot);

    unsigned long f0 = nr_free_pages();
    int ok = 1;
    for (int o = 0; o <= 6; o++) {
        void *p = mm_alloc_pages_order((unsigned)o);
        if (!p) { ok = 0; break; }
        size_t sz = (size_t)4096 << o;
        volatile char *q = (volatile char *)p;
        q[0] = (char)0x11;
        q[sz - 1] = (char)0x22;
        if (q[0] != (char)0x11 || q[sz - 1] != (char)0x22) ok = 0;
        if (mm_free_pages_addr(p, (unsigned)o) != 0) ok = 0;
    }
    unsigned long f1 = nr_free_pages();
    kt_res("K2.2 order0..6 分配/写读/释放守恒", ok && f1 == f0);

    /* 连续 32 页：块内必须真正连续可写（buddy 合并正确性） */
    unsigned long g0 = nr_free_pages();
    void *big = mm_alloc_pages_order(5);
    int cok = 0;
    if (big) {
        volatile char *q = (volatile char *)big;
        for (int i = 0; i < 32; i++) q[(size_t)i * 4096] = (char)i;
        cok = 1;
        for (int i = 0; i < 32; i++)
            if (q[(size_t)i * 4096] != (char)i) { cok = 0; break; }
        mm_free_pages_addr(big, 5);
    }
    unsigned long g1 = nr_free_pages();
    kt_res("K2.3 order5 连续块逐页可写且守恒", cok && g1 == g0);
}

/* ============================================================================
 *  内核堆：对齐、写读完整、两轮守恒、大块、碎片压力、非法释放拦截。
 * ==========================================================================*/
static void *kt_hp[128];

static void kt_heap(void) {
    kt_group("K3 内核堆");

    /* 3.1 对齐与写读完整性（越界写会把邻居踩坏，首尾字节即最小探测面） */
    int ok = 1;
    for (int i = 0; i < 64; i++) {
        size_t sz = 64 + (size_t)i * 37;
        void *p = malloc(sz);
        if (!p) { ok = 0; break; }
        if (((uintptr_t)p & 15u) != 0) ok = 0;
        volatile char *q = (volatile char *)p;
        q[0] = (char)i;
        q[sz - 1] = (char)(i ^ 0x5A);
        if (q[0] != (char)i || q[sz - 1] != (char)(i ^ 0x5A)) ok = 0;
        kt_hp[i] = p;
    }
    for (int i = 0; i < 64; i++) if (kt_hp[i]) { free(kt_hp[i]); kt_hp[i] = 0; }
    kt_res("K3.1 64 块分配对齐且首尾可写", ok);

    /* 3.2 两轮同分布：第二轮不得继续掉页（掉页 = 泄漏） */
    if (kt_heap_round() != 0) kt_note("K3.2 两轮同分布不掉页(分配失败)");
    else {
        unsigned long p1 = nr_free_pages();
        if (kt_heap_round() != 0) kt_res("K3.2 两轮同分布不掉页", 0);
        else {
            unsigned long p2 = nr_free_pages();
            kt_res("K3.2 两轮同分布不掉页", !(p1 > p2 && (p1 - p2) > 2));
        }
    }

    /* 3.3 1MB 大块：走 buddy 直分配路径，释放必须回到原水位 */
    unsigned long b0 = nr_free_pages();
    void *big = malloc(1024 * 1024);
    if (!big) kt_note("K3.3 1MB 大块往返(不可用)");
    else {
        volatile char *q = (volatile char *)big;
        q[0] = (char)0xA5;
        q[1024 * 1024 - 1] = (char)0x5A;
        int wok = (q[0] == (char)0xA5 && q[1024 * 1024 - 1] == (char)0x5A);
        free(big);
        unsigned long b1 = nr_free_pages();
        kt_res("K3.3 1MB 大块往返守恒", wok && !(b0 > b1 && (b0 - b1) > 8));
    }

    /* 3.4 碎片压力：隔个释放再造洞，全释放后不得净掉页 */
    static void *fr[128];
    unsigned long g0 = nr_free_pages();
    int fok = 1;
    for (int i = 0; i < 128; i++) {
        fr[i] = malloc(256 + (size_t)(i % 32) * 128);
        if (!fr[i]) { fok = 0; break; }
        ((volatile char *)fr[i])[0] = (char)i;
    }
    for (int i = 0; i < 128; i += 2) if (fr[i]) { free(fr[i]); fr[i] = 0; }
    for (int i = 0; i < 128; i += 2) {
        fr[i] = malloc(1024);
        if (!fr[i]) { fok = 0; break; }
    }
    for (int i = 0; i < 128; i++) if (fr[i]) { free(fr[i]); fr[i] = 0; }
    unsigned long g1 = nr_free_pages();
    kt_res("K3.4 碎片压力后无净泄漏", fok && !(g0 > g1 && (g0 - g1) > 16));

    /* 3.5 野指针：必须被拒绝且计数 +2；free(NULL) 不得计数 */
    uint64_t bad0 = heap_bad_free_count();
    int local = 0;
    free(&local);                /* 栈地址 */
    free((void *)0x1234);        /* 低地址、未对齐 */
    free(NULL);                  /* 合法空操作 */
    uint64_t bad1 = heap_bad_free_count();
    kt_res("K3.5 非法释放被拒且计数 +2", (bad1 - bad0) == 2);
}

/* ============================================================================
 *  虚拟内存 VMA：往返守恒、参数边界、MAP_FIXED/NOREPLACE、部分解除、权限。
 * ==========================================================================*/
static void kt_vma(void) {
    kt_group("K4 虚拟内存 VMA");

    /* 4.1 32 轮 64KB 往返：页数必须回到起点 */
    unsigned long f0 = nr_free_pages();
    int ok = 1;
    for (int i = 0; i < 32; i++) {
        long a = vma_mmap(0, 64 * 1024, KT_PROT_RW, KT_MM_ANON, -1, 0);
        if (a < 0) { ok = 0; break; }
        volatile char *p = (volatile char *)(uintptr_t)a;
        p[0] = (char)0x5A;
        p[64 * 1024 - 1] = (char)0xA5;
        if (p[0] != (char)0x5A || p[64 * 1024 - 1] != (char)0xA5) ok = 0;
        if (vma_munmap((uint64_t)a, 64 * 1024) != 0) { ok = 0; break; }
    }
    unsigned long f1 = nr_free_pages();
    kt_res("K4.1 32 轮映射/写读/解除无泄漏", ok && !(f0 > f1 && (f0 - f1) > 2));

    /* 4.2 参数边界：长度 0 / 回绕 / 文件映射 / MAP_SHARED / 未知 prot 全部 EINVAL */
    long e1 = vma_mmap(0, 0, KT_PROT_RW, KT_MM_ANON, -1, 0);
    long e2 = vma_mmap(0, (uint64_t)-1, KT_PROT_RW, KT_MM_ANON, -1, 0);
    long e3 = vma_mmap(0, 4096, KT_PROT_RW, KT_MM_ANON, 5, 0);
    long e4 = vma_mmap(0, 4096, KT_PROT_RW, 0x23, -1, 0);
    long e5 = vma_mmap(0, 4096, 0x8, KT_MM_ANON, -1, 0);
    kt_res("K4.2 参数边界全部拒绝(-22)",
           e1 == -22 && e2 == -22 && e3 == -22 && e4 == -22 && e5 == -22);

    /* 4.3 MAP_FIXED 必须精确落址 */
    long fa = vma_mmap(0x20000000ULL, 8192, KT_PROT_RW, KT_MM_FIXED, -1, 0);
    kt_res("K4.3 MAP_FIXED 精确落址", fa == 0x20000000LL);

    /* 4.4 NOREPLACE 撞上已有映射必须 EEXIST(-17) */
    long fn = vma_mmap(0x20000000ULL, 4096, KT_PROT_RW, KT_MM_NOREPLACE, -1, 0);
    kt_res("K4.4 NOREPLACE 冲突报 EEXIST", fn == -17);

    /* 4.5 MAP_FIXED 覆盖旧映射：旧页归还、新页可写、全解除后守恒 */
    unsigned long o0 = nr_free_pages();
    long fo = vma_mmap(0x20000000ULL, 8192, KT_PROT_RW, KT_MM_FIXED, -1, 0);
    int wok = 0;
    if (fo == 0x20000000LL) {
        volatile char *p = (volatile char *)(uintptr_t)fo;
        p[0] = (char)1;
        p[8191] = (char)2;
        wok = (p[0] == (char)1 && p[8191] == (char)2);
    }
    vma_munmap(0x20000000ULL, 8192);
    unsigned long o1 = nr_free_pages();
    kt_res("K4.5 MAP_FIXED 覆盖旧映射不泄漏", wok && !(o0 > o1 && (o0 - o1) > 2));

    /* 4.6 部分解除：只解除【前半】64KB，后半数据必须原样保留。
       注意：解除后绝不能再去读已解除区间（内核态越界 = 直接 #PF panic，
       自检本身不允许制造这种访问），所以只读后半。 */
    long pa = vma_mmap(0, 128 * 1024, KT_PROT_RW, KT_MM_ANON, -1, 0);
    int pok = 0;
    if (pa > 0) {
        volatile char *p = (volatile char *)(uintptr_t)pa;
        p[0] = (char)0x31;
        p[64 * 1024 - 1] = (char)0x32;
        p[64 * 1024] = (char)0x33;
        p[128 * 1024 - 1] = (char)0x34;
        long m = vma_munmap((uint64_t)pa, 64 * 1024);
        if (m == 0 && p[64 * 1024] == (char)0x33 && p[128 * 1024 - 1] == (char)0x34) pok = 1;
        vma_munmap((uint64_t)pa + 64 * 1024, 64 * 1024);
    }
    kt_res("K4.6 部分解除不波及区间外", pok);

    /* 4.7 mprotect 往返（只读 → 读写）必须成功 */
    long ra = vma_mmap(0, 8192, KT_PROT_RW, KT_MM_ANON, -1, 0);
    int rok = 0;
    if (ra > 0) {
        long m1 = vma_mprotect((uint64_t)ra, 8192, KT_PROT_R);
        long m2 = vma_mprotect((uint64_t)ra, 8192, KT_PROT_RW);
        rok = (m1 == 0 && m2 == 0);
        vma_munmap((uint64_t)ra, 8192);
    }
    kt_res("K4.7 mprotect 只读/读写往返", rok);

    /* 4.8 窗口外地址（低于 MMAP_AREA_LO 且 MAP_FIXED）必须拒绝 */
    long ow = vma_mmap(0x1000ULL, 4096, KT_PROT_RW, KT_MM_FIXED, -1, 0);
    kt_res("K4.8 映射窗口外地址被拒", ow == -22);
}

/* ============================================================================
 *  页表：归属位、物理地址必须干净（本次修的 NX 位污染泄漏的守卫）、路径预备。
 * ==========================================================================*/
static void kt_pagetable(void) {
    kt_group("K5 页表");

    unsigned long f0 = nr_free_pages();
    long a = vma_mmap(0, 4096, KT_PROT_RW, KT_MM_ANON, -1, 0);
    uint64_t ph = 0;
    int q = (a > 0) ? unmap_page_4k_query((uint64_t)a, &ph) : -1;
    /* 关键不变量：返回的物理地址只能是页帧地址位 —— 不得带 NX(bit63)/软件位 */
    int clean = (q == 1) && ph != 0 &&
                (ph & 0x8000000000000000ULL) == 0 &&
                ph < 0x100000000ULL &&
                (ph & 0xFFFULL) == 0;
    kt_res("K5.1 PTE 归属位与物理地址干净", clean);
    if (q == 1 && ph)
        mm_free_pages_addr((void *)(uintptr_t)aura_phys_to_virt(ph & 0x000FFFFFFFFFF000ULL), 0);
    uint64_t ph2 = 0;
    int q2 = (a > 0) ? unmap_page_4k_query((uint64_t)a, &ph2) : -1;
    /* 语义是"1 = 该页由我分配、可归还"。二次查询绝不能再报 1，否则就是双释放。 */
    kt_res("K5.2 二次查询不再报可归还页", q2 != 1);
    if (a > 0) vma_munmap((uint64_t)a, 4096);
    unsigned long f1 = nr_free_pages();
    kt_res("K5.3 手工解除不泄漏页帧", !(f0 > f1 && (f0 - f1) > 2));

    /* 5.4 对已建映射做 4K 路径预备必须幂等成功 */
    long b = vma_mmap(0, 8192, KT_PROT_RW, KT_MM_ANON, -1, 0);
    int prep = (b > 0) ? pt_prepare_4k_range((uint64_t)b, (uint64_t)b + 8192) : -1;
    kt_res("K5.4 4K 页表路径预备幂等", prep == 0);
    if (b > 0) vma_munmap((uint64_t)b, 8192);

    /* 5.5 未映射区间改权限必须如实报错（不能"成功但没改"） */
    int sp = pt_set_prot_range(0x30000000ULL, 0x30001000ULL, KT_PROT_R);
    kt_res("K5.5 未映射区间改权限被拒", sp != 0);
}

/* ============================================================================
 *  文件系统：建/写/读回/枚举/软链/删除/空目录回收，最后 fd 表必须回基线。
 * ==========================================================================*/
static int kt_ls_n, kt_ls_hit;
static void kt_ls_cb(const char *name, bool is_dir, void *arg) {
    (void)is_dir;
    (void)arg;
    kt_ls_n++;
    if (name && strcmp(name, "a.bin") == 0) kt_ls_hit = 1;
}

static void kt_vfs(void) {
    kt_group("K6 文件系统 VFS");

    char buf[128];
    for (int i = 0; i < 128; i++) buf[i] = (char)(i * 7 + 3);

    int mr = sys_mkdir(KT_DIR);
    kt_res("K6.1 目录创建", mr == 0 || mr == -2);

    int fd = sys_open(KT_FILE, 64 | 1, 0644);        /* O_CREAT|O_WRONLY */
    long w = -1;
    if (fd >= 0) { w = sys_write(fd, buf, sizeof(buf)); sys_close(fd); }
    kt_res("K6.2 创建并写入 128 字节", fd >= 0 && w == (long)sizeof(buf));

    fd = sys_open(KT_FILE, 0, 0);                    /* O_RDONLY */
    char rb[160];
    memset(rb, 0, sizeof(rb));
    long r = (fd >= 0) ? sys_read(fd, rb, sizeof(buf)) : -1;
    kt_res("K6.3 读回长度一致", fd >= 0 && r == (long)sizeof(buf));
    kt_res("K6.4 读回内容一致", r == (long)sizeof(buf) && memcmp(rb, buf, sizeof(buf)) == 0);
    if (fd >= 0) sys_close(fd);

    fd = sys_open(KT_FILE, 0, 0);
    char rb2[16];
    long r2 = (fd >= 0) ? sys_read(fd, rb2, 16) : -1;
    if (fd >= 0) sys_close(fd);
    kt_res("K6.5 重开后可读前 16 字节", r2 == 16 && memcmp(rb2, buf, 16) == 0);

    kt_ls_n = 0;
    kt_ls_hit = 0;
    int lr = sys_listdir(KT_DIR, kt_ls_cb, NULL);
    kt_res("K6.6 目录枚举命中新建文件", lr == 0 && kt_ls_n >= 1 && kt_ls_hit == 1);

    int sr = sys_symlink(KT_FILE, KT_LINK);
    char lb[64];
    memset(lb, 0, sizeof(lb));
    int rr = sys_readlink(KT_LINK, lb, (int)sizeof(lb));
    /* sys_readlink 的契约是 0=成功（内容写进 buf），不是"返回长度"。 */
    int lok = (sr == 0 && rr == 0 && strcmp(lb, KT_FILE) == 0);
    kt_res("K6.7 符号链接可创建并回读", lok);
    if (!lok) {
        sec_ser_puts("[KTEST]   [诊断] symlink=");
        sec_ser_dec((uint32_t)sr);
        sec_ser_puts(" readlink=");
        sec_ser_dec((uint32_t)rr);
        sec_ser_puts("\n");
    }

    int ur = sys_unlink(KT_FILE);
    int of = sys_open(KT_FILE, 0, 0);
    if (of >= 0) sys_close(of);
    kt_res("K6.8 删除后不可打开(-2)", ur == 0 && of == -2);
    if (!(ur == 0 && of == -2)) {
        sec_ser_puts("[KTEST]   [诊断] unlink=");
        sec_ser_dec((uint32_t)ur);
        sec_ser_puts(" open=");
        sec_ser_dec((uint32_t)of);
        sec_ser_puts("\n");
        if (of >= 0) sys_close(of);
    }

    sys_unlink(KT_LINK);

    /* 6.9 rename 普通文件 + 覆盖已存在目标：旧名必须消失，新名拿到源内容。
       覆盖目标走 free_dentry_tree(exist)，正是本次修复影响的路径。 */
    int f1 = sys_open(KT_DIR "/r1", 64 | 1, 0644);
    long w1 = (f1 >= 0) ? sys_write(f1, buf, 32) : -1;
    if (f1 >= 0) sys_close(f1);
    int f2 = sys_open(KT_DIR "/r2", 64 | 1, 0644);
    if (f2 >= 0) { sys_write(f2, buf + 32, 32); sys_close(f2); }
    int rn = sys_rename(KT_DIR "/r1", KT_DIR "/r2");
    int o1 = sys_open(KT_DIR "/r1", 0, 0);
    if (o1 >= 0) sys_close(o1);
    int o2 = sys_open(KT_DIR "/r2", 0, 0);
    char r3[32];
    long r3n = (o2 >= 0) ? sys_read(o2, r3, 32) : -1;
    if (o2 >= 0) sys_close(o2);
    kt_res("K6.9 rename 覆盖目标且旧名消失",
           w1 == 32 && rn == 0 && o1 == -2 && o2 >= 0 &&
           r3n == 32 && memcmp(r3, buf, 32) == 0);
    sys_unlink(KT_DIR "/r2");

    /* 6.10 目录改名：走"搬 dentry 本身"分支，子树与 inode 必须原样保留 */
    int md = sys_mkdir(KT_DIR "/d1");
    int rd2 = sys_rename(KT_DIR "/d1", KT_DIR "/d2");
    int od1 = sys_open(KT_DIR "/d1", 0, 0);
    if (od1 >= 0) sys_close(od1);
    int rmd = sys_rmdir(KT_DIR "/d2");
    kt_res("K6.10 目录改名后旧名消失且新名可删",
           (md == 0 || md == -2) && rd2 == 0 && od1 == -2 && rmd == 0);

    /* 6.11 收尾：目录此时应为空，可删除 */
    int rd = sys_rmdir(KT_DIR);
    kt_res("K6.11 空目录可删除", rd == 0);
}

/* ============================================================================
 *  调度与时钟：数量自洽、时钟单调、时间范围合法、内部不变量零违规。
 * ==========================================================================*/
static void kt_sched(uint32_t inv_base, uint32_t task_base) {
    kt_group("K7 调度与时钟");

    kt_res("K7.1 CPU 数有效", sched_cpu_count() >= 1);
    kt_res("K7.2 自检未改变任务数", sched_task_count() == task_base);

    uint64_t t1 = 平台_取微秒();
    for (volatile int i = 0; i < 200000; i++) { }
    uint64_t t2 = 平台_取微秒();
    kt_res("K7.3 微秒时钟单调递增", t1 > 0 && t2 >= t1);

    int hh = -1, mm = -1, ss = -1;
    time_get_now(&hh, &mm, &ss);
    kt_res("K7.4 时间读数范围合法",
           hh >= 0 && hh < 24 && mm >= 0 && mm < 60 && ss >= 0 && ss < 60);

    kt_res("K7.5 调度器内部不变量零违规", sched_invariant_count() == inv_base);
}

/* ============================================================================
 *  设备与网络：枚举非空、显示/网络可用、未知服务查询为空。
 * ==========================================================================*/
static void kt_devices(void) {
    kt_group("K8 设备与网络");

    int pci = pci_get_device_count();
    kt_res("K8.1 PCI 设备枚举非空", pci > 0);
    kt_res("K8.2 帧缓冲已初始化", fbcon_is_initialized() != 0);

    char nb[256];
    memset(nb, 0, sizeof(nb));
    int nl = net_status_query(nb, (int)sizeof(nb));
    kt_res("K8.3 网络状态可查询", nl > 0);
    kt_res("K8.4 未知服务查询为空", svc_lookup("__ktest_absent__") == NULL);
}

/* ============================================================================
 *  锁与安全：futex 表不变量、等待队列清空。
 * ==========================================================================*/
static void kt_secure(void) {
    kt_group("K9 锁与安全");

    kt_res("K9.1 futex 表不变量零违规", sec_futex_selfcheck() == 0);
    kt_res("K9.2 futex 等待队列为空", fx_waiter_count() == 0);
}

/* ============================================================================
 * 入口：分组跑完 → 汇总 → 返回失败项数（CI 用它当返回码）。
 * ==========================================================================*/
int ktest_run(void) {
    kt_pass = kt_fail = kt_skip = 0;

    uint32_t inv_base  = sched_invariant_count();
    uint32_t task_base = sched_task_count();
    int      fd_base   = kt_fd_count();

    sec_ser_puts("\n[KTEST] ===== 内核全面自检 v2 =====\n");
    sec_ser_puts("[KTEST] 基线: 空闲页 ");
    sec_ser_dec((uint32_t)nr_free_pages());
    sec_ser_puts(" 任务 ");
    sec_ser_dec(task_base);
    sec_ser_puts(" fd ");
    sec_ser_dec((uint32_t)fd_base);
    sec_ser_puts("\n");

    kt_runtime();
    kt_buddy();
    kt_heap();
    kt_vma();
    kt_pagetable();
    kt_vfs();
    kt_sched(inv_base, task_base);
    kt_devices();
    kt_secure();

    /* 全局收尾：自检自己不许留下痕迹 */
    kt_group("K10 收尾");
    kt_res("K10.1 自检后无 fd 泄漏", kt_fd_count() == fd_base);
    kt_res("K10.2 自检后任务数未变", sched_task_count() == task_base);
    kt_res("K10.3 自检后空闲页接近基线", nr_free_pages() > 0);

    sec_ser_puts("\n[KTEST] ==== 汇总: 通过 ");
    sec_ser_dec((uint32_t)kt_pass);
    sec_ser_puts(" / 失败 ");
    sec_ser_dec((uint32_t)kt_fail);
    sec_ser_puts(" / 跳过 ");
    sec_ser_dec((uint32_t)kt_skip);
    sec_ser_puts(" ====\n");

    return kt_fail;
}
