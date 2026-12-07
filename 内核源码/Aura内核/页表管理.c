// ============================================================================
/* 注释规则：二字词语，四字成语，五字短语，极简明了，只述所为，不作解释。 */
// 页表管理.c — 虚拟内存 / 页表子系统
// ----------------------------------------------------------------------------
// 【归属纠正】本文件的内容原在 驱动文件(x86-64)/VGA初始化.c 里，
//   与“VGA 初始化”无关（VGA 那边只剩 vbe_set_resolution 十几行）。
//   页表是内存管理的一半（虚拟内存层），必须和 内存管理模块.c（物理页/buddy）、
//   内存区域.c（VMA）、地址空间.c（用户动态窗）放在一起。
//
// 对外符号（名字未变，调用方无需改动）：
//   map_page_2m / map_page_4k / map_page_4k_owned / unmap_page_4k
//   unmap_page_4k_query / pt_prepare_4k_range
//   pt_create_app_space / pt_free_app_space / pt_switch
//   pt_kernel_root / pt_kernel_pml4_phys / pt_record_kernel_root
//   pt_app_arena_lo / pt_app_arena_hi / pt_kernel_end_phys
//   g_app_dynmap / probe_user_page / map_kernel_high_half / test_high_half
// ============================================================================

#include <stdint.h>

/* 模块总线注册（定义在文件末尾） */
int 页表模块注册总线(void);
#include <stddef.h>
#include <string.h>
#include <stdbool.h>

#include "Aura内核唯一总契约头.h"
// ============================================================================
// 页表操作宏 (用于映射帧缓冲到内核虚拟地址空间)
// ============================================================================

#define PAGE_SIZE_4K   4096
#define PTE_PRESENT    (1ULL << 0)
#define PTE_WRITABLE   (1ULL << 1)
/* U/S 位：置 1 表示该页在 CPL3 下可访问。原实现从无此位。
   【关键规则】x86-64 的访问许可是【页表路径上每一级的交集】——
   PML4 / PDPT / PDT / PT 任何一级 U=0，CPL3 访问即被拒（#PF），
   哪怕叶项 U=1。首次实现只置了叶项，实测仍 #PF（CR2==entry），
   靠逐级打印页表项才定位到 PML4/PDPT 两级没置位。 */
#define PTE_USER       (1ULL << 2)
#define PTE_HUGE       (1ULL << 7)
/* 软件位：该项指向内核共享表。写该支之前必须先克隆成私有表。 */
#define PTE_SHARED     (1ULL << 9)
/* 软件位(bit 10, x86-64 PTE 的 OS 可用位)：该 4KB 叶项指向【本应用私有、 由 pt_alloc_page() 新分配】的物理页帧，而不是恒等映射(VA=PA)里的旧页。
   退出时 pt_free_tree 只归还带此标记的页 —— 绝不误释放内核页或共享页。 */
#define PTE_APP_FRAME  (1ULL << 10)
/* 缓存/全局/NX 属性。NX 是 bit63，只在 EFER.NXE=1 时有效；否则该位为保留位
   （置 1 即 #PF），所以写 NX 前必须过 pt_nx_enabled()。
   注意 PAT 的位置随页大小变化：4KB 叶在 bit7，2MB/1GB 叶在 bit12。 */
#define PTE_PWT        (1ULL << 3)
#define PTE_PCD        (1ULL << 4)
#define PTE_PAT_4K     (1ULL << 7)
#define PTE_GLOBAL     (1ULL << 8)
#define PTE_PAT_HUGE   (1ULL << 12)
#define PTE_NX         (1ULL << 63)
/* 页表项里的物理地址掩码：bit 12..51。
   从 PTE 取物理地址一律用它，不能只清低 12 位（~0xFFFULL）：
   叶项同时携带 NX(bit63)/PAT/PWT/PCD/软件位(bit9,10)，只清低 12 位会把这些
   位当成物理地址高位 → aura_phys_to_virt 溢出成天文地址 → 伙伴系统
   pfn_to_page 越界拒收 → 映射页永不归还（实测：32 轮 mmap/munmap 泄漏 512 页）。 */
#define PTE_ADDR_MASK  0x000FFFFFFFFFF000ULL

/* EFER.NXE 是否已启用（CPU初始化.c 的 cpu_init_late 中按 CPUID 置位）。 */
static bool pt_nx_enabled(void) {
    uint32_t lo = 0, hi = 0;
    __asm__ __volatile__("rdmsr" : "=a"(lo), "=d"(hi) : "c"(0xC0000080U));
    (void)hi;
    return (lo & (1U << 11)) != 0;
}

/* 2MB 大页项 → 4KB 叶项标志（P0-9/P2-2）。
   拆分只改粒度、不改可访问语义：权限位原样保留，不额外授予 W/U；
   PS(原大页 bit7=1) 绝不能被带入 4KB 叶（会被 CPU 解释成 PAT=1）；
   2MB 项的 PAT 在 bit12，按语义搬到 4KB 叶的 bit7；
   SHARED/APP_FRAME 是页表/归属软件位，大页项上的值不适用于叶页。 */
static uint64_t pt_split_4k_flags(uint64_t e2m) {
    uint64_t f = e2m & (PTE_PRESENT | PTE_WRITABLE | PTE_USER |
                        PTE_PWT | PTE_PCD | PTE_GLOBAL | PTE_NX);
    if (e2m & PTE_PAT_HUGE) f |= PTE_PAT_4K;
    return f;
}

/* 拆分后父项（指向新 PT 页）的权限：继承原大页的 W/U，PRESENT 必置。
   父项 W/U 只是"通路"位，叶项仍各自保留原权限。 */
static uint64_t pt_split_parent_flags(uint64_t e2m) {
    return (e2m & (PTE_WRITABLE | PTE_USER)) | PTE_PRESENT;
}

/* 2MB 大页项 → 2MB 对齐的物理基址。
   必须是 ~0x1FFFFF（清低 21 位）。写成 ~0xFFF 只清低 12 位，
   会把 (e & 0x1FF000) 的偏移量混进基址，拆分后 512 个叶项整体错位。
   抽成唯一实现，避免同一语义多处重复（本项目老坑）。 */
static inline uint64_t pt_huge2m_base(uint64_t e) {
    return e & ~0x1FFFFFULL;
}

/* 按 prot 生成 4KB 叶项标志（物理基址与软件位由调用方补）。
   PROT_NONE 不清 PRESENT：清了就查不到归属页帧，munmap 会漏归还；
   改为清 U（ring3 不可访问）+ 清 W + NX。ring0 读仍可行是本内核
   "应用跑在 CPL0"的现实限制，注释如实说明，不假称完全隔离。 */
static uint64_t pt_leaf_prot_flags(int prot) {
    uint64_t f = PTE_PRESENT;
    if (prot & AURA_PROT_WRITE) f |= PTE_WRITABLE;
    if (prot != AURA_PROT_NONE) f |= PTE_USER;
    if (!(prot & AURA_PROT_EXEC) && pt_nx_enabled()) f |= PTE_NX;
    return f;
}

/* 【A 档 动态映射开关】
 * 0(默认) = 完全保持原有恒等映射 VA=PA，行为逐字节不变；
 * 1       = 由引导参数 dynmap=1 打开：应用 keep 区每页改为分配独立物理页帧，
 *           复制原页内容后映射 VA→PA，退出时归还页帧。
 * 默认关闭是刻意的安全阀：本改动触及启动关键路径，编译通过不等于运行正确，
 * 必须能在 VM 里单点回退。 */
int g_app_dynmap = 0;

/* 前向声明：map_page_2m 要用（定义在本文件后部，必须在此之前声明） */
static uint64_t *pt_kernel_view_root(void);
/* map_page_2m 现在也走 pt_page_ptr（物理→高半区虚拟换算），
   其定义在文件后部，必须在此前声明，否则先是隐式声明(int)、真定义出现即
   报 "conflicting types"（本项目老坑）。 */
static inline uint64_t *pt_page_ptr(uint64_t phys);

// 获取PML4表地址（返回【可解引用】的内核虚拟地址，不是物理地址）
/* 【修复】原实现直接把 CR3 的物理地址当指针 return。本内核链接在
   高半区，页表页的物理地址只有在"低半区 0-2GB 恒等映射仍然存在"时才侥幸可读。
   本文件其余部分（pt_page_ptr）都做了高半区换算，这里必须一致 —— 否则低半区
   恒等映射一旦被窄化/取消，所有页表操作立即 #PF。 */
static inline uint64_t *get_pml4(void) {
    uint64_t cr3;
    __asm__ __volatile__ ("movq %%cr3, %0" : "=r"(cr3));
    return (uint64_t *)aura_phys_to_virt(cr3 & ~0xFFFULL);
}

// 将物理地址映射到虚拟地址 (使用2MB大页)
/* 原为 static 仅供本文件映射帧缓冲。APIC(0xfee00000)/IOAPIC 等 MMIO
   在 QEMU/真机上页表默认未映射，中断初始化访问 SVR 必然 #PF。
   放开为全局，供 apic_init 等早期映射用。*/
/* 页表页改从静态 bss 池分配（不再用 _kernel_end 后的运行时内存）。
   原实现与内存探测.c 的页位图（同样放 kernel_end 后）重叠：
   - 位图 memset 会清掉页表 → 已映射的 MMIO 突然 #PF；
   - map_page_2m 写页表会污染位图 → 内存分配错乱。
   启动页表修复后 0-4GB 已全映射，本池仅用于 >4GB 等新增映射。 */
static uint64_t pt_pool[16384] __attribute__((aligned(4096)));  /* 32页=128KB：高位内存映射需较多页表页 */
static uint64_t pt_pool_off = 0;

/* ========================================================================
 * 页表页的供给源：伙伴系统优先，静态池只作启动期回退
 * ------------------------------------------------------------------------
 * 为什么必须改：原来这里是内核 .bss 里 128KB / 32 页的静态 bump 池 ——
 * 不回收、无锁、池耗尽时静默 return 0（于是"映射悄悄失败"）。
 * 而"每个进程一张独立页表"每张至少要 1 PML4 + 1 PDPT + N×PDT + N×PT，
 * 32 页只够 5~6 个任务 —— 这正是 per-task 页表一直没落地的【直接原因】。
 *
 * 改法：伙伴系统就绪后从 buddy 取 order-0 页（数量不限、可回收）；
 * 启动早期（buddy 未就绪）仍走静态池 —— 那时只有 APIC/MMIO 等少数映射。
 *
 * 换算纪律：mm_alloc_pages_order() 返回【高半区虚拟地址】，而页表项里
 * 必须填【物理地址】；且高半区线性映射只覆盖物理 0-2GB，超出范围的地址
 * 解引用即 #PF —— 所以先换算成物理并校验范围，再 memset。
 * ====================================================================== */
static uint64_t pt_alloc_page(void) {
    extern bool  mm_is_ready(void);
    extern void *mm_alloc_pages_order(unsigned int order);
    extern int   mm_free_pages_addr(void *addr, unsigned int order);

    if (mm_is_ready()) {
        void *v = mm_alloc_pages_order(0);          /* 高半区虚拟地址 */
        if (v) {
            uint64_t phys = aura_virt_to_phys(v);
            /* 必须落在某个线性映射窗口内（<2GB 老窗口 / 2-4GB physmap）。
               上限跟着 physmap 走：若仍钳在 2GB，页池扩到 4GB 后伙伴系统会把
               一半以上的页表页判成"越界"丢弃 → 页表页池迅速耗尽、应用加载失败。 */
            if (phys && phys < AURA_PHYSMAP_LIMIT) {
                memset(v, 0, PAGE_SIZE_4K);
                return phys;
            }
            /* 超出映射范围（理论上不会发生）：如实放弃。
               原实现丢掉已分配的页直接落回静态池 ——
               每发生一次就从伙伴系统净漏一页。与 pt_alloc_app_frame 对齐，
               先把刚拿到的页原样归还（不做高半区解引用）。 */
            printk("[页表] 页表页超出高半区映射范围 phys=%lx，放弃并归还\n", (unsigned long)phys);
            mm_free_pages_addr(v, 0);
        }
    }
    /* 回退：启动早期（伙伴系统未就绪）的静态池。
       池耗尽必须出声：原实现静默 return 0，调用方（map_page_2m /
       map_page_4k 等）也随之静默放弃映射 —— 表现为"某些 MMIO/帧缓冲莫名其妙
       不可访问"，没有任何线索。只用一次性告警，避免启动期刷屏。 */
    if (pt_pool_off >= sizeof(pt_pool)) {
        static int warned_pool_exhausted;
        if (!warned_pool_exhausted) {
            warned_pool_exhausted = 1;
            printk("[页表] 静态页表池已耗尽(%lu 字节)且伙伴系统未就绪 —— "
                   "后续映射将被放弃\n", (unsigned long)sizeof(pt_pool));
        }
        return 0;
    }
    uint64_t a = (uint64_t)pt_pool + pt_pool_off;          /* 高半区虚拟地址 */
    /* 转物理: 页表项必须填物理地址。【路径统一】偏移取自单一真值源
       AURA_HIGHHALF_OFFSET（本文件曾是第 5 份手写副本）。 */
    uint64_t phys = aura_virt_to_phys((const void *)a);
    pt_pool_off += PAGE_SIZE_4K;
    memset((void *)a, 0, PAGE_SIZE_4K);
    return phys;
}

