/* ============================================================================
 * 注释规则：二字词语，四字成语，五字短语，极简明了，只述所为，不作解释。
 * 内存区域.c — VMA 层（每进程虚拟内存区域表）与真 mmap/munmap/mprotect 语义
 * ----------------------------------------------------------------------------
 * 【为什么必须有这一层】
 *   原来内核的 sy_mmap 是这样的（aura加载器.c）：
 *       static long sy_mmap(long addr, long length, long prot, long flags, long fd, long off) {
 *           (void)prot; (void)flags; (void)fd; (void)off;   <-- 四个参数全丢弃
 *           ... 从堆窗口顺序 bump 分配，memset 清零，返回 ...
 *       }
 *   它【不是 mmap，是个 bump 分配器】。后果：
 *     · munmap 无法归还（没有区间表，不知道释放了哪一段）
 *     · mprotect 无法生效（没有权限概念）
 *     · MAP_FIXED / MAP_ANONYMOUS / 文件映射 全无
 *     · 动态链接器 ld.so 无法工作（它靠 mmap 按段映射 .so）
 *     · 每进程地址空间隔离（per-task CR3）没有地基
 *
 * 【按 Linux 的经验设计，不使用其代码】
 *   Linux 用 vm_area_struct 组成每个 mm 的红黑树/链表，记录
 *     [vm_start, vm_end) + vm_flags + 后端（匿名/文件）
 *   所有内存相关 syscall（mmap/munmap/mprotect/brk/mremap）都只操作这张表，
 *   真正的物理页由缺页异常按需分配。
 *
 *   本实现采用同一模型，但分两步走（因为本项目暂无缺页驱动的按需分配）：
 *     第一步（本文件）：VMA 表 + 【立即映射】
 *       mmap 时就把物理页分配好并映射进页表（内存换简单，语义完整）。
 *     第二步（后续）：加缺页处理，改为按需分配；那时只需把 vma_fault 接上。
 *   这样 munmap/mprotect 的真语义、ld.so 所需的 MAP_FIXED 现在就能工作，
 *   而不必先等缺页引擎。
 *   【更正】本段原写"brk/mremap 也只操作这张表"——不符实：
 *     · brk 仍是 aura加载器.c 的 sy_brk，按 [g_heap_base, g_heap_ceil) 堆窗
 *       bump（扩时清零），完全不动 VMA 表，故 munmap 也管不到堆窗；
 *     · mremap 尚未实现（syscall 入口没有该号）。
 *   照旧注释去推断"brk 的区间能被 munmap 解除"会得到错误结论。
 *
 * 【与 per-task 地址空间的关系】
 *   VMA 表按【CR3（地址空间根）】分槽，而不是按 TID：同一 TID 在不同 CR3
 *   下映射完全不同，而共享同一 CR3 的任务本来就共享同一份映射。
 * ==========================================================================*/

#include <stdint.h>

/* 【自洽改造】按地址归还页走模块总线；总线未注册时回退直接调用。
   这样本模块对"内存管理"的依赖从符号级降为总线方法级。 */
static int 内存区域_归还页_总线(void *页, unsigned 阶)
{
    extern long 模块总线_调用(uint16_t, uint16_t, void *, uint32_t, void *, uint32_t);
    extern int  mm_free_pages_addr(void *addr, unsigned int order);
    struct { void *地址; uint32_t 阶; } 问 = { 页, 阶 };
    struct { int 结果; } 答 = { -1 };
    if (模块总线_调用(0x0200u, 0x0002u, &问, sizeof(问), &答, sizeof(答)) >= 0)
        return 答.结果;
    return mm_free_pages_addr(页, 阶);
}

/* 模块总线的释放载荷（与 模块总线.h 中的布局一致） */
typedef struct { void *地址; unsigned 阶; } 内存释放请求_;
typedef struct { int 结果; }                 内存释放应答_;
#include <stdbool.h>
#include <string.h>
#include "Aura内核唯一总契约头.h"

/* ---- 内核原语 ---- */
extern void    *page_alloc_contig(size_t bytes);   /* 连续物理(=恒等映射虚拟) */
extern int      map_page_4k_owned_prot(uint64_t virt, uint64_t phys, int prot); /* 映射 + 归属位 + 权限 */
extern int      unmap_page_4k_query(uint64_t virt, uint64_t *out_phys); /* 解除并回传归属页帧 */
extern int      mm_free_pages_addr(void *addr, unsigned int order);  /* 按地址归还(order-0 裸页) */

/* 解除映射（定义在下方 vma_map_pages 之后）—— vma_map_pages 失败回滚要用 */
static void     vma_unmap_pages(uint64_t start, uint64_t end);

/* ========================================================================
 * 把一个【裸物理页】还给伙伴系统
 * ------------------------------------------------------------------------
 * page_alloc_contig() 在伙伴系统就绪后转派 buddy，返回的是【裸页】地址
 * （高半区虚拟地址，页帧号 + 高半区偏移），没有 slab 对象头 ——
 * 所以可以直接按 order-0 归还，不需要像 slab 大对象那样减掉对象头。
 *
 * 为什么需要它：mmap 映射失败时，那一页已经从分配器手里出去了，
 * 不还回去就是每次失败泄漏一页（反复失败 ⇒ 物理内存被吃光）。
 * ====================================================================== */
static void mm_free_page_back(void *pg) {
    if (!pg) return;
    /* 【微内核化第一步】优先走模块总线；总线未注册时回退直接调用，
       保证早期初始化（总线尚未初始化）不会因此失效。 */
    {
        extern long 模块总线_调用(uint16_t, uint16_t, void *, uint32_t, void *, uint32_t);
        内存释放请求_ 问 = { pg, 0 };
        内存释放应答_ 答 = { 0 };
        if (模块总线_调用(0x0200u, 0x0002u, &问, sizeof(问), &答, sizeof(答)) < 0)
            mm_free_pages_addr(pg, 0);
    }
}

#define PAGE_SZ   4096UL
#ifndef PAGE_MASK
#define PAGE_MASK (~(PAGE_SZ - 1))
#endif

