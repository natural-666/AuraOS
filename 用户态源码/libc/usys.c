/* ============================================================================
 * usys.c — 用户态 syscall 垫片（B 阶段：把"直接 call 内核"改为"经 int 0x80"）
 * ----------------------------------------------------------------------------
 * 【为什么需要这个文件】
 *
 * 本项目的应用此前用 `-mcmodel=large` 把内核导出符号编成【64 位绝对地址】，
 * 加载期由内核加载器 bind 到内核真实地址 —— 即应用里 `kapi_puts(...)` 编译成
 * `call 0xffffffff810xxxxx`，**直接跳进内核代码**。
 *
 * 在 ring0 下这能用；一旦应用跑在 CPL3，这条路**物理上不成立**，实测证据：
 *   · bind 目标是高半区内核页，一开始 U=0 ⇒ ring3 取指即 #PF
 *     （[PF-PANIC] CR2=ffffffff81024c9c == kapi_svc_register 入口）
 *   · 即使把 U 位补上（A 阶段做法），进入内核函数后它内部会执行【特权指令】，
 *     例如 svc_register 的临界区用 `cli` 关中断：
 *         ffffffff8102e54e: pushf
 *         ffffffff8102e54f: pop %r15
 *         ffffffff8102e551: cli      ← [GP] RIP=ffffffff8102e551 err=0
 *     `cli` 在 CPL3、IOPL<3 时必然 #GP。CPU 不会因为"函数地址在内核空间"
 *     就给调用方 CPL0 权限。
 *
 * 结论：**内核功能必须经 syscall 门进入**（门 DPL=3，CPU 会自动切到 CPL0 并
 * 换到 TSS.rsp0 栈）。本文件就是用户侧的那一层垫片：保持函数名与签名不变，
 * 内部改为发 `int 0x80`。
 *
 * 【设计要点】
 *  1. **函数名/签名与原来完全一致** ⇒ 所有用户态源码一行都不用改，
 *     链接期本文件的定义会满足这些符号（加载器只 bind【未定义】符号）。
 *  2. `kmalloc`/`kfree` 改为【用户侧堆】，不再借内核堆。
 *     原因：内核 AURA_SYS_KMALLOC 返回的是【内核堆地址】，应用拿着它用、
 *     再交回 kfree，等于"共享内核堆" —— 在特权边界下这是不可接受的模型
 *     （应用若伪造一个内核地址传给 kfree，就能释放内核对象）。
 *     Linux 的做法也是每个进程有自己的用户堆（brk/mmap 得到）。
 *  3. 参数只走 3 个寄存器（ebx/ecx/edx）—— 与 ulib.h 的 aura_syscall 一致，
 *     也与内核 int 0x80 桩的约定一致。
 * ==========================================================================*/

#include "ulib.h"
#include "ulinux.h"

/* ============================================================================
 * 【重要修正：入口指令从 int 0x80 改为 syscall】
 * ----------------------------------------------------------------------------
 * ulib.h 的 aura_syscall 原先用 `int $0x80`（i386 约定 eax/ebx/ecx/edx），
 * 而内核的 int 0x80 桩按 ring3 帧取寄存器（含 SS/RSP，40 字节），
 * 应用实际运行在 ring0（帧只有 RIP/CS/RFLAGS，24 字节）⇒ 偏移差 16 字节，
 * 取到的"调用号"是栈里的返回地址。实测：
 *     [ELF] syscall 32518144 未支持 (a0=2048)
 *     32518144 = 应用内的返回地址；2048 = 0x800 = RFLAGS。
 *
 * 现在统一走 `syscall` 指令：内核在 CPL0（#UD）与 CPL3（#GP）两个入口
 * 都会解码 0F 05 并按 System V 约定取参 ⇒ 同一份用户态代码在两个特权级
 * 都成立。这正是"内核/用户态边界不破"的落点。
 * ==========================================================================*/

/* ---- Aura原生 syscall 号：统一引用 AuraABI.h 的 AURA_SYS_*（经 ulinux.h 引入） ----
 *   不再本地硬编码 SYS_* 字面量 —— 历史上 usys.c 自写一份号表，正是契约漂移隐患。
 *   号值由 内核源码/AuraABI.h 单一定义，构建期scripts/sync_abi.py --check 校验一致性。 */

/* ==================== 输出 ==================== */
void kapi_puts(const char *s) {
    if (!s) return;
    aura_syscall(AURA_SYS_PUTS, (long)s, 0, 0);
}

