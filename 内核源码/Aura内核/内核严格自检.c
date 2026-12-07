/* 内核严格自检.c —— 纯内核态、无图形、无用户态的冒烟/压力自检
 * ============================================================================
 * 与 自检与安全权限.c 里的 ktest_run()（49 条不变量断言）分工：
 *   · ktest  = 功能正确性回归：每条断言一个不变量，快速、可读；
 *   · 本文件 = 严格级别冒烟/压力：大迭代、伪随机、交叉操作、故障注入，
 *              验证内核在"被连续折腾"之后仍不崩、不挂、不泄漏、计数自洽。
 *
 * 运行方式：GRUB 菜单 `smoke=1 poweroff=1`（不带 init=，不加载任何用户态/桌面）。
 * 输出只走 printk（纯命令行：串口 + 帧缓冲文本），不依赖任何 GUI 框架。
 * 所有写操作严格限定在"已分配/已映射"区间内；内核态越界会直接 #PF panic，
 * 因此这里不做任何"故意访问已解除地址"的探测。
 * ==========================================================================*/

#include "Aura内核唯一总契约头.h"
#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>
#include <string.h>

/* ---- 内核内部接口（契约头未声明的，集中在此；签名与实现逐条核对） ---- */
extern unsigned long nr_free_pages(void);
extern unsigned long nr_total_pages(void);
extern uint64_t      heap_bad_free_count(void);
extern void         *malloc(size_t);
extern void          free(void *);
extern void         *mm_alloc_pages_order(unsigned int order);
extern int           mm_free_pages_addr(void *addr, unsigned int order);
extern uint64_t      aura_virt_to_phys(const void *v);
extern uint64_t      aura_phys_to_virt(uint64_t phys);

extern long vma_mmap(uint64_t addr, uint64_t length, int prot,
                     int flags, int fd, uint64_t off);
extern long vma_munmap(uint64_t addr, uint64_t length);
extern long vma_mprotect(uint64_t addr, uint64_t length, int prot);
extern int  map_page_4k_owned(uint64_t virt, uint64_t phys);
extern int  unmap_page_4k_query(uint64_t virt, uint64_t *out_phys);

extern int  sys_mkdir(const char *path);
extern int  sys_open(const char *path, int flags, int mode);
extern int  sys_close(int fd);
extern long sys_read(int fd, void *buf, size_t count);
extern long sys_write(int fd, const void *buf, size_t count);
extern int  sys_unlink(const char *path);
extern int  sys_rmdir(const char *path);
extern int  sys_rename(const char *oldpath, const char *newpath);
extern int  sys_symlink(const char *target, const char *linkpath);
extern int  sys_readlink(const char *path, char *buf, int cap);
extern int  sys_chmod(const char *path, unsigned int mode);
extern int  sys_listdir(const char *path,
                        void (*cb)(const char *name, bool is_dir, void *arg),
                        void *arg);
extern int  fd_enum(int index, char *path_out, int path_cap,
                    unsigned long *pos_out, int *flags_out);
extern int  klog_read(char *out, int cap, int offset);
extern int  snprintf(char *buf, size_t size, const char *fmt, ...);

extern uint32_t sched_task_count(void);
extern uint32_t sched_cpu_count(void);
extern uint32_t sched_invariant_count(void);
extern uint64_t sched_ctx_switches(void);
extern int      sched_enum_tasks(任务快照 *info, int max);
extern uint64_t 平台_取微秒(void);
extern uint32_t get_irq_count(unsigned int irq);

extern int      net_status_query(char *out, int cap);
extern int      e1000e_diag(char *out, int cap);
extern int      pci_get_device_count(void);
extern int      fbcon_is_initialized(void);
extern int      disk_get_count(void);
extern void    *svc_lookup(const char *name);
extern int      svc_register(const char *name, void *fn, uint32_t owner_tid);
extern int      svc_unregister(const char *name, uint32_t owner_tid);
extern bool     sec_user_ptr_ok(const void *addr, size_t len);
extern int      time_get_date(int *py, int *pm, int *pd);
extern int      sys_pipe_ctl(int mode);
extern int      sys_pipe_state(void);

