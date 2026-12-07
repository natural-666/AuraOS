/* ============================================================================
 * 用户态驱动支持 *
 * 内核只保留"发资源"的能力，设备逻辑搬到用户态进程：
 *   · 驱动_映射MMIO  → 把设备寄存器窗映射进【驱动自己的页表】(UC 属性)
 *   · 驱动_申请DMA   → 连续物理 + 映射，给出物理地址供设备写描述符
 *   · 驱动_枚举设备  → 驱动据此发现自己的设备（不自带 PCI 扫描）
 *   · 中断投递（绑定/等待）→ 先留接口，等端口层落地后实现
 *
 * 为什么这里是"内核代码"：它做的是页表与物理内存分配，属于内核能力，
 * 不能由驱动自己完成。驱动进程只拿到结果（VA/PA），拿不到内核数据结构。
 * ========================================================================== */
#include "驱动接口.h"
#include <stdint.h>
#include <stddef.h>

extern int      pt_map_4k_in(uint64_t pml4_phys, uint64_t virt, uint64_t phys,
                             int user, int 设备属性);
extern uint64_t aura_prog_mm_root(void);
extern void    *page_alloc_contig(size_t bytes);
extern uint64_t 平台_取微秒(void);

/* MMIO 虚拟地址区：0x50000000 起，避开应用镜像/栈/堆(都 < 0x10000000)。
   每次映射向上占用；驱动退出时按进程回收整张页表，不需要精细回收。 */
#define MMIO虚拟基址   0x50000000ULL
#define MMIO虚拟上限   0x60000000ULL
static uint64_t g_mmio_next = MMIO虚拟基址;

static uint64_t 对齐页(uint64_t v) { return (v + 0xFFFULL) & ~0xFFFULL; }

uint64_t 驱动_映射MMIO(uint64_t 物理基址, uint64_t 长度)
{
    if (!物理基址 || !长度) return 0;
    uint64_t pml4 = aura_prog_mm_root();
    if (!pml4) return 0;                       /* 调用者不在用户态应用上下文 */
    uint64_t 页数 = (对齐页(长度)) >> 12;
    uint64_t va = 对齐页(g_mmio_next);
    if (va + (页数 << 12) > MMIO虚拟上限) return 0;

    for (uint64_t i = 0; i < 页数; i++) {
        uint64_t v = va + (i << 12);
        uint64_t p = (物理基址 & ~0xFFFULL) + (i << 12);
        if (pt_map_4k_in(pml4, v, p, 1, 1) != 0) {   /* user=1, UC=1 */
            /* 映射失败：不回滚已映射页（驱动会整体退出，进程地址空间被回收） */
            return 0;
        }
    }
    g_mmio_next = va + (页数 << 12);
    return va;
}

int 驱动_解除MMIO(uint64_t 用户地址, uint64_t 长度)
{
    /* 驱动退出时会销毁整张页表，这里只做参数校验返回成功，
       避免驱动为了清理再写一套反向页表操作。 */
    if (!用户地址 || !长度) return 驱动_错_参数;
    return 驱动_成功;
}

int 驱动_申请DMA(uint64_t 长度, 驱动DMA *出)
{
    if (!长度 || !出) return 驱动_错_参数;
    uint64_t pml4 = aura_prog_mm_root();
    if (!pml4) return 驱动_错_无权限;
    uint64_t 需要 = 对齐页(长度);
    void *p = page_alloc_contig((size_t)需要);
    if (!p) return 驱动_错_无空间;
    uint64_t phys = (uint64_t)(uintptr_t)p;    /* 连续分配器返回恒等映射地址 */
    uint64_t va = 对齐页(g_mmio_next);
    if (va + 需要 > MMIO虚拟上限) return 驱动_错_无空间;
    for (uint64_t off = 0; off < 需要; off += 0x1000) {
        if (pt_map_4k_in(pml4, va + off, phys + off, 1, 0) != 0)   /* 可缓存 */
            return 驱动_错_无空间;
    }
    g_mmio_next = va + 需要;
    出->用户地址 = va;
    出->物理地址 = phys;
    出->长度     = 需要;
    return 驱动_成功;
}

int 驱动_释放DMA(const 驱动DMA *缓冲)
{
    /* 页本身由进程退出统一回收；这里明确不释放，避免驱动拿到悬空物理页。
       （真正的释放需要"分配记录表"，留到端口层一起做。） */
    (void)缓冲;
    return 驱动_成功;
}

/* ---------------- 设备枚举 ---------------- */
struct pci_device_布局 {          /* 与内核 pci_device 字段顺序一致的前缀 */
    uint16_t vendor_id, device_id, command, status;
    uint8_t  revision, prog_if, subclass, class_code;
    uint8_t  cache_line_size, latency_timer, header_type, bist;
    uint32_t bar[6];
    uint8_t  bus, slot, func;
};
extern int pci_device_total(void);
extern struct pci_device_布局 *pci_device_at(int);

int 驱动_枚举设备(uint8_t 类代码, uint8_t 子类, 驱动设备信息 *出, int 最大数)
{
    if (!出 || 最大数 <= 0) return 驱动_错_参数;
    int 找到 = 0;
    int 总数 = pci_device_total();
    for (int i = 0; i < 总数 && 找到 < 最大数; i++) {
        struct pci_device_布局 *d = pci_device_at(i);
        if (!d) continue;
        if (类代码 != 0xFF && d->class_code != 类代码) continue;
        if (子类   != 0xFF && d->subclass   != 子类)   continue;
        驱动设备信息 *o = &出[找到++];
        o->厂商标识 = d->vendor_id;
        o->设备标识 = d->device_id;
        o->总线 = d->bus; o->槽 = d->slot; o->功能 = d->func;
        o->类代码 = d->class_code; o->子类 = d->subclass; o->接口 = d->prog_if;
        for (int b = 0; b < 6; b++) {
            uint32_t v = d->bar[b];
            if (v & 1u) { o->寄存器基址[b] = v & ~3u; o->寄存器长度[b] = 4; continue; }
            o->寄存器基址[b] = (uint64_t)(v & ~0xFULL);
            o->寄存器长度[b] = 0;     /* 长度需读 BAR 的"全 1 回读"，留待后续 */
        }
        o->中断号 = 0;
    }
    return 找到;
}

/* ---------------- 中断投递：接口先留，等端口层 ---------------- */
int 驱动_绑定中断(uint32_t 中断号, uint32_t 端口号)
{
    (void)中断号; (void)端口号;
    return 驱动_错_无权限;    /* 端口层未落地；驱动可先轮询 */
}

int 驱动_等待中断(uint32_t 中断号, uint64_t 超时微秒)
{
    (void)中断号; (void)超时微秒;
    return 驱动_错_无权限;
}

int 驱动_申请端口(uint16_t 起始端口, uint16_t 端口数量)
{
    (void)起始端口; (void)端口数量;
    return 驱动_错_无权限;    /* 需要 TSS I/O 位图，下一步实现 */
}
