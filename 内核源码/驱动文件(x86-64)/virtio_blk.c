// ============================================================================
/* 注释规则：二字词语，四字成语，五字短语，极简明了，只述所为，不作解释。 */
// AuraOS virtio-blk 驱动 —— 全自研（legacy 接口）
// 功能: PCI 扫描 -> IO 寄存器 -> 特性协商 -> split virtqueue -> 扇区读写
// 提供: virtio_blk_init() / virtio_blk_read_sectors() / virtio_blk_write_sectors()
// 说明: 只走 legacy (0.9.5) 接口 —— transitional 设备同时提供 IO BAR 与
//       现代 capability，legacy 路径寄存器语义简单、无需解析 PCI capability。
//       现代独占设备(无 IO BAR)如实返回 -1，交给块层回退 NVMe/AHCI。
// 适配Aura调度引擎
// ============================================================================

#include <stdint.h>

/* 模块总线注册（定义在文件末尾） */
int virtio_blk_模块注册总线(void);
#include <stddef.h>
#include <string.h>
#include "Aura内核唯一总契约头.h"

extern int pci_device_total(void);
extern struct pci_device *pci_device_at(int i);
extern void *page_alloc_contig(size_t bytes);
extern uint64_t aura_virt_to_phys(const void *virt);
extern void udelay(uint32_t us);

/* ---- legacy virtio PCI 寄存器（IO BAR0 内的偏移） ---- */
#define VIRTIO_PCI_HOST_FEATURES  0x00
#define VIRTIO_PCI_GUEST_FEATURES 0x04
#define VIRTIO_PCI_QUEUE_PFN      0x08
#define VIRTIO_PCI_QUEUE_SIZE     0x0C
#define VIRTIO_PCI_QUEUE_SEL      0x0E
#define VIRTIO_PCI_QUEUE_NOTIFY   0x10
#define VIRTIO_PCI_STATUS         0x12
#define VIRTIO_PCI_ISR            0x13
#define VIRTIO_PCI_DEV_CFG        0x14   /* blk: capacity(u64, 512B 单位) */

#define VIRTIO_STATUS_ACK       0x01
#define VIRTIO_STATUS_DRIVER    0x02
#define VIRTIO_STATUS_DRIVER_OK 0x04
#define VIRTIO_STATUS_FEAT_OK   0x08

#define VRING_MAX      256
#define VB_SECT_MAX    16                /* 单笔 16 扇区 = 8KB = 2 页 */
#define VB_BOUNCE      (VB_SECT_MAX * 512)

/* 描述符标志 */
#define VDESC_F_NEXT   1
#define VDESC_F_WRITE  2

struct vb_req_hdr {                      /* blk 请求头，16 字节 */
    uint32_t type;                       /* 0=IN(读) 1=OUT(写) */
    uint32_t reserved;
    uint64_t sector;
};

static struct {
    uint16_t  io;
    int       valid;
    uint64_t  capacity;                  /* 512B 扇区总数 */
    uint16_t  qsize;
    uint16_t *desc;                      /* 描述符表(每项 16B，按 16B 手工寻址) */
    uint16_t *avail;                     /* flags(2) idx(2) ring[](2*n) */
    uint16_t *used;                      /* flags(2) idx(2) elem[](8*n) */
    uint8_t  *req;                       /* hdr(16) + status(1)，同页连续 */
    uint8_t  *bounce;                    /* 数据暂存，物理连续 */
    uint16_t  last_used;
} g_vb;