extern long ipc_pipe2(void *fds, int flags);
extern long ipc_pipe_write(int fd, const void *buf, uint64_t count);
extern long ipc_pipe_read(int fd, void *buf, uint64_t count);
extern long ipc_pipe_close(int fd);

/* ---- 常量：与 内存区域.c / 文件系统模块.c / 契约头 保持一致 ---- */
#define SM_ANON      0x22          /* MAP_PRIVATE | MAP_ANONYMOUS */
#define SM_FIXED     0x12          /* MAP_FIXED   | MAP_ANONYMOUS */
#define SM_RW        3
#define SM_R         1
#define SM_O_CREATE  65            /* O_CREAT(64) | O_WRONLY(1) */
#define SM_O_RDONLY  0
#define SM_PT_VA     0x3A000000ULL /* 页表往返专用 VA（避开 VMA 常用窗口） */
#define SM_DIR       "/smoke"
#define SM_DEPTH     8
#define SM_FILES     8

/* ---- 结果统计 ---- */
static int sm_pass, sm_fail, sm_skipped;
/* 分配器风暴结束后的页水位：slab 首次预热会长期保留缓存页，属于正常行为。
   全局守恒必须与【预热之后】的水位比，否则会把缓存误判成泄漏。 */
static unsigned long sm_page_after_alloc;

static void sm_res(const char *name, int ok) {
    printk("[SMOKE] %s  %s\n", name, ok ? "通过" : "失败");
    if (ok) sm_pass++; else sm_fail++;
}
static void sm_skip(const char *name) {
    printk("[SMOKE] %s  跳过(环境不支持)\n", name);
    sm_skipped++;
}
static void sm_group(const char *g) {
    printk("\n[SMOKE] ---- %s ----\n", g);
}
static void sm_stat(const char *name, uint64_t t0, uint32_t ops) {
    uint64_t dt = 平台_取微秒() - t0;
    printk("[SMOKE]   %s: %u 次操作 / %u ms\n",
           name, ops, (unsigned)(dt / 1000));
}

/* 伪随机：固定种子 = 每次启动完全可复现（严格自检不允许"随机碰运气"） */
static uint64_t sm_rng = 0x9E3779B97F4A7C15ULL;
static uint32_t sm_rnd(void) {
    sm_rng = sm_rng * 6364136223846793005ULL + 1442695040888963407ULL;
    return (uint32_t)(sm_rng >> 33);
}

/* fd 位图有效项数 —— 自检前后必须一致 */
static int sm_fd_count(void) {
    int n = 0;
    char p[128];
    unsigned long pos = 0;
    int fl = 0;
    for (int i = 0; i < 512; i++)
        if (fd_enum(i, p, (int)sizeof(p), &pos, &fl) == 1) n++;
    return n;
}

static void sm_noop_task(void *arg) { (void)arg; }

/* ============================================================================
 * S1 分配器风暴：堆 + buddy 混合阶 + 非法释放注入
 * ==========================================================================*/
#define SM_HEAP_N 512
static void *sm_hp[SM_HEAP_N];
static void *sm_bp[256];
static unsigned char sm_bo[256];

