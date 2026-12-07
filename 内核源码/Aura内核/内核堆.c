// ============================================================================
/* 注释规则：二字词语，四字成语，五字短语，极简明了，只述所为，不作解释。 */
// 内核堆.c — 多桶 slab + 大对象直通伙伴系统（kmalloc/kfree/malloc/free）
// ----------------------------------------------------------------------------
// 【归属纠正】本文件内容原在 Aura内核/运行库桩.c 里。
//   运行库桩的职责是 printf/string/mem 之类的 libc 桩；真正的内核堆分配器
//   （kmalloc/kfree/malloc/free/calloc/realloc/aligned_alloc + slab 桶 +
//   页来源自描述 + 双 free 检测）是内存管理的核心，必须落在 内存管理模块 内。
//
// 分配器分层（与 内存管理模块.c / 内存探测.c 的关系）：
//   小对象(<=4080) → 本文件 4 个桶，按页切块，空闲链表复用；
//   大对象(>4080)  → 直接向页分配器取 2^order 页；
//   页来源位记在大对象头里（bitmap / buddy 二选一），释放按对象自身元数据
//   原路归还 —— 不依赖释放时刻的全局状态（见下方“原理①”）。
// ============================================================================

#include <stdint.h>
#include <stddef.h>
#include <string.h>
#include <stdbool.h>
#include <stdatomic.h>

#ifndef MAX_ALLOC_ORDER
#define MAX_ALLOC_ORDER 13  /* 与 内存探测.c / 内存管理模块.c 一致，支持 16MB 连续分配 */
#endif
/* ==================== + 可释放 slab 分配器 ====================
   原实现：1MB 静态 bump（free 是 no-op）→ 内核 kmalloc/malloc 永久泄漏，
   任务/窗口反复创建销毁会耗尽 1MB 后崩。
    升级为：基于 page_alloc/page_free（内存探测.c bitmap 分配器，E820 探测
   + memory_init 真实初始化）的多桶 slab —— 4 个桶(64/256/1024/4096)，
   空闲链表复用，free 真实归还页。16 字节对齐（SLAB_HDR）。
    修复：
   (1) >4KB 大对象（窗口 framebuffer 1920x1080x4≈7.9MB 等）原返回 NULL，
       改走 page_alloc_order 分配连续物理页，free 按 header 归还页；
   (2) 16B 头改三态魔数（SMALL/BIG/FREE），杜绝桶索引与 next 指针
       混用导致的误判、double-free 错挂桶；
   (3) 自旋锁 + 关中断（spin_lock_irqsave 语义），多核/中断上下文安全。 */
#define SLAB_BUCKETS 4
#define SLAB_HDR     16
#ifndef PAGE_SIZE
#define PAGE_SIZE 4096
#endif
#define SLAB_ALIGN_MAGIC 0x414C49474E4544ULL  /* "ALIGNED"：aligned_alloc 头 */
/* 三态 16B 头布局（共用 header 区，靠魔数区分）：
   空闲块 : [next 8B][SLAB_FREE_MAGIC 8B]
   小对象 : [SLAB_SMALL_MAGIC 8B][bucket 8B]
   大对象 : [SLAB_BIG_MAGIC 8B][来源+order 8B]      ← 见下方"来源自描述"
   aligned: [SLAB_ALIGN_MAGIC 8B][raw_ptr 8B]  */
#define SLAB_SMALL_MAGIC 0x534D414C4C484452ULL  /* "SMALLHDR" */
#define SLAB_BIG_MAGIC   0x4249474441544150ULL  /* "BIGDATAP" */
#define SLAB_FREE_MAGIC  0x464E5245454D4147ULL  /* "FREEMAG" */
#define SLAB_ALIGN_HDR 16
#define SLAB_BIG_HDR   16    /* 大对象：页首 16B = [BIG_MAGIC][来源+order] */
/* 修复：桶3上限 4080（4080+16=4096 恰为一页）。
   原为 4096+16=4112 超出一页，页内切不出任何块 →
   任何首次走 4096 桶的分配（如 pglist_data 1304B）必然 NULL。 */