/* ---- 端口 IO ---- */
static inline void vb_outb(uint16_t p, uint8_t v) {
    __asm__ __volatile__("outb %0, %1" :: "a"(v), "Nd"(p));
}
static inline uint8_t vb_inb(uint16_t p) {
    uint8_t v; __asm__ __volatile__("inb %1, %0" : "=a"(v) : "Nd"(p)); return v;
}
static inline void vb_outw(uint16_t p, uint16_t v) {
    __asm__ __volatile__("outw %0, %1" :: "a"(v), "Nd"(p));
}
static inline uint16_t vb_inw(uint16_t p) {
    uint16_t v; __asm__ __volatile__("inw %1, %0" : "=a"(v) : "Nd"(p)); return v;
}
static inline void vb_outl(uint16_t p, uint32_t v) {
    __asm__ __volatile__("outl %0, %1" :: "a"(v), "Nd"(p));
}
static inline uint32_t vb_inl(uint16_t p) {
    uint32_t v; __asm__ __volatile__("inl %1, %0" : "=a"(v) : "Nd"(p)); return v;
}

/* 描述符第 i 项的第 f 个 16 位字（避免依赖结构体对齐/尺寸） */
static inline uint16_t *vb_desc_w(int i, int f) { return g_vb.desc + i * 8 + f; }
static inline void vb_desc_set(int i, uint64_t addr, uint32_t len, uint16_t flags, uint16_t next) {
    uint16_t *w = vb_desc_w(i, 0);
    w[0] = (uint16_t)(addr & 0xFFFF);
    w[1] = (uint16_t)(addr >> 16);
    w[2] = (uint16_t)(addr >> 32);
    w[3] = (uint16_t)(addr >> 48);
    w[4] = (uint16_t)(len & 0xFFFF);
    w[5] = (uint16_t)(len >> 16);
    w[6] = flags;
    w[7] = next;
}

/* 单笔传输（串行、轮询完成）。is_write=1 写盘，0 读盘。 */
static int vb_xfer(uint64_t lba, uint32_t count, void *buf, int is_write) {
    if (!g_vb.valid || !count || count > VB_SECT_MAX) return -1;
    if (g_vb.capacity && lba + count > g_vb.capacity) return -1;

    struct vb_req_hdr *h = (struct vb_req_hdr *)g_vb.req;
    h->type     = is_write ? 1u : 0u;
    h->reserved = 0;
    h->sector   = lba;
    uint8_t *status = g_vb.req + 16;
    *status = 0xFF;

    size_t bytes = (size_t)count * 512;
    if (is_write) memcpy(g_vb.bounce, buf, bytes);

    uint64_t hdr_phys = aura_virt_to_phys(g_vb.req);
    uint64_t buf_phys = aura_virt_to_phys(g_vb.bounce);

    vb_desc_set(0, hdr_phys, 16, VDESC_F_NEXT, 1);
    vb_desc_set(1, buf_phys, (uint32_t)bytes,
                (uint16_t)(VDESC_F_NEXT | (is_write ? 0 : VDESC_F_WRITE)), 2);
    vb_desc_set(2, hdr_phys + 16, 1, VDESC_F_WRITE, 0);

    /* avail: flags[0] idx[1] ring[2 + idx%qsize] */
    uint16_t ai = g_vb.avail[1];
    g_vb.avail[2 + (uint16_t)(ai % g_vb.qsize)] = 0;   /* 链头 = desc[0] */
    __sync_synchronize();
    g_vb.avail[1] = (uint16_t)(ai + 1);

    vb_outw(g_vb.io + VIRTIO_PCI_QUEUE_NOTIFY, 0);

    /* 轮询 used.idx（单笔串行，相等比较即可） */
    uint16_t want = (uint16_t)(g_vb.last_used + 1);
    int guard = 0;
    while (g_vb.used[1] != want) {
        if (++guard > 200000) {                 /* 约 2 秒 */
            printk("virtio-blk: 请求超时 lba=%llu\n", (unsigned long long)lba);
            return -1;
        }
        udelay(10);
    }
    g_vb.last_used = want;

    if (*status != 0) {                         /* 1=IOERR 2=UNSUPP */
        printk("virtio-blk: 设备报错 status=%u lba=%llu\n",
               (unsigned)*status, (unsigned long long)lba);
        return -1;
    }
    if (!is_write) memcpy(buf, g_vb.bounce, bytes);
    return 0;
}