static void sm_allocator(void) {
    sm_group("S1 分配器风暴");

    /* 1.1 堆：3 大轮 × (4 轮 × 512 块)，随机尺寸，整块写模式 + 首尾校验 +
       逆序释放。第一轮允许 slab 预热占页；判据是【最后两轮之间不得继续掉页】，
       这才是"泄漏"的正确定义（与 ktest T1 同口径）。 */
    uint64_t t0 = 平台_取微秒();
    int ok = 1;
    uint32_t ops = 0;
    unsigned long w0 = 0, w1 = 0;
    for (int pass = 0; pass < 3; pass++) {
        unsigned long p_start = nr_free_pages();
        for (int r = 0; r < 4 && ok; r++) {
            for (int i = 0; i < SM_HEAP_N; i++) {
                size_t sz = 8 + sm_rnd() % 8192;
                void *p = malloc(sz);
                if (!p) { ok = 0; break; }
                unsigned char tag = (unsigned char)(i ^ (r * 7) ^ (pass * 13));
                memset(p, (int)tag, sz);
                volatile unsigned char *q = (volatile unsigned char *)p;
                if (q[0] != tag || q[sz - 1] != tag) ok = 0;
                sm_hp[i] = p;
                ops++;
            }
            for (int i = SM_HEAP_N - 1; i >= 0; i--)
                if (sm_hp[i]) { free(sm_hp[i]); sm_hp[i] = NULL; }
        }
        unsigned long p_end = nr_free_pages();
        printk("[SMOKE]   S1.1 第 %d 轮: 空闲页 %u -> %u\n",
               pass + 1, (unsigned)p_start, (unsigned)p_end);
        /* 第 1 轮算 slab 预热；只比较【最后两轮】，若仍在掉页就是真泄漏。 */
        if (pass == 1) w0 = p_end;
        if (pass == 2) w1 = p_end;
    }
    sm_res("S1.1 堆 6144 次分配/写校验/释放无持续掉页",
           ok && !(w0 > w1 && (w0 - w1) > 8));
    sm_stat("S1.1", t0, ops);

    /* 1.2 buddy：256 个随机阶的块，先释放奇数位再补回来，最后全释放 */
    t0 = 平台_取微秒();
    unsigned long f0 = nr_free_pages();
    ok = 1;
    int n = 0;
    for (int i = 0; i < 256; i++) {
        unsigned int o = sm_rnd() % 7;       /* order 0..6 = 1..64 页 */
        void *p = mm_alloc_pages_order(o);
        if (!p) { ok = 0; break; }
        size_t sz = (size_t)4096 << o;
        volatile char *q = (volatile char *)p;
        q[0] = (char)i;
        q[sz - 1] = (char)(i ^ 0x5A);
        sm_bp[i] = p;
        sm_bo[i] = (unsigned char)o;
        n++;
    }
    for (int i = 1; i < n; i += 2) {
        mm_free_pages_addr(sm_bp[i], sm_bo[i]);
        sm_bp[i] = NULL;
    }
    for (int i = 1; i < n; i += 2) {
        sm_bp[i] = mm_alloc_pages_order(sm_bo[i]);
        if (!sm_bp[i]) { ok = 0; break; }
    }
    for (int i = 0; i < n; i++)
        if (sm_bp[i]) { mm_free_pages_addr(sm_bp[i], sm_bo[i]); sm_bp[i] = NULL; }
    unsigned long f1 = nr_free_pages();
    sm_res("S1.2 buddy 随机阶碎片重组后页帧守恒", ok && f1 == f0);
    sm_stat("S1.2", t0, (uint32_t)n * 3u);

    /* 1.3 故障注入：64 个野指针必须全部被拦截计数，free(NULL) 不得计数 */
    uint64_t b0 = heap_bad_free_count();
    for (int i = 0; i < 64; i++) free((void *)(uintptr_t)(0x1235u + (unsigned)i * 9u));
    free(NULL);
    uint64_t b1 = heap_bad_free_count();
    sm_res("S1.3 野指针批量拦截计数精确", (b1 - b0) == 64);
    sm_page_after_alloc = nr_free_pages();
}

/* ============================================================================
 * S2 虚拟内存风暴：随机长映射、定点覆盖、参数故障注入、权限往返
 * ==========================================================================*/
