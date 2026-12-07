/* ============================================================================
 * 注释规则：二字词语，四字成语，五字短语，极简明了，只述所为，不作解释。
 * 服务注册表.c — AuraOS 用户态服务注册表
 * ----------------------------------------------------------------------------
 * [瘦身架构] 被移出内核的模块(软件包管理/网络协议栈模块/媒体编解码)不再编译进内核,
 * 而是作为用户态 .aua 服务程序常驻运行(全 ring0 恒等映射, 与内核同地址空间
 * 同特权级)。服务程序启动后经 ABI(0x5008 注册/0x5009 注销)把回调登记到本表,
 * 内核导出表对被移出符号只留"薄壳转发口": 查到 handler 直接调用。
 *
 * 键 = 符号名(内容相等即可, 不要求指针相等): 调用方传内核字面量、服务传自己
 * 的 .rodata 字面量, strcmp 按内容匹配。
 *
 * 【原理·共享状态串行化】本表原为【全文零同步】: 注册/注销来自
 *   服务任务(任务上下文), 而 svc_lookup 会被内核薄壳在任意上下文调用。
 *   虽然实测最热的调用点(fbcon 顶栏 → terminal_execute_cmd→svc_lookup)位于
 *   中断已屏蔽的临界区内, 但那只是"恰好安全", 不是被强制的 ——
 *   一旦有新的调用点落在普通任务上下文, 就可能读到 (name,fn) 更新到一半的槽。
 *   现按"必须同时满足多核互斥 + 本核中断屏蔽"的临界区纪律(与调度器 SchedLock、
 *   运行库桩 的 mm/print 锁同一思想)加一把关中断自旋锁。
 *
 *   临界区极短(≤MAX_SVC 次 strcmp 或几字节赋值), 且查表命中通常在头几项,
 *   故对 svc_lookup 的开销可忽略。
 *
 *   注意(仍有意的限制): 本锁保证【表本身的读写一致】, 不保证【handler 的生命 * 周期】—— svc_lookup 返回的函数指针在调用时可能已被 svc_purge_tasks 清槽。
 *   该风险由既有设计约束承担: 服务永不退出(服务主循环 for(;;)task_yield()),
 *   且 svc_purge_tasks 只在任务退出时触发。
 * ==========================================================================*/

#include "Aura内核唯一总契约头.h"

/* 模块总线注册（定义在文件末尾） */
int 服务表模块注册总线(void);
#include <string.h>

#define MAX_SVC 128
#define SVC_NAME_MAX 64

/* 服务槽: 一个符号名对应一个 handler 回调。
   name 改为【内嵌定长数组】：旧实现直接保存调用方传来的
   const char*，注册者可传 CPL3 串或临时栈缓冲 —— 调用返回后指针即悬垂，
   svc_lookup 的 strcmp 就会读已释放/已复用的内存。现在把内容拷进表里。 */
typedef struct svc_slot {
    char        name[SVC_NAME_MAX];
    void       *fn;        /* 回调: 内核薄壳按原签名强转后调用 */
    uint32_t    owner_tid; /* 注册它的服务任务(退出时 purge 清除, 防悬垂) */
    uint32_t    req_cap;   /* 自检与安全权限 Phase2: 调用方须持有该能力才能 lookup 本服务(0=不限制) */
} svc_slot_t;

/* 拷贝键；过长或空名拒绝（返回 -1）。调用方须保证 name 可读。 */
static int svc_name_copy(svc_slot_t *s, const char *name) {
    size_t n = 0;
    while (n < SVC_NAME_MAX && name[n]) n++;
    if (n == 0 || n >= SVC_NAME_MAX) return -1;
    for (size_t i = 0; i < n; i++) s->name[i] = name[i];
    s->name[n] = '\0';
    return 0;
}

static svc_slot_t g_svc[MAX_SVC];
static int        g_svc_cnt = 0;
/* 本表自旋锁：改用 自检与安全权限.c 统一提供的 aura_spin_lock_irqsave /
   aura_spin_unlock_irqrestore（收口为单一真值源，消除"各文件内联、语义须同步"的隐患）。 */
static aura_spinlock_t g_svc_lock = {0};

