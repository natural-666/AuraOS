/* IPC与进程管理 · 汇集进程管理、事件层、进程间通信、信号层。
 * 调度边界：Aura调度引擎 是纯粹调度器，只提供 sched_task_* 原语，不掺进程语义；
 *   pid/ppid/会话/进程组/fork-wait-kill、信号，以及 eventfd/pipe/socketpair/
 *   shm 等进程琐事全部归本文件，不塞回 Aura调度引擎。
 */
/* 注释规则：二字词语，四字成语，五字短语，极简明了，只述所为，不作解释。 */

#include "Aura内核唯一总契约头.h"

/* 模块总线注册（定义在文件末尾） */
int 进程模块注册总线(void);
#include <stdbool.h>
#include <stdint.h>
#include <string.h>
#include "用户态访问.h"

/* ===== IPC/进程全局表锁（P0-27） =====
   各表原为"扫描空槽→写入"裸操作，多核可同时拿到同一槽。改用 自检与安全权限 的关中断
   自旋锁；临界区只做内存/短拷贝，绝不在持锁时 sched_run 或触碰用户指针。 */
static aura_spinlock_t g_proc_lock;   /* 父子关系表 + PID 计数 */
static aura_spinlock_t g_ev_lock;     /* eventfd/timerfd 表 + 引用计数 */
static aura_spinlock_t g_ep_lock;     /* epoll 实例表 */
static aura_spinlock_t g_ipc_lock;    /* pipe/socketpair/socket/shm 表 */
static aura_spinlock_t g_dup_lock;    /* dup 重定向表 */
static aura_spinlock_t g_sig_lock;    /* 每任务信号状态表 */
static aura_spinlock_t g_kill_lock;   /* 待终止登记表 */

/* ===== IPC 等待队列（P1-48） =====
   阻塞等待改为"登记 (tid,obj) → 睡 1 tick"，状态变化方在锁外唤醒；
   表满时退化为单 tick 轮询，语义不变（唤醒只是降低延迟）。 */
#define IPC_WAIT_SLOTS 32
struct ipc_wait { bool used; uint32_t tid; const void *obj; };
static struct ipc_wait g_ipc_wait[IPC_WAIT_SLOTS];
static aura_spinlock_t g_wait_lock;
/* poll/select/epoll 的哨兵：任何 IPC 状态变化都唤醒它们重新扫描。 */
static const char g_poll_token;

/* 登记本任务等待 obj；同任务重复登记视为更新（一次 syscall 只等一个对象）。 */
static void ipc_wait_begin(const void *obj) {
    uint32_t t = sched_current_tid();
    if (!t) return;
    unsigned long f = aura_spin_lock_irqsave(&g_wait_lock);
    int slot = -1;
    for (int i = 0; i < IPC_WAIT_SLOTS; i++) {
        if (g_ipc_wait[i].used && g_ipc_wait[i].tid == t) { slot = i; break; }
        if (slot < 0 && !g_ipc_wait[i].used) slot = i;
    }
    if (slot >= 0) {
        g_ipc_wait[slot].used = true;
        g_ipc_wait[slot].tid = t;
        g_ipc_wait[slot].obj = obj;
    }
    aura_spin_unlock_irqrestore(&g_wait_lock, f);
}

static void ipc_wait_end(const void *obj) {
    uint32_t t = sched_current_tid();
    if (!t) return;
    unsigned long f = aura_spin_lock_irqsave(&g_wait_lock);
    for (int i = 0; i < IPC_WAIT_SLOTS; i++)
        if (g_ipc_wait[i].used && g_ipc_wait[i].tid == t &&
            (obj == NULL || g_ipc_wait[i].obj == obj))
            g_ipc_wait[i].used = false;
    aura_spin_unlock_irqrestore(&g_wait_lock, f);
}

/* 锁外调用：唤醒等待该对象者与所有 poll 类等待者。 */
static void ipc_wake_obj(const void *obj) {
    uint32_t tids[IPC_WAIT_SLOTS];
    int n = 0;
    unsigned long f = aura_spin_lock_irqsave(&g_wait_lock);
    for (int i = 0; i < IPC_WAIT_SLOTS; i++) {
        if (!g_ipc_wait[i].used) continue;
        if (obj && g_ipc_wait[i].obj != obj && g_ipc_wait[i].obj != &g_poll_token) continue;
        if (!obj && g_ipc_wait[i].obj != &g_poll_token) continue;
        tids[n++] = g_ipc_wait[i].tid;
        g_ipc_wait[i].used = false;
    }
    aura_spin_unlock_irqrestore(&g_wait_lock, f);
    for (int i = 0; i < n; i++) sched_wake(tids[i]);
}

/* 等待期间有可投递信号/待终止：按 EINTR 语义退出等待。 */
extern int pm_peek_self_kill(void);                  /* §1 定义 */
extern int sg_pending_interrupt(uint32_t tid);       /* §4 定义 */
static int ipc_wait_interrupted(void) {
    if (pm_peek_self_kill()) return 1;
    uint32_t t = sched_current_tid();
    return t ? sg_pending_interrupt(t) : 0;
}

/* ===== 集中错误码 / 信号宏（#ifndef 守卫，避免重复定义） ===== */
#ifndef ENOMEM
#define ENOMEM 12
#endif
#ifndef ENOSYS
#define ENOSYS 38
#endif
#ifndef SIGKILL
#define SIGKILL 9
#endif
#ifndef ESRCH
#define ESRCH 3
#endif
#ifndef EAGAIN
#define EAGAIN 11
#endif
#ifndef EFAULT
#define EFAULT 14
#endif
#ifndef EBADF
#define EBADF 9
#endif
#ifndef EINTR
#define EINTR 4
#endif
#ifndef EINVAL
#define EINVAL 22
#endif
#ifndef SIGTERM
#define SIGTERM 15
#endif

/* ================= §0 自检与安全权限 能力闸门（IPC/进程对象创建前统一判定） ================= */
/* Aura调度引擎 只提供任务原语；"谁能创建 IPC/进程"是 自检与安全权限 的策略，判定放在本层入口。
   返回 1=允许，0=拒绝（已审计）。无当前任务上下文（早期引导/内核态）按可信放行。 */
static int ipc_cap_gate(uint32_t cap) {
    TaskTCB *cur = sched_current_task();
    if (!cur) return 1;
    if (sec_cap_check(cur, cap) == 0) return 1;
    sec_cap_audit(sched_current_tid(), cap, sec_task_caps(cur));
    return 0;
}

/* ================= §1 进程与任务管理（原 进程管理.c） ================= */

/* ============================================================================
 * 进程管理 —— 进程信息、生命周期、会话/进程组、wait4、kill。
 * 约束：应用同步运行于调度任务内；无每进程页表，fork/clone 返回 ENOSYS。
 * ==========================================================================*/


/* ---- 调度器进程模型接口（定义在 Aura调度引擎.c） ---- */
extern uint32_t sched_current_tid(void);
extern uint32_t sched_task_count(void);
extern int      sched_task_exists(uint32_t tid);
extern uint32_t sched_task_ppid(uint32_t tid);
extern uint32_t sched_task_pgid(uint32_t tid);
extern uint32_t sched_task_sid(uint32_t tid);
extern int      sched_task_set_pgid_sid(uint32_t tid, uint32_t pgid, uint32_t sid);
extern int      sched_task_set_exit(uint32_t tid, uint32_t code, int sig);
extern int      sched_task_mark_waitable(uint32_t tid);
extern int      sched_task_set_parent(uint32_t tid, uint32_t ppid);
extern 调度结果 sched_add_task(uint32_t tid, int pri, void (*entry)(void*), void *arg);
extern void     sched_sleep_ms(uint32_t ms);
extern void     sched_run(void);
extern uint64_t 平台_取微秒(void);

/* Linux errno（负值形式） */
#define EPERM    1
#define ECHILD  10

/* wait4 选项（Linux 同值） */
#ifndef WNOHANG
#define WNOHANG 1
#endif

/* 父子关系表：定长登记 (parent,child) 供 wait4 正向查找；表满返回 EAGAIN。 */
#define PROC_SLOTS 64
struct proc_link {
    uint32_t parent;
    uint32_t child;
    bool     used;
    bool     exited;        /* 子进程已退出（等待回收） */
    uint32_t exit_code;
    int      exit_sig;
};
static struct proc_link g_links[PROC_SLOTS];

/* 下一个可用 tid；从 3000 起，避开内核任务号段。 */
static uint32_t g_next_pid = 3000;

/* 调用方须持 g_proc_lock。 */
static struct proc_link *link_alloc_locked(uint32_t parent, uint32_t child) {
    for (int i = 0; i < PROC_SLOTS; i++) {
        if (!g_links[i].used) {
            g_links[i].used = true;
            g_links[i].parent = parent;
            g_links[i].child = child;
            g_links[i].exited = false;
            g_links[i].exit_code = 0;
            g_links[i].exit_sig = 0;
            return &g_links[i];
        }
    }
    return NULL;
}
static void link_free(struct proc_link *l) {
    unsigned long f = aura_spin_lock_irqsave(&g_proc_lock);
    if (l) l->used = false;
    aura_spin_unlock_irqrestore(&g_proc_lock, f);
}
/* 子进程退出登记：查找与写入必须在同一临界区。 */
static void link_mark_exited(uint32_t child, uint32_t code, int sig) {
    unsigned long f = aura_spin_lock_irqsave(&g_proc_lock);
    for (int i = 0; i < PROC_SLOTS; i++) {
        if (g_links[i].used && g_links[i].child == child) {
            g_links[i].exited = true;
            g_links[i].exit_code = code;
            g_links[i].exit_sig = sig;
            break;
        }
    }
    aura_spin_unlock_irqrestore(&g_proc_lock, f);
}

/* 供分发器转发的实现函数。 */

/* ---- ① 进程信息 ---- */
/* getpid 返回线程组号（进程号），gettid 返回线程号。
   无线程时两者相等；一旦有了线程，"pid" 必须仍然是组号，否则
   pthread 的 getpid()/kill(getpid()) 会打到某个线程而不是整个进程。 */
long pm_getpid(void)  { uint32_t t = sched_current_tgid(); return t ? (long)t : 1; }
long pm_gettid(void)  { uint32_t t = sched_current_tid();  return t ? (long)t : 1; }
long pm_getppid(void) {
    uint32_t t = sched_current_tid();
    if (!t) return 0;
    uint32_t p = sched_task_ppid(t);
    return (long)p;
}

/* ---- ② 调度让出 / 真睡眠 ---- */
long pm_sched_yield(void) { sched_run(); return 0; }

long pm_nanosleep(const void *req, void *rem) {
    (void)rem;
    /* 真睡眠让出 CPU；校验换算统一走 aura_timespec_to_us。 */
    extern long aura_timespec_to_us(const void *ts, uint64_t *out_us);
    uint64_t us = 0;
    long r = aura_timespec_to_us(req, &us);
    if (r != 0) return r;
    uint64_t ms = us / 1000ULL;
    if (ms == 0 && us > 0) ms = 1;          /* 亚毫秒至少睡 1ms，避免空转 */
    if (ms) sched_sleep_ms((uint32_t)ms);
    return 0;
}

/* ---- ③ 会话与进程组 ---- */
long pm_setsid(void) {
    uint32_t t = sched_current_tid();
    if (!t) return -ESRCH;
    int r = sched_task_set_pgid_sid(t, t, t);
    return r == 0 ? (long)t : (long)r;
}
long pm_getpgid(long pid) {
    uint32_t t = (pid == 0) ? sched_current_tid() : (uint32_t)pid;
    if (!t) return -ESRCH;
    if (!sched_task_exists(t)) return -ESRCH;
    uint32_t g = sched_task_pgid(t);
    return g ? (long)g : (long)t;      /* 未设置过则进程组 = 自身 */
}
long pm_setpgid(long pid, long pgid) {
    uint32_t t = (pid == 0) ? sched_current_tid() : (uint32_t)pid;
    if (!t) return -ESRCH;
    if (!sched_task_exists(t)) return -ESRCH;
    uint32_t g = pgid ? (uint32_t)pgid : t;
    int r = sched_task_set_pgid_sid(t, g, sched_task_sid(t));
    return r == 0 ? 0 : (long)r;
}

/* ---- ④ 信号（协作式）：0 号查存在，SIGKILL/TERM 登记待终止，其余不投递。 ---- */
#define MAX_PENDING_SIG 32
static volatile uint32_t g_pending_kill[MAX_PENDING_SIG];   /* 按 tid 登记待终止 */
/* 在册待终止请求计数；供 syscall 入口 O(1) 提前返回。 */
static int g_pending_kill_n;

/* 以下两个槽查找均要求调用方持 g_kill_lock。 */
static int kill_slot(uint32_t tid) {
    for (int i = 0; i < MAX_PENDING_SIG; i++)
        if (g_pending_kill[i] == tid) return i;
    return -1;
}
static int kill_slot_free(void) {
    for (int i = 0; i < MAX_PENDING_SIG; i++)
        if (g_pending_kill[i] == 0) return i;
    return -1;
}

long pm_kill(long pid, long sig) {
    if (pid <= 0) return -EINVAL;
    uint32_t t = (uint32_t)pid;
    if (!sched_task_exists(t)) return -ESRCH;
    if (sig == 0) return 0;                     /* 存在性检查 */
    /* 优先交给信号层登记 pending。 */
    {
        extern int sg_raise_pending(uint32_t tid, int sig);
        if (sg_raise_pending(t, (int)sig) == 0) {
            sched_wake(t);                       /* 打断目标阻塞的系统调用，尽快处理信号 */
            return 0;
        }
        /* 信号层槽满时退回协作式终止登记。 */
    }
    if (sig == SIGKILL || sig == SIGTERM) {
        unsigned long f = aura_spin_lock_irqsave(&g_kill_lock);
        int s = kill_slot(t);
        if (s >= 0) {                       /* 已有登记：原样保留，不重复计数 */
            g_pending_kill[s] = t;
            aura_spin_unlock_irqrestore(&g_kill_lock, f);
            sched_wake(t);
            return 0;
        }
        s = kill_slot_free();
        if (s < 0) {                        /* 登记表满：如实报告 */
            aura_spin_unlock_irqrestore(&g_kill_lock, f);
            return -EAGAIN;
        }
        g_pending_kill[s] = t;
        g_pending_kill_n++;
        aura_spin_unlock_irqrestore(&g_kill_lock, f);
        sched_wake(t);
        return 0;
    }
    /* 信号层拒绝 + 本层无终止语义：如实报错，不能谎报"已投递"。 */
    return -EINVAL;
}

/* 检查并消费本任务 pending kill；返回 1 表示应退出。
   只可由真正执行退出的一方调用，否则请求被吃掉。 */
int pm_check_self_kill(void) {
    if (!g_pending_kill_n) return 0;      /* 快速路径：本表通常为空 */
    uint32_t t = sched_current_tid();
    if (!t) return 0;
    unsigned long f = aura_spin_lock_irqsave(&g_kill_lock);
    int s = kill_slot(t);
    if (s >= 0) {
        g_pending_kill[s] = 0;
        g_pending_kill_n--;
    }
    aura_spin_unlock_irqrestore(&g_kill_lock, f);
    return s >= 0 ? 1 : 0;
}

/* 非破坏探测：返回 1 表示有待终止请求，不清登记。 */
int pm_peek_self_kill(void) {
    if (!g_pending_kill_n) return 0;      /* 快速路径：本表通常为空 */
    uint32_t t = sched_current_tid();
    if (!t) return 0;
    unsigned long f = aura_spin_lock_irqsave(&g_kill_lock);
    int r = kill_slot(t) >= 0 ? 1 : 0;
    aura_spin_unlock_irqrestore(&g_kill_lock, f);
    return r;
}

/* ---- ⑤ clone / fork ---- */

/* 子进程入口：加载并运行目标程序。 */
extern int run_user_app(const char *path, int argc, char **argv);
/* kmalloc/kfree 由 Aura内核唯一总契约头.h 提供，勿重复声明。 */

struct pm_spawn_arg {
    char  *path;
    int    argc;
    char **argv;
    uint32_t tid;
};

static void pm_spawn_entry(void *argp) {
    struct pm_spawn_arg *a = (struct pm_spawn_arg *)argp;
    int rc = run_user_app(a->path, a->argc, a->argv);
    /* 子进程结束：按 Linux 语义记录低 8 位返回码（负值失败记 1），供父进程 wait4 取。 */
    uint32_t code = (rc < 0) ? 1u : (uint32_t)(rc & 0xff);
    sched_task_set_exit(a->tid, code, 0);
    sched_task_mark_waitable(a->tid);
    link_mark_exited(a->tid, code, 0);
    /* argv 深拷贝由本函数拥有，这里释放 */
    if (a->argv) {
        for (int i = 0; i < a->argc; i++) if (a->argv[i]) kfree(a->argv[i]);
        kfree(a->argv);
    }
    if (a->path) kfree(a->path);
    kfree(a);
}

/* argc 上限：argv 指针数组要先整段取进内核，不能由用户随便给个天文数字。 */
#define PM_ARG_MAX 256

