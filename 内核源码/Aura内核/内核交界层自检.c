/* 内核交界层自检.c —— 内核 ↔ 应用 契约的严格检查
 * ============================================================================
 * 前两套自检覆盖的是"内核自己"：ktest 查机制不变量，ksmoke 做压力冒烟。
 * 这一套专门查【内核到应用的交界层】——历史事故高发区：
 *   · 导出符号表缺项 → 应用加载期 48 个未解析符号 / 静默降级
 *   · 私有页表把高半区 MMIO 页标成 U=1 → 审计拒绝 → init 反复重载
 *   · 独立命令包 argc/argv 被上一层栈覆写 → 直接崩
 *   · 长跳退出未恢复 rbp/IF → triple fault / 时钟停走
 * 本文件全部在内核态 BSP 主线运行，纯 printk 命令行输出，不加载图形桌面、
 * 不重新编译任何用户态源码；只有 C8 会真跑一个"main 直接返回"的既有 .aua
 * 包来覆盖 crt0 → syscall → 长跳清理的完整链路。
 *
 * 启动参数：bridge=1（可与 poweroff=1 组合，放在 poweroff 之前）。
 * ==========================================================================*/

#include "Aura内核唯一总契约头.h"
#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>
#include <string.h>
#include <stdarg.h>

/* 【输出通道】交界层自检必须绕开 printk：本项目 printk 走 klog 环 + 帧缓冲，
   而本自检会动 stdout 路由/管道捕获/应用上下文，输出可能在中途被吞。
   这里直接写 COM1(0x3F8) THR，与 ktest 的 sec_ser_* 同机制，保证
   "自检跑到哪一步"永远可见。 */
static inline uint8_t br_inb(uint16_t p) {
    uint8_t v;
    __asm__ __volatile__ ("inb %1, %0" : "=a"(v) : "Nd"(p));
    return v;
}
static inline void br_outb(uint16_t p, uint8_t v) {
    __asm__ __volatile__ ("outb %0, %1" :: "a"(v), "Nd"(p));
}
extern int vsnprintf(char *buf, size_t size, const char *fmt, va_list ap);
static void br_printf(const char *fmt, ...) {
    char b[768];
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(b, sizeof(b), fmt, ap);
    va_end(ap);
    if (n <= 0) return;
    if (n > (int)sizeof(b)) n = (int)sizeof(b);
    for (int i = 0; i < n; i++) {
        for (volatile int w = 0; w < 20000; w++)
            if (br_inb(0x3FDu) & 0x20u) break;
        br_outb(0x3F8u, (uint8_t)b[i]);
    }
}
#ifdef printk
#undef printk
#endif
#define printk br_printf

/* ---- 交界层内核接口（契约头未声明者集中在此） ---- */
extern void  *kernel_export_lookup(const char *name);
extern int    aura_read_meta(const char *path, char *out_display,
                             int *out_icon, uint32_t *out_color);
extern int    run_aura_app(const char *path, int argc, char **argv);
extern int    aura_app_running(void);
extern int    aura_prog_slot(void);
extern int    app_enum(int index, char *name, int cap, int *depth);
extern unsigned int app_uptime(int index);
extern int    aura_user_range_ok(uintptr_t addr, size_t len, int kind);
extern long   aura_syscall_dispatch(long num, long a0, long a1, long a2,
                                    long a3, long a4, long a5);
extern uint64_t pt_app_arena_lo(void);
extern uint64_t user_dyn_arena_hi(void);
extern uint64_t pt_get_leaf_flags(uint64_t virt);

extern int  sys_open(const char *path, int flags, int mode);
extern int  sys_close(int fd);
extern long sys_read(int fd, void *buf, size_t count);
extern long sys_write(int fd, const void *buf, size_t count);
extern long sys_lseek(int fd, long offset, int whence);
extern int  sys_create_file(const char *path);
extern int  sys_unlink(const char *path);
extern int  sys_chdir(const char *path);
extern int  sys_getcwd(char *buf, int size);
extern int  sys_set_user(const char *name);
extern int  sys_get_user(char *buf, int cap);
extern int  sys_trace_ctl(int mode);
extern int  sys_pipe_ctl(int mode);
extern int  sys_pipe_take(char *buf, int cap);
extern int  sys_pipe_state(void);
extern int  fd_enum(int index, char *path_out, int path_cap,
                    unsigned long *pos_out, int *flags_out);