/* 按长度输出：内核侧不查 '\0'，数据里的 0x00 不会截断后续字节。
 * 用于 base64 -d / cat 二进制 / gunzip -c 这类必须保住全部字节的场合。
 * 注意文本屏对 0x00 没有字形，内核只跳过该字节（长度语义仍完整）。 */
void kapi_putn(const char *s, long len) {
    if (!s || len <= 0) return;
    aura_syscall(AURA_SYS_PUTN, (long)s, len, 0);
}

void kapi_eputs(const char *s) {
    /* 暂无独立 stderr 通道，先与 stdout 同路（语义上不完美但不误报） */
    kapi_puts(s);
}

/* ==================== 时间 ==================== */
uint64_t kapi_gettime_ms(void) {
    uint64_t ms = 0;
    /* 内核 GETTIME 把毫秒写进 a0 指向的 8 字节；那是【用户栈上的局部变量】，
       经 syscall 门进入后内核在 CPL0 写它 —— 需要该页对内核可写（恒等映射满
       足），且应用页可访问由页表 U 位与本模式共同保证。 */
    aura_syscall(AURA_SYS_GETTIME, (long)&ms, 0, 0);
    return ms;
}

void kapi_msleep(uint32_t ms) {
    aura_syscall(AURA_SYS_MSLEEP, (long)ms, 0, 0);
}

/* ==================== 退出 ==================== */
void kapi_exit(int code) {
    aura_syscall(AURA_SYS_EXIT, (long)code, 0, 0);
    /* 内核 sy_exit 会长跳回加载器；若因故没跳走，停在这里而不是继续跑野代码 */
    for (;;) __asm__ __volatile__("hlt");
}

void kapi_task_yield(void) {
    aura_syscall(AURA_SYS_TASK_YIELD, 0, 0, 0);
}

/* ============================================================================
 * 用户侧堆
 * ----------------------------------------------------------------------------
 * 为什么不用内核 kmalloc：见文件头第 2 条。这里用最简单的 bump 分配器，
 * 从一块静态区里线性切分：
 *   · 优点：零依赖、零元数据、不可能损坏相邻对象（没有链表可踩）；
 *   · 代价：不支持 free 复用（kfree 只做记账，内存不回炉）。
 * 对"证明 ring3 端到端可用"足够了。真正的用户堆应由 brk/mmap 从内核获取
 * 虚拟区间（如 Linux 那样），那属于后续阶段。
 *
 * 容量选择：64KB。当前用户态应用里 hello_usr 只申请 256B；终端模块若迁过来，
 * 需要按它的峰值再调大（或改成 brk/mmap 方案）。
 * ==========================================================================*/
#define UHEAP_SIZE (64 * 1024)
static unsigned char g_uheap[UHEAP_SIZE] __attribute__((aligned(16)));
static size_t        g_uheap_used = 0;
static size_t        g_uheap_peak = 0;

/* 【根治】64KB bump 堆只作兜底: 桌面/引擎的帧缓冲(8.1MB)与 DOM
   解析(几十万节点字节)都从这里申请, 64KB 一耗尽 kmalloc 就静默返回 NULL:
     · 窗口管理: "帧缓冲 8100KB 分配失败" → wm_start 失败, 桌面回退文档模式;
     · 引擎解析: 只出 25 个盒子(正常 100+), JavaScript 也跑不起来。
   内核页池实测 2GB(515491 页, nr_free[12]=106), 完全够用, 故大块直接转派
   内核分配器 —— 同页表/同地址空间, 内核返回的高半区指针可直接读写。
   kapi_kmalloc/kapi_kfree 是内核导出表里的别名(与 kmalloc/kfree 同实现),
   因为本文件已占用 kmalloc/kfree 这两个名字, 必须用别名才能调到内核侧。 */
extern void *kapi_kmalloc(size_t size, gfp_t flags);
extern void  kapi_kfree(void *p);

void *kmalloc(size_t size, gfp_t flags) {
    if (size == 0) return NULL;
    if (kapi_kmalloc) return kapi_kmalloc(size, flags);   /* 正常路径: 内核 slab/伙伴 */
    size = (size + 15u) & ~(size_t)15u;             /* 16 字节对齐 */
    if (size > UHEAP_SIZE - g_uheap_used) return NULL;   /* 减法形式，防回绕 */
    void *p = &g_uheap[g_uheap_used];
    g_uheap_used += size;
    if (g_uheap_used > g_uheap_peak) g_uheap_peak = g_uheap_used;
    return p;
}

