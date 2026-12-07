// ============================================================================
/* 注释规则：二字词语，四字成语，五字短语，极简明了，只述所为，不作解释。 */
// AuraOS 用户动态地址空间分配器（栈/堆的唯一分配源）
// ----------------------------------------------------------------------------
// 为什么需要它：旧实现把栈/堆按"应用基址 + 固定偏移"算出来，
//   base 间隔远小于堆窗宽度 ⇒ 两个应用的堆窗必然重叠，扩堆时 memset 会
//   静默覆盖邻居的内存。这里改为【单一分配源】：所有动态窗都从同一个区间
//   按首次适配分配，窗与窗之间强制留隔离页，分配时断言不相交。
//
// 区间与物理的关系：本内核应用区仍是恒等映射（VA=PA），所以窗口在虚拟上
// 唯一即物理上唯一。整段区间在 mm_init 之前由内核入口整段预留
// (mm_reserve_phys_range)，buddy 永不发放 ⇒ 不会被内核分配撞上。
//
// 单核前提：内核当前只有一颗 CPU，互斥用"关中断"即可；若将来 SMP，
// 这里要换成自旋锁。
// ============================================================================

#include <stdint.h>

/* 【自洽改造】优先向模块总线要"应用区范围"；总线未注册时回退
   直接调用（早期初始化顺序保护）。这样本模块不再依赖页表管理的符号。 */
static void 页表范围_总线(uint64_t *低, uint64_t *高)
{
    extern long 模块总线_调用(uint16_t, uint16_t, void *, uint32_t, void *, uint32_t);
    extern uint64_t pt_app_arena_lo(void);
    extern uint64_t pt_app_arena_hi(void);
    struct { uint64_t 低, 高; } 答 = { 0, 0 };
    if (模块总线_调用(0x0901u, 0x0001u, (void *)0, 0, &答, sizeof(答)) >= 0) {
        *低 = 答.低; *高 = 答.高;
        return;
    }
    *低 = pt_app_arena_lo();
    *高 = pt_app_arena_hi();
}
#include <stdbool.h>
#include "Aura内核唯一总契约头.h"

#define USER_DYN_HI   0x10000000UL   /* 256MB：MMAP_AREA 下界，避免与 mmap 虚拟区重叠 */
#define USER_DYN_GAP  0x200000UL     /* 内核终点之后再留 2MB，防 bss 增长/对齐回退 */
#define USER_GUARD    0x1000UL       /* 窗口两端各留一页：越界即 #PF，不会踩到邻居 */
#define MM_WIN_MAX    64   /* 每应用 3 窗（镜像/栈/堆），8 层嵌套 + 常驻服务需要余量 */

#define KIND_STACK    1
#define KIND_HEAP     2
#define KIND_IMAGE    3   /* 应用镜像窗：基址不再查表，与栈/堆同一分配源 */

/* 【去魔数】动态区下界不再写死 96MB：旧值只是"当时内核终点 88MB
 * 的经验值"，内核一旦长过 96MB，栈/堆窗就会直接压进内核 .bss。现在由链接器
 * 符号 _kernel_end 推导：align2M(kernel_end + 2MB)，并保证不低于镜像区上界。
 * 该函数在 mm_init 之前被内核入口调用（整段预留），此时尚未有动态分配，安全。 */
static uint64_t g_dyn_lo, g_dyn_hi;
static int g_dyn_checked;

static void user_dyn_check(void) {
    if (g_dyn_checked) return;
    g_dyn_checked = 1;
    extern uint64_t pt_kernel_end_phys(void);
    extern uint64_t pt_app_arena_hi(void);
    uint64_t kend = pt_kernel_end_phys();
    uint64_t lo = (kend + USER_DYN_GAP + 0x1FFFFFULL) & ~0x1FFFFFULL;
    uint64_t img_hi;
    { uint64_t 低_, 高_; 页表范围_总线(&低_, &高_); img_hi = 高_; (void)低_; }
    if (lo < img_hi) lo = (img_hi + 0x1FFFFFULL) & ~0x1FFFFFULL;
    g_dyn_lo = lo;
    /* 【修复】上界不能只写死 256MB。
       该区间在 mm_init 之前被整段从伙伴系统预留（内核入口 mm_reserve_phys_range），
       若机器物理内存不足 256MB，预留会越过真实 RAM —— 越界部分要么被静默
       丢弃（窗口落到不存在的物理页上），要么在分配/清零时写空。
       这里按页分配器报告的物理上界收敛，取 2MB 对齐。 */
    {
        extern uint64_t mm_total_pages(void);
        extern uint64_t mm_phys_base(void);
        uint64_t npages = mm_total_pages();
        uint64_t ram_hi = npages ? (mm_phys_base() + npages * 0x1000ULL) : 0;
        g_dyn_hi = USER_DYN_HI;
        if (ram_hi && ram_hi > mm_phys_base() && g_dyn_hi > ram_hi)
            g_dyn_hi = ram_hi & ~0x1FFFFFULL;
    }
    if (g_dyn_lo >= g_dyn_hi) {
        printk("[地址空间] 致命: 内核终点 %lx 之上无动态区空间，应用将无法装载\n",
               (unsigned long)kend);
        g_dyn_lo = 0;
        g_dyn_hi = 0;
        return;
    }
    printk("[地址空间] 用户动态区=[%lx,%lx) 内核终点=%lx 间隔=%lx (链接符号推导)\n",
           (unsigned long)g_dyn_lo, (unsigned long)g_dyn_hi,
           (unsigned long)kend, (unsigned long)(g_dyn_lo - kend));
}

