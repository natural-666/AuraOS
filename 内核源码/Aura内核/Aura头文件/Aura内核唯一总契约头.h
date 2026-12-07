// ============================================================================
// AuraOS内核公共头文件 v12.1
// 统一Aura调度引擎与其他模块的接口
// ============================================================================

#ifndef _AURA_KERNEL_H
#define _AURA_KERNEL_H

#include <stdint.h>
#include <stdbool.h>
#include <stdatomic.h>
#include <stddef.h>
#include <string.h>    // strcpy, memset, memcpy

/* errno(受保护)：仅内核内部判定使用, 带守卫避免与各处 errno 块重复 */
#ifndef EPERM
#define EPERM 1
#endif

/* 裸机适配：前向声明标准库函数（由运行库桩.c或宿主环境实现） */
int printf(const char *fmt, ...);
int snprintf(char *缓冲, size_t size, const char *fmt, ...);
void *malloc(size_t size);
void free(void *ptr);
void *calloc(size_t n, size_t size);

/* 2MB 大页恒等映射（MMIO 区域：APIC/IOAPIC 等，页表默认未映射）*/
void map_page_2m(uint64_t virt, uint64_t phys);
/* 4KB 小页映射/解除 —— 每任务独立页表 + 按需映射的基础 */
int  map_page_4k(uint64_t virt, uint64_t phys);
int  unmap_page_4k(uint64_t virt);
/* 映射保护位（mmap/mprotect 的 ABI，唯一真值源）。
   与 Linux PROT_* 数值一致；PROT_NONE 的页仍保持 PRESENT（保留物理页归属
   信息供 munmap 回收），但清 U/W 并置 NX —— ring0 应用模型下"不可读"无法
   对 ring0 硬保证，至少写/取指已被 MMU 拒绝。 */
#define AURA_PROT_NONE  0x0
#define AURA_PROT_READ  0x1
#define AURA_PROT_WRITE 0x2
#define AURA_PROT_EXEC  0x4
/* 带【归属位】的 4KB 映射/解除（VMA/mmap 专用）。
   map_page_4k_owned: 与 map_page_4k 相同，但在叶项打 PTE_APP_FRAME（"本内核新分配"）。
   unmap_page_4k_query: 解除映射并回传旧 PTE 的物理页帧：
       返回 1 = 该页带 PTE_APP_FRAME，*out_phys 为物理地址，调用方负责归还；
       返回 0 = 已解除但页不属于本内核（内核恒等页/共享页），不得归还；
       返回负数 = 未解除（-1 未映射 / -2 大页 / -3 共享表）。 */
int  map_page_4k_owned(uint64_t virt, uint64_t phys);
int  unmap_page_4k_query(uint64_t virt, uint64_t *out_phys);
/* 按 prot(AURA_PROT_*) 映射：W/U/NX 均由 prot 决定，物理页帧同上。 */
int  map_page_4k_prot(uint64_t virt, uint64_t phys, int prot);
int  map_page_4k_owned_prot(uint64_t virt, uint64_t phys, int prot);
/* 就地重设 [start,end) 已映射 4KB 页的权限（mprotect 落地）。
   返回 0=成功；-1=路径缺失/叶项未映射；-2=遇到大页（先 pt_prepare_4k_range）；
   -3=路径上有共享内核表。只改权限位，保留物理基址与 PTE_APP_FRAME。 */
int  pt_set_prot_range(uint64_t start, uint64_t end, int prot);
/* 阶段1: 高半区映射(方案 B 地基)——只加映射不搬内核, 验证高半区可访问 */
void map_kernel_high_half(void);
void test_high_half(void);
void *kcalloc(size_t n, size_t size, int 旗标);

/* ============================================================================
 * 【每进程独立页表】页表根的装载与内核主页表登记
 * ----------------------------------------------------------------------------
 * 契约单点声明于此（此前 pt_switch / pt_kernel_root 只在调用点各自 extern，
 * 已出现过签名不一致的历史坑）。
 *
 * pt_kernel_root()  返回【当前】CR3 —— 切到某进程的私有页表后它就不再是
 *   "内核主页表"了；要切回内核完整视图必须用 pt_kernel_pml4_phys()。
 * pt_kernel_pml4_phys()  内核主页表的物理地址（启动早期记下，见 pt_record_kernel_root）。
 * pt_record_kernel_root() 在【第一次切走之前】调用一次（当前 fbcon_init 里调）。
 * pt_switch()         装载 CR3。传 0 = 回到内核主页表（pt_kernel_pml4_phys；
 *                     未记录时按当前 CR3 重载）。不再是静默空操作。
 * ==========================================================================*/
uint64_t pt_kernel_root(void);
uint64_t pt_kernel_pml4_phys(void);
void     pt_record_kernel_root(void);
void     pt_switch(uint64_t pml4_phys);
/* 建立 physmap（物理 0..4GB -> AURA_PHYSMAP_OFF，PML4[510]）。
   必须在页分配器首次发页之前调用；幂等。页表页为静态数组，不消耗页池。 */
void     pt_physmap_init(void);

/* ============================================================================
 * 【每进程独立页表】应用地址空间（per-process address space）
 * ----------------------------------------------------------------------------
 * pt_create_app_space():
 *   为一个应用实例建一张【私有】页表根：
 *     · 低半区的 PDPT/PDT 是私有副本；高半区共享内核那一支
 *     · keep 区间（本应用的镜像段/栈窗/堆窗）拆成 4KB 映射；
 *       g_app_dynmap=0 时物理页不变(VA=PA)，=1 时改为分配独立物理页帧(VA!=PA)
 *     · drop 区间内【不属于本进程】的页被摘成"未映射"
 *       ⇒ 本进程访问别的应用的地址 ⇒ #PF ⇒ 由异常处理器转成"杀掉肇事应用"
 *   keep 是区间列表（每项 [lo,hi) 成对）：段可能不连续，取外包会误保留
 *   别的应用的段 ⇒ 窄化失效。
 * pt_free_app_space():
 *   回收该空间的私有页表页。★ 调用前必须已切走（CR3 不能指着它）。
 * ========================================================================*/
uint64_t pt_create_app_space(const uint64_t *keep, const uint64_t *attr, int keep_cnt,
                              uint64_t drop_lo, uint64_t drop_hi);
/* 失败码: 成功 = PML4 物理地址(页对齐)；0 = 地址/几何冲突(换址可重试)；
   PT_CREATE_ABORT = 页表资源/映射失败(换址重试无用)。 */
#define PT_CREATE_ABORT 1ULL
void     pt_free_app_space(uint64_t pml4_phys);

/* 释放某个地址空间（CR3）的 VMA 记录。幂等。
 * 传【当前 CR3】时会先解除区间映射并归还私有页；传其他 CR3 时只清记录
 * （调用方已/正在销毁那棵页表树，不得按当前 CR3 操作）。 */
void     vma_release_space(uint64_t root);

/* 【A 档】应用动态映射灰度开关（定义在 Aura内核/页表管理.c）。
 *   0(默认) = 恒等映射 VA=PA，行为与旧版完全一致；
 *   1       = keep 区每页分配独立物理页帧并映射 VA→PA，退出时按 PTE 标记归还。
 *   由引导参数 dynmap=1 打开；默认关保证可单点回退。 */
extern int g_app_dynmap;