/* 初始化：探测 transitional 设备 → legacy 协商 → 队列 → 容量 */
int virtio_blk_init(void) {
    memset(&g_vb, 0, sizeof(g_vb));

    int total = pci_device_total();
    uint16_t io = 0;
    uint32_t did = 0;
    for (int i = 0; i < total; i++) {
        struct pci_device *dev = pci_device_at(i);
        if (!dev) continue;
        if (dev->vendor_id != 0x1AF4) continue;         /* Red Hat / virtio */
        if (dev->device_id != 0x1001 && dev->device_id != 0x1042) continue;
        uint32_t b0 = dev->bar[0];
        if (!(b0 & 0x1)) continue;                      /* 无 IO BAR ⇒ 现代独占，跳过 */
        io  = (uint16_t)(b0 & ~0x3u);
        did = dev->device_id;
        break;
    }
    if (!io) return -1;                                 /* 无设备：静默交由后续后端 */

    /* 复位：写 0 后等待设备自清 */
    vb_outb(io + VIRTIO_PCI_STATUS, 0);
    for (int i = 0; i < 1000 && vb_inb(io + VIRTIO_PCI_STATUS) != 0; i++) udelay(100);

    vb_outb(io + VIRTIO_PCI_STATUS, VIRTIO_STATUS_ACK | VIRTIO_STATUS_DRIVER);
    vb_outl(io + VIRTIO_PCI_GUEST_FEATURES, 0);         /* 不协商任何可选特性 */
    vb_outb(io + VIRTIO_PCI_STATUS,
            VIRTIO_STATUS_ACK | VIRTIO_STATUS_DRIVER | VIRTIO_STATUS_FEAT_OK);
    if (!(vb_inb(io + VIRTIO_PCI_STATUS) & VIRTIO_STATUS_FEAT_OK)) {
        printk("virtio-blk: 特性协商失败\n");
        return -1;
    }

    vb_outw(io + VIRTIO_PCI_QUEUE_SEL, 0);
    uint16_t qsz = vb_inw(io + VIRTIO_PCI_QUEUE_SIZE);
    if (qsz < 3 || qsz > VRING_MAX) {
        printk("virtio-blk: 队列深度不支持 %u\n", (unsigned)qsz);
        return -1;
    }

    /* 队列布局必须与设备一致：desc -> avail -> used(页对齐) */
    uint32_t desc_bytes  = 16u  * qsz;
    uint32_t avail_bytes = 6u   + 2u * qsz;
    uint32_t used_off    = (desc_bytes + avail_bytes + 4095u) & ~4095u;
    uint32_t ring_bytes  = used_off + 6u + 8u * qsz;

    uint8_t *ring = page_alloc_contig(ring_bytes);
    if (!ring) { printk("virtio-blk: 队列内存不足\n"); return -1; }
    memset(ring, 0, ring_bytes);

    g_vb.desc  = (uint16_t *)ring;
    g_vb.avail = (uint16_t *)(ring + desc_bytes);
    g_vb.used  = (uint16_t *)(ring + used_off);
    g_vb.qsize = qsz;
    vb_outl(io + VIRTIO_PCI_QUEUE_PFN, (uint32_t)(aura_virt_to_phys(ring) >> 12));

    g_vb.req    = page_alloc_contig(4096);
    g_vb.bounce = page_alloc_contig(VB_BOUNCE);
    if (!g_vb.req || !g_vb.bounce) { printk("virtio-blk: 缓冲分配失败\n"); return -1; }
    memset(g_vb.req, 0, 4096);
    memset(g_vb.bounce, 0, VB_BOUNCE);

    vb_outb(io + VIRTIO_PCI_STATUS,
            VIRTIO_STATUS_ACK | VIRTIO_STATUS_DRIVER |
            VIRTIO_STATUS_FEAT_OK | VIRTIO_STATUS_DRIVER_OK);

    uint32_t lo = vb_inl(io + VIRTIO_PCI_DEV_CFG);
    uint32_t hi = vb_inl(io + VIRTIO_PCI_DEV_CFG + 4);
    g_vb.capacity = (uint64_t)lo | ((uint64_t)hi << 32);
    g_vb.io    = io;
    g_vb.valid = g_vb.capacity ? 1 : 0;

    if (!g_vb.valid) { printk("virtio-blk: 容量为 0\n"); return -1; }
    printk("virtio-blk: did=0x%x io=0x%x qsize=%u 容量=%llu 扇区(512B)\n",
           (unsigned)did, (unsigned)io, (unsigned)qsz,
           (unsigned long long)g_vb.capacity);
    return 0;
}