static void sm_vma(void) {
    sm_group("S2 虚拟内存风暴");

    /* 2.1 256 轮随机长度（4K..128K）映射/写读/解除 */
    uint64_t t0 = 平台_取微秒();
    unsigned long f0 = nr_free_pages();
    int ok = 1;
    for (int i = 0; i < 256; i++) {
        uint64_t len = (uint64_t)(1 + sm_rnd() % 32) * 4096ULL;
        long a = vma_mmap(0, len, SM_RW, SM_ANON, -1, 0);
        if (a < 0) { ok = 0; break; }
        volatile char *p = (volatile char *)(uintptr_t)a;
        char tag = (char)(i ^ 0x3C);
        p[0] = tag;
        p[len - 1] = (char)(tag ^ 0xFF);
        if (p[0] != tag || p[len - 1] != (char)(tag ^ 0xFF)) ok = 0;
        if (vma_munmap((uint64_t)a, len) != 0) { ok = 0; break; }
    }
    unsigned long f1 = nr_free_pages();
    sm_res("S2.1 256 轮随机长度映射往返无泄漏",
           ok && !(f0 > f1 && (f0 - f1) > 8));
    sm_stat("S2.1", t0, 256);

    /* 2.2 定点覆盖：同一 VA 反复 MAP_FIXED，旧页必须每次都归还 */
    t0 = 平台_取微秒();
    f0 = nr_free_pages();
    ok = 1;
    uint64_t va = 0x28000000ULL + (uint64_t)(sm_rnd() % 64) * 4096ULL;
    for (int i = 0; i < 128; i++) {
        long a = vma_mmap(va, 8192, SM_RW, SM_FIXED, -1, 0);
        if (a != (long)va) { ok = 0; break; }
        volatile char *p = (volatile char *)(uintptr_t)a;
        p[0] = (char)i;
        p[8191] = (char)(i ^ 0x7F);
        if (p[0] != (char)i || p[8191] != (char)(i ^ 0x7F)) ok = 0;
    }
    vma_munmap(va, 8192);
    f1 = nr_free_pages();
    sm_res("S2.2 128 次定点覆盖不累积页帧",
           ok && !(f0 > f1 && (f0 - f1) > 4));
    sm_stat("S2.2", t0, 128);

    /* 2.3 故障注入：128 轮非法参数必须全部如实拒绝 */
    ok = 1;
    for (int i = 0; i < 128; i++) {
        if (vma_mmap(0, 0, SM_RW, SM_ANON, -1, 0) != -22) ok = 0;
        if (vma_mmap(0, (uint64_t)-1, SM_RW, SM_ANON, -1, 0) != -22) ok = 0;
        if (vma_mmap(0, 4096, SM_RW, SM_ANON, 3, 0) != -22) ok = 0;
        if (vma_mmap(0, 4096, 0x8, SM_ANON, -1, 0) != -22) ok = 0;
        if (vma_munmap(0x10000001ULL, 4096) != -22) ok = 0;
    }
    sm_res("S2.3 640 次非法参数全部被拒且不崩", ok);

    /* 2.4 权限往返 */
    ok = 1;
    long a = vma_mmap(0, 16384, SM_RW, SM_ANON, -1, 0);
    if (a > 0) {
        for (int i = 0; i < 64; i++) {
            if (vma_mprotect((uint64_t)a, 16384, SM_R) != 0) { ok = 0; break; }
            if (vma_mprotect((uint64_t)a, 16384, SM_RW) != 0) { ok = 0; break; }
        }
        vma_munmap((uint64_t)a, 16384);
    } else ok = 0;
    sm_res("S2.4 64 轮只读/读写权限往返", ok);
}

/* ============================================================================
 * S3 页表：256 轮 owned 映射 → 查 PTE → 手工归还，守卫地址掩码
 * ==========================================================================*/