/* keep 区间属性位（加载器 → pt_create_app_space 的 ABI，唯一真值源）。 */
#define PT_KEEP_USER   1   /* 该区间对 ring3 开放（叶项 U=1） */
#define PT_KEEP_DYN    2   /* 该区间来自用户动态区（栈/堆），不是镜像区 */
#define PT_KEEP_STACK  4   /* 该区间是应用栈：dynmap=1 时仍保持 VA=PA，
                            * 内核在应用栈上执行且装载子应用会切 CR3，
                            * 解耦栈会让切表前后同一 VA 落到不同物理页。 */

/* 应用区边界的权威来源（由链接器符号推导，见 Aura内核/页表管理.c）。 */
void     pt_app_arena_check(void);
uint64_t pt_app_arena_lo(void);
uint64_t pt_app_arena_hi(void);
/* 内核镜像物理终点（_kernel_end）：动态区下界由它推导，禁止再写死 96MB */
uint64_t pt_kernel_end_phys(void);
/* 用户动态区（栈/堆的唯一分配源）边界，KIND_ATTR 见 地址空间.c */
uint64_t user_dyn_arena_lo(void);
uint64_t user_dyn_arena_hi(void);
long     mm_dyn_alloc(uint64_t size, uint32_t kind, uint32_t tid,
                      uint64_t *out_lo, uint64_t *out_hi);
/* 换址重试版：attempt 0=区底部；1..3=1/4、1/2、3/4 起点（回绕补扫） */
long     mm_dyn_alloc_attempt(uint64_t size, uint32_t kind, uint32_t tid,
                              uint32_t attempt, uint64_t *out_lo, uint64_t *out_hi);
void     mm_dyn_free(uint64_t lo);
int      mm_dyn_audit(void);

/* 任务被强杀时的装载资源回收入口：按 TID 归还在途包缓冲、各层动态窗与私有页表。
   前置条件：该任务已不在任何 CPU 上运行。幂等（资源已清则退化为空操作）。
   现状无调用者：IPC与进程管理.c 的 kill 是协作式登记，目标任务在 syscall 边界自行 aura_prog_exit，
   已走加载器统一清理；本接口留给"绕过任务自清理"的强制销毁路径。 */
void     aura_prog_reap(uint32_t tid);

/* 其他模块使用的前向声明 */
struct pci_dev;
struct kstatfs;

/* PCI 设备结构( 统一收口, 原先散落在 设备枚举.c/usb_xhci.c 各定义一份,
   现集中于此供所有驱动 include 后可见完整定义) */
struct pci_device {
    uint16_t vendor_id;
    uint16_t device_id;
    uint16_t command;
    uint16_t status;
    uint8_t revision;
    uint8_t prog_if;
    uint8_t subclass;
    uint8_t class_code;
    uint8_t cache_line_size;
    uint8_t latency_timer;
    uint8_t header_type;
    uint8_t bist;
    uint32_t bar[6];
    uint8_t bus;
    uint8_t slot;
    uint8_t func;
    /* 配置空间 0x3C 的 INTx 中断线（固件分配）。
       0 或 0xFF = 未分配；驱动据此选择"中断驱动"还是"退回轮询"。
       追加在结构末尾：不改变既有字段偏移，不影响其它消费方。 */
    uint8_t irq;
};
struct kobject;
struct kstat;
struct kobj_uevent_env;
struct iattr;
struct file;

// 平台相关常量
#if defined(__x86_64__) || defined(_M_X64) || defined(__aarch64__) || defined(_M_ARM64)
    #define BITS_PER_LONG   64
#else
    #define BITS_PER_LONG   32
#endif

// ==================== 平台检测 ====================
#if defined(__x86_64__) || defined(_M_X64)
    #ifndef ARCH_X86_64
        #define ARCH_X86_64
    #endif
    #include <immintrin.h>
#elif defined(__aarch64__) || defined(_M_ARM64)
    #ifndef ARCH_ARM64
        #define ARCH_ARM64
    #endif
#elif defined(__arm__)
    #ifndef ARCH_ARM32
        #define ARCH_ARM32
    #endif
#endif

// ==================== 基本类型定义 ====================
// 仅在系统头文件未提供时定义（兼容裸机编译和主机编译）
// 注意：必须放在 #include <immintrin.h> 之后，因为后者间接引入 <sys/types.h>
#ifndef __ssize_t_defined
typedef int64_t     ssize_t;
#define __ssize_t_defined 1
#endif
#ifndef __off_t_defined
typedef int64_t     off_t;
#define __off_t_defined 1
#endif
// loff_t: glibc无条件定义，裸机环境需要自行定义
#ifndef _SYS_TYPES_H
typedef uint64_t    loff_t;
#endif
#ifndef __dev_t_defined
typedef uint32_t    dev_t;
#define __dev_t_defined 1
#endif
#ifndef __ino_t_defined
typedef uint64_t    ino_t;
#define __ino_t_defined 1
#endif
typedef uint32_t    umode_t;        // 模式位 (系统头文件无此类型)
typedef uint64_t    dma_addr_t;     // DMA地址 (系统头文件无此类型)

// u8/u16/u32 类型（裸机环境需要）
#ifndef __u8_defined
typedef uint8_t     u8;
typedef uint16_t    u16;
typedef uint32_t    u32;
#define __u8_defined 1
#endif
// u64 已在电源管理接口区域定义，此处不重复

// ==================== Aura调度引擎接口 ====================
// 返回码（0=成功，负值=失败原因）
typedef enum {
    调度成功 = 0,
    调度错_无内存 = -1,
    调度错_参数 = -2,
    调度错_未找到 = -3,
    调度错_已存在 = -4,
    调度错_准入 = -5    // 硬实时准入拒绝（单核利用率超限）
} 调度结果;

// 任务状态（必须与Aura调度引擎内部定义保持一致）
// 【修复契约不一致】原注释声称"与内部定义保持一致", 但引擎内部有 6 个
// 状态(见 Aura调度引擎.c 的任务状态机: EMPTY→READY→RUNNING→YIELDING/SLEEPING),
// 此处只列了 5 个 —— 而 sched_enum_tasks 把内部状态【原样】写入对外结构, 于是
// 阻塞在 mutex/cond 等待链上的任务对外呈现为枚举外的取值 5:
//   · 调用方无法用统一的状态判别式处理它(对外契约表达不了实现的真实状态);
//   · 也解释了"睡眠与阻塞不可区分"的观感 —— 不是不可区分, 是后者根本不在契约里。
// 契约必须覆盖实现的全部真实状态: 缺失即"注释与事实矛盾"。
typedef enum {
    任务空 = 0,     // 空槽，未使用
    任务就绪,         // 就绪，等待调度
    任务运行,       // 正在CPU上执行
    任务睡眠,      // 睡眠中，等待唤醒
    任务让出,      // 主动让出CPU
    任务阻塞        // 阻塞于同步原语（mutex/cond 等待链）
} 任务状态;

// 前向声明
struct TaskTCB;
typedef struct TaskTCB TaskTCB;

/* [接口对齐] 英文旧名(sched_* 与 sec_task_caps) → 引擎中文实现 的统一别名。
   放本 API 节之前, 使下方所有英文声明与各模块调用点在预处理期统一替换为中文符号,
   引擎(Aura调度引擎.c)中文实现成为唯一真值源; 宏不碰字符串字面量, 导出表键保持英文。 */