#define SLAB_BIG_MIN   4080  /* >4080 走大对象路径（连续物理页） */
static const size_t g_slab_sizes[SLAB_BUCKETS] = {64, 256, 1024, 4080};
static void *g_slab_free[SLAB_BUCKETS] = {0};

extern void *page_alloc(void);        /* 内存探测.c：早期 bitmap 页分配器 */
extern void  page_free(void *page);
extern void *page_alloc_order(unsigned int order);   /* 连续 2^order 页 */
extern void  page_free_order(void *addr, unsigned int order);
/* 接入：伙伴系统就绪后 slab 的页分配走伙伴系统（mm_init 前回退 bitmap） */
extern bool  mm_is_ready(void);
extern void *mm_alloc_pages_order(unsigned int order);
extern int   mm_free_pages_addr(void *addr, unsigned int order);
/* 释放归属校验所需的页池边界。
   地址→物理的换算仍走内核唯一换算点 aura_virt_to_phys（两个窗口：高半区与
   physmap），这里只补页池基址与总页数，不在堆里手写窗口偏移常量。 */
extern uint64_t aura_virt_to_phys(const void *v);
extern uint64_t mm_phys_base(void);
extern uint64_t mm_total_pages(void);

/* ============================================================================
 * 【原理①·所有权自描述】大对象头的来源位。
 *
 * 问题（第一性原理）：分配与释放必须落到【同一个】分配器。原实现让双方各自
 *   读全局状态 mm_is_ready() 来决定走哪个分配器 —— 而该状态在【分配之后】
 *   还会翻转（bitmap → 伙伴的交接）。于是"mm_init 之前分配、之后释放"的对象
 *   会把一个位图页交给伙伴系统，伙伴系统把它挂进从未拥有过它的空闲链并向
 *   nr_free[order]++ ⇒ 账实不符 + 空闲链损坏 ⇒ 后续分配发出重叠页。
 *
 * 借用 Linux 式原理（非代码）：对象的释回去向应由【对象自身携带的元数据】决定，
 *   而不是由释放时刻的全局可变态决定。Linux 在页描述符里存 PG_slab/buddy 等
 *   状态位，正是"所有权记在对象上"；这里我们在大对象头的 hdr[1] 高位记一个
 *   来源位，形成同构的自描述方案（实现完全自研）。
 *
 * 编码：hdr[1] = [来源位(bit63)] [阶 order(bit0-31)]
 *   · 来源 0 = 早期 bitmap 页分配器（page_alloc_order/page_free_order）
 *   · 来源 1 = 伙伴系统（mm_alloc_pages_order/mm_free_pages_addr）
 * 这样 MAX_ALLOC_ORDER(≤11) 与来源位互不干扰，且释放路径不再依赖全局状态。
 * ==========================================================================*/
#define SLAB_SRC_SHIFT   63
#define SLAB_SRC_BITMAP  0ULL
#define SLAB_SRC_BUDDY   1ULL

static inline uintptr_t slab_hdr_encode(unsigned int order, uint64_t src) {
    return (uintptr_t)(((src & 1ULL) << SLAB_SRC_SHIFT) | (uint64_t)order);
}
static inline unsigned int slab_hdr_order(uintptr_t v) {
    return (unsigned int)(v & 0xFFFFFFFFULL);
}
static inline uint64_t slab_hdr_src(uintptr_t v) {
    return ((uint64_t)v >> SLAB_SRC_SHIFT) & 1ULL;
}


/* 自旋锁 + 关中断（ISR 里 kmalloc 不死锁；flags 由调用方栈保存，
   标准 spin_lock_irqsave 语义——不能把 flags 放进锁，否则多核抢锁
   会互相覆盖导致中断状态恢复错误）。 */