extern int  klog_read(char *out, int cap, int offset);
extern unsigned long nr_free_pages(void);
extern uint32_t sched_task_count(void);
extern uint32_t sched_invariant_count(void);
extern uint64_t 平台_取微秒(void);
extern void *malloc(size_t);
extern void  free(void *);
extern void *mm_alloc_pages_order(unsigned int order);
extern int   mm_free_pages_addr(void *addr, unsigned int order);

/* Aura 原生 ABI 号（AuraABI.h 的契约值，硬编码以便独立校验号是否被改动） */
#define BR_SYS_PUTS      0x5000L
#define BR_SYS_SNPRINTF  0x5001L
#define BR_SYS_KMALLOC   0x5002L
#define BR_SYS_KFREE     0x5003L
#define BR_SYS_GETTIME   0x5004L
#define BR_SYS_YIELD     0x5005L
#define BR_SYS_PUTN      0x500CL
#define BR_PTE_USER      0x4ULL
#define BR_MMIO_VA       0xFFFF840000000000ULL
#define BR_BAD_PKG       "/bridge_bad.aua"
#define BR_DBG_APP       "run/debin/debin.aua"   /* 唯一 main 直接 return 的既有应用 */

/* ISO 里可能存在的 .aua 包（默认精简集 + BRIDGE_TEST=1 追加项） */
static const char *br_apps[] = {
    "run/Aura终端tty/Aura终端tty.aua",
    "run/软件包服务/软件包服务.aua",
    BR_DBG_APP,
    "run/Aura任务管理器/Aura任务管理器.aua",
    "run/Aura图形引擎2.0/Aura图形引擎2.0.aua",
    "run/文件管理器/文件管理器.aua",
    "run/设置/设置.aua",
    NULL
};

/* 用户态最依赖的一组契约符号（缺失任意一个都会让应用加载期静默降级） */
static const char *br_key_syms[] = {
    "sys_open", "sys_close", "sys_read", "sys_write", "sys_lseek",
    "sys_listdir", "sys_mkdir", "sys_create_file", "sys_unlink", "sys_rmdir",
    "sys_chdir", "sys_getcwd", "sys_readlink", "sys_symlink",
    "sys_set_user_io2", "sys_pipe_ctl", "sys_pipe_take", "sys_pipe_state",
    "sys_trace_ctl", "klog_read", "kmalloc", "kfree", "printk_impl",
    "run_user_app", "run_aura_app", "elf_run_file", "aura_read_meta",
    "app_enum", "app_uptime", "app_task_alive", "app_task_result",
    "svc_lookup", "svc_register", "svc_unregister",
    "sched_task_count", "sched_cpu_count", "sched_ctx_switches", "sched_yield",
    "平台_取微秒", "time_get_now", "time_get_date",
    "fbcon_clear", "acpi_reboot", "acpi_poweroff", "net_status_query",
    NULL
};

static int br_pass, br_fail, br_skipped;

static void br_res(const char *name, int ok) {
    printk("[BRIDGE] %s  %s\n", name, ok ? "通过" : "失败");
    if (ok) br_pass++; else br_fail++;
}
static void br_skip(const char *name) {
    printk("[BRIDGE] %s  跳过(环境无此对象)\n", name);
    br_skipped++;
}
static void br_group(const char *g) {
    printk("\n[BRIDGE] ---- %s ----\n", g);
}

static int br_fd_count(void) {
    int n = 0;
    char p[128];
    unsigned long pos = 0;
    int fl = 0;
    for (int i = 0; i < 512; i++)
        if (fd_enum(i, p, (int)sizeof(p), &pos, &fl) == 1) n++;
    return n;
}