/* 【双 arena】镜像窗与栈/堆必须落在【不同区间】：
 *   · 镜像区 = 内核 __mb2_stage 暂存区的死亡段 [pt_app_arena_lo, pt_app_arena_hi)，
 *     页表模块 pt_create_app_space() 的镜像窗校验用的就是这一段；
 *   · 动态区 = USER_DYN [96MB,256MB)，给栈/堆，整段已从伙伴系统预留。
 * 旧实现只有 USER_DYN 一个区间，镜像窗也从中分配 —— 于是出现
 * "分配器给 0x6001000，而页表按 [0x1a00000,0x5800000) 校验" 的两把尺，
 * 且镜像窗与栈/堆挤在同一段，互相挤压。 */
extern uint64_t pt_app_arena_lo(void);
extern uint64_t pt_app_arena_hi(void);

static int mm_arena_of(uint32_t kind, uint64_t *out_lo, uint64_t *out_hi) {
    if (kind == KIND_IMAGE) {
        uint64_t a, b;
        页表范围_总线(&a, &b);
        if (!a || b <= a) return -1;      /* 镜像区边界推导失败 → 拒绝分配 */
        *out_lo = a;
        *out_hi = b;
        return 0;
    }
    user_dyn_check();
    *out_lo = g_dyn_lo;
    *out_hi = g_dyn_hi;
    if (!g_dyn_lo || g_dyn_hi <= g_dyn_lo) return -1;
    return 0;
}

static const char *mm_kind_name(uint32_t kind) {
    if (kind == KIND_STACK) return "栈";
    if (kind == KIND_HEAP)  return "堆";
    return "镜像";
}

struct mm_win {
    uint64_t lo, hi;
    uint32_t tid;
    uint32_t kind;
};

static struct mm_win g_win[MM_WIN_MAX];
static int g_win_n;

uint64_t user_dyn_arena_lo(void) { user_dyn_check(); return g_dyn_lo; }
uint64_t user_dyn_arena_hi(void) { user_dyn_check(); return g_dyn_hi; }

static uint64_t mm_irq_save(void) {
    uint64_t f;
    __asm__ __volatile__("pushfq; popq %0; cli" : "=r"(f) :: "memory");
    return f;
}
static void mm_irq_restore(uint64_t f) {
    if (f & 0x200ULL) __asm__ __volatile__("sti" ::: "memory");
}

/* 新窗与任一已登记窗（含其隔离页）相交 ⇒ 打印双方并拒绝。
   分配算法本身已保证不相交，这里是运行期不变式，防的是状态被写坏。 */
static int mm_dyn_intersect(uint64_t lo, uint64_t hi) {
    for (int i = 0; i < g_win_n; i++) {
        uint64_t a = g_win[i].lo - USER_GUARD;
        uint64_t b = g_win[i].hi + USER_GUARD;
        if (lo < b && hi > a) {
            printk("[地址空间] 不变式被破坏: 新窗[%lx,%lx) 与 tid=%u %s窗[%lx,%lx) 相交\n",
                   (unsigned long)lo, (unsigned long)hi,
                   g_win[i].tid, mm_kind_name(g_win[i].kind),
                   (unsigned long)g_win[i].lo, (unsigned long)g_win[i].hi);
            return 1;
        }
    }
    return 0;
}

/* 首次适配（窗表 ≤32 项、按 lo 有序）：从低地址找第一个装得下的空隙。
   选择首次适配而非最佳适配：表小，代价可忽略；且它让低地址保持紧凑、
   高地址成片留给将来更大的窗。 */