/* Linux errno */
#define EINVAL  22
#define ENOMEM  12
#define EFAULT  14
#define EEXIST  17

/* Linux prot 位 */
#define PROT_NONE   0x0
#define PROT_READ   0x1
#define PROT_WRITE  0x2
#define PROT_EXEC   0x4

/* Linux mmap flags */
#define MAP_SHARED     0x01
#define MAP_PRIVATE    0x02
#define MAP_FIXED      0x10
#define MAP_ANONYMOUS  0x20
#define MAP_NORESERVE  0x4000
#define MAP_FIXED_NOREPLACE 0x100000

/* ============================================================================
 * VMA 表
 * ----------------------------------------------------------------------------
 * 定长数组的原因：syscall 路径上不应引入分配失败分支；进程的映射段数有界
 * （一个程序通常 5~20 段）。表满时如实返回 ENOMEM，而不是静默丢弃。
 * 分段上限说明：真实 Linux 的 mmap 段数可达数千（大程序/多次 mmap）。
 * 这里给 32 段/任务 —— 对当前阶段的应用足够；不够时返回值会明说（ENOMEM），
 * 不会静默出错。将来改动态分配时，只需替换本的 find_free_slot。
 * ==========================================================================*/
#define VMA_PER_TASK  32
#define VMA_TASK_SLOTS 32

struct vma {
    uint64_t start;     /* 区间起始（含），页对齐 */
    uint64_t end;       /* 区间结束（不含），页对齐 */
    int      prot;      /* PROT_* 位（mprotect 改这个） */
    int      flags;     /* MAP_* 位 */
    int      fd;        /* 文件映射的 fd；-1 = 匿名 */
    uint64_t offset;    /* 文件映射偏移 */
    uint64_t phys_base; /* 历史字段，无读者。注意：mmap 的每页物理地址与虚拟地址
                           无固定关系（来自 page_alloc_contig），真实物理地址
                           只能从 PTE 取（见 vma_unmap_pages）。恒为 0。 */
    bool     used;
};

struct vma_space {
    uint64_t root;      /* 地址空间标识 = CR3 页表根物理地址（0 = 空槽） */
    struct vma vmas[VMA_PER_TASK];
    uint64_t next_hint; /* 下次匿名映射的建议地址（顺序增长） */
};

static struct vma_space g_spaces[VMA_TASK_SLOTS];

/* 匿名映射的地址窗口。
   为什么选这里：本项目的应用基址在 [24MB, 56MB)（PROG_APP_*），
   栈在 128MB 附近、堆在 192MB 附近。取 256MB 起的一段作为 mmap 区，
   与既有布局不重叠，且远离内核高半区映射。
   上限 1GB —— 超过就不必再用恒等映射窗口（本项目恒等映射只到 4GB）。 */
#define MMAP_AREA_LO  0x10000000UL   /* 256MB */
#define MMAP_AREA_HI  0x40000000UL   /* 1GB   */

/* VMA 表的索引键 = 当前 CR3，而不是 TID。
 * 理由：VMA 描述的是"某一张页表根下有哪些区间映射"。
 *   · 同一 TID 在父应用 / 加载器 / 嵌套应用里会切换成不同 CR3，映射完全不同；
 *   · 反过来，多个任务共享同一个内核 CR3 时，映射本来就是同一份，分成多张表
 *     反而会让 munmap 找不到别人建的映射。
 * 之前按 TID 索引 + "tid==0 归一化为 1" 是对不规范键的补丁：终端（无调度任务，
 * CR3=内核主页表）能工作，但应用/嵌套同 TID 不同 CR3 时记录会互相覆盖。 */
static uint64_t current_root(void) {
    uint64_t cr3;
    __asm__ __volatile__ ("mov %%cr3, %0" : "=r"(cr3));
    return cr3 & ~0xFFFULL;
}

static struct vma_space *space_of(uint64_t root, bool create) {
    root &= ~0xFFFULL;
    if (!root) return NULL;                       /* CR3 不可能为 0 */
    for (int i = 0; i < VMA_TASK_SLOTS; i++)
        if (g_spaces[i].root == root) return &g_spaces[i];
    if (!create) return NULL;
    for (int i = 0; i < VMA_TASK_SLOTS; i++) {
        if (g_spaces[i].root == 0) {
            memset(&g_spaces[i], 0, sizeof(g_spaces[i]));
            g_spaces[i].root = root;
            g_spaces[i].next_hint = MMAP_AREA_LO;
            return &g_spaces[i];
        }
    }
    return NULL;                                  /* 地址空间槽满 */
}

static struct vma *vma_alloc(struct vma_space *sp) {
    for (int i = 0; i < VMA_PER_TASK; i++)
        if (!sp->vmas[i].used) return &sp->vmas[i];
    return NULL;
}
static struct vma *vma_find(struct vma_space *sp, uint64_t addr) {
    for (int i = 0; i < VMA_PER_TASK; i++)
        if (sp->vmas[i].used && addr >= sp->vmas[i].start && addr < sp->vmas[i].end)
            return &sp->vmas[i];
    return NULL;
}

/* 对外：区间是否被本地址空间的 VMA 完整覆盖（P0-2 syscall 边界用）。
   为什么需要它：mmap 回来的缓冲在 256MB..1GB，不在加载器的镜像/栈/堆窗内，
   仅按窗判定会把合法的 mmap 缓冲当成非法指针。返回 1=覆盖且可访问；
   0=未覆盖/无映射表/PROT_NONE。相邻多段 VMA 拼接覆盖也算合法。 */
int vma_user_range_ok(uintptr_t addr, size_t len) {
    if (len == 0) return 1;
    if (addr == 0) return 0;
    if (len > (uintptr_t)-1 - addr) return 0;      /* 防回绕 */
    uint64_t end = (uint64_t)addr + (uint64_t)len;
    struct vma_space *sp = space_of(current_root(), false);
    if (!sp) return 0;
    uint64_t cur = (uint64_t)addr;
    int guard = 0;
    while (cur < end && guard++ <= VMA_PER_TASK) {
        struct vma *v = vma_find(sp, cur);
        if (!v || v->prot == PROT_NONE) return 0;
        cur = v->end;                              /* v->end > cur（vma_find 保证） */
    }
    return cur >= end;
}
/* 找一个 [len] 大小的空闲虚拟区间（不与任何既有 VMA 重叠）
 * 【溢出】len 可能是天文数字（调用方漏检）：cand + len 会回绕，循环条件恒真
 * 并返回一个"区间末端越过 MMAP_AREA_HI"的地址。先在入口把 len 限制在窗口
 * 容量内，循环内一律用 "len <= HI - cand" 形式比较，避免加法回绕。 */