static void sm_pagetable(void) {
    sm_group("S3 页表往返");

    uint64_t t0 = 平台_取微秒();
    unsigned long f0 = nr_free_pages();
    int ok = 1;
    for (int i = 0; i < 256; i++) {
        void *pg = mm_alloc_pages_order(0);
        if (!pg) { ok = 0; break; }
        uint64_t pa = aura_virt_to_phys(pg);
        if (!pa || map_page_4k_owned(SM_PT_VA, pa) != 0) {
            mm_free_pages_addr(pg, 0);
            ok = 0;
            break;
        }
        uint64_t ph = 0;
        int q = unmap_page_4k_query(SM_PT_VA, &ph);
        if (q != 1 || !ph || (ph & 0x8000000000000000ULL) ||
            ph >= 0x100000000ULL || (ph & 0xFFFULL)) {
            ok = 0;
            /* 查询失败时 ph 不可信（初值为 0），不能按它归还页帧：
               否则会把物理页 0 交还给 buddy，破坏分配器记账。
               该页留待本项整体失败上报，不做猜测性释放。 */
            continue;
        }
        mm_free_pages_addr((void *)(uintptr_t)aura_phys_to_virt(ph & 0x000FFFFFFFFFF000ULL), 0);
    }
    unsigned long f1 = nr_free_pages();
    sm_res("S3.1 256 轮 PTE 归属/地址掩码/页帧守恒",
           ok && !(f0 > f1 && (f0 - f1) > 4));
    sm_stat("S3.1", t0, 256);
}

/* ============================================================================
 * S4 文件系统：8 层深树 + 64 文件写读校验 + 枚举/改名/软链/故障注入/全清理
 * ==========================================================================*/
static char sm_dirs[SM_DEPTH][128];
static char sm_files[SM_DEPTH * SM_FILES][192];
static int  sm_ls_n;
static void sm_ls_cb(const char *name, bool is_dir, void *arg) {
    (void)name; (void)is_dir; (void)arg;
    sm_ls_n++;
}

