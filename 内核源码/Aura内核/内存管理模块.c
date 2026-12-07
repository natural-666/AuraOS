// ============================================================================
/* 注释规则：二字词语，四字成语，五字短语，极简明了，只述所为，不作解释。 */
// AuraOS 内存管理模块 v12.2：伙伴系统 / slab 薄包装 / mmap
// ============================================================================

#include <stdint.h>

/* 模块总线注册（定义在文件末尾） */
int 内存巡检_一次(void);   /* 周期巡检回调，定义在文件末尾 */

int 内存模块注册总线(void);
#include <stdbool.h>
#include <stdatomic.h>
#include <string.h>
#include "Aura内核唯一总契约头.h"  // 引用Aura调度引擎接口

// ==================== 与Aura调度引擎的集成 ====================
// 与 Aura调度引擎 集成：内存不足时可挂起当前任务等待回收

// ==================== 平台与架构检测 ====================
#if defined(__x86_64__) || defined(_M_X64)
    #ifndef ARCH_X86_64
    #define ARCH_X86_64
    #endif
    #define PAGE_SHIFT      12
    #define PAGE_SIZE       (1UL << PAGE_SHIFT)      // 4KB
    #define PAGE_MASK       (~(PAGE_SIZE - 1))
#elif defined(__aarch64__) || defined(_M_ARM64)
    #define ARCH_ARM64
    #define PAGE_SHIFT      12
    #define PAGE_SIZE       (1UL << PAGE_SHIFT)
    #define PAGE_MASK       (~(PAGE_SIZE - 1))
#else
    #define PAGE_SHIFT      12
    #define PAGE_SIZE       4096
    #define PAGE_MASK       (~(PAGE_SIZE - 1))
#endif

#define PAGE_ALIGN(addr)    (((addr) + PAGE_SIZE - 1) & PAGE_MASK)
#define PFN_ALIGN(x)        (((unsigned long)(x) + (PAGE_SIZE - 1)) & PAGE_MASK)

// ==================== 常量定义 ====================
#define MAX_ORDER           13   /* 真机2560x1600离屏16MB需order 12，原12恰被拒 */
#define MAX_NR_ZONES        3                           // DMA, NORMAL, HIGHMEM
#define MAX_NUMNODES        1                           // 单NUMA节点简化
#define MEM_MAP_SIZE        (1024 * 1024)               // 支持4GB内存 (4GB/4KB)
#define MIN_PAGE_COUNT      256                         // 最小页面数

// 内存区域类型
enum zone_type {
    ZONE_DMA = 0,       // < 16MB，用于DMA
    ZONE_NORMAL,        // 16MB - 896MB，直接映射
    ZONE_HIGHMEM,       // > 896MB，高端内存
    __MAX_NR_ZONES
};

// ==================== 页面标志位 (位图管理) ====================
#define PG_locked       0       // 页面被锁定
#define PG_error        1       // I/O错误
#define PG_referenced   2       // 最近被访问
#define PG_uptodate     3       // 数据有效
#define PG_dirty        4       // 脏页
#define PG_lru          5       // 在LRU链表中
#define PG_active       6       // 活跃页面
#define PG_slab         7       // Slab分配器使用
#define PG_buddy        8       // 伙伴系统空闲页
#define PG_reserved     9       // 保留页
#define PG_private      10      // 私有数据
#define PG_writeback    11      // 正在写回
#define PG_head         12      // 复合页头
#define PG_tail         13      // 复合页尾
#define PG_swapcache    14      // 交换缓存
#define PG_mappedtodisk 15      // 映射到磁盘块

#define PAGE_FLAGS_BITS 16

// ==================== 前向声明 ====================
struct page;
struct zone;
struct pglist_data;
struct mm_struct;
struct vm_area_struct;

// ==================== 物理页描述符 (struct page) ====================
struct page {
    // 页面标志和引用计数
    /* 状态位均在 zone->lock 内读写、初始化期单线程，故用普通 unsigned long。 */
    unsigned long       flags;          // 页面状态标志
    atomic_int          _refcount;      // 引用计数
    atomic_int          _mapcount;      // 页表映射计数
    
    // 物理位置信息
    unsigned long       pfn;            // 物理页帧号
    
    // 虚拟内存关联
    struct address_space *mapping;      // 地址空间映射
    unsigned long       index;          // 在mapping中的偏移
    
    // 链表管理
    struct list_head    lru;            // LRU链表
    struct list_head    buddy_list;     // 伙伴系统链表
    
    // 私有数据 (复用)
    union {
        unsigned long   private;        // 私有数据
        void            *private_data;
    };
    
    // 虚拟地址映射 (仅低端内存有效)
    void                *virtual;       // 内核虚拟地址
    
    // 所属区域
    struct zone         *zone;          // 所属内存区域
    struct pglist_data  *pgdat;         // 所属NUMA节点
};

// ==================== 链表结构 ====================
// struct list_head 已在 Aura内核唯一总契约头.h 中定义

// ==================== 页表类型定义 (必须在结构体使用之前) ====================
typedef uint64_t    pgd_t;
typedef uint64_t    pud_t;
typedef uint64_t    pmd_t;
typedef uint64_t    pte_t;
typedef uint64_t    pgprot_t;
typedef uint64_t    gfp_t;
typedef atomic_long atomic_long_t;

// ==================== 红黑树基础 ====================
struct rb_node {
    unsigned long       rb_parent_color;
    struct rb_node      *rb_right;
    struct rb_node      *rb_left;
};

struct rb_root {
    struct rb_node      *rb_node;
};

// ==================== 地址空间结构 ====================
struct address_space {
    struct inode        *host;          // 所属inode
    struct rb_root      page_tree;      // 页面树 (改用rb_root)
    atomic_int          i_mmap_writable;
    struct rb_root      i_mmap;         // 区间树
    atomic_int          nrpages;        // 页面数
    atomic_int          writeback_index;
    const struct address_space_operations *a_ops;
};

// ==================== 基数树 (Radix Tree) ====================
#define RADIX_TREE_MAP_SHIFT    6
#define RADIX_TREE_MAP_SIZE     (1UL << RADIX_TREE_MAP_SHIFT)
#define RADIX_TREE_MAP_MASK     (RADIX_TREE_MAP_SIZE - 1)
#define RADIX_TREE_MAX_TAGS     2

struct radix_tree_node {
    unsigned int        count;
    void                *slots[RADIX_TREE_MAP_SIZE];
    unsigned long       tags[RADIX_TREE_MAX_TAGS];
};

struct radix_tree_root {
    unsigned int        height;
    gfp_t               gfp_mask;
    struct radix_tree_node  *rnode;
};

// ==================== 内存区域 (struct zone) ====================
struct zone {
    // 区域名称和标识
    const char          *name;
    enum zone_type      zone_idx;
    
    // 页面统计
    atomic_ulong        managed_pages;  // 管理页面数
    atomic_ulong        spanned_pages;  // 总跨度页面
    atomic_ulong        present_pages;  // 实际存在页面
    
    // 水位线 (watermarks)
    unsigned long       watermark[3];   // min, low, high
    
    // 伙伴系统 - 每阶空闲链表
    struct list_head    free_area[MAX_ORDER];
    unsigned long       nr_free[MAX_ORDER];
    
    // 锁
    atomic_flag         lock;
    
    // LRU链表
    struct list_head    lru[2];         // active, inactive
    unsigned long       nr_lru[2];
    
    // 回收统计
    atomic_ulong        pages_scanned;
    atomic_ulong        pages_reclaimed;
    
    // 所属节点
    struct pglist_data  *zone_pgdat;
    unsigned long       zone_start_pfn;
};

// ==================== NUMA节点描述符 (struct pglist_data) ====================
struct pglist_data {
    // 区域数组
    struct zone         node_zones[MAX_NR_ZONES];
    int                 nr_zones;
    