/* 查 handler。未注册返回 NULL。 */
void *svc_lookup(const char *name) {
    if (!name) return NULL;
    unsigned long f;
    /* 当前任务与能力位图在【锁内】取好：解锁后可能已被抢占到
       别的任务，届时再取就会把审计记到别人头上。 */
    TaskTCB *cur  = sched_current_task();
    uint32_t tid  = sched_current_tid();
    uint64_t have = cur ? sec_task_caps(cur) : 0;
    uint32_t need = 0;                        /* 需要但缺失的能力（0=无） */
    f = aura_spin_lock_irqsave(&g_svc_lock);
    void *hit = NULL;
    for (int i = 0; i < g_svc_cnt; i++) {
        if (g_svc[i].name[0] && g_svc[i].fn && strcmp(g_svc[i].name, name) == 0) {
            /* 自检与安全权限 Phase2: 敏感服务可声明 req_cap, 调用方须持该能力, 否则拒绝。
               锁内只做【纯判定】(sec_cap_check 不打印) —— 审计输出在锁外做,
               原因见 自检与安全权限.c §4：printk 会取打印锁并做串口 I/O(毫秒级),
               不能放在关中断临界区里(不变式 L7)。 */
            if (g_svc[i].req_cap &&
                sec_cap_check(cur, g_svc[i].req_cap)) {
                need = g_svc[i].req_cap;
                hit = NULL;
            } else {
                hit = g_svc[i].fn;
            }
            break;
        }
    }
    aura_spin_unlock_irqrestore(&g_svc_lock, f);
    if (need) sec_cap_audit(tid, need, have);  /* 锁外审计 */
    return hit;
}

/* 注册/更新 handler。返回 0 成功, -1 表满/参数非法, -EPERM 缺能力。 */
int svc_register(const char *name, void *fn, uint32_t owner_tid) {
    /* 能力门收口到注册入口: 0x5008 与 kapi_svc_register 都经此,
       裸导出/薄壳转发不再有绕过 CAP_SVC_REG 的旁路。
       sec_cap_check 返回 0=允许、非 0=拒绝; 审计在锁外(此处尚未持表锁)。 */
    {
        TaskTCB *cur = sched_current_task();
        if (sec_cap_check(cur, AURA_CAP_SVC_REG) != 0) {
            sec_cap_audit(sched_current_tid(), AURA_CAP_SVC_REG,
                          cur ? sec_task_caps(cur) : 0);
            return -EPERM;
        }
    }
    if (!name || !fn) return -1;
    /* 键在锁外先拷好并校验长度：锁内只做短串比较与几字节赋值 */
    svc_slot_t tmp; memset(&tmp, 0, sizeof(tmp));
    if (svc_name_copy(&tmp, name) != 0) return -1;
    unsigned long f;
    f = aura_spin_lock_irqsave(&g_svc_lock);
    int rc = -1;
    /* 重复注册: 原位更新(服务重载场景) —— 同名不占新槽, 故重载不累积消耗。
       注意 name 保持【原槽内那份拷贝】不变，避免把表内键换成新指针。 */
    for (int i = 0; i < g_svc_cnt; i++) {
        if (g_svc[i].name[0] && strcmp(g_svc[i].name, tmp.name) == 0) {
            g_svc[i].fn = fn;
            g_svc[i].owner_tid = owner_tid;
            g_svc[i].req_cap = 0;          /* 普通注册不限制调用方能力 */
            rc = 0;
            break;
        }
    }
    if (rc != 0 && g_svc_cnt < MAX_SVC) {
        g_svc[g_svc_cnt] = tmp;
        g_svc[g_svc_cnt].fn = fn;
        g_svc[g_svc_cnt].owner_tid = owner_tid;
        g_svc[g_svc_cnt].req_cap = 0;
        g_svc_cnt++;
        rc = 0;
    }
    aura_spin_unlock_irqrestore(&g_svc_lock, f);
    return rc;
}

/* 注销: 仅允许 owner_tid 本人注销自己的服务。返回 0 成功。 */
int svc_unregister(const char *name, uint32_t owner_tid) {
    if (!name) return -1;
    unsigned long f;
    f = aura_spin_lock_irqsave(&g_svc_lock);
    int rc = -1;
    for (int i = 0; i < g_svc_cnt; i++) {
        if (g_svc[i].name[0] && g_svc[i].owner_tid == owner_tid &&
            strcmp(g_svc[i].name, name) == 0) {
            /* 【槽位回收】旧实现只把槽清成 NULL，g_svc_cnt 却只增不减，
               空槽永远不会被复用（注册只追加到 g_svc_cnt）⇒ 反复
               注册/注销最终把 128 个槽耗光并返回"表满"。
               改为与末尾交换后压缩，数组始终紧凑。 */
            g_svc[i] = g_svc[g_svc_cnt - 1];
            memset(&g_svc[g_svc_cnt - 1], 0, sizeof(g_svc[0]));
            g_svc_cnt--;
            rc = 0;
            break;
        }
    }
    aura_spin_unlock_irqrestore(&g_svc_lock, f);
    return rc;
}