/* 创建子进程运行指定程序；path/argv 深拷贝。 */
static long pm_spawn(const char *path, int argc, char **argv, int pri) {
    if (!ipc_cap_gate(AURA_CAP_TASK)) return -EPERM;
    if (!path) return -EINVAL;
    if (argc > PM_ARG_MAX) return -EINVAL;

    /* path/argv 都是应用指针：既没地址校验也没长度上限。无上限 strlen 会
       扫穿用户地址空间（未映射页即内核 #PF），还会把任意长串塞进内核堆。
       统一走 strncpy_from_user 限长拷贝，超长/不可读一律 EFAULT。 */
    char *ubuf = (char *)kmalloc(UACCESS_MAX_STR, GFP_KERNEL);
    if (!ubuf) return -ENOMEM;
    if (strncpy_from_user(ubuf, path, UACCESS_MAX_STR) != 0) {
        kfree(ubuf);
        return -EFAULT;
    }
    size_t plen = strlen(ubuf) + 1;

    struct pm_spawn_arg *a = (struct pm_spawn_arg *)kmalloc(sizeof(*a), GFP_KERNEL);
    if (!a) { kfree(ubuf); return -ENOMEM; }
    memset(a, 0, sizeof(*a));

    a->path = (char *)kmalloc(plen, GFP_KERNEL);
    if (!a->path) { kfree(ubuf); kfree(a); return -ENOMEM; }
    memcpy(a->path, ubuf, plen);

    a->argc = (argc > 0) ? argc : 0;
    if (a->argc) {
        /* argv 指针数组本身也是应用内存：先整段拷到内核，逐项再取串。 */
        a->argv = (char **)kmalloc(sizeof(char *) * (size_t)a->argc, GFP_KERNEL);
        if (!a->argv) { kfree(a->path); kfree(ubuf); kfree(a); return -ENOMEM; }
        memset(a->argv, 0, sizeof(char *) * (size_t)a->argc);
        if (argv && copy_from_user(a->argv, argv, sizeof(char *) * (size_t)a->argc) != 0) {
            kfree(a->argv); kfree(a->path); kfree(ubuf); kfree(a);
            return -EFAULT;
        }
        for (int i = 0; i < a->argc; i++) {
            const char *us = a->argv[i];      /* 先取出用户串指针，槽位立刻清零 */
            a->argv[i] = NULL;
            ubuf[0] = '\0';                   /* NULL 参数按空串处理，与旧行为一致 */
            if (us && strncpy_from_user(ubuf, us, UACCESS_MAX_STR) != 0) {
                /* 任一参数不可读：整体回滚；未处理的槽已是 NULL，清理是安全的。 */
                for (int j = 0; j < i; j++) kfree(a->argv[j]);
                kfree(a->argv); kfree(a->path); kfree(ubuf); kfree(a);
                return -EFAULT;
            }
            size_t l = strlen(ubuf) + 1;
            a->argv[i] = (char *)kmalloc(l, GFP_KERNEL);
            if (a->argv[i]) memcpy(a->argv[i], ubuf, l);
        }
    }
    kfree(ubuf);

    uint32_t parent = sched_current_tid();
    /* pid 分配与 link 登记同一临界区，避免两核拿到同一 pid/槽。 */
    unsigned long lf = aura_spin_lock_irqsave(&g_proc_lock);
    uint32_t pid = g_next_pid++;
    a->tid = pid;
    struct proc_link *l = link_alloc_locked(parent, pid);
    aura_spin_unlock_irqrestore(&g_proc_lock, lf);
    if (!l) { /* 表满：如实失败，并把已分配的内存还回去 */
        if (a->argv) { for (int i = 0; i < a->argc; i++) if (a->argv[i]) kfree(a->argv[i]); kfree(a->argv); }
        kfree(a->path); kfree(a); return -EAGAIN;
    }

    调度结果 r = sched_add_task(pid, pri, pm_spawn_entry, a);
    if (r != 0) {
        link_free(l);
        if (a->argv) { for (int i = 0; i < a->argc; i++) if (a->argv[i]) kfree(a->argv[i]); kfree(a->argv); }
        kfree(a->path); kfree(a); return -(long)ENOMEM;
    }
    /* 建立父子关系（TCB 侧），使 getppid / 进程树可查 */
    sched_task_set_parent(pid, parent);
    return (long)pid;
}

long pm_clone(long flags, long stack, long ptid, long ctid, long tls) {
    if (!ipc_cap_gate(AURA_CAP_TASK)) return -EPERM;
    (void)flags; (void)stack; (void)ctid; (void)tls;
    /* 无每进程页表与用户栈映射，clone 如实返回 ENOSYS。 */
    (void)ptid;
    return -ENOSYS;
}

long pm_fork(void) {
    /* 无地址空间复制能力，fork 如实返回 ENOSYS；用 pm_spawn 替代。 */
    return -ENOSYS;
}

/* ---- ⑥ wait4 ---- */
/* 返回退出的子进程 pid 并写 status；轮询让出，30s 超时，支持 WNOHANG。
   status 是用户指针：先过区间校验，非法则不动任何子进程直接 EFAULT。 */
extern bool sec_user_ptr_ok(const void *addr, size_t len);
/* 按 tid 释放旁表状态，定义见 §4（信号表）与 §6（进程元数据表）。 */
static void sig_task_release(uint32_t tid);
static void pmeta_release(uint32_t tid);

long pm_wait4(long pid, void *status, long options, void *rusage) {
    (void)rusage;
    uint32_t me = sched_current_tid();
    if (!me) return -ECHILD;
    if (status && !sec_user_ptr_ok(status, sizeof(int))) return -EFAULT;
    /* pid < -1 表示按进程组等待，本层未实现：如实报错，不误收其它子进程。 */
    if (pid < -1) return -ENOSYS;
    bool nohang = (options & WNOHANG) != 0;

    uint64_t deadline = 平台_取微秒() + 30ULL * 1000000ULL;  /* 最多等 30s */
    for (;;) {
        unsigned long f = aura_spin_lock_irqsave(&g_proc_lock);
        int hit = -1;
        /* 找一个"属于我的、已退出的、匹配 pid 条件"的子进程 */
        for (int i = 0; i < PROC_SLOTS; i++) {
            if (!g_links[i].used || g_links[i].parent != me) continue;
            if (pid > 0 && (uint32_t)pid != g_links[i].child) continue;
            if (!g_links[i].exited) continue;
            hit = i;
            break;
        }
        if (hit >= 0) {
            uint32_t child = g_links[hit].child;
            uint32_t code = g_links[hit].exit_code;
            int      sig  = g_links[hit].exit_sig;
            g_links[hit].used = false;    /* 回收：这一步之后 wait 不再返回该子进程 */
            aura_spin_unlock_irqrestore(&g_proc_lock, f);
            /* 子进程已回收，按 tid 清掉它在信号表/元数据表里的槽。
               这两张定长表原先只有分配没有回收，槽满后 sigaction 与
               set_exit 会永久假失败（pid 从 3000 递增，早晚跑满）。 */
            sig_task_release(child);
            pmeta_release(child);
            /* Linux status 编码：正常退出 (code&0xff)<<8；信号 sig&0x7f。 */
            if (status) {
                int *st = (int *)status;
                *st = sig ? (sig & 0x7f) : (int)((code & 0xffu) << 8);
            }
            return (long)child;
        }
        /* 没有已退出的子进程：看还有没有"活着的子进程" */
        bool any_alive = false;
        for (int i = 0; i < PROC_SLOTS; i++) {
            if (g_links[i].used && g_links[i].parent == me && !g_links[i].exited) {
                any_alive = true; break;
            }
        }
        aura_spin_unlock_irqrestore(&g_proc_lock, f);
        if (!any_alive) {
            /* 既无已退出、也无活着的子进程 —— 按 Linux 语义返回 ECHILD */
            return -ECHILD;
        }
        if (nohang) return 0;            /* WNOHANG：有活子进程但无可回收者，立即返回 */
        if (平台_取微秒() > deadline) return -EINTR;   /* 超时：如实报告 */
        sched_run();      /* 让出 CPU 等等子进程推进 */
    }
}


/* ================= §2 事件层（原 事件层.c） ================= */

/* ============================================================================
 * §2 事件层 —— poll/ppoll/select/epoll/eventfd/timerfd。
 * 等待采用协作式让出；eventfd/timerfd 句柄从 0x100000 起，与 VFS fd 分离。
 * ==========================================================================*/


extern uint32_t sched_current_tid(void);
extern void     sched_run(void);
extern void     sched_sleep_ms(uint32_t ms);
extern uint64_t 平台_取微秒(void);

/* ---- poll 事件位（与 Linux 同值） ---- */
#define POLLIN     0x0001
#define POLLPRI    0x0002
#define POLLOUT    0x0004
#define POLLERR    0x0008
#define POLLHUP    0x0010
#define POLLNVAL   0x0020

/* Linux EPOLL 操作 */
#define EPOLL_CTL_ADD 1
#define EPOLL_CTL_DEL 2
#define EPOLL_CTL_MOD 3

/* eventfd / timerfd 标志 */
#define EFD_SEMAPHORE 1
#define TFD_CLOEXEC   02000000
#define TFD_NONBLOCK  04000

/* 事件源表：定长 64 槽，句柄基址 0x100000；表满返回 ENOMEM。 */
#define EV_SLOTS   64
#define EV_FD_BASE 0x100000

enum ev_kind { EV_NONE = 0, EV_EVENTFD, EV_TIMERFD };

struct ev_obj {
    bool     used;
    int      kind;
    uint32_t owner;         /* 创建它的 tid（用于统计/诊断） */
    /* --- eventfd --- */
    uint64_t counter;
    int      semaphore;     /* EFD_SEMAPHORE */
    /* --- timerfd --- */
    uint64_t expire_us;     /* 下次到期的绝对时间(us)；0 = 未装载 */
    uint64_t interval_us;   /* 周期；0 = 单次 */
    uint64_t expirations;   /* 累计到期次数（read 取走） */
};

static struct ev_obj g_ev[EV_SLOTS];


/* 调用方须持 g_ev_lock。 */
static int ev_slot_of_locked(int fd) {
    int idx = fd - EV_FD_BASE;
    if (idx < 0 || idx >= EV_SLOTS) return -1;
    return g_ev[idx].used ? idx : -1;
}
static int ev_slot_of(int fd) {
    unsigned long f = aura_spin_lock_irqsave(&g_ev_lock);
    int idx = ev_slot_of_locked(fd);
    aura_spin_unlock_irqrestore(&g_ev_lock, f);
    return idx;
}

/* 引用计数：每个 fd 副本一份（创建即 1）；计数归零才真正销毁槽。 */
static int ev_refs[EV_SLOTS];

/* 调用方须持 g_ev_lock。 */
static void ev_put_locked(int idx) {
    if (ev_refs[idx] > 1) { ev_refs[idx]--; return; }
    ev_refs[idx] = 0;
    g_ev[idx].used = false;
}

void ev_ref(int fd, int delta) {
    unsigned long f = aura_spin_lock_irqsave(&g_ev_lock);
    int idx = ev_slot_of_locked(fd);
    if (idx >= 0) {
        if (delta > 0) {
            ev_refs[idx] += delta;
        } else {
            for (int k = 0; k < -delta && g_ev[idx].used; k++) ev_put_locked(idx);
        }
    }
    aura_spin_unlock_irqrestore(&g_ev_lock, f);
}
/* 调用方须持 g_ev_lock。 */
static int ev_slot_alloc_locked(int kind) {
    for (int i = 0; i < EV_SLOTS; i++) {
        if (!g_ev[i].used) {
            memset(&g_ev[i], 0, sizeof(g_ev[i]));
            g_ev[i].used = true;
            g_ev[i].kind = kind;
            g_ev[i].owner = sched_current_tid();
            ev_refs[i] = 1;                 /* 创建者的 fd 引用 */
            return i;
        }
    }
    return -1;
}

/* 刷新 timerfd 的到期计数（每次查询前调用）。调用方须持 g_ev_lock。 */
static void ev_tick_locked(void) {
    uint64_t now = 平台_取微秒();
    for (int i = 0; i < EV_SLOTS; i++) {
        struct ev_obj *o = &g_ev[i];
        if (!o->used || o->kind != EV_TIMERFD) continue;
        if (o->expire_us == 0) continue;
        /* 【稳定性】原循环没有迭代上限: 周期 timerfd 用极小间隔(1us)装载后长期
           不 read, 每次 tick 都要补数十万~数千万次, 全程持 g_ev_lock 且关中断 ——
           整机停摆、时钟停走。这里给补拍次数封顶, 超出后直接对齐到未来。 */
        uint32_t catch = 0;
        while (o->expire_us && now >= o->expire_us) {
            if (++catch > 1000u) {
                o->expire_us = now + (o->interval_us ? o->interval_us : 1000ULL);
                break;
            }
            o->expirations++;
            if (o->interval_us) o->expire_us += o->interval_us;
            else o->expire_us = 0;
        }
    }
}
static void ev_tick(void) {
    unsigned long f = aura_spin_lock_irqsave(&g_ev_lock);
    ev_tick_locked();
    aura_spin_unlock_irqrestore(&g_ev_lock, f);
}

/* 该事件源当前是否就绪（可读）。调用方须持 g_ev_lock。 */
static bool ev_ready_locked(int idx) {
    struct ev_obj *o = &g_ev[idx];
    if (!o->used) return false;
    if (o->kind == EV_EVENTFD) return o->counter > 0;
    if (o->kind == EV_TIMERFD) return o->expirations > 0;
    return false;
}

/* ---- eventfd ---- */
long ev_eventfd(unsigned int initval, int flags) {
    if (!ipc_cap_gate(AURA_CAP_IPC)) return -EPERM;
    (void)flags;
    unsigned long f = aura_spin_lock_irqsave(&g_ev_lock);
    int idx = ev_slot_alloc_locked(EV_EVENTFD);
    if (idx >= 0) {
        g_ev[idx].counter = initval;
        g_ev[idx].semaphore = (flags & EFD_SEMAPHORE) ? 1 : 0;
    }
    aura_spin_unlock_irqrestore(&g_ev_lock, f);
    return (idx < 0) ? -ENOMEM : (long)(EV_FD_BASE + idx);
}

/* ---- timerfd：仅创建对象，arming 由 timerfd_settime 完成 ---- */
long ev_timerfd_create(int clockid, int flags) {
    if (!ipc_cap_gate(AURA_CAP_IPC)) return -EPERM;
    (void)clockid; (void)flags;      /* 只用单调钟；CLOEXEC/NONBLOCK 语义尚未接 */
    unsigned long f = aura_spin_lock_irqsave(&g_ev_lock);
    int idx = ev_slot_alloc_locked(EV_TIMERFD);
    if (idx >= 0) {
        g_ev[idx].expire_us = 0;
        g_ev[idx].interval_us = 0;
        g_ev[idx].expirations = 0;
    }
    aura_spin_unlock_irqrestore(&g_ev_lock, f);
    return (idx < 0) ? -ENOMEM : (long)(EV_FD_BASE + idx);
}

/* timerfd_settime：itimerspec{ it_interval, it_value }，各为 {sec,nsec}。 */
long ev_timerfd_settime(int fd, int flags, const void *newv, void *oldv) {
    (void)flags;
    if (!newv) return -EINVAL;
    const long *its = (const long *)newv;      /* [sec,nsec] interval, [sec,nsec] value */
    if (oldv) {
        long *oits = (long *)oldv;
        oits[0] = 0; oits[1] = 0; oits[2] = 0; oits[3] = 0;   /* 简化：不回报旧值 */
    }
    /* 统一走 aura_timespec_to_us 校验，负值/越界返回 EINVAL。 */
    extern long aura_timespec_to_us(const void *ts, uint64_t *out_us);
    uint64_t iv_us = 0, vl_us = 0;
    long r1 = aura_timespec_to_us(its, &iv_us);          /* it_interval */
    long r2 = aura_timespec_to_us(its + 2, &vl_us);      /* it_value    */
    if (r1 != 0) return r1;
    if (r2 != 0) return r2;

    unsigned long f = aura_spin_lock_irqsave(&g_ev_lock);
    int idx = ev_slot_of_locked(fd);
    if (idx < 0) {
        aura_spin_unlock_irqrestore(&g_ev_lock, f);
        return -EBADF;
    }
    struct ev_obj *o = &g_ev[idx];
    if (o->kind != EV_TIMERFD) {
        aura_spin_unlock_irqrestore(&g_ev_lock, f);
        return -EINVAL;
    }
    o->interval_us = iv_us;
    o->expirations = 0;
    o->expire_us = vl_us ? (平台_取微秒() + vl_us) : 0;
    aura_spin_unlock_irqrestore(&g_ev_lock, f);
    ipc_wake_obj(o);                     /* 新装载/改期：唤醒睡眠中的读者 */
    return 0;
}

long ev_timerfd_gettime(int fd, void *cur) {
    if (!cur) return -EINVAL;
    unsigned long f = aura_spin_lock_irqsave(&g_ev_lock);
    int idx = ev_slot_of_locked(fd);
    if (idx < 0) {
        aura_spin_unlock_irqrestore(&g_ev_lock, f);
        return -EBADF;
    }
    struct ev_obj *o = &g_ev[idx];
    if (o->kind != EV_TIMERFD) {
        aura_spin_unlock_irqrestore(&g_ev_lock, f);
        return -EINVAL;
    }
    uint64_t iv = o->interval_us;
    uint64_t left = 0;
    if (o->expire_us) {
        uint64_t now = 平台_取微秒();
        left = (o->expire_us > now) ? (o->expire_us - now) : 0;
    }
    aura_spin_unlock_irqrestore(&g_ev_lock, f);
    /* 锁外写用户内存。 */
    long *its = (long *)cur;
    its[0] = (long)(iv / 1000000ULL);
    its[1] = (long)((iv % 1000000ULL) * 1000ULL);
    its[2] = (long)(left / 1000000ULL);
    its[3] = (long)((left % 1000000ULL) * 1000ULL);
    return 0;
}

/* 事件对象的 read / write（分发器在 VFS 之前先问这里）。 */
int ev_is_evfd(int fd) { return fd >= EV_FD_BASE ? (ev_slot_of(fd) >= 0) : 0; }

long ev_read(int fd, void *buf, uint64_t count) {
    unsigned long f = aura_spin_lock_irqsave(&g_ev_lock);
    int idx = ev_slot_of_locked(fd);
    if (idx < 0) {
        aura_spin_unlock_irqrestore(&g_ev_lock, f);
        return -EBADF;
    }
    if (!buf) {
        aura_spin_unlock_irqrestore(&g_ev_lock, f);
        return -EFAULT;
    }
    if (count < 8) {
        aura_spin_unlock_irqrestore(&g_ev_lock, f);
        return -EINVAL;
    }
    if (g_ev[idx].kind == EV_EVENTFD) {
        /* 阻塞直到 counter > 0：登记等待→真睡眠，写者唤醒；唤醒后重验槽。
           有可投递信号时按 EINTR 退出。 */
        uint64_t deadline = 平台_取微秒() + 30ULL * 1000000ULL;
        struct ev_obj *obj = &g_ev[idx];
        while (g_ev[idx].counter == 0) {
            if (平台_取微秒() > deadline) {
                ipc_wait_end(obj);
                aura_spin_unlock_irqrestore(&g_ev_lock, f);
                return -EAGAIN;
            }
            ipc_wait_begin(obj);
            aura_spin_unlock_irqrestore(&g_ev_lock, f);
            if (ipc_wait_interrupted()) {
                ipc_wait_end(obj);
                return -EINTR;
            }
            sched_sleep(1);            /* 写者/close 会提前唤醒，最坏 1 tick 重验 */
            f = aura_spin_lock_irqsave(&g_ev_lock);
            if (!g_ev[idx].used || g_ev[idx].kind != EV_EVENTFD) {
                ipc_wait_end(obj);
                aura_spin_unlock_irqrestore(&g_ev_lock, f);
                return -EBADF;
            }
        }
        ipc_wait_end(obj);
        uint64_t v;
        if (g_ev[idx].semaphore) { v = 1; g_ev[idx].counter -= 1; }
        else                     { v = g_ev[idx].counter; g_ev[idx].counter = 0; }
        aura_spin_unlock_irqrestore(&g_ev_lock, f);
        *(uint64_t *)buf = v;
        return 8;
    }
    if (g_ev[idx].kind == EV_TIMERFD) {
        uint64_t deadline = 平台_取微秒() + 30ULL * 1000000ULL;
        struct ev_obj *obj = &g_ev[idx];
        ev_tick_locked();
        while (g_ev[idx].expirations == 0) {
            if (平台_取微秒() > deadline) {
                ipc_wait_end(obj);
                aura_spin_unlock_irqrestore(&g_ev_lock, f);
                return -EAGAIN;
            }
            uint64_t now = 平台_取微秒();
            uint32_t ms = 1;
            if (obj->expire_us > now) {
                uint64_t left = (obj->expire_us - now + 999) / 1000;
                ms = (left > 100) ? 100 : (uint32_t)left;   /* 上限 100ms，保证 EINTR 响应 */
                if (ms == 0) ms = 1;
            } else if (!obj->expire_us) {
                ms = 50;               /* 未装载：等 settime/close 唤醒，兜底 50ms */
            }
            ipc_wait_begin(obj);
            aura_spin_unlock_irqrestore(&g_ev_lock, f);
            if (ipc_wait_interrupted()) {
                ipc_wait_end(obj);
                return -EINTR;
            }
            sched_sleep_ms(ms);
            f = aura_spin_lock_irqsave(&g_ev_lock);
            if (!g_ev[idx].used || g_ev[idx].kind != EV_TIMERFD) {
                ipc_wait_end(obj);
                aura_spin_unlock_irqrestore(&g_ev_lock, f);
                return -EBADF;
            }
            ev_tick_locked();
        }
        ipc_wait_end(obj);
        uint64_t n = g_ev[idx].expirations;
        g_ev[idx].expirations = 0;
        aura_spin_unlock_irqrestore(&g_ev_lock, f);
        *(uint64_t *)buf = n;
        return 8;
    }
    aura_spin_unlock_irqrestore(&g_ev_lock, f);
    return -EINVAL;
}