/* ========================================================================
 * 内核主页表的物理地址（唯一权威副本）
 * ------------------------------------------------------------------------
 * 为什么不能每次用 pt_kernel_root() 现读：它返回的是【当前】CR3。
 * 一旦切到某个进程的私有页表，此刻读到的就是那张私有表 —— 想切回
 * "内核主页表"时会切回自己（空操作），内核就永远活在那张窄视图里。
 * 必须在【第一次切走之前】把真正的内核 CR3 记下来。
 *
 * 记下来的时机：fbcon_init()（内核启动早期，早于任何应用加载）。
 * 兜底：若为 0（还没记），说明从未切走过，此时当前 CR3 必是内核主页表。
 * ====================================================================== */
static uint64_t g_kernel_pml4_phys = 0;

uint64_t pt_kernel_root(void);   /* 前向声明（定义在本文件后部） */

void pt_record_kernel_root(void) {
    if (!g_kernel_pml4_phys) g_kernel_pml4_phys = pt_kernel_root();
}

uint64_t pt_kernel_pml4_phys(void) {
    return g_kernel_pml4_phys;
}

/* 可报告失败的 2MB 映射。返回 0=成功；-1=页表页耗尽；
   -2=与既有大页/4KB 表冲突（未覆盖，映射未建立）。
   原实现返回 void，"映射失败"与"映射成功"对调用方完全一样 ——
   highmem_init 于是把【没有映射】的物理区间照样登记进高位池，
   第一次访问就 #PF。 */
int map_page_2m_checked(uint64_t virt, uint64_t phys) {
    /* 内核级映射一律写【内核主页表】，不写"当前 CR3"：
       应用 CR3 下调用时，若该项在应用表里缺失，会新建 PDPT 写进应用私有表 ——
       内核永远看不到这个映射（下次内核访问即 #PF）。 */
    uint64_t *pml4 = pt_kernel_view_root();

    // PML4索引
    int pml4_idx = (virt >> 39) & 0x1FF;
    // PDPT索引
    int pdpt_idx = (virt >> 30) & 0x1FF;
    // PDT索引
    int pdt_idx  = (virt >> 21) & 0x1FF;

    /* 【修复】页表项里存的是【物理地址】，解引用前必须换成高半区
       虚拟地址（pt_page_ptr）。原实现把 pt_alloc_page() 返回的物理地址直接当
       指针用，只在"低半区 0-2GB 恒等映射仍在"时侥幸成立，与同文件其它路径
       （pt_map_4k_into / pt_clone_table / probe_user_page）的寻址规则冲突。 */
    // 获取或创建PDPT项
    uint64_t *pdpt;
    if (!(pml4[pml4_idx] & PTE_PRESENT)) {
        uint64_t pdpt_page = pt_alloc_page();
        if (!pdpt_page) {
            /* 池/伙伴系统耗尽：必须出声，否则"映射悄悄失败"无从定位 */
            printk("[页表] map_page_2m: PDPT 页分配失败 virt=%lx，映射未建立\n",
                   (unsigned long)virt);
            return -1;
        }
        pml4[pml4_idx] = pdpt_page | PTE_PRESENT | PTE_WRITABLE;
        pdpt = pt_page_ptr(pdpt_page);
    } else {
        pdpt = pt_page_ptr(pml4[pml4_idx]);
    }

    // 获取或创建PDT项
    uint64_t *pdt;
    if (!(pdpt[pdpt_idx] & PTE_PRESENT)) {
        uint64_t pdt_page = pt_alloc_page();
        if (!pdt_page) {
            printk("[页表] map_page_2m: PDT 页分配失败 virt=%lx，映射未建立\n",
                   (unsigned long)virt);
            return -1;
        }
        pdpt[pdpt_idx] = pdt_page | PTE_PRESENT | PTE_WRITABLE;
        pdt = pt_page_ptr(pdt_page);
    } else {
        /* 1GB 大页（PDPT 级 HUGE）：本函数不拆，如实拒绝而不是把表页当 PDT 用 */
        if (pdpt[pdpt_idx] & PTE_HUGE) {
            printk("[页表] map_page_2m 冲突：virt=%lx 位于 1GB 大页，未覆盖\n",
                   (unsigned long)virt);
            return -2;
        }
        pdt = pt_page_ptr(pdpt[pdpt_idx]);
    }

    // 设置PDT项 (2MB大页)
    /* ========================================================================
     * 【修复"无条件覆盖叶项"】
     * 原来这一行是无条件写入，于是：
     *   · 已有 4KB 页表（PTE_HUGE=0、PRESENT=1）会被静默替换成 2MB 大页，
     *     那张 PT 页永久泄漏，且该 2MB 内原有的 4KB 映射全部丢失；
     *   · 已有的 U 位（用户态授权）被抹掉 ⇒ ring3 突然访问不了；
     *   · 这段若原本没映射（PRESENT=0）也要注意 pt_alloc_page 失败时的静默。
     * 现在：已存在映射就【保留原有权限位】并明确告知被替换，而不是悄悄改掉。
     * ====================================================================== */
    if (pdt[pdt_idx] & PTE_PRESENT) {
        if (pdt[pdt_idx] & PTE_HUGE) {
            /* 【修复】原实现对已存在的大页【无条件重写基址】，而上一条
               注释写的是"指向同一物理区时才只刷权限位"——注释与代码相反。
               后果：调用方给一个不同的物理区，这段 2MB 就会被静默改指向
               （启动页表 0-4GB 全是 2MB 大页 ⇒ 恒等映射被破坏，内核随后访问
               原物理内存会写进显存/MMIO）。大页不可随意重定向：同基址只补权限，
               不同基址如实报冲突并拒绝。 */
            uint64_t old_base = pt_huge2m_base(pdt[pdt_idx]);
            uint64_t new_base = pt_huge2m_base(phys);
            if (old_base != new_base) {
                printk("[页表] map_page_2m 冲突：virt=%lx 已是 2MB 大页(phys=%lx)，"
                       "拒绝改指向 phys=%lx\n",
                       (unsigned long)virt, (unsigned long)old_base,
                       (unsigned long)new_base);
                return -2;
            }
            /* 同一物理区：只补 PRESENT/WRITABLE，其余标志原样保留。
               原实现取 `keep = 低12位` 后整体重写，会把 NX(bit63)、PAT(bit12)
               静默清掉 —— 该 2MB 区域会变成可执行 / 缓存属性被改动。 */
            pdt[pdt_idx] |= PTE_PRESENT | PTE_WRITABLE;
            __asm__ __volatile__ ("invlpg (%0)" :: "r"(virt) : "memory");
            return 0;
        }
        /* 已有 4KB 页表：拒绝静默替换（那会丢映射并泄漏页表页）。
           打印诊断，让调用方知道这里发生了冲突。 */
        printk("[页表] map_page_2m 冲突：virt=%lx 已有 4KB 页表，未覆盖（避免丢映射/泄漏）\n",
               (unsigned long)virt);
        return -2;
    }
    pdt[pdt_idx] = pt_huge2m_base(phys) | PTE_PRESENT | PTE_WRITABLE | PTE_HUGE;

    // 刷新TLB
    __asm__ __volatile__ ("invlpg (%0)" :: "r"(virt) : "memory");
    return 0;
}

/* 兼容旧接口（返回值被丢弃的绝大多数调用点用这个）。
   需要知道成败的调用方请直接用 map_page_2m_checked()。 */
void map_page_2m(uint64_t virt, uint64_t phys) {
    (void)map_page_2m_checked(virt, phys);
}

/* ============================================================================
 * ring3 支持：给页表加 U/S 位（B 阶段）
 * ----------------------------------------------------------------------------
 * 【为什么需要】0-4GB 恒等映射由 启动引导.S 建立时只有 PRESENT|WRITABLE
 *   （`orl $0x03`），U/S=0 ⇒ 所有页在 CPL3 下不可访问 ⇒ 应用第一条取指就 #PF。
 *   这是"全 ring0"这一事实的物理层面原因。
 *
 * 【核心规则：U 位必须逐级都置】
 *   x86-64 的访问许可是页表路径上【每一级】权限位的交集。
 *   首次实现只改了 PDT（叶级）项，实测：
 *       PML4[0]=103023 (U=0)  PDPT[0]=104023 (U=0)  PDT[15]=...e7 (U=1)
 *       → 仍 #PF，CR2 == entry
 *   靠"逐级打印页表项"才定位到。故本 helper 显式置三级。
 *
 * 【本阶段的定位：先通机制，后收边界】
 *   现在把【内核页也标 U=1】——这意味着应用在 CPL3 下仍可读写内核内存，
 *   **并未建立安全边界**。之所以先这样做：应用经 `-mcmodel=large` 绝对寻址
 *   【直接 call 内核导出函数】（如 kapi_svc_register），那些目标在高半区，
 *   若 U=0 则 ring3 取指即 #PF。
 *   真正的隔离需要"应用只走 syscall + 内核页 U=0"（B2 阶段）。
 * ==========================================================================*/

/* 内部：给某个 PML4 项下的指定 PDPT 区间逐级置 U 位。
 * 抽成 helper 是为了让低半区与高半区共用同一逻辑（避免"同一逻辑两份实现"）。 */
static int grant_user_walk(int pml4i, int pdpt_from, int pdpt_to) {
    uint64_t *pml4 = get_pml4();
    if (!(pml4[pml4i] & PTE_PRESENT)) return 0;
    pml4[pml4i] |= PTE_USER;                       /* 第 1 级：PML4 */
    int n = 1;
    /* 【修复】页表项的物理地址必须经 pt_page_ptr() 换算成高半区虚拟地址。
       原实现 `(uint64_t *)(e & ~0xFFF)` 把物理地址直接当指针解引用——
       本内核链接在高半区，只有"低半区 0-2GB 恒等映射恰好存在"时才不炸；
       恒等映射一旦被窄化（pt_create_app_space / pt_narrow_range 会拆大页），
       这里立刻 #PF。 */
    uint64_t *pdpt = pt_page_ptr(pml4[pml4i]);
    for (int pi = pdpt_from; pi <= pdpt_to; pi++) {
        if (!(pdpt[pi] & PTE_PRESENT)) continue;
        pdpt[pi] |= PTE_USER;                      /* 第 2 级：PDPT */
        n++;
        /* 1GB 大页（PS=1）在此级已是叶：不能当表指针下钻。 */
        if (pdpt[pi] & PTE_HUGE) continue;
        uint64_t *pdt = pt_page_ptr(pdpt[pi]);
        for (int di = 0; di < 512; di++) {
            if (!(pdt[di] & PTE_PRESENT)) continue;
            /* 2MB 大页是叶项，只补 U 位，不再下钻（与上面同理）。 */
            pdt[di] |= PTE_USER;                   /* 第 3 级：PDT 叶项(2MB 大页) */
            n++;
        }
    }
    return n;
}

/* 低半区：PML4[0]，PDPT[0..3] 覆盖 0-4GB（应用代码/数据/栈都在其中） */
int grant_lowhalf_user(void) {
    int n = grant_user_walk(0, 0, 3);
    /* 改页表后必须刷 TLB —— 逐项 invlpg 太慢，重载 CR3 一次全刷 */
    __asm__ __volatile__ ("movq %%cr3, %%rax\n\tmovq %%rax, %%cr3" ::: "rax", "memory");
    return n;
}

/* 高半区：PML4[511]。布局见 启动引导.S:208-219
 *   PDPT[510] → 物理 0-1GB  → 0xffffffff80000000 起
 *   PDPT[511] → 物理 1-2GB  → 0xffffffffc0000000 起
 * 应用经绝对地址直接 call 的内核函数在高半区，故这一侧也必须置位。 */
int grant_highhalf_user(void) {
    int n = grant_user_walk(511, 510, 511);
    __asm__ __volatile__ ("movq %%cr3, %%rax\n\tmovq %%rax, %%cr3" ::: "rax", "memory");
    return n;
}