#include "调度接口.h"

// ==================== 任务调度API (来自 Aura调度引擎.c) ====================

// 任务管理
extern 调度结果 sched_add_task(uint32_t tid, int pri, void (*entry)(void*), void *arg);
extern 调度结果 sched_del_task(uint32_t tid);
extern void sched_run(void);
extern void sched_task_yield(void);
#define sched_yield sched_task_yield
extern void sched_sleep(uint32_t ticks);
extern void sched_sleep_ms(uint32_t ms);   // 按真实毫秒睡眠（内部按 tick_interval_us 换算）
extern 调度结果 sched_wake(uint32_t tid);

// 调度器初始化
extern void sched_init(uint32_t cpu_count, uint16_t pri_count, uint32_t 旗标);
extern int sched_init_global(uint32_t cpu_count);   // uint32_t（原 uint8_t 上限 255 核）

// 信息查询
extern uint32_t sched_task_count(void);
extern uint32_t sched_ready_count(void);
extern uint64_t sched_ctx_switches(void);
extern uint32_t sched_cpu_count(void);

// 任务枚举（供任务管理器仿进程列表）
typedef struct {
    uint32_t tid;
    int      state;       // TASK_* 状态值
    int      pri;         // 静态优先级
    int      dyn_pri;     // 动态优先级
    uint32_t running_on;  // 运行所在CPU（0xFFFFFFFF=未运行）
    uint32_t home_cpu;    // 哈希表所在CPU
    uint8_t  policy;      // FAIR/SOFT/HARD
    uint64_t cpu_time;    // 累计运行tick数
    uint32_t cpu_affinity;
    char     name[24];    // 任务名（供任务管理器显示）
    int      kind;        // 0=系统 1=后台 2=应用
    uint64_t run_delay_us;  // 入队→被选运行累计延迟(us)
    uint32_t preempt_cnt;   // 被抢占次数
    uint64_t wait_us;       // 阻塞等待累计(us)
} 任务快照;
extern int      sched_enum_tasks(任务快照 *info, int 最大);
extern uint64_t mem_get_total_bytes(void);
extern uint64_t mem_get_free_bytes(void);
extern uint64_t sys_uptime_ms(void);

// EDF截止时间设置（相对截止时间，微秒）
extern 调度结果 sched_set_deadline(uint32_t tid, uint64_t deadline_us);

// G21 三策略：硬实时/软实时/虚拟时间公平（裸机RT基准等模块使用）
#define 调度_公平   0   // 虚拟时间公平（默认）
#define 调度_软实时   1   // 软实时：尽力而为 + 违约自动降级 FAIR
#define 调度_硬实时   2   // 硬实时：准入 U≤0.9，豁免 slice 抢占，EDF 优先出队
extern 调度结果 sched_rt_admit(uint32_t tid, int policy, uint64_t period_us, uint64_t wcet_us);
extern 调度结果 sched_set_policy(uint32_t tid, int policy);
extern 调度结果 sched_rt_report_miss(uint32_t tid);

// ==================== 阻塞同步原语（替代内联忙等锁，仅依赖调度器等待/唤醒） ====================
// 句柄为 u32（池内下标+1），0=无效。逻辑在 Aura调度引擎.c 的同步原语一节。
extern uint32_t sched_mutex_create(void);
extern int      sched_mutex_destroy(uint32_t h);
extern int      sched_mutex_lock(uint32_t h);
extern int      sched_mutex_unlock(uint32_t h);
extern uint32_t sched_cond_create(void);
extern int      sched_cond_destroy(uint32_t h);
extern int      sched_cond_wait(uint32_t cond_h, uint32_t mutex_h);
extern int      sched_cond_signal(uint32_t cond_h);
extern int      sched_cond_broadcast(uint32_t cond_h);
extern void     sched_wake_event(uint32_t tid, uint64_t token);


// ==================== 当前任务获取 ====================
extern TaskTCB* sched_current_task(void);
extern uint32_t sched_current_tid(void);
/* 线程组号（进程号）。无线程时 == tid。资源归属（fd/信号/futex）应按它判断。 */
extern uint32_t sched_current_tgid(void);

/* ---- [瘦身] 用户态服务注册表 (服务注册表.c) ----
   被移出内核的模块(软件包/网络/媒体)作为用户态 .aua 服务常驻运行, 启动时
   向本注册表登记回调(以符号名作键、记录 owner_tid)。内核导出表对被移出符号
   只留"薄壳转发口": 查到 handler 直接调用(full ring0 恒等映射/同地址空间),
   未注册返回 -38。注册/注销经 ABI(0x5008/0x5009) 由服务程序发出。 */
void *svc_lookup(const char *name);
int   svc_register(const char *name, void *fn, uint32_t owner_tid);
int   svc_unregister(const char *name, uint32_t owner_tid);
void  svc_purge_tasks(uint32_t owner_tid);   /* 任务退出时清其槽, 防悬垂 */

/* ==================== 自检与安全权限 安全与权限：capability 位图 (Phase 2) ====================
 * 设计思路与 Linux 能力制(capability)对齐：MMU 负责硬隔离(每任务页表/U 位/ring3)，
 * capability 负责"特权操作"的策略层授权。每个任务持一份能力位图(TaskTCB.caps)，
 * 受保护操作在 syscall 入口(aura_syscall_dispatch)与服务网关(svc_lookup)统一查
 * sec_cap_check。自研实现、仅参照思路、不抄 Linux 源码、不触犯 GPL。
 * ---------------------------------------------------------------------------- */
#include "capability.h"   /* 能力位定义(不依赖 TCB, Aura调度引擎.c / 本契约头 共用单一真值源) */

/* 权限检查：任务 t 是否持有 cap 中的全部位。返回 0=允许, -EPERM=拒绝。
   t 为 NULL(无当前任务上下文, 如早期引导)按内核可信处理, 返回 0。
   【纯判定】无副作用、不打印 —— 可在持锁的临界区里调用。 */
int  sec_cap_check(TaskTCB *t, uint32_t cap);
/* 能力拒绝的审计输出（对应 Linux 的 "capability denied" 日志）。
   必须在【不持锁】时调用：printk 会取打印锁并做串口 I/O，放在关中断临界区里
   会长时间丢中断（不变式 L7）。tid/have 由调用方在判定时一并取好，
   避免解锁后当前任务已变导致审计张冠李戴。 */
void sec_cap_audit(uint32_t tid, uint32_t cap, uint64_t have);
/* 取任务当前能力位图(TCB 字段访问封装在 Aura调度引擎.c；写入由创建路径内部完成，不对外暴露) */
uint64_t sec_task_caps(TaskTCB *t);
/* 带能力参数的任务创建：不可信用户应用经 run_app_as_task(加载器)调用, 落受限集；
   普通 sched_add_task 的默认能力由 平台_默认能力() 提供
   （本内核在 IPC与进程管理.c 实现为 AURA_CAP_FULL）—— Aura调度引擎 本身不认识任何能力位。 */
extern 调度结果 sched_add_task_caps(uint32_t tid, int pri, void (*entry)(void*), void *arg, uint64_t caps);
/* 调度器内部不变量违规计数（自洽性诊断，只读；违规只自增，不做打印） */
extern uint32_t sched_invariant_count(void);
/* 注册一个要求调用方持有 req_cap 的敏感服务(普通 svc_register 的 req_cap=0 变体) */
int svc_register_cap(const char *name, void *fn, uint32_t owner_tid, uint32_t req_cap);