long ev_write(int fd, const void *buf, uint64_t count) {
    /* 第一段只校验 fd 有效性（保证 EBADF 优先），随后锁外取用户数据。 */
    unsigned long f = aura_spin_lock_irqsave(&g_ev_lock);
    int idx = ev_slot_of_locked(fd);
    aura_spin_unlock_irqrestore(&g_ev_lock, f);
    if (idx < 0) return -EBADF;
    if (!buf) return -EFAULT;
    if (count < 8) return -EINVAL;
    uint64_t v = *(const uint64_t *)buf;
    if (v == 0xFFFFFFFFFFFFFFFFULL) return -EINVAL;   /* Linux：写 -1 非法 */

    f = aura_spin_lock_irqsave(&g_ev_lock);
    idx = ev_slot_of_locked(fd);
    if (idx < 0) {
        aura_spin_unlock_irqrestore(&g_ev_lock, f);
        return -EBADF;
    }
    struct ev_obj *o = &g_ev[idx];
    if (o->kind != EV_EVENTFD) {
        aura_spin_unlock_irqrestore(&g_ev_lock, f);
        return -EINVAL;
    }
    /* 溢出保护：如实返回 EAGAIN。 */
    if (o->counter > 0xFFFFFFFFFFFFFFFEULL - v) {
        aura_spin_unlock_irqrestore(&g_ev_lock, f);
        return -EAGAIN;
    }
    o->counter += v;
    aura_spin_unlock_irqrestore(&g_ev_lock, f);
    ipc_wake_obj(o);                     /* 唤醒阻塞的读者 */
    return 8;
}

long ev_close(int fd) {
    unsigned long f = aura_spin_lock_irqsave(&g_ev_lock);
    int idx = ev_slot_of_locked(fd);
    if (idx < 0) {
        aura_spin_unlock_irqrestore(&g_ev_lock, f);
        return -EBADF;
    }
    ev_put_locked(idx);                  /* 还有 dup 副本时仅减引用 */
    aura_spin_unlock_irqrestore(&g_ev_lock, f);
    ipc_wake_obj(&g_ev[idx]);            /* 阻塞者醒来重验到 EBADF */
    return 0;
}

/* ---- poll / ppoll / select ---- */

/* 返回单个 fd 的就绪事件位；VFS 普通文件/目录恒就绪。 */
static short fd_ready(int fd, short want) {
    short ev = 0;
    if (fd < 0) return POLLNVAL;
    /* 管道/socketpair 按端别给事件位：
       读端只 POLLIN（含 EOF），写端只 POLLOUT（读端全关报 POLLERR）。 */
    {
        extern int ipc_is_pipefd(int fd);
        extern int ipc_is_sockfd(int fd);
        extern int ipc_is_socketfd(int fd);
        extern int ipc_pipe_ready(int fd);
        extern int ipc_sock_ready(int fd);
        extern int ipc_socket_ready(int fd);
        extern int pipe_end_is_read(int fd);      /* 1=读端 0=写端 -1=非管道 */
        extern int pipe_write_err(int fd);        /* 写端且读端全关 -> 1 */

        if (ipc_is_pipefd(fd)) {
            int rd = pipe_end_is_read(fd);
            if (rd == 1) {                        /* 读端：只可能 POLLIN */
                if (ipc_pipe_ready(fd)) ev |= POLLIN;
            } else {                              /* 写端：只可能 POLLOUT/POLLERR */
                if (pipe_write_err(fd)) ev |= POLLERR;
                else if (ipc_pipe_ready(fd)) ev |= POLLOUT;
            }
            return ev ? ev : 0;
        }
        if (ipc_is_sockfd(fd)) {                  /* socketpair：双向，两边都可能 */
            if (ipc_sock_ready(fd)) ev |= POLLIN;
            ev |= POLLOUT;
            return ev;
        }
        if (ipc_is_socketfd(fd)) {
            if (ipc_socket_ready(fd)) ev |= POLLIN;   /* 监听方有连接可 accept 也算可读 */
            ev |= POLLOUT;
            return ev;
        }
    }
    {
        unsigned long f = aura_spin_lock_irqsave(&g_ev_lock);
        int idx = ev_slot_of_locked(fd);
        if (idx >= 0) {
            ev_tick_locked();
            if (ev_ready_locked(idx)) ev |= POLLIN;
            /* eventfd/timerfd 也可写（eventfd 除非溢出） */
            if (g_ev[idx].kind == EV_EVENTFD) ev |= POLLOUT;
            aura_spin_unlock_irqrestore(&g_ev_lock, f);
            return ev;
        }
        aura_spin_unlock_irqrestore(&g_ev_lock, f);
    }
    /* VFS fd：普通文件/目录恒就绪；控制台标准流视为打开；未登记 → POLLNVAL */
    if (fd < 3) {
        ev |= (short)(want & (POLLIN | POLLOUT));
        if (!ev) ev = POLLIN;
        return ev;
    }
    if (fd < 256 && vfs_fd_is_open(fd)) {
        ev |= (short)(want & (POLLIN | POLLOUT));
        if (!ev) ev = POLLIN;
        return ev;
    }
    return POLLNVAL;
}

/* pollfd 边界：数量上限防越界写；字节数用减法校验防回绕，
   整段需 access_ok；数量上限与特权级无关，当前即有效。 */
#define POLL_NFDS_MAX 1024
#define POLLFD_SIZE   8                    /* struct pollfd 在 x86-64 下为 8 字节 */

static long poll_validate(const void *fds, unsigned long nfds) {
    if (!fds) {
        return nfds ? -EFAULT : 0;         /* nfds==0 时允许 fds 为 NULL */
    }
    if (nfds > POLL_NFDS_MAX) return -EINVAL;
    /* 先判上限，乘法不回绕。 */
    unsigned long bytes = nfds * POLLFD_SIZE;      /* nfds<=1024，乘法安全 */
    if (!access_ok_any(fds, bytes)) return -EFAULT;
    return 0;
}

/* 核心：轮询一次，返回就绪 fd 数或 0 */
static int poll_once(void *fds, unsigned long nfds, int is_ppoll) {
    int ready = 0;
    for (unsigned long i = 0; i < nfds; i++) {
        /* struct pollfd { int fd; short events; short revents; } */
        int   *pfd  = (int *)((char *)fds + i * 8);
        short *pev  = (short *)((char *)fds + i * 8 + 4);
        short *prev = (short *)((char *)fds + i * 8 + 6);
        (void)is_ppoll;
        *prev = fd_ready(*pfd, *pev);
        if (*prev & (*pev | POLLERR | POLLHUP | POLLNVAL)) ready++;
    }
    return ready;
}

/* timeout：毫秒；<0 = 无限等待（但有内部上限，避免永久挂住） */
static long poll_loop(void *fds, unsigned long nfds, long timeout_ms, int is_ppoll) {
    uint64_t deadline = 0;
    if (timeout_ms >= 0) deadline = 平台_取微秒() + (uint64_t)timeout_ms * 1000ULL;
    else                 deadline = 平台_取微秒() + 30ULL * 1000000ULL;  /* 内部上限 */

    for (;;) {
        int r = poll_once(fds, nfds, is_ppoll);
        if (r > 0) { ipc_wait_end(NULL); return r; }
        if (timeout_ms == 0) { ipc_wait_end(NULL); return 0; }     /* 非阻塞：立即返回 */
        if (平台_取微秒() >= deadline) { ipc_wait_end(NULL); return 0; }
        ipc_wait_begin(&g_poll_token);                 /* 任一 IPC 状态变化唤醒重扫 */
        if (ipc_wait_interrupted()) { ipc_wait_end(NULL); return -EINTR; }
        sched_sleep(1);
    }
}

/* timespec 统一校验换算，三处共用；成功写入微秒，失败返回负 errno。 */
long aura_timespec_to_us(const void *ts, uint64_t *out_us) {
    if (!ts || !out_us) return -EINVAL;
    /* access_ok_any 来自用户态访问.h，勿重复声明。 */
    if (!access_ok_any(ts, 16)) return -14;            /* EFAULT：结构体必须可读 */
    const long *t = (const long *)ts;                /* { long tv_sec; long tv_nsec; } */
    long sec = t[0], nsec = t[1];
    if (sec < 0 || nsec < 0 || nsec >= 1000000000L) return -EINVAL;
    /* 上限保护：防 sec*1e6 溢出 uint64。 */
    if ((uint64_t)sec > 315360000ULL) return -EINVAL;
    *out_us = (uint64_t)sec * 1000000ULL + (uint64_t)(nsec / 1000L);
    return 0;
}

long ev_poll(void *fds, unsigned long nfds, long timeout_ms) {
    long v = poll_validate(fds, nfds);
    if (v != 0) return v;
    return poll_loop(fds, nfds, timeout_ms, 0);
}

/* ppoll(fds, nfds, timespec*, sigmask, sigsetsize)
   注意参数位置：second 是 nfds，third 是 timespec*（不是毫秒）。 */
long ev_ppoll(void *fds, unsigned long nfds, const void *tmo, const void *sigmask,
              unsigned long sigsetsize) {
    (void)sigmask; (void)sigsetsize;      /* 无真信号，忽略掩码 */
    long ms = -1;
    if (tmo) {
        /* 与 pm_nanosleep、timerfd_settime 共用校验。 */
        extern long aura_timespec_to_us(const void *ts, uint64_t *out_us);
        uint64_t us = 0;
        long r = aura_timespec_to_us(tmo, &us);
        if (r != 0) return r;
        ms = (long)(us / 1000ULL);
    }
    long v = poll_validate(fds, nfds);
    if (v != 0) return v;
    return poll_loop(fds, nfds, ms, 1);
}

/* select(nfds, readfds, writefds, exceptfds, timeout)
   fd_set 是 1024 位的位图（128 字节）。timeout 是 struct timeval{sec,usec}。 */
long ev_select(long nfds, void *rfds, void *wfds, void *efds, void *tmo) {
    if (nfds < 0 || nfds > 1024) return -EINVAL;
    long ms = -1;
    if (tmo) {
        /* 【稳定性】原实现不校验就乘 1000: 负值(如 tv_sec=-1)强转成 uint64 后
           回绕成巨值, 转回 long 又是负数 → 超时语义在"立即返回/永久等待"之间乱跳。
           timeval 与 timespec 同为 2×long, 直接复用既有校验/换算(单一真值源)。 */
        extern long aura_timespec_to_us(const void *ts, uint64_t *out_us);
        uint64_t us = 0;
        long r = aura_timespec_to_us(tmo, &us);
        if (r != 0) return r;
        ms = (long)(us / 1000ULL);
    }
    unsigned char *r = (unsigned char *)rfds, *w = (unsigned char *)wfds, *e = (unsigned char *)efds;
    /* 只需触碰 nfds 覆盖到的整字节（fd_set 上限 1024 位 = 128 字节）。 */
    size_t nbytes = (size_t)((nfds + 7) / 8);
    /* 入参快照与出参位图分离。原实现每轮就地清用户位：首轮无数据即把 want
       全清掉，下一轮已无可监视 fd，即使对端随后写入也永远发现不了，只能等
       超时才返回 0（timeout<0 时白等 30s）。故每轮只读快照，就绪结果另行
       重建，返回前一次写回。 */
    unsigned char rs[128], ws[128], es[128];
    unsigned char ro[128], wo[128], eo[128];
    if (r) memcpy(rs, r, nbytes);
    if (w) memcpy(ws, w, nbytes);
    if (e) memcpy(es, e, nbytes);
    uint64_t deadline = (ms >= 0) ? (平台_取微秒() + (uint64_t)ms * 1000ULL)
                                  : (平台_取微秒() + 30ULL * 1000000ULL);
    for (;;) {
        int ready = 0;
        if (r) memcpy(ro, rs, nbytes);            /* 每轮从快照重建出参位图 */
        if (w) memcpy(wo, ws, nbytes);
        if (e) memcpy(eo, es, nbytes);
        for (long fd = 0; fd < nfds; fd++) {
            int byte = (int)(fd / 8), bit = (int)(fd % 8);
            short want = 0;
            if (r && (rs[byte] >> bit) & 1) want |= POLLIN;
            if (w && (ws[byte] >> bit) & 1) want |= POLLOUT;
            if (e && (es[byte] >> bit) & 1) want |= POLLPRI;
            if (!want) continue;
            short got = fd_ready((int)fd, want);
            short keep = (short)(got & want);
            /* 按 Linux 语义：未就绪的位在返回时被清零，就绪的保留 */
            if (r && want & POLLIN)  { if (keep & POLLIN)  ready++; else ro[byte] &= (unsigned char)~(1u << bit); }
            if (w && want & POLLOUT) { if (keep & POLLOUT) ready++; else wo[byte] &= (unsigned char)~(1u << bit); }
            if (e && want & POLLPRI) { if (keep & POLLPRI) ready++; else eo[byte] &= (unsigned char)~(1u << bit); }
        }
        if (ready > 0 || ms == 0 || 平台_取微秒() >= deadline) {
            /* 返回前一次性写回：就绪位保留，未就绪位清零。 */
            if (r) copy_to_user(r, ro, nbytes);
            if (w) copy_to_user(w, wo, nbytes);
            if (e) copy_to_user(e, eo, nbytes);
            ipc_wait_end(NULL);
            return ready;
        }
        ipc_wait_begin(&g_poll_token);
        if (ipc_wait_interrupted()) { ipc_wait_end(NULL); return -EINTR; }
        sched_sleep(1);
    }
}

/* ---- epoll：实例持有定长关注表 ---- */
#define EP_MAX_INST   16
#define EP_MAX_ITEMS  32

struct ep_item { int fd; uint32_t events; uint64_t data; bool used; };
struct ep_inst {
    bool used;
    uint32_t owner;
    struct ep_item items[EP_MAX_ITEMS];
};
static struct ep_inst g_ep[EP_MAX_INST];

/* struct epoll_event 占 12 字节（events 4 + padding 4 + data 8）。 */
#define EP_EVENT_SZ 12

/* epoll 句柄取独立段 0x600000+idx，避免与 VFS fd 撞号；带 close 钩子。 */
#define EP_FD_BASE 0x600000

/* 把对外句柄还原成表下标；非 epoll 句柄返回 -1。调用方须持 g_ep_lock。 */
static int ep_idx_of_locked(int epfd) {
    int idx = epfd - EP_FD_BASE;
    if (idx < 0 || idx >= EP_MAX_INST || !g_ep[idx].used) return -1;
    return idx;
}

int ev_is_epfd(int fd) {
    unsigned long f = aura_spin_lock_irqsave(&g_ep_lock);
    int idx = ep_idx_of_locked(fd);
    aura_spin_unlock_irqrestore(&g_ep_lock, f);
    return idx >= 0 ? 1 : 0;
}

long ev_epoll_close(int fd) {
    unsigned long f = aura_spin_lock_irqsave(&g_ep_lock);
    int idx = ep_idx_of_locked(fd);
    if (idx >= 0) g_ep[idx].used = false;
    aura_spin_unlock_irqrestore(&g_ep_lock, f);
    return (idx < 0) ? -EBADF : 0;
}

long ev_epoll_create1(int flags) {
    (void)flags;
    unsigned long f = aura_spin_lock_irqsave(&g_ep_lock);
    for (int i = 0; i < EP_MAX_INST; i++) {
        if (!g_ep[i].used) {
            memset(&g_ep[i], 0, sizeof(g_ep[i]));
            g_ep[i].used = true;
            g_ep[i].owner = sched_current_tid();
            aura_spin_unlock_irqrestore(&g_ep_lock, f);
            return (long)(EP_FD_BASE + i);        /* 独立段，不与 VFS fd 撞号 */
        }
    }
    aura_spin_unlock_irqrestore(&g_ep_lock, f);
    return -ENOMEM;                               /* 实例表满：如实失败 */
}

long ev_epoll_ctl(int epfd, int op, int fd, void *ev) {
    /* 先取用户数据，持锁时不碰用户指针。 */
    uint32_t want_events = ev ? *(uint32_t *)ev : POLLIN;
    uint64_t want_data = ev ? *(uint64_t *)((char *)ev + 4) : 0;

    unsigned long f = aura_spin_lock_irqsave(&g_ep_lock);
    int eidx = ep_idx_of_locked(epfd);
    if (eidx < 0) {
        aura_spin_unlock_irqrestore(&g_ep_lock, f);
        return -EBADF;
    }
    struct ep_inst *in = &g_ep[eidx];
    int slot = -1;
    for (int i = 0; i < EP_MAX_ITEMS; i++)
        if (in->items[i].used && in->items[i].fd == fd) { slot = i; break; }

    if (op == EPOLL_CTL_ADD) {
        if (slot >= 0) {                               /* EEXIST */
            aura_spin_unlock_irqrestore(&g_ep_lock, f);
            return -17;
        }
        for (int i = 0; i < EP_MAX_ITEMS; i++) {
            if (!in->items[i].used) {
                in->items[i].used = true;
                in->items[i].fd = fd;
                in->items[i].events = want_events;
                in->items[i].data = want_data;
                aura_spin_unlock_irqrestore(&g_ep_lock, f);
                return 0;
            }
        }
        aura_spin_unlock_irqrestore(&g_ep_lock, f);
        return -ENOMEM;                                /* 表满：如实失败 */
    }
    if (op == EPOLL_CTL_DEL) {
        if (slot < 0) {                                /* ENOENT */
            aura_spin_unlock_irqrestore(&g_ep_lock, f);
            return -2;
        }
        in->items[slot].used = false;
        aura_spin_unlock_irqrestore(&g_ep_lock, f);
        return 0;
    }
    if (op == EPOLL_CTL_MOD) {
        if (slot < 0) {
            aura_spin_unlock_irqrestore(&g_ep_lock, f);
            return -2;
        }
        in->items[slot].events = want_events;
        in->items[slot].data = want_data;
        aura_spin_unlock_irqrestore(&g_ep_lock, f);
        return 0;
    }
    aura_spin_unlock_irqrestore(&g_ep_lock, f);
    return -EINVAL;
}