static atomic_flag g_mm_lock = ATOMIC_FLAG_INIT;
static inline void mm_lock_irqsave(unsigned long *flags) {
    __asm__ __volatile__("pushfq\n\tpopq %0\n\tcli" : "=r"(*flags) : : "memory");
    while (atomic_flag_test_and_set_explicit(&g_mm_lock, memory_order_acquire)) {
        __asm__ __volatile__("pause");
    }
}
static inline void mm_unlock_irqrestore(unsigned long flags) {
    atomic_flag_clear_explicit(&g_mm_lock, memory_order_release);
    __asm__ __volatile__("pushq %0\n\tpopfq" : : "r"(flags) : "memory");
}

/* 大对象 order = ceil((size+16)/4096) 向上取 2 次幂 */
static unsigned int slab_big_order(size_t size) {
    /* 加常量可能回绕成极小 pages（→ 极小阶配大 memset）：先判溢出与阶上限 */
    if (size > (size_t)-1 - (SLAB_BIG_HDR + PAGE_SIZE - 1))
        return MAX_ALLOC_ORDER + 1;
    size_t pages = (size + SLAB_BIG_HDR + PAGE_SIZE - 1) >> 12;
    if (pages > ((size_t)1 << MAX_ALLOC_ORDER))
        return MAX_ALLOC_ORDER + 1;
    unsigned int o = 0;
    while (((size_t)1 << o) < pages) o++;
    return o;
}

/* ==================== 释放前置校验====================
   缺陷：free()/realloc() 拿到指针【先读 ptr-16 的头】，却不问这个指针是不是
   本分配器发出的。三种实际会发生的后果：
     · 野指针（栈地址、驱动传错的结构体成员、已 unmap 的页）→ 读头即 #PF，
       内核崩在分配器里，崩溃现场与真凶（调用方）完全脱节；
     · 未对齐指针（buf+1）→ 头落在数据中间，把用户数据当魔数；
     · 指针指到别的堆块的数据区 → 魔数一旦碰巧匹配，就把一个【在用】块挂回
       空闲链，之后两个调用方拿到同一块内存（静默踩踏，最难查的一类）。
   做法：先算地址、后读内存。归属判据 = 地址经唯一换算点换算出的物理地址
   落在 [mm_phys_base(), +mm_total_pages()*4K) 页池区间内；再校验结构一致性
   （桶块必须落在页内切桶格点上、大对象块必须页对齐）；最后才认魔数。
   任一条不满足即拒绝，绝不触碰指针指向的内存。 */

static uint64_t g_bad_free_count;                     /* 被拒绝的非法释放次数 */

static inline void heap_bad_free(void) {
    __atomic_fetch_add(&g_bad_free_count, 1, __ATOMIC_RELAXED);
}
/* 诊断入口：非法释放计数长期不为 0 ⇒ 有调用方在乱传指针，可据此定位。 */
uint64_t heap_bad_free_count(void) {
    return __atomic_load_n(&g_bad_free_count, __ATOMIC_RELAXED);
}

static bool heap_addr_in_pool(const void *p, size_t len) {
    if (!p) return false;
    /* 高半区/physmap 两窗口由内核统一实现；返回 0 = 不在任何线性映射窗口。
       早期 bitmap 页分配器直接返回【裸物理地址】（未加窗口偏移），
       这类地址走下面的兜底分支按物理地址解释。 */
    uint64_t phys = aura_virt_to_phys(p);
    if (phys == 0) phys = (uint64_t)(uintptr_t)p;
    uint64_t base  = mm_phys_base();
    uint64_t pages = mm_total_pages();
    if (pages == 0) return false;                     /* 页池未就绪：不可能有对象 */
    if (pages > ((uint64_t)1 << 20)) pages = (uint64_t)1 << 20;  /* ≤4GB，防乘溢出 */
    uint64_t end = base + pages * PAGE_SIZE;
    if (phys < base) return false;
    if (phys > end) return false;
    return len <= end - phys;                         /* 整段（含块尾）须在池内 */
}

/* 桶块格点校验：块从页尾向下按 unit 切出，故块首偏移 ≡ PAGE_SIZE % unit。
   原实现只信头里的桶号：指到页中间、格点错位的伪块也能挂链 —— 一个伪块进来
   就把同页真实块的位置搞乱，整桶从此发出重叠内存。 */