static long mm_dyn_alloc_common(uint64_t size, uint32_t kind, uint32_t tid,
                         uint64_t hint, uint64_t *out_lo, uint64_t *out_hi) {
    uint64_t a_lo = 0, a_hi = 0;
    if (!size) return -1;
    /* 向上取整前先验不溢出：size+0xFFF 回绕会得到极小 size（甚至 0），
       随后"分配成功"并返回一个几乎为空的窗口 —— 调用方按原始 size memset
       时直接踩穿邻居窗口。 */
    if (size > (uint64_t)-1 - 0xFFFULL) return -1;
    if (mm_arena_of(kind, &a_lo, &a_hi) != 0) {
        printk("[地址空间] %s 区边界不可用，tid=%u 申请 %lx 失败\n",
               mm_kind_name(kind), tid, (unsigned long)size);
        return -1;
    }
    size = (size + 0xFFFULL) & ~0xFFFULL;
    /* 窗比整个 arena 还大：注定装不下，直接如实拒绝（也把后续 size+GUARD
       的加法限制在安全范围内）。 */
    if (size > a_hi - a_lo) {
        printk("[地址空间] %s区容量 %lx 装不下 %lx（tid=%u）\n",
               mm_kind_name(kind), (unsigned long)(a_hi - a_lo),
               (unsigned long)size, tid);
        return -1;
    }
    uint64_t irq = mm_irq_save();
    if (g_win_n >= MM_WIN_MAX) {
        mm_irq_restore(irq);
        printk("[地址空间] 窗表满(%d)，tid=%u 申请 %lx 失败\n",
               MM_WIN_MAX, tid, (unsigned long)size);
        return -1;
    }

    /* 首次适配：只在【本 arena】已登记的窗之间找空隙。
       窗表按 lo 有序，跨 arena 的窗直接跳过（否则一边的窗会把另一边的
       候选起点顶到高处，两个区互相污染）。
       【换址重试】hint 指定本轮起点；本位序搜索不到时再从 arena 底部补扫一次
       （回绕），保证「换个地址」真的换到了别处，而不是原样重试。 */
    if (hint < a_lo) hint = a_lo;
    if (hint >= a_hi) hint = a_lo;
    hint &= ~0xFFFULL;
    uint64_t lo = 0, hi = 0;
    for (int pass = 0; pass < 2 && !lo; pass++) {
        uint64_t cand = pass ? a_lo : hint;
    for (int i = 0; i <= g_win_n; i++) {
        uint64_t wlo, whi;
        if (i < g_win_n) {
            whi = g_win[i].hi;
            wlo = g_win[i].lo;
            if (whi <= a_lo) continue;      /* 整窗低于本区 */
            /* 【修复】原来这里直接 break：窗表里只要先遇到一个
               "完全在本区上界之上"的窗（跨区的栈/堆窗从 96MB 起，而镜像区
               上界只有 88MB 时就是这种情况），就再也不会检查
               [cand, a_hi) 这段最后的空隙 → 明明有 60MB 空闲却报"无空隙"。
               夹到区上界继续走一次分配检查，等价于把 a_hi 当成末尾哨兵。 */
            if (wlo >= a_hi) { wlo = a_hi; whi = a_hi; }
            if (wlo < a_lo) wlo = a_lo;     /* 跨区窗：夹到本区边界 */
            if (whi > a_hi) whi = a_hi;
        } else {
            wlo = a_hi;
            whi = a_hi;
        }
        /* limit = 下一个占用窗的起点（含隔离页）；cand 起首也要留一页 guard */
        if (wlo > cand && wlo - cand >= size + USER_GUARD) {
            lo = cand + USER_GUARD;
            hi = lo + size;
            break;
        }
        if (whi != a_hi) {
            uint64_t nxt = whi + USER_GUARD;
            if (nxt > cand) cand = nxt;
        }
    }
    }   /* pass */
    if (!lo) {
        mm_irq_restore(irq);
        printk("[地址空间] %s区[%lx,%lx) 无 %lx 的空隙，tid=%u 申请失败\n",
               mm_kind_name(kind), (unsigned long)a_lo, (unsigned long)a_hi,
               (unsigned long)size, tid);
        return -1;
    }
    if (mm_dyn_intersect(lo, hi)) {
        mm_irq_restore(irq);
        return -1;
    }

    /* 按 lo 有序插入 */
    int pos = g_win_n;
    for (int i = 0; i < g_win_n; i++)
        if (g_win[i].lo > lo) { pos = i; break; }
    for (int i = g_win_n; i > pos; i--) g_win[i] = g_win[i - 1];
    g_win[pos].lo = lo;
    g_win[pos].hi = hi;
    g_win[pos].tid = tid;
    g_win[pos].kind = kind;
    g_win_n++;

    *out_lo = lo;
    *out_hi = hi;
    mm_irq_restore(irq);
    { extern int g_boot_verbose;   /* 默认静默：每窗一行会刷屏，bootlog=1 才看 */
      if (g_boot_verbose)
          printk("[地址空间] tid=%u %s窗=[%lx,%lx) guard=%lx\n",
                 tid, mm_kind_name(kind),
                 (unsigned long)lo, (unsigned long)hi, (unsigned long)USER_GUARD); }
    return 0;
}