long ev_epoll_wait(int epfd, void *events, int maxevents, int timeout_ms) {
    if (!events || maxevents <= 0) return -EINVAL;
    uint64_t deadline = (timeout_ms >= 0)
        ? (平台_取微秒() + (uint64_t)timeout_ms * 1000ULL)
        : (平台_取微秒() + 30ULL * 1000000ULL);
    for (;;) {
        /* 锁内快照关注表，锁外判就绪：fd_ready 可能再取事件/管道锁，
           也避免长时间关中断。 */
        struct ep_item snap[EP_MAX_ITEMS];
        int cnt = 0;
        unsigned long f = aura_spin_lock_irqsave(&g_ep_lock);
        int eidx = ep_idx_of_locked(epfd);
        if (eidx < 0) {
            aura_spin_unlock_irqrestore(&g_ep_lock, f);
            return -EBADF;
        }
        struct ep_inst *in = &g_ep[eidx];
        for (int i = 0; i < EP_MAX_ITEMS; i++)
            if (in->items[i].used) snap[cnt++] = in->items[i];
        aura_spin_unlock_irqrestore(&g_ep_lock, f);

        int n = 0;
        for (int i = 0; i < cnt && n < maxevents; i++) {
            short got = fd_ready(snap[i].fd, (short)snap[i].events);
            if (got & (snap[i].events | POLLERR | POLLHUP | POLLNVAL)) {
                uint32_t *pev = (uint32_t *)((char *)events + n * EP_EVENT_SZ);
                uint64_t *pd  = (uint64_t *)((char *)events + n * EP_EVENT_SZ + 4);
                *pev = (uint32_t)got;
                *pd  = snap[i].data;
                n++;
            }
        }
        if (n > 0) { ipc_wait_end(NULL); return n; }
        if (timeout_ms == 0) { ipc_wait_end(NULL); return 0; }
        if (平台_取微秒() >= deadline) { ipc_wait_end(NULL); return 0; }
        ipc_wait_begin(&g_poll_token);
        if (ipc_wait_interrupted()) { ipc_wait_end(NULL); return -EINTR; }
        sched_sleep(1);
    }
}


/* ================= §3 进程间通信（原 进程间通信.c） ================= */

/* ============================================================================
 * §3 进程间通信 —— pipe / socketpair / AF_UNIX socket / System V 共享内存。
 * 句柄分段：pipe 0x200000、socketpair 0x300000、socket 0x400000。
 * ==========================================================================*/


extern uint32_t sched_current_tid(void);
extern void     sched_run(void);
extern uint64_t 平台_取微秒(void);
/* kmalloc/kfree 由 Aura内核唯一总契约头.h 提供，勿重复声明。 */
extern void    *page_alloc_contig(size_t bytes);
extern int      map_page_4k(uint64_t virt, uint64_t phys);

#define PAGE_SZ 4096UL

/* Linux errno */
#define EPIPE   32
#define EMFILE  24
#define EEXIST  17
#define ENOENT   2
#define EACCES  13

/* ---- pipe 对象 ---- */
#define PIPE_SLOTS      32
#define PIPE_CAP        (16 * 1024UL)     /* 每管道 16KB 环形缓冲 */
#define PIPE_FD_BASE    0x200000          /* 与事件层的 0x100000 分开 */

struct pipe_obj {
    bool     used;
    uint32_t owner;
    uint8_t *buf;
    uint64_t rd, wr;          /* 环形游标（单调递增，取模得下标） */
    int      readers;         /* 打开的读端数 */
    int      writers;         /* 打开的写端数 */
    int      nonblock;        /* O_NONBLOCK：读写不等待，直接 EAGAIN */
    uint32_t tag_rd, tag_wr;  /* 分给读端/写端的句柄（低 1 位区分端别） */
};

static struct pipe_obj g_pipes[PIPE_SLOTS];


/* 调用方须持 g_ipc_lock。 */
static struct pipe_obj *pipe_by_fd_locked(int fd) {
    if (fd < PIPE_FD_BASE) return NULL;
    uint32_t tag = (uint32_t)(fd - PIPE_FD_BASE);
    for (int i = 0; i < PIPE_SLOTS; i++) {
        if (!g_pipes[i].used) continue;
        if (g_pipes[i].tag_rd == tag || g_pipes[i].tag_wr == tag) return &g_pipes[i];
    }
    return NULL;
}
static int pipe_is_read_end(int fd, struct pipe_obj *p) {
    return p && (uint32_t)(fd - PIPE_FD_BASE) == p->tag_rd;
}

/* ---- pipe2 / pipe ---- */
long ipc_pipe2(void *fds, int flags) {
    if (!ipc_cap_gate(AURA_CAP_IPC)) return -EPERM;
    /* flags：O_NONBLOCK 生效，O_CLOEXEC 无 exec 语义忽略，未知位返回 EINVAL。 */
    const int O_NONBLOCK_ = 04000;      /* Linux x86-64 O_NONBLOCK */
    const int O_CLOEXEC_  = 02000000;
    if (flags & ~(O_NONBLOCK_ | O_CLOEXEC_)) return -EINVAL;
    if (!fds) return -EFAULT;

    int h0, h1;
    unsigned long f = aura_spin_lock_irqsave(&g_ipc_lock);
    int slot = -1;
    for (int i = 0; i < PIPE_SLOTS; i++) if (!g_pipes[i].used) { slot = i; break; }
    if (slot < 0) {
        aura_spin_unlock_irqrestore(&g_ipc_lock, f);
        return -EMFILE;
    }

    struct pipe_obj *p = &g_pipes[slot];
    memset(p, 0, sizeof(*p));
    p->buf = (uint8_t *)kmalloc(PIPE_CAP, GFP_KERNEL);
    if (!p->buf) {
        aura_spin_unlock_irqrestore(&g_ipc_lock, f);
        return -ENOMEM;
    }
    p->used = true;
    p->owner = sched_current_tid();
    p->rd = p->wr = 0;
    p->readers = 1;
    p->writers = 1;
    p->nonblock = (flags & 04000) ? 1 : 0;      /* O_NONBLOCK */
    /* 句柄编码：槽号 * 2 + 端别（0=读端, 1=写端） */
    p->tag_rd = (uint32_t)(slot * 2 + 0);
    p->tag_wr = (uint32_t)(slot * 2 + 1);
    h0 = (int)(PIPE_FD_BASE + p->tag_rd);
    h1 = (int)(PIPE_FD_BASE + p->tag_wr);
    aura_spin_unlock_irqrestore(&g_ipc_lock, f);

    /* fds 是应用指针：直接 out[0]/out[1] 等于让内核代用户写任意地址
       （只读页、未映射页、内核地址都拦不住），必须经 copy_to_user。 */
    int out[2] = { h0, h1 };
    if (copy_to_user(fds, out, sizeof(out)) != 0) {
        /* 出参不可写：回滚刚建好的管道，否则每次失败都白占一个 fd 槽与 16KB。 */
        unsigned long f2 = aura_spin_lock_irqsave(&g_ipc_lock);
        if (p->buf) kfree(p->buf);
        p->buf = NULL;
        p->used = false;
        aura_spin_unlock_irqrestore(&g_ipc_lock, f2);
        return -EFAULT;
    }
    return 0;
}
long ipc_pipe(void *fds) { return ipc_pipe2(fds, 0); }

/* 已缓冲字节数 */
static uint64_t pipe_avail(struct pipe_obj *p) { return p->wr - p->rd; }

int ipc_is_pipefd(int fd) {
    unsigned long f = aura_spin_lock_irqsave(&g_ipc_lock);
    int r = pipe_by_fd_locked(fd) ? 1 : 0;
    aura_spin_unlock_irqrestore(&g_ipc_lock, f);
    return r;
}

/* 端别查询：1=读端 0=写端 -1=非管道；供 poll 按端别给事件位。 */
int pipe_end_is_read(int fd) {
    unsigned long f = aura_spin_lock_irqsave(&g_ipc_lock);
    struct pipe_obj *p = pipe_by_fd_locked(fd);
    int r = p ? (pipe_is_read_end(fd, p) ? 1 : 0) : -1;
    aura_spin_unlock_irqrestore(&g_ipc_lock, f);
    return r;
}

/* 写端且读端全关 -> 应报 POLLERR。 */
int pipe_write_err(int fd) {
    unsigned long f = aura_spin_lock_irqsave(&g_ipc_lock);
    struct pipe_obj *p = pipe_by_fd_locked(fd);
    int r = 0;
    if (p && !pipe_is_read_end(fd, p)) r = (p->readers == 0) ? 1 : 0;
    aura_spin_unlock_irqrestore(&g_ipc_lock, f);
    return r;
}

/* 就绪查询：读端有数据或写端全关；写端有空间或读端全关。 */
int ipc_pipe_ready(int fd) {
    unsigned long f = aura_spin_lock_irqsave(&g_ipc_lock);
    struct pipe_obj *p = pipe_by_fd_locked(fd);
    int r = 0;
    if (p) {
        if (pipe_is_read_end(fd, p))
            r = (pipe_avail(p) > 0) || (p->writers == 0);
        else
            r = (pipe_avail(p) < PIPE_CAP) || (p->readers == 0);
    }
    aura_spin_unlock_irqrestore(&g_ipc_lock, f);
    return r;
}

long ipc_pipe_read(int fd, void *buf, uint64_t count) {
    uint64_t deadline = 平台_取微秒() + 30ULL * 1000000ULL;
    unsigned long f = aura_spin_lock_irqsave(&g_ipc_lock);
    struct pipe_obj *p = pipe_by_fd_locked(fd);
    if (!p || !pipe_is_read_end(fd, p)) {             /* 不存在或是写端 */
        aura_spin_unlock_irqrestore(&g_ipc_lock, f);
        return -EBADF;
    }
    if (!buf) {
        aura_spin_unlock_irqrestore(&g_ipc_lock, f);
        return -EFAULT;
    }
    if (count == 0) {
        aura_spin_unlock_irqrestore(&g_ipc_lock, f);
        return 0;
    }
    struct pipe_obj *obj = p;                          /* 槽地址稳定，作等待键 */
    while (pipe_avail(p) == 0) {
        int eof = (p->writers == 0);
        int nonblock = p->nonblock;
        if (eof) {                                    /* EOF：Linux 语义 */
            ipc_wait_end(NULL);
            aura_spin_unlock_irqrestore(&g_ipc_lock, f);
            return 0;
        }
        if (nonblock || 平台_取微秒() > deadline) {
            ipc_wait_end(NULL);
            aura_spin_unlock_irqrestore(&g_ipc_lock, f);
            return -EAGAIN;
        }
        ipc_wait_begin(obj);
        aura_spin_unlock_irqrestore(&g_ipc_lock, f);
        if (ipc_wait_interrupted()) {
            ipc_wait_end(NULL);
            return -EINTR;
        }
        sched_sleep(1);                                /* 写者/close 提前唤醒 */
        f = aura_spin_lock_irqsave(&g_ipc_lock);
        p = pipe_by_fd_locked(fd);
        if (!p || !pipe_is_read_end(fd, p)) {         /* 睡梦中被关闭/复用 */
            ipc_wait_end(NULL);
            aura_spin_unlock_irqrestore(&g_ipc_lock, f);
            return -EBADF;
        }
    }
    ipc_wait_end(NULL);
    uint64_t n = pipe_avail(p);
    if (n > count) n = count;
    for (uint64_t i = 0; i < n; i++)
        ((uint8_t *)buf)[i] = p->buf[(p->rd + i) % PIPE_CAP];
    p->rd += n;
    aura_spin_unlock_irqrestore(&g_ipc_lock, f);
    ipc_wake_obj(obj);                                 /* 有空间了，唤醒写者 */
    return (long)n;
}

long ipc_pipe_write(int fd, const void *buf, uint64_t count) {
    uint64_t deadline = 平台_取微秒() + 30ULL * 1000000ULL;
    uint64_t done = 0;
    unsigned long f = aura_spin_lock_irqsave(&g_ipc_lock);
    struct pipe_obj *p = pipe_by_fd_locked(fd);
    if (!p || pipe_is_read_end(fd, p)) {              /* 不存在或是读端 */
        aura_spin_unlock_irqrestore(&g_ipc_lock, f);
        return -EBADF;
    }
    if (!buf) {
        aura_spin_unlock_irqrestore(&g_ipc_lock, f);
        return -EFAULT;
    }
    if (count == 0) {
        aura_spin_unlock_irqrestore(&g_ipc_lock, f);
        return 0;
    }
    struct pipe_obj *obj = p;                          /* 槽地址稳定，作等待键 */
    while (done < count) {
        if (p->readers == 0) {                        /* 无读者：EPIPE */
            aura_spin_unlock_irqrestore(&g_ipc_lock, f);
            if (done) ipc_wake_obj(obj);
            return done ? (long)done : -EPIPE;
        }
        uint64_t space = PIPE_CAP - pipe_avail(p);
        if (space == 0) {
            /* O_NONBLOCK：缓冲满立即返回已写入量或 EAGAIN。 */
            if (p->nonblock || 平台_取微秒() > deadline) {
                aura_spin_unlock_irqrestore(&g_ipc_lock, f);
                if (done) ipc_wake_obj(obj);
                return done ? (long)done : -EAGAIN;
            }
            ipc_wait_begin(obj);
            aura_spin_unlock_irqrestore(&g_ipc_lock, f);
            if (ipc_wait_interrupted()) {
                ipc_wait_end(NULL);
                if (done) ipc_wake_obj(obj);
                return done ? (long)done : -EINTR;
            }
            sched_sleep(1);                            /* 读者/close 提前唤醒 */
            f = aura_spin_lock_irqsave(&g_ipc_lock);
            p = pipe_by_fd_locked(fd);
            if (!p || pipe_is_read_end(fd, p)) {
                ipc_wait_end(NULL);
                aura_spin_unlock_irqrestore(&g_ipc_lock, f);
                if (done) ipc_wake_obj(obj);
                return done ? (long)done : -EBADF;
            }
            continue;
        }
        uint64_t n = count - done;
        if (n > space) n = space;
        for (uint64_t i = 0; i < n; i++)
            p->buf[(p->wr + i) % PIPE_CAP] = ((const uint8_t *)buf)[done + i];
        p->wr += n;
        done += n;
    }
    ipc_wait_end(NULL);
    aura_spin_unlock_irqrestore(&g_ipc_lock, f);
    ipc_wake_obj(obj);                                 /* 唤醒阻塞的读者 */
    return (long)done;
}

/* 两端引用都归零才真正销毁；调用方须持 g_ipc_lock。 */
static void pipe_free_if_dead_locked(struct pipe_obj *p) {
    if (p && p->used && p->readers == 0 && p->writers == 0) {
        if (p->buf) kfree(p->buf);
        p->buf = NULL;
        p->used = false;
    }
}

long ipc_pipe_close(int fd) {
    unsigned long f = aura_spin_lock_irqsave(&g_ipc_lock);
    struct pipe_obj *p = pipe_by_fd_locked(fd);
    if (!p) {
        aura_spin_unlock_irqrestore(&g_ipc_lock, f);
        return -EBADF;
    }
    if (pipe_is_read_end(fd, p)) { if (p->readers > 0) p->readers--; }
    else                         { if (p->writers > 0) p->writers--; }
    /* 两端都关：释放对象（Linux 在最后一个 fd 关闭时释放） */
    pipe_free_if_dead_locked(p);
    aura_spin_unlock_irqrestore(&g_ipc_lock, f);
    ipc_wake_obj(p);                     /* 让阻塞者醒来看到 EOF/EPIPE/EBADF */
    return 0;
}

/* ---- socketpair：底层两个单向 pipe，句柄为双向端 ---- */
struct sp_obj {
    bool     used;
    struct pipe_obj *ab;    /* a → b 方向 */
    struct pipe_obj *ba;    /* b → a 方向 */
    uint32_t fa, fb;        /* 两个双向句柄（低 2 位 = 2 表示双向端） */
    int      fa_refs;       /* 端 a 的 fd 引用数（含 dup 副本）；0 = 本端已关闭 */
    int      fb_refs;
};
#define SP_SLOTS 16
#define SP_FD_BASE 0x300000
static struct sp_obj g_sp[SP_SLOTS];

/* 按端别取方向：fa 读 ba 写 ab，fb 相反。调用方须持 g_ipc_lock。 */
static struct pipe_obj *sp_pipe_for_locked(int fd, int want_write) {
    if (fd < SP_FD_BASE) return NULL;
    uint32_t tag = (uint32_t)(fd - SP_FD_BASE);
    for (int i = 0; i < SP_SLOTS; i++) {
        if (!g_sp[i].used) continue;
        if (g_sp[i].fa == tag && g_sp[i].fa_refs > 0) return want_write ? g_sp[i].ab : g_sp[i].ba;
        if (g_sp[i].fb == tag && g_sp[i].fb_refs > 0) return want_write ? g_sp[i].ba : g_sp[i].ab;
    }
    return NULL;
}
int ipc_is_sockfd(int fd) {
    unsigned long f = aura_spin_lock_irqsave(&g_ipc_lock);
    int r = fd >= SP_FD_BASE ? (sp_pipe_for_locked(fd, 0) != NULL) : 0;
    aura_spin_unlock_irqrestore(&g_ipc_lock, f);
    return r;
}
int ipc_sock_ready(int fd) {
    unsigned long f = aura_spin_lock_irqsave(&g_ipc_lock);
    struct pipe_obj *rp = sp_pipe_for_locked(fd, 0);
    struct pipe_obj *wp = sp_pipe_for_locked(fd, 1);
    /* 可读：有数据；可写：有空间。二者任一即算就绪（poll 会按 events 过滤） */
    int r = rp && (pipe_avail(rp) > 0);
    int w = wp && (pipe_avail(wp) < PIPE_CAP);
    aura_spin_unlock_irqrestore(&g_ipc_lock, f);
    return r || w;
}

/* 内部：为 socketpair 造一个单向 pipe（不分配对外句柄）。调用方须持 g_ipc_lock。 */
static struct pipe_obj *sp_new_pipe_locked(uint32_t *tag_rd, uint32_t *tag_wr) {
    for (int i = 0; i < PIPE_SLOTS; i++) {
        if (g_pipes[i].used) continue;
        struct pipe_obj *p = &g_pipes[i];
        memset(p, 0, sizeof(*p));
        p->buf = (uint8_t *)kmalloc(PIPE_CAP, GFP_KERNEL);
        if (!p->buf) return NULL;
        p->used = true;
        p->owner = sched_current_tid();
        p->readers = p->writers = 1;
        p->tag_rd = (uint32_t)(i * 2 + 0);
        p->tag_wr = (uint32_t)(i * 2 + 1);
        if (tag_rd) *tag_rd = p->tag_rd;
        if (tag_wr) *tag_wr = p->tag_wr;
        return p;
    }
    return NULL;
}

/* 释放 socketpair 一个端的 fd 引用；本端引用归零才关闭该方向。
   两端都归零后回收对象。调用方须持 g_ipc_lock。 */