/* ============================================================================
 * 【地址空间隔离】per-task 页表
 * ----------------------------------------------------------------------------
 * 这是"地址空间隔离"的核心：给每个需要隔离的应用一棵【自己的页表】，
 * 其中
 *   · 内核低半区（设备 MMIO / 内核 .text/.bss / 物理内存）→ 全部 U=0
 *   · 高半区内核映射                                      → U=0
 *   · 仅【该应用自己的页】                                  → U=1
 * 于是应用在 ring3 下【根本访问不到内核】——比"U=0 会触发 #PF"更强：
 * 那些地址在它的页表里从用户角度看就是不可访问。
 *
 * 与之前"把内核页也 U=1"的兼容窗口相比，这才是真正的隔离。
 * 代价：应用不能再 `call` 内核函数（那需要内核页 U=1），必须走 syscall ——
 * 这正是 B 阶段要迁移的东西。
 *
 * 实现要点：
 *   · 复制内核 PML4 的低半区【第二层】项（PDPT[0..3]）与高半区项（PML4[511]）
 *     —— 前者共享会导致改一处影响全局，故必须复制一层；
 *   · 低半区复制到 PDPT 层后，再为应用所在的那个 1GB 区复制一份 PDT，
 *     只把应用那一个 2MB 页标 U=1；
 *   · 其余 PDPT/PDT 项共享内核的（它们 U=0，本来就不可访问）。
 * ==========================================================================*/
#define PT_NEW_PAGES 8      /* 新版页表最多用几页：PML4 + PDPT + 2×PDT + 余量 */

/* ========================================================================
 * 页表页的物理地址 → 可解引用的虚拟地址
 * ------------------------------------------------------------------------
 * 为什么必须有这一步：页表项里存的是【物理地址】，而"物理地址能否直接当指针
 *   用"取决于该页是怎么映射的。本内核的页表页全部来自 buddy（经 pt_alloc_page
 *   → mm_alloc_pages_order）或内核 .bss 静态池，两者的换算规则一致：
 *   【无条件加高半区偏移】—— 与 内存管理模块.c 的 page_phys_to_virt 完全一致。
 *
 * 直接 `(uint64_t *)phys` 是错的：那会去访问物理地址 0 附近的低内存，
 *   而不是那个页表页。这类"把物理地址当指针解引用"与 DMA 那 17 处错误同源。
 *
 * 定义位置说明：必须放在【所有使用它的函数】之前 —— 先用后定义会产生隐式声明
 *   （返回 int），随后真定义出现即报"类型冲突"（本项目老坑）。
 * ======================================================================*/
static inline uint64_t *pt_page_ptr(uint64_t phys) {
    /* 页表页可能被分配在物理 2GB 以上（页池上限 4GB），必须走双窗口换算 */
    return (uint64_t *)aura_phys_to_virt(phys & PTE_ADDR_MASK);
}

/* 页表页来源判定：静态池 pt_pool 属于内核 .bss，绝不能归还
   伙伴系统（否则 .bss 会被当空闲页发出去 —— 典型的堆/内核数据破坏）。
   池页的物理地址区间由 pt_pool 自身唯一确定（pt_alloc_page 的正分支），
   这里按地址区间判断，静态可证不会误放；pt_pool 内的页一律视为"不可回收"。 */
static bool pt_is_pool_frame(uint64_t phys) {
    /* 池的虚拟地址可能在高半区（当前链接布局）也可能在低半区（历史布局），
       两种都换算到物理基址；不依赖 aura_virt_to_phys 的"非高半区返回 0"。 */
    uint64_t pool_va = (uint64_t)(uintptr_t)pt_pool;
    uint64_t lo = (pool_va >= AURA_HIGHHALF_OFFSET)
                  ? (pool_va - AURA_HIGHHALF_OFFSET) : pool_va;
    uint64_t hi = lo + sizeof(pt_pool);
    return phys >= lo && phys < hi;
}

/* 归还一张由 pt_alloc_page() 取到的物理页帧。
   伙伴系统按【高半区虚拟地址】回收，物理地址要先加线性映射偏移。 */
static void pt_free_frame(uint64_t phys) {
    extern int mm_free_pages_addr(void *addr, unsigned int order);
    phys &= PTE_ADDR_MASK;
    if (!phys) return;
    if (pt_is_pool_frame(phys)) return;   /* 静态池页：.bss，不归还 */
    mm_free_pages_addr((void *)aura_phys_to_virt(phys), 0);
}

/* 应用数据页帧：只从伙伴系统取，且必须落在 physmap 覆盖的物理范围内
 * （AURA_PHYSMAP_LIMIT，当前 4GB；低于 2GB 走老线性窗口，2–4GB 走新 physmap）。
 * 不用 pt_alloc_page() 的【静态池回退】—— 那种页属于内核 .bss，若被
 * pt_free_frame() 归还给伙伴系统会把 .bss 当空闲页发掉，属堆破坏。
 * 返回物理地址；0 = 无可用页（调用方按失败处理）。 */
static uint64_t pt_alloc_app_frame(void) {
    extern bool  mm_is_ready(void);
    extern void *mm_alloc_pages_order(unsigned int order);
    extern int   mm_free_pages_addr(void *addr, unsigned int order);
    if (!mm_is_ready()) return 0;          /* 伙伴未就绪：宁可失败，也不落静态池 */
    void *v = mm_alloc_pages_order(0);
    if (!v) return 0;
    uint64_t phys = aura_virt_to_phys(v);
    if (!phys || phys >= AURA_PHYSMAP_LIMIT) {
        mm_free_pages_addr(v, 0);       /* 超范围：原样归还，不做高半区解引用 */
        return 0;
    }
    return phys;                       /* 内容随后由 memcpy 整页覆盖 */
}

/* 页表页的归属不再用固定登记表：私有页表页与共享内核表由 PTE_SHARED 位区分
   （共享表带 SHARED，本空间私有的一律不带）。退出回收时遍历整棵树即可，
   数量不设上限，也不会在"登记满"时静默漏回收。 */

/* 内核主页表的可解引用指针：优先启动期记录的真值，避免把父应用的表当内核表 */
static uint64_t *pt_kernel_view_root(void) {
    uint64_t k = pt_kernel_pml4_phys();
    if (k) return pt_page_ptr(k);
    return get_pml4();
}

/* 共享内核 PML4 全部 PRESENT 项（0..511）：清 USER，标 SHARED */
static void pt_share_kernel_all(uint64_t *pml4, uint64_t *kern_pml4) {
    for (int i = 0; i < 512; i++) {
        if (!(kern_pml4[i] & PTE_PRESENT)) { pml4[i] = 0; continue; }
        pml4[i] = (kern_pml4[i] & ~PTE_USER) | PTE_SHARED;
    }
}

/* ============================================================================
 * physmap：物理 0..4GB 线性映射到 AURA_PHYSMAP_OFF（PML4[510]）
 *
 * 页表页用静态数组（.bss，共 20KB），不向页分配器索取 —— 本函数必须在
 * 页分配器开始发页之前调用：否则"分配页表页"本身就需要 physmap（先有鸡先有蛋）。
 * 4 个 PDT × 512 项 × 2MB = 4GB；不设 PTE_USER，应用空间经
 * pt_share_kernel_all 继承该项但无权访问。
 *
 * 与既有 2GB 高半区窗口并存：老窗口继续服务 <2GB（内核映像、启动页、早分配），
 * 新窗口只服务 2GB 以上的物理页。两者虚拟区间不重叠，换算见 内存管理模块.c。
 * ==========================================================================*/
static uint64_t g_pm_pd[4][512] __attribute__((aligned(4096)));
static uint64_t g_pm_pdpt[512]  __attribute__((aligned(4096)));

void pt_physmap_init(void) {
    for (uint32_t g = 0; g < 4; g++) {
        uint64_t gb = (uint64_t)g << 30;                 /* 每个 PDT 覆盖 1GB */
        for (int i = 0; i < 512; i++) {
            uint64_t p = gb + ((uint64_t)i << 21);       /* 2MB 步进 */
            g_pm_pd[g][i] = p | PTE_PRESENT | PTE_WRITABLE | PTE_HUGE;
        }
        g_pm_pdpt[g] = aura_virt_to_phys(&g_pm_pd[g]) | PTE_PRESENT | PTE_WRITABLE;
    }
    uint64_t *kp = pt_kernel_view_root();
    kp[510] = aura_virt_to_phys(g_pm_pdpt) | PTE_PRESENT | PTE_WRITABLE;
    __asm__ __volatile__("mfence" ::: "memory");
    printk("[页表] physmap 建立: 物理 0-4GB -> 0x%llx (PML4[510])\n",
           (unsigned long long)AURA_PHYSMAP_OFF);
}

/* 克隆一张表页：子表指针标 SHARED、U 清零 */
static uint64_t pt_clone_table(uint64_t src_phys) {
    uint64_t np = pt_alloc_page();
    if (!np) return 0;
    uint64_t *src = pt_page_ptr(src_phys);
    uint64_t *dst = pt_page_ptr(np);
    for (int i = 0; i < 512; i++) {
        uint64_t e = src[i];
        if ((e & PTE_PRESENT) && !(e & PTE_HUGE)) e |= PTE_SHARED;
        dst[i] = e & ~PTE_USER;
    }
    return np;
}

/* 取应用窗口所在的私有 PDT（共享项先克隆）；失败时 ok=0 */
static uint64_t *pt_priv_pdt(uint64_t pml4_phys, uint64_t va, int *ok) {
    uint64_t *pml4 = pt_page_ptr(pml4_phys);
    int i0 = (int)((va >> 39) & 0x1FF);
    int i1 = (int)((va >> 30) & 0x1FF);
    *ok = 0;
    if (!(pml4[i0] & PTE_PRESENT)) return 0;
    if (pml4[i0] & PTE_SHARED) {
        uint64_t np = pt_clone_table(pml4[i0]);
        if (!np) return 0;
        pml4[i0] = np | PTE_PRESENT | PTE_WRITABLE;
    }
    uint64_t *pdpt = pt_page_ptr(pml4[i0]);
    if (!(pdpt[i1] & PTE_PRESENT) || (pdpt[i1] & PTE_HUGE)) return 0;
    if (pdpt[i1] & PTE_SHARED) {
        uint64_t np = pt_clone_table(pdpt[i1]);
        if (!np) return 0;
        pdpt[i1] = np | PTE_PRESENT | PTE_WRITABLE;
    }
    *ok = 1;
    return pt_page_ptr(pdpt[i1]);
}

/* ============================================================================
 * 应用地址空间边界：唯一计算处，不写死魔数
 * ----------------------------------------------------------------------------
 * 依据两个链接器符号推导：
 *   __mb2_stage       = 内核 .bss 终点 = 内核实占数据的终点（暂存区已排空）
 *   __mb2_stage_end   = _kernel_end（buddy 预留的内核区终点）
 * 下限 = __mb2_stage 向上取整到 2MB（大页粒度；对齐产生的空隙就是安全余量）
 * 上限 = __mb2_stage_end 向下取整到 2MB
 * 成立条件（启动期断言）：stage_end >= live、kernel_end >= stage_end、lo <= hi。
 * 任一条不成立 ⇒ 拒绝建立任何应用地址空间（不截断、不静默）。
 * ==========================================================================*/
#define APP_ARENA_ALIGN  0x200000ULL   /* 2MB：大页对齐粒度 */

struct app_arena_info { uint64_t live_end, lo, hi; int valid; };
static struct app_arena_info g_app_arena;
static int g_app_arena_checked;

extern char __mb2_stage[], __mb2_stage_end[], _kernel_end[];

static uint64_t pt_sym_phys(const void *sym) {
    uint64_t a = (uint64_t)(uintptr_t)sym;
    if (a >= AURA_HIGHHALF_OFFSET) a = aura_virt_to_phys((const void *)(uintptr_t)a);
    return a;
}

void pt_app_arena_check(void) {
    if (g_app_arena_checked) return;
    g_app_arena_checked = 1;
    uint64_t live = pt_sym_phys(__mb2_stage);
    uint64_t stage_end = pt_sym_phys(__mb2_stage_end);
    uint64_t kend = pt_sym_phys(_kernel_end);
    uint64_t lo = (live + APP_ARENA_ALIGN - 1) & ~(APP_ARENA_ALIGN - 1);
    uint64_t hi = stage_end & ~(APP_ARENA_ALIGN - 1);
    g_app_arena.live_end = live;
    g_app_arena.lo = lo;
    g_app_arena.hi = hi;
    g_app_arena.valid = (stage_end >= live) && (kend >= stage_end) && (lo >= live) && (hi > lo);
    if (!g_app_arena.valid) {
        printk("[地址空间] 致命: 边界推导失败 live_end=%lx stage_end=%lx kernel_end=%lx"
               " → 拒绝建应用地址空间\n",
               (unsigned long)live, (unsigned long)stage_end, (unsigned long)kend);
        return;
    }
    printk("[地址空间] 镜像区=[%lx,%lx) 内核实占终点=%lx (2MB对齐, 对齐空隙即余量)\n",
           (unsigned long)lo, (unsigned long)hi, (unsigned long)live);
}