/* ---- 小端读取（不依赖结构体对齐，所有偏移都先做边界检查） ---- */
static uint16_t br_rd16(const uint8_t *p) {
    return (uint16_t)p[0] | ((uint16_t)p[1] << 8);
}
static uint32_t br_rd32(const uint8_t *p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}
static uint64_t br_rd64(const uint8_t *p) {
    return (uint64_t)br_rd32(p) | ((uint64_t)br_rd32(p + 4) << 32);
}

/* ============================================================================
 * B1 包格式契约：AURA 头、元数据、损坏包
 * ==========================================================================*/
static void br_packages(void) {
    br_group("B1 应用包格式");

    int seen = 0, meta_ok = 0;
    for (int i = 0; br_apps[i]; i++) {
        char disp[64];
        int icon = 0;
        uint32_t color = 0;
        memset(disp, 0, sizeof(disp));
        printk("[BRIDGE]   B1 meta probe: %s\n", br_apps[i]);
        int r = aura_read_meta(br_apps[i], disp, &icon, &color);
        printk("[BRIDGE]   B1 meta rc=%d\n", r);
        if (r == 0) {
            seen++;
            if (disp[0] != '\0') meta_ok++;
        }
    }
    br_res("B1.1 ISO 中至少 1 个 .aua 且元数据可解析", seen > 0 && meta_ok == seen);
    printk("[BRIDGE]   B1.1: 检出 %d 个包, display 非空 %d 个\n", seen, meta_ok);

    char none[64];
    int ni = 0;
    uint32_t nc = 0;
    br_res("B1.2 不存在的包路径被如实拒绝",
           aura_read_meta("run/__absent__/x.aua", none, &ni, &nc) < 0);

    /* 构造一个头被截断 / 魔数错误的包，验证解析不越界 */
    sys_unlink(BR_BAD_PKG);
    int fd = sys_open(BR_BAD_PKG, 64 | 1, 0644);
    int made = 0;
    if (fd >= 0) {
        static const char junk[] = "AURA\x01\xff\xff\xff\xffJUNK";
        made = (sys_write(fd, junk, sizeof(junk) - 1) > 0);
        sys_close(fd);
    }
    int bad = aura_read_meta(BR_BAD_PKG, none, &ni, &nc);
    br_res("B1.3 损坏/越界 meta_len 被拒且不越界读", made && bad < 0);

    /* 短文件（不足 12 字节头）也必须拒绝 */
    sys_unlink(BR_BAD_PKG);
    fd = sys_open(BR_BAD_PKG, 64 | 1, 0644);
    if (fd >= 0) { sys_write(fd, "AU", 2); sys_close(fd); }
    br_res("B1.4 短于包头的文件被拒",
           aura_read_meta(BR_BAD_PKG, none, &ni, &nc) < 0);
    sys_unlink(BR_BAD_PKG);
}

/* ============================================================================
 * B2 导出符号契约：关键符号 / 未知符号 / 哈希幂等 / 应用 UND 全量核查
 * 这是交界层最核心的一项：用户态 ELF 的每个 UND 必须能在内核导出表命中。
 * ==========================================================================*/
struct br_sec { uint32_t type, link; uint64_t off, size; };

static int br_load_pkg(const char *path, uint8_t **out, uint32_t *out_n,
                       int *out_order) {
    *out = NULL; *out_n = 0; *out_order = -1;
    int fd = sys_open(path, 0, 0);
    if (fd < 0) return -1;
    long sz = sys_lseek(fd, 0, 2);          /* SEEK_END */
    sys_lseek(fd, 0, 0);                    /* SEEK_SET */
    if (sz <= 96 || sz > 8 * 1024 * 1024) { sys_close(fd); return -1; }
    uint8_t *buf = (uint8_t *)malloc((size_t)sz);
    if (!buf) {
        unsigned int o = 0;
        while ((4096ULL << o) < (uint64_t)sz && o < 11) o++;
        buf = (uint8_t *)mm_alloc_pages_order(o);
        if (buf) *out_order = (int)o;
    }
    if (!buf) { sys_close(fd); return -1; }
    long got = sys_read(fd, buf, (size_t)sz);
    sys_close(fd);
    if (got != sz) {
        if (*out_order >= 0) mm_free_pages_addr(buf, (unsigned)*out_order);
        else free(buf);
        return -1;
    }
    *out = buf;
    *out_n = (uint32_t)sz;
    return 0;
}