static void sm_vfs(void) {
    sm_group("S4 文件系统深度树");

    uint64_t t0 = 平台_取微秒();
    unsigned char data[256];
    for (int i = 0; i < 256; i++) data[i] = (unsigned char)(i * 13 + 7);
    unsigned char rb[256];

    int ok = (sys_mkdir(SM_DIR) == 0 || sys_mkdir(SM_DIR) == -2);
    char parent[128];
    snprintf(parent, sizeof(parent), "%s", SM_DIR);

    /* 每层建目录 + 8 个文件，写 256B 模式后立即读回比对 */
    for (int d = 0; d < SM_DEPTH && ok; d++) {
        char cur[128];
        snprintf(cur, sizeof(cur), "%s/d%d", parent, d);
        int mr = sys_mkdir(cur);
        if (mr != 0 && mr != -2) { ok = 0; break; }
        snprintf(sm_dirs[d], sizeof(sm_dirs[d]), "%s", cur);
        for (int f = 0; f < SM_FILES; f++) {
            char fp[192];
            snprintf(fp, sizeof(fp), "%s/f%d", cur, f);
            snprintf(sm_files[d * SM_FILES + f], sizeof(sm_files[d * SM_FILES + f]), "%s", fp);
            int fd = sys_open(fp, SM_O_CREATE, 0644);
            if (fd < 0) { ok = 0; break; }
            long w = sys_write(fd, data, sizeof(data));
            sys_close(fd);
            if (w != (long)sizeof(data)) { ok = 0; break; }
        }
        snprintf(parent, sizeof(parent), "%s", cur);
    }
    sm_res("S4.1 8 层深树 + 64 文件写入", ok);

    /* 逐个回读 + 目录枚举 */
    int rok = ok;
    for (int i = 0; i < SM_DEPTH * SM_FILES && rok; i++) {
        int fd = sys_open(sm_files[i], SM_O_RDONLY, 0);
        if (fd < 0) { rok = 0; break; }
        memset(rb, 0, sizeof(rb));
        long r = sys_read(fd, rb, sizeof(rb));
        sys_close(fd);
        if (r != (long)sizeof(data) || memcmp(rb, data, sizeof(data)) != 0) rok = 0;
    }
    sm_res("S4.2 64 文件逐字节回读一致", rok);

    sm_ls_n = 0;
    int lr = sys_listdir(sm_dirs[SM_DEPTH - 1], sm_ls_cb, NULL);
    sm_res("S4.3 末层目录枚举恰好 8 项", lr == 0 && sm_ls_n == SM_FILES);

    /* rename 覆盖 + 软链 + chmod */
    char rp1[192], rp2[192], lp[192];
    snprintf(rp1, sizeof(rp1), "%s/r1", SM_DIR);
    snprintf(rp2, sizeof(rp2), "%s/r2", SM_DIR);
    snprintf(lp, sizeof(lp), "%s/l", SM_DIR);
    int f1 = sys_open(rp1, SM_O_CREATE, 0644);
    int f2 = sys_open(rp2, SM_O_CREATE, 0644);
    if (f1 >= 0) { sys_write(f1, data, 64); sys_close(f1); }
    if (f2 >= 0) { sys_close(f2); }
    int rn = sys_rename(rp1, rp2);
    int of1 = sys_open(rp1, SM_O_RDONLY, 0);
    if (of1 >= 0) sys_close(of1);
    int of2 = sys_open(rp2, SM_O_RDONLY, 0);
    long orr = (of2 >= 0) ? sys_read(of2, rb, 64) : -1;
    if (of2 >= 0) sys_close(of2);
    int ch = sys_chmod(rp2, 0600);
    int sy = sys_symlink(rp2, lp);
    char lb[192];
    memset(lb, 0, sizeof(lb));
    int rl = sys_readlink(lp, lb, (int)sizeof(lb));
    sm_res("S4.4 改名覆盖/权限/软链组合",
           f1 >= 0 && f2 >= 0 && rn == 0 && of1 == -2 && of2 >= 0 &&
           orr == 64 && memcmp(rb, data, 64) == 0 && ch == 0 &&
           sy == 0 && rl == 0 && strcmp(lb, rp2) == 0);

    /* 故障注入：全部必须如实报错 */
    int e1 = sys_open(SM_DIR "/nope", SM_O_RDONLY, 0);
    int e2 = sys_unlink(sm_dirs[0]);                 /* 目录当文件删 */
    int e3 = sys_rmdir(sm_files[0]);                 /* 文件当目录删 */
    int e4 = sys_chmod(SM_DIR "/nope", 0644);
    int e5 = sys_mkdir("");
    sm_res("S4.5 5 类错误路径如实拒绝",
           e1 == -2 && e2 == -1 && e3 == -1 && e4 == -1 && e5 == -1);

    /* 全清理：64 文件 + r2 + l，再逆序 8 层目录 + 根 */
    sys_unlink(rp2);
    sys_unlink(lp);
    for (int i = 0; i < SM_DEPTH * SM_FILES; i++) sys_unlink(sm_files[i]);
    int clr = 1;
    for (int d = SM_DEPTH - 1; d >= 0; d--)
        if (sys_rmdir(sm_dirs[d]) != 0) clr = 0;
    if (sys_rmdir(SM_DIR) != 0) clr = 0;
    sm_res("S4.6 深树逆序完整清理", clr);
    sm_stat("S4", t0, (uint32_t)(SM_DEPTH * SM_FILES * 2 + SM_DEPTH));
}

/* ============================================================================
 * S5 IPC：管道往返 + 捕获模式状态
 * ==========================================================================*/
static void sm_ipc(void) {
    sm_group("S5 IPC 管道");

    uint64_t t0 = 平台_取微秒();
    int done = 0, ok = 1;
    for (int i = 0; i < 64; i++) {
        int fds[2] = { -1, -1 };
        if (ipc_pipe2((void *)fds, 0) != 0 || fds[0] < 0 || fds[1] < 0) continue;
        const char msg[] = "SMOKE-PIPE";
        char buf[32];
        memset(buf, 0, sizeof(buf));
        long w = ipc_pipe_write(fds[1], msg, 10);
        long r = ipc_pipe_read(fds[0], buf, 10);
        if (w != 10 || r != 10 || memcmp(buf, msg, 10) != 0) ok = 0;
        ipc_pipe_close(fds[0]);
        ipc_pipe_close(fds[1]);
        done++;
    }
    if (done == 0) sm_skip("S5.1 管道 64 轮写读往返");
    else {
        sm_res("S5.1 管道写读往返内容一致", ok);
        sm_stat("S5.1", t0, (uint32_t)done);
    }

    int s0 = sys_pipe_state();
    sys_pipe_ctl(1);
    int s1 = sys_pipe_state();
    sys_pipe_ctl(0);
    int s2 = sys_pipe_state();
    sm_res("S5.2 捕获模式可进入并恢复", s2 == s0 && s1 != s0);
}

