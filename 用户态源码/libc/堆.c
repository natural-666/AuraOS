/* ============================================================================
 * 堆.c — 用户态通用堆分配器（malloc / calloc / realloc / free）
 * ----------------------------------------------------------------------------
 * 【为什么需要这个文件】
 *   libc/usys.c 里的 kmalloc 是"64KB bump 分配器"：kfree 不回收，只记账。
 *   它对 hello_usr 这类一次性小应用够用，但第三方库（如 Lexbor HTML 解析器）
 *   一次解析就会做上万次 alloc/free —— 不回收 ⇒ 几百 KB 就耗尽，且无法重试。
 *
 * 【内存从哪来】
 *   Linux 语义：brk(12) 从内核拿"堆窗口"。
 *   内核侧（aura加载器.c sy_brk）对本应用给的堆窗由地址空间分配器动态给出，
 *   起点用 lx_brk(0) 查询（不再依赖 base+固定偏移），窗口内页表已置 U=1。
 *   ⇒ 本分配器只做"块管理"，不直接碰页表：缺块就 lx_brk 向上要。
 *
 * 【分配器结构】
 *   块头 16 字节：{ size_t size; struct blk *next; }
 *     · size  = 负载字节数（16 的倍数），最低位 1 表示"空闲"
 *     · next  = 仅空闲块有效，指向下一个空闲块（**按地址升序**）
 *   空闲链按地址升序 ⇒ 物理相邻的两个空闲块在链上必然相邻，因此
 *   free 时用"地址相邻判定"即可合并（后继检查 b->next，前驱检查 prev）。
 *   不做分离空闲链（size class）：本 OS 的分配量级用 first-fit 足够，
 *   少一层间接就少一类实现错误。
 *
 * 【并发】
 *   每个应用实例有独立堆窗（分配器保证窗间不重叠）⇒ 进程内单线程，无需加锁。
 * ==========================================================================*/

#include "ulib.h"
#include "ulinux.h"

#define BLK_HDR    ((size_t)16)
#define BLK_MIN    ((size_t)16)
#define FREE_BIT   ((size_t)1)
#define ALIGN16(x) (((x) + 15u) & ~(size_t)15u)

#define GROW_MIN   (256u * 1024u)          /* 首次扩容 256KB */
#define GROW_MAX   (4u * 1024u * 1024u)    /* 单次扩容上限 4MB */

typedef struct blk {
    size_t      size;     /* 负载字节数 | 空闲位 */
    struct blk *next;     /* 仅空闲块有效：下一个空闲块（地址升序） */
} blk_t;

static blk_t    *g_free;          /* 空闲链头（按地址升序） */
static uintptr_t g_top;           /* 当前 brk（堆顶） */
static uintptr_t g_heap_lo;       /* 首次拿到的堆起点（统计用） */
static size_t    g_grow = GROW_MIN;
static size_t    g_inuse;         /* 已分配负载字节数（统计用） */
static size_t    g_peak;          /* 峰值（统计用） */

static size_t blk_size(const blk_t *b) { return b->size & ~FREE_BIT; }
static int    blk_is_free(const blk_t *b) { return (int)(b->size & FREE_BIT); }

/* 【堆健壮性】空闲链一旦被越界写/重复释放弄坏, 原来会在链上解引用
 * 一个垃圾地址 —— 目标机的表现就是 realloc/free 里触发 #GP(非规范地址) 秒崩。
 * 这里在每个解引用点先验一次"这个块头落在本堆窗口内且尺寸自洽":
 *   · 合法 → 照常使用;
 *   · 不合法 → 把整条空闲链丢掉(等价于泄漏这些空闲块), 从堆顶继续扩容。
 * 宁可少回收几 MB, 也不能让桌面脚本因为一次越界就整体崩溃。 */
static int heap_ok_ptr(const void *p) {
    return g_heap_lo != 0 && (uintptr_t)p >= g_heap_lo && (uintptr_t)p < g_top &&
           (((uintptr_t)p & (BLK_HDR - 1)) == 0);
}
static int heap_valid_node(const blk_t *b) {
    if (!heap_ok_ptr(b)) return 0;
    return blk_size(b) <= (size_t)(g_top - (uintptr_t)b);
}