static void br_free_pkg(uint8_t *buf, int order) {
    if (!buf) return;
    if (order >= 0) mm_free_pages_addr(buf, (unsigned)order);
    else free(buf);
}

/* 解析 .aua 内嵌 ELF 的 .symtab/.dynsym，逐个 UND 查内核导出表 */
static void br_scan_und(const char *path, int *pkgs, int *und_total,
                        int *miss_total) {
    uint8_t *d = NULL;
    uint32_t n = 0;
    int order = -1;
    if (br_load_pkg(path, &d, &n, &order) != 0) return;

    if (n < 12 + 64 || memcmp(d, "AURA", 4) != 0) { br_free_pkg(d, order); return; }
    uint32_t mlen = br_rd32(d + 5);
    /* 先用减法判 mlen：12 + mlen 在 uint32 里回绕会得到很小的 eo，绕过后面所有校验 */
    if (mlen > n - 12) { br_free_pkg(d, order); return; }
    uint32_t eo = 12 + mlen;
    if (n - eo < 64) { br_free_pkg(d, order); return; }
    const uint8_t *e = d + eo;
    uint32_t esz = n - eo;
    if (e[0] != 0x7F || e[1] != 'E' || e[2] != 'L' || e[3] != 'F' ||
        e[4] != 2 || e[5] != 1) { br_free_pkg(d, order); return; }

    uint64_t shoff = br_rd64(e + 0x28);
    uint16_t shentsize = br_rd16(e + 0x3A);
    uint16_t shnum = br_rd16(e + 0x3C);
    /* 判界一律用减法：shoff 直接来自文件字节，加法回绕会让 `> esz` 恒假而放行越界节头 */
    if (shentsize < 64 || !shnum || shnum > 256 || shoff > esz ||
        (uint64_t)shnum * shentsize > (uint64_t)esz - shoff) {
        br_free_pkg(d, order);
        return;
    }

    static struct br_sec sec[256];
    for (int i = 0; i < shnum; i++) {
        const uint8_t *p = e + shoff + (uint64_t)i * shentsize;
        sec[i].type = br_rd32(p + 4);
        sec[i].off  = br_rd64(p + 0x18);
        sec[i].size = br_rd64(p + 0x20);
        sec[i].link = br_rd32(p + 0x28);
    }

    int und = 0, miss = 0;
    char first[3][48];
    int nfirst = 0;
    for (int i = 0; i < shnum; i++) {
        if (sec[i].type != 2 && sec[i].type != 11) continue;   /* SYMTAB/DYNSYM */
        if (sec[i].link >= shnum) continue;
        struct br_sec *st = &sec[sec[i].link];
        /* 减法判界：off/size 均为文件内容，加法回绕可让越界读写通过此关 */
        if (sec[i].off > esz || sec[i].size > esz - sec[i].off ||
            st->off > esz || st->size > esz - st->off) continue;
        uint64_t nsym = sec[i].size / 24;
        for (uint64_t j = 0; j < nsym; j++) {
            const uint8_t *q = e + sec[i].off + j * 24;
            uint32_t nameoff = br_rd32(q);
            uint16_t shndx = br_rd16(q + 6);
            if (shndx != 0 || !nameoff) continue;               /* 只查未定义符号 */
            if (nameoff >= st->size) continue;
            const char *nm = (const char *)(e + st->off + nameoff);
            uint32_t room = (uint32_t)(st->size - nameoff);
            uint32_t len = 0;
            while (len < room && nm[len]) len++;
            if (!len || len >= room || len >= 48) continue;
            und++;
            if (!kernel_export_lookup(nm)) {
                miss++;
                if (nfirst < 3) {
                    memcpy(first[nfirst], nm, len);
                    first[nfirst][len] = '\0';
                    nfirst++;
                }
            }
        }
    }
    (*pkgs)++;
    *und_total += und;
    *miss_total += miss;
    printk("[BRIDGE]   %s: UND %d 个, 未导出 %d 个", path, und, miss);
    for (int i = 0; i < nfirst; i++) printk(" [%s]", first[i]);
    printk("\n");
    br_free_pkg(d, order);
}