static void sp_release_end_locked(int slot, int end_a) {
    struct sp_obj *o = &g_sp[slot];
    int *refs = end_a ? &o->fa_refs : &o->fb_refs;
    if (*refs <= 0) return;
    (*refs)--;
    if (*refs > 0) return;                 /* 还有 dup 副本在用本端 */
    struct pipe_obj *rp = end_a ? o->ba : o->ab;   /* 本端的读方向 */
    struct pipe_obj *wp = end_a ? o->ab : o->ba;   /* 本端的写方向 */
    if (rp && rp->readers > 0) rp->readers--;
    if (wp && wp->writers > 0) wp->writers--;
    pipe_free_if_dead_locked(rp);
    pipe_free_if_dead_locked(wp);
    if (o->fa_refs == 0 && o->fb_refs == 0) {
        o->ab = NULL;
        o->ba = NULL;
        o->used = false;
    }
}

long ipc_socketpair(int domain, int type, int protocol, void *sv) {
    if (!ipc_cap_gate(AURA_CAP_IPC)) return -EPERM;
    (void)protocol;
    if (!sv) return -EFAULT;
    if (domain != 1 /*AF_UNIX*/) return -22;      /* EINVAL：只支持 AF_UNIX */
    (void)type;

    int h0, h1;
    unsigned long f = aura_spin_lock_irqsave(&g_ipc_lock);
    int slot = -1;
    for (int i = 0; i < SP_SLOTS; i++) if (!g_sp[i].used) { slot = i; break; }
    if (slot < 0) {
        aura_spin_unlock_irqrestore(&g_ipc_lock, f);
        return -EMFILE;
    }

    struct pipe_obj *ab = sp_new_pipe_locked(NULL, NULL);
    if (!ab) {
        aura_spin_unlock_irqrestore(&g_ipc_lock, f);
        return -ENOMEM;
    }
    struct pipe_obj *ba = sp_new_pipe_locked(NULL, NULL);
    if (!ba) {
        if (ab->buf) kfree(ab->buf);
        ab->used = false;
        aura_spin_unlock_irqrestore(&g_ipc_lock, f);
        return -ENOMEM;
    }

    g_sp[slot].used = true;
    g_sp[slot].ab = ab;
    g_sp[slot].ba = ba;
    g_sp[slot].fa = (uint32_t)(slot * 2 + 0);
    g_sp[slot].fb = (uint32_t)(slot * 2 + 1);
    g_sp[slot].fa_refs = 1;
    g_sp[slot].fb_refs = 1;
    h0 = (int)(SP_FD_BASE + g_sp[slot].fa);
    h1 = (int)(SP_FD_BASE + g_sp[slot].fb);
    aura_spin_unlock_irqrestore(&g_ipc_lock, f);

    /* sv 是应用指针：理由同 ipc_pipe2，出参一律走 copy_to_user。 */
    int out[2] = { h0, h1 };
    if (copy_to_user(sv, out, sizeof(out)) != 0) {
        /* 出参不可写：按"关闭两端"回收，否则 socketpair 槽与两条 16KB 管道泄漏。
           此刻两端引用各为 1，依次释放即让两个方向都归零并回收对象。 */
        unsigned long f2 = aura_spin_lock_irqsave(&g_ipc_lock);
        sp_release_end_locked(slot, 1);
        sp_release_end_locked(slot, 0);
        aura_spin_unlock_irqrestore(&g_ipc_lock, f2);
        return -EFAULT;
    }
    return 0;
}

long ipc_sock_read(int fd, void *buf, uint64_t count) {
    unsigned long f = aura_spin_lock_irqsave(&g_ipc_lock);
    struct pipe_obj *p = sp_pipe_for_locked(fd, 0);
    int rd_fd = p ? (int)(PIPE_FD_BASE + p->tag_rd) : -1;
    aura_spin_unlock_irqrestore(&g_ipc_lock, f);
    if (rd_fd < 0) return -EBADF;
    return ipc_pipe_read(rd_fd, buf, count);
}
long ipc_sock_write(int fd, const void *buf, uint64_t count) {
    unsigned long f = aura_spin_lock_irqsave(&g_ipc_lock);
    struct pipe_obj *p = sp_pipe_for_locked(fd, 1);
    int wr_fd = p ? (int)(PIPE_FD_BASE + p->tag_wr) : -1;
    aura_spin_unlock_irqrestore(&g_ipc_lock, f);
    if (wr_fd < 0) return -EBADF;
    return ipc_pipe_write(wr_fd, buf, count);
}
long ipc_sock_close(int fd) {
    if (fd < SP_FD_BASE) return -EBADF;
    uint32_t tag = (uint32_t)(fd - SP_FD_BASE);
    unsigned long f = aura_spin_lock_irqsave(&g_ipc_lock);
    for (int i = 0; i < SP_SLOTS; i++) {
        if (!g_sp[i].used) continue;
        if (g_sp[i].fa == tag && g_sp[i].fa_refs > 0) {
            struct pipe_obj *rp = g_sp[i].ba, *wp = g_sp[i].ab;
            sp_release_end_locked(i, 1);      /* 只关本端，对端继续可用 */
            aura_spin_unlock_irqrestore(&g_ipc_lock, f);
            ipc_wake_obj(rp);
            ipc_wake_obj(wp);
            return 0;
        }
        if (g_sp[i].fb == tag && g_sp[i].fb_refs > 0) {
            struct pipe_obj *rp = g_sp[i].ab, *wp = g_sp[i].ba;
            sp_release_end_locked(i, 0);
            aura_spin_unlock_irqrestore(&g_ipc_lock, f);
            ipc_wake_obj(rp);
            ipc_wake_obj(wp);
            return 0;
        }
    }
    aura_spin_unlock_irqrestore(&g_ipc_lock, f);
    return -EBADF;
}

/* ---- 共享内存（System V）：段为连续内存，无每进程页表故天然共享 ---- */
#define SHM_MAX 16
struct shm_seg {
    bool     used;
    bool     deleted;   /* IPC_RMID 已标记，等最后一个 detach 回收 */
    int      key;
    size_t   size;
    void    *addr;
    int      refs;
    uint32_t owner;
};
static struct shm_seg g_shm[SHM_MAX];
static int g_shm_next_key = 1;

/* 挂接表：按 (shmid,tid) 记账，shmat/shmdt 成对，防止减掉别人的引用。 */
#define SHM_ATTACH_MAX 32
struct shm_attach { bool used; int shmid; uint32_t tid; };
static struct shm_attach g_shm_attach[SHM_ATTACH_MAX];

/* 单段上限 64MB，防回绕与巨型分配。 */
#define SHM_MAX_BYTES (64UL * 1024 * 1024)

#define IPC_CREAT 01000
#define IPC_RMID  0
#define IPC_EXCL  02000

long ipc_shmget(int key, size_t size, int shmflg) {
    if (!ipc_cap_gate(AURA_CAP_IPC)) return -EPERM;
    /* size 先判上限（防取整回绕），IPC_EXCL 已存在返回 EEXIST。 */
    if (size == 0) return -EINVAL;
    if (size > SHM_MAX_BYTES) return -EINVAL;         /* 上限：防回绕/防巨型分配 */

    unsigned long f = aura_spin_lock_irqsave(&g_ipc_lock);
    /* 已存在：按 key 命中 */
    if (key != 0 /*IPC_PRIVATE==0 表示总是新建*/) {
        for (int i = 0; i < SHM_MAX; i++)
            if (g_shm[i].used && !g_shm[i].deleted && g_shm[i].key == key) {
                if (shmflg & IPC_EXCL) {              /* 排他创建：已存在即失败 */
                    aura_spin_unlock_irqrestore(&g_ipc_lock, f);
                    return -EEXIST;
                }
                /* 【稳定性】必须比对长度: 命中已有段却按"本次请求的大小"返回,
                   调用方会按自己的长度写 → 越过实际分配的段, 踩坏邻接内核堆。
                   请求大于已有段一律拒绝(Linux 同语义)。 */
                if (size > g_shm[i].size) {
                    aura_spin_unlock_irqrestore(&g_ipc_lock, f);
                    return -EINVAL;
                }
                aura_spin_unlock_irqrestore(&g_ipc_lock, f);
                return i;
            }
        if (!(shmflg & IPC_CREAT)) {
            aura_spin_unlock_irqrestore(&g_ipc_lock, f);
            return -ENOENT;
        }
    }
    for (int i = 0; i < SHM_MAX; i++) {
        if (g_shm[i].used) continue;
        size_t alloc = (size + PAGE_SZ - 1) & ~(PAGE_SZ - 1);
        void *p = kmalloc(alloc, GFP_KERNEL);
        if (!p) {
            aura_spin_unlock_irqrestore(&g_ipc_lock, f);
            return -ENOMEM;
        }
        memset(p, 0, alloc);
        g_shm[i].used = true;
        g_shm[i].deleted = false;
        g_shm[i].key = key ? key : g_shm_next_key++;
        g_shm[i].size = alloc;
        g_shm[i].addr = p;
        g_shm[i].refs = 0;
        g_shm[i].owner = sched_current_tid();
        aura_spin_unlock_irqrestore(&g_ipc_lock, f);
        return i;
    }
    aura_spin_unlock_irqrestore(&g_ipc_lock, f);
    return -ENOMEM;      /* 段表满：如实失败 */
}

long ipc_shmat(int shmid, const void *shmaddr, int shmflg) {
    (void)shmflg;
    /* 不支持指定地址挂接，如实返回 ENOSYS；只接受 NULL。 */
    if (shmaddr) return -38;                          /* ENOSYS：不支持指定地址挂接 */

    uint32_t me = sched_current_tid();
    unsigned long f = aura_spin_lock_irqsave(&g_ipc_lock);
    if (shmid < 0 || shmid >= SHM_MAX || !g_shm[shmid].used ||
        g_shm[shmid].deleted) {                       /* 已标记删除：不再接受新 attach */
        aura_spin_unlock_irqrestore(&g_ipc_lock, f);
        return -EINVAL;
    }
    /* 按 tid 记账引用，使 shmdt 不会减掉别人的引用 */
    int found = -1, free_slot = -1;
    for (int i = 0; i < SHM_ATTACH_MAX; i++) {
        if (g_shm_attach[i].used && g_shm_attach[i].shmid == shmid &&
            g_shm_attach[i].tid == me) { found = i; break; }
        if (!g_shm_attach[i].used && free_slot < 0) free_slot = i;
    }
    if (found < 0) {
        if (free_slot < 0) {                          /* 挂接表满：如实失败 */
            aura_spin_unlock_irqrestore(&g_ipc_lock, f);
            return -ENOMEM;
        }
        g_shm_attach[free_slot].used = true;
        g_shm_attach[free_slot].shmid = shmid;
        g_shm_attach[free_slot].tid = me;
        g_shm[shmid].refs++;
    }
    long addr = (long)(uintptr_t)g_shm[shmid].addr;
    aura_spin_unlock_irqrestore(&g_ipc_lock, f);
    return addr;
}

long ipc_shmdt(const void *shmaddr) {
    if (!shmaddr) return -EINVAL;
    /* 按 (tid, 段地址) 双条件匹配，与 shmat 记账对应。 */
    uint32_t me = sched_current_tid();
    unsigned long f = aura_spin_lock_irqsave(&g_ipc_lock);
    for (int i = 0; i < SHM_MAX; i++) {
        if (!g_shm[i].used || g_shm[i].addr != shmaddr) continue;
        for (int k = 0; k < SHM_ATTACH_MAX; k++) {
            if (g_shm_attach[k].used && g_shm_attach[k].shmid == i &&
                g_shm_attach[k].tid == me) {
                g_shm_attach[k].used = false;
                if (g_shm[i].refs > 0) g_shm[i].refs--;
                /* 标记删除且引用归零 -> 此时才真正释放（Linux 语义：
                   最后一个 detach 者负责回收） */
                if (g_shm[i].deleted && g_shm[i].refs == 0) {
                    if (g_shm[i].addr) kfree(g_shm[i].addr);
                    g_shm[i].used = false;
                }
                aura_spin_unlock_irqrestore(&g_ipc_lock, f);
                return 0;
            }
        }
        aura_spin_unlock_irqrestore(&g_ipc_lock, f);
        return -EINVAL;                               /* 该段存在但本任务未挂接 */
    }
    aura_spin_unlock_irqrestore(&g_ipc_lock, f);
    return -EINVAL;
}

long ipc_shmctl(int shmid, int cmd, void *buf) {
    (void)buf;
    unsigned long f = aura_spin_lock_irqsave(&g_ipc_lock);
    if (shmid < 0 || shmid >= SHM_MAX || !g_shm[shmid].used) {
        aura_spin_unlock_irqrestore(&g_ipc_lock, f);
        return -EINVAL;
    }
    if (cmd == IPC_RMID) {
        /* IPC_RMID：refs>0 只标记删除，最后 detach 回收。 */
        if (g_shm[shmid].refs > 0) {
            g_shm[shmid].deleted = true;
            aura_spin_unlock_irqrestore(&g_ipc_lock, f);
            return 0;
        }
        if (g_shm[shmid].addr) kfree(g_shm[shmid].addr);
        g_shm[shmid].used = false;
        aura_spin_unlock_irqrestore(&g_ipc_lock, f);
        return 0;
    }
    /* 其它控制命令未实现，返回 EINVAL。 */
    aura_spin_unlock_irqrestore(&g_ipc_lock, f);
    return -EINVAL;
}

/* ============================================================================
 * socket 族 —— AF_UNIX 子集：socket/bind/listen/connect/accept/send/recv。
 * bind 记路径到内存表；其它地址族返回 EAFNOSUPPORT。
 * ==========================================================================*/
#define SOCK_MAX      32
#define SOCK_FD_BASE  0x400000
#define SOCK_QLEN      8      /* 每监听者的待接受队列长度 */
#define AF_UNIX_       1
#define SOCK_STREAM_   1
#define SOCK_DGRAM_    2

enum sock_state { SS_FREE = 0, SS_CREATED, SS_BOUND, SS_LISTENING, SS_CONNECTED };

struct sock_obj {
    bool     used;
    int      state;
    int      family, type, protocol;
    char     path[128];                 /* bind 的路径（仅监听方） */
    /* 已连接时：本端读/写用的管道，及对端 */
    struct pipe_obj *rd;                /* 本端从中读（对端写） */
    struct pipe_obj *wr;                /* 本端写（对端读） */
    struct sock_obj *peer;
    /* 【半关闭】shutdown(fd, how) 的两个方向。
       原实现根本没有 shutdown：syscall 48 被错误地当成 send，于是
       shutdown(fd, SHUT_WR) 会去"从 how(=1) 这个地址发 a2 字节"——既不发 EOF，
       又把一个整数当地址解引用。没有这两个标志，TCP 式的"写完关方向、继续读"
       根本无法表达。 */
    bool     shut_rd, shut_wr;
    /* 监听方：待接受队列 */
    struct sock_obj *queue[SOCK_QLEN];
    int      qhead, qtail, qcount;
    uint32_t tag;                       /* 对外句柄编码 */
};

static struct sock_obj g_socks[SOCK_MAX];
static uint32_t g_sock_tag = 1;
/* 每个 fd 副本一份引用（创建即 1）；归零才真正销毁对象。 */
static int g_sock_refs[SOCK_MAX];


/* 以下查找/分配均要求调用方持 g_ipc_lock。 */
static struct sock_obj *sock_by_fd_locked(int fd) {
    if (fd < SOCK_FD_BASE) return NULL;
    uint32_t tag = (uint32_t)(fd - SOCK_FD_BASE);
    for (int i = 0; i < SOCK_MAX; i++)
        if (g_socks[i].used && g_socks[i].tag == tag) return &g_socks[i];
    return NULL;
}
static struct sock_obj *sock_by_path_locked(const char *p) {
    for (int i = 0; i < SOCK_MAX; i++)
        if (g_socks[i].used && g_socks[i].state == SS_LISTENING &&
            strcmp(g_socks[i].path, p) == 0) return &g_socks[i];
    return NULL;
}
static struct sock_obj *sock_alloc_locked(void) {
    for (int i = 0; i < SOCK_MAX; i++)
        if (!g_socks[i].used) {
            memset(&g_socks[i], 0, sizeof(g_socks[i]));
            g_socks[i].used = true;
            g_socks[i].state = SS_CREATED;
            g_socks[i].tag = g_sock_tag++;
            g_sock_refs[i] = 1;             /* 创建者的 fd 引用 */
            return &g_socks[i];
        }
    return NULL;
}
/* 造一对已连接 socket（底层两个单向管道）。调用方须持 g_ipc_lock。 */
static int sock_make_pair_locked(struct sock_obj *a, struct sock_obj *b) {
    uint32_t tr1 = 0, tw1 = 0, tr2 = 0, tw2 = 0;
    struct pipe_obj *p1 = sp_new_pipe_locked(&tr1, &tw1);   /* a→b */
    if (!p1) return -ENOMEM;
    struct pipe_obj *p2 = sp_new_pipe_locked(&tr2, &tw2);   /* b→a */
    if (!p2) { if (p1->buf) kfree(p1->buf); p1->used = false; return -ENOMEM; }
    a->wr = p1; a->rd = p2;
    b->wr = p2; b->rd = p1;
    a->peer = b; b->peer = a;
    a->state = SS_CONNECTED; b->state = SS_CONNECTED;
    return 0;
}

/* 真正销毁 socket 对象：释放两个方向的管道引用、断开对端、回收本槽。
   调用方须持 g_ipc_lock，且该对象引用计数已归零。 */
static void sock_release_locked(struct sock_obj *s) {
    /* 监听方：待接受队列里未取走的连接一并释放，客户端看到 EOF/EPIPE */
    if (s->state == SS_LISTENING) {
        for (int i = 0; i < s->qcount; i++) {
            int qi = (s->qhead + i) % SOCK_QLEN;
            struct sock_obj *q = s->queue[qi];
            s->queue[qi] = NULL;
            if (!q || !q->used) continue;
            if (q->peer && q->peer->peer == q) q->peer->peer = NULL;
            if (q->wr && q->wr->writers > 0) q->wr->writers--;
            if (q->rd && q->rd->readers > 0) q->rd->readers--;
            pipe_free_if_dead_locked(q->wr);
            pipe_free_if_dead_locked(q->rd);
            q->wr = q->rd = NULL;
            q->used = false;
            int qidx = (int)(q - g_socks);
            if (qidx >= 0 && qidx < SOCK_MAX) g_sock_refs[qidx] = 0;
        }
        s->qhead = s->qtail = 0;
        s->qcount = 0;
    }
    /* 断开对端指针，防悬垂 */
    if (s->peer && s->peer->peer == s) s->peer->peer = NULL;
    if (s->wr) { if (s->wr->writers > 0) s->wr->writers--; pipe_free_if_dead_locked(s->wr); }
    if (s->rd) { if (s->rd->readers > 0) s->rd->readers--; pipe_free_if_dead_locked(s->rd); }
    s->wr = s->rd = NULL;
    s->peer = NULL;
    int idx = (int)(s - g_socks);
    if (idx >= 0 && idx < SOCK_MAX) g_sock_refs[idx] = 0;
    s->used = false;
}