// ==================== 内核锁原语（自检与安全权限.c 实现；参照 Linux spin_lock_irqsave 设计思路，自研不抄码） ====================
// 统一自旋锁：保存 EFLAGS + 关中断 + 原子获取。取代各文件内联的"关中断+自旋"临界区。
// 调用方以返回值保存 旗标，解锁时原样传回。
//   · 字段只用 __atomic_* 内建访问，故不再需要 volatile（原子操作自带内存序语义）；
//   · 尾部填充到 64 字节（x86-64 缓存行大小）：避免多把锁挤在同一条缓存行上互相
//     失效（伪共享）—— 争用时一条缓存行在核间反复弹跳，代价远大于锁本身。
typedef struct { unsigned char locked; unsigned char _pad[63]; } aura_spinlock_t;
extern unsigned long aura_spin_lock_irqsave(aura_spinlock_t *lock);
extern void         aura_spin_unlock_irqrestore(aura_spinlock_t *lock, unsigned long 旗标);
/* 自检与安全权限 内核自检：futex 表不变量校验（返回违规条数，0=健康）；健康计数快照。
   二者都走无锁串口输出，可在持锁/关中断现场安全调用。 */
extern int          sec_futex_selfcheck(void);
extern void         sec_stability_report(void);

// 任务粒子的哈密顿相点（θ=相位角BAM, ω=角速度Q15）
extern void sched_task_phase(uint32_t tid, int *out_q, int *out_p);

// 硬实时 one-shot 支撑：下一个需要调度器介入的时刻（距现在 µs）
extern uint32_t sched_next_deadline_us(void);

// ==================== 内存管理接口 ====================

// GFP标志
typedef uint64_t gfp_t;

#define GFP_KERNEL      0x00001
#define GFP_ATOMIC      0x00002
#define GFP_DMA         0x00004
#define GFP_HIGHUSER    0x00008
#define GFP_USER        0x00010
#define GFP_NOWAIT      0x00020
#define GFP_ZERO        0x20000

// 页面相关
#define PAGE_SHIFT      12
#define PAGE_SIZE       (1UL << PAGE_SHIFT)
#define PAGE_MASK       (~(PAGE_SIZE - 1))

// 内存分配API
extern void *kmalloc(size_t size, gfp_t 旗标);
extern void kfree(void *addr);
extern struct page *alloc_pages(gfp_t gfp, unsigned int order);
extern void __free_pages(struct page *page, unsigned int order);

// ==================== 设备驱动接口 ====================
struct device;  /* 前向声明 */

// 中断处理
typedef int (*irq_handler_t)(int irq, void *dev_id);

#define IRQF_SHARED     0x80
#define IRQF_TRIGGER_RISING    0x01
#define IRQF_TRIGGER_FALLING   0x02
#define IRQF_TRIGGER_HIGH      0x04
#define IRQF_TRIGGER_LOW       0x08

extern int request_irq(unsigned int irq, irq_handler_t handler, 
                       unsigned long 旗标, const char *name, void *dev);
extern void free_irq(unsigned int irq, void *dev);
extern int irq_set_type(unsigned int irq, unsigned int flow_type);

// DMA
struct dma_chan;

// ==================== 文件系统接口 ====================

// 文件操作标志
#define O_RDONLY        00000000
#define O_WRONLY        00000001
#define O_RDWR          00000002
#define O_CREAT         00000100
#define O_TRUNC         00001000
#define O_APPEND        00002000
#define O_NONBLOCK      00004000

// 文件权限
#define S_IFMT          0170000
#define S_IFREG         0100000
#define S_IFDIR         0040000
#define S_IFCHR         0020000
#define S_IFBLK         0060000
#define S_IFLNK         0120000
#define S_ISDIR(m)      (((m) & S_IFMT) == S_IFDIR)
#define S_ISREG(m)      (((m) & S_IFMT) == S_IFREG)
#define S_ISCHR(m)      (((m) & S_IFMT) == S_IFCHR)
#define S_ISBLK(m)      (((m) & S_IFMT) == S_IFBLK)
#define S_ISLNK(m)      (((m) & S_IFMT) == S_IFLNK)
#define S_IRUSR         0400
#define S_IWUSR         0200
#define S_IXUSR         0100
#define S_IRGRP         0040
#define S_IWGRP         0020
#define S_IXGRP         0010
#define S_IROTH         0004
#define S_IWOTH         0002
#define S_IXOTH         0001

// 文件系统API
extern int sys_open(const char *path, int 旗标, int mode);
extern int sys_close(int fd);
extern ssize_t sys_read(int fd, void *缓冲, size_t count);
extern ssize_t sys_write(int fd, const void *缓冲, size_t count);
extern off_t sys_lseek(int fd, off_t offset, int whence);
extern int vfs_fd_is_open(int fd);              /* fd 是否已登记打开（poll 区分 POLLNVAL） */
extern int sys_create_file(const char *path);   /* 创建普通文件（O_CREAT 占位的补全） */

// 磁盘枚举（文件管理器"此电脑"视图使用）
typedef void (*disk_enum_cb_t)(const char *name, const char *label,
                                uint64_t total_size, uint64_t free_size,
                                bool is_system, void *arg);
extern void disk_enum(disk_enum_cb_t cb, void *arg);
extern int  disk_get_count(void);

// VFS初始化
extern int vfs_init(void);
extern int devfs_init(void);

// ACPI 电源/重启接口
extern void acpi_init(void);
extern void acpi_poweroff(void);
extern void acpi_reboot(void);

// ==================== 同步原语 ====================

// 自旋锁（含架构相关节能回退指令，与Aura调度引擎同步）
typedef atomic_flag spinlock_t;

static inline void spin_lock(spinlock_t *lock) {
    while (atomic_flag_test_and_set_explicit(lock, memory_order_acquire)) {
#if defined(ARCH_X86_64)
        __asm__ volatile("pause");   // x86节能等待
#elif defined(ARCH_ARM64) || defined(ARCH_ARM32)
        __asm__ volatile("yield");   // ARM节能等待
#endif
    }
}

static inline void spin_unlock(spinlock_t *lock) {
    atomic_flag_clear_explicit(lock, memory_order_release);
}

static inline void spin_lock_init(spinlock_t *lock) {
    atomic_flag_clear(lock);
}

// 互斥锁 (基于调度器)
struct mutex {
    atomic_int locked;
    uint32_t owner_tid;
};

static inline void mutex_init(struct mutex *m) {
    atomic_init(&m->locked, 0);
    m->owner_tid = 0;
}

static inline void mutex_lock(struct mutex *m) {
    uint32_t tid = sched_current_tid();
    while (atomic_exchange(&m->locked, 1)) {
        sched_yield();
    }
    m->owner_tid = tid;
}

static inline void mutex_unlock(struct mutex *m) {
    m->owner_tid = 0;
    atomic_store(&m->locked, 0);
}

// 信号量
struct semaphore {
    atomic_int count;
    int max_count;
};

static inline void sema_init(struct semaphore *s, int count) {
    atomic_init(&s->count, count);
    s->max_count = count;
}