static uint64_t find_free_range(struct vma_space *sp, uint64_t len, uint64_t hint) {
    if (len > MMAP_AREA_HI - MMAP_AREA_LO) return 0;
    uint64_t start = hint ? (hint & PAGE_MASK) : sp->next_hint;
    if (start < MMAP_AREA_LO) start = MMAP_AREA_LO;
    /* 【修复】起点越过窗口上界时必须回绕到窗口底部。
       原实现把 next_hint 单调推高（只在 mmap 成功时上调、munmap 从不下调），
       一旦某次高位 MAP_FIXED 把 hint 顶到接近 MMAP_AREA_HI，之后所有
       非 FIXED 的 mmap 都从 `cand > HI - len` 起步 ⇒ 循环一次都不进，
       直接返回 0/ENOMEM —— 而且这个状态【永久不会自愈】。
       这里做两件事：① 起点越界就回绕；② 扫到顶后回扫 [LO, start)，
       保证只要窗口内存在足够大的空洞就一定能找到。 */
    if (start > MMAP_AREA_HI - len) start = MMAP_AREA_LO;

    uint64_t cand = start;
    bool wrapped = false;
    int guard = 0;
    while (guard++ < 8192) {
        if (cand > MMAP_AREA_HI - len) {
            if (wrapped) return 0;               /* 两轮都扫完：确实没有空间 */
            wrapped = true;
            cand = MMAP_AREA_LO;
            continue;
        }
        if (wrapped && cand >= start) return 0;  /* 回扫已追平起点：避免重复扫描 */
        bool clash = false;
        uint64_t push = 0;
        for (int i = 0; i < VMA_PER_TASK; i++) {
            if (!sp->vmas[i].used) continue;
            /* cand <= HI - len 已在循环头保证，故 cand + len 不会回绕 */
            if (cand < sp->vmas[i].end && cand + len > sp->vmas[i].start) {
                clash = true;
                push = sp->vmas[i].end;          /* 撞上就挪到它后面 */
                break;
            }
        }
        if (!clash) return cand;
        cand = (push + PAGE_SZ - 1) & PAGE_MASK;
    }
    return 0;                                    /* 无可用区间 */
}

/* ============================================================================
 * MAP_FIXED 的"先预备、后拆旧"支持
 * ----------------------------------------------------------------------------
 * MAP_FIXED 的失败路径必须让旧映射与旧页保持原样，所以新映射需要的物理页必须
 * 在拆旧映射【之前】全部拿到。暂存这些页不需要额外数组：每张新页的首 8 字节
 * 存下一张页的地址（页本来就要整页清零，链指针只在这几步内有效；映射时先取
 * next、映射后随即 memset 清零，不会留下可见痕迹）。
 * ==========================================================================*/
static void page_chain_free(uintptr_t head) {
    while (head) {
        uintptr_t next = *(uintptr_t *)head;
        mm_free_page_back((void *)head);
        head = next;
    }
}

/* 由 页表管理.c 提供：确保 [start,end) 覆盖到的每个 4K 叶项都有 PT 可写
 * （缺表则建表、遇 2MB 大页则拆分；拆分本身不改变"哪些内存可访问"）。
 * 返回 0=就绪；-1=页表页分配失败；-3=目标是共享内核表（拒绝写）。 */
extern int pt_prepare_4k_range(uint64_t start, uint64_t end);

/* 段表剩余槽数（MAP_FIXED 在拆旧映射前用它预检容量，避免半途发现无槽可用） */
static int vma_free_slots(struct vma_space *sp) {
    int n = 0;
    for (int i = 0; i < VMA_PER_TASK; i++)
        if (!sp->vmas[i].used) n++;
    return n;
}

/* ============================================================================
 * 映射/解除映射：这里是"真 mmap"与旧 bump 分配器的分界
 * ----------------------------------------------------------------------------
 * 旧实现只在一段预置窗口里顺序推进指针，物理页早已恒等映射好（mem_map 覆盖
 *   全部可用内存），所以它"能返回地址"却不做任何映射动作。
 * 新实现为【每一页】分配物理页并显式建立 4K 映射：这样
 *   · munmap 可以真正 unmap 并归还物理页；
 *   · mprotect 的权限真正落到页表位（P0-10：W/U/NX，见 vma_mprotect）；
 *   · 地址不再受"一段堆窗口"限制，而是可在 MMAP_AREA 内任意放置。
 * 代价：每个新映射要消耗页表页（map_page_4k 从静态池取）与物理页。
 *   池耗尽时如实返回 ENOMEM。
 * ==========================================================================*/