static bool heap_bucket_block_ok(uintptr_t blk, size_t unit) {
    size_t off = (size_t)(blk & (uintptr_t)(PAGE_SIZE - 1));
    if (off + unit > PAGE_SIZE) return false;
    return (off % unit) == (PAGE_SIZE % unit);
}


void *malloc(size_t size) {
    unsigned long flags;
    if (size == 0) size = 8;
    /* 【原理⑥·不得静默回绕】对齐运算 (size+15)&~15 在 size 接近
       SIZE_MAX 时回绕为 0 甚至极小值 → 落入小对象桶并返回 64B 块，调用方随后
       按原始巨大 size 写入即堆溢出。分配器是信任边界，必须在此拒绝。
       判据：size + 15 不得溢出（等价于 size <= SIZE_MAX-15）。 */
    if (size > (size_t)-1 - 15) return NULL;
    size = (size + 15) & ~15;                       /* 16 字节对齐用户大小 */

    /* >4KB 大对象（framebuffer 7.9MB 等）原直接返回 NULL → 桌面静默失败 */
    if (size > SLAB_BIG_MIN) {
        unsigned int o = slab_big_order(size);
        if (o > MAX_ALLOC_ORDER) return NULL;
        mm_lock_irqsave(&flags);
        /* 伙伴系统就绪走 alloc_pages，未就绪回退 bitmap。
           【原理①】此处【记录】本次究竟走了哪个分配器（写入对象头），
           释放时据此原路归还 —— 不再让 free 去猜当前全局状态。 */
        uint64_t src;
        void *pg;
        if (mm_is_ready()) { pg = mm_alloc_pages_order(o); src = SLAB_SRC_BUDDY; }
        else               { pg = page_alloc_order(o);     src = SLAB_SRC_BITMAP; }
        if (!pg) { mm_unlock_irqrestore(flags); return NULL; }
        uintptr_t *hdr = (uintptr_t *)pg;
        hdr[0] = SLAB_BIG_MAGIC;
        hdr[1] = slab_hdr_encode(o, src);            /* 来源+阶 一并写死 */
        mm_unlock_irqrestore(flags);
        memset((char *)pg + SLAB_BIG_HDR, 0,
               (((size_t)1 << o) << 12) - SLAB_BIG_HDR);
        return (char *)pg + SLAB_BIG_HDR;
    }

    mm_lock_irqsave(&flags);

    int b = -1;
    for (int i = 0; i < SLAB_BUCKETS; i++)
        if (size <= g_slab_sizes[i]) { b = i; break; }
    if (b < 0) { mm_unlock_irqrestore(flags); return NULL; }
    if (!g_slab_free[b]) {                           /* 页内切桶挂链 */
        void *pg = mm_is_ready() ? mm_alloc_pages_order(0) : page_alloc();
        if (!pg) { mm_unlock_irqrestore(flags); return NULL; }
        size_t unit = g_slab_sizes[b] + SLAB_HDR;
        /* 用 PAGE_SIZE 而非字面 4096：free 侧的格点校验依赖
           "块首偏移 ≡ PAGE_SIZE % unit"，两处必须同一个常量。 */
        char *tail = (char *)pg + PAGE_SIZE;
        while (tail >= (char *)pg + unit) {
            tail -= unit;
            uintptr_t *h = (uintptr_t *)tail;
            h[0] = (uintptr_t)g_slab_free[b];        /* next */
            h[1] = SLAB_FREE_MAGIC;                  /* 空闲标记（双free检测） */
            g_slab_free[b] = tail;
        }
    }
    /* 【S 修复】先校验再摘链。
       原实现把节点摘下之后才检查 SLAB_FREE_MAGIC，一旦头部节点损坏，
       该块被丢弃且不再回到链表 —— 每次分配都要损失一个块，多次之后整桶耗尽。
       这里改为"损坏节点跳过但链不断"：摘掉坏节点、继续取后继，
       并用 guard 上限防止链表成环时死循环。 */
    void *p = NULL;
    int guard = 0;
    while (g_slab_free[b] && guard++ < 64) {
        uintptr_t *cur = (uintptr_t *)g_slab_free[b];
        void *next = *(void **)cur;
        if (cur[1] != SLAB_FREE_MAGIC) {             /* 节点损坏/已被双 free */
            g_slab_free[b] = next;                   /* 只丢这一个坏节点 */
            continue;
        }
        p = g_slab_free[b];
        g_slab_free[b] = next;
        break;
    }
    if (!p) { mm_unlock_irqrestore(flags); return NULL; }
    uintptr_t *h = (uintptr_t *)p;
    h[0] = SLAB_SMALL_MAGIC;                         /* header：小对象魔数 */
    h[1] = (uintptr_t)b;                             /* 桶索引 */
    mm_unlock_irqrestore(flags);
    memset((char *)p + SLAB_HDR, 0, g_slab_sizes[b]);
    return (char *)p + SLAB_HDR;
}