static inline void down(struct semaphore *s) {
    while (atomic_fetch_sub(&s->count, 1) <= 0) {
        atomic_fetch_add(&s->count, 1);
        sched_yield();
    }
}

static inline void up(struct semaphore *s) {
    atomic_fetch_add(&s->count, 1);
}

// ==================== 时间相关 ====================

extern uint64_t 平台_取微秒(void);
void 平台_自旋等(uint32_t us);   // 自旋延时(us) —— 前向声明，消除调用点隐式 int 声明冲突
extern void udelay(unsigned int us);
extern void mdelay(unsigned int ms);

// ==================== 窗口管理接口 ====================

// 窗口标志
typedef uint32_t WindowFlags;
#define WINDOW_FLAG_NONE        0
#define WINDOW_FLAG_TITLEBAR    (1 << 0)
#define WINDOW_FLAG_BORDER      (1 << 1)
#define WINDOW_FLAG_RESIZE      (1 << 2)
#define WINDOW_FLAG_MINIMIZE    (1 << 3)
#define WINDOW_FLAG_MAXIMIZE    (1 << 4)
#define WINDOW_FLAG_CLOSE       (1 << 5)
#define WINDOW_FLAG_DRAG        (1 << 6)
/* 注意: 原为 (1<<7)=0x0080, 与 用户态源码/Aura内核接口.h 的 WINDOW_FLAG_NOFOCUS
   (0x0080 "不聚焦") 同值异义 —— 会把"不聚焦"窗口误判成"模态阻塞整个桌面点击",
   故移至空闲位 (1<<13)。 */
#define WINDOW_FLAG_MODAL       (1 << 13)
#define WINDOW_FLAG_ALWAYS_TOP  (1 << 8)

// 前向声明
struct Window;
typedef struct Window Window;
struct Widget;
typedef struct Widget Widget;
struct Event;
typedef struct Event Event;

// 窗口管理API
extern int wm_init(void);
extern int wm_start(void);
extern void wm_stop(void);
extern Window* window_create(const char *title, int x, int y, int w, int h, WindowFlags 旗标);
extern void window_destroy(Window *win);
extern void window_move(Window *win, int x, int y);
extern void window_resize(Window *win, int w, int h);
extern void window_show(Window *win);
extern void window_hide(Window *win);
extern void window_set_focus(Window *win);
extern void window_minimize(Window *win);
extern void window_maximize(Window *win);
extern void window_restore(Window *win);
extern void window_close(Window *win);
/* 应用修改内部状态后请求重绘（下一渲染帧执行 on_paint） */
extern void window_repaint(Window *win);
/* 获取窗口当前尺寸（用于 paint 自适应；返回 0 成功，-1 失败） */
extern int  wm_get_window_size(Window *win, int *w, int *h);

// 窗口枚举（任务栏显示"正在运行的应用图标 + 活动指示条"）
typedef void (*wm_win_enum_cb_t)(const char *title, int x, int y, int w, int h,
                                  uint8_t state, uint32_t 旗标, bool visible,
                                  bool is_active, void *win, void *arg);
extern void wm_enum_windows(wm_win_enum_cb_t cb, void *arg);
/* 聚焦第 index 个可见窗口（任务栏点击运行图标）；0成功 -1失败 */
extern int  wm_focus_visible_window(int index);

// 系统调用接口
extern uint32_t sys_create_window(const char *title, int x, int y, int w, int h, uint32_t 旗标);
extern int sys_destroy_window(uint32_t window_id);
extern uint32_t* sys_get_window_buffer(uint32_t window_id);
extern int sys_update_window(uint32_t window_id);
extern int sys_get_display_info(uint32_t display_id, int *width, int *height, int *bpp);
extern int sys_push_event(Event *event);

// ==================== 桌面主程序接口 ====================

// 桌面状态
typedef enum {
    DESKTOP_STATE_NORMAL = 0,
    DESKTOP_STATE_START_MENU_OPEN,
    DESKTOP_STATE_CONTEXT_MENU,
    DESKTOP_STATE_DRAGGING_ICON,
    DESKTOP_STATE_RESIZING_WINDOW
} DesktopState;

// 桌面程序API
extern int desktop_start(void);
extern void desktop_stop(void);
extern DesktopState desktop_get_state(void);
extern void desktop_toggle_start_menu(void);

// ==================== 内核初始化 ====================

extern void kernel_main(void);

// ==================== kobject / sysfs / uevent / driver 接口 ====================
// 这些函数仅在驱动接口与管理.c中定义和使用
// 由于涉及大量内核驱动模型类型（struct kobject, struct kset等），
// 在头文件中声明会导致不完整类型签名冲突，因此不在此声明
#ifdef __AURA_DRIVER__
// 仅导出其他模块可能需要的极少量接口
extern int sysfs_init(void);
#endif /* __AURA_DRIVER__ */

// ==================== 统一驱动管理接口（不依赖不完整类型） ====================

// 驱动类别
#ifndef _DRIVER_CATEGORY_DEFINED
enum driver_category {
    DRIVER_CORE = 0,
    DRIVER_BUS,
    DRIVER_INPUT,
    DRIVER_USB,
    DRIVER_NET,
    DRIVER_STORAGE,
    DRIVER_GPU,
    DRIVER_MISC,
};
#define _DRIVER_CATEGORY_DEFINED
#endif

extern int aura_drivers_init(void);
extern bool aura_driver_is_initialized(const char *name);
extern void aura_drivers_list_status(void);
extern int aura_drivers_init_category(enum driver_category category);

// 网卡驱动
extern int e1000e_init(void);

// 存储驱动
extern int ahci_init(void);
extern int nvme_init(void);
extern int ahci_read_sectors(uint64_t lba, uint32_t count, void *缓冲);  // 块设备层 AHCI 读
extern uint64_t ahci_disk_sectors(void);   // 供块设备层获取容量
// NVMe：块层后端（blk_nvme_init）读取容量/块大小并复用其扇区读
extern int      nvme_read_sectors(uint64_t lba, uint32_t count, void *缓冲);
extern int      nvme_write_sectors(uint64_t lba, uint32_t count, const void *缓冲);
extern uint64_t nvme_disk_sectors(void);
extern uint32_t nvme_disk_block_size(void);
extern uint32_t nvme_disk_readonly(void);

// USB-MSC(大容量存储)后端
extern int xhci_msc_enumerate(void);       // 枚举 xHCI 上的 MSC 设备
extern int xhci_msc_bulk_xfer(int dir_in, void *缓冲, uint32_t len); // 一笔 bulk 传输
extern int blk_ums_init(void);             // 注册 ums0 块设备后端

// ==================== 块设备层  ====================
// 自研轻量块设备接口：FAT 文件系统只认本层，不关心物理介质。
// 后端（ATA PIO / AHCI / USB-MSC）各自注册为一个 aura_blkdev。
#define AURA_BLK_NAME_MAX  16
#define AURA_BLK_MAX       8      /* 系统内同时支持的最大块设备数 */

struct aura_blkdev {
    char     name[AURA_BLK_NAME_MAX];   // 设备名，如 "ata0" "ahci0" "ums0"
    uint64_t total_sectors;              // 容量（512 字节扇区）
    uint32_t sector_size;                // 扇区字节数（默认 512）
    bool     present;                    // 是否已探测到
    bool     readonly;                   // 只读
    void    *priv;                       // 后端私有数据