static int vma_map_pages(uint64_t start, uint64_t end, int prot) {
    for (uint64_t va = start; va < end; va += PAGE_SZ) {
        void *pg = page_alloc_contig(PAGE_SZ);
        if (!pg) {
            /* 【修复】失败回滚：解除本次已经建立的映射。
               原实现直接 return -ENOOM，把已建的页留在页表里 ⇒ 孤儿 PTE：
                 · 同一 VA 之后可被再次映射 ⇒ 旧页泄漏 + 新旧两页同指一个 VA
                   ⇒ 写其中一个，另一个也跟着变（典型的"内存里东西乱掉"）
                 · VMA 表里也没有该区间的记录 ⇒ munmap 无从下手
               故失败时必须把本次建立的映射全部撤掉（vma_unmap_pages 会按
               PTE_APP_FRAME 把已映射的页归还 buddy，见其函数说明）。 */
            vma_unmap_pages(start, va);
            return -ENOMEM;
        }
        /* ====================================================================
         * 【必须换算成物理地址 —— 修复】
         * page_alloc_contig() 返回的是【内核虚拟地址】（高半区）。
         * 而 map_page_4k 的第二个参数要填进 PTE，必须是物理地址。
         *
         * 原来这里直接 `(uint64_t)(uintptr_t)phys` 传进去。之前因为大页
         * 拆分未实现（map_page_4k 恒返 -2）而被挡住；一旦大页拆分上线，
         * 就会把一个保留位地址（0xffffffff8xxxxxxx）写进 PTE ⇒ 紧接着的
         * memset(va) 触发保留位 #PF；若 CPU 忽略高位则改写任意物理内存。
         * 这正是驱动侧那 17 处同类错误的翻版（网卡/AHCI/NVMe/xHCI）。
         *
         * 这就是"修大页拆分"与"修物理地址语义"必须一起做的原因：
         * 只做前者会把"mmap 恒失败"变成"mmap 触发 #PF"。
         * ================================================================== */
        extern uint64_t aura_virt_to_phys(const void *v);
        uint64_t pa = aura_virt_to_phys(pg);
        if (!pa) {                     /* 换算失败（如地址不在高半区）：如实失败 */
            mm_free_page_back(pg);
            vma_unmap_pages(start, va);
            return -ENOMEM;
        }
        /* prot 落到叶项：mmap(PROT_READ) 必须是真只读；
           PROT_NONE/无 EXEC 时置 NX（EFER.NXE 已在 cpu_init_late 打开）。 */
        int r = map_page_4k_owned_prot(va, pa, prot);
        if (r != 0) {
            /* 映射失败：这一页的物理页要还回去（否则每次失败泄漏一页），
               并且本次已建立的映射要撤掉（见上方回滚说明）。 */
            mm_free_page_back(pg);
            vma_unmap_pages(start, va);
            return -ENOMEM;
        }
        /* 新映射出来的页必须清零：Linux 保证匿名映射是零页。
           不清零会把上一进程残留数据暴露给本进程 —— 既是隐私问题，
           也会让"未初始化即为 0"的程序假设失效。
           ★ 清零必须走【内核高半区别名 pg】，不能走 va：PROT_READ /
           PROT_NONE 的叶项已无 W 位，而 CR0.WP=1，ring0 写 va 会直接 #PF。 */
        memset(pg, 0, PAGE_SZ);
    }
    return 0;
}

/* 解除映射并【按归属归还】物理页。
 * ----------------------------------------------------------------------------
 * 【修复：munmap 不还页 = 真实泄漏】
 * 原实现只调 unmap_page_4k，注释说"本内核没有按地址释放接口"——那是过时的：
 * mm_free_pages_addr(addr, order) 早已存在（内存管理模块.c）。泄漏的后果不是理论风险：
 * 每次 mmap/munmap 循环都净消耗页帧，反复运行的应用最终把 buddy 吃空。
 *
 * 为什么不能按 VA 推算物理地址：vma_map_pages() 里每一页都是
 * page_alloc_contig() 单独分配的，物理地址与 VA 无固定关系（VA 只是选定的
 * 映射窗口）。必须从【PTE 本身】取物理地址。
 *
 * 为什么只归还带 PTE_APP_FRAME 的页：
 *   该位是本内核"这一页由我从 buddy 新分配"的唯一归属标记（与
 *   pt_alloc_app_frame 同一套规则）。以下页【绝不能还】：
 *     · 内核恒等映射旧页（启动页表建好的，VA=PA，不属于任何人）；
 *     · 内核共享页表/共享页（PTE_SHARED）；
 *     · 页表页（由 pt_alloc_page 从 buddy 取，但没有 PTE_APP_FRAME 叶项标记）。
 *   这些一律只解映射、不归还。unmap_page_4k_query() 返回 0/负值即属此类。
 *
 * 双释放风险：先清 PTE 再归还，同一 VA 再次 munmap 只会看到"未映射"(-1)，
 * 不会二次归还。 */
/* 物理页帧 → 伙伴系统回收地址：全文件唯一换算点。
   本内核有两条"归还"路径（page_alloc_contig 返回的高半区别名 vs 页表里的物理地址），
   混着写迟早出错。凡是从 PTE 拿到的物理地址，都必须经过这里。
   额外防御：物理地址为 0 或超出 physmap 覆盖范围（AURA_PHYSMAP_LIMIT），
   说明页表项异常，直接跳过（宁可不还，也不能把一个错误地址交给 buddy
   破坏空闲链）。 */
static void mm_free_frame_phys(uint64_t phys) {
    /* 只取页帧地址位：调用方来自 unmap_page_4k_query()，
       历史上它只清低 12 位，NX(bit63) 等标志会一起传进来 —— 那样
       aura_phys_to_virt 溢出、伙伴系统拒收，页就永久泄漏。此处再掩一次，
       与页表侧的 PTE_ADDR_MASK 对齐（双保险，不依赖单一实现）。 */
    phys &= 0x000FFFFFFFFFF000ULL;
    /* 上限从 2GB 提到 physmap 覆盖的 4GB：页池上限 4GB 后，
       2GB 以上的私有页帧是合法的，旧判据会静默漏还 → 内存缓慢泄漏。 */
    if (!phys || phys >= AURA_PHYSMAP_LIMIT) return;
    内存区域_归还页_总线((void *)aura_phys_to_virt(phys), 0);
}

static void vma_unmap_pages(uint64_t start, uint64_t end) {
    for (uint64_t va = start; va < end; va += PAGE_SZ) {
        uint64_t phys = 0;
        int r = unmap_page_4k_query(va, &phys);
        if (r == 1 && phys) mm_free_frame_phys(phys);
        /* r == 0：已解除，但页不属于本内核（恒等页/共享页）——按设计保留；
           r < 0 ：未解除（未映射/大页/共享表）——同样不动，且无页可还。 */
    }
}