uint64_t pt_app_arena_lo(void) { pt_app_arena_check(); return g_app_arena.lo; }
uint64_t pt_app_arena_hi(void) { pt_app_arena_check(); return g_app_arena.hi; }

/* 内核镜像物理终点：动态区（栈/堆）下界的唯一来源。
   不再让 地址空间.c 写死 96MB —— 内核一变长，写死值就会把应用窗压进内核 .bss。 */
uint64_t pt_kernel_end_phys(void) { return pt_sym_phys(_kernel_end); }

/* keep 区间属性位统一定义在 Aura内核唯一总契约头.h（PT_KEEP_USER / PT_KEEP_DYN / PT_KEEP_STACK）。
 * 【A 档 阶段一保留项】栈窗 dynmap=1 时【仍保持 VA=PA 恒等映射】。
   原因：应用直接 call 内核导出函数（本系统 ring0），内核 C 代码就跑在应用栈上；
   装载子应用时 elf_run_buffer 会把 CR3 切回内核主页表，退出前再切回应用表。
   恒等映射下这两个 CR3 的栈 VA 指向同一物理页；若把栈也解耦，切表前后
   同一 VA 落到两张不同物理页，内核的栈帧/局部变量会读到切表前的内容，
   返回路径可能拿到垃圾值。等内核换成独立内核栈后即可去掉此保留项。 */
/* PT_KEEP_STACK 定义在 Aura内核唯一总契约头.h（加载器与页表模块共用同一真值源） */

/* 判断 [va, va+span) 是否被某个"用户"窗完整覆盖 */
static int pt_win_cover(uint64_t va, uint64_t span,
                        const uint64_t *keep, const uint64_t *attr, int keep_cnt) {
    for (int i = 0; i < keep_cnt; i++) {
        if (!(attr[i] & PT_KEEP_USER)) continue;
        if (va >= keep[i * 2] && va + span <= keep[i * 2 + 1]) return 1;
    }
    return 0;
}

/* 4KB 叶的覆盖判定按【页相交】而不是"整页包含"：
   映射粒度是页，非页对齐的段首/段尾必然与相邻页共享同一个 4KB 页。
   要求整页落在窗口内会把这种合法映射判成违规（实测 tty 段首 = 1a34ff8,
   该页被映射后审计报 "U=1 不在任何用户窗" → 整个加载被拒）。 */
static int pt_win_cover_page(uint64_t va,
                             const uint64_t *keep, const uint64_t *attr, int keep_cnt) {
    for (int i = 0; i < keep_cnt; i++) {
        if (!(attr[i] & PT_KEEP_USER)) continue;
        if (va < keep[i * 2 + 1] && va + 0x1000ULL > keep[i * 2]) return 1;
    }
    return 0;
}

/* 审计一张应用页表：任何 U=1 的叶子都必须完整落在声明为用户的窗内。
   这是"内核区对 ring3 不可达"的自证手段 —— 建表后立刻跑，违反即拒绝启用。 */
static int pt_audit_app_space(uint64_t pml4_phys, const uint64_t *keep,
                              const uint64_t *attr, int keep_cnt) {
    uint64_t *pml4 = pt_page_ptr(pml4_phys);
    uint64_t n_user = 0;
    int bad = 0;
    for (int i0 = 0; i0 < 512; i0++) {
        uint64_t e0 = pml4[i0];
        if (!(e0 & PTE_PRESENT)) continue;
        uint64_t span0 = (e0 & PTE_HUGE) ? (1ULL << 39) : 0;
        if (span0) {
            uint64_t va = (uint64_t)i0 << 39;
            if (e0 & PTE_USER) {
                n_user++;
                if (!pt_win_cover(va, span0, keep, attr, keep_cnt)) {
                    printk("[审计] 违规: 1GB 叶 va=%lx U=1 不在任何用户窗\n", (unsigned long)va);
                    bad++;
                }
            }
            continue;
        }
        uint64_t *p1 = pt_page_ptr(e0);
        for (int i1 = 0; i1 < 512; i1++) {
            uint64_t e1 = p1[i1];
            if (!(e1 & PTE_PRESENT)) continue;
            uint64_t span1 = (e1 & PTE_HUGE) ? (1ULL << 30) : 0;
            if (span1) {
                uint64_t va = ((uint64_t)i0 << 39) | ((uint64_t)i1 << 30);
                if (e1 & PTE_USER) {
                    n_user++;
                    if (!pt_win_cover(va, span1, keep, attr, keep_cnt)) {
                        printk("[审计] 违规: 1GB 叶 va=%lx U=1 不在任何用户窗\n", (unsigned long)va);
                        bad++;
                    }
                }
                continue;
            }
            uint64_t *p2 = pt_page_ptr(e1);
            for (int i2 = 0; i2 < 512; i2++) {
                uint64_t e2 = p2[i2];
                if (!(e2 & PTE_PRESENT)) continue;
                uint64_t base2 = ((uint64_t)i0 << 39) | ((uint64_t)i1 << 30) |
                                 ((uint64_t)i2 << 21);
                if (e2 & PTE_HUGE) {
                    if (e2 & PTE_USER) {
                        n_user++;
                        if (!pt_win_cover(base2, 0x200000ULL, keep, attr, keep_cnt)) {
                            printk("[审计] 违规: 2MB 叶 va=%lx U=1 不在任何用户窗\n",
                                   (unsigned long)base2);
                            bad++;
                        }
                    }
                    continue;
                }
                uint64_t *p3 = pt_page_ptr(e2);
                for (int i3 = 0; i3 < 512; i3++) {
                    uint64_t e3 = p3[i3];
                    if (!(e3 & PTE_PRESENT) || !(e3 & PTE_USER)) continue;
                    uint64_t va = base2 | ((uint64_t)i3 << 12);
                    n_user++;
                    if (!pt_win_cover_page(va, keep, attr, keep_cnt)) {
                        printk("[审计] 违规: 4KB 页 va=%lx U=1 不在任何用户窗\n",
                               (unsigned long)va);
                        bad++;
                    }
                }
            }
        }
    }
    /* 【装机日志去噪】审计通过是常态（每次装载应用都要跑一遍），
       成功路径不再出声，否则终端画面上会多出一行 "[INFO] [审计] ... 通过"。
       失败路径仍完整打印：上面每个违规叶已单独报过，这里补一条汇总。 */
    if (bad)
        printk("[审计] pml4=%lx U=1叶=%lu 违规=%d ← 拒绝启用\n",
               (unsigned long)pml4_phys, (unsigned long)n_user, bad);
    return bad == 0;
}

/* ============================================================================
 * 【每进程独立页表】应用地址空间（per-process address space）
 * ----------------------------------------------------------------------------
 * 上面 pt_create_app_isolated() 是【ring3 专用】的老路：它给应用段放 U=1、
 * 其余全 U=0，ring3 应用只能看见自己那一段。本项目的 .aua 目前全部跑 ring0，
 * 直接用它没有隔离收益（ring0 能访问 U=0 的任何页）。
 *
 * 本节做的是【真正的每进程地址空间】：
 *   每个应用实例拥有自己的 PML4（= 自己的 CR3），低半区有自己的 PDPT/PDT，
 *   别的进程的页表改动不会影响它，它的页表改动也不会影响别人。
 *
 * 【三级页表的分工（本实现的关键）】
 *   PML4[511]  共享内核高半区（内核代码/数据，必须共享，否则切过去就 #PF）
 *   PML4[0]    【私有】PDPT —— 承载 0-4GB
 *     PDPT[0]  【私有】PDT —— 承载 0-1GB（内核数据区 + 应用段 + 堆栈窗都在这里）
 *     PDPT[1..511] 共享内核的（>1GB 区域，本项目堆栈上限 256MB 用不到）
 *
 * 【为什么 PDPT[0]/PDT[0] 必须私有，而不是直接共享内核的】
 *   mmap/brk 要在【本进程】的页表里建映射。若低半区共享内核的 PDT，
 *   那么"本进程建的映射"会写进内核的公共 PDT —— 既是全局单例（隔离不了），
 *   也意味着别的进程的地址空间里会凭空多出这段映射。
 *   代价：私有化之后，mmap 必须改成写【当前 mm】的页表（见 mm_id 机制）。
 *
 * 【为什么内核数据区仍要保留在私有 PDT 里】
 *   内核自己的运行时结构（mem_map / node_data / slab / 页表页）都在低半区，
 *   应用运行期间内核仍要访问它们 —— 若把 [0, 内核实占终点) 也摘掉，
 *   内核下一次 kmalloc 就会 #PF。所以本实现【只】把【应用段】从公共大页里
 *   拆出来改成 4KB 私有映射，其余（内核区、堆栈恒等区）原样保留。
 *   ★ 真正的"窄化"（把别的应用段从表里摘掉）留到下一步 —— 它必须与
 *     "段/栈改用私有物理页"同时做，否则本应用的段也会被摘掉而崩溃。
 * ========================================================================*/

/* 在【指定页表】里映射一个 4KB 页（不切 CR3，不影响当前地址空间）。
 * virt/phys 都是绝对地址；phys 必须是物理地址。
 * 返回 0 成功；-1 资源不足；-2 目标槽已被 1GB/2MB 大页占用且不适合细分。 */
/* owned=1 表示 phys 是本应用新分配的私有页帧，打 PTE_APP_FRAME 标记，
   退出时由 pt_free_app_space 归还；owned=0 是恒等映射旧页(VA=PA)，不归还。 */
static int pt_map_4k_into(uint64_t pml4_phys, uint64_t virt, uint64_t phys,
                          int user, int owned) {
    uint64_t *pml4 = (uint64_t *)aura_phys_to_virt(pml4_phys);
    int i0 = (int)((virt >> 39) & 0x1FF);
    int i1 = (int)((virt >> 30) & 0x1FF);
    int i2 = (int)((virt >> 21) & 0x1FF);
    int i3 = (int)((virt >> 12) & 0x1FF);

    uint64_t *pdpt;
    if (!(pml4[i0] & PTE_PRESENT)) {
        uint64_t p = pt_alloc_page(); if (!p) return -1;
        pml4[i0] = p | PTE_PRESENT | PTE_WRITABLE | (user ? PTE_USER : 0);
        pdpt = pt_page_ptr(p);
    } else {
        if (pml4[i0] & PTE_SHARED) {                 /* 共享内核表：先克隆 */
            uint64_t np = pt_clone_table(pml4[i0]);
            if (!np) return -1;
            pml4[i0] = np | PTE_PRESENT | PTE_WRITABLE | (user ? PTE_USER : 0);
        } else if (user) pml4[i0] |= PTE_USER;
        pdpt = pt_page_ptr(pml4[i0]);
    }

    uint64_t *pdt;
    if (!(pdpt[i1] & PTE_PRESENT)) {
        uint64_t p = pt_alloc_page(); if (!p) return -1;
        pdpt[i1] = p | PTE_PRESENT | PTE_WRITABLE | (user ? PTE_USER : 0);
        pdt = pt_page_ptr(p);
    } else {
        if (pdpt[i1] & PTE_HUGE) return -2;          /* 1GB 大页：不处理 */
        if (pdpt[i1] & PTE_SHARED) {                 /* 共享内核表：先克隆 */
            uint64_t np = pt_clone_table(pdpt[i1]);
            if (!np) return -1;
            pdpt[i1] = np | PTE_PRESENT | PTE_WRITABLE | (user ? PTE_USER : 0);
        } else if (user) pdpt[i1] |= PTE_USER;
        pdt = pt_page_ptr(pdpt[i1]);
    }

    uint64_t *pt;
    if (pdt[i2] & PTE_HUGE) {
        /* 2MB 大页 → 拆成 4KB 粒度：512 个 4KB 项逐项指向原大页覆盖的物理页。
           拆分不改变"哪些内存可访问"，只改粒度 —— 恒等映射区拆开后地址不变。
           叶项权限/缓存/NX 原样继承，绝不在此提升为 W/U。 */
        uint64_t big = pt_huge2m_base(pdt[i2]);
        uint64_t np = pt_alloc_page(); if (!np) return -1;
        uint64_t flags = pt_split_4k_flags(pdt[i2]);
        if (!(flags & PTE_PRESENT))  flags |= PTE_PRESENT;
        pt = pt_page_ptr(np);
        for (int k = 0; k < 512; k++)
            pt[k] = (big + (uint64_t)k * 0x1000ULL) | flags;
        pdt[i2] = np | PTE_PRESENT | PTE_WRITABLE | (user ? PTE_USER : 0);
    } else if (pdt[i2] & PTE_PRESENT) {
        if (pdt[i2] & PTE_SHARED) {                  /* 共享内核 PT：先克隆 */
            uint64_t np = pt_clone_table(pdt[i2]);
            if (!np) return -1;
            pdt[i2] = np | PTE_PRESENT | PTE_WRITABLE | (user ? PTE_USER : 0);
        } else if (user) pdt[i2] |= PTE_USER;
        pt = pt_page_ptr(pdt[i2]);
    } else {
        uint64_t p = pt_alloc_page(); if (!p) return -1;
        pdt[i2] = p | PTE_PRESENT | PTE_WRITABLE | (user ? PTE_USER : 0);
        pt = pt_page_ptr(p);
    }

    pt[i3] = (phys & PTE_ADDR_MASK) | PTE_PRESENT | PTE_WRITABLE |
             (user ? PTE_USER : 0) | (owned ? PTE_APP_FRAME : 0);
    return 0;
}