    /* 后端实现：读取 count 个扇区到 缓冲，返回 0 成功。lba 为 64 位（LBA48）。 */
    int (*read_sectors)(struct aura_blkdev *bd, uint64_t lba, uint32_t count, void *缓冲);
    /* 后端实现：写入 count 个扇区，返回 0 成功。 */
    int (*write_sectors)(struct aura_blkdev *bd, uint64_t lba, uint32_t count, const void *缓冲);
};

/* page_alloc_contig —— 分配【连续物理页】，返回【高半区虚拟地址】。
 * ============================================================================
 * 【这里曾经有一句错误注释："连续物理内存(恒等映射)"，它直接导致了多个驱动
 *   把返回值当物理地址写进 DMA 描述符 —— 网卡、AHCI、NVMe、xHCI 全都因此
 *   收发/读写全废（硬件按不存在的物理地址取数据）。
 *
 * 正确事实（务必按此理解）：
 *   · 返回值是【虚拟地址】，且位于【高半区】（phys + AURA_HIGHHALF_OFFSET，
 *     偏移 0xffffffff80000000）。低半区恒等映射只覆盖 0-4GB 的早期布局，
 *     内核堆早已搬到高半区。
 *   · 任何【硬件可见】的地址（DMA 描述符的 addr、环基址寄存器、
 *     PRDT/TRB/命令表指针…）都必须先经 aura_virt_to_phys() 换算。
 *   · 换算函数在 内存管理模块.c，要求入参 v >= 高半区偏移。
 *
 * 自检口诀：写进寄存器或描述符的地址，问一句"这是给 CPU 用的还是给设备用的"。
 *   给设备用的一律 aura_virt_to_phys()。
 * ==========================================================================*/
extern void *page_alloc_contig(size_t bytes);

/* ============================================================================
 * 跨模块公共接口 —— 【收敛】
 * ----------------------------------------------------------------------------
 * 为什么集中到这里：本项目反复出现"同一函数在不同 .c 里各自 extern，
 *   签名不一致"的问题（已实测到 40+ 组，其中 dbg_putchar 的
 *   int(int) vs void(char) 是真正的 ABI 冲突）。契约必须单点声明于头文件，
 *   所有 TU include 同一处，编译器才能发现不一致。
 *   下列函数原来各自散落在使用方 .c 里的 extern 声明，现统一在此声明。
 * ==========================================================================*/
extern void  highmem_free_pages(void *ptr, unsigned int order);   /* 内存探测.c */
extern void  highmem_free(void *ptr);                            /* order=0 便捷入口 */

/* 时间：timespec 校验与换算的唯一实现（事件层.c）。
   pm_nanosleep / timerfd_settime / ppoll 共用，避免三处各写一套且判据不一致。 */
extern long  aura_timespec_to_us(const void *ts, uint64_t *out_us);

/* 管道端别查询（进程间通信.c）—— poll/epoll 必须按端别给事件位，
   否则读端也会报告 POLLOUT，导致上层忙循环。 */
extern int   pipe_end_is_read(int fd);      /* 1=读端 0=写端 -1=非管道 */
extern int   pipe_write_err(int fd);        /* 写端且读端全关 -> 1 */

/* epoll 实例句柄（事件层.c）—— 独立 fd 段 0x600000+，不与 VFS fd 撞号 */
extern int   ev_is_epfd(int fd);
extern long  ev_epoll_close(int fd);

/* 调度器：sched_find_task 的配对归还（Aura调度引擎.c）。
   sched_find_task 把带引用的 TCB 出借给调用方，用毕必须调本函数 ——
   原来 tcb_put 是 static，外部拿不到，导致该引用必然泄漏。 */
struct TaskTCB;
extern void  sched_put_task(struct TaskTCB *t);

/* ============================================================================
 * AURA_DMA —— 把内核虚拟地址转成【硬件可见的物理地址】
 * ----------------------------------------------------------------------------
 * 为什么要有这个宏：本项目已【多次】因"把虚拟地址写进 DMA 描述符"而导致
 *   设备全废（网卡 TX/RX、AHCI、NVMe、xHCI 共 17 处）。根因是"强转一下就行"
 *   这个写法太顺手，而正确写法（调用换算函数）更长、更容易被忘掉。
 *
 * 设计目标：让【正确】写法比【错误】写法更短 —— 这样代码评审和肉眼看都觉得
 *   用宏更自然，从而从工程上减少再犯。这与 Linux 用
 *   dma_map_single()/cpu_to_le32() 之类"具名转换"取代裸强转是同一个思路。
 *
 * 用法：所有给设备用的地址一律包一层
 *     desc->addr = AURA_DMA(缓冲);
 *     writel(AURA_DMA(ring), REG_BASE + REG_OFF);
 * 千万不要写 (uint64_t)(uintptr_t)ptr —— 那是虚拟地址。
 *
 * 注：宏只做一次函数调用，无副作用；参数求值一次（不存在多次求值问题）。
 * ==========================================================================*/
extern uint64_t aura_virt_to_phys(const void *v);
#define AURA_DMA(ptr)   aura_virt_to_phys((const void *)(ptr))

/* 物理 → 内核虚拟（线性映射唯一正向入口，支持物理 0..4GB）。
   起，2GB 以上的物理页走 physmap 窗口，所以【不能再直接写 phys + AURA_HIGHHALF_OFFSET】—— 那个偏移只对 <2GB 成立，2GB 会回绕成 0。
   页表操作(pt_page_ptr/get_pml4/pt_free_frame)、内存管理、驱动一律用本函数。 */
extern uint64_t aura_phys_to_virt(uint64_t phys);

/* 高半区线性映射的固定偏移：内核虚拟地址 = 物理地址 + 本偏移。
 * 【路径统一】此前这个常量在全仓有 7 份独立副本
 *   （内存管理模块.c / 内存探测.c / 页表管理.c / 内核堆.c / 文件系统模块.c /
 *     aura加载器.c ×2 等），全部是手写立即数 —— 页表方案一旦改变，
 *   这些副本会静默变成【错的】换算，且没有任何编译期信号
 *   （不像函数签名不符会报错）。现提升为头文件里的单一真值源，
 *   配合 aura_virt_to_phys()（下方声明）构成唯一的换算实现。
 *
 * 用法约束（重要）：
 *   · 转【物理 → 内核虚拟】：直接相加，或用内存管理模块.c 的内联函数；
 *   · 转【内核虚拟 → 物理】：必须先确认落在高半区
 *     （v >= 本常量），否则应保持原值。aura_virt_to_phys() 对
 *     非高半区返回 0 —— 那是为 DMA 校验设计的语义，
 *     直接套在"低半区地址也要保留"的场景上会把地址清零。 */
#define AURA_HIGHHALF_OFFSET 0xffffffff80000000ULL

/* physmap 窗口—— 让页池能用满 4GB 物理内存。
   为什么需要第二个窗口：AURA_HIGHHALF_OFFSET 只有 2GB 的虚拟空间
   （0xFFFFFFFF80000000..0xFFFFFFFFFFFFFFFF），物理 2GB 加它就回绕成 0，
   于是页池此前被硬性钳在 2GB。
   做法：另建一条线性映射 PML4[510] => 0xFFFFFF8000000000 + phys，覆盖物理 0..4GB；
   <2GB 仍走 AURA_HIGHHALF_OFFSET（与内核映像同窗口，零改动风险），
   >=2GB 走本窗口。两个方向换算统一在 内存管理模块.c 的 page_phys_to_virt /
   page_virt_to_phys，不允许在别处手写加法。
   pt_share_kernel_all 会把 PML4[510] 复制进每个应用空间并清 U —— 内核专用。 */