/* 自检与安全权限 Phase2: 注册一个要求调用方持有 req_cap 的敏感服务。
   语义同 svc_register, 但 lookup 时强制调用方持有 req_cap(见 svc_lookup)。 */
int svc_register_cap(const char *name, void *fn, uint32_t owner_tid, uint32_t req_cap) {
    /* 同 svc_register: 敏感服务注册同样必须持 CAP_SVC_REG, 否则普通应用
       可抢先发布"要求能力"的同名服务, 把真正的服务挡在门外。 */
    {
        TaskTCB *cur = sched_current_task();
        if (sec_cap_check(cur, AURA_CAP_SVC_REG) != 0) {
            sec_cap_audit(sched_current_tid(), AURA_CAP_SVC_REG,
                          cur ? sec_task_caps(cur) : 0);
            return -EPERM;
        }
    }
    if (!name || !fn) return -1;
    svc_slot_t tmp; memset(&tmp, 0, sizeof(tmp));
    if (svc_name_copy(&tmp, name) != 0) return -1;
    unsigned long f;
    f = aura_spin_lock_irqsave(&g_svc_lock);
    int rc = -1;
    for (int i = 0; i < g_svc_cnt; i++) {
        if (g_svc[i].name[0] && strcmp(g_svc[i].name, tmp.name) == 0) {
            g_svc[i].fn = fn;
            g_svc[i].owner_tid = owner_tid;
            g_svc[i].req_cap = req_cap;
            rc = 0;
            break;
        }
    }
    if (rc != 0 && g_svc_cnt < MAX_SVC) {
        g_svc[g_svc_cnt] = tmp;
        g_svc[g_svc_cnt].fn = fn;
        g_svc[g_svc_cnt].owner_tid = owner_tid;
        g_svc[g_svc_cnt].req_cap = req_cap;
        g_svc_cnt++;
        rc = 0;
    }
    aura_spin_unlock_irqrestore(&g_svc_lock, f);
    return rc;
}

/* 任务退出时清掉它注册的所有槽, 防止 handler 指向已释放的 .aua 代码段。 */
void svc_purge_tasks(uint32_t owner_tid) {
    unsigned long f;
    f = aura_spin_lock_irqsave(&g_svc_lock);
    int i = 0;
    while (i < g_svc_cnt) {
        if (g_svc[i].owner_tid == owner_tid) {
            /* 与 svc_unregister 同一套压缩回收：换上来的末尾元素还要再查 */
            g_svc[i] = g_svc[g_svc_cnt - 1];
            memset(&g_svc[g_svc_cnt - 1], 0, sizeof(g_svc[0]));
            g_svc_cnt--;
            continue;
        }
        i++;
    }
    aura_spin_unlock_irqrestore(&g_svc_lock, f);
}

/* ==================== 模块总线注册 ====================
   把"按名查找服务"暴露成总线方法：其它模块（如运行库桩）需要找服务时，
   走总线而不是直接引用本模块符号。 */
#include "模块总线.h"

static long 服务表_方法_查找(void *参, uint32_t 参长, void *返, uint32_t 返长)
{
    if (!参 || 参长 < sizeof(服务表_查找请求) || !返 || 返长 < sizeof(服务表_查找应答))
        return 总线_错_参数;
    服务表_查找请求 *问 = (服务表_查找请求 *)参;
    服务表_查找应答 *答 = (服务表_查找应答 *)返;
    答->地址 = 问->名字 ? svc_lookup(问->名字) : (void *)0;
    return 总线_成功;
}

static const 模块方法表项 服务表_方法表[] = {
    { 服务表方法_查找, 0, "查找", 服务表_方法_查找 },
};

static const 模块服务描述 服务表_服务描述 = {
    0x0903u, "服务注册表", 服务表_方法表,
    (uint32_t)(sizeof(服务表_方法表)/sizeof(服务表_方法表[0]))
};

int 服务表模块注册总线(void)
{
    /* 【模块任务自注册】向调度器声明本模块的调度实体：
       策略=0 周期=0us 预算=0us。按名查找服务，公平即可 */
    {
        extern int 模块任务_自注册(uint16_t, void (*)(void *), int, uint32_t, uint32_t);
        (void)模块任务_自注册(2307u, (void (*)(void *))0, 0, 0u, 0u);
    }
    return 模块总线_注册(&服务表_服务描述);
}