    // 节点内存描述
    unsigned long       node_start_pfn;
    unsigned long       node_present_pages;
    unsigned long       node_spanned_pages;
    
    // 节点ID
    int                 node_id;
    
    // 总管理页面
    atomic_ulong        totalmanaged_pages;
    
    // 节点状态
    atomic_int          kswapd_wait;
    atomic_bool         kswapd_running;
};

// ==================== Slab缓存 (struct kmem_cache) ====================
/* 名实：本结构只是 kmalloc 薄包装（真 slab 在 运行库桩.c）；
   slabs_full/partial/free 等字段从不会被读，已删除。 */
struct kmem_cache {
    const char          *name;          // 缓存名称
    size_t              size;           // 对象大小
    size_t              align;          // 对齐要求
    unsigned int        flags;

    // 构造函数/析构函数
    void                (*ctor)(void *);
    void                (*dtor)(void *);

    atomic_int          active_objs;    // 活跃对象数
    atomic_int          total_objs;     // 累计分配次数
};

// ==================== VMA操作表 ====================
struct vm_operations_struct {
    void (*open)(struct vm_area_struct *area);
    void (*close)(struct vm_area_struct *area);
    int (*fault)(struct vm_area_struct *vma, unsigned long address);
    int (*page_mkwrite)(struct vm_area_struct *vma, unsigned long address);
    int (*access)(struct vm_area_struct *vma, unsigned long addr,
                  void *buf, int len, int write);
};

// ==================== 虚拟内存区域 (struct vm_area_struct) ====================
struct vm_area_struct {
    // 地址范围 [vm_start, vm_end)
    unsigned long       vm_start;
    unsigned long       vm_end;
    
    // 链表链接
    struct vm_area_struct   *vm_next;
    struct vm_area_struct   *vm_prev;
    struct rb_node      vm_rb;          // 红黑树节点
    
    // 所属地址空间
    struct mm_struct    *vm_mm;
    
    // 页保护属性
    pgprot_t            vm_page_prot;
    unsigned long       vm_flags;
    
    // 文件映射
    struct file         *vm_file;
    unsigned long       vm_pgoff;       // 文件内偏移
    
    // 操作函数
    const struct vm_operations_struct *vm_ops;
    
    // 私有数据
    void                *vm_private_data;
    
    // 区间树链接 (用于文件映射)
    struct rb_node      shared_rb;
};

// ==================== 进程地址空间 (struct mm_struct) ====================
struct mm_struct {
    // VMA管理
    struct vm_area_struct   *mmap;      // VMA链表头
    struct rb_root      mm_rb;          // VMA红黑树根
    
    // 地址空间范围
    unsigned long       task_size;      // 用户空间大小
    unsigned long       start_code, end_code;
    unsigned long       start_data, end_data;
    unsigned long       start_brk, brk;
    unsigned long       start_stack;
    unsigned long       arg_start, arg_end;
    unsigned long       env_start, env_end;
    
    // 页表
    pgd_t               *pgd;           // 页全局目录
    
    // 引用计数
    atomic_int          mm_users;       // 用户计数
    atomic_int          mm_count;       // 引用计数
    
    // 内存统计
    atomic_long_t       total_vm;       // 总页面数
    atomic_long_t       locked_vm;      // 锁定页面
    atomic_long_t       rss;            // 驻留页面
    
    // 标志
    atomic_int          flags;
    
    // 锁
    atomic_flag         mmap_lock;
};

// ==================== 页表相关常量 ====================
#define PGDIR_SHIFT     39
#define PUD_SHIFT       30
#define PMD_SHIFT       21
#define PAGE_SHIFT      12

#define PTRS_PER_PGD    512
#define PTRS_PER_PUD    512
#define PTRS_PER_PMD    512
#define PTRS_PER_PTE    512

#define PGD_SIZE        (PTRS_PER_PGD * sizeof(pgd_t))

// ==================== GFP标志 ====================
#define GFP_KERNEL      0x00001
#define GFP_ATOMIC      0x00002
#define GFP_DMA         0x00004
#define GFP_HIGHUSER    0x00008
#define GFP_USER        0x00010
#define GFP_NOWAIT      0x00020
#define GFP_NOIO        0x00040
#define GFP_NOFS        0x00080
#define GFP_WAIT        0x00100
#define GFP_HIGH        0x00200
#define GFP_IO          0x00400
#define GFP_FS          0x00800
#define GFP_COLD        0x01000
#define GFP_NOWARN      0x02000
#define GFP_REPEAT      0x04000
#define GFP_NOFAIL      0x08000
#define GFP_NORETRY     0x10000
#define GFP_ZERO        0x20000

// ==================== VMA标志 ====================
#define VM_READ         0x00000001
#define VM_WRITE        0x00000002
#define VM_EXEC         0x00000004
#define VM_SHARED       0x00000008
#define VM_MAYREAD      0x00000010
#define VM_MAYWRITE     0x00000020
#define VM_MAYEXEC      0x00000040
#define VM_MAYSHARE     0x00000080
#define VM_GROWSDOWN    0x00000100
#define VM_GROWSUP      0x00000200
#define VM_NOHUGEPAGE   0x00000400
#define VM_HUGEPAGE     0x00000800
#define VM_PFNMAP       0x00001000
#define VM_DENYWRITE    0x00002000
#define VM_LOCKED       0x00004000
#define VM_IO           0x00008000
#define VM_SEQ_READ     0x00010000
#define VM_RAND_READ    0x00020000
#define VM_DONTCOPY     0x00040000
#define VM_DONTEXPAND   0x00080000
#define VM_ACCOUNT      0x00100000
#define VM_NORESERVE    0x00200000
#define VM_HUGETLB      0x00400000
#define VM_NONLINEAR    0x00800000
#define VM_MAPPED_COPY  0x01000000
#define VM_INSERTPAGE   0x02000000
#define VM_ALWAYSDUMP   0x04000000
#define VM_CAN_NONLINEAR 0x08000000
#define VM_MIXEDMAP     0x10000000
#define VM_SAO          0x20000000
#define VM_PFN_AT_MMAP  0x40000000
#define VM_MERGEABLE    0x80000000

// ==================== 全局变量 ====================
static struct page      *mem_map = NULL;        // 页面描述符数组
static struct pglist_data   *node_data[MAX_NUMNODES] = {NULL};
static struct kmem_cache    *slab_caches = NULL;
static int              nr_slab_caches = 0;
/* mm_init 实际管理的总页数（buddy 合并/越界检查、virt_to_page 边界） */
static unsigned long    g_total_pages = 0;
/* 接入：伙伴系统就绪标志（mm_init 成功）——运行库桩 据此走伙伴路径 */
static bool g_buddy_ready = false;
/* 接入：内存探测.c（bitmap 页分配器）导出的接口 */
extern void *page_alloc_contig(size_t bytes);
extern bool mm_bitmap_used(unsigned long idx);
extern uint64_t mm_total_pages(void);
extern uint64_t mm_phys_base(void);   /* 物理内存基址（位图位 i ↔ g_page_base+i*4K） */

// 内存区域水位线比例
#define WMARK_MIN       0
#define WMARK_LOW       1
#define WMARK_HIGH      2

// ==================== 链表操作 ====================
// struct list_head, list_add, list_del, INIT_LIST_HEAD 等已在 Aura内核唯一总契约头.h 中定义

// ==================== 前向声明 ====================
unsigned long try_to_free_pages(unsigned long nr_to_free);

// ==================== 页面标志操作 ====================
static inline void set_page_flag(struct page *page, int flag) {
    page->flags |= (1UL << flag);
}

static inline void clear_page_flag(struct page *page, int flag) {
    page->flags &= ~(1UL << flag);
}

static inline bool test_page_flag(struct page *page, int flag) {
    return (page->flags >> flag) & 1;
}

static inline void set_page_refcount(struct page *page, int count) {
    atomic_store(&page->_refcount, count);
}