uint64_t virtio_blk_sectors(void) {
    return g_vb.valid ? g_vb.capacity : 0;
}

/* 读扇区：按单笔 16 扇区上限自动分批（块层一次可能要求上百扇区） */
int virtio_blk_read_sectors(uint64_t lba, uint32_t count, void *buf) {
    if (!g_vb.valid || !buf) return -1;
    uint8_t *out = (uint8_t *)buf;
    while (count) {
        uint32_t n = (count > VB_SECT_MAX) ? VB_SECT_MAX : count;
        if (vb_xfer(lba, n, out, 0) != 0) return -1;
        lba += n;
        out += (size_t)n * 512;
        count -= n;
    }
    return 0;
}

int virtio_blk_write_sectors(uint64_t lba, uint32_t count, const void *buf) {
    if (!g_vb.valid || !buf) return -1;
    const uint8_t *in = (const uint8_t *)buf;
    while (count) {
        uint32_t n = (count > VB_SECT_MAX) ? VB_SECT_MAX : count;
        if (vb_xfer(lba, n, (void *)in, 1) != 0) return -1;
        lba += n;
        in  += (size_t)n * 512;
        count -= n;
    }
    return 0;
}

/* ==================== 模块总线注册 ====================
   与 NVMe 同一形状：一个"统一入口"方法装下 初始化/读/写/容量。
   块设备层不再按名调用本驱动。 */
#include "模块总线.h"

static long vblk_方法_统一入口(void *参, uint32_t 参长, void *返, uint32_t 返长)
{
    if (!参 || 参长 < sizeof(块操作请求) || !返 || 返长 < sizeof(块操作应答))
        return 总线_错_参数;
    块操作请求 *问 = (块操作请求 *)参;
    块操作应答 *答 = (块操作应答 *)返;
    答->结果 = 0; 答->值 = 0;
    switch (问->操作) {
    case 块操作_初始化: 答->结果 = virtio_blk_init(); break;
    case 块操作_读:     答->结果 = virtio_blk_read_sectors(问->起始扇区, 问->扇区数, 问->缓冲); break;
    case 块操作_写:     答->结果 = virtio_blk_write_sectors(问->起始扇区, 问->扇区数, 问->缓冲); break;
    case 块操作_容量:   答->值 = virtio_blk_sectors(); break;
    case 块操作_块大小: 答->值 = 512; break;          /* virtio-blk 固定 512B 逻辑扇区 */
    case 块操作_只读:   答->值 = 0; break;
    default: return 总线_错_参数;
    }
    return 总线_成功;
}

static const 模块方法表项 vblk_方法表[] = {
    { 块操作方法_统一入口, 0, "块操作", vblk_方法_统一入口 },
};

static const 模块服务描述 vblk_服务描述 = {
    0x0503u, "virtio-blk驱动", vblk_方法表,
    (uint32_t)(sizeof(vblk_方法表)/sizeof(vblk_方法表[0]))
};

int virtio_blk_模块注册总线(void) { return 模块总线_注册(&vblk_服务描述); }