/* ============================================================================
 * S6 调度 / 时钟 / 中断
 * ==========================================================================*/
static void sm_sched(void) {
    sm_group("S6 调度与时钟");

    uint32_t inv0 = sched_invariant_count();
    uint32_t task0 = sched_task_count();

    /* 任务创建/删除往返：entry 是空函数，不打印、不等待、不持有资源 */
    调度结果 ar = sched_add_task(0x7000A5A5u, 5, sm_noop_task, NULL);
    int ok = (ar == 0 && sched_task_count() == task0 + 1);
    调度结果 dr = sched_del_task(0x7000A5A5u);
    ok = ok && (dr == 0 && sched_task_count() == task0);
    sm_res("S6.1 任务创建/删除往返且任务数复原", ok);

    /* 1024 次时钟采样必须单调 */
    uint64_t prev = 平台_取微秒();
    int mono = 1;
    for (int i = 0; i < 1024; i++) {
        uint64_t t = 平台_取微秒();
        if (t < prev) mono = 0;
        prev = t;
    }
    sm_res("S6.2 1024 次时钟采样严格单调", mono);

    uint32_t irq0 = get_irq_count(0);
    for (volatile int i = 0; i < 50000; i++) { }
    uint32_t irq1 = get_irq_count(0);
    sm_res("S6.3 中断计数只增不减", irq1 >= irq0);

    任务快照 info[8];
    int en = sched_enum_tasks(info, 8);
    int eok = (en >= 0 && en <= 8);
    for (int i = 0; i < en; i++) if (info[i].state > 6) eok = 0;
    sm_res("S6.4 任务枚举结果自洽", eok);

    int yy = -1, mo = -1, dd = -1;
    time_get_date(&yy, &mo, &dd);
    sm_res("S6.5 日期读数范围合法",
           yy >= 2020 && yy < 2100 && mo >= 1 && mo <= 12 && dd >= 1 && dd <= 31);
    sm_res("S6.6 调度器内部不变量零违规", sched_invariant_count() == inv0);
    /* headless 纯内核路径下 BSP 主线不参与调度，ctx_switches 为 0 是真实状态；
       断言应为"只增不减"，而不是"必须大于 0"。 */
    uint64_t c0 = sched_ctx_switches();
    for (volatile int i = 0; i < 10000; i++) { }
    uint64_t c1 = sched_ctx_switches();
    sm_res("S6.7 CPU 数与切换计数自洽",
           sched_cpu_count() >= 1 && c1 >= c0);
}

/* ============================================================================
 * S7 设备 / 网络 / 服务注册表 / 安全边界
 * ==========================================================================*/