/* ============================================================================
 * 【VMA 表并发保护】* mmap/munmap/mprotect 都是"读全表 → 决策 → 改表 → 改页表"的复合操作，没有任何
 * 串行化时，两个核可以同时看到"分裂到一半"的表：一方刚把 v->end 砍短、另一方
 * 已经按旧 end 去解映射；或双方抢到同一个空闲槽写不同的 vma —— 结果是同一段
 * 虚拟地址被两条记录描述，页表与记录永久不一致（后续 munmap 还错页）。
 * 这里用一把表锁把四个公开入口整体串行化。锁序固定为 vma → mm（页分配器），
 * 页分配器从不回调 VMA，故无反向路径；锁内不涉及磁盘 I/O。
 * ==========================================================================*/
static aura_spinlock_t g_vma_lock;

/* 长跳（异常隔离/强杀）收口：宁可能留下一条半成品 VMA 记录，也不能让整台机器
   此后 mmap 即死锁。正常路径必须走 wrapper 的 unlock。 */
void vma_lock_abort(void) {
    __atomic_store_n(&g_vma_lock.locked, 0, __ATOMIC_RELEASE);
    /* 【修复】只清占用位不够：aura_spin_lock_irqsave 是
       pushfq+cli，解锁靠 popfq 恢复 IF。长跳绕过解锁路径后锁清了、IF 仍是 0，
       返回 ring0 应用不经过 iretq ⇒ 定时器与键盘中断停走（整机卡死）。
       本函数只在"抛弃当前执行流"时调用，此处恢复中断即可。 */
    __asm__ __volatile__ ("sti" ::: "memory");
}

/* ============================================================================
 * 对外：mmap
 * ==========================================================================*/