/* 释放已持锁的 malloc 块（aligned 分支的 raw 可能是小对象或大对象） */
static void free_locked(void *raw) {
    uintptr_t *ah = (uintptr_t *)raw - 2;
    if (ah[0] == SLAB_BIG_MAGIC) {
        /* 【原理①·所有权自描述】按【对象头记录的来源】原路归还。
           绝不读全局 mm_is_ready() —— 该状态可能在分配之后翻转，导致
           "位图页被交还伙伴系统"（空闲链损坏 + nr_free 账实不符）。
           见文件上方 SLAB_SRC_* 与 slab_hdr_* 的说明。 */
        unsigned int o = slab_hdr_order(ah[1]);
        uint64_t src = slab_hdr_src(ah[1]);
        uintptr_t blk = (uintptr_t)raw - SLAB_BIG_HDR;
        /* 【结构校验】大对象块首必为页首，阶必在上限内，
           整块必完整落在页池里。三条任一不成立 = 头已被写坏（越界写穿了
           前一个对象/伪指针），此时归还页就是把自己都不认识的页塞进空闲链，
           之后两个调用方拿到同一页 —— 宁可不还（泄漏一页）也不破坏账目。 */
        if ((blk & (uintptr_t)(PAGE_SIZE - 1)) != 0) { heap_bad_free(); return; }
        if (o > MAX_ALLOC_ORDER) { heap_bad_free(); return; }
        size_t span = ((size_t)1 << o) * PAGE_SIZE;
        if (!heap_addr_in_pool((const void *)blk, span)) { heap_bad_free(); return; }
        /* 【双 free 检测】原实现归还后头里仍是 BIG_MAGIC，
           同一指针第二次 free 会【再归还一遍】同一批页（空闲链重复挂链、
           nr_free 账实不符，后续发出重叠页）。归还前先把头抹掉。 */
        ah[0] = 0;
        ah[1] = 0;
        if (src == SLAB_SRC_BUDDY)
            mm_free_pages_addr((void *)blk, o);
        else
            page_free_order((void *)blk, o);
    } else if (ah[0] == SLAB_SMALL_MAGIC) {
        int b = (int)ah[1];
        if (b < 0 || b >= SLAB_BUCKETS) { heap_bad_free(); return; }
        /* 桶块格点校验：伪块/错位块一律拒绝，不让它污染空闲链 */
        if (!heap_bucket_block_ok((uintptr_t)raw - SLAB_HDR,
                                  g_slab_sizes[b] + SLAB_HDR)) {
            heap_bad_free();
            return;
        }
        ah[0] = (uintptr_t)g_slab_free[b];           /* next */
        ah[1] = SLAB_FREE_MAGIC;
        g_slab_free[b] = ah;
    } else {
        /* 已释放（头已改为 FREE 态）或伪指针：忽略并计数 */
        heap_bad_free();
    }
}