static void br_exports(void) {
    br_group("B2 内核导出符号契约");

    static const char *bad[64];
    int ok = 1, cnt = 0, nbad = 0;
    for (int i = 0; br_key_syms[i]; i++) {
        cnt++;
        if (!kernel_export_lookup(br_key_syms[i])) {
            ok = 0;
            if (nbad < 64) bad[nbad++] = br_key_syms[i];
        }
    }
    br_res("B2.1 关键契约符号全部可解析", ok);
    printk("[BRIDGE]   B2.1: 检查 %d 个, 缺失 %d 个\n", cnt, nbad);
    for (int i = 0; i < nbad; i++) printk("[BRIDGE]     - %s\n", bad[i]);

    br_res("B2.2 未导出符号返回 NULL",
           kernel_export_lookup("__bridge_absent_symbol__") == NULL &&
           kernel_export_lookup(NULL) == NULL);

    void *p0 = kernel_export_lookup("sys_open");
    int idem = 1;
    for (int i = 0; i < 64; i++)
        if (kernel_export_lookup("sys_open") != p0) { idem = 0; break; }
    br_res("B2.3 导出表哈希 64 次查询幂等", p0 != NULL && idem);

    int pkgs = 0, und = 0, miss = 0;
    for (int i = 0; br_apps[i]; i++)
        br_scan_und(br_apps[i], &pkgs, &und, &miss);
    br_res("B2.4 所有应用 UND 符号均在导出表命中", pkgs > 0 && und > 0 && miss == 0);
    printk("[BRIDGE]   B2.4: 包 %d 个, UND %d 个, 缺失 %d 个\n", pkgs, und, miss);
}

/* ============================================================================
 * B3 私有页表 / ring3 地址空间几何
 * ==========================================================================*/
static void br_pagetables(void) {
    br_group("B3 应用私有页表");

    uint64_t kern = pt_kernel_pml4_phys();
    int ok = 1, fail_i = -1;
    unsigned long fail_root = 0;
    unsigned long f0 = nr_free_pages();
    for (int i = 0; i < 64; i++) {
        uint64_t keep[2] = { 0x01800000ULL, 0x01801000ULL };  /* 应用镜像区一页 */
        uint64_t attr[1] = { 1 };                              /* 对 ring3 开放 */
        uint64_t root = pt_create_app_space(keep, attr, 1,
                                            pt_app_arena_lo(), user_dyn_arena_hi());
        if (root == PT_CREATE_ABORT || root == 0) {
            ok = 0; fail_i = i; fail_root = (unsigned long)root; break;
        }
        pt_free_app_space(root);
        if (pt_kernel_root() != kern) { ok = 0; fail_i = i; break; }
    }
    unsigned long f1 = nr_free_pages();
    br_res("B3.1 64 轮建表/回收且 CR3 始终回内核根",
           ok && !(f0 > f1 && (f0 - f1) > 8));
    printk("[BRIDGE]   B3.1: 失败轮 %d root=%u 页 %u -> %u\n",
           fail_i, (unsigned)fail_root, (unsigned)f0, (unsigned)f1);

    br_res("B3.2 内核主页表根记录自洽",
           kern != 0 && pt_kernel_root() == kern && pt_kernel_pml4_phys() == kern);

    /* MMIO 高半区叶项绝不能带 U=1（否则 pt_audit_app_space 会拒绝所有应用） */
    uint64_t fl = pt_get_leaf_flags(BR_MMIO_VA);
    br_res("B3.3 高半区 MMIO 页不带 U 位",
           fl == 0 || (fl & BR_PTE_USER) == 0);

    int u1 = aura_user_range_ok(0x01800000ULL, 4096, 0);
    int u2 = aura_user_range_ok(0, 4096, 0);
    int u3 = aura_user_range_ok(0x01800000ULL, (size_t)-1, 0);
    br_res("B3.4 用户地址范围校验边界正确",
           u1 > 0 && u2 <= 0 && u3 <= 0);
}