/* ---------------------------------------------------------------------------
 * 空闲链：按地址升序插入，并与物理相邻的前驱/后继合并。
 * 调用前 b->size 必须已置空闲位。
 * ------------------------------------------------------------------------- */
static void free_insert(blk_t *b) {
    blk_t **pp = &g_free;
    blk_t  *prev = NULL;

    while (*pp && (uintptr_t)*pp < (uintptr_t)b) {
        if (!heap_valid_node(*pp)) { g_free = NULL; pp = &g_free; prev = NULL; break; }
        prev = *pp; pp = &(*pp)->next;
    }
    /* 尾巴若已损坏, 也整条丢掉（下面 *pp 会被解引用） */
    if (*pp && !heap_valid_node(*pp)) { g_free = NULL; pp = &g_free; prev = NULL; }

    b->next = *pp;
    *pp = b;

    /* 与物理后继合并（若后继空闲，它必然是链上的下一个节点） */
    if (b->next && heap_valid_node(b->next) &&
        (char *)b + BLK_HDR + blk_size(b) == (char *)b->next) {
        blk_t *n = b->next;
        b->size = (blk_size(b) + BLK_HDR + blk_size(n)) | FREE_BIT;
        b->next = n->next;
    }
    /* 与前驱合并 */
    if (prev && heap_valid_node(prev) &&
        (char *)prev + BLK_HDR + blk_size(prev) == (char *)b) {
        prev->size = (blk_size(prev) + BLK_HDR + blk_size(b)) | FREE_BIT;
        prev->next = b->next;
    }
}

/* 从空闲链摘除指定节点。返回 1 = 确实摘掉了; 0 = 不在链上(或链已损坏)。 */
static int free_remove(blk_t *b) {
    blk_t **pp = &g_free;
    while (*pp) {
        if (!heap_valid_node(*pp)) { g_free = NULL; return 0; }
        if (*pp == b) { *pp = b->next; b->next = NULL; return 1; }
        pp = &(*pp)->next;
    }
    return 0;
}

/* ---------------------------------------------------------------------------
 * 向内核要更多堆：把 brk 上推 bytes，并把新区间登记成一个空闲块。
 * 内核会清零扩展区（sy_brk），故新块内容天然为 0。
 * ------------------------------------------------------------------------- */
static int heap_more(size_t bytes) {
    if (g_top == 0) {
        long cur = lx_brk(0);                       /* 查询当前堆顶 */
        if (lx_is_err(cur) || cur == 0) return -1;
        g_top = (uintptr_t)cur;
        g_top = (g_top + 15u) & ~(uintptr_t)15u;    /* 16 字节对齐 */
        g_heap_lo = g_top;
    }

    size_t    want = ALIGN16(bytes);
    uintptr_t want_top = g_top + want;
    if (want_top < g_top) return -1;                /* 回绕 */

    long r = lx_brk((void *)want_top);
    if (lx_is_err(r)) return -1;                    /* -ENOMEM：堆窗口用尽 */
    if (r < (long)want_top) return -1;              /* 内核没给足 */

    /* 登记【内核实际给的】整段: brk 通常按页对齐上取, 若只登记 want,
       页内余量既不可用也会与后续块的相邻判定错位。 */
    blk_t *b = (blk_t *)g_top;
    b->size = (size_t)((uintptr_t)r - g_top) | FREE_BIT;
    b->next = NULL;
    g_top = (uintptr_t)r;
    free_insert(b);
    return 0;
}

/* 把 b 切掉前 need 字节（b 必须已不在空闲链上，且 size 已为"已分配"形态） */
static void blk_split(blk_t *b, size_t need) {
    size_t total = blk_size(b);

    if (total < need + BLK_HDR + BLK_MIN) return;   /* 余量太小，整块给出 */

    blk_t *rest = (blk_t *)((char *)b + BLK_HDR + need);
    rest->size = (total - need - BLK_HDR) | FREE_BIT;
    rest->next = NULL;
    b->size = need;                                  /* 清空闲位 */
    free_insert(rest);
}

/* ============================== 对外接口 ============================== */