#define AURA_PHYSMAP_OFF     0xffffff8000000000ULL
#define AURA_PHYSMAP_LIMIT   0x100000000ULL     /* 映射与页池上限：物理 0..4GB */

extern struct aura_blkdev *blk_register(const char *name);   /* 同名幂等：复用槽位 */
extern int                  blk_unregister(struct aura_blkdev *bd);  /* 失败回滚/拔出 */
extern int                  blk_count(void);
extern struct aura_blkdev *blk_get(int idx);
extern struct aura_blkdev *blk_find(const char *name);
extern int                  blk_set_active(struct aura_blkdev *bd);
extern struct aura_blkdev *blk_active(void);
extern void                 blk_list(void);
extern int                  blk_read(uint64_t lba, uint32_t count, void *缓冲);
extern int                  blk_write(uint64_t lba, uint32_t count, const void *缓冲);

// 后端初始化入口（由各驱动 .c 提供）
extern int blk_ata_init(void);    // 默认后端：ATA PIO（端口 0x1F0）
extern int blk_ahci_init(void);   // 后端：AHCI（复用 ahci_read_sectors）
extern int blk_nvme_init(void);   // 后端：NVMe（真机 PCIe SSD，复用 nvme_read_sectors）
extern int blk_virtio_init(void); // 后端：virtio-blk（虚拟机半虚拟化，复用 virtio_blk_*）

// 存储栈总初始化：探测并选中可用块设备，供 FAT 挂载
extern int disk_init(void);

// ==================== 网络协议栈模块接口 ====================

struct eth_addr;
struct in_addr;
struct sockaddr;
struct sockaddr_in;
struct ethhdr;
struct arphdr;
struct arp_ipv4;
struct iphdr;
struct icmphdr;
struct udphdr;
struct tcphdr;
struct socket;
struct net_packet;
struct tcp_connection;
struct sk_buff;
struct net_device;

// 网络协议栈模块初始化
extern int net_stack_init(void);
// 网络状态查询（任务管理器/网络面板复用）
extern int net_status_query(char *out, int cap);
extern void net_config(const char *ip, const char *gateway, const char *netmask);
extern void netif_receive_packet(struct sk_buff *skb);

// ARP协议
extern struct eth_addr *arp_lookup(struct in_addr ip_addr);
extern void arp_add_entry(struct in_addr ip_addr, struct eth_addr *mac_addr);
extern void arp_send_request(struct in_addr target_ip);
extern void arp_rcv(struct sk_buff *skb);

// IP层
extern int ip_send(struct sk_buff *skb, struct in_addr saddr, struct in_addr daddr,
                   uint8_t protocol, struct net_device *dev);
extern void ip_rcv(struct sk_buff *skb);

// ICMP协议
extern void icmp_send_echo_reply(struct sk_buff *skb, struct iphdr *ip_hdr);
extern void icmp_rcv(struct sk_buff *skb, struct iphdr *ip_hdr);

// UDP协议
extern int udp_bind(struct socket *sock, uint16_t port);
extern int udp_send(struct socket *sock, void *data, int len);
extern void udp_rcv(struct sk_buff *skb, struct iphdr *ip_hdr);

// TCP协议
extern struct tcp_connection *tcp_find_connection(struct in_addr src, uint16_t src_port,
                                                   struct in_addr dst, uint16_t dst_port);
extern int tcp_send_packet(struct tcp_connection *conn, uint8_t 旗标, void *data, int len);
extern void tcp_rcv(struct sk_buff *skb, struct iphdr *ip_hdr);

// Socket系统调用
extern int sys_socket(int domain, int type, int protocol);
extern int sys_bind(int fd, const struct sockaddr *addr, int addrlen);
extern int sys_listen(int fd, int backlog);
extern int sys_accept(int fd, struct sockaddr *addr, int *addrlen);
extern int sys_connect(int fd, const struct sockaddr *addr, int addrlen);
extern int sys_send(int fd, const void *缓冲, int len, int 旗标);
extern int sys_recv(int fd, void *缓冲, int len, int 旗标);
extern int sys_close_socket(int fd);

// 校验和计算
extern uint16_t ip_checksum(void *data, int len);
extern uint16_t tcp_udp_checksum(struct iphdr *ip_hdr, void *data, int len);

// ==================== 字符设备接口 ====================

struct cdev;
struct file_operations;

extern int register_chrdev(unsigned int major, const char *name,
                           const struct file_operations *fops);
extern void unregister_chrdev(unsigned int major, const char *name);
extern void cdev_init(struct cdev *cdev, const struct file_operations *fops);
extern int cdev_add(struct cdev *p, dev_t dev, unsigned int count);
extern void cdev_del(struct cdev *p);

// ==================== 块设备接口 ====================

struct gendisk;
struct block_device;
struct request_queue;

extern struct gendisk *alloc_disk(int minors);
extern void del_gendisk(struct gendisk *gp);
extern void add_disk(struct gendisk *disk);
extern void set_device_ro(struct block_device *bdev, int flag);
extern void blk_queue_logical_block_size(struct request_queue *q, unsigned short size);
extern void blk_queue_max_hw_sectors(struct request_queue *q, unsigned int max_hw_sectors);

// ==================== 网络设备接口 ====================

struct net_device;
struct sk_buff;
struct net_device_ops;
struct net_device_stats;

extern struct net_device *alloc_netdev(int sizeof_priv, const char *name,
                                       unsigned char name_assign_type,
                                       void (*setup)(struct net_device *));
extern void free_netdev(struct net_device *dev);
extern void register_netdev(struct net_device *dev);
extern void unregister_netdev(struct net_device *dev);
extern void netif_start_queue(struct net_device *dev);
extern void netif_stop_queue(struct net_device *dev);
extern void netif_wake_queue(struct net_device *dev);
extern void netif_receive_skb(struct sk_buff *skb);
extern int netif_rx(struct sk_buff *skb);

// sk_buff操作
extern struct sk_buff *alloc_skb(unsigned int size, gfp_t priority);
extern void kfree_skb(struct sk_buff *skb);
extern void skb_reserve(struct sk_buff *skb, int len);
/* 以下三个函数越界时会返回 NULL（不再是无条件可写指针），调用方必须先判空。 */
extern unsigned char *skb_put(struct sk_buff *skb, unsigned int len);
extern unsigned char *skb_push(struct sk_buff *skb, unsigned int len);
extern unsigned char *skb_pull(struct sk_buff *skb, unsigned int len);

// ==================== 硬件驱动接口 ====================