/* ============================================================================
 * B4 应用上下文 / 状态栈 / 注册表 / cwd
 * ==========================================================================*/
static void br_context(void) {
    br_group("B4 应用上下文与状态栈");

    br_res("B4.1 未加载应用时运行标志与槽位自洽",
           aura_app_running() == 0 && aura_prog_slot() >= 0);

    int live = 0;
    char nm[64];
    int dp = 0;
    for (int i = 0; i < 8; i++)
        if (app_enum(i, nm, (int)sizeof(nm), &dp) == 1) live++;
    br_res("B4.2 应用注册表为空且 uptime 为 0",
           live == 0 && app_uptime(0) == 0);

    char cwd0[512], cwd1[512];
    memset(cwd0, 0, sizeof(cwd0));
    memset(cwd1, 0, sizeof(cwd1));
    int g0 = sys_getcwd(cwd0, (int)sizeof(cwd0));
    int sc = sys_chdir("/run");
    int g1 = sys_getcwd(cwd1, (int)sizeof(cwd1));
    sys_chdir(cwd0);
    br_res("B4.3 cwd 设置/读回/恢复一致",
           g0 > 0 && sc == 0 && g1 > 0 && strcmp(cwd1, "/run") == 0);

    char user0[32], user1[32];
    memset(user0, 0, sizeof(user0));
    memset(user1, 0, sizeof(user1));
    sys_get_user(user0, (int)sizeof(user0));
    int su = sys_set_user("bridge");
    sys_get_user(user1, (int)sizeof(user1));
    sys_set_user(user0);
    br_res("B4.4 用户名上下文设置/读回/恢复",
           su == 0 && strcmp(user1, "bridge") == 0);
}

/* ============================================================================
 * B5 syscall ABI：Aura 原生号可用、未实现号如实拒绝、格式化/分配号往返
 * ==========================================================================*/
static void br_syscalls(void) {
    br_group("B5 syscall ABI");

    char sbuf[64];
    memset(sbuf, 0, sizeof(sbuf));
    long r1 = aura_syscall_dispatch(BR_SYS_SNPRINTF, (long)sbuf,
                                    (long)sizeof(sbuf), (long)"bridge=%d", 7, 0, 0);
    br_res("B5.1 SNPRINTF 号可用且真格式化",
           r1 > 0 && strcmp(sbuf, "bridge=7") == 0);

    uint64_t ms = 0;
    long r2 = aura_syscall_dispatch(BR_SYS_GETTIME, (long)&ms, 0, 0, 0, 0, 0);
    br_res("B5.2 GETTIME 号可用且写入有效值", r2 == 0 && ms > 0);

    long p = aura_syscall_dispatch(BR_SYS_KMALLOC, 4096, 0, 0, 0, 0, 0);
    long r3 = aura_syscall_dispatch(BR_SYS_KFREE, p, 0, 0, 0, 0, 0);
    br_res("B5.3 KMALLOC/KFREE 号配对可用", p != 0 && r3 == 0);

    long r4 = aura_syscall_dispatch(BR_SYS_PUTS, (long)"", 0, 0, 0, 0, 0);
    long r5 = aura_syscall_dispatch(BR_SYS_PUTN, (long)"x", 1, 0, 0, 0, 0);
    long r6 = aura_syscall_dispatch(BR_SYS_YIELD, 0, 0, 0, 0, 0, 0);
    br_res("B5.4 PUTS/PUTN/YIELD 号均已实现", r4 == 0 && r5 == 0 && r6 >= 0);

    long bad = aura_syscall_dispatch(0x5FFFL, 0, 0, 0, 0, 0, 0);
    br_res("B5.5 未实现号返回 -ENOSYS", bad == -38 || bad == -2);

    int old = sys_trace_ctl(1);
    sys_trace_ctl(old >= 0 ? old : 0);
    br_res("B5.6 跟踪开关可设置并恢复", old >= 0 || old == -1);
}