static long vma_mmap_locked(uint64_t addr, uint64_t length, int prot, int flags, int fd, uint64_t off) {
    /* 【长度溢出】length + PAGE_SZ - 1 可能回绕成极小值，随后 & PAGE_MASK
       得到 0，于是"返回成功但一页未映射"。先拒绝会造成回绕的长度。 */
    if (length == 0) return -EINVAL;
    if (length > (uint64_t)-1 - (PAGE_SZ - 1)) return -EINVAL;
    uint64_t len = (length + PAGE_SZ - 1) & PAGE_MASK;
    if (len == 0) return -EINVAL;
    /* 文件映射尚未实现：以前 fd 被丢弃、直接给零页并返回
       成功 —— 调用方（动态链接器/应用）会以为文件内容已映射，读到全零后
       行为不可预测。这里如实拒绝（EINVAL = 本内核不支持该映射类型），
       等文件映射真正实现后再放开。 */
    if (fd >= 0) return -EINVAL;
    /* MAP_SHARED 目前没有任何共享语义：没有页帧引用计数，也不存在
       "两个虚拟地址指向同一物理页"的机制。若静默按私有匿名映射处理，
       调用方写 A、读 B 永远读不到 —— 这是最糟糕的一类错误（不报错、结果错）。
       在实现真正的共享（refcount + 同一页帧）之前，如实拒绝。 */
    if (flags & MAP_SHARED) return -EINVAL;
    /* 【prot 校验】与 vma_mprotect 同一 ABI：未知权限位一律拒绝。
       原实现只在 mprotect 里校验，mmap 收到垃圾位（如 Linux 的 PROT_SEM/0x8）
       就照原样经 pt_leaf_prot_flags 折进叶项 —— 同一套权限语义两个入口两种
       态度，调用方无法预期。 */
    if (prot & ~(PROT_READ | PROT_WRITE | PROT_EXEC)) return -EINVAL;

    struct vma_space *sp = space_of(current_root(), true);
    if (!sp) return -ENOMEM;

    /* 【MAP_FIXED_NOREPLACE】Linux 的 0x100000 语义是
       "必须落在 addr，被占用就返回 EEXIST"（glibc/musl 的 arena 预留、
       Rust 的栈/arena 试探都用它）。原实现只认 MAP_FIXED，于是 NOREPLACE
       落进 find_free_range 被当成 hint：可能返回【另一个地址】并报成功 ——
       "成功但地址不是你要求的"，调用方后续按 addr 读写就踩到别人的映射。
       两个标志同时置按 Linux 语义是 EINVAL。 */
    bool fixed     = (flags & MAP_FIXED) != 0;
    bool noreplace = (flags & MAP_FIXED_NOREPLACE) != 0;
    if (fixed && noreplace) return -EINVAL;
    bool place_exact = fixed || noreplace;

    uint64_t start;
    if (place_exact) {
        /* ====================================================================
         * 【先校验/预备，再拆旧映射】* 原实现顺序是：vma_unmap_pages(addr, addr+len) → 把重叠 VMA 整条
         * used=false → 才做上限校验 → 再分配/映射。三条失败路径都会留下
         * "旧映射已经被拆掉、新映射又没建成"的破坏状态；而"重叠 VMA 整条
         * 作废"还会把区间【之外】仍在使用的页变成孤儿（页不再有任何 VMA
         * 记录，munmap 再也回收不到）。
         *
         * 新顺序：所有会失败的事情全部前置（地址合法性、窗口上限、段表容量、
         * 物理页预分配、页表路径预备），全部成功后才动旧映射；旧 VMA 按
         * 【整段覆盖 / 砍头 / 砍尾 / 中间分裂】正确切分，绝不整条作废。
         * ================================================================== */
        if (!addr || (addr & (PAGE_SZ - 1))) return -EINVAL;
        if (addr < MMAP_AREA_LO) return -EINVAL;                 /* 窗口外：明确拒绝 */
        /* 【修复】只判下界不够：addr 在窗口上界之上时
           MMAP_AREA_HI - addr 无符号下溢成近 2^64，任何 len 都能通过，
           随后按用户长度整批预分配页帧并在窗口外建映射（可改写内核页表）。
           减法前必须先确认 addr 在 [LO, HI) 内。 */
        if (addr >= MMAP_AREA_HI) return -EINVAL;
        if (len > MMAP_AREA_HI - addr) return -ENOMEM;           /* 同时防 addr+len 回绕 */
        start = addr;

        /* NOREPLACE：占用即 EEXIST。此时页未分配、页表未改、VMA 未动，
           失败路径不留下任何痕迹（这也是它与 MAP_FIXED 的唯一区别）。 */
        if (noreplace) {
            for (int i = 0; i < VMA_PER_TASK; i++) {
                struct vma *v = &sp->vmas[i];
                if (!v->used) continue;
                if (start >= v->end || start + len <= v->start) continue;
                return -EEXIST;
            }
        }

        /* 段表容量预检：新段占 1 槽；部分重叠（只可能发生在"中间"）需分裂成 2 段 */
        int need = 1;
        for (int i = 0; i < VMA_PER_TASK; i++) {
            struct vma *v = &sp->vmas[i];
            if (!v->used) continue;
            if (start >= v->end || start + len <= v->start) continue;
            if (start > v->start && start + len < v->end) need++;
        }
        if (vma_free_slots(sp) < need) return -ENOMEM;
    } else {
        start = find_free_range(sp, len, addr);
        if (!start) return -ENOMEM;
    }

    int r;
    if (place_exact) {
        extern uint64_t aura_virt_to_phys(const void *v);
        /* ① 物理页全部预分配（链式暂存；任何一页失败都原地返回，旧映射不动） */
        uintptr_t chain = 0;
        uint64_t npages = len / PAGE_SZ;
        for (uint64_t i = 0; i < npages; i++) {
            void *pg = page_alloc_contig(PAGE_SZ);
            if (!pg) { page_chain_free(chain); return -ENOMEM; }
            if (!aura_virt_to_phys(pg)) {
                mm_free_page_back(pg);
                page_chain_free(chain);
                return -ENOMEM;
            }
            *(uintptr_t *)pg = chain;
            chain = (uintptr_t)pg;
        }
        /* ② 页表路径预备（可能建表/拆 2MB 大页；语义中性，不改变可访问范围） */
        r = pt_prepare_4k_range(start, start + len);
        if (r != 0) {
            page_chain_free(chain);
            return (r == -3) ? -EFAULT : -ENOMEM;
        }
        /* ③ 到这里以后不再有"可能失败"的步骤 —— 才开始拆旧映射 */
        vma_unmap_pages(start, start + len);
        for (int i = 0; i < VMA_PER_TASK; i++) {
            struct vma *v = &sp->vmas[i];
            if (!v->used) continue;
            if (start >= v->end || start + len <= v->start) continue;
            if (start <= v->start && start + len >= v->end) {
                v->used = false;                              /* 整段被覆盖 */
            } else if (start <= v->start) {
                v->start = start + len;                       /* 砍掉头部 */
            } else if (start + len >= v->end) {
                v->end = start;                               /* 砍掉尾部 */
            } else {
                /* 中间挖洞：拆成 [v->start,start) 与 [start+len,v->end) 两段。
                   槽位已在上面预检，故这里必然成功（失败也只会丢后半，不再是
                   "整条作废"）。 */
                struct vma *n = vma_alloc(sp);
                if (n) {
                    *n = *v;
                    n->start = start + len;
                    n->phys_base = 0;
                    v->end = start;
                } else {
                    v->end = start;                           /* 理论不可达 */
                }
            }
        }
        /* ④ 把预分配页按顺序映射到新区间。prepare 已保证页表路径存在，
           叶项写入本身不会失败；若仍失败，只能撤新映射并归还剩余页。 */
        uintptr_t cur = chain;
        uint64_t va = start;
        while (cur) {
            uintptr_t next = *(uintptr_t *)cur;
            uint64_t pa = aura_virt_to_phys((const void *)cur);
            if (map_page_4k_owned_prot(va, pa, prot) != 0) {
                /* 旧映射已被拆掉（且无法还原）—— 如实失败并清理本次新映射，
                   不留下"半新半旧"的页表。 */
                vma_unmap_pages(start, va);
                page_chain_free(cur);
                return -ENOMEM;
            }
            /* 清零走内核别名 cur（不是 va）：只读/PROT_NONE 叶项下写 va 会 #PF。
               next 已提前取出，清零不会破坏链。 */
            memset((void *)cur, 0, PAGE_SZ);                  /* 匿名映射必须为零页 */
            va += PAGE_SZ;
            cur = next;
        }
        struct vma *v = vma_alloc(sp);
        if (!v) {                                             /* 预检已保证不会发生 */
            vma_unmap_pages(start, start + len);
            return -ENOMEM;
        }
        v->used = true;
        v->start = start;
        v->end = start + len;
        v->prot = prot;
        v->flags = flags;
        v->fd = fd;
        v->offset = off;
        v->phys_base = 0;
        if (start + len > sp->next_hint) sp->next_hint = start + len;
        return (long)start;
    }

    /* 非 MAP_FIXED：新地址不与任何既有 VMA 重叠，失败回滚已在 vma_map_pages 内 */
    r = vma_map_pages(start, start + len, prot);
    if (r != 0) return r;

    struct vma *v = vma_alloc(sp);
    if (!v) {
        /* 段表满：把刚映射的页撤掉，如实失败（不留半成品） */
        vma_unmap_pages(start, start + len);
        return -ENOMEM;
    }
    v->used = true;
    v->start = start;
    v->end = start + len;
    v->prot = prot;
    v->flags = flags;
    v->fd = fd;
    v->offset = off;
    v->phys_base = 0;                 /* 见结构体注释：不再记录"物理=虚拟"的假关系 */
    if (start + len > sp->next_hint) sp->next_hint = start + len;
    return (long)start;
}

/* ============================================================================
 * 对外：munmap —— 【真语义】：可部分解除、可分裂区间
 * ==========================================================================*/