long ipc_socket(int domain, int type, int protocol) {
    if (!ipc_cap_gate(AURA_CAP_IPC)) return -EPERM;
    if (domain != AF_UNIX_) return -97;            /* EAFNOSUPPORT：只支持 AF_UNIX */
    if (type != SOCK_STREAM_ && type != SOCK_DGRAM_) return -EINVAL;
    unsigned long f = aura_spin_lock_irqsave(&g_ipc_lock);
    struct sock_obj *s = sock_alloc_locked();
    if (!s) {
        aura_spin_unlock_irqrestore(&g_ipc_lock, f);
        return -EMFILE;
    }
    s->family = domain; s->type = type; s->protocol = protocol;
    long fd = (long)(SOCK_FD_BASE + s->tag);
    aura_spin_unlock_irqrestore(&g_ipc_lock, f);
    return fd;
}

long ipc_bind(int fd, const void *addr, int addrlen) {
    (void)addrlen;
    if (!addr) return -EFAULT;
    /* sun_path 最长 108 字节；先拷进局部缓冲，持锁后不再碰用户指针。 */
    const char *path = (const char *)addr + 2;
    char pbuf[128];
    size_t n = 0;
    while (n < 108 && path[n]) { pbuf[n] = path[n]; n++; }
    if (n == 0 || n >= 108 || n >= sizeof(pbuf)) return -EINVAL;
    pbuf[n] = '\0';

    unsigned long f = aura_spin_lock_irqsave(&g_ipc_lock);
    struct sock_obj *s = sock_by_fd_locked(fd);
    if (!s) {
        aura_spin_unlock_irqrestore(&g_ipc_lock, f);
        return -EBADF;
    }
    if (s->state != SS_CREATED) {
        aura_spin_unlock_irqrestore(&g_ipc_lock, f);
        return -EINVAL;
    }
    if (sock_by_path_locked(pbuf)) {                /* EADDRINUSE */
        aura_spin_unlock_irqrestore(&g_ipc_lock, f);
        return -98;
    }
    memcpy(s->path, pbuf, n + 1);
    s->state = SS_BOUND;
    aura_spin_unlock_irqrestore(&g_ipc_lock, f);
    return 0;
}

long ipc_listen(int fd, int backlog) {
    (void)backlog;                                  /* 队列长度固定为 SOCK_QLEN */
    unsigned long f = aura_spin_lock_irqsave(&g_ipc_lock);
    struct sock_obj *s = sock_by_fd_locked(fd);
    if (!s) {
        aura_spin_unlock_irqrestore(&g_ipc_lock, f);
        return -EBADF;
    }
    if (s->state != SS_BOUND && s->state != SS_CREATED) {
        aura_spin_unlock_irqrestore(&g_ipc_lock, f);
        return -EINVAL;
    }
    s->state = SS_LISTENING;
    aura_spin_unlock_irqrestore(&g_ipc_lock, f);
    return 0;
}

#ifndef EISCONN
#define EISCONN 106
#endif
long ipc_connect(int fd, const void *addr, int addrlen) {
    (void)addrlen;
    if (!addr) return -EFAULT;
    /* 路径扫描上限 108 字节，并拷入有界局部缓冲。 */
    const char *p0 = (const char *)addr + 2;
    char pbuf[128];
    size_t n = 0;
    while (n < 108 && p0[n]) n++;
    if (n == 0 || n >= 108) return -EINVAL;
    for (size_t i = 0; i < n; i++) pbuf[i] = p0[i];
    pbuf[n] = '\0';

    unsigned long f = aura_spin_lock_irqsave(&g_ipc_lock);
    struct sock_obj *c = sock_by_fd_locked(fd);
    if (!c) {
        aura_spin_unlock_irqrestore(&g_ipc_lock, f);
        return -EBADF;
    }
    /* 【稳定性】已连接/在监听的对象不允许再次 connect: 原实现会对同一个 fd
       反复覆盖 c->wr/c->rd, 旧的一对内部管道无人释放 —— 每连一次泄漏两个
       16KB 缓冲和两个管道槽, 几十次后 socketpair/pipe 永久 ENOMEM。 */
    if (c->state == SS_CONNECTED || c->state == SS_LISTENING) {
        aura_spin_unlock_irqrestore(&g_ipc_lock, f);
        return -EISCONN;
    }
    struct sock_obj *l = sock_by_path_locked(pbuf);
    if (!l) {                                       /* 无监听者 */
        aura_spin_unlock_irqrestore(&g_ipc_lock, f);
        return -ENOENT;
    }
    /* 队列满返回 EAGAIN。 */
    if (l->qcount >= SOCK_QLEN) {
        aura_spin_unlock_irqrestore(&g_ipc_lock, f);
        return -EAGAIN;
    }

    struct sock_obj *sv = sock_alloc_locked();      /* 服务端那一半 */
    if (!sv) {
        aura_spin_unlock_irqrestore(&g_ipc_lock, f);
        return -EMFILE;
    }
    int r = sock_make_pair_locked(c, sv);
    if (r != 0) {
        sv->used = false;
        aura_spin_unlock_irqrestore(&g_ipc_lock, f);
        return r;
    }
    /* 入队等 accept */
    l->queue[l->qtail] = sv;
    l->qtail = (l->qtail + 1) % SOCK_QLEN;
    l->qcount++;
    aura_spin_unlock_irqrestore(&g_ipc_lock, f);
    ipc_wake_obj(l);                               /* 唤醒阻塞在 accept 的一方 */
    return 0;
}

long ipc_accept(int fd, void *addr, void *addrlen) {
    (void)addr; (void)addrlen;
    uint64_t deadline = 平台_取微秒() + 30ULL * 1000000ULL;
    for (;;) {
        unsigned long f = aura_spin_lock_irqsave(&g_ipc_lock);
        struct sock_obj *l = sock_by_fd_locked(fd);
        if (!l) {
            ipc_wait_end(NULL);
            aura_spin_unlock_irqrestore(&g_ipc_lock, f);
            return -EBADF;
        }
        if (l->state != SS_LISTENING) {
            ipc_wait_end(NULL);
            aura_spin_unlock_irqrestore(&g_ipc_lock, f);
            return -EINVAL;
        }
        if (l->qcount > 0) {
            struct sock_obj *sv = l->queue[l->qhead];
            l->qhead = (l->qhead + 1) % SOCK_QLEN;
            l->qcount--;
            long r = (long)(SOCK_FD_BASE + sv->tag);
            ipc_wait_end(NULL);
            aura_spin_unlock_irqrestore(&g_ipc_lock, f);
            return r;
        }
        ipc_wait_begin(l);
        aura_spin_unlock_irqrestore(&g_ipc_lock, f);
        if (ipc_wait_interrupted()) {
            ipc_wait_end(NULL);
            return -EINTR;
        }
        if (平台_取微秒() > deadline) {
            ipc_wait_end(NULL);
            return -EAGAIN;
        }
        sched_sleep(1);                            /* 新连接/close 会唤醒 */
    }
}

/* send/recv：已连接对上的读写（复用 pipe 的环形缓冲与 EPIPE/EOF 语义） */
long ipc_sock_send(int fd, const void *buf, uint64_t len) {
    unsigned long f = aura_spin_lock_irqsave(&g_ipc_lock);
    struct sock_obj *s = sock_by_fd_locked(fd);
    if (!s) {
        aura_spin_unlock_irqrestore(&g_ipc_lock, f);
        return -EBADF;
    }
    if (s->shut_wr) {                                /* 已 shutdown(SHUT_WR) */
        aura_spin_unlock_irqrestore(&g_ipc_lock, f);
        return -32;                                  /* EPIPE */
    }
    if (s->state != SS_CONNECTED || !s->wr) {       /* ENOTCONN */
        aura_spin_unlock_irqrestore(&g_ipc_lock, f);
        return -107;
    }
    if (!buf) {
        aura_spin_unlock_irqrestore(&g_ipc_lock, f);
        return -EFAULT;
    }
    int wr_fd = (int)(PIPE_FD_BASE + s->wr->tag_wr);
    aura_spin_unlock_irqrestore(&g_ipc_lock, f);
    return ipc_pipe_write(wr_fd, buf, len);
}
long ipc_sock_recv(int fd, void *buf, uint64_t len) {
    unsigned long f = aura_spin_lock_irqsave(&g_ipc_lock);
    struct sock_obj *s = sock_by_fd_locked(fd);
    if (!s) {
        aura_spin_unlock_irqrestore(&g_ipc_lock, f);
        return -EBADF;
    }
    if (s->shut_rd) {                                /* 已 shutdown(SHUT_RD) */
        aura_spin_unlock_irqrestore(&g_ipc_lock, f);
        return 0;                                    /* 读到 EOF */
    }
    if (s->state != SS_CONNECTED || !s->rd) {       /* ENOTCONN */
        aura_spin_unlock_irqrestore(&g_ipc_lock, f);
        return -107;
    }
    if (!buf) {
        aura_spin_unlock_irqrestore(&g_ipc_lock, f);
        return -EFAULT;
    }
    int rd_fd = (int)(PIPE_FD_BASE + s->rd->tag_rd);
    aura_spin_unlock_irqrestore(&g_ipc_lock, f);
    return ipc_pipe_read(rd_fd, buf, len);
}

/* 前向声明：ipc_sock_shutdown 在定义之前就要按 fd 放引用释放本端端点。
   在此之前它是隐式声明（返回值被当成 int），与下方 void 定义冲突 —— 在
   -Werror 的构建里直接失败，且隐式声明下调用约定靠运气。 */
void ipc_pipe_ref(int fd, int delta);

/* 【shutdown】how: 0=SHUT_RD（本端不再读，对端写得到 EPIPE）
        1=SHUT_WR（本端不再写，对端读得到 EOF）
        2=SHUT_RDWR
   实现方式与 Linux 语义对齐：把对应方向上的管道引用放掉 —— 半关闭的
   本质就是"这一端不再持有该方向的端点"，对端因此立即看到 EOF/EPIPE，
   而不是靠本端拒绝自己调用来假装。 */
long ipc_sock_shutdown(int fd, int how) {
    if (how < 0 || how > 2) return -22;              /* EINVAL */
    bool do_rd = (how == 0 || how == 2);
    bool do_wr = (how == 1 || how == 2);

    unsigned long f = aura_spin_lock_irqsave(&g_ipc_lock);
    struct sock_obj *s = sock_by_fd_locked(fd);
    if (!s) {
        aura_spin_unlock_irqrestore(&g_ipc_lock, f);
        return -EBADF;
    }
    if (s->state != SS_CONNECTED) {                  /* ENOTCONN */
        aura_spin_unlock_irqrestore(&g_ipc_lock, f);
        return -107;
    }
    if (do_rd) s->shut_rd = true;
    if (do_wr) s->shut_wr = true;
    /* 先摘指针再放引用：放引用可能释放管道对象，不能在锁内、也不能留悬垂指针 */
    struct pipe_obj *rp = s->rd, *wp = s->wr;
    int rd_fd = (do_rd && s->rd) ? (int)(PIPE_FD_BASE + s->rd->tag_rd) : -1;
    int wr_fd = (do_wr && s->wr) ? (int)(PIPE_FD_BASE + s->wr->tag_wr) : -1;
    if (do_rd) s->rd = NULL;
    if (do_wr) s->wr = NULL;
    aura_spin_unlock_irqrestore(&g_ipc_lock, f);

    if (rd_fd > 0) ipc_pipe_ref(rd_fd, -1);
    if (wr_fd > 0) ipc_pipe_ref(wr_fd, -1);
    /* 半关闭必须立刻叫醒对端：否则对方阻塞在 read/write 上一觉不醒，
       看不到 EOF/EPIPE（ipc_wake_obj 只比较指针、不解引用，传已释放对象也安全）。 */
    ipc_wake_obj(rp);
    ipc_wake_obj(wp);
    return 0;
}
int ipc_is_socketfd(int fd) {
    unsigned long f = aura_spin_lock_irqsave(&g_ipc_lock);
    int r = sock_by_fd_locked(fd) ? 1 : 0;
    aura_spin_unlock_irqrestore(&g_ipc_lock, f);
    return r;
}

/* 引用计数即 readers/writers：dup 副本各占一份，归零才销毁。 */
void ipc_pipe_ref(int fd, int delta) {
    if (fd < PIPE_FD_BASE) return;
    unsigned long f = aura_spin_lock_irqsave(&g_ipc_lock);
    struct pipe_obj *p = pipe_by_fd_locked(fd);
    if (p) {
        int *cnt = pipe_is_read_end(fd, p) ? &p->readers : &p->writers;
        *cnt += delta;
        if (*cnt < 0) *cnt = 0;
        pipe_free_if_dead_locked(p);
    }
    aura_spin_unlock_irqrestore(&g_ipc_lock, f);
}
void ipc_sock_ref(int fd, int delta) {
    unsigned long f = aura_spin_lock_irqsave(&g_ipc_lock);
    if (fd >= SP_FD_BASE && fd < SOCK_FD_BASE) {     /* socketpair 端 */
        uint32_t tag = (uint32_t)(fd - SP_FD_BASE);
        for (int i = 0; i < SP_SLOTS; i++) {
            if (!g_sp[i].used) continue;
            if (g_sp[i].fa == tag) {
                if (delta > 0) g_sp[i].fa_refs += delta;
                else for (int k = 0; k < -delta; k++) sp_release_end_locked(i, 1);
                break;
            }
            if (g_sp[i].fb == tag) {
                if (delta > 0) g_sp[i].fb_refs += delta;
                else for (int k = 0; k < -delta; k++) sp_release_end_locked(i, 0);
                break;
            }
        }
    } else {
        struct sock_obj *s = sock_by_fd_locked(fd);
        if (s) {
            int idx = (int)(s - g_socks);
            if (idx >= 0 && idx < SOCK_MAX) {
                if (delta > 0) g_sock_refs[idx] += delta;
                else if (g_sock_refs[idx] > 1) g_sock_refs[idx]--;
                else if (g_sock_refs[idx] == 1) sock_release_locked(s);
            }
        }
    }
    aura_spin_unlock_irqrestore(&g_ipc_lock, f);
}

/* ---- dup / dup2：重定向表 + 引用计数；表满返回 EMFILE ---- */
#define DUP_SLOTS 64
struct dup_entry {
    bool     used;
    int      fd;        /* 复制出来的句柄（对外） */
    int      origin;    /* 它指向的原始句柄 */
};
static struct dup_entry g_dup[DUP_SLOTS];

/* 解析 dup 句柄为原始 fd；只跟随一层。 */
int ipc_resolve_fd(int fd) {
    unsigned long f = aura_spin_lock_irqsave(&g_dup_lock);
    int origin = fd;
    for (int i = 0; i < DUP_SLOTS; i++)
        if (g_dup[i].used && g_dup[i].fd == fd) { origin = g_dup[i].origin; break; }
    aura_spin_unlock_irqrestore(&g_dup_lock, f);
    return origin;
}
/* 调用方须持 g_dup_lock。 */
static struct dup_entry *dup_alloc_locked(void) {
    for (int i = 0; i < DUP_SLOTS; i++)
        if (!g_dup[i].used) return &g_dup[i];
    return NULL;
}
/* 找到并释放 fd 的 dup 登记，返回其 origin；无登记返回 -1。 */
static int dup_take(int fd) {
    unsigned long f = aura_spin_lock_irqsave(&g_dup_lock);
    int origin = -1;
    for (int i = 0; i < DUP_SLOTS; i++)
        if (g_dup[i].used && g_dup[i].fd == fd) {
            origin = g_dup[i].origin;
            g_dup[i].used = false;
            break;
        }
    aura_spin_unlock_irqrestore(&g_dup_lock, f);
    return origin;
}

/* dup 句柄取 0x500000 段，不与真实句柄撞号。 */
#define DUP_FD_BASE 0x500000
static uint32_t g_dup_next = 1;

/* 内部：为 origin 造一个复制句柄 */
static int dup_make(int origin) {
    unsigned long f = aura_spin_lock_irqsave(&g_dup_lock);
    struct dup_entry *e = dup_alloc_locked();
    if (!e) {
        aura_spin_unlock_irqrestore(&g_dup_lock, f);
        return -EMFILE;
    }
    e->used = true;
    e->origin = origin;
    e->fd = (int)(DUP_FD_BASE + g_dup_next++);
    int fd = e->fd;
    aura_spin_unlock_irqrestore(&g_dup_lock, f);
    /* 对象引用计数 +1；各自取自己的表锁，勿在 g_dup_lock 内嵌套。 */
    { extern void ev_ref(int fd, int delta); ev_ref(origin, +1); }
    { extern void ipc_pipe_ref(int fd, int delta); ipc_pipe_ref(origin, +1); }
    { extern void ipc_sock_ref(int fd, int delta); ipc_sock_ref(origin, +1); }
    return fd;
}

int ipc_is_dupfd(int fd) {
    unsigned long f = aura_spin_lock_irqsave(&g_dup_lock);
    int r = 0;
    for (int i = 0; i < DUP_SLOTS; i++)
        if (g_dup[i].used && g_dup[i].fd == fd) { r = 1; break; }
    aura_spin_unlock_irqrestore(&g_dup_lock, f);
    return r;
}

/* dup(oldfd) */
int ipc_dup(int oldfd) {
    if (oldfd < 0) return -EBADF;
    int origin = ipc_resolve_fd(oldfd);
    /* 只接受事件/管道/socket 类 fd；VFS fd 返回 ENOSYS。 */
    { extern int ev_is_evfd(int); extern int ipc_is_pipefd(int);
      extern int ipc_is_sockfd(int); extern int ipc_is_socketfd(int);
      if (!ev_is_evfd(origin) && !ipc_is_pipefd(origin) &&
          !ipc_is_sockfd(origin) && !ipc_is_socketfd(origin)) {
          if (origin >= 0 && origin < 256) return -38;   /* VFS fd：ENOSYS（见说明） */
          return -EBADF;
      } }
    return dup_make(origin);
}