/* 把一个区间内【不属于本进程窗口】的页清成未映射（窄化）。
   只处理 [lo,hi)；keep 覆盖的页保留。返回 0 成功，-1 资源不足。
   keep 区间必须是【4KB 页对齐】的（调用方 aura加载器 已按页外包）：本函数按页判定归属，
   传未对齐区间会让含段首/段尾的那一页被误判成别人的页而摘掉。 */
static int pt_narrow_range(uint64_t pml4_phys, const uint64_t *keep, int keep_cnt,
                           uint64_t drop_lo, uint64_t drop_hi) {
    for (uint64_t va = drop_lo & ~0x1FFFFFULL; va < drop_hi; va += 0x200000ULL) {
        /* 整块快速路径: 该 2MB 与任何 keep 区间都不相交, 且整块落在 drop 区间内 ⇒
           块内 512 页没有一页属于本进程, 直接把 PDE 清掉即可，与逐页清等价。
           装载是热路径(每次启动子应用/命令包都走一遍)，原实现对镜像区+整个动态区
           逐 4KB 扫描并对每页线性扫 keep 表 —— 动态区大时是万级次迭代的固定开销。 */
        int touched = 0;
        for (int ki = 0; ki < keep_cnt; ki++) {
            if (keep[ki * 2] < va + 0x200000ULL && keep[ki * 2 + 1] > va) { touched = 1; break; }
        }
        int ok = 0;
        uint64_t *pdt = pt_priv_pdt(pml4_phys, va, &ok);
        if (!ok || !pdt) return -1;
        int di = (int)((va >> 21) & 0x1FF);
        if (!touched && va >= drop_lo && va + 0x200000ULL <= drop_hi) {
            if (pdt[di] & PTE_PRESENT) pdt[di] = 0;
            continue;
        }
        for (uint64_t off = 0; off < 0x200000ULL; off += 0x1000ULL) {
            uint64_t v = va + off;
            if (v < drop_lo || v >= drop_hi) continue;
            int mine = 0;
            for (int ki = 0; ki < keep_cnt; ki++)
                if (v >= keep[ki * 2] && v < keep[ki * 2 + 1]) { mine = 1; break; }
            if (mine) continue;
            if (!(pdt[di] & PTE_PRESENT)) continue;
            if (pdt[di] & PTE_HUGE) {
                uint64_t np = pt_alloc_page();
                if (!np) return -1;
                uint64_t big = pt_huge2m_base(pdt[di]);
                uint64_t flags = pt_split_4k_flags(pdt[di]);
                if (!(flags & PTE_PRESENT)) flags |= PTE_PRESENT;
                uint64_t *pt = pt_page_ptr(np);
                for (int k = 0; k < 512; k++)
                    pt[k] = (big + (uint64_t)k * 0x1000ULL) | flags;
                pdt[di] = np | PTE_PRESENT | PTE_WRITABLE;
                pt[(v >> 12) & 0x1FF] = 0;
                continue;
            }
            if (pdt[di] & PTE_SHARED) {
                uint64_t np = pt_clone_table(pdt[di]);
                if (!np) return -1;
                pdt[di] = np | PTE_PRESENT | PTE_WRITABLE;
            }
            uint64_t *pt = pt_page_ptr(pdt[di]);
            pt[(v >> 12) & 0x1FF] = 0;
        }
    }
    return 0;
}

/* 为一个应用实例创建私有地址空间。
 *   keep / attr / keep_cnt: 本进程要用的区间与属性（PT_KEEP_USER / PT_KEEP_DYN）
 *   drop_lo/drop_hi: 应用镜像区，需要窄化（摘掉不属于本进程的镜像页）
 * 返回 PML4 物理地址（可直接装 CR3）；
 *   0 = 地址/几何冲突（换址重试可能成功）；PT_CREATE_ABORT = 资源/映射失败（重试无用）。
 */
uint64_t pt_create_app_space(const uint64_t *keep, const uint64_t *attr, int keep_cnt,
                             uint64_t drop_lo, uint64_t drop_hi) {
    pt_app_arena_check();
    if (!g_app_arena.valid) return PT_CREATE_ABORT;   /* 区边界推导失败：换址无用 */

    extern uint64_t user_dyn_arena_lo(void);
    extern uint64_t user_dyn_arena_hi(void);

    /* ① 窗口校验：越界 = 与内核或别的进程重叠 ⇒ 打印双方区间并拒绝建表。
          镜像窗必须落在镜像区内；栈/堆窗必须落在用户动态区内。
          【契约】keep 区间必须是 4KB 页对齐、且已按页向【外】取整覆盖完整首尾页 ——
          本函数与 pt_narrow_range 都按页粒度判定归属，未对齐区间会丢段首/段尾页。 */
    for (int ki = 0; ki < keep_cnt; ki++) {
        uint64_t lo = keep[ki * 2], hi = keep[ki * 2 + 1];
        if (hi <= lo) {
            printk("[页表] 窗口非法: keep[%d]=[%lx,%lx) 空区间，拒绝建表\n",
                   ki, (unsigned long)lo, (unsigned long)hi);
            return PT_CREATE_ABORT;
        }
        if (attr[ki] & PT_KEEP_DYN) {
            if (lo < user_dyn_arena_lo() || hi > user_dyn_arena_hi()) {
                printk("[页表] 窗口冲突: 动态窗[%lx,%lx) 不在用户动态区[%lx,%lx)，拒绝建表\n",
                       (unsigned long)lo, (unsigned long)hi,
                       (unsigned long)user_dyn_arena_lo(),
                       (unsigned long)user_dyn_arena_hi());
                return 0;
            }
        } else if (lo < g_app_arena.lo || hi > g_app_arena.hi) {
            printk("[页表] 窗口冲突: 镜像窗[%lx,%lx) 超出镜像区[%lx,%lx)，拒绝建表\n",
                   (unsigned long)lo, (unsigned long)hi,
                   (unsigned long)g_app_arena.lo, (unsigned long)g_app_arena.hi);
            return 0;
        }
    }

    /* 窄化区间：镜像区按调用方给定夹紧；用户动态区单独一段（见 ④） */
    if (drop_lo < g_app_arena.lo) drop_lo = g_app_arena.lo;
    if (drop_hi > g_app_arena.hi) drop_hi = g_app_arena.hi;
    if (drop_hi <= drop_lo) {
        printk("[页表] 窗口冲突: drop=[%lx,%lx) 与镜像区[%lx,%lx) 不相交，拒绝建表\n",
               (unsigned long)drop_lo, (unsigned long)drop_hi,
               (unsigned long)g_app_arena.lo, (unsigned long)g_app_arena.hi);
        return PT_CREATE_ABORT;   /* 与基址无关的几何错误：换址不会改变结果 */
    }
    /* 动态基址：镜像窗也从动态区来，故 drop 必须覆盖到动态区上界。 */

    uint64_t *kern_pml4 = pt_kernel_view_root();

    uint64_t pml4_phys = pt_alloc_page();
    if (!pml4_phys) return PT_CREATE_ABORT;   /* 页表页耗尽：换址无用 */
    uint64_t *pml4 = pt_page_ptr(pml4_phys);

    /* ② 内核可见部分：共享内核 PML4 全部 PRESENT 项，U 一律清掉，
          SHARED 位标记"写这一支前必须先克隆"。 */
    pt_share_kernel_all(pml4, kern_pml4);

    if (!(kern_pml4[0] & PTE_PRESENT)) goto fail;

    /* ③ 低半区私有 PDPT（克隆内核的低半区映射；PDT/PT 用到时再克隆） */
    uint64_t pdpt_phys = pt_clone_table(kern_pml4[0] & ~0xFFFULL);
    if (!pdpt_phys) goto fail;
    pml4[0] = pdpt_phys | PTE_PRESENT | PTE_WRITABLE;

    /* ④ 先窄化：把 drop 区间内【不属于本进程】的镜像页清成未映射。
         顺序必须是"先窄化、后 4KB 化 keep"：窄化会克隆 PDT/PT 并清 U 位，
         若先置 U 会被后续克隆抹掉。
         动态区单独窄化：镜像区上界与动态区下界之间仍有内核运行期结构（低半区
         恒等访问），不能一并摘掉 —— 实测该空隙的页被摘后内核 #PF。 */
    if (pt_narrow_range(pml4_phys, keep, keep_cnt, drop_lo, drop_hi) != 0) goto fail;
    if (pt_narrow_range(pml4_phys, keep, keep_cnt,
                        user_dyn_arena_lo(), user_dyn_arena_hi()) != 0) goto fail;

    /* ⑤ 再把 keep 区间拆成 4KB 私有映射，并按 attr 决定叶项是否对 ring3 开放。
          g_app_dynmap=0：物理页仍是原恒等页(VA=PA)，零拷贝 —— 与旧实现逐字节等价；
          g_app_dynmap=1：每页分配一张独立物理页帧，把恒等页内容复制过去，
                          再映射 VA→PA(VA≠PA)。这是 A 档「动态映射」的核心一步。
          此时 CR3 仍是内核主页表：v 走低半区恒等映射可读，pa 经高半区线性映射可写。 */
    uint64_t dyn_pages = 0, first_va = 0, first_pa = 0;
    for (int ki = 0; ki < keep_cnt; ki++) {
        uint64_t k_lo = keep[ki * 2], k_hi = keep[ki * 2 + 1];
        int user = (attr[ki] & PT_KEEP_USER) ? 1 : 0;
        /* 栈窗保持恒等映射（见 PT_KEEP_STACK 注释）；镜像/堆窗才做 VA→PA 解耦。 */
        int dyn_ok = g_app_dynmap && !(attr[ki] & PT_KEEP_STACK);
        for (uint64_t va = k_lo & ~0x1FFFFFULL; va < k_hi; va += 0x200000ULL) {
            for (uint64_t off = 0; off < 0x200000ULL; off += 0x1000ULL) {
                uint64_t v = va + off;
                if (v < k_lo || v >= k_hi) continue;
                uint64_t pa = v;
                int owned = 0;
                if (dyn_ok) {
                    /* 上限保护：异常大的 keep 窗不能一次吃光伙伴系统。
                       32768 页 = 128MB，远大于当前默认堆窗 8MB + 栈 1MB + 镜像。 */
                    if (dyn_pages >= 32768) {
                        printk("[页表] 动态映射页数超过上限 32768, 拒绝建表\n");
                        goto fail;
                    }
                    pa = pt_alloc_app_frame();
                    if (!pa) {
                        printk("[页表] 动态映射: 物理页帧耗尽 va=%lx\n", (unsigned long)v);
                        goto fail;
                    }
                    memcpy(pt_page_ptr(pa), (const void *)(uintptr_t)v, PAGE_SIZE_4K);
                    owned = 1;
                    if (!dyn_pages) { first_va = v; first_pa = pa; }
                    dyn_pages++;
                }
                int r = pt_map_4k_into(pml4_phys, v, pa, user, owned);
                if (r != 0) {
                    if (owned) pt_free_frame(pa);   /* 本次失败页立即归还 */
                    printk("[页表] 应用空间: 4KB 映射 %lx 失败(%d)\n",
                           (unsigned long)v, r);
                    /* 前面成功的页已带 PTE_APP_FRAME, 由 pt_free_app_space 统一归还 */
                    goto fail;
                }
            }
        }
    }
    if (g_app_dynmap) {
        extern int g_boot_verbose;
        if (g_boot_verbose) {
            printk("[页表] 动态映射: %lu 页 VA!=PA (栈窗保持恒等)\n",
                   (unsigned long)dyn_pages);
            if (dyn_pages)
                printk("[页表] 首映射 VA=%lx -> PA=%lx\n",
                       (unsigned long)first_va, (unsigned long)first_pa);
        }
    }

    /* ⑥ 自证：遍历整张表，任何 U=1 叶都必须落在声明的用户窗内 */
    if (!pt_audit_app_space(pml4_phys, keep, attr, keep_cnt)) goto fail;

    { extern int g_boot_verbose;   /* 默认静默：每次装载一行，bootlog=1 才看 */
      if (g_boot_verbose)
          printk("[页表] 应用地址空间已建立 pml4=%lx keep=%d段 drop=[%lx,%lx)\n",
                 (unsigned long)pml4_phys, keep_cnt,
                 (unsigned long)drop_lo, (unsigned long)drop_hi); }
    return pml4_phys;

fail:
    pt_free_app_space(pml4_phys);
    return PT_CREATE_ABORT;   /* 克隆/映射/自检失败：属资源或表逻辑问题，换址无用 */
}