static inline int get_page_refcount(struct page *page) {
    return atomic_load(&page->_refcount);
}

static inline void get_page(struct page *page) {
    atomic_fetch_add(&page->_refcount, 1);
}

void __free_pages(struct page *page, unsigned int order);
static inline void put_page(struct page *page) {
    /* 与 __free_pages 共用一条路径，三态语义统一；此处自行 decrement 会把 0 减成 -1，
       页永久泄漏且无人报警。 */
    if (!page) return;
    /* 【稳定性】page->private 是 union 字段，页缓存/私有数据也会占用它：
       若低 32 位恰好落在合法阶范围内，就会按"错误阶"释放整块，连带把相邻
       仍在使用的页还给伙伴系统 → 静默内存踩踏。越界阶一律按 0 阶释放。 */
    unsigned int o = (unsigned int)page->private;
    if (o >= MAX_ORDER) o = 0;
    __free_pages(page, o);
}

// ==================== PFN转换 ====================
/* 物理↔内核虚拟线性映射唯一换算点：
     phys <  2GB : virt = phys + AURA_HIGHHALF_OFFSET  （老窗口，与内核映像同一片）
     phys >= 2GB : virt = phys + AURA_PHYSMAP_OFF      （physmap，PML4[510]）
   为什么必须两段：老窗口只有 2GB 虚拟空间，物理 2GB 相加即回绕成 0 ——
   这正是页池长期只能用 2GB 的根因。
   单一换算点原则不变：任何地方都不许手写 + AURA_HIGHHALF_OFFSET。 */

static inline uintptr_t page_phys_to_virt(uintptr_t phys) {
    if (phys >= 0x80000000ULL) return phys + AURA_PHYSMAP_OFF;
    return phys + AURA_HIGHHALF_OFFSET;
}
/* 反向：虚拟 → 物理。
   注意判断顺序 —— 高半区窗口(0xFFFFFFFF8...)在地址上【高于】physmap(0xFFFFFF8...)，
   必须先判高半区；反之会把内核映像自身的地址误算成 physmap 偏移。
   不在任何窗口（如低半区恒等地址）返回 0：无符号减法会把这类地址下溢成
   天文数字的"物理地址"，下游只按 pfn 越界判错，等于放过一个坏地址。 */
static inline uintptr_t page_virt_to_phys(uintptr_t virt) {
    if (virt >= AURA_HIGHHALF_OFFSET) return virt - AURA_HIGHHALF_OFFSET;
    if (virt >= AURA_PHYSMAP_OFF && virt < AURA_PHYSMAP_OFF + AURA_PHYSMAP_LIMIT)
        return virt - AURA_PHYSMAP_OFF;
    return 0;
}

/* 对外换算接口（供 DMA 驱动使用）：硬件只认物理地址，唯一换算点；
   传 0 或非映射区地址返回 0，便于调用方判错。 */
uint64_t aura_virt_to_phys(const void *virt) {
    uintptr_t v = (uintptr_t)virt;
    if (!v) return 0;
    if (v >= AURA_HIGHHALF_OFFSET) return (uint64_t)(v - AURA_HIGHHALF_OFFSET);
    if (v >= AURA_PHYSMAP_OFF && v < AURA_PHYSMAP_OFF + AURA_PHYSMAP_LIMIT)
        return (uint64_t)(v - AURA_PHYSMAP_OFF);
    return 0;                                 /* 不在任何线性映射窗口内 */
}

/* 物理 → 内核虚拟（线性映射唯一正向入口，支持物理 0..4GB）。
   页表/内存管理/驱动一律走这里：2GB 以上的物理页只有 physmap 窗口能访问，
   手写 + AURA_HIGHHALF_OFFSET 会回绕成 0 并立刻 #PF。 */
uint64_t aura_phys_to_virt(uint64_t phys) {
    return (uint64_t)page_phys_to_virt((uintptr_t)phys);
}

static inline unsigned long page_to_pfn(struct page *page) {
    return page ? page->pfn : 0;
}

static inline struct page *pfn_to_page(unsigned long pfn) {
    if (!mem_map || pfn >= g_total_pages) return NULL;
    return &mem_map[pfn];
}

static inline void *page_to_virt(struct page *page) {
    if (!page) return NULL;
    return (void *)page_phys_to_virt((uintptr_t)mm_phys_base() + (page->pfn << PAGE_SHIFT));
}

static inline struct page *virt_to_page(void *addr) {
    if (!addr || !mem_map) return NULL;
    uint64_t base = page_phys_to_virt((uintptr_t)mm_phys_base());
    uint64_t a = (uint64_t)addr;
    if (a < base) return NULL;
    unsigned long pfn = (a - base) >> PAGE_SHIFT;
    return pfn_to_page(pfn);
}

// ==================== 伙伴系统 ====================

static inline unsigned long buddy_pfn(unsigned long pfn, unsigned int order) {
    return pfn ^ (1UL << order);
}

/* 诊断·临时 ：order-10 曾发出仍在用的 4MB 块（调用方 memset 毁掉
   别人的页表）。阴影位图记录在用页；分配/合并前拒绝含在用页的块并打印最近 32 条事件。
   覆盖范围必须 >= 本内核能管理的最大页数：内存探测.c 把总页数上限钉在
   1048576（4GB），原先的 64KB 位图只覆盖 524288 页 = 2GB，2GB 以上的 pfn
   全部被静默漏标 —— 诊断在最需要它的高内存段反而失效。 */
#define MM_SHADOW_PAGES 1048576UL                  /* 4GB / 4KB */
#define MM_SHADOW_BYTES (MM_SHADOW_PAGES / 8UL)    /* 128KB */
static uint8_t g_mm_shadow[MM_SHADOW_BYTES];

static inline bool mm_shadow_test(unsigned long pfn) {
    unsigned long idx = pfn >> 3;
    if (idx >= MM_SHADOW_BYTES) return false;
    return ((g_mm_shadow[idx] >> (pfn & 7)) & 1u) != 0;
}
static inline void mm_shadow_set(unsigned long pfn) {
    unsigned long idx = pfn >> 3;
    if (idx < MM_SHADOW_BYTES) g_mm_shadow[idx] |= (uint8_t)(1u << (pfn & 7));
}
static inline void mm_shadow_clear(unsigned long pfn) {
    unsigned long idx = pfn >> 3;
    if (idx < MM_SHADOW_BYTES) g_mm_shadow[idx] &= (uint8_t)~(1u << (pfn & 7));
}
static inline bool mm_shadow_any(unsigned long pfn, unsigned long cnt) {
    for (unsigned long i = 0; i < cnt; i++)
        if (mm_shadow_test(pfn + i)) return true;
    return false;
}

/* 事件日志: kind 0=分配 1=释放。只记最近 32 条，用于重叠时的现场还原。 */
#define MM_EV_N 32
struct mm_ev { unsigned long pfn; unsigned long ra; unsigned int order; unsigned char kind; };
static struct mm_ev g_mm_ev[MM_EV_N];
static unsigned long g_mm_ev_seq = 0;

static void mm_ev_add(unsigned char kind, unsigned long pfn, unsigned int order, unsigned long ra) {
    struct mm_ev *e = &g_mm_ev[g_mm_ev_seq & (MM_EV_N - 1)];
    e->kind = kind; e->pfn = pfn; e->order = order; e->ra = ra;
    g_mm_ev_seq++;
}
static void mm_ev_dump(void) {
    unsigned long n = g_mm_ev_seq < MM_EV_N ? g_mm_ev_seq : MM_EV_N;
    printk("[MM-EV] 最近 %lu 条事件(序号 类型 pfn order 调用点):\n", n);
    for (unsigned long i = 0; i < n; i++) {
        unsigned long k = g_mm_ev_seq - n + i;
        struct mm_ev *e = &g_mm_ev[k & (MM_EV_N - 1)];
        printk("[MM-EV] %lu %s pfn=%lx order=%u RA=%lx\n",
               k, e->kind ? "FREE" : "ALLOC", e->pfn, e->order, e->ra);
    }
}
/* 取证输出只打一次，避免刷屏拖垮串口 */
static bool g_mm_bug_reported = false;
static unsigned long g_mm_bug_pfn = 0;
static unsigned int  g_mm_bug_order = 0;
static unsigned long g_mm_bug_ra = 0;