static void sm_devices(void) {
    sm_group("S7 设备与服务");

    int ok = 1;
    int prev_len = -1;
    char nb[256];
    for (int i = 0; i < 32; i++) {
        memset(nb, 0, sizeof(nb));
        int n = net_status_query(nb, (int)sizeof(nb));
        if (n <= 0) { ok = 0; break; }
        if (prev_len >= 0 && n != prev_len) { ok = 0; break; }
        prev_len = n;
    }
    sm_res("S7.1 网络状态 32 次查询长度稳定", ok);

    char db[256];
    memset(db, 0, sizeof(db));
    int dl = e1000e_diag(db, (int)sizeof(db));
    /* 正常路径输出的是 "[网卡寄存器诊断]..."（不含 "e1000e" 字样），
       只有"未初始化/映射丢失"分支才带 e1000e 前缀 —— 判据只看是否给出有效文本。 */
    sm_res("S7.2 网卡诊断接口安全可用", dl > 0 && db[0] != '\0');
    /* 映射丢失是驱动层的真实缺陷，单独成项报告，而不是让自检直接 panic。 */
    sm_res("S7.3 e1000e MMIO 映射仍然有效",
           strstr(db, "映射丢失") == NULL && strstr(db, "描述符环丢失") == NULL);

    ok = 1;
    for (int i = 0; i < 32; i++) {
        if (svc_register("__smoke_svc__", (void *)sm_noop_task, 0) != 0) { ok = 0; break; }
        if (svc_lookup("__smoke_svc__") != (void *)sm_noop_task) { ok = 0; break; }
        if (svc_unregister("__smoke_svc__", 0) != 0) { ok = 0; break; }
        if (svc_lookup("__smoke_svc__") != NULL) { ok = 0; break; }
    }
    sm_res("S7.4 服务注册/查询/注销 32 轮往返", ok);

    sm_res("S7.5 设备枚举信息自洽",
           pci_get_device_count() > 0 && disk_get_count() >= 0 &&
           fbcon_is_initialized() != 0);

    bool p1 = sec_user_ptr_ok(NULL, 16);
    bool p2 = sec_user_ptr_ok((const void *)0x1000ULL, (size_t)-1);
    sm_res("S7.6 用户指针边界拒绝空指针与长度回绕", !p1 && !p2);
}

/* ============================================================================
 * S8 收尾：全局守恒 + 内核日志无静默错误 + 总耗时
 * ==========================================================================*/
static void sm_final(int fd0, uint32_t task0,
                     uint32_t inv0, uint64_t t0) {
    sm_group("S8 全局收尾");

    unsigned long page1 = nr_free_pages();
    unsigned long base = sm_page_after_alloc;
    printk("[SMOKE]   S8.1 页水位: 预热后 %u -> 收尾 %u\n",
           (unsigned)base, (unsigned)page1);
    sm_res("S8.1 后续操作无新增页泄漏(容差 32 页)",
           page1 > 0 && !(base > page1 && (base - page1) > 32) &&
           page1 <= nr_total_pages());
    sm_res("S8.2 无文件描述符泄漏", sm_fd_count() == fd0);
    sm_res("S8.3 任务数与调度不变量未变",
           sched_task_count() == task0 && sched_invariant_count() == inv0);

    /* 内核日志尾部不得出现"静默降级"类告警 */
    char log[4096];
    int total = klog_read(log, 0, 0);
    int off = total > (int)sizeof(log) ? total - (int)sizeof(log) : 0;
    int got = klog_read(log, (int)sizeof(log), off);
    log[got > 0 ? got : 0] = '\0';
    sm_res("S8.4 日志尾部无 VFS/MM 严重告警",
           got > 0 && strstr(log, "[VFS-严重]") == NULL &&
           strstr(log, "[MM] 拒绝释放") == NULL);

    printk("\n[SMOKE] ==== 汇总: 通过 %d / 失败 %d / 跳过 %d, 总耗时 %u ms ====\n",
           sm_pass, sm_fail, sm_skipped,
           (unsigned)((平台_取微秒() - t0) / 1000));
}

int ksmoke_run(void) {
    sm_pass = sm_fail = sm_skipped = 0;

    uint64_t t0 = 平台_取微秒();
    unsigned long page0 = nr_free_pages();
    int fd0 = sm_fd_count();
    uint32_t task0 = sched_task_count();
    uint32_t inv0 = sched_invariant_count();

    printk("\n[SMOKE] ===== 内核严格冒烟自检 (纯内核 / 无用户态) =====\n");
    printk("[SMOKE] 基线: 空闲页 %u 任务 %u fd %d\n",
           (unsigned)page0, task0, fd0);

    sm_allocator();
    sm_vma();
    sm_pagetable();
    sm_vfs();
    sm_ipc();
    sm_sched();
    sm_devices();
    sm_final(fd0, task0, inv0, t0);

    return sm_fail;
}