/* 只回收【私有】页表页（带 SHARED 的项指向内核共享表，跳过）。
   归属由 SHARED 位表达，遍历即得 —— 不需要固定大小的登记表。 */
static void pt_free_tree(uint64_t phys, int level) {
    uint64_t *t = pt_page_ptr(phys);
    if (level > 1) {
        for (int i = 0; i < 512; i++) {
            uint64_t e = t[i];
            if (!(e & PTE_PRESENT) || (e & PTE_HUGE) || (e & PTE_SHARED)) continue;
            pt_free_tree(e & ~0xFFFULL, level - 1);
        }
    } else {
        /* level==1 = 叶 PT。带 PTE_APP_FRAME 的项是【本应用新分配】的数据页帧,
           必须归还给伙伴系统；不带标记的项指向恒等映射旧页或内核共享页, 绝不能动。
           这样无需另建账本：归属信息就存在 PTE 的软件位里, 遍历即得。 */
        for (int i = 0; i < 512; i++) {
            uint64_t e = t[i];
            if ((e & PTE_PRESENT) && (e & PTE_APP_FRAME))
                pt_free_frame(e & ~0xFFFULL);
        }
    }
    pt_free_frame(phys);                 /* 页表页本身 */
}

void pt_switch(uint64_t pml4_phys);   /* 前向声明：pt_free_app_space 的 CR3 回切要用 */

/* 回收一个应用地址空间。
 * ★ 回收全部【私有】页表页；若 dynmap=1，还会按 PTE_APP_FRAME 标记归还
 *   本应用动态分配的数据页帧（恒等映射模式下没有这类页，行为与旧版完全一致）。
 * ★ 必须先确保 CR3 已切回内核主页表（否则当前 CR3 指向的页会被释放）。
 * ★ 装载失败与退出都走这里，页帧不会泄漏。 */
void pt_free_app_space(uint64_t pml4_phys) {
    if (!pml4_phys) return;
    /* 【修复】调用方可能还没来得及切回内核主页表（异常退出/装载失败路径）。
       若当前 CR3 就是这棵表，pt_free_tree 会把正在执行的页表页归还给伙伴系统，
       紧接着的一条指令（甚至 printk）立即 #PF —— 而且是在最不该再出错的地方。
       所以先无条件切回内核主页表，再做回收。 */
    uint64_t cur = pt_kernel_root();
    if (cur == (pml4_phys & ~0xFFFULL)) {
        uint64_t k = pt_kernel_pml4_phys();
        if (!k || k == (pml4_phys & ~0xFFFULL)) {
            printk("[页表] 拒绝回收当前 CR3 所指的页表：内核主页表未知，无法安全切换\n");
            return;
        }
        pt_switch(k);
    }
    pt_free_tree(pml4_phys, 4);
}

/* 装载页表根（切 CR3）。传 0 = 回到内核主页表。
   原实现直接把 0 当"不动作"静默返回 —— 调用方以为已切回内核视图，
   实际仍活在上一个应用的窄视图里，随后内核访问任何被窄化的地址就 #PF。
   现在 0 解析为 pt_kernel_pml4_phys()；若尚未记录（从未切走过），
   当前 CR3 必是内核主页表，按当前 CR3 重载一次（顺带全量刷 TLB）。 */
void pt_switch(uint64_t pml4_phys) {
    if (!pml4_phys) {
        pml4_phys = pt_kernel_pml4_phys();
        if (!pml4_phys) pml4_phys = pt_kernel_root();
    }
    __asm__ __volatile__("movq %0, %%cr3" : : "r"(pml4_phys) : "memory");
}

/* 内核自己的页表根（当前 CR3 所指）。切换任务时用它回到内核视图。 */
uint64_t pt_kernel_root(void) {
    uint64_t cr3;
    __asm__ __volatile__("movq %%cr3, %0" : "=r"(cr3));
    return cr3 & ~0xFFFULL;
}

/* 诊断：某虚拟地址是否【PRESENT 且逐级 U=1】。
   这类问题必须靠打印原始项定位，不能靠推理（上次的教训）。 */
int probe_user_page(uint64_t va) {
    uint64_t *pml4 = get_pml4();
    uint64_t e = pml4[(va >> 39) & 0x1FF];
    /* 【补 PML4 级 U 位检查】
       原来这里只判 PRESENT，而下面 PDPT/PDT/PT 三级都判了 U —— 这是自相矛盾的：
       它自己的注释就写着"逐级 U=1"。漏查 PML4 的后果是【诊断给出假阳性】：
       当真实故障是"PML4 没置 U"时，本函数会报告"可访问"，把排查引向错误方向。
       一个会用错方式骗人的诊断函数，比没有诊断更糟。 */
    if (!(e & PTE_PRESENT) || !(e & PTE_USER)) return 0;
    uint64_t *pdpt = pt_page_ptr(e);
    e = pdpt[(va >> 30) & 0x1FF];
    if (!(e & PTE_PRESENT) || !(e & PTE_USER)) return 0;
    if (e & PTE_HUGE) return 1;                    /* 1GB 大页：已到叶 */
    uint64_t *pdt = pt_page_ptr(e);
    e = pdt[(va >> 21) & 0x1FF];
    if (!(e & PTE_PRESENT) || !(e & PTE_USER)) return 0;
    if (e & PTE_HUGE) return 1;                    /* 2MB 大页：已到叶 */
    uint64_t *pt = pt_page_ptr(e);
    e = pt[(va >> 12) & 0x1FF];
    return (e & PTE_PRESENT) && (e & PTE_USER) ? 1 : 0;
}

/* ====================  4KB 小页映射 ====================
   为"每任务独立页表 + 按需映射"打基础。与 map_page_2m 的区别:
   PDT 项指向 PT 页(不设 PTE_HUGE), 在 PT 级映射单个 4KB 页。
   页表页仍走静态池 pt_alloc_page(与 map_page_2m 同源, 避免与页位图重叠)。
   目标 2MB 槽若已被大页占用(PTE_HUGE), 先拆成 4KB 粒度（见下）。 */

/* pt_page_ptr 已定义在文件前部（probe_user_page 之前） */

static int map_page_4k_impl(uint64_t virt, uint64_t phys, int owned, int prot) {
    uint64_t *pml4 = get_pml4();
    int pml4_idx = (int)((virt >> 39) & 0x1FF);
    int pdpt_idx = (int)((virt >> 30) & 0x1FF);
    int pdt_idx  = (int)((virt >> 21) & 0x1FF);
    int pt_idx   = (int)((virt >> 12) & 0x1FF);

    // PML4 -> PDPT
    /* 【新建页表项一律带 PTE_USER】
       x86-64 的权限判定规则是【每级页表项的 U 位都必须为 1】用户态才能访问。
       原来这里只写 PRESENT|WRITABLE，于是即使叶项置了 U，ring3 也会在
       【遍历中途】被拒 ⇒ #PF；而 probe_user_page 当时也漏查 PML4 级，
       连诊断都会误报成"可访问"。U=1 只放宽不收紧，对 ring0 无影响。 */
    uint64_t *pdpt;
    if (!(pml4[pml4_idx] & PTE_PRESENT)) {
        uint64_t p = pt_alloc_page(); if (!p) return -1;
        pml4[pml4_idx] = p | PTE_PRESENT | PTE_WRITABLE | PTE_USER;
        pdpt = pt_page_ptr(p);
    } else {
        /* 共享项 = 指向内核表：绝不在此写入（否则改的是内核全局页表） */
        if (pml4[pml4_idx] & PTE_SHARED) return -3;
        pdpt = pt_page_ptr(pml4[pml4_idx]);
        pml4[pml4_idx] |= PTE_USER;              /* 已存在：补上 U 位 */
    }
    // PDPT -> PDT
    uint64_t *pdt;
    if (!(pdpt[pdpt_idx] & PTE_PRESENT)) {
        uint64_t p = pt_alloc_page(); if (!p) return -1;
        pdpt[pdpt_idx] = p | PTE_PRESENT | PTE_WRITABLE | PTE_USER;
        pdt = pt_page_ptr(p);
    } else {
        if (pdpt[pdpt_idx] & PTE_HUGE) return -2;    /* 1GB 大页：本函数不处理 */
        if (pdpt[pdpt_idx] & PTE_SHARED) return -3;  /* 共享内核表：拒绝写 */
        pdt = pt_page_ptr(pdpt[pdpt_idx]);
        pdpt[pdpt_idx] |= PTE_USER;
    }

    /* ========================================================================
     * PDT -> PT：该 2MB 槽可能已被启动页表建成【2MB 大页】，需先拆分。
     * ------------------------------------------------------------------------
     * 【实现大页拆分】此处原为：
     *       if (pdt[pdt_idx] & PTE_HUGE) return -2;
     *
     * 直接拒绝的后果是致命的：启动页表（启动引导.S）把 0-4GB 整片建成
     * 2MB 大页，而 VMA/mmap 的映射窗口（256MB..1GB）完整落在大页里 ⇒
     * map_page_4k 对该区间【任何地址都失败】⇒ vma_mmap 恒返回 ENOMEM，
     * 且每次失败还泄漏一个刚分配的物理页（调用方先分配后映射、失败不回滚）。
     * 也就是说：mmap 在这个内核里【从来没能工作过】。
     *
     * 拆分做法与 Linux 的 split_huge_pmd 同一思路：把那个 2MB 大页换成一张
     * 4KB 粒度的页表。拆分不改变"哪些内存可访问"，只是把粒度变细 ——
     * 因为整个 2MB 区域是连续物理内存，512 个 4KB 项逐项指向原来的物理页即可。
     * 关键点：这里【只依赖大页项里记录的基址】，不做任何 virt→phys 推算，
     * 所以对恒等映射区与高半区都成立。
     * ====================================================================== */
    uint64_t *pt;
    if (pdt[pdt_idx] & PTE_HUGE) {
        uint64_t big = pt_huge2m_base(pdt[pdt_idx]);  /* 2MB 对齐的物理基址 */
        uint64_t np = pt_alloc_page();
        if (!np) return -1;                           /* 页表页池耗尽：如实失败 */
        /* 继承原大页项的权限/缓存/NX（P0-9/P2-2）：只改粒度，不提升权限。
           pt_split_4k_flags 负责 PS→PAT 的位置转换并剔除 HUGE。 */
        uint64_t flags = pt_split_4k_flags(pdt[pdt_idx]);
        if (!(flags & PTE_PRESENT))  flags |= PTE_PRESENT;
        /* 新建的是【页表页】，它自己的物理地址要经 pt_page_ptr 换算成可解引用指针 */
        pt = pt_page_ptr(np);
        for (int i = 0; i < 512; i++)
            pt[i] = (big + (uint64_t)i * 0x1000ULL) | flags;
        /* 拆分后的 PDT 项指向新的 PT：带 U 位（每级都要 U=1，见函数开头说明） */
        pdt[pdt_idx] = np | PTE_PRESENT | PTE_WRITABLE | PTE_USER;
        /* 拆分改变了整个 2MB 范围的映射粒度。只对 virt 做 invlpg 不够 ——
           同 2MB 内其它地址的 TLB 项仍是旧的 2MB 项。页表结构变更后的标准
           做法是重载 CR3 做全量刷新。 */
        { uint64_t cr3;
          __asm__ __volatile__ ("mov %%cr3, %0" : "=r"(cr3));
          __asm__ __volatile__ ("mov %0, %%cr3" :: "r"(cr3) : "memory"); }
    } else if (pdt[pdt_idx] & PTE_PRESENT) {
        /* 已有 4KB 页表：取指针并补 U 位。
           注意 pt_page_ptr —— 直接强转物理地址会去访问低内存而不是该页表页。 */
        if (pdt[pdt_idx] & PTE_SHARED) return -3;   /* 共享内核表：拒绝写 */
        pt = pt_page_ptr(pdt[pdt_idx]);
        pdt[pdt_idx] |= PTE_USER;
    } else {
        uint64_t p = pt_alloc_page(); if (!p) return -1;
        pdt[pdt_idx] = p | PTE_PRESENT | PTE_WRITABLE | PTE_USER;
        pt = pt_page_ptr(p);
    }

    /* PT: 4KB 小页
       ------------------------------------------------------------------------
       phys 必须是【物理地址】。注意 page_alloc_contig() 返回的是内核虚拟地址
       （高半区），调用方必须先经 aura_virt_to_phys() 换算 —— 这是本项目
       反复踩过的坑（网卡/AHCI/NVMe/xHCI 共 17 处）。这里做一次防御性检查：
       物理地址不可能落在高半区，落进去就说明调用方漏了换算，直接拒绝并诊断，
       而不是把一个保留位地址写进 PTE（那会导致紧随其后的 memset 触发 #PF，
       或更糟：改写任意物理内存）。 */
    if (phys >= 0xFFFF800000000000ULL) {
        /* printk 的声明来自 Aura内核唯一总契约头.h；不要在此重复 extern
           （类型冲突——本项目已多次踩过这类坑）。 */
        printk("[页表] 拒绝：virt=%lx 的 phys=%lx 落在高半区（调用方漏了 aura_virt_to_phys）\n",
               (unsigned long)virt, (unsigned long)phys);
        return -22;                                   /* EINVAL */
    }
    /* 【修复】覆盖已有叶项前，先把旧映射的【自有页帧】归还。
       原实现直接赋值：当同一 VA 被重新映射到另一物理页（mmap 覆盖、mremap、
       权限重映射）时，旧页帧的 PTE_APP_FRAME 标记随旧项一起被抹掉，
       pt_free_tree 退出时再也找不到它 ⇒ 物理页永久泄漏。
       注意只归还带 PTE_APP_FRAME 的项 —— 恒等映射旧页与共享页不归本进程所有。 */
    {
        uint64_t old = pt[pt_idx];
        if ((old & PTE_PRESENT) && (old & PTE_APP_FRAME) &&
            (old & PTE_ADDR_MASK) != (phys & PTE_ADDR_MASK))
            pt_free_frame(old & PTE_ADDR_MASK);
    }
    /* 叶项权限由 prot 决定：W 位强制写保护、U 位控制 ring3 可见性、
       NX 位禁止取指（NX 仅在 EFER.NXE=1 时写入，见 pt_leaf_prot_flags）。
       owned 页帧的归属位与权限位互不影响。 */
    uint64_t leaf_flags = pt_leaf_prot_flags(prot);
    /* 【根因修复】内核高半区的 4KB 映射绝不能带 U=1。
       ------------------------------------------------------------------
       pt_leaf_prot_flags() 只要 prot != PROT_NONE 就无条件置 PTE_USER
       （本意是让 mmap 的用户页能穿过各级页表）。但驱动也会用 map_page_4k
       把 PCI BAR 映射到 0xFFFF81xx…/0xFFFF84xx… 这类高半区地址，于是这些
       MMIO 页全部变成"用户可访问"。
       装载应用时 pt_audit_app_space() 遍历私有页表，要求【每一个 U=1 的 叶子】都落在声明的用户窗口内；这些 MMIO 页天然不在任何窗口里 →
       违规计数炸满 → 直接拒绝启用应用地址空间 → [ELF] 私有地址空间建立
       失败 → init 反复重载，表现为开机卡死。
       ring3 也不该能直接写网卡/xHCI/AHCI 寄存器。故在此统一收口：
       高半区叶项一律清 U（不影响 ring0 访问，父级 U 保持原样）。 */
    if (virt >= 0xFFFF800000000000ULL) leaf_flags &= ~PTE_USER;
    pt[pt_idx] = (phys & PTE_ADDR_MASK) | leaf_flags |
                 (owned ? PTE_APP_FRAME : 0);

    __asm__ __volatile__ ("invlpg (%0)" :: "r"(virt) : "memory");
    return 0;
}