/* 报告一次"空闲链/合并目标里含在用页" */
static void mm_bug_report(const char *where) {
    if (g_mm_bug_reported || !g_mm_bug_pfn) return;
    g_mm_bug_reported = true;
    printk("[MM-BUG] %s: 目标块含在用页 head=%lx order=%u caller=%lx\n",
           where, g_mm_bug_pfn, g_mm_bug_order, g_mm_bug_ra);
    mm_ev_dump();
}

/* 临界区原语：取锁与关中断绑定为一个操作。否则同核"持锁→被时钟中断→
   中断里再取同一把锁"自死锁（静默卡死）。 */
static inline unsigned long mm_lock_irq(struct zone *z) {
    unsigned long flags;
    __asm__ __volatile__("pushfq; popq %0; cli" : "=r"(flags) :: "memory");
    while (atomic_flag_test_and_set_explicit(&z->lock, memory_order_acquire))
        __asm__ __volatile__("pause");
    return flags;
}
static inline void mm_unlock_irq(struct zone *z, unsigned long flags) {
    atomic_flag_clear_explicit(&z->lock, memory_order_release);
    __asm__ __volatile__("pushq %0; popfq" :: "r"(flags) : "memory");
}

struct page *alloc_pages_from_buddy(struct zone *zone, unsigned int order, gfp_t gfp) {
    struct page *page = NULL;
    unsigned int current_order;

    if (!zone || order >= MAX_ORDER) return NULL;

    /* 锁内不得提前 return（带着 cli 返回会造成"中断永久关闭"）。 */
    unsigned long irq_flags = mm_lock_irq(zone);

    for (current_order = order; current_order < MAX_ORDER; current_order++) {
        struct list_head *head = &zone->free_area[current_order];
        if (list_empty(head))
            continue;

        /* 诊断：跳过含在用页的块；发现即记录，解锁后再打印（持锁 printk 会拖住其它核）。 */
        struct list_head *pos;
        struct page *pick = NULL;
        unsigned long scan_guard = 0;   /* 防链表自环/损坏导致持锁死循环 */
        for (pos = head->next; pos != head && scan_guard < 4096; pos = pos->next, scan_guard++) {
            struct page *cand = list_entry(pos, struct page, buddy_list);
            unsigned long cpfn = page_to_pfn(cand);
            if (mm_shadow_any(cpfn, 1UL << current_order)) {
                if (!g_mm_bug_pfn) {
                    g_mm_bug_pfn = cpfn;
                    g_mm_bug_order = current_order;
                    g_mm_bug_ra = (unsigned long)__builtin_return_address(0);
                }
                continue;                       /* 含在用页：不可发出 */
            }
            pick = cand;
            break;
        }
        if (!pick)
            continue;                           /* 本阶全可疑 → 试更高阶 */

        page = pick;
        list_del(&page->buddy_list);
        zone->nr_free[current_order]--;

        while (current_order > order) {
            current_order--;
            struct page *buddy = page + (1UL << current_order);
            set_page_flag(buddy, PG_buddy);
            clear_page_flag(buddy, PG_tail);   /* 空闲块头不是复合页尾 */
            buddy->private = current_order;
            list_add(&buddy->buddy_list, &zone->free_area[current_order]);
            zone->nr_free[current_order]++;
        }

        clear_page_flag(page, PG_buddy);

        for (unsigned int i = 0; i < (1UL << order); i++) {
            struct page *p = page + i;
            atomic_store(&p->_refcount, 1);
            p->private = 0;
            /* 块内非头页打 PG_tail：释放路径据此拒绝"释放块中页"。
               此前所有页 private=0，order>0 块的第 2 页去释放时 order=0 恰好
               等于其 private，粒度校验形同虚设 ⇒ 伙伴把块中页单独入链，
               整块随后被重复发放（同一物理页发给两个调用方）。 */
            if (i == 0) clear_page_flag(p, PG_tail);
            else        set_page_flag(p, PG_tail);
        }
        /* 头页在循环后重设 order，否则 put_page 归还时 order 恒 0、大块必然泄漏。 */
        page->private = order;

        break;
    }

    mm_unlock_irq(zone, irq_flags);   /* 解锁 = 同时恢复中断状态 */
    /* 诊断·临时 : 若扫描时发现"空闲链含在用页", 在此打印取证 */
    mm_bug_report("空闲链");
    return page; // NULL = 分配失败
}

/* 非法状态转移计数（静默吞掉会让问题在别处以崩溃复发）。 */
static unsigned long g_mm_reject_bad_free    = 0;   /* 释放未分配/非唯一引用页 */
static unsigned long g_mm_reject_bad_order   = 0;   /* 【新增】释放粒度与分配粒度不符 */

/* 临界区原语见上方伙伴系统一节（取锁即关中断，解锁即恢复）。 */

/* 归还伙伴系统（调用方须已持 zone->lock）；返回 false = 该页已在空闲链上，
   调用方负责在解锁之后打印。 */
static bool __free_pages_to_buddy_locked(struct page *page, unsigned int order) {
    struct zone *zone = page->zone;
    unsigned long pfn = page_to_pfn(page);

    /* 重复释放防线：已在空闲链上的页必须拒绝，否则二次入链 ⇒ 链损坏 +
       同一物理页发给两个调用方。 */
    if (test_page_flag(page, PG_buddy)) return false;

    set_page_flag(page, PG_buddy);   /* 标记为伙伴系统页面 */

    while (order < MAX_ORDER - 1) {
        unsigned long buddy_pfn_val = buddy_pfn(pfn, order);
        struct page *buddy = pfn_to_page(buddy_pfn_val);

        /* buddy 须在管理范围内（防越界读）、同 zone（防跨区合并）、同阶空闲 */
        if (!buddy || buddy->zone != zone ||
            !test_page_flag(buddy, PG_buddy) || buddy->private != order)
            break;

        /* 诊断：伙伴块若仍含在用页，说明空闲链与使用状态不一致 —— 拒绝合并。 */
        if (mm_shadow_any(buddy_pfn_val, 1UL << order)) {
            if (!g_mm_bug_pfn) {
                g_mm_bug_pfn = buddy_pfn_val;
                g_mm_bug_order = order;
                g_mm_bug_ra = (unsigned long)__builtin_return_address(0);
            }
            break;
        }

        list_del(&buddy->buddy_list);
        zone->nr_free[order]--;
        /* 重复分配根因：合并后只有块头可带 PG_buddy。原实现只清 buddy，
           低地址 buddy 成为新块头时旧 page 仍带标志+旧阶，下次合并会重复入链
           ⇒ 同一物理页"既在空闲链又在用"（实测 pfn=79400 两次发放）。 */
        clear_page_flag(buddy, PG_buddy);
        clear_page_flag(page, PG_buddy);

        /* 取低地址作为新块头，否则 private/标志会留在非头页。 */
        if (buddy_pfn_val < pfn) {
            page = buddy;
            pfn = buddy_pfn_val;
        }
        order++;
    }

    list_add(&page->buddy_list, &zone->free_area[order]);
    zone->nr_free[order]++;
    page->private = order;
    clear_page_flag(page, PG_tail);   /* 合并后的块头不是复合页尾 */
    /* 合并循环里 page 可能变成被 clear 过标志的 buddy，挂链后须重新置位。 */
    set_page_flag(page, PG_buddy);
    return true;
}

/* 【修复】归还裁决需可被调用方看见：原 void 让 mm_free_pages_addr 无论
   成功还是被拒都 return 0。内部实现改为返回 bool（true=确实已入空闲链），
   对外 void free_pages_to_buddy 的契约与 ABI 不变。 */