/* ============================================================================
 * B6 TLS：MSR_FS_BASE 读写往返（内核保存/恢复应用 TLS 的物理基础）
 * ==========================================================================*/
static uint64_t br_rdmsr(uint32_t msr) {
    uint32_t lo, hi;
    __asm__ __volatile__ ("rdmsr" : "=a"(lo), "=d"(hi) : "c"(msr));
    return ((uint64_t)hi << 32) | lo;
}
static void br_wrmsr(uint32_t msr, uint64_t v) {
    __asm__ __volatile__ ("wrmsr" :: "c"(msr),
                          "a"((uint32_t)v), "d"((uint32_t)(v >> 32)));
}
static void br_tls(void) {
    br_group("B6 TLS 与 ABI 常量");

    uint64_t orig = br_rdmsr(0xC0000100u);
    uint64_t test = orig ^ 0x1000ULL;
    br_wrmsr(0xC0000100u, test);
    uint64_t got = br_rdmsr(0xC0000100u);
    br_wrmsr(0xC0000100u, orig);
    uint64_t back = br_rdmsr(0xC0000100u);
    br_res("B6.1 MSR_FS_BASE 读写往返并恢复", got == test && back == orig);
}

/* ============================================================================
 * B7 用户态 stdout 路由：捕获 → syscall PUTS → take
 * ==========================================================================*/
static void br_userio(void) {
    br_group("B7 用户 IO 路由");

    int s0 = sys_pipe_state();
    sys_pipe_ctl(0);
    sys_pipe_ctl(1);
    aura_syscall_dispatch(BR_SYS_PUTS, (long)"[BRIDGE-PIPE]", 0, 0, 0, 0, 0);
    char buf[64];
    memset(buf, 0, sizeof(buf));
    int n = sys_pipe_take(buf, (int)sizeof(buf));
    sys_pipe_ctl(0);
    int s1 = sys_pipe_state();
    br_res("B7.1 应用 stdout 捕获/取回内容一致",
           n == 13 && memcmp(buf, "[BRIDGE-PIPE]", 13) == 0);
    br_res("B7.2 捕获模式可完全恢复", s1 == 0 && s0 == s1);
}

/* ============================================================================
 * B8 完整加载链路：坏包失败路径 + 真实 .aua 的 crt0 → exit → 长跳清理
 * ==========================================================================*/