static long vma_munmap_locked(uint64_t addr, uint64_t length) {
    /* 【溢出】length 向上取整可能回绕；addr+len 也可能回绕。两者都会让
       end 变成"小于 addr"的值 ⇒ 下面所有区间比较全部不成立 ⇒ munmap 返回
       成功却一页未解除（静默空转）。先拒绝。 */
    if (length == 0) return -EINVAL;
    if (addr & (PAGE_SZ - 1)) return -EINVAL;
    if (length > (uint64_t)-1 - (PAGE_SZ - 1)) return -EINVAL;
    uint64_t len = (length + PAGE_SZ - 1) & PAGE_MASK;
    if (len == 0) return -EINVAL;
    if (addr > (uint64_t)-1 - len) return -EINVAL;
    uint64_t end = addr + len;
    if (addr >= MMAP_AREA_HI) return 0;   /* 窗口外没有本层映射：Linux 同样返回成功 */
    struct vma_space *sp = space_of(current_root(), false);
    if (!sp) return 0;                 /* 没有映射：Linux 也返回成功 */

    /* 【分裂槽位前置预检】在中间挖洞需要 1 个新槽（后半段）。
       原实现是"挖到一半发现没槽，就把后半段 VMA 直接丢掉" —— 那半段的物理页
       仍在页表里（PTE_APP_FRAME 也还在），却已经没有任何 VMA 记录：
         · munmap 再也回收不到这些页 ⇒ 永久泄漏；
         · 该 VA 被 find_free_range 重新分配时，新映射直接盖掉旧 PTE ⇒
           旧页永远丢失（且没有任何报错）。
       段表容量是可以在动页表【之前】算出来的，所以改成整单拒绝（-ENOMEM），
       与 mprotect 的做法一致：宁可这次 munmap 失败，也不留下无主的页。 */
    int need = 0;
    for (int i = 0; i < VMA_PER_TASK; i++) {
        struct vma *v = &sp->vmas[i];
        if (!v->used) continue;
        if (end <= v->start || addr >= v->end) continue;
        uint64_t s = addr > v->start ? addr : v->start;
        uint64_t e = end  < v->end   ? end  : v->end;
        if (s > v->start && e < v->end) need++;
    }
    if (vma_free_slots(sp) < need) return -ENOMEM;

    for (int i = 0; i < VMA_PER_TASK; i++) {
        struct vma *v = &sp->vmas[i];
        if (!v->used) continue;
        if (end <= v->start || addr >= v->end) continue;      /* 不相交 */

        /* 需要解除的页区间 = 交集 */
        uint64_t s = addr > v->start ? addr : v->start;
        uint64_t e = end  < v->end   ? end  : v->end;
        vma_unmap_pages(s, e);

        if (s == v->start && e == v->end) {
            v->used = false;                                  /* 整段解除 */
        } else if (s == v->start) {
            v->start = e;                                     /* 砍掉头部 */
        } else if (e == v->end) {
            v->end = s;                                       /* 砍掉尾部 */
        } else {
            /* 中间挖洞：Linux 会把区间一分为二。槽位已由上面的 M5 预检
               保证够用，这里的 vma_alloc 不会再失败。 */
            struct vma *n = vma_alloc(sp);
            if (n) {
                *n = *v;
                n->start = e;
                /* 不变量：phys_base 恒为 0（历史字段，无读者）。这里原本写 e，
                   munmap 后凭空出现"有物理基址"的假记录，违反结构体约定。 */
                n->phys_base = 0;
                v->end = s;
            } else {
                /* 理论不可达（M5 已预检）；真发生则只能丢后半，但页已解映射，
                   至少不会留下"记录与页表不一致"的假象。 */
                v->end = s;
            }
        }
    }

    /* 【配套】把 next_hint 收敛到"现存 VMA 的最大末端"。
       否则 hint 只增不减，配合一次高位 MAP_FIXED 就能把非 FIXED 的 mmap
       永久锁死（见 find_free_range 的说明）。只下调、不上调。 */
    uint64_t nh = MMAP_AREA_LO;
    for (int i = 0; i < VMA_PER_TASK; i++)
        if (sp->vmas[i].used && sp->vmas[i].end > nh) nh = sp->vmas[i].end;
    if (nh < sp->next_hint) sp->next_hint = nh;

    return 0;
}

/* ============================================================================
 * 对外：mprotect —— 【真语义】：改 VMA 记录 + 重设页表 U/W/NX
 * ----------------------------------------------------------------------------
 * 顺序：先做全部可能失败的检查（完整覆盖、分裂槽位）→ 再落页表
 * （pt_prepare_4k_range 拆大页/补表 + pt_set_prot_range 改叶项）→
 * 最后改 VMA 记录（边界段按 Linux 语义分裂）。
 * 页表失败时 VMA 表保持原样，不会出现"记录说只读、PTE 却还可写"。
 * ==========================================================================*/