static bool free_pages_to_buddy_status(struct page *page, unsigned int order) {
    if (!page || order >= MAX_ORDER) return false;

    /* 块中页不是分配单元：直接调用本函数也必须拒绝（__free_pages
       已先判过一次，这里覆盖绕过它直接调用的路径）。 */
    if (test_page_flag(page, PG_tail)) {
        unsigned long n = ++g_mm_reject_bad_order;
        if (n <= 5)
            printk("[MM] 拒绝释放: page=%p 是复合页的块中页（只能释放块首页）\n",
                   (void *)page);
        return false;
    }

    struct zone *zone = page->zone;
    if (!zone) return false;

    /* 释放块必须 2^order 对齐，否则 buddy 计算错位、链表被破坏 */
    if (page_to_pfn(page) & ((1UL << order) - 1)) return false;

    unsigned long irq_flags = mm_lock_irq(zone);
    bool ok = __free_pages_to_buddy_locked(page, order);
    mm_unlock_irq(zone, irq_flags);   /* 解锁 = 同时恢复中断状态 */
    mm_bug_report("释放合并");        /* 临时取证: 合并目标含在用页时打印一次 */

    if (!ok) {
        /* 诊断打印必须在解锁之后：持锁 printk 会让其它核在自旋锁上干等。 */
        unsigned long n = ++g_mm_reject_bad_free;
        if (n <= 5)
            printk("[MM] 拒绝释放: page=%p 已在空闲链上(重复释放), 累计 %lu\n",
                   (void *)page, n);
    }
    return ok;
}

void free_pages_to_buddy(struct page *page, unsigned int order) {
    (void)free_pages_to_buddy_status(page, order);
}

// ==================== 页面分配接口 ====================
struct page *alloc_pages(gfp_t gfp, unsigned int order) {
    // 简化实现：只使用ZONE_NORMAL
    struct pglist_data *pgdat = node_data[0];
    if (!pgdat) return NULL;
    if (order >= MAX_ORDER) return NULL;

    struct zone *zone = &pgdat->node_zones[ZONE_NORMAL];

    /* 原水位线逻辑调用空回收 + sched_yield，并在 <min/2 时直接拒绝分配；
       改为直接尝试，回收语义待接入。 */
    struct page *page = alloc_pages_from_buddy(zone, order, gfp);

    if (page && (gfp & GFP_ZERO)) {
        /* 高半区同一块内页地址连续，一次清零即可（原逐页调用 page_to_virt）。 */
        void *vaddr = page_to_virt(page);
        if (vaddr) memset(vaddr, 0, (size_t)PAGE_SIZE << order);
    }

    return page;
}

/* 【修复】释放是否真的落地必须可被调用方看见（原 void 让
   mm_free_pages_addr 无条件 return 0，被拒的释放被当成功：页永久泄漏且
   阴影位已被提前清空，现场被抹掉）。返回 true 仅当整块确实回到伙伴空闲链；
   false = 被拒（块中页/阶不符/非块首页/重复释放/未分配）或仅减了引用。
   对外 void __free_pages 契约与 ABI 不变。 */
static bool __free_pages_status(struct page *page, unsigned int order) {
    if (!page || order >= MAX_ORDER) return false;

    /* 块内非头页（PG_tail）绝不能单独释放：它不是分配单元。
       必须在 order 校验之前判 —— 尾页 private=0 会让 order=0 的释放
       看起来"粒度一致"而蒙混过关。 */
    if (test_page_flag(page, PG_tail)) {
        g_mm_reject_bad_order++;
        if (g_mm_reject_bad_order <= 5)
            printk("[MM] 拒绝释放: page=%p 是复合页的块中页（只能释放块首页）\n",
                   (void *)page);
        return false;
    }

    /* 释放粒度必须与分配粒度一致：原实现完全信任调用方 order，
       order-3 释放 order-0 页会把紧邻 7 个在用页标成空闲 ⇒ 后续分配给别的任务
       ⇒ 静默数据损坏。以头页 private（分配时记录）为准，不一致拒绝并计数。 */
    {
        unsigned int alloc_order = (unsigned int)page->private;
        if (alloc_order != order) {
            g_mm_reject_bad_order++;
            if (g_mm_reject_bad_order <= 5)
                printk("[MM] 拒绝释放: page=%p 释放 order=%u 但分配时 order=%u"
                       "（释放粒度必须与分配一致）\n",
                       (void *)page, order, alloc_order);
            return false;
        }
    }

    /* 引用计数三态：rc==1 归还伙伴；rc>1 只减引用；rc==0 属非法释放，
       拒绝并计数（原实现静默放行，是 double-free 的入口）。 */
    {
        int rc = (int)atomic_load(&page->_refcount);
        if (rc == 0) {
            g_mm_reject_bad_free++;
            if (g_mm_reject_bad_free <= 5)
                printk("[MM] 拒绝释放: page=%p 引用计数=0(未分配/已释放), 累计 %lu\n",
                       (void *)page, (unsigned long)g_mm_reject_bad_free);
            return false;
        }
        if (rc > 1) {
            atomic_fetch_sub(&page->_refcount, 1);   /* 只减引用, 未归零前不归还伙伴 */
            return false;                            /* 页仍在用，不算释放成功 */
        }
    }

    /* rc==1 路径必须先归零再入链：否则二次释放仍看到 rc==1，会被 list_add
       两次 ⇒ 空闲链损坏、同一页发给两个调用方。顺序不可颠倒。 */
    atomic_store(&page->_refcount, 0);
    return free_pages_to_buddy_status(page, order);
}

void __free_pages(struct page *page, unsigned int order) {
    (void)__free_pages_status(page, order);
}

void free_pages(void *addr, unsigned int order) {
    if (!addr) return;
    struct page *page = virt_to_page(addr);
    __free_pages(page, order);
}

/* kmalloc/kfree 由 运行库桩.c 提供（链接优先），本文件不再定义。 */

// ==================== kmem_cache（kmalloc 薄包装，非真 slab） ====================
/* 名实：kmem_cache_alloc 走 kmalloc、free 走 kfree，非真 slab；保留接口仅为
   兼容 Linux 契约，真 slab 在 运行库桩.c。 */
struct kmem_cache *kmem_cache_create(const char *name, size_t size,
                                      size_t align, unsigned int flags,
                                      void (*ctor)(void *)) {
    struct kmem_cache *cache = kmalloc(sizeof(struct kmem_cache), GFP_KERNEL);
    if (!cache) return NULL;
    
    cache->name = name;
    cache->size = size;
    cache->align = align ? align : 8;
    cache->flags = flags;
    cache->ctor = ctor;
    cache->dtor = NULL;
    
    atomic_init(&cache->active_objs, 0);
    atomic_init(&cache->total_objs, 0);
    
    return cache;
}

void kmem_cache_destroy(struct kmem_cache *cache) {
    if (!cache) return;
    /* 无 slab 可释放，只释放结构本身（真 slab 在 运行库桩.c）。 */
    kfree(cache);
}

void *kmem_cache_alloc(struct kmem_cache *cache, gfp_t flags) {
    if (!cache) return NULL;
    
    /* 非 slab 切分，直接 kmalloc；free 同走 kfree，配对无风险。 */
    void *obj = kmalloc(cache->size, flags);
    if (obj && cache->ctor) {
        cache->ctor(obj);
    }
    
    atomic_fetch_add(&cache->active_objs, 1);
    atomic_fetch_add(&cache->total_objs, 1);   /* 累计分配次数 */
    return obj;
}

void kmem_cache_free(struct kmem_cache *cache, void *obj) {
    if (!cache || !obj) return;
    
    if (cache->dtor) {
        cache->dtor(obj);
    }
    
    kfree(obj);
    atomic_fetch_sub(&cache->active_objs, 1);
}