/* dup2：newfd 登记为重定向到 origin，保留 newfd 数值。 */
int ipc_dup2(int oldfd, int newfd) {
    if (oldfd < 0 || newfd < 0) return -EBADF;
    int origin = ipc_resolve_fd(oldfd);
    if (oldfd == newfd) {
        /* Linux：相等时只做有效性检查（不关闭） */
        { extern int ev_is_evfd(int); extern int ipc_is_pipefd(int);
          extern int ipc_is_sockfd(int); extern int ipc_is_socketfd(int);
          return (ev_is_evfd(origin) || ipc_is_pipefd(origin) ||
                  ipc_is_sockfd(origin) || ipc_is_socketfd(origin)) ? newfd : -EBADF; }
    }
    /* ① 关掉 newfd（若已开且属于本文件管辖的段）。
       origin==newfd（oldfd 是指向 newfd 的 dup 句柄）时不得关：那是源对象本身，
       关掉后新句柄将指向已释放对象。事件 fd 也必须走到这里，否则旧事件槽泄漏。 */
    if (origin != newfd) {
        int dup_origin = dup_take(newfd);
        if (dup_origin >= 0) {
            /* 它本身就是个 dup 句柄：释放该登记并减引用 */
            { extern void ev_ref(int,int); extern void ipc_pipe_ref(int,int); extern void ipc_sock_ref(int,int);
              ev_ref(dup_origin, -1); ipc_pipe_ref(dup_origin, -1); ipc_sock_ref(dup_origin, -1); }
        } else {
            extern int ev_is_evfd(int); extern long ev_close(int);
            extern int ipc_is_pipefd(int); extern int ipc_is_sockfd(int); extern int ipc_is_socketfd(int);
            extern long ipc_pipe_close(int); extern long ipc_sock_close(int); extern long ipc_socket_close(int);
            if (ev_is_evfd(newfd))      ev_close(newfd);
            else if (ipc_is_pipefd(newfd))   ipc_pipe_close(newfd);
            else if (ipc_is_sockfd(newfd))   ipc_sock_close(newfd);
            else if (ipc_is_socketfd(newfd)) ipc_socket_close(newfd);
        }
    }
    /* ② 登记 newfd 指向 origin，保留 newfd 数值。 */
    {
        unsigned long f = aura_spin_lock_irqsave(&g_dup_lock);
        struct dup_entry *e = dup_alloc_locked();
        if (!e) {
            aura_spin_unlock_irqrestore(&g_dup_lock, f);
            return -EMFILE;
        }
        e->used = true;
        e->origin = origin;
        e->fd = newfd;                     /* 关键：用调用方指定的号 */
        aura_spin_unlock_irqrestore(&g_dup_lock, f);
        { extern int ev_is_evfd(int); extern int ipc_is_pipefd(int);
          extern int ipc_is_sockfd(int); extern int ipc_is_socketfd(int);
          /* 只对"本文件管辖的对象"维护引用计数；VFS fd 不做（见 ipc_dup 说明） */
          if (ev_is_evfd(origin) || ipc_is_pipefd(origin) ||
              ipc_is_sockfd(origin) || ipc_is_socketfd(origin)) {
              extern void ev_ref(int,int); extern void ipc_pipe_ref(int,int); extern void ipc_sock_ref(int,int);
              ev_ref(origin, +1); ipc_pipe_ref(origin, +1); ipc_sock_ref(origin, +1);
          } }
    }
    return newfd;                          /* 按 Linux 语义返回 newfd */
}

/* close 一个 dup 句柄：释放登记并减引用 */
int ipc_dup_close(int fd) {
    int origin = dup_take(fd);
    if (origin < 0) return -EBADF;
    { extern void ev_ref(int,int); extern void ipc_pipe_ref(int,int); extern void ipc_sock_ref(int,int);
      ev_ref(origin, -1); ipc_pipe_ref(origin, -1); ipc_sock_ref(origin, -1); }
    return 0;
}

long ipc_socket_close(int fd) {
    unsigned long f = aura_spin_lock_irqsave(&g_ipc_lock);
    struct sock_obj *s = sock_by_fd_locked(fd);
    if (!s) {
        aura_spin_unlock_irqrestore(&g_ipc_lock, f);
        return -EBADF;
    }
    int idx = (int)(s - g_socks);
    if (idx < 0 || idx >= SOCK_MAX) {
        aura_spin_unlock_irqrestore(&g_ipc_lock, f);
        return -EBADF;
    }
    struct pipe_obj *rp = s->rd, *wp = s->wr;
    int closed = 0;
    if (g_sock_refs[idx] > 1) g_sock_refs[idx]--;    /* 还有 dup 副本：只减引用 */
    else { sock_release_locked(s); closed = 1; }
    aura_spin_unlock_irqrestore(&g_ipc_lock, f);
    if (closed) {
        ipc_wake_obj(s);                             /* accept 等待者 */
        ipc_wake_obj(rp);                            /* 读/写阻塞者看到 EOF/EPIPE */
        ipc_wake_obj(wp);
    }
    return 0;
}
int ipc_socket_ready(int fd) {
    unsigned long f = aura_spin_lock_irqsave(&g_ipc_lock);
    struct sock_obj *s = sock_by_fd_locked(fd);
    int r = 0;
    if (s) {
        if (s->state == SS_LISTENING) r = s->qcount > 0;    /* 有连接可 accept */
        else if (s->state == SS_CONNECTED && s->rd) r = pipe_avail(s->rd) > 0;
    }
    aura_spin_unlock_irqrestore(&g_ipc_lock, f);
    return r;
}



/* ================= §4 信号层（原 信号层.c） ================= */

/* ============================================================================
 * §4 信号层 —— rt_sigaction / rt_sigprocmask / kill / rt_sigreturn。
 * 投递使用专用信号栈；ring0 下带 handler 的信号无法正确投递，返回 ENOSYS。
 * ==========================================================================*/


extern uint32_t sched_current_tid(void);
extern uint64_t 平台_取微秒(void);

/* 信号号（常用的） */
#define SIGHUP   1
#define SIGINT   2
#define SIGQUIT  3
#define SIGILL   4
#define SIGTRAP  5
#define SIGABRT  6
#define SIGBUS   7
#define SIGFPE   8
#define SIGUSR1 10
#define SIGSEGV 11
#define SIGUSR2 12
#define SIGPIPE 13
#define SIGALRM 14
#define SIGCHLD 17
#define SIGCONT 18
#define SIGSTOP 19
#define SIGTSTP 20
#define SIGTTIN 21
#define SIGTTOU 22
#define SIGWINCH 28

#define NSIG 64

/* 用户 RSP 读写钩子：两个 syscall 入口帧布局不同。 */
extern void (*g_sig_get_rsp)(uint64_t *regs, uint64_t *out);
extern void (*g_sig_set_rsp)(uint64_t *regs, uint64_t v);

/* sigaction 标志 */
#define SA_SIGINFO   0x00000004
#define SA_RESTORER  0x04000000
#define SA_RESTART   0x10000000
#define SA_ONSTACK   0x08000000

/* struct sigaction 布局：handler@0、flags@8、restorer@16、mask@24。 */
#define SA_OFF_HANDLER  0
#define SA_OFF_FLAGS    8
#define SA_OFF_RESTORER 16
#define SA_OFF_MASK     24

/* 特殊 handler 值（Linux 同值） */
#define SIG_DFL  0UL
#define SIG_IGN  1UL

/* ---- 每任务信号状态 ---- */
#define SIG_TASK_SLOTS 32

struct sig_task {
    uint32_t tid;                 /* 0 = 空槽 */
    uint64_t handler[NSIG];       /* 0 = SIG_DFL, 1 = SIG_IGN, 其它 = 用户地址 */
    uint64_t flags[NSIG];
    uint64_t mask[NSIG];          /* 每个 handler 的额外屏蔽集 */
    uint64_t blocked;             /* 阻塞掩码（位图，NSIG 位） */
    uint64_t pending;             /* 待处理信号（位图） */
    uint64_t restorer;            /* 最近一次注册的 restorer（Linux 用它作为返回蹦床） */
};

static struct sig_task g_sig[SIG_TASK_SLOTS];

/* 槽满时按"tid 已不在生命周期"淘汰。原实现只分配不回收：跑满 32 个用过
   信号的进程后，sigaction/sigprocmask/kill 一律返回 -ENOSYS。
   退出时的显式清理由 wait4 回收处调用 sig_task_release；本函数兜住未被
   wait 的任务，只淘汰死 tid，活任务的槽一律不动。调用方须持 g_sig_lock。 */
static struct sig_task *sig_reap_dead_locked(uint32_t except_tid) {
    for (int i = 0; i < SIG_TASK_SLOTS; i++) {
        uint32_t t = g_sig[i].tid;
        if (t == 0 || t == except_tid) continue;
        if (!sched_task_exists(t)) {
            memset(&g_sig[i], 0, sizeof(g_sig[i]));
            return &g_sig[i];
        }
    }
    return NULL;
}

/* 按 tid 释放信号状态；供 wait4 回收子进程时调用。 */
static void sig_task_release(uint32_t tid) {
    if (!tid) return;
    unsigned long f = aura_spin_lock_irqsave(&g_sig_lock);
    for (int i = 0; i < SIG_TASK_SLOTS; i++)
        if (g_sig[i].tid == tid) { memset(&g_sig[i], 0, sizeof(g_sig[i])); break; }
    aura_spin_unlock_irqrestore(&g_sig_lock, f);
}

/* 调用方须持 g_sig_lock。 */
static struct sig_task *sig_of_locked(uint32_t tid, bool create) {
    for (int i = 0; i < SIG_TASK_SLOTS; i++)
        if (g_sig[i].tid == tid) return &g_sig[i];
    if (!create) return NULL;
    for (int i = 0; i < SIG_TASK_SLOTS; i++) {
        if (g_sig[i].tid == 0) {
            memset(&g_sig[i], 0, sizeof(g_sig[i]));
            g_sig[i].tid = tid ? tid : 1u;
            return &g_sig[i];
        }
    }
    /* 槽满：先淘汰死任务的槽，实在满才如实失败。 */
    struct sig_task *r = sig_reap_dead_locked(tid);
    if (r) { r->tid = tid ? tid : 1u; return r; }
    return NULL;
}

/* 专用信号栈：16KB@160MB，避免覆盖应用栈；惰性建立映射。 */
#define SIGSTACK_BASE  0x0A000000UL      /* 160MB，远离应用区(24~56MB)、栈(128MB)、堆(192MB) */
#define SIGSTACK_SIZE  0x4000UL          /* 16KB */
static unsigned char *g_sigstack = NULL;  /* 惰性映射 */

extern void *page_alloc_contig(size_t bytes);
extern int   map_page_4k(uint64_t virt, uint64_t phys);

static int sigstack_ensure(void) {
    if (g_sigstack) return 0;
    /* 4 页：16KB */
    void *p = page_alloc_contig(SIGSTACK_SIZE);
    if (!p) return -1;
    /* 恒等映射下该区（160MB）可能尚未映射 —— 逐页建立 4K 映射 */
    for (uint64_t off = 0; off < SIGSTACK_SIZE; off += 4096) {
        if (map_page_4k(SIGSTACK_BASE + off, (uint64_t)(uintptr_t)p + off) != 0)
            return -1;
    }
    memset((void *)SIGSTACK_BASE, 0, SIGSTACK_SIZE);
    g_sigstack = (unsigned char *)(uintptr_t)SIGSTACK_BASE;
    return 0;
}

/* 返回蹦床：mov $15,%eax; syscall，handler ret 后回 rt_sigreturn。 */

/* 蹦床机器码：mov $15,%eax; syscall; hlt; jmp $-2 */
static const unsigned char g_tramp_code[] = {
    0xB8, 15, 0x00, 0x00, 0x00,   /* mov $15, %eax */
    0x0F, 0x05,                   /* syscall       */
    0xF4,                         /* hlt           */
    0xEB, 0xFD                    /* jmp -3        */
};

/* 保存的寄存器上下文（顺序要和我们构造/恢复时严格一致） */
struct sig_saved {
    uint64_t magic;      /* 魔数：校验帧确实是我们构造的（防止用户伪造帧） */
    uint64_t rip;
    uint64_t rsp;
    uint64_t rflags;
    uint64_t rax, rbx, rcx, rdx, rsi, rdi, rbp;
    uint64_t r8, r9, r10, r11, r12, r13, r14, r15;
    uint64_t signo;
    uint64_t saved_mask;
};

#define SIGFRAME_MAGIC 0x53494746524D3031ULL   /* "SIGFRM01" */

/* ---- rt_sigaction ---- */
long sg_sigaction(int sig, const void *act, void *oldact, unsigned long sigsetsize) {
    (void)sigsetsize;
    if (sig <= 0 || sig >= NSIG) return -EINVAL;
    if (sig == SIGKILL || sig == SIGSTOP) return -EINVAL;   /* 不可捕获 */
    if (sig == 32 || sig == 33) return -EINVAL;             /* glibc 内部保留 */

    /* 先在锁外取完用户内存，持锁期间不碰用户指针。 */
    uint64_t want = 0, want_flags = 0, rst = 0, want_mask = 0;
    if (act) {
        const unsigned char *a = (const unsigned char *)act;
        want       = *(const uint64_t *)(a + SA_OFF_HANDLER);
        want_flags = *(const uint64_t *)(a + SA_OFF_FLAGS);
        rst        = *(const uint64_t *)(a + SA_OFF_RESTORER);
        want_mask  = *(const uint64_t *)(a + SA_OFF_MASK);
        /* handler 投递在 ring0 下无法正确恢复 RSP，如实返回 ENOSYS；
           SIG_DFL/SIG_IGN 不受影响。 */
        if (want != SIG_DFL && want != SIG_IGN) return -ENOSYS;
    }

    uint32_t tid = sched_current_tid();
    uint64_t oh = 0, of = 0, orst = 0, om = 0;
    unsigned long f = aura_spin_lock_irqsave(&g_sig_lock);
    struct sig_task *s = sig_of_locked(tid, true);
    if (!s) {                                /* 状态槽满：如实失败 */
        aura_spin_unlock_irqrestore(&g_sig_lock, f);
        return -ENOSYS;
    }
    if (oldact) {
        oh = s->handler[sig]; of = s->flags[sig];
        orst = s->restorer;   om = s->mask[sig];
    }
    if (act) {
        s->handler[sig] = want;
        s->flags[sig]   = want_flags;
        if (rst) s->restorer = rst;
        s->mask[sig]    = want_mask;
    }
    aura_spin_unlock_irqrestore(&g_sig_lock, f);

    if (oldact) {
        unsigned char *o = (unsigned char *)oldact;
        *(uint64_t *)(o + SA_OFF_HANDLER)  = oh;
        *(uint64_t *)(o + SA_OFF_FLAGS)    = of;
        *(uint64_t *)(o + SA_OFF_RESTORER) = orst;
        *(uint64_t *)(o + SA_OFF_MASK)     = om;
    }
    return 0;
}

/* ---- rt_sigprocmask ---- */
#define SIG_BLOCK   0
#define SIG_UNBLOCK 1
#define SIG_SETMASK 2

long sg_sigprocmask(int how, const void *set, void *oldset, unsigned long sigsetsize) {
    (void)sigsetsize;
    uint64_t v = 0;
    if (set) {
        v = *(const uint64_t *)set;      /* 锁外取用户数据 */
        /* SIGKILL/SIGSTOP 不可屏蔽（Linux 语义） */
        v &= ~((1ULL << SIGKILL) | (1ULL << SIGSTOP));
        if (how != SIG_BLOCK && how != SIG_UNBLOCK && how != SIG_SETMASK) return -EINVAL;
    }
    uint32_t tid = sched_current_tid();
    uint64_t old = 0;
    unsigned long f = aura_spin_lock_irqsave(&g_sig_lock);
    struct sig_task *s = sig_of_locked(tid, true);
    if (!s) {
        aura_spin_unlock_irqrestore(&g_sig_lock, f);
        return -ENOSYS;
    }
    old = s->blocked;
    if (set) {
        if (how == SIG_BLOCK)        s->blocked |= v;
        else if (how == SIG_UNBLOCK) s->blocked &= ~v;
        else                         s->blocked = v;
    }
    aura_spin_unlock_irqrestore(&g_sig_lock, f);
    if (oldset) *(uint64_t *)oldset = old;
    return 0;
}

/* ---- 投递登记：SIG_IGN 丢弃，SIG_DFL 按默认动作，其余置 pending ---- */
/* pm_kill 返回类型须与定义一致（long），否则跨 TU 原型冲突。 */
extern long pm_kill(long pid, long sig);
extern int sched_task_exists(uint32_t tid);

int sg_raise_pending(uint32_t tid, int sig) {
    if (sig <= 0 || sig >= NSIG) return -EINVAL;
    unsigned long f = aura_spin_lock_irqsave(&g_sig_lock);
    struct sig_task *s = sig_of_locked(tid, true);
    if (s) s->pending |= (1ULL << sig);
    aura_spin_unlock_irqrestore(&g_sig_lock, f);
    return s ? 0 : -ENOSYS;
}

/* 取下一个可投递的信号号（未被阻塞且 pending）；0 = 无 */
static int next_deliverable(struct sig_task *s) {
    uint64_t ready = s->pending & ~s->blocked;
    for (int sig = 1; sig < NSIG; sig++) {
        if (ready & (1ULL << sig)) {
            /* SIGKILL/SIGSTOP 不可捕获但必须照常投递。 */
            return sig;
        }
    }
    return 0;
}

/* 投递执行：syscall 返回前改 RIP/RSP 与寄存器；返回已投递的信号号。 */
/* regs[] 依次为 rax,rbx,rcx,rdx,rsi,rdi,rbp,r8..r15；入口栈顶为 RIP/CS/RFLAGS。 */
#define R_RAX 0
#define R_RBX 1
#define R_RCX 2
#define R_RDX 3
#define R_RSI 4
#define R_RDI 5
#define R_RBP 6
#define R_R8  7
#define R_R9  8
#define R_R10 9
#define R_R11 10
#define R_R12 11
#define R_R13 12
#define R_R14 13
#define R_R15 14

/* ctx: regs 指针；rip_slot: RIP 槽指针；user_rsp: 被中断时的用户 RSP */
long sg_deliver_pending(uint64_t *regs, uint64_t *rip_slot, uint64_t user_rsp) {
    uint32_t tid = sched_current_tid();
    uint64_t h, saved_mask, extra_mask;
    int sig;

    unsigned long lk = aura_spin_lock_irqsave(&g_sig_lock);
    struct sig_task *s = sig_of_locked(tid, false);
    if (!s) {
        aura_spin_unlock_irqrestore(&g_sig_lock, lk);
        return 0;
    }
    sig = next_deliverable(s);
    if (!sig) {
        aura_spin_unlock_irqrestore(&g_sig_lock, lk);
        return 0;
    }

    h = s->handler[sig];
    if (h == SIG_IGN) {                               /* 忽略：消费 pending */
        s->pending &= ~(1ULL << sig);
        aura_spin_unlock_irqrestore(&g_sig_lock, lk);
        return sig;
    }
    if (h == SIG_DFL) {
        s->pending &= ~(1ULL << sig);
        aura_spin_unlock_irqrestore(&g_sig_lock, lk);
        /* 默认动作：仅终止；SIGCHLD/SIGCONT/SIGWINCH 忽略。 */
        if (sig == SIGCHLD || sig == SIGCONT || sig == SIGWINCH) return sig;
        extern void aura_prog_exit(void);
        extern int  g_app_crashed;
        g_app_crashed = 1;
        aura_prog_exit();                            /* 长跳回加载器，不返回 */
        return sig;
    }

    saved_mask = s->blocked;
    extra_mask = s->mask[sig];
    aura_spin_unlock_irqrestore(&g_sig_lock, lk);

    /* 有 handler：先在专用信号栈上构造帧。栈不可用时保留 pending，
       下次 syscall 边界重试，不能先清位造成信号永久丢失。 */
    if (sigstack_ensure() != 0) return 0;

    /* 消费 pending 并屏蔽执行期信号（此时才真正确定本次投递）。 */
    lk = aura_spin_lock_irqsave(&g_sig_lock);
    s = sig_of_locked(tid, false);
    if (!s) {
        aura_spin_unlock_irqrestore(&g_sig_lock, lk);
        return 0;
    }
    s->pending &= ~(1ULL << sig);
    s->blocked |= (1ULL << sig) | extra_mask;
    aura_spin_unlock_irqrestore(&g_sig_lock, lk);

    /* 蹦床放在信号栈顶部（用户可执行该区） */
    uint64_t tramp = SIGSTACK_BASE + SIGSTACK_SIZE - sizeof(g_tramp_code);
    memcpy((void *)(uintptr_t)tramp, g_tramp_code, sizeof(g_tramp_code));

    /* 帧放在蹦床下面，16 字节对齐（System V ABI 要求） */
    uint64_t frame_top = (tramp - sizeof(struct sig_saved)) & ~0xFULL;
    struct sig_saved *f = (struct sig_saved *)(uintptr_t)frame_top;
    f->magic   = SIGFRAME_MAGIC;
    f->rip     = *rip_slot;
    f->rsp     = user_rsp;
    /* RFLAGS 在 CPU 压入帧中（user_rsp 处），不在 regs[]，防越界读。 */
    f->rflags  = user_rsp ? *(const uint64_t *)(uintptr_t)user_rsp : 0;
    (void)R_R15;      /* R_R15 在下面恢复时用到，这里显式引用避免误判未使用 */
    f->rax = regs[R_RAX]; f->rbx = regs[R_RBX]; f->rcx = regs[R_RCX];
    f->rdx = regs[R_RDX]; f->rsi = regs[R_RSI]; f->rdi = regs[R_RDI];
    f->rbp = regs[R_RBP];
    f->r8 = regs[R_R8]; f->r9 = regs[R_R9]; f->r10 = regs[R_R10];
    f->r11 = regs[R_R11]; f->r12 = regs[R_R12]; f->r13 = regs[R_R13];
    f->r14 = regs[R_R14]; f->r15 = regs[R_R15];
    f->signo = (uint64_t)sig;
    f->saved_mask = saved_mask;

    /* 改用户上下文：跳 handler，栈指向帧；返回地址 = 蹦床 */
    *rip_slot = h;
    regs[R_RDI] = (uint64_t)sig;        /* handler(sig) */
    regs[R_RSI] = 0; regs[R_RDX] = 0;
    /* 返回地址放在帧下方：handler ret 后 RSP 恰为 frame_top。 */
    uint64_t *ret_slot = (uint64_t *)(uintptr_t)(frame_top - sizeof(uint64_t));
    *ret_slot = tramp;
    if (g_sig_set_rsp) g_sig_set_rsp(regs, frame_top - sizeof(uint64_t));
    return sig;
}