/* attempt=0 从区底部首次适配；1..3 依次从 1/4、1/2、3/4 处起步（搜索到顶再回绕）。
   换址重试只换 attempt —— 调用方不需要知道 arena 边界，也不会重复拿到同一地址。 */
long mm_dyn_alloc_attempt(uint64_t size, uint32_t kind, uint32_t tid, uint32_t attempt,
                          uint64_t *out_lo, uint64_t *out_hi) {
    uint64_t a_lo = 0, a_hi = 0;
    if (mm_arena_of(kind, &a_lo, &a_hi) != 0) return -1;
    uint64_t hint = a_lo;
    /* 【修复】原实现按 `attempt & 3` 取 1/4、1/2、3/4 四个起点，
       于是 attempt=4 与 0 完全重合、5 与 1 重合…… 调用方的"换址重试"
       在第 4 次之后开始空转（每次都在已经失败过的位置再试一遍），
       而失败代价是每次重新装载整个镜像。
       现在改为按 2MB 连续步进：第 N 次尝试从 N×2MB 处起步，走得足够远
       才可能与上次的结果不同；对 arena 取模保证始终落在区间内。 */
    if (attempt) {
        uint64_t span = a_hi - a_lo;
        uint64_t off = (uint64_t)attempt * 0x200000ULL;
        if (span) off %= span;
        hint = a_lo + (off & ~0x1FFFFFULL);
        if (hint >= a_hi) hint = a_lo;
    }
    return mm_dyn_alloc_common(size, kind, tid, hint, out_lo, out_hi);
}

long mm_dyn_alloc(uint64_t size, uint32_t kind, uint32_t tid,
                  uint64_t *out_lo, uint64_t *out_hi) {
    return mm_dyn_alloc_attempt(size, kind, tid, 0, out_lo, out_hi);
}

void mm_dyn_free(uint64_t lo) {
    if (!lo) return;
    uint64_t irq = mm_irq_save();
    for (int i = 0; i < g_win_n; i++) {
        if (g_win[i].lo != lo) continue;
        /* 正常回收每应用三行(镜像/栈/堆)，默认静默；bootlog=1 才打印。 */
        { extern int g_boot_verbose;
          if (g_boot_verbose)
              printk("[地址空间] 回收 tid=%u %s窗=[%lx,%lx)\n",
                     g_win[i].tid, mm_kind_name(g_win[i].kind),
                     (unsigned long)g_win[i].lo, (unsigned long)g_win[i].hi); }
        for (int k = i; k < g_win_n - 1; k++) g_win[k] = g_win[k + 1];
        g_win_n--;
        mm_irq_restore(irq);
        return;
    }
    mm_irq_restore(irq);
    /* 失败路径保留诊断：归还一个未登记的窗，通常是重复归还或窗表被写坏。 */
    printk("[地址空间] 回收失败: lo=%lx 不在窗表(重复归还或状态损坏)\n",
           (unsigned long)lo);
}

/* 全局不变式自检：有序、不越界、窗与窗之间至少留一页隔离。 */
int mm_dyn_audit(void) {
    int bad = 0;
    for (int i = 0; i < g_win_n; i++) {
        uint64_t a_lo = 0, a_hi = 0;
        if (mm_arena_of(g_win[i].kind, &a_lo, &a_hi) != 0) {
            printk("[地址空间] 自检: 窗[%lx,%lx) 所属区边界不可用\n",
                   (unsigned long)g_win[i].lo, (unsigned long)g_win[i].hi);
            bad++;
            continue;
        }
        if (g_win[i].hi <= g_win[i].lo) {
            printk("[地址空间] 自检: 窗[%lx,%lx) 为空\n",
                   (unsigned long)g_win[i].lo, (unsigned long)g_win[i].hi);
            bad++;
        }
        if (g_win[i].lo < a_lo || g_win[i].hi > a_hi) {
            printk("[地址空间] 自检: 窗[%lx,%lx) 越出所属区[%lx,%lx)\n",
                   (unsigned long)g_win[i].lo, (unsigned long)g_win[i].hi,
                   (unsigned long)a_lo, (unsigned long)a_hi);
            bad++;
        }
        if (i && g_win[i].lo - g_win[i - 1].hi < USER_GUARD) {
            printk("[地址空间] 自检: 窗[%lx,%lx) 与 [%lx,%lx) 之间无隔离页\n",
                   (unsigned long)g_win[i - 1].lo, (unsigned long)g_win[i - 1].hi,
                   (unsigned long)g_win[i].lo, (unsigned long)g_win[i].hi);
            bad++;
        }
    }
    printk("[地址空间] 自检: %d 窗，%d 违规\n", g_win_n, bad);
    return bad;
}