void free(void *ptr) {
    if (!ptr) return;
    /* 先验地址、后读内存：合法用户指针恒 16 字节对齐（块首 16 对齐 +
       SLAB_HDR），未对齐者连读头都不做，避免读错位数据当魔数。 */
    if (((uintptr_t)ptr & (SLAB_HDR - 1)) != 0) { heap_bad_free(); return; }
    /* 头那 16 字节必须落在页池内 —— 野指针在【读之前】就被拦下 */
    if (!heap_addr_in_pool((const char *)ptr - SLAB_HDR, SLAB_HDR)) {
        heap_bad_free();
        return;
    }
    unsigned long flags;
    mm_lock_irqsave(&flags);
    /* aligned_alloc 对象：对齐指针前 16B 存 magic + 原始指针 */
    uintptr_t *ah = (uintptr_t *)ptr - 2;
    if (ah[0] == SLAB_ALIGN_MAGIC) {
        uintptr_t raw = ah[1];
        /* 先抹头使重复 free 幂等；raw 必在对齐指针之下（delta ≥ 16）、
           16 对齐、且自身在页池内 —— 否则说明对齐头已被越界写坏。 */
        ah[0] = 0;
        ah[1] = 0;
        if (raw && raw <= (uintptr_t)ah && (raw & (SLAB_HDR - 1)) == 0 &&
            heap_addr_in_pool((const void *)raw, SLAB_HDR)) {
            free_locked((void *)raw);
        } else {
            heap_bad_free();
        }
    } else {
        free_locked(ptr);
    }
    mm_unlock_irqrestore(flags);
}

void *calloc(size_t nmemb, size_t size) {
    /* 【原理⑥】nmemb*size 必须先验不溢出：原实现直接相乘，乘法回绕成小值
       → malloc 拿到小缓冲，而下面 memset 却按【回绕后的小 total】清零，
       于是调用方以为自己拿到 nmemb 个元素、实际只有几个字节 —— 静默越界。
       判据：nmemb != 0 时 size > SIZE_MAX/nmemb 即溢出。 */
    if (nmemb != 0 && size > (size_t)-1 / nmemb) return NULL;
    size_t total = nmemb * size;
    void *ptr = malloc(total);
    if (ptr) memset(ptr, 0, total);
    return ptr;
}

void *realloc(void *ptr, size_t size) {
    if (!ptr) return malloc(size);
    /* 与 free 同一套前置校验：非法指针直接 NULL，
       不再"当成新块、搬 0 字节、再把野指针丢给 free"。 */
    if (((uintptr_t)ptr & (SLAB_HDR - 1)) != 0) { heap_bad_free(); return NULL; }
    if (!heap_addr_in_pool((const char *)ptr - SLAB_HDR, SLAB_HDR)) {
        heap_bad_free();
        return NULL;
    }
    unsigned long flags;
    mm_lock_irqsave(&flags);
    uintptr_t *ah = (uintptr_t *)ptr - 2;
    size_t old = 0;
    if (ah[0] == SLAB_SMALL_MAGIC) {
        int b = (int)ah[1];
        /* 桶号与格点都要对得上，才敢信这个"旧大小" */
        if (b >= 0 && b < SLAB_BUCKETS &&
            heap_bucket_block_ok((uintptr_t)ptr - SLAB_HDR,
                                 g_slab_sizes[b] + SLAB_HDR))
            old = g_slab_sizes[b];
        else { mm_unlock_irqrestore(flags); heap_bad_free(); return NULL; }
    } else if (ah[0] == SLAB_BIG_MAGIC) {
        /* 【原理①】用 slab_hdr_order 取阶（高位是来源位，不能直接截断） */
        unsigned int o = slab_hdr_order(ah[1]);
        if (o <= MAX_ALLOC_ORDER &&
            (((uintptr_t)ptr - SLAB_BIG_HDR) & (uintptr_t)(PAGE_SIZE - 1)) == 0)
            old = (((size_t)1 << o) << 12) - SLAB_BIG_HDR;
        else { mm_unlock_irqrestore(flags); heap_bad_free(); return NULL; }
    } else if (ah[0] != SLAB_ALIGN_MAGIC) {
        /* 未知魔数：已释放或伪指针 */
        mm_unlock_irqrestore(flags);
        heap_bad_free();
        return NULL;
    }
    mm_unlock_irqrestore(flags);
    /* aligned_alloc 对象：旧大小不可知，old=0，按空内容重分配 */
    void *np = malloc(size);
    if (!np) return NULL;
    if (old) {
        if (old > size) old = size;
        memcpy(np, ptr, old);
    }
    free(ptr);
    return np;
}

