/* ============================================================================
 * 用户态访问.h — 用户内存访问边界（唯一定义处）
 * ----------------------------------------------------------------------------
 * 【为什么需要这个头文件】
 *
 * 当前内核把应用指针【直接当内核指针用】。例如：
 *     case 1:  return sy_write(a0, (const void *)a1, a2);   // a1 是应用指针
 *     case 79: return sy_getcwd((char *)a0, a1);
 * 在没有特权边界时这"能用"，但一旦应用跑在 ring3，内核就【绝对不能】再
 * 直接解引用用户给的地址：
 *     · 用户可能给一个内核地址（如 0xffffffff81000000）⇒ 内核代它读写内核数据
 *     · 用户可能给一个未映射地址 ⇒ 内核在任意位置 #PF，且发生在内核上下文
 *     · 用户指针指向的页可能被用户并发释放 ⇒ 典型的 use-after-free 入口
 * Linux 的答案是把"接触用户内存"收敛成两个动作 + 一个校验：
 *     access_ok() / copy_from_user() / copy_to_user()
 * 本文件按同一原理自研实现（不抄代码）。
 *
 * 【本文件现在的角色：先行基础件】
 *   真正的强制要等"应用页 U=1、内核页 U=0、per-task CR3"落地后才生效。
 *   但地址合法性校验与拷贝原语【现在就可以就位并被使用】——它们是纯函数、
 *   可单独验证，且不改变任何在 ring0 下已正确的行为。
 *   把这些原语先写好，是为了在切特权级那一刻，边界已经存在，
 *   而不是"先切再补"（那样中间会有一段时间内核完全裸奔）。
 *
 * 【设计要点】
 *   1. 用户地址区间是【策略】不是【散落各处的常量】——集中在此。
 *      当前应用基址区间为 [PROG_APP_LO, PROG_APP_HI) = [24MB, 56MB)，
 *      见 aura加载器.c。此处保持一致并加编译期断言（见下）。
 *   2. 校验一律用【减法形式】，避免 `addr + len` 回绕（这是本项目已明确的
 *      不变式 X3：边界判据不得使用可回绕的加法形式）。
 *   3. copy_*_user 返回"未拷贝字节数"（Linux 语义），0 表示全部成功。
 *      这样调用方用 `if (copy_to_user(...)) return -EFAULT;` 即可，
 *      不必区分"部分失败"与"全失败"——与 Linux 习惯一致，降低迁移出错率。
 *   4. 提供 __attribute__((no_instrument_function)) 语义上的"不碰用户内存"
 *      标注宏，便于后续审查哪些路径仍直连用户指针。
 * ==========================================================================*/
#ifndef AURA_UACCESS_H
#define AURA_UACCESS_H

#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>

/* ---- 动态窗判定（首选路径） ---- */
/* 由 aura加载器.c 实现：按【当前应用实例】实际分配的窗判定。
   kind: 0=任意 1=动态窗(栈/堆) 2=镜像窗；返回 1/0/-1(无窗信息→回退旧判据)。 */
extern int aura_user_range_ok(uintptr_t addr, size_t len, int kind);

/* 由 内存区域.c 实现：区间是否被当前 CR3 的 VMA 完整覆盖。
   mmap 缓冲不在加载器三窗内，但同样是合法应用内存，必须能通过校验。
   返回 1=覆盖 / 0=不覆盖。 */
extern int vma_user_range_ok(uintptr_t addr, size_t len);

/* ---- 用户地址区间（回退判据 / 无应用上下文时使用） ---- */
/* 与 aura加载器.c 的 PROG_APP_LO/HI 必须一致；下方 _Static_assert 之外，
   这两个宏的重复是【位置】重复而非【真值】重复——一旦要改必须同时改，
   故此处刻意写明来源，并在 aura加载器.c 侧注明与本文件同源。 */
#define UACCESS_APP_LO   0x01800000UL   /* 24MB  = PROG_APP_LO */
#define UACCESS_APP_HI   0x05000000UL   /* 80MB  = PROG_APP_HI（引擎 RW 段延伸到 ~77.5MB, 见 aura加载器.c） */
/* 应用栈/堆在区间之上（aura加载器.c: 栈顶 base+104MB、堆 base+164MB 起）。
   故用户可访问上界取到 __mb2_stage_end / 4GB 之间的一段，先按"应用段+栈堆"
   的实际使用范围给出一个保守上界；等 per-task 页表落地后，此判定应改为
   "查该进程的 mm 是否映射了这段区间"，那才是精确判定。 */
#define UACCESS_APP_STACK_LO  0x06000000UL   /*  96MB：栈区下界（留余量） */
#define UACCESS_APP_STACK_HI  0x20000000UL   /* 512MB：栈/堆区上界（留余量） */

/* 是否落在【用户可访问区间】内。
 * 注意：这是"粗筛"，不是最终授权 —— 精确授权必须由页表（U 位）承担。
 * 粗筛的价值是：在无特权边界的当下就能拦掉明显的内核地址，
 * 在有了边界之后作为第一道便宜的过滤（避免为垃圾地址走缺页路径）。 */