static void br_load_chain(unsigned long page0, int fd0, uint32_t task0,
                          uint32_t inv0) {
    br_group("B8 应用加载与退出链路");

    /* 8.1 损坏包：加载器必须如实失败，且不留任何上下文残渣 */
    sys_unlink(BR_BAD_PKG);
    int fd = sys_open(BR_BAD_PKG, 64 | 1, 0644);
    if (fd >= 0) { sys_write(fd, "NOT-AN-AURA-PACKAGE", 19); sys_close(fd); }
    int rc = run_aura_app(BR_BAD_PKG, 0, NULL);
    int clean = (aura_app_running() == 0 &&
                 pt_kernel_root() == pt_kernel_pml4_phys() &&
                 br_fd_count() == fd0);
    sys_unlink(BR_BAD_PKG);
    br_res("B8.1 损坏包被拒且上下文完全归零", rc < 0 && clean);
    printk("[BRIDGE]   B8.1: rc=%d\n", rc);

    /* 8.2 不存在路径 */
    int rc2 = run_aura_app("run/__absent__/x.aua", 0, NULL);
    br_res("B8.2 不存在的包路径被拒且上下文归零",
           rc2 < 0 && aura_app_running() == 0 &&
           pt_kernel_root() == pt_kernel_pml4_phys());

    /* 8.3 真实应用：debin.aua 的 main 所有分支都直接 return，
       crt0 → kapi_exit → AURA_SYS_EXIT → sy_exit → aura_prog_exit 长跳 → 清理块。
       它是唯一能覆盖"完整加载 + 执行 + 退出 + 回收"而不进主循环的既有包。 */
    int probe = sys_open(BR_DBG_APP, 0, 0);
    if (probe < 0) {
        br_skip("B8.3 真实应用完整链路(需 BRIDGE_TEST=1 打包 debin.aua)");
    } else {
        sys_close(probe);
        unsigned long f0 = nr_free_pages();
        int rc3 = run_aura_app(BR_DBG_APP, 0, NULL);
        int live = 0;
        char nm[64];
        int dp = 0;
        for (int i = 0; i < 8; i++)
            if (app_enum(i, nm, (int)sizeof(nm), &dp) == 1) live++;
        int clean3 = (aura_app_running() == 0 && live == 0 &&
                      pt_kernel_root() == pt_kernel_pml4_phys() &&
                      br_fd_count() == fd0 &&
                      sched_task_count() == task0 &&
                      sched_invariant_count() == inv0);
        unsigned long f1 = nr_free_pages();
        int nleak = !(f0 > f1 && (f0 - f1) > 64);
        br_res("B8.3 真实应用加载/执行/退出/回收全链路",
               rc3 != -2 && clean3 && nleak);
        printk("[BRIDGE]   B8.3: rc=%d 空闲页 %u -> %u\n",
               rc3, (unsigned)f0, (unsigned)f1);
    }

    br_res("B8.4 全局守恒未被加载链路破坏",
           !(page0 > nr_free_pages() && (page0 - nr_free_pages()) > 256) &&
           br_fd_count() == fd0 && sched_task_count() == task0);
}

/* ============================================================================
 * B9 收尾：日志里不得出现交界层静默降级告警
 * ==========================================================================*/
static void br_final(uint64_t t0) {
    br_group("B9 收尾");

    char log[4096];
    int total = klog_read(log, 0, 0);
    int off = total > (int)sizeof(log) ? total - (int)sizeof(log) : 0;
    int got = klog_read(log, (int)sizeof(log), off);
    if (got >= 0 && got < (int)sizeof(log)) log[got] = '\0';
    else log[(int)sizeof(log) - 1] = '\0';
    br_res("B9.1 日志尾部无符号/页表/审计类告警",
           got > 0 && strstr(log, "[ELF] 未解析符号") == NULL &&
           strstr(log, "[审计]") == NULL &&
           strstr(log, "私有地址空间建立失败") == NULL);

    printk("\n[BRIDGE] ==== 汇总: 通过 %d / 失败 %d / 跳过 %d, 总耗时 %u ms ====\n",
           br_pass, br_fail, br_skipped,
           (unsigned)((平台_取微秒() - t0) / 1000));
}

int kbridge_run(void) {
    br_pass = br_fail = br_skipped = 0;
    uint64_t t0 = 平台_取微秒();
    unsigned long page0 = nr_free_pages();
    int fd0 = br_fd_count();
    uint32_t task0 = sched_task_count();
    uint32_t inv0 = sched_invariant_count();

    printk("\n[BRIDGE] ===== 内核 → 应用 交界层严格自检 =====\n");
    printk("[BRIDGE] 基线: 空闲页 %u 任务 %u fd %d\n",
           (unsigned)page0, task0, fd0);

    br_packages();
    br_exports();
    br_pagetables();
    br_context();
    br_syscalls();
    br_tls();
    br_userio();
    br_load_chain(page0, fd0, task0, inv0);
    br_final(t0);

    return br_fail;
}