// ==================== 内存映射 (mmap) ====================
/* 【删除死代码】原 find_vma()/insert_vm_struct() 是【第二套】
   VMA 实现（链表挂在 struct mm_struct 上），全仓零调用点。真正的 VMA 层
   在 Aura内核/内存区域.c（按 CR3 分槽的定长表）。
   两套同名概念并存，读者会以为 mm->mmap 链路才是真路径 —— 而它从未被
   mmap/munmap 更新过。留着只会误导，故删除。 */

// ==================== 页表操作 ====================
static inline pgd_t *pgd_offset(struct mm_struct *mm, unsigned long address) {
    return mm->pgd + ((address >> PGDIR_SHIFT) & (PTRS_PER_PGD - 1));
}

static inline pud_t *pud_offset(pgd_t *pgd, unsigned long address) {
    return (pud_t *)pgd + ((address >> PUD_SHIFT) & (PTRS_PER_PUD - 1));
}

static inline pmd_t *pmd_offset(pud_t *pud, unsigned long address) {
    return (pmd_t *)pud + ((address >> PMD_SHIFT) & (PTRS_PER_PMD - 1));
}

static inline pte_t *pte_offset(pmd_t *pmd, unsigned long address) {
    return (pte_t *)pmd + ((address >> PAGE_SHIFT) & (PTRS_PER_PTE - 1));
}

/* 【删除死代码】原 map_page()/unmap_page() 是"只改 rss 计数、
   不建页表"的占位实现（原注释自认"命名勿当实现"），全仓零调用点。
   真正的页映射在 Aura内核/页表管理.c 的 map_page_2m / map_page_4k。
   留着这两个名字只会让后来者接到假接口上（调用成功但页表没动），故删除。 */

// ==================== 内存初始化 ====================
static void init_zone(struct zone *zone, enum zone_type idx,
                      unsigned long start_pfn, unsigned long end_pfn) {
    zone->name = (idx == ZONE_DMA) ? "DMA" :
                 (idx == ZONE_NORMAL) ? "Normal" : "HighMem";
    zone->zone_idx = idx;
    zone->zone_start_pfn = start_pfn;
    
    atomic_init(&zone->managed_pages, end_pfn - start_pfn);
    atomic_init(&zone->spanned_pages, end_pfn - start_pfn);
    atomic_init(&zone->present_pages, end_pfn - start_pfn);
    
    // 初始化水位线 (简化)
    unsigned long managed = end_pfn - start_pfn;
    zone->watermark[WMARK_MIN] = managed / 32;
    zone->watermark[WMARK_LOW] = managed / 16;
    zone->watermark[WMARK_HIGH] = managed / 8;
    
    // 初始化伙伴系统链表
    for (int i = 0; i < MAX_ORDER; i++) {
        INIT_LIST_HEAD(&zone->free_area[i]);
        zone->nr_free[i] = 0;
    }
    
    // 初始化LRU链表
    INIT_LIST_HEAD(&zone->lru[0]);  // active
    INIT_LIST_HEAD(&zone->lru[1]);  // inactive
    zone->nr_lru[0] = 0;
    zone->nr_lru[1] = 0;
    
    atomic_flag_clear(&zone->lock);
    atomic_init(&zone->pages_scanned, 0);
    atomic_init(&zone->pages_reclaimed, 0);
}

/* 位图退役桥接：bytes → 最小 2^n 页 order → 返回可写虚拟地址
   （与位图版语义一致：page_address 已含物理基址）。 */
extern void mm_bitmap_mark_used(unsigned long idx);
extern void mm_set_buddy_bridge(void *(*fn)(size_t bytes));
void *page_address(struct page *page);

static void *mm_buddy_alloc_bytes(size_t bytes) {
    if (!node_data[0]) return NULL;                    /* 伙伴未就绪 → 如实失败 */
    unsigned long pages = (bytes + PAGE_SIZE - 1) / PAGE_SIZE;
    if (pages == 0) return NULL;
    unsigned int order = 0;
    while (order < MAX_ORDER && (1UL << order) < pages) order++;
    if (order >= MAX_ORDER || (1UL << order) < pages) return NULL;   /* 超限如实失败 */
    struct zone *z = &node_data[0]->node_zones[ZONE_NORMAL];
    struct page *pg = alloc_pages_from_buddy(z, order, GFP_KERNEL);
    return pg ? page_address(pg) : NULL;
}