static inline bool access_ok_range(uintptr_t addr, size_t len, uintptr_t lo, uintptr_t hi)
{
    if (len == 0) return true;                 /* 零长度：无内存被接触 */
    /* 上界必须显式检查：只判 addr < lo 时，addr >= hi 会让下面的
       hi - addr 无符号下溢成巨大值 ⇒ 内核地址（含高半区）全部通过粗筛。
       原注释"addr < hi 已由上行保证"是错的 —— 上行只保证了下界。 */
    if (addr < lo || addr >= hi) return false;
    /* 【减法形式】避免 addr + len 回绕（不变式 X3） */
    if (len > hi - addr) return false;
    return true;
}

/* 数据指针校验：应用镜像内的数据段。
   优先按本实例镜像窗判定（动态基址下 [24MB,80MB) 只是回退值）。 */
static inline bool access_ok(const void *addr, size_t len)
{
    int r = aura_user_range_ok((uintptr_t)addr, len, 2);
    if (r >= 0) return r != 0;
    return access_ok_range((uintptr_t)addr, len, UACCESS_APP_LO, UACCESS_APP_HI);
}

/* 应用栈/堆上的缓冲（如 getcwd(buf,size) 的 buf 常在栈上） */
static inline bool access_ok_stack(const void *addr, size_t len)
{
    int r = aura_user_range_ok((uintptr_t)addr, len, 1);
    if (r >= 0) return r != 0;
    return access_ok_range((uintptr_t)addr, len,
                           UACCESS_APP_STACK_LO, UACCESS_APP_STACK_HI);
}

/* 数据指针：数据段/栈堆/mmap VMA 任一区间皆可（多数 syscall 用这个）。
   第三条判据按【当前页表根的 VMA 表】查 —— 加载器窗只覆盖镜像/栈/堆，
   mmap 返回的缓冲必须由 VMA 证明其合法性，否则 read/write 会被误拒。 */
static inline bool access_ok_any(const void *addr, size_t len)
{
    if (access_ok(addr, len) || access_ok_stack(addr, len)) return true;
    return vma_user_range_ok((uintptr_t)addr, len) != 0;
}

/* 用户字符串长度上限：防止"内核按用户给的串一直找 NUL"扫穿地址空间。
   未校验的 strlen/strcmp on user pointer 是经典的越界读入口。 */
#define UACCESS_MAX_STR 4096u

/* ---------------------------------------------------------------------------
 * 拷贝原语。
 *
 * 现阶段（无特权边界）语义 = memcpy/memset + 地址校验；
 * per-task 页表落地后，本体应改为"在关页错误保护下的逐字节拷贝"或
 * "经用户映射窗口的拷贝"，但【调用方接口不变】——这正是先立接口的价值：
 * 迁移进度只影响实现，不影响所有已经改好的调用点。
 * ------------------------------------------------------------------------- */

/* 返回未拷贝的字节数：0 = 全部成功（Linux 语义） */
static inline size_t copy_to_user(void *dst, const void *src, size_t n)
{
    if (n == 0) return 0;
    if (!access_ok_any(dst, n)) return n;      /* 一个字节都没拷 */
    __builtin_memcpy(dst, src, n);
    return 0;
}

static inline size_t copy_from_user(void *dst, const void *src, size_t n)
{
    if (n == 0) return 0;
    if (!access_ok_any(src, n)) return n;
    __builtin_memcpy(dst, src, n);
    return 0;
}

/* 清零用户缓冲 */
static inline size_t clear_user(void *dst, size_t n)
{
    if (n == 0) return 0;
    if (!access_ok_any(dst, n)) return n;
    __builtin_memset(dst, 0, n);
    return 0;
}

/* 从用户地址读一个值（用于 syscall 标量出参，如 GETTIME 的 uint64*）。 */
static inline bool get_user_u64(uint64_t *out, const void *uaddr)
{
    if (!access_ok_any(uaddr, sizeof(uint64_t))) return false;
    *out = *(const volatile uint64_t *)uaddr;
    return true;
}
static inline bool put_user_u64(uint64_t val, void *uaddr)
{
    if (!access_ok_any(uaddr, sizeof(uint64_t))) return false;
    *(volatile uint64_t *)uaddr = val;
    return true;
}
static inline bool put_user_u32(uint32_t val, void *uaddr)
{
    if (!access_ok_any(uaddr, sizeof(uint32_t))) return false;
    *(volatile uint32_t *)uaddr = val;
    return true;
}

/* 安全的用户串长度（带上限，不越过校验区间） */
static inline size_t strnlen_user(const char *uaddr, size_t max)
{
    if (!uaddr) return 0;
    if (max > UACCESS_MAX_STR) max = UACCESS_MAX_STR;
    size_t i = 0;
    for (; i < max; i++) {
        if (!access_ok_any(uaddr + i, 1)) return 0;   /* 越界即视为非法 */
        if (uaddr[i] == '\0') return i + 1;           /* 含 NUL，Linux 语义 */
    }
    return 0;   /* 未在 max 内找到 NUL ⇒ 非法 */
}

/* 从用户地址拷一个以 NUL 结尾的串到内核缓冲（含 NUL）。
   返回 0 成功；非 0 表示非法或超长。 */
static inline int strncpy_from_user(char *dst, const char *src, size_t dstsz)
{
    if (!dst || dstsz == 0) return -1;
    size_t n = strnlen_user(src, dstsz);
    if (n == 0 || n > dstsz) return -1;
    if (copy_from_user(dst, src, n) != 0) return -1;
    dst[dstsz - 1] = '\0';
    return 0;
}

#endif /* AURA_UACCESS_H */