/* 用户 RSP 钩子：入口帧布局不同，由调用方提供。 */
void (*g_sig_get_rsp)(uint64_t *regs, uint64_t *out) = 0;
void (*g_sig_set_rsp)(uint64_t *regs, uint64_t v) = 0;

void sg_set_rsp_hooks(void (*getter)(uint64_t *, uint64_t *),
                      void (*setter)(uint64_t *, uint64_t)) {
    g_sig_get_rsp = getter;
    g_sig_set_rsp = setter;
}

/* ---- rt_sigreturn：从信号帧恢复上下文，校验魔数 ---- */
long sg_sigreturn(uint64_t *regs, uint64_t *rip_slot) {
    /* 从当前用户 RSP 取帧地址（经调用方钩子，因入口帧布局不同） */
    uint64_t sp = 0;
    if (g_sig_get_rsp) g_sig_get_rsp(regs, &sp);
    struct sig_saved *f = (struct sig_saved *)(uintptr_t)sp;
    if (!f || f->magic != SIGFRAME_MAGIC) {
        /* 魔数不符：拒绝恢复（用户伪造/栈被破坏）。不跳转，直接返回 EINVAL。 */
        return -EINVAL;
    }
    /* 用户栈帧整份快照到内核栈，锁内不再碰用户指针。 */
    struct sig_saved snap = *f;

    uint32_t tid = sched_current_tid();
    unsigned long lk = aura_spin_lock_irqsave(&g_sig_lock);
    struct sig_task *s = sig_of_locked(tid, false);
    if (s) s->blocked = snap.saved_mask;
    aura_spin_unlock_irqrestore(&g_sig_lock, lk);

    *rip_slot = snap.rip;
    regs[R_RAX] = snap.rax; regs[R_RBX] = snap.rbx; regs[R_RCX] = snap.rcx;
    regs[R_RDX] = snap.rdx; regs[R_RSI] = snap.rsi; regs[R_RDI] = snap.rdi;
    regs[R_RBP] = snap.rbp;
    regs[R_R8] = snap.r8; regs[R_R9] = snap.r9; regs[R_R10] = snap.r10;
    regs[R_R11] = snap.r11; regs[R_R12] = snap.r12; regs[R_R13] = snap.r13;
    regs[R_R14] = snap.r14; regs[R_R15] = snap.r15;
    if (g_sig_set_rsp) g_sig_set_rsp(regs, snap.rsp);
    return 0;
}

/* ---- 诊断查询 ---- */
int sg_handler_of(uint32_t tid, int sig, uint64_t *out) {
    if (sig <= 0 || sig >= NSIG) return -1;
    unsigned long f = aura_spin_lock_irqsave(&g_sig_lock);
    struct sig_task *s = sig_of_locked(tid, false);
    uint64_t h = s ? s->handler[sig] : 0;
    int r = s ? 0 : -1;
    aura_spin_unlock_irqrestore(&g_sig_lock, f);
    if (r == 0 && out) *out = h;
    return r;
}
int sg_pending_of(uint32_t tid) {
    unsigned long f = aura_spin_lock_irqsave(&g_sig_lock);
    struct sig_task *s = sig_of_locked(tid, false);
    int pending = s ? (int)s->pending : 0;
    aura_spin_unlock_irqrestore(&g_sig_lock, f);
    return pending;
}

/* 阻塞等待用：pending 中有未被屏蔽的信号才应打断等待（EINTR）。 */
int sg_pending_interrupt(uint32_t tid) {
    unsigned long f = aura_spin_lock_irqsave(&g_sig_lock);
    struct sig_task *s = sig_of_locked(tid, false);
    int r = s ? ((s->pending & ~s->blocked) != 0) : 0;
    aura_spin_unlock_irqrestore(&g_sig_lock, f);
    return r;
}

/* ===== 调度器平台适配层（Aura调度引擎 是纯通用调度器，不反向依赖内核） =====
   Aura调度引擎 只通过 平台_* 弱钩子表达意图；"本内核怎么实现"一律落在兑卦。
   Aura调度引擎 可原样搬到桌面/服务器/裸机/RTOS 宿主，换宿主只替换本层。 */

/* 地址空间切换：mm_root=0 表示平台默认（内核）地址空间。
   必须在 arch_ctx_switch 之前完成；此处保留 CR3 与"当前根"比较以避免无谓刷新。 */
void 平台_切页表(uint64_t mm_root) {
    uint64_t kern = pt_kernel_pml4_phys();
    if (!kern) kern = pt_kernel_root();          /* 尚未记录 ⇒ 当前即内核主页表 */
    uint64_t want = mm_root ? mm_root : kern;
    if (want && want != pt_kernel_root()) pt_switch(want);
}

/* 物理内存统计：调度器只做展示，不直接访问页管理器。 */
extern unsigned long nr_total_pages(void);
extern unsigned long nr_free_pages(void);
extern uint64_t highmem_total_bytes(void);
extern uint64_t highmem_free_bytes(void);

uint64_t 平台_内存总(void) {
    return (uint64_t)nr_total_pages() * 4096ULL + highmem_total_bytes();
}
uint64_t 平台_内存余(void) {
    return (uint64_t)nr_free_pages() * 4096ULL + highmem_free_bytes();
}

/* 新任务默认能力：内核/可信任务持全部能力。调度器只把它当不透明整数存取，
   不认识任何能力位；受限集由创建方经 sched_add_task_caps 显式指定。 */
uint64_t 平台_默认能力(void) { return (uint64_t)AURA_CAP_FULL; }

/* ===== 以下三项不属于调度语义，从 Aura调度引擎 迁至本文件（调用方接口保持不变） ===== */
/* 内存统计（供 文件系统模块 文件系统 / 显示顶栏 / 桌面 使用） */
uint64_t mem_get_total_bytes(void) { return 平台_内存总(); }
uint64_t mem_get_free_bytes(void)  { return 平台_内存余(); }
/* 系统运行时长（毫秒）：直接用平台时间源的真实经过时间，不靠 tick 拍数估算。 */
uint64_t sys_uptime_ms(void) {
    extern uint64_t 平台_取微秒(void);
    return 平台_取微秒() / 1000;
}

/* ===== 进程元数据旁表（原 Aura调度引擎 的 ppid/pgid/sid/exit/zombie 访问器） =====
   这些字段不参与任何调度决策，属进程管理语义；按"Aura调度引擎 黑盒、IPC与进程管理 管进程"的边界
   以 tid 为键旁置在本文件。调度器不再持有这些字段。 */
#define PMETA_MAX 512
typedef struct {
    uint32_t tid;           /* 0 = 空槽 */
    uint32_t ppid, pgid, sid;
    uint32_t exit_code;
    int      exit_signal;
    bool     zombie;
} proc_meta_t;

static proc_meta_t     g_pmeta[PMETA_MAX];
static aura_spinlock_t g_pmeta_lock;

extern int sched_task_exists(uint32_t tid);   /* Aura调度引擎 黑盒查询：任务是否在生命周期内 */

static proc_meta_t *pmeta_find_locked(uint32_t tid) {
    for (int i = 0; i < PMETA_MAX; i++)
        if (g_pmeta[i].tid == tid) return &g_pmeta[i];
    return NULL;
}
static proc_meta_t *pmeta_get_locked(uint32_t tid) {
    proc_meta_t *e = pmeta_find_locked(tid);
    if (e) return e;
    for (int i = 0; i < PMETA_MAX; i++) {
        if (g_pmeta[i].tid == 0) {
            memset(&g_pmeta[i], 0, sizeof(g_pmeta[i]));
            g_pmeta[i].tid = tid;
            return &g_pmeta[i];
        }
    }
    /* 槽满：淘汰早已退出、且没有待回收退出码的槽。原实现只分配不回收，
       512 个用过元数据的进程之后 set_parent/set_exit 全部失败。
       zombie 槽要留给 wait4/查询退出码，一律不动。调用方须持 g_pmeta_lock。 */
    for (int i = 0; i < PMETA_MAX; i++) {
        if (g_pmeta[i].tid == 0 || g_pmeta[i].zombie) continue;
        if (!sched_task_exists(g_pmeta[i].tid)) {
            memset(&g_pmeta[i], 0, sizeof(g_pmeta[i]));
            g_pmeta[i].tid = tid;
            return &g_pmeta[i];
        }
    }
    return NULL;                        /* 真满：如实失败 */
}

/* 按 tid 释放进程元数据；供 wait4 回收子进程时调用。 */
static void pmeta_release(uint32_t tid) {
    if (!tid) return;
    unsigned long f = aura_spin_lock_irqsave(&g_pmeta_lock);
    for (int i = 0; i < PMETA_MAX; i++)
        if (g_pmeta[i].tid == tid) { memset(&g_pmeta[i], 0, sizeof(g_pmeta[i])); break; }
    aura_spin_unlock_irqrestore(&g_pmeta_lock, f);
}

uint32_t sched_task_ppid(uint32_t tid) {
    if (!tid) return 0;
    unsigned long f = aura_spin_lock_irqsave(&g_pmeta_lock);
    proc_meta_t *e = pmeta_find_locked(tid);
    uint32_t v = e ? e->ppid : 0;
    aura_spin_unlock_irqrestore(&g_pmeta_lock, f);
    return v;
}
uint32_t sched_task_pgid(uint32_t tid) {
    if (!tid) return 0;
    unsigned long f = aura_spin_lock_irqsave(&g_pmeta_lock);
    proc_meta_t *e = pmeta_find_locked(tid);
    uint32_t v = e ? e->pgid : 0;
    aura_spin_unlock_irqrestore(&g_pmeta_lock, f);
    return v;
}
uint32_t sched_task_sid(uint32_t tid) {
    if (!tid) return 0;
    unsigned long f = aura_spin_lock_irqsave(&g_pmeta_lock);
    proc_meta_t *e = pmeta_find_locked(tid);
    uint32_t v = e ? e->sid : 0;
    aura_spin_unlock_irqrestore(&g_pmeta_lock, f);
    return v;
}
int sched_task_set_pgid_sid(uint32_t tid, uint32_t pgid, uint32_t sid) {
    if (!tid || !sched_task_exists(tid)) return 调度错_未找到;
    unsigned long f = aura_spin_lock_irqsave(&g_pmeta_lock);
    proc_meta_t *e = pmeta_get_locked(tid);
    int rc = e ? 0 : 调度错_无内存;
    if (e) { e->pgid = pgid; e->sid = sid; }
    aura_spin_unlock_irqrestore(&g_pmeta_lock, f);
    return rc;
}
int sched_task_set_parent(uint32_t tid, uint32_t ppid) {
    if (!tid || !sched_task_exists(tid)) return 调度错_未找到;
    unsigned long f = aura_spin_lock_irqsave(&g_pmeta_lock);
    proc_meta_t *e = pmeta_get_locked(tid);
    int rc = e ? 0 : 调度错_无内存;
    if (e) { e->ppid = ppid; }
    aura_spin_unlock_irqrestore(&g_pmeta_lock, f);
    return rc;
}
int sched_task_set_exit(uint32_t tid, uint32_t code, int sig) {
    if (!tid || !sched_task_exists(tid)) return 调度错_未找到;
    unsigned long f = aura_spin_lock_irqsave(&g_pmeta_lock);
    proc_meta_t *e = pmeta_get_locked(tid);
    int rc = e ? 0 : 调度错_无内存;
    if (e) { e->exit_code = code; e->exit_signal = sig; }
    aura_spin_unlock_irqrestore(&g_pmeta_lock, f);
    return rc;
}
int sched_task_mark_waitable(uint32_t tid) {
    if (!tid || !sched_task_exists(tid)) return 调度错_未找到;
    unsigned long f = aura_spin_lock_irqsave(&g_pmeta_lock);
    proc_meta_t *e = pmeta_get_locked(tid);
    int rc = e ? 0 : 调度错_无内存;
    if (e) e->zombie = true;
    aura_spin_unlock_irqrestore(&g_pmeta_lock, f);
    return rc;
}
int sched_task_get_exit(uint32_t tid, uint32_t *out_code, int *out_sig) {
    if (!tid) return 调度错_参数;
    unsigned long f = aura_spin_lock_irqsave(&g_pmeta_lock);
    proc_meta_t *e = pmeta_find_locked(tid);
    int rc = e ? 0 : 调度错_未找到;
    if (e) {
        if (out_code) *out_code = e->exit_code;
        if (out_sig)  *out_sig  = e->exit_signal;
    }
    aura_spin_unlock_irqrestore(&g_pmeta_lock, f);
    return rc;
}

/* ===== 作业控制（挂起/恢复）=====
   语义属进程管理（bg/fg、调试暂停），状态迁移只用 Aura调度引擎 的两个通用原语；
   Aura调度引擎 因此不认识"挂起"这个概念，只提供"自愿阻塞/唤醒阻塞"。 */
#define SUSP_MAX 8
static volatile uint32_t g_susp_list[SUSP_MAX];

extern int      sched_block_self(void);
extern int      sched_wake_blocked(uint32_t tid);
extern uint32_t sched_current_tid(void);

static void susp_mark(uint32_t tid) {
    for (int i = 0; i < SUSP_MAX; i++) if (g_susp_list[i] == tid) return;
    for (int i = 0; i < SUSP_MAX; i++) if (g_susp_list[i] == 0) { g_susp_list[i] = tid; return; }
    /* 表满：退化为"不记录"，查询侧会看到未挂起；不静默改变任务状态。 */
}
static void susp_unmark(uint32_t tid) {
    for (int i = 0; i < SUSP_MAX; i++) if (g_susp_list[i] == tid) g_susp_list[i] = 0;
}
/* 精确查询：某任务当前是否处于"被挂起"状态 */
int sched_task_is_suspended(uint32_t tid) {
    if (!tid) return 0;
    for (int i = 0; i < SUSP_MAX; i++) if (g_susp_list[i] == tid) return 1;
    return 0;
}
/* 任一被挂起任务（0=无） */
uint32_t sched_susp_tid(void) {
    for (int i = 0; i < SUSP_MAX; i++) if (g_susp_list[i]) return g_susp_list[i];
    return 0;
}
/* 可挂起探测：与挂起动作分离，调用方可先决定是否打印"已挂起"。 */
int sched_task_can_suspend(void) {
    uint32_t tid = sched_current_tid();
    return (tid != 0 && tid < 0x80000000U) ? 1 : 0;   /* 0=BSP 主线, 高半区=idle */
}
/* 挂起当前任务；返回时表示已被 resume（或不可挂起）。 */
int sched_task_suspend(void) {
    uint32_t tid = sched_current_tid();
    if (!tid || tid >= 0x80000000U) return 调度错_参数;
    susp_mark(tid);
    int rc = sched_block_self();
    susp_unmark(tid);
    return rc;
}
/* 恢复被挂起的任务（bg/fg）。重复调用安全。 */
int sched_task_resume(uint32_t tid) {
    int rc = sched_wake_blocked(tid);
    if (rc == 调度成功) susp_unmark(tid);
    return rc;
}

/* ==================== 模块总线注册 ====================
   IPC 的定位：模块间通信的承载者。这里先把"进程身份/信号投递/进程数"
   接上总线；下一步把 模块总线_投递 的异步路径落到本模块的等待队列。 */
#include "模块总线.h"

static long 进程_方法_当前(void *参, uint32_t 参长, void *返, uint32_t 返长)
{
    (void)参; (void)参长;
    if (!返 || 返长 < sizeof(进程_身份应答)) return 总线_错_参数;
    进程_身份应答 *答 = (进程_身份应答 *)返;
    extern uint32_t sched_current_tgid(void);
    答->任务号   = sched_current_tid();
    答->进程号   = sched_current_tgid();
    答->父进程号 = sched_task_ppid(答->任务号);
    return 总线_成功;
}

static long 进程_方法_投递信号(void *参, uint32_t 参长, void *返, uint32_t 返长)
{
    if (!参 || 参长 < sizeof(进程_信号请求)) return 总线_错_参数;
    进程_信号请求 *问 = (进程_信号请求 *)参;
    int 结果 = (int)pm_kill((long)问->目标, (long)问->信号号);
    if (返 && 返长 >= sizeof(进程_应答)) ((进程_应答 *)返)->结果 = 结果;
    return 总线_成功;
}

static long 进程_方法_进程数(void *参, uint32_t 参长, void *返, uint32_t 返长)
{
    (void)参; (void)参长;
    if (!返 || 返长 < sizeof(uint32_t)) return 总线_错_参数;
    *(uint32_t *)返 = sched_task_count();
    return 总线_成功;
}

static const 模块方法表项 进程_方法表[] = {
    { 进程方法_当前,     0, "当前进程", 进程_方法_当前 },
    { 进程方法_投递信号, 0, "投递信号", 进程_方法_投递信号 },
    { 进程方法_进程数,   0, "进程数",   进程_方法_进程数 },
};

static const 模块服务描述 进程_服务描述 = {
    0x0400u, "IPC与进程管理", 进程_方法表,
    (uint32_t)(sizeof(进程_方法表)/sizeof(进程_方法表[0]))
};

int 进程模块注册总线(void) { return 模块总线_注册(&进程_服务描述); }