/* ========== kcalloc (内核calloc) ========== */

void *kcalloc(size_t nmemb, size_t size, int flags) {
    (void)flags;
    return calloc(nmemb, size);
}

/* ========== kmalloc / kfree (内核内存分配，复用malloc) ========== */
/* 清零分配——原实现裸转发 malloc() 返回脏内存(堆残留), 桌面模式大量
   kmalloc 后未全量初始化即使用 → 读到的垃圾值每次启动不同 → 随机崩溃/花屏乱码
   (终端模式几乎不分配故稳定)。统一清零, 消除"脏内存"类非确定性。 */

void *kmalloc(size_t size, int flags) {
    (void)flags;
    void *p = malloc(size);
    if (p) memset(p, 0, size);
    return p;
}

void kfree(void *ptr) {
    free(ptr);
}

/* Aura调度引擎内存分配宿主覆盖——引擎 weak 默认是 bump（不清零不回收），
   高频任务创建/销毁会耗尽 bump 区。覆盖为 slab（可回收）：
   TCB + 任务栈全部走本 slab → 任务风暴安全。 */
void *平台_调度分配(size_t size) {
    return kmalloc(size, 0);
}
void 平台_调度释放(void *ptr) {
    kfree(ptr);
}

/* ========== aligned_alloc ========== */

void *aligned_alloc(size_t alignment, size_t size) {
    /* 基于 slab 的对齐分配 —— 多分配 alignment+SLAB_ALIGN_HDR，
       对齐后在对齐指针前 16B 存 [magic][raw]，free 据此识别并归还。 */
    if (alignment < 16) alignment = 16;
    /* 对齐必须是 2 的幂：下面的 `& ~(alignment-1)` 只对 2 的幂成立，
       否则取出的地址根本不对齐（静默错误，比失败更糟）。 */
    if (alignment & (alignment - 1)) return NULL;
    /* 【原理⑥】need = size + alignment + SLAB_ALIGN_HDR 的【加法本身】要么先验不溢出:
       否则回绕成小值 -> malloc 成功返回小缓冲 -> 下面 memset(size) 与调用方写入
       都越界（malloc 内部的守卫看不到这个已回绕的值，因为它收到的是小 need）。 */
    if (size > (size_t)-1 - alignment - SLAB_ALIGN_HDR) return NULL;
    size_t need = size + alignment + SLAB_ALIGN_HDR;
    void *raw = malloc(need);
    if (!raw) return NULL;
    uintptr_t a = (uintptr_t)raw;
    /* 【修复】从 raw + header 之【后】开始对齐。
       这样 delta = aligned - raw 恒落在 [SLAB_ALIGN_HDR, SLAB_ALIGN_HDR+alignment-1]，
       数据尾 = raw + delta + size ≤ raw + need - 1，绝不越过 malloc 块尾。
       原实现先按 raw 对齐、再在"余量不足"时 `aligned += alignment`，
       delta 最大可达 2*alignment-1，超过 need 预留的 alignment+16 ——
       对齐分配每次都可能把最多 7 字节写进下一块的对象头。 */
    uintptr_t aligned = (a + SLAB_ALIGN_HDR + alignment - 1) &
                        ~((uintptr_t)alignment - 1);
    uintptr_t *hdr = (uintptr_t *)aligned - (SLAB_ALIGN_HDR / 8);
    hdr[0] = SLAB_ALIGN_MAGIC;
    hdr[1] = (uintptr_t)raw;
    memset((void *)aligned, 0, size);
    return (void *)aligned;
}