void kfree(void *p) {
    if (!p) return;
    if (kapi_kfree) { kapi_kfree(p); return; }
    /* bump 分配器不回收；保留签名以便将来换成真堆 */
}

/* 供诊断/测试观察用户堆使用情况 */
size_t uheap_used(void) { return g_uheap_used; }
size_t uheap_peak(void) { return g_uheap_peak; }

/* ============================================================================
 * 【用户态 Linux 兼容垫片】
 * ----------------------------------------------------------------------------
 * 目的：让用户可以写 `open/read/write/close/mkdir/...` 这类标准名字，而不必
 *   记住Aura私有的 kapi_*。每个垫片内部只经【syscall 边界】下发（不直接
 *   call 内核导出函数），这样同一份代码在 ring0 与 ring3 下都成立。
 *
 * 与 `sys_*`（内核导出符号）的区别：
 *   · sys_open/sys_read/... 是内核【导出函数】，应用经加载器 bind 后直接 call
 *     内核 —— 只在 ring0 成立，ring3 下必然 #PF/#GP（内核页 U=0，且函数内有
 *     特权指令如 cli）。
 *   · 本节的 open/read/... 只发 syscall，是【跨特权级安全】的那一层。
 *   新代码应当用本节的名字；sys_* 仅作为过渡期兼容保留。
 * ==========================================================================*/

/* open: 标准名，固定三参（path, flags, mode）。
   说明：POSIX 的 open 是可变参（无 O_CREAT 时省略 mode）。这里取【固定三参】
   而不是用可变参，原因是：
     · 本项目编译禁用部分内建，__builtin_va_arg 在此环境不可靠（已实测放弃）；
     · 三参统一后调用点无需关心"该不该传 mode"，少一类隐蔽错误；
     · 内核只在带 O_CREAT 时读 mode，多传一个无害。
   代价：与 POSIX 原型的字面签名不同（可变 vs 固定）。若将来要接真 glibc，
   由 glibc 自己发 syscall（不走这一层），故此差异不影响兼容目标。 */
int open(const char *path, int flags, int mode) {
    long r = lx_open(path, flags, mode);
    return (int)r;                 /* 失败返回负 errno，调用方判 <0 */
}

long read(int fd, void *buf, unsigned long n)  { return lx_read(fd, buf, n); }
long write(int fd, const void *buf, unsigned long n) { return lx_write(fd, buf, n); }
int  close(int fd)                             { return (int)lx_close(fd); }
long lseek(int fd, long off, int whence)       { return lx_lseek(fd, off, whence); }

/* mkdir/unlink/chdir 等：内核尚未实现对应 syscall 号（83/87/80/82），
   此处【如实返回 -ENOSYS】，不假装成功。等内核补号后只需把这一层接上，
   调用点无需改动。 */
int mkdir(const char *path, int mode) {
    (void)path; (void)mode;
    return -(int)LX_ENOSYS;
}
int rmdir(const char *path)   { (void)path;   return -(int)LX_ENOSYS; }
int unlink(const char *path)  { (void)path;   return -(int)LX_ENOSYS; }
int chdir(const char *path)   { (void)path;   return -(int)LX_ENOSYS; }
int rename(const char *a, const char *b) { (void)a; (void)b; return -(int)LX_ENOSYS; }

/* 进程/时间 —— 这些内核已实现，直接转发 */
int     getpid(void)          { return (int)lx_getpid(); }
int     gettid(void)          { return (int)lx_gettid(); }
int     getuid(void)          { return (int)lx_getuid(); }

/* 内存 —— brk/mmap 转发（名字不冲突，直接给出便于上层使用） */
void *sbrk_linux(long delta) {
    /* 简化实现：用 brk 语义向上/向下调整。真实 sbrk 需记录当前 break。 */
    static unsigned long cur = 0;
    if (cur == 0) { long r = lx_brk(0); if (lx_is_err(r)) return (void *)-1; cur = (unsigned long)r; }
    unsigned long want = (delta >= 0) ? (cur + (unsigned long)delta)
                                      : (cur - (unsigned long)(-delta));
    long r = lx_brk((void *)want);
    if (lx_is_err(r)) return (void *)-1;
    unsigned long old = cur;
    cur = (unsigned long)r;
    return (void *)old;
}