int mm_init(unsigned long total_pages) {
    /* mm_phys_base() 与位图侧 g_page_base 本就是同一变量，自比无意义；
       真正的隐患是物理→虚拟换算多处实现，已收敛到 page_phys_to_virt()。 */
    /* 【稳定性】防重入：入口与探测路径各调一次，第二次会重新分配并对整段
       mem_map 做 memset —— 把正在使用页的 _refcount/flags 全清零，这些页
       从此"既不在空闲链也不在使用", 再释放会被拒 → 大面积永久泄漏。
       三态标记：0=未初始化 1=初始化中/已尝试 2=已完成；非 0 一律直接返回。 */
    static int mm_state;
    if (mm_state != 0) return 0;
    mm_state = 1;
    /* 【修复】下面三处失败分支都把 mm_state 退回 0：原实现停在 1，
       重试被上面的 mm_state!=0 当作"已初始化"直接返回 0 —— 调用方看到成功，
       实际 mem_map/node_data 全空，故障点与真因彻底脱节。 */
    /* 【稳定性】0 页不能抬升成 MIN_PAGE_COUNT：探测失败时（内存探测.c 存在该路径）
       抬升后伙伴系统会开始发放 pfn 0..255 —— 那段可能是 MMIO/内核映像，
       一发放就是越界写。0 一律判失败，交给上层走"无内存"降级。 */
    if (total_pages == 0) {
        printk("[MM] 致命: 物理内存探测结果为 0 页, 拒绝初始化\n");
        mm_state = 0;                    /* 【修复】失败回退：允许重试，勿留"已尝试" */
        return -1;
    }
    if (total_pages < MIN_PAGE_COUNT) {
        total_pages = MIN_PAGE_COUNT;
    }
    g_total_pages = total_pages;

    /* mem_map 走 page_alloc_contig：避免"伙伴初始化依赖 slab"，
       且 4GB 内存时该对象可达 100MB，slab 大对象一次分配不下。 */
    size_t map_bytes = total_pages * sizeof(struct page);
    mem_map = page_alloc_contig(map_bytes);
    if (!mem_map) {
        printk("[MM] 致命: mem_map 分配失败(%lu KB, total_pages=%lu)\n",
               (unsigned long)(map_bytes / 1024), (unsigned long)total_pages);
        mm_state = 0;                    /* 【修复】失败回退：允许重试 */
        return -1;
    }
    /* 【启动日志查出】把 mem_map 从低半区搬到 physmap 别名。
       ------------------------------------------------------------------
       问题：page_alloc_contig 的位图路径返回的是【物理地址当指针】
       （内存探测.c: `return (void *)(g_page_base + i * PAGE_SIZE)`，
       g_page_base=1MB），所以 mem_map 拿到的是 0x10000000 —— 而
       MMAP_AREA_LO 恰好也是 0x10000000（内存区域.c:134），任何应用第一次
       匿名 mmap 的 next_hint 就落在同一地址。应用页表里这段是私有的
       4KB 映射，于是同一 CR3 下 0x10000000 指向用户的页帧，内核却仍把它
       当 mem_map 用 → 用户可直接操控全机页元数据（读写任意页状态）。
       注意这不是"理论风险"：vma_mmap 的 next_hint 初值就是 MMAP_AREA_LO。
       修法：把基址换成 physmap 别名（PML4[510]，所有进程页表都共享），
       物理位置不变、pfn 索引算术不变，但不再占用任何用户可映射的 VA。
       此后低半区再无内核对象与用户窗口重合（应用段/栈/堆是显式预留的）。 */
    {
        uintptr_t mmv = (uintptr_t)mem_map;
        if (mmv < AURA_PHYSMAP_OFF) {          /* 低半区 ⇒ 恒等映射，VA 即物理 */
            uint64_t hi = aura_phys_to_virt((uint64_t)mmv);
            if (hi) {
                printk("[MM] mem_map 迁移低半区→physmap: phys=%lx %p -> %lx\n",
                       (unsigned long)mmv, mem_map, (unsigned long)hi);
                mem_map = (struct page *)(uintptr_t)hi;
            }
        }
    }
    /* 【诊断·临时】mem_map 区间：确认它不落在模块/内核映像上。 */
    printk("[MM] mem_map ptr=%p bytes=%lu\n", mem_map, (unsigned long)map_bytes);
    memset(mem_map, 0, map_bytes);

    // 初始化NUMA节点
    struct pglist_data *pgdat = kcalloc(1, sizeof(struct pglist_data), GFP_KERNEL);
    if (!pgdat) {
        /* mem_map 已占用位图页，无法逐页归还（伙伴未建立）；保留占用 */
        mm_state = 0;                    /* 【修复】失败回退：允许重试 */
        return -1;
    }

    pgdat->node_id = 0;
    pgdat->node_start_pfn = 0;
    pgdat->node_present_pages = total_pages;
    pgdat->node_spanned_pages = total_pages;
    pgdat->nr_zones = MAX_NR_ZONES;
    atomic_init(&pgdat->totalmanaged_pages, total_pages);

    node_data[0] = pgdat;

    // 划分区域 (简化：假设全部内存为NORMAL区域)
    unsigned long dma_end = (total_pages > 4096) ? 4096 : total_pages / 4;
    unsigned long normal_end = total_pages;

    init_zone(&pgdat->node_zones[ZONE_DMA], ZONE_DMA, 0, dma_end);
    init_zone(&pgdat->node_zones[ZONE_NORMAL], ZONE_NORMAL, dma_end, normal_end);
    /* HIGHMEM 未启用但 nr_zones=3，须初始化空区间（否则遍历到未初始化的 free_area）。 */
    init_zone(&pgdat->node_zones[ZONE_HIGHMEM], ZONE_HIGHMEM, normal_end, normal_end);

    pgdat->node_zones[ZONE_DMA].zone_pgdat = pgdat;
    pgdat->node_zones[ZONE_NORMAL].zone_pgdat = pgdat;
    pgdat->node_zones[ZONE_HIGHMEM].zone_pgdat = pgdat;

    /* mem_map 已整体清零（flags/mapping/index/private 无需再逐个写）；
       virtual 按基址递推，避免每页一次 mm_phys_base()（百万次调用）。 */
    uintptr_t vbase = page_phys_to_virt((uintptr_t)mm_phys_base());
    for (unsigned long i = 0; i < total_pages; i++) {
        struct page *page = &mem_map[i];
        page->pfn = i;
        page->pgdat = pgdat;
        page->zone = (i < dma_end) ? &pgdat->node_zones[ZONE_DMA]
                                   : &pgdat->node_zones[ZONE_NORMAL];
        atomic_init(&page->_refcount, 0);
        atomic_init(&page->_mapcount, -1);
        INIT_LIST_HEAD(&page->lru);
        INIT_LIST_HEAD(&page->buddy_list);
        /* + 高半区线性映射（换算走单一实现 page_phys_to_virt） */
        page->virtual = (void *)(vbase + (i << PAGE_SHIFT));
    }

    /* 位图空闲页逐页交给伙伴（自动合并成大块），移交后同步在位图置占用：
       只"复制空闲事实"会让两个分配器同时持有同一批页（page_alloc_contig 运行期仍在用）。
       所有权只留一个真值源：伙伴系统。 */
    for (unsigned long i = 0; i < total_pages; ) {
        if (mm_bitmap_used(i)) { i++; continue; }
        /* 按同 zone 连续空闲段整段取一次 zone 锁（原逐页 cli/popfq + 原子标志，
           4GB 内存约 100 万次取锁）。 */
        struct zone *z = mem_map[i].zone;
        unsigned long j = i;
        while (j < total_pages && mem_map[j].zone == z && !mm_bitmap_used(j)) j++;
        unsigned long f = mm_lock_irq(z);
        for (unsigned long k = i; k < j; k++) {
            __free_pages_to_buddy_locked(&mem_map[k], 0);
            mm_bitmap_mark_used(k);   /* 位图同步置占用: 不再视为空闲 */
        }
        mm_unlock_irq(z, f);
        i = j;
    }

    g_buddy_ready = true;   /* 伙伴系统就绪，slab 切换走 alloc_pages */
    printk("[MM] 伙伴就绪: total_pages=%lu nr_free[10]=%lu [11]=%lu [12]=%lu\n",
           (unsigned long)g_total_pages,
           (unsigned long)pgdat->node_zones[ZONE_NORMAL].nr_free[10],
           (unsigned long)pgdat->node_zones[ZONE_NORMAL].nr_free[11],
           (unsigned long)pgdat->node_zones[ZONE_NORMAL].nr_free[12]);

    /* 位图分配器退役：page_alloc_contig 转派伙伴（桥接见上方），调用点零改动。 */
    mm_set_buddy_bridge(mm_buddy_alloc_bytes);
    (void)内存模块注册总线();
    return 0;
}

/* slab 页分配桥接。伙伴就绪后 alloc_pages 走本组接口；未就绪时
   node_data[0]=NULL 返回 NULL → slab 回退 bitmap。 */

void *page_address(struct page *page) {
    /* + 高半区线性映射（换算走单一实现 page_phys_to_virt） */
    if (!page) return NULL;
    return (void *)page_phys_to_virt((uintptr_t)mm_phys_base() + (page->pfn << PAGE_SHIFT));
}

void *mm_alloc_pages_order(unsigned int order) {
    struct page *p = alloc_pages(GFP_KERNEL, order);

    /* 【诊断·临时】分配打标 + 事件日志（见文件上方 mm_shadow_*）。
       alloc_pages_from_buddy 已拒绝发放含在用页的块；这里若仍看到重复，
       说明位图/事件日志口径需要复核。 */
    if (p) {
        unsigned long pfn = page_to_pfn(p);
        mm_ev_add(0, pfn, order, (unsigned long)__builtin_return_address(0));
        for (unsigned long i = 0; i < (1UL << order); i++) {
            if (mm_shadow_test(pfn + i)) {
                static unsigned long n = 0;
                if (++n <= 10)
                    printk("[MM-OVERLAP] 重复分配 order=%u pfn=%lx (第%lu次)\n",
                           order, (unsigned long)(pfn + i), n);
                break;
            }
            mm_shadow_set(pfn + i);
        }
    }
    mm_bug_report("分配");   /* 若本次分配在扫描空闲链时发现损坏块，打印一次取证 */

    /* 诊断 ：order≥10 失败时打印各阶空闲块，判断高阶合并是否失效。 */
    if (!p && order >= 10) {
        static unsigned long g_diag = 0;
        if (g_diag < 24) {
            g_diag++;
            struct zone *z = node_data[0] ? &node_data[0]->node_zones[ZONE_NORMAL] : NULL;
            if (z) {
                printk("[MM-DBG] 大块分配失败 order=%u ready=%d "
                       "nr_free[10]=%lu [11]=%lu [12]=%lu\n",
                       order, (int)g_buddy_ready,
                       (unsigned long)z->nr_free[10],
                       (unsigned long)z->nr_free[11],
                       (unsigned long)z->nr_free[12]);
            } else {
                printk("[MM-DBG] 大块分配失败 order=%u node_data=NULL\n", order);
            }
        }
    }
    return p ? page_address(p) : NULL;
}