static long vma_mprotect_locked(uint64_t addr, uint64_t length, int prot) {
    if (length == 0) return -EINVAL;
    if (addr & (PAGE_SZ - 1)) return -EINVAL;
    if (length > (uint64_t)-1 - (PAGE_SZ - 1)) return -EINVAL;   /* A2: 防取整回绕 */
    uint64_t len = (length + PAGE_SZ - 1) & PAGE_MASK;
    if (len == 0) return -EINVAL;
    if (addr > (uint64_t)-1 - len) return -EINVAL;               /* A2: 防 addr+len 回绕 */
    if (prot & ~(PROT_READ | PROT_WRITE | PROT_EXEC)) return -EINVAL;
    uint64_t end = addr + len;
    struct vma_space *sp = space_of(current_root(), false);
    if (!sp) return -ENOMEM;

    /* ① 完整覆盖校验：Linux 要求 [addr,end) 全部已映射，有空洞就整体拒绝。 */
    for (uint64_t cur = addr; cur < end; ) {
        struct vma *v = vma_find(sp, cur);
        if (!v) return -ENOMEM;
        cur = v->end;
    }

    /* ② 预检分裂槽位：边界落在段中间才需新槽。 */
    int need = 0;
    for (int i = 0; i < VMA_PER_TASK; i++) {
        struct vma *v = &sp->vmas[i];
        if (!v->used) continue;
        if (end <= v->start || addr >= v->end) continue;
        if (addr > v->start) need++;
        if (end   < v->end)  need++;
    }
    if (vma_free_slots(sp) < need) return -ENOMEM;

    /* ③ 先落页表（可能建表/拆 2MB 大页）。失败则 VMA 表未动。 */
    int r = pt_prepare_4k_range(addr, end);
    if (r != 0) return (r == -3) ? -EFAULT : -ENOMEM;
    r = pt_set_prot_range(addr, end, prot);
    /* 【半途失败回滚】pt_set_prot_range 是逐页改叶项的循环，
       中途遇到"叶项未映射/大页/共享表"就返回，此时前面的页已经改了权限，
       而 VMA 表还停在旧 prot ⇒ "记录说只读、PTE 却已可写"的不一致会一直留着，
       下一个把 VMA 当真的调用方（vma_user_range_ok、后续 mprotect 分裂）
       就在错误的假设上工作。这里按【当前的（旧）VMA prot】逐段重设一遍：
       两次遍历都是升序，重设恰好覆盖到同一个失败点为止，已改的页全部还原。 */
    if (r != 0) {
        for (uint64_t cur = addr; cur < end; ) {
            struct vma *ov = vma_find(sp, cur);
            if (!ov) break;                       /* ① 已保证不会发生 */
            uint64_t seg_end = ov->end < end ? ov->end : end;
            pt_set_prot_range(cur, seg_end, ov->prot);   /* 再失败也无更多可做 */
            cur = seg_end;
        }
        return (r == -3) ? -EFAULT : -ENOMEM;
    }

    /* ④ 改记录：边界段分裂后，仅把完全落在 [addr,end) 内的段设为新 prot。 */
    for (int i = 0; i < VMA_PER_TASK; i++) {
        struct vma *v = &sp->vmas[i];
        if (!v->used) continue;
        if (end <= v->start || addr >= v->end) continue;
        if (addr > v->start) {
            struct vma *n = vma_alloc(sp);
            if (!n) return -ENOMEM;          /* 预检保证不会发生 */
            *n = *v;
            n->start = addr;
            n->phys_base = 0;
            v->end = addr;
            v = n;                            /* 后半段继续处理 */
        }
        if (end < v->end) {
            struct vma *n2 = vma_alloc(sp);
            if (!n2) return -ENOMEM;
            *n2 = *v;
            n2->start = end;
            n2->phys_base = 0;
            v->end = end;
        }
        v->prot = prot;
    }
    return 0;
}

/* ============================================================================
 * 对外：辅助查询（供诊断/测试验证 VMA 表真的在工作）
 * ==========================================================================*/
int vma_dump(char *out, int cap) {
    struct vma_space *sp = space_of(current_root(), false);
    if (!out || cap < 32) return -1;
    int n = 0;
    if (!sp) {
        n = snprintf(out, (size_t)cap, "VMA: 本地址空间无映射\n");
        return n < cap ? n : cap - 1;      /* A2/D14: 返回值不超过实际可写长度 */
    }
    n = snprintf(out, (size_t)cap, "VMA(root=%lx) 段数:\n", (unsigned long)sp->root);
    if (n > cap - 1) n = cap - 1;          /* 被截断：钳到缓冲区末字符 */
    for (int i = 0; i < VMA_PER_TASK; i++) {
        struct vma *v = &sp->vmas[i];
        if (!v->used) continue;
        if (n >= cap - 1) break;           /* 已满：不再调用 snprintf（防越界） */
        int rem = cap - n;
        int w = snprintf(out + n, (size_t)rem,
                         "  [%lx,%lx) prot=%x flags=%x fd=%d off=%lx\n",
                         (unsigned long)v->start, (unsigned long)v->end,
                         (unsigned)v->prot, (unsigned)v->flags, v->fd,
                         (unsigned long)v->offset);
        if (w < 0) break;
        if (w >= rem) { n = cap - 1; break; }  /* 本行被截断：返回实际长度 */
        n += w;
    }
    return n;
}

/* ============================================================================
 * 地址空间释放入口（幂等）
 * ----------------------------------------------------------------------------
 * 应用退出/页表树销毁时调用，防止 VMA 槽被"已死的地址空间"永久占用
 * （32 槽耗尽后所有 mmap 都 ENOMEM，而 munmap 无从操作）。
 *
 * 语义：
 *  · root 是【当前 CR3】：说明页表还活着，逐个区间解除映射并按归属归还页；
 *  · root 是别的 CR3：调用方正在销毁那棵页表树（pt_free_app_space 已按
 *    PTE_APP_FRAME 回收叶页），这里只丢记录 —— 绝不能按当前 CR3 去解映射，
 *    否则会改坏当前地址空间。
 * 重复调用、未知 root、root=0 都是无操作。
 * ==========================================================================*/
static void vma_release_space_locked(uint64_t root) {
    root &= ~0xFFFULL;
    if (!root) return;
    struct vma_space *sp = space_of(root, false);
    if (!sp) return;
    if (root == current_root()) {
        for (int i = 0; i < VMA_PER_TASK; i++) {
            struct vma *v = &sp->vmas[i];
            if (v->used) vma_unmap_pages(v->start, v->end);
        }
    }
    memset(sp, 0, sizeof(*sp));
}

/* ============================================================================
 * 加锁外壳：把四个公开入口串行化（实现见上方 *_locked）
 * ==========================================================================*/
long vma_mmap(uint64_t addr, uint64_t length, int prot, int flags, int fd, uint64_t off) {
    unsigned long f = aura_spin_lock_irqsave(&g_vma_lock);
    long r = vma_mmap_locked(addr, length, prot, flags, fd, off);
    aura_spin_unlock_irqrestore(&g_vma_lock, f);
    return r;
}

long vma_munmap(uint64_t addr, uint64_t length) {
    unsigned long f = aura_spin_lock_irqsave(&g_vma_lock);
    long r = vma_munmap_locked(addr, length);
    aura_spin_unlock_irqrestore(&g_vma_lock, f);
    return r;
}

long vma_mprotect(uint64_t addr, uint64_t length, int prot) {
    unsigned long f = aura_spin_lock_irqsave(&g_vma_lock);
    long r = vma_mprotect_locked(addr, length, prot);
    aura_spin_unlock_irqrestore(&g_vma_lock, f);
    return r;
}

void vma_release_space(uint64_t root) {
    unsigned long f = aura_spin_lock_irqsave(&g_vma_lock);
    vma_release_space_locked(root);
    aura_spin_unlock_irqrestore(&g_vma_lock, f);
}