/* 普通映射：叶项不带归属位，退出回收时不会被当作应用页帧释放。
   保持原语义（可读/可写/可执行）；需要权限控制的调用方用 _prot 变体。 */
int map_page_4k(uint64_t virt, uint64_t phys) {
    return map_page_4k_impl(virt, phys, 0,
                            AURA_PROT_READ | AURA_PROT_WRITE | AURA_PROT_EXEC);
}

/* 【VMA/mmap 专用】映射并打 PTE_APP_FRAME —— 表示这一页是本内核从 buddy
   新分配的，munmap 时可由 unmap_page_4k_query() 归还。
   与 pt_alloc_app_frame 走同一个归属位，回收规则一致（见 pt_free_tree）。 */
int map_page_4k_owned(uint64_t virt, uint64_t phys) {
    return map_page_4k_impl(virt, phys, 1,
                            AURA_PROT_READ | AURA_PROT_WRITE | AURA_PROT_EXEC);
}

/* ============================================================================
 * 【用户态驱动】把一页物理内存映射进【指定页表】。
 * ----------------------------------------------------------------------------
 * 与 map_page_4k_* 的区别：那些映射"当前地址空间"，本函数映射"某张 pml4"，
 * 因为驱动进程还没切过去，内核要预先替它把设备窗装好。
 * 设备属性(UC)必须在叶项上打 PCD|PWT —— 设备寄存器不能走缓存。
 * 返回 0 成功；<0 = 页表分配失败 / 目标是大页无法拆。
 * ==========================================================================*/
int pt_map_4k_in(uint64_t pml4_phys, uint64_t virt, uint64_t phys, int user, int 设备属性)
{
    int r = pt_map_4k_into(pml4_phys, virt, phys, user, 0);
    if (r != 0) return r;
    if (设备属性) {
        uint64_t *pml4 = (uint64_t *)aura_phys_to_virt(pml4_phys);
        int i0 = (int)((virt >> 39) & 0x1FF);
        int i1 = (int)((virt >> 30) & 0x1FF);
        int i2 = (int)((virt >> 21) & 0x1FF);
        int i3 = (int)((virt >> 12) & 0x1FF);
        if (!(pml4[i0] & PTE_PRESENT)) return -1;
        uint64_t *pdpt = (uint64_t *)aura_phys_to_virt(pml4[i0] & 0x000FFFFFFFFFF000ULL);
        if (!(pdpt[i1] & PTE_PRESENT)) return -1;
        uint64_t *pdt = (uint64_t *)aura_phys_to_virt(pdpt[i1] & 0x000FFFFFFFFFF000ULL);
        if (!(pdt[i2] & PTE_PRESENT) || (pdt[i2] & PTE_HUGE)) return -1;
        uint64_t *pt = (uint64_t *)aura_phys_to_virt(pdt[i2] & 0x000FFFFFFFFFF000ULL);
        pt[i3] |= PTE_PCD | PTE_PWT;
    }
    return 0;
}

/* 按 prot 映射（不拥有页帧）。 */
int map_page_4k_prot(uint64_t virt, uint64_t phys, int prot) {
    return map_page_4k_impl(virt, phys, 0, prot);
}

/* 按 prot 映射并打归属位（VMA/mmap 的真实入口）。 */
int map_page_4k_owned_prot(uint64_t virt, uint64_t phys, int prot) {
    return map_page_4k_impl(virt, phys, 1, prot);
}

/* ============================================================================
 * 重设一段已映射 4KB 页的权限（mprotect 的页表落地）。
 * ----------------------------------------------------------------------------
 * 只改叶项的 W/U/NX，保留物理基址与归属位（APP_FRAME）；
 * 每页 invlpg，确保权限变更对当前地址空间立即生效。
 * 返回 0=全部改完；-1=路径缺失/叶项未映射；-2=目标是 1GB/2MB 大页
 * （调用方应先 pt_prepare_4k_range 拆分）；-3=路径上有共享内核表。
 * ==========================================================================*/
int pt_set_prot_range(uint64_t start, uint64_t end, int prot) {
    if (end <= start) return 0;
    for (uint64_t va = start & ~0xFFFULL; va < end; va += 0x1000ULL) {
        uint64_t *pml4 = get_pml4();
        int i0 = (int)((va >> 39) & 0x1FF);
        int i1 = (int)((va >> 30) & 0x1FF);
        int i2 = (int)((va >> 21) & 0x1FF);
        int i3 = (int)((va >> 12) & 0x1FF);

        if (!(pml4[i0] & PTE_PRESENT)) return -1;
        if (pml4[i0] & PTE_SHARED) return -3;
        uint64_t *pdpt = pt_page_ptr(pml4[i0]);
        if (pdpt[i1] & PTE_HUGE) return -2;
        if (!(pdpt[i1] & PTE_PRESENT)) return -1;
        if (pdpt[i1] & PTE_SHARED) return -3;
        uint64_t *pdt = pt_page_ptr(pdpt[i1]);
        if (pdt[i2] & PTE_HUGE) return -2;
        if (!(pdt[i2] & PTE_PRESENT)) return -1;
        if (pdt[i2] & PTE_SHARED) return -3;
        uint64_t *pt = pt_page_ptr(pdt[i2]);

        uint64_t e = pt[i3];
        if (!(e & PTE_PRESENT)) return -1;
        uint64_t ne = e & ~(PTE_WRITABLE | PTE_USER | PTE_NX);
        ne |= pt_leaf_prot_flags(prot);
        pt[i3] = ne;
        __asm__ __volatile__ ("invlpg (%0)" :: "r"(va) : "memory");
    }
    return 0;
}

/* ============================================================================
 * 回收 virt 所在路径上的【空表页】（A5 与 A1 的失败清理共用）
 * ----------------------------------------------------------------------------
 * 只回收"完全为空且非共享"的表页，从 PT 向上一级级判断；任何一级还有条目就
 * 停下。不触碰任何叶项内容，调用方必须先清/写好目标叶项再调用。
 * 共享表（PTE_SHARED）一律跳过 —— 那指向内核全局页表，不能归还。
 * ==========================================================================*/
static void pt_reclaim_empty(uint64_t virt) {
    uint64_t *pml4 = get_pml4();
    int pml4_idx = (int)((virt >> 39) & 0x1FF);
    int pdpt_idx = (int)((virt >> 30) & 0x1FF);
    int pdt_idx  = (int)((virt >> 21) & 0x1FF);
    bool changed = false;

    if (!(pml4[pml4_idx] & PTE_PRESENT) || (pml4[pml4_idx] & PTE_SHARED)) return;
    uint64_t *pdpt = pt_page_ptr(pml4[pml4_idx]);
    if ((pdpt[pdpt_idx] & PTE_PRESENT) && !(pdpt[pdpt_idx] & PTE_HUGE) &&
        !(pdpt[pdpt_idx] & PTE_SHARED)) {
        uint64_t *pdt = pt_page_ptr(pdpt[pdpt_idx]);
        if ((pdt[pdt_idx] & PTE_PRESENT) && !(pdt[pdt_idx] & PTE_HUGE) &&
            !(pdt[pdt_idx] & PTE_SHARED)) {
            uint64_t *pt = pt_page_ptr(pdt[pdt_idx]);
            bool pt_empty = true;
            for (int i = 0; i < 512; i++) if (pt[i]) { pt_empty = false; break; }
            if (pt_empty) {
                pt_free_frame(pdt[pdt_idx] & ~0xFFFULL);
                pdt[pdt_idx] = 0;
                changed = true;
            }
        }
        bool pdt_empty = true;
        for (int i = 0; i < 512; i++) if (pdt[i]) { pdt_empty = false; break; }
        if (pdt_empty) {
            pt_free_frame(pdpt[pdpt_idx] & ~0xFFFULL);
            pdpt[pdpt_idx] = 0;
            changed = true;
        }
    }
    if (changed) {
        bool pdpt_empty = true;
        for (int i = 0; i < 512; i++) if (pdpt[i]) { pdpt_empty = false; break; }
        if (pdpt_empty) {
            pt_free_frame(pml4[pml4_idx] & ~0xFFFULL);
            pml4[pml4_idx] = 0;
        }
        /* 页表结构变更后必须全量刷新 TLB（只 invlpg 一个地址不够） */
        uint64_t cr3;
        __asm__ __volatile__ ("mov %%cr3, %0" : "=r"(cr3));
        __asm__ __volatile__ ("mov %0, %%cr3" :: "r"(cr3) : "memory");
    }
}

/* 解除一个 4KB 小页映射(仅清 PTE；空表页由 pt_reclaim_empty 按需回收)。
   out_phys != NULL 时额外回传归属信息：
     返回 1 = 旧叶项带 PTE_APP_FRAME，*out_phys = 物理页帧，调用方必须归还；
     返回 0 = 已解除但页不属于本内核（内核恒等页/共享页），不得归还；
     返回负数 = 未解除（-1 未映射 / -2 大页 / -3 共享表）。 */