int mm_free_pages_addr(void *addr, unsigned int order) {
    if (!addr || order >= MAX_ORDER) return -1;
    uintptr_t phys = page_virt_to_phys((uintptr_t)addr);
    uintptr_t base = (uintptr_t)mm_phys_base();
    if (!phys) return -1;                    /* 不在任何线性映射窗口：拒绝，别当页 0 释放 */
    if (phys < base) return -1;
    unsigned long pfn = (phys - base) >> PAGE_SHIFT;
    /* 【修复】非块首地址必须拒绝：原实现 pfn &= ~mask 静默向下取整，
       把"块中间某页"当成整块归还，连带块内仍在用的页交给伙伴系统。 */
    if (pfn & ((1UL << order) - 1)) return -1;
    struct page *pg = pfn_to_page(pfn);
    if (!pg) return -1;
    /* 诊断：事件先记；阴影位只在真正归还成功后清 —— 原实现先清后释放，
       释放被拒时现场已被抹掉，泄漏无人报警。 */
    mm_ev_add(1, pfn, order, (unsigned long)__builtin_return_address(0));
    if (!__free_pages_status(pg, order)) return -1;   /* 被拒：如实报错，不改阴影位 */
    for (unsigned long i = 0; i < (1UL << order); i++)
        mm_shadow_clear(pfn + i);
    mm_bug_report("释放合并");   /* 若合并目标含在用页(已拒绝合并), 打印取证 */
    return 0;
}

int mm_free_page_addr(void *addr) {
    return mm_free_pages_addr(addr, 0);
}

bool mm_is_ready(void) {
    return g_buddy_ready;
}

// ==================== 内存统计接口 ====================
unsigned long nr_free_pages(void) {
    unsigned long free = 0;
    struct pglist_data *pgdat = node_data[0];
    if (!pgdat) return 0;
    
    for (int z = 0; z < pgdat->nr_zones; z++) {
        struct zone *zone = &pgdat->node_zones[z];
        for (int o = 0; o < MAX_ORDER; o++) {
            free += zone->nr_free[o] * (1UL << o);
        }
    }
    return free;
}

unsigned long nr_total_pages(void) {
    struct pglist_data *pgdat = node_data[0];
    return pgdat ? atomic_load(&pgdat->totalmanaged_pages) : 0;
}

// ==================== 地址空间操作 ====================
int add_to_page_cache(struct page *page, struct address_space *mapping,
                      unsigned long offset, gfp_t gfp) {
    if (!page || !mapping) return -1;
    
    page->mapping = mapping;
    page->index = offset;
    atomic_fetch_add(&mapping->nrpages, 1);
    
    return 0;
}

void remove_from_page_cache(struct page *page) {
    if (!page) return;
    /* 先取 mapping 快照：两次独立读之间该字段可能被改，会误减别的 address_space。 */
    struct address_space *mapping = page->mapping;
    if (!mapping) return;
    
    atomic_fetch_sub(&mapping->nrpages, 1);
    page->mapping = NULL;
    page->index = 0;
}

// ==================== 页面回收 (简化) ====================
/* 未接入回收器（无 LRU 驱逐、无 swap），如实返回 0；保留接口仅为契约兼容。 */
unsigned long try_to_free_pages(unsigned long nr_to_free) {
    (void)nr_to_free;
    return 0;
}

/* ==================== 模块总线注册（微内核化第一步） ====================
   把「分配页 / 释放页 / 统计」三件事作为服务方法挂到模块总线。
   调用方不再需要 extern 本文件的符号，而是 模块总线_调用(模块_内存, ...)。
   其余函数（slab、页表桥接等）暂不暴露：先迁移"分配/释放/统计"这三个
   最稳定的入口，验证总线机制，再按需扩展。 */
#include "模块总线.h"

static long 内存_方法_分配页(void *参, uint32_t 参长, void *返, uint32_t 返长)
{
    if (!参 || 参长 < sizeof(内存_分配请求) || !返 || 返长 < sizeof(内存_分配应答))
        return 总线_错_参数;
    内存_分配请求 *问 = (内存_分配请求 *)参;
    内存_分配应答 *答 = (内存_分配应答 *)返;
    答->地址 = mm_alloc_pages_order(问->阶);
    return 答->地址 ? 总线_成功 : 总线_错_参数;
}

static long 内存_方法_释放页(void *参, uint32_t 参长, void *返, uint32_t 返长)
{
    if (!参 || 参长 < sizeof(内存_释放请求) || !返 || 返长 < sizeof(内存_释放应答))
        return 总线_错_参数;
    内存_释放请求 *问 = (内存_释放请求 *)参;
    内存_释放应答 *答 = (内存_释放应答 *)返;
    答->结果 = mm_free_pages_addr(问->地址, 问->阶);
    return 答->结果 ? 总线_成功 : 总线_错_参数;
}

static long 内存_方法_统计(void *参, uint32_t 参长, void *返, uint32_t 返长)
{
    (void)参; (void)参长;
    if (!返 || 返长 < sizeof(内存_统计应答)) return 总线_错_参数;
    内存_统计应答 *答 = (内存_统计应答 *)返;
    答->空闲页 = (uint64_t)nr_free_pages();
    答->总页   = (uint64_t)nr_total_pages();
    return 总线_成功;
}

static long 内存_方法_伙伴释放(void *参, uint32_t 参长, void *返, uint32_t 返长)
{
    /* 把 free_pages_to_buddy 暴露为服务方法：参数用裸地址，不跨模块暴露
       struct page 布局。参: [0..7]=页地址, [8..11]=阶；返: int 结果。 */
    if (!参 || 参长 < 12 || !返 || 返长 < 4) return 总线_错_参数;
    uint64_t 页地址 = *(const uint64_t *)参;
    uint32_t 阶     = *(const uint32_t *)((const uint8_t *)参 + 8);
    free_pages_to_buddy((struct page *)(uintptr_t)页地址, 阶);
    *(int *)返 = 0;
    return 总线_成功;
}

static const 模块方法表项 内存_方法表[] = {
    { 内存方法_分配页, 能力_内存, "分配页", 内存_方法_分配页 },
    { 内存方法_释放页, 能力_内存, "释放页", 内存_方法_释放页 },
    { 内存方法_统计,   0, "统计",   内存_方法_统计   },
    { 内存方法_伙伴释放, 0, "伙伴释放", 内存_方法_伙伴释放 },
};

static const 模块服务描述 内存_服务描述 = {
    模块_内存, "内存管理", 内存_方法表, (uint32_t)(sizeof(内存_方法表)/sizeof(内存_方法表[0]))
};

int 内存模块注册总线(void)
{
    /* 【模块任务自注册】向调度器声明本模块的调度实体：
       策略=0 周期=0us 预算=0us。每 500ms 巡检一次内存 */
    {
        extern int 模块任务_自注册(uint16_t, void (*)(void *), int, uint32_t, uint32_t);
        (void)模块任务_自注册(512u, (void (*)(void *))0, 0, 0u, 0u);
    }
    /* 【周期工作注册给调度器】每 500ms 一次内存巡检。 */
    {
        extern int 模块节拍_注册(uint16_t, uint32_t, void (*)(void));
        (void)模块节拍_注册(0x0200u, 500000u, (void (*)(void))内存巡检_一次);
    }
    return 模块总线_注册(&内存_服务描述);
}

/* 【周期巡检回调】由调度器的模块节拍驱动，读本模块统计并打印。
   不依赖任务睡眠唤醒，因此周期是可靠的。 */
int 内存巡检_一次(void)
{
    内存_统计应答 答 = { 0, 0 };
    long 结果 = 内存_方法_统计((void *)0, 0, &答, (uint32_t)sizeof(答));
    static uint32_t 次数;
    次数++;
    if (结果 == 总线_成功 && 次数 <= 3) {
        extern int printk_impl(const char *, ...);
        printk_impl("[内存巡检] #%u 空闲页=%llu 总页=%llu\n",
                    次数, (unsigned long long)答.空闲页, (unsigned long long)答.总页);
    }
    return 0;
}