void *malloc(size_t n) {
    if (n == 0) return NULL;

    size_t need = ALIGN16(n);
    if (need < n) return NULL;                       /* 溢出 */
    if (need < BLK_MIN) need = BLK_MIN;

    for (;;) {
        blk_t **pp = &g_free;
        while (*pp) {
            blk_t *b = *pp;
            if (!heap_valid_node(b)) { g_free = NULL; break; }   /* 空闲链损坏 → 丢弃, 重新扩容 */
            if (blk_size(b) >= need) {
                *pp = b->next;
                b->next = NULL;
                b->size = blk_size(b);               /* 清空闲位 */
                blk_split(b, need);
                g_inuse += blk_size(b);
                if (g_inuse > g_peak) g_peak = g_inuse;
                return (char *)b + BLK_HDR;
            }
            pp = &b->next;
        }

        size_t grow = g_grow;
        if (grow < need + BLK_HDR) grow = need + BLK_HDR;
        if (heap_more(grow) != 0) return NULL;
        if (g_grow < GROW_MAX) g_grow <<= 1;
    }
}

void free(void *p) {
    if (p == NULL) return;

    blk_t *b = (blk_t *)((char *)p - BLK_HDR);
    if (!heap_valid_node(b)) return;                 /* 非法指针/堆已损坏: 忽略, 不碰内存 */
    if (blk_is_free(b)) return;                      /* 双重释放：直接忽略（防御） */

    size_t sz = blk_size(b);
    if (g_inuse >= sz) g_inuse -= sz;

    b->size = sz | FREE_BIT;
    free_insert(b);
}

void *calloc(size_t num, size_t size) {
    if (num == 0 || size == 0) return NULL;
    if (num > (size_t)-1 / size) return NULL;        /* 乘法溢出 */

    size_t total = num * size;
    void  *p = malloc(total);
    if (p) memset(p, 0, total);
    return p;
}

void *realloc(void *p, size_t n) {
    if (p == NULL) return malloc(n);
    if (n == 0) { free(p); return NULL; }

    size_t need = ALIGN16(n);
    if (need < n) return NULL;
    if (need < BLK_MIN) need = BLK_MIN;

    blk_t *b = (blk_t *)((char *)p - BLK_HDR);
    if (!heap_valid_node(b)) return NULL;            /* 非法指针: 按失败处理, 不碰内存 */
    size_t cur = blk_size(b);

    if (cur >= need) {                               /* 原地缩小（可选切分） */
        blk_split(b, need);
        if (cur > blk_size(b)) g_inuse -= (cur - blk_size(b));
        return p;
    }

    /* 原地扩张：物理后继空闲且够大 ⇒ 合并，免拷贝 */
    blk_t *nx = (blk_t *)((char *)b + BLK_HDR + cur);
    if ((uintptr_t)nx < g_top && heap_valid_node(nx) && blk_is_free(nx)) {
        size_t total = cur + BLK_HDR + blk_size(nx);
        if (total >= need) {
            /* 【必须先确认 nx 真的在空闲链上】若摘不掉就合并, 会把一个"还挂在
               链上的空闲块"变成别人的负载区 —— 之后那块负载被写坏, 空闲链的
               next 指针跟着被踩, 下一次 realloc 就 #GP。 */
            if (!free_remove(nx)) { goto heap_copy; }
            b->size = total;
            blk_split(b, need);
            g_inuse += (blk_size(b) - cur);
            if (g_inuse > g_peak) g_peak = g_inuse;
            return p;
        }
    }

heap_copy:
    void *q = malloc(n);
    if (q == NULL) return NULL;
    memcpy(q, p, (cur < n) ? cur : n);
    free(p);
    return q;
}

/* glibc 扩展：返回该指针可安全使用的字节数。
 * QuickJS 的 JS_NewRuntime2 会用它做"分配器是否诚实"的自检（早期版本），
 * 现在至少是符号依赖，缺了链接不过。 */
size_t malloc_usable_size(void *p) {
    if (p == NULL) return 0;
    blk_t *b = (blk_t *)((char *)p - BLK_HDR);
    if (!heap_valid_node(b)) return 0;
    return blk_size(b);
}

/* ---------------------------------------------------------------------------
 * 诊断接口（探针/自检用；不属于标准 C，不参与移植）
 * ------------------------------------------------------------------------- */
size_t heap_used(void)  { return g_inuse; }
size_t heap_peak(void)  { return g_peak; }
size_t heap_total(void) { return (g_top > g_heap_lo) ? (size_t)(g_top - g_heap_lo) : 0; }