static int unmap_page_4k_impl(uint64_t virt, uint64_t *out_phys) {
    uint64_t *pml4 = get_pml4();
    if (out_phys) *out_phys = 0;
    int pml4_idx = (int)((virt >> 39) & 0x1FF);
    int pdpt_idx = (int)((virt >> 30) & 0x1FF);
    int pdt_idx  = (int)((virt >> 21) & 0x1FF);
    int pt_idx   = (int)((virt >> 12) & 0x1FF);

    /* 【修复】映射路径用 pt_page_ptr()，解除映射却把页表项的物理
       地址直接当指针 —— 同一文件两套寻址规则，只在低半区恒等映射存在时等价。
       统一走 pt_page_ptr()，并且先判 PRESENT 再换算。 */
    if (!(pml4[pml4_idx] & PTE_PRESENT)) return -1;
    if (pml4[pml4_idx] & PTE_SHARED) return -3;    /* 共享内核表：拒绝写 */
    uint64_t *pdpt = pt_page_ptr(pml4[pml4_idx]);
    if (pdpt[pdpt_idx] & PTE_HUGE) return -2;      /* 1GB 大页：本函数不处理 */
    if (!(pdpt[pdpt_idx] & PTE_PRESENT)) return -1;
    if (pdpt[pdpt_idx] & PTE_SHARED) return -3;    /* 共享内核表：拒绝写 */
    uint64_t *pdt = pt_page_ptr(pdpt[pdpt_idx]);
    if (pdt[pdt_idx] & PTE_HUGE) return -2;        /* 大页区域不在此释放 */
    if (!(pdt[pdt_idx] & PTE_PRESENT)) return -1;
    if (pdt[pdt_idx] & PTE_SHARED) return -3;      /* 共享内核表：拒绝写 */
    uint64_t *pt = pt_page_ptr(pdt[pdt_idx]);

    uint64_t old = pt[pt_idx];
    pt[pt_idx] = 0;

    __asm__ __volatile__ ("invlpg (%0)" :: "r"(virt) : "memory");

    /* 清掉叶项后，若这条路径上的 PT/PDT/PDPT 已经完全为空，
       逐级归还 —— 否则每拆一次 2MB 槽就永久少一页（反复 mmap/munmap 会把
       伙伴系统吃空）。共享表（PTE_SHARED）不会被回收。 */
    pt_reclaim_empty(virt);

    if (!out_phys) return 0;
    if ((old & PTE_PRESENT) && (old & PTE_APP_FRAME)) {
        /* 必须用完整掩码：叶项带 NX/PAT/软件位，只清低 12 位会把它们
           一起交给调用方当物理地址（vma_unmap_pages 据此归还，脏了就泄漏）。 */
        *out_phys = old & PTE_ADDR_MASK;
        return 1;
    }
    return 0;
}

int unmap_page_4k(uint64_t virt) {
    return unmap_page_4k_impl(virt, NULL);
}

int unmap_page_4k_query(uint64_t virt, uint64_t *out_phys) {
    return unmap_page_4k_impl(virt, out_phys);
}

/* 只读探测：virt 当前是否存在可访问的叶映射。
   驱动在读取 PCI MMIO 之前调用它：映射可能因为页表页被回收/覆盖而消失，
   此时直接解引用会 #PF panic（严格自检 S7.2 实测：e1000e_diag 崩在
   CR2=0xffff840000000008）。本函数只遍历页表、绝不读 virt 指向的内容，
   也不修改任何表项，故自身永远安全。返回 1=已映射，0=未映射。 */
int pt_is_mapped(uint64_t virt) {
    uint64_t *pml4 = get_pml4();
    uint64_t e0 = pml4[(virt >> 39) & 0x1FF];
    if (!(e0 & PTE_PRESENT)) return 0;
    uint64_t *pdpt = pt_page_ptr(e0 & PTE_ADDR_MASK);
    uint64_t e1 = pdpt[(virt >> 30) & 0x1FF];
    if (!(e1 & PTE_PRESENT)) return 0;
    if (e1 & PTE_HUGE) return 1;
    uint64_t *pdt = pt_page_ptr(e1 & PTE_ADDR_MASK);
    uint64_t e2 = pdt[(virt >> 21) & 0x1FF];
    if (!(e2 & PTE_PRESENT)) return 0;
    if (e2 & PTE_HUGE) return 1;
    uint64_t *pt = pt_page_ptr(e2 & PTE_ADDR_MASK);
    uint64_t e3 = pt[(virt >> 12) & 0x1FF];
    return (e3 & PTE_PRESENT) ? 1 : 0;
}

/* 只读返回叶项原始标志（0 = 未映射）。交界层自检用它验证
   "高半区 MMIO 页绝不 U=1"（否则 pt_audit_app_space 会拒绝应用地址空间）。 */
uint64_t pt_get_leaf_flags(uint64_t virt) {
    uint64_t *pml4 = get_pml4();
    uint64_t e0 = pml4[(virt >> 39) & 0x1FF];
    if (!(e0 & PTE_PRESENT)) return 0;
    uint64_t *pdpt = pt_page_ptr(e0 & PTE_ADDR_MASK);
    uint64_t e1 = pdpt[(virt >> 30) & 0x1FF];
    if (!(e1 & PTE_PRESENT)) return 0;
    if (e1 & PTE_HUGE) return e1;
    uint64_t *pdt = pt_page_ptr(e1 & PTE_ADDR_MASK);
    uint64_t e2 = pdt[(virt >> 21) & 0x1FF];
    if (!(e2 & PTE_PRESENT)) return 0;
    if (e2 & PTE_HUGE) return e2;
    uint64_t *pt = pt_page_ptr(e2 & PTE_ADDR_MASK);
    return pt[(virt >> 12) & 0x1FF];
}

/* ============================================================================
 * 为 [start,end) 预备 4K 页表路径
 * ----------------------------------------------------------------------------
 * 只做"补表/拆 2MB 大页"，不写任何叶项 —— 因此即使中途失败，已有映射的
 * 可访问语义也不变（拆大页得到的是同样物理地址的 512 个 4K 叶项）。
 * 供 MAP_FIXED 在"拆旧映射之前"调用，使随后的 4K 叶项写入不会因缺表而失败。
 *
 * 返回 0 = 全部就绪；-1 = 页表页分配失败；-2 = 1GB 大页（本函数不拆）；
 * -3 = 目标是共享内核表（拒绝写）。
 * 失败时会把自己新建的空表页回收（pt_reclaim_empty），不留下半成品。
 * ==========================================================================*/
int pt_prepare_4k_range(uint64_t start, uint64_t end) {
    uint64_t va = start & ~0x1FFFFFULL;
    for (; va < end; va += 0x200000ULL) {
        uint64_t *pml4 = get_pml4();
        int pml4_idx = (int)((va >> 39) & 0x1FF);
        int pdpt_idx = (int)((va >> 30) & 0x1FF);
        int pdt_idx  = (int)((va >> 21) & 0x1FF);

        uint64_t *pdpt;
        if (!(pml4[pml4_idx] & PTE_PRESENT)) {
            uint64_t np = pt_alloc_page();
            if (!np) goto fail;
            /* 新建空表只给 P|W：表里还没有任何叶项，U=0 不会拒绝
               合法用户映射 —— 随后的 map_page_4k_impl/pt_map_4k_into 写
               用户叶时会把整条路径的 U 补上。旧代码在此硬写 U=1，等于把
               一个内核子树预先对 ring3 开放。 */
            pml4[pml4_idx] = np | PTE_PRESENT | PTE_WRITABLE;
            pdpt = pt_page_ptr(np);
        } else {
            if (pml4[pml4_idx] & PTE_SHARED) goto shared;
            pdpt = pt_page_ptr(pml4[pml4_idx]);
        }

        uint64_t *pdt;
        if (!(pdpt[pdpt_idx] & PTE_PRESENT)) {
            uint64_t np = pt_alloc_page();
            if (!np) goto fail;
            pdpt[pdpt_idx] = np | PTE_PRESENT | PTE_WRITABLE;
            pdt = pt_page_ptr(np);
        } else {
            if (pdpt[pdpt_idx] & PTE_HUGE) goto huge;
            if (pdpt[pdpt_idx] & PTE_SHARED) goto shared;
            pdt = pt_page_ptr(pdpt[pdpt_idx]);
        }

        uint64_t e = pdt[pdt_idx];
        if (e & PTE_PRESENT) {
            if (e & PTE_SHARED) goto shared;
            if (e & PTE_HUGE) {
                uint64_t np = pt_alloc_page();
                if (!np) goto fail;
                /* 拆分只改粒度：叶项继承原大页的 W/U/PAT/NX，
                   父项继承 W/U，绝不在此提升为可写/用户。 */
                uint64_t flags = pt_split_4k_flags(e);
                if (!(flags & PTE_PRESENT)) flags |= PTE_PRESENT;
                /* 【修复】2MB 大页的基址必须按 2MB 对齐掩码取。
                   原为 & ~0xFFF，只清了低 12 位，叶项基址整体偏移
                   (e & 0x1FF000)，把该 2MB 区内的后 511 个 4KB 页全部
                   映射到了错误物理地址（前 4KB 页反而落在区首之外）。 */
                uint64_t big = pt_huge2m_base(e);
                uint64_t *pt = pt_page_ptr(np);
                for (int i = 0; i < 512; i++)
                    pt[i] = (big + (uint64_t)i * 0x1000ULL) | flags;
                pdt[pdt_idx] = np | pt_split_parent_flags(e);
                /* 拆分改变了表结构：刷新 TLB，让 2MB 项不再被缓存 */
                uint64_t cr3;
                __asm__ __volatile__ ("mov %%cr3, %0" : "=r"(cr3));
                __asm__ __volatile__ ("mov %0, %%cr3" :: "r"(cr3) : "memory");
            }
            /* 已经是非大页 PT：无需动作 */
        } else {
            uint64_t np = pt_alloc_page();
            if (!np) goto fail;
            pdt[pdt_idx] = np | PTE_PRESENT | PTE_WRITABLE;
        }
    }
    return 0;

shared:
    { uint64_t v = start;
      for (; v < end; v += 0x200000ULL) pt_reclaim_empty(v);
      return -3; }
huge:
    { uint64_t v = start;
      for (; v < end; v += 0x200000ULL) pt_reclaim_empty(v);
      return -2; }
fail:
    { uint64_t v = start;
      for (; v < end; v += 0x200000ULL) pt_reclaim_empty(v);
      return -1; }
}

/* ====================  阶段1: 高半区映射(方案 B 地基) ====================
   把物理内存映射到 0xffffffff80000000+(-2GB 偏移, Linux 内核标准布局)。
   本阶段【只加映射, 不搬内核】: 内核仍跑在低半区恒等映射, 这里额外建立
   高半区视图, 验证 map_page_2m 能正确映射高半区, 为阶段2(链接脚本/引导跳转)铺路。
   VM 512MB → 256 个 2MB 页, 全落在 PDPT[510] 内, 仅需 2 个页表页。 */

#define HIGH_HALF_BASE  0xffffffff80000000ULL
#define HIGH_HALF_SIZE  0x20000000ULL   /* 512MB(VM 内存) */

void map_kernel_high_half(void) {
    for (uint64_t phys = 0; phys < HIGH_HALF_SIZE; phys += 0x200000ULL)
        map_page_2m(HIGH_HALF_BASE + phys, phys);
}

/* 验证: 低半区恒等映射(物理1MB=内核代码区) vs 高半区视图, 应读到同一内容。 */
void test_high_half(void) {
    volatile uint32_t *low  = (volatile uint32_t *)0x100000UL;
    volatile uint32_t *high = (volatile uint32_t *)(HIGH_HALF_BASE + 0x100000UL);
    printk("[高半区] 物理1MB low=%08x high=%08x %s\n",
           *low, *high, (*low == *high) ? "一致✓" : "不一致✗");
}

/* ==================== 模块总线注册 ====================
   对外只暴露"应用区范围"这一件事：地址空间模块需要它来划分镜像区。
   其余页表操作仍然是内核核心能力（驱动映射另走 驱动接口.h）。 */
#include "模块总线.h"

static long 页表_方法_应用区范围(void *参, uint32_t 参长, void *返, uint32_t 返长)
{
    (void)参; (void)参长;
    if (!返 || 返长 < sizeof(页表_范围应答)) return 总线_错_参数;
    页表_范围应答 *答 = (页表_范围应答 *)返;
    答->低 = pt_app_arena_lo();
    答->高 = pt_app_arena_hi();
    return 总线_成功;
}

static const 模块方法表项 页表_方法表[] = {
    { 页表方法_应用区范围, 0, "应用区范围", 页表_方法_应用区范围 },
};

static const 模块服务描述 页表_服务描述 = {
    0x0901u, "页表管理", 页表_方法表, (uint32_t)(sizeof(页表_方法表)/sizeof(页表_方法表[0]))
};

int 页表模块注册总线(void) { return 模块总线_注册(&页表_服务描述); }