// 键盘鼠标驱动
extern int keyboard_mouse_init(void);
extern void keyboard_set_callback(void (*callback)(uint8_t scancode, char ascii, bool pressed));
extern void keyboard_process_scancode(uint8_t scancode);   /* USB键盘复用PS/2扫描码路径 */
extern void mouse_set_callback(void (*callback)(int16_t dx, int16_t dy, uint8_t buttons));
extern void mouse_set_wheel_callback(void (*callback)(int8_t dz));
extern void mouse_update_state(int16_t dx, int16_t dy, uint8_t buttons);   /* USB鼠标填充鼠标状态; dx/dy 为 9 位 PS/2 位移 */
extern void ps2_input_poll(void);
extern void mouse_get_position(int16_t *x, int16_t *y);
extern uint8_t mouse_get_buttons(void);
extern bool keyboard_is_shift_pressed(void);
extern bool keyboard_is_ctrl_pressed(void);
extern bool keyboard_is_alt_pressed(void);
extern void keyboard_handle_interrupt(void);
extern void mouse_handle_interrupt(void);
extern void ps2_input_poll(void);
extern bool boot_cmdline_has(const char *opt);
extern bool cmdline_has(const char *cmd, const char *key);
extern char g_boot_cmdline[512];

// USB控制器驱动

// 显卡驱动
extern int gpu_init(void);
extern bool gpu_set_mode(uint32_t width, uint32_t height, uint32_t bpp);
extern bool gpu_set_pixel(uint32_t x, uint32_t y, uint32_t color);
extern bool gpu_fill_rect(uint32_t x, uint32_t y, uint32_t w, uint32_t h, uint32_t color);
extern void gpu_clear(uint32_t color);
extern bool gpu_is_initialized(void);

// ==================== 调试宏 ====================

#define KERN_INFO   "[INFO] "
#define KERN_WARN   "[WARN] "
#define KERN_ERR    "[ERROR] "

/* T1: printk 改为函数式, 运行时根据 g_printk_silent 决定是否加 [INFO] 前缀。
   终端模块运行后 g_printk_silent=1 → 所有 printk 直接输出纯文本, 终端界面干净。
   启动阶段 g_printk_silent=0 → 保留 [INFO]/[WARN]/[ERROR] 前缀, 日志可读。 */
extern int g_printk_silent;
extern int printk_impl(const char *fmt, ...);
#define printk(...)  printk_impl(__VA_ARGS__)

// ==================== 断言 ====================

#define BUG_ON(cond)    do { if (cond) { panic("BUG at %s:%d", __FILE__, __LINE__); } } while(0)
#define WARN_ON(cond)   do { if (cond) { printk(KERN_WARN "Warning at %s:%d\n", __FILE__, __LINE__); } } while(0)

extern void panic(const char *fmt, ...);

// ==================== 容器宏 ====================

#define container_of(ptr, type, member) \
    ((type *)((char *)(ptr) - offsetof(type, member)))

#define ARRAY_SIZE(arr)     (sizeof(arr) / sizeof((arr)[0]))

#define ALIGN(x, a)         (((x) + (a) - 1) & ~((a) - 1))
#define ALIGN_DOWN(x, a)    ((x) & ~((a) - 1))

// ==================== 位操作 ====================

#define BIT(x)              (1UL << (x))
#define GENMASK(h, l)       (((~0UL) - (1UL << (l)) + 1) & (~0UL >> (BITS_PER_LONG - 1 - (h))))

#define set_bit(nr, addr)   atomic_fetch_or_explicit((atomic_ulong*)(addr), BIT(nr), memory_order_relaxed)
#define clear_bit(nr, addr) atomic_fetch_and_explicit((atomic_ulong*)(addr), ~BIT(nr), memory_order_relaxed)
#define test_bit(nr, addr)  ((atomic_load_explicit((atomic_ulong*)(addr), memory_order_relaxed) >> (nr)) & 1)

// ==================== 链表操作 ====================

struct list_head {
    struct list_head *next, *prev;
};

#define LIST_HEAD_INIT(name) { &(name), &(name) }
#define LIST_HEAD(name) struct list_head name = LIST_HEAD_INIT(name)

static inline void INIT_LIST_HEAD(struct list_head *list) {
    list->next = list;
    list->prev = list;
}

static inline void list_add(struct list_head *new, struct list_head *head) {
    head->next->prev = new;
    new->next = head->next;
    new->prev = head;
    head->next = new;
}

static inline void list_add_tail(struct list_head *new, struct list_head *head) {
    head->prev->next = new;
    new->next = head;
    new->prev = head->prev;
    head->prev = new;
}

static inline void list_del(struct list_head *entry) {
    entry->next->prev = entry->prev;
    entry->prev->next = entry->next;
    entry->next = NULL;
    entry->prev = NULL;
}

static inline int list_empty(const struct list_head *head) {
    return head->next == head;
}

#define list_entry(ptr, type, member) container_of(ptr, type, member)
#define list_first_entry(ptr, type, member) list_entry((ptr)->next, type, member)
#define list_for_each(pos, head) for (pos = (head)->next; pos != (head); pos = pos->next)
#define list_for_each_entry(pos, head, member) \
    for (pos = list_entry((head)->next, typeof(*pos), member); \
         &pos->member != (head); \
         pos = list_entry(pos->member.next, typeof(*pos), member))

// ==================== 裸机errno常量与标志 ====================
#ifndef EINVAL
#define EINVAL          22
#endif
#ifndef ENOMEM
#define ENOMEM          12
#endif
#ifndef EBUSY
#define EBUSY           16
#endif
#ifndef ETIMEDOUT
#define ETIMEDOUT       110
#endif
#ifndef EAGAIN
#define EAGAIN          11
#endif
#ifndef EADDRINUSE
#define EADDRINUSE      98
#endif
#ifndef EAFNOSUPPORT
#define EAFNOSUPPORT    97
#endif
#ifndef ESOCKTNOSUPPORT
#define ESOCKTNOSUPPORT 94
#endif
#ifndef ENFILE
#define ENFILE          23
#endif
#ifndef EBADF
#define EBADF           9
#endif
#ifndef EOPNOTSUPP
#define EOPNOTSUPP      95
#endif
#ifndef EINPROGRESS
#define EINPROGRESS     115
#endif
#ifndef ENOTCONN
#define ENOTCONN        107
#endif
#ifndef EIO
#define EIO             5
#endif
#ifndef MSG_DONTWAIT
#define MSG_DONTWAIT    0x40
#endif
#ifndef IRQ_HANDLED
#define IRQ_HANDLED     (1 << 0)
#endif

// ==================== 压缩 / 图像解码 ====================

/* 裸 DEFLATE 解压（无 gzip/zlib 头），供 PNG IDAT 复用。返回 0 成功。 */
extern int inflate_raw(const uint8_t *in, size_t in_len, uint8_t *out, size_t out_cap, size_t *out_len);

/* 图像解码：根据魔数自动识别 PNG / BMP，返回 Bitmap*（像素 0xAARRGGBB），
 * 失败返回 NULL。调用方负责用 kfree 释放 bmp->data 与 bmp 本身。 */
extern struct Bitmap *img_decode(const uint8_t *缓冲, size_t len);


/* ============================================================================
 * 【本头文件只声明真实存在的接口】
 * 一个符号要出现在这里，必须同时具备：内核中有定义、至少有一个调用方。
 * 只声明不定义是有害的 —— 读者会以为接口存在，按它调用却链接失败；
 * 若链接参数里带了 --unresolved-symbols=ignore-all，还会静默退化成
 * 0 地址调用，故障点被推迟到运行时才暴露。
 * 将来要提供新能力，请连同实现一起加入，不要只留声明。
 * ==========================================================================*/

#endif /* _AURA_KERNEL_H */
