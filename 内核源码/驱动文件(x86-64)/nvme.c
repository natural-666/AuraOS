// ============================================================================
/* 注释规则：二字词语，四字成语，五字短语，极简明了，只述所为，不作解释。 */
// AuraOS NVMe 存储驱动 —— 全自研
// 功能: PCI 扫描 NVMe 控制器 -> Admin/I-O 队列 -> PRP 读扇区
// 提供: nvme_init() / nvme_read_sectors()
// 适配Aura调度引擎
// ============================================================================

#include <stdint.h>

/* 模块总线注册（定义在文件末尾） */
int nvme_模块注册总线(void);
#include <stddef.h>
#include <string.h>
#include "Aura内核唯一总契约头.h"

extern int pci_device_total(void);
extern struct pci_device *pci_device_at(int i);
extern void *page_alloc_contig(size_t bytes);
extern int map_page_4k(uint64_t virt, uint64_t phys);

/* ---- NVMe 寄存器(偏移) ---- */
#define NVME_CAP    0x00   /* Controller Capabilities (64-bit) */
#define NVME_CC     0x14   /* Controller Configuration */
#define NVME_CSTS   0x1C   /* Controller Status */
#define NVME_AQA    0x24   /* Admin Queue Attributes */
#define NVME_ASQ    0x28   /* Admin Submission Queue Base (64) */
#define NVME_ACQ    0x30   /* Admin Completion Queue Base (64) */

/* CC 位 */
#define NVME_CC_EN      (1u << 0)
#define NVME_CC_CSS_NVM 0
/* CSTS 位 */
#define NVME_CSTS_RDY   (1u << 0)

/* 队列深度 */
#define NVME_Q_DEPTH    16
#define NVME_Q_MASK     (NVME_Q_DEPTH - 1)

/* 命令 Dword0 OPC */
#define NVME_OPC_IDENTIFY        0x06
#define NVME_OPC_CREATE_IO_SQ    0x01
#define NVME_OPC_CREATE_IO_CQ    0x05
#define NVME_OPC_READ            0x02
#define NVME_OPC_WRITE           0x01

struct nvme_disk {
    int      valid;
    uint64_t total_sectors;   /* Identify NS 的 LBA 总数 */
    uint32_t block_size;      /* LBA 大小(字节) */
    uint32_t nsid;            /* 使用的 namespace id */
    uint32_t readonly;        /* Identify NS 的 NSATTRIB bit0 */
};

struct nvme_ctrl {
    volatile uint32_t *reg;   /* 控制器寄存器虚拟基址 */
    uint64_t asq_phys, acq_phys;
    uint32_t *asq, *acq;      /* 队列虚拟(=物理, 恒等映射) */
    uint32_t admin_head, admin_tail;
    uint64_t iosq_phys, iocq_phys;
    uint32_t *iosq, *iocq;
    uint32_t io_head, io_tail;
    uint16_t io_qid;          /* I/O 队列 id */
    uint32_t max_entries;     /* 控制器支持的最大队列项 */
    uint32_t admin_phase;     /* 完成队列 phase 位(环绕一圈才翻转) */
    uint32_t io_phase;
};

static struct nvme_ctrl g_nvme;
static struct nvme_disk g_nvme_disk;

static inline uint32_t nvme_rd(volatile uint32_t *r, uint32_t off) { return r[off/4]; }
static inline void     nvme_wr(volatile uint32_t *r, uint32_t off, uint32_t v) { r[off/4] = v; }
static inline uint32_t nvme_rd64_lo(volatile uint32_t *r, uint32_t off) { return r[off/4]; }
static inline uint32_t nvme_rd64_hi(volatile uint32_t *r, uint32_t off) { return r[off/4 + 1]; }

/* 提交一笔 admin 命令, 轮询完成, 返回状态字段 */
static int nvme_admin_cmd(struct nvme_ctrl *c, uint32_t *cmd, uint32_t *cqe_status) {
    /* 写命令到 ASQ 尾 */
    uint32_t tail = c->admin_tail & NVME_Q_MASK;
    uint32_t *dst = c->asq + tail * 16;   /* 每命令 16 DWORD */
    for (int i = 0; i < 16; i++) dst[i] = cmd[i];
    /* 推进门铃: CC 寄存器区后 0x1000 偏移起为门铃; admin SQ 门铃 = reg + 0x1000 */
    volatile uint32_t *db = (volatile uint32_t *)((uint8_t *)c->reg + 0x1000);
    c->admin_tail = (c->admin_tail + 1) & NVME_Q_MASK;
    db[0] = (c->admin_tail & NVME_Q_MASK);

    /* 轮询 ACQ 直到新的完成项(phase 翻转) */
    int guard = 0;
    while (guard++ < 100000) {
        uint32_t *cqe = c->acq + (c->admin_head & NVME_Q_MASK) * 4;
        uint32_t st = cqe[3];
        /* phase 位在 status DWORD bit16 */
        if ((st & (1u << 16)) == (c->admin_phase << 16)) {
            c->admin_head = (c->admin_head + 1) & NVME_Q_MASK;
            /* 更新 ACQ 门铃 = 新的 head */
            volatile uint32_t *cdb = (volatile uint32_t *)((uint8_t *)c->reg + 0x1000 + 4);
            cdb[0] = c->admin_head;
            /* phase 只在完成队列环绕一圈时翻转, 不是每条(原每条翻转, 第 2 条起全部超时) */
            if (c->admin_head == 0) c->admin_phase ^= 1;
            if (cqe_status) *cqe_status = st;
            return (int)(st & 0xFFFF);   /* 状态字段 */
        }
        udelay(10);
    }
    return -1;  /* 超时 */
}

/* 提交一笔 I/O 命令(读/写), 轮询 CQ */
static int nvme_io_cmd(struct nvme_ctrl *c, uint32_t *cmd) {
    uint32_t tail = c->io_tail & NVME_Q_MASK;
    uint32_t *dst = c->iosq + tail * 16;
    for (int i = 0; i < 16; i++) dst[i] = cmd[i];
    c->io_tail = (c->io_tail + 1) & NVME_Q_MASK;
    /* I/O SQ 门铃: admin 之后每个队列 8 字节; SQ id=1 门铃 = reg + 0x1000 + 1*8 */
    volatile uint32_t *sq_db = (volatile uint32_t *)((uint8_t *)c->reg + 0x1000 + (uint32_t)c->io_qid * 8);
    sq_db[0] = c->io_tail & NVME_Q_MASK;

    int guard = 0;
    while (guard++ < 100000) {
        uint32_t *cqe = c->iocq + (c->io_head & NVME_Q_MASK) * 4;
        uint32_t st = cqe[3];
        if ((st & (1u << 16)) == (c->io_phase << 16)) {
            c->io_head = (c->io_head + 1) & NVME_Q_MASK;
            volatile uint32_t *cq_db = (volatile uint32_t *)((uint8_t *)c->reg + 0x1000 + (uint32_t)c->io_qid * 8 + 4);
            cq_db[0] = c->io_head;
            /* phase 只在环绕一圈时翻转(同 admin 侧) */
            if (c->io_head == 0) c->io_phase ^= 1;
            return (int)(st & 0xFFFF);
        }
        udelay(10);
    }
    return -1;
}

/* 初始化 NVMe 控制器。
   幂等：驱动表(驱动接口与管理.c)与块层(blk_nvme_init)各会调用一次；重复初始化会把刚注册的
   队列/门铃状态清零，导致后续读全部超时（ahci.c 有过同样的教训）。 */
int nvme_init(void) {
    if (g_nvme_disk.valid && g_nvme.reg) return 0;
    memset(&g_nvme, 0, sizeof(g_nvme));
    memset(&g_nvme_disk, 0, sizeof(g_nvme_disk));
    struct nvme_ctrl *c = &g_nvme;
    c->admin_phase = 1;
    c->io_phase = 1;

    /* 1) 扫描 PCI */
    int total = pci_device_total();
    uint64_t bar0 = 0;
    uint32_t found_vid = 0, found_did = 0;
    for (int i = 0; i < total; i++) {
        struct pci_device *dev = pci_device_at(i);
        if (!dev) continue;
        if (dev->class_code == 0x01 && dev->subclass == 0x08) {  /* NVMe */
            uint32_t b0 = dev->bar[0];
            uint32_t b1 = dev->bar[1];
            if (b0 & 0x1) {  /* IO BAR */
                printk("NVMe: 控制器使用 IO BAR, 跳过\n");
                continue;
            }
            /* 仅 64 位 BAR(bit2:1=10)才拼 BAR1 高位; NVMe 的 BAR1 常是 MSI-X BAR, 盲拼得到错基址 */
            if ((b0 & 0x6) == 0x4)
                bar0 = ((uint64_t)b1 << 32) | (uint64_t)(b0 & ~0xFULL);
            else
                bar0 = (uint64_t)(b0 & ~0xFULL);
            found_vid = dev->vendor_id;
            found_did = dev->device_id;
            break;
        }
    }
    if (bar0 == 0) {
        printk("NVMe: 未找到 NVMe 控制器\n");
        return -1;
    }
    printk("NVMe: 发现控制器 vid=%x did=%x bar0=%lx\n", found_vid, found_did, (unsigned long)bar0);

    /* 2) 映射 BAR0 到高半区: 4K 页 × 16 = 64KB, 并补回 BAR 内偏移 */
    uint64_t virt = 0xFFFF830000000000ULL;
    uint64_t aligned = bar0 & ~0xFFFULL;
    uint64_t off = bar0 - aligned;
    /* 【修复】与 xHCI/AHCI 一致：任一 4K 页映射失败都拒绝初始化，
       不能带着未映射的 c->reg 继续读写控制器寄存器。 */
    for (uint64_t i = 0; i < 16; i++) {
        if (map_page_4k(virt + (i << 12), aligned + (i << 12)) != 0) {
            printk("NVMe: BAR0 映射失败(page %lu), 拒绝初始化\n",
                   (unsigned long)i);
            return -1;
        }
    }
    c->reg = (volatile uint32_t *)(virt + off);
    printk("NVMe: DBG BAR0 已映射 virt=0x%lx cc=0x%x\n", (unsigned long)virt, nvme_rd(c->reg, NVME_CC));

    /* 3) 控制器使能 */
    uint32_t cc = nvme_rd(c->reg, NVME_CC);
    if (cc & NVME_CC_EN) {
        nvme_wr(c->reg, NVME_CC, cc & ~NVME_CC_EN);
        int g = 0; while ((nvme_rd(c->reg, NVME_CSTS) & NVME_CSTS_RDY) && g++ < 1000) udelay(1000);
    }
    /* 读 CAP 取 MQES(最大队列项) */
    uint32_t cap_lo = nvme_rd64_lo(c->reg, NVME_CAP);
    uint32_t mqes = (cap_lo & 0xFFFF) + 1;   /* MQES+1 */
    c->max_entries = (mqes < NVME_Q_DEPTH) ? mqes : NVME_Q_DEPTH;

    /* 4) 分配 admin 队列 */
    c->asq = page_alloc_contig(NVME_Q_DEPTH * 64);
    c->acq = page_alloc_contig(NVME_Q_DEPTH * 16);
    if (!c->asq || !c->acq) return -1;
    c->asq_phys = AURA_DMA(c->asq);
    c->acq_phys = AURA_DMA(c->acq);
    memset(c->asq, 0, NVME_Q_DEPTH * 64);
    memset(c->acq, 0, NVME_Q_DEPTH * 16);

    /* 5) 配置 AQA + ASQ/ACQ, 使能 CC.EN */
    uint32_t aqa = ((NVME_Q_DEPTH - 1) << 16) | (NVME_Q_DEPTH - 1);
    nvme_wr(c->reg, NVME_AQA, aqa);
    nvme_wr(c->reg, NVME_ASQ, (uint32_t)c->asq_phys);
    nvme_wr(c->reg, NVME_ASQ + 4, (uint32_t)(c->asq_phys >> 32));
    nvme_wr(c->reg, NVME_ACQ, (uint32_t)c->acq_phys);
    nvme_wr(c->reg, NVME_ACQ + 4, (uint32_t)(c->acq_phys >> 32));
    cc = nvme_rd(c->reg, NVME_CC);
    cc = (cc & 0xFFFFFF00u) | NVME_CC_CSS_NVM | NVME_CC_EN;  /* 保留高位, 设 CSS=0, EN=1 */
    nvme_wr(c->reg, NVME_CC, cc);
    int g = 0; while (!(nvme_rd(c->reg, NVME_CSTS) & NVME_CSTS_RDY) && g++ < 2000) udelay(1000);
    printk("NVMe: DBG CSTS 使能后=%x g=%d\n", nvme_rd(c->reg, NVME_CSTS), g);
    if (!(nvme_rd(c->reg, NVME_CSTS) & NVME_CSTS_RDY)) {
        printk("NVMe: 控制器使能超时\n");
        return -1;
    }

    /* 6) Identify Controller -> 取 NSID 数量
       DMA 目标必须堆上连续缓冲: 栈 4KB 大概率跨物理页, 控制器按 PRP 会写坏栈 */
    uint32_t *idctl = page_alloc_contig(4096);
    if (!idctl) return -1;
    memset(idctl, 0, 4096);
    uint64_t idctl_phys = AURA_DMA(idctl);
    uint32_t cmd[16]; memset(cmd, 0, 64);
    cmd[0] = NVME_OPC_IDENTIFY;           /* OPC 在 dword0 bits7:0, 无 <<16 */
    cmd[1] = 0;                            /* NSID=0 表示 controller */
    cmd[6] = (uint32_t)(idctl_phys);
    cmd[7] = (uint32_t)(idctl_phys >> 32);
    cmd[10] = 0x00000001;                  /* CNS=1 (identify controller) */
    uint32_t st;
    int r = nvme_admin_cmd(c, cmd, &st);
    if (r != 0) { printk("NVMe: Identify Controller 失败 status=%x\n", st); return -1; }
    uint32_t nn = idctl[516 / 4];          /* NN: 支持的 namespace 数量 */
    if (nn == 0) nn = 1;
    g_nvme_disk.nsid = 1;

    /* 7) Identify Namespace(NSID=1) -> 取总 LBA */
    uint32_t *idns = page_alloc_contig(4096);
    if (!idns) return -1;
    memset(idns, 0, 4096);
    uint64_t idns_phys = AURA_DMA(idns);
    memset(cmd, 0, 64);
    cmd[0] = NVME_OPC_IDENTIFY;
    cmd[1] = g_nvme_disk.nsid;             /* NSID */
    cmd[6] = (uint32_t)idns_phys;
    cmd[7] = (uint32_t)(idns_phys >> 32);
    cmd[10] = 0x00000000;                  /* CNS=0 (identify namespace) */
    r = nvme_admin_cmd(c, cmd, &st);
    if (r != 0) { printk("NVMe: Identify Namespace 失败 status=%x\n", st); return -1; }
    /* NSZE 在偏移 0(8 字节); FLBAS 在字节 26; LBAF 条目 LBADS 在 bits23:16, 块大小=2^LBADS */
    uint64_t nsze = (uint64_t)idns[0] | ((uint64_t)idns[1] << 32);
    uint8_t flbas = (uint8_t)((idns[24 / 4] >> 16) & 0xF);          /* 字节 26 = dword6 高半 */
    uint32_t lbaf = idns[128 / 4 + flbas];
    uint8_t ds = (uint8_t)((lbaf >> 16) & 0xFF);                    /* LBADS bits23:16 */
    g_nvme_disk.block_size = (ds == 0) ? 512 : (1u << ds);
    g_nvme_disk.total_sectors = nsze;
    /* NSATTRIB 在字节偏移 24（16 位），bit0 = 只读。
       只读 namespace 上绝不能申报写能力，否则块层会把写"成功"掉。 */
    g_nvme_disk.readonly = (uint32_t)(idns[24 / 4] & 1u);

    /* 8) 创建 I/O 完成队列(CQ id=1) */
    c->iocq = page_alloc_contig(NVME_Q_DEPTH * 16);
    c->iosq = page_alloc_contig(NVME_Q_DEPTH * 64);
    if (!c->iocq || !c->iosq) return -1;
    c->iocq_phys = AURA_DMA(c->iocq);
    c->iosq_phys = AURA_DMA(c->iosq);
    memset(c->iosq, 0, NVME_Q_DEPTH * 64);
    memset(c->iocq, 0, NVME_Q_DEPTH * 16);
    c->io_qid = 1;

    memset(cmd, 0, 64);
    cmd[0] = NVME_OPC_CREATE_IO_CQ;
    cmd[1] = c->io_qid;                    /* QID */
    cmd[6] = (uint32_t)c->iocq_phys;
    cmd[7] = (uint32_t)(c->iocq_phys >> 32);
    /* dword10: bits15:0=QSIZE-1, bit16=PC; dword11: bits15:0=CQID */
    cmd[10] = (uint32_t)(NVME_Q_DEPTH - 1) | (1u << 16);
    cmd[11] = c->io_qid;
    r = nvme_admin_cmd(c, cmd, &st);
    if (r != 0) { printk("NVMe: Create I/O CQ 失败 status=%x\n", st); return -1; }

    /* 9) 创建 I/O 提交队列(SQ id=1, 关联到 CQ=1) */
    memset(cmd, 0, 64);
    cmd[0] = NVME_OPC_CREATE_IO_SQ;
    cmd[1] = c->io_qid;
    cmd[6] = (uint32_t)c->iosq_phys;
    cmd[7] = (uint32_t)(c->iosq_phys >> 32);
    cmd[10] = (uint32_t)(NVME_Q_DEPTH - 1) | (1u << 16);   /* QSIZE-1, PC=1 */
    cmd[11] = c->io_qid;                                   /* 关联 CQID */
    r = nvme_admin_cmd(c, cmd, &st);
    if (r != 0) { printk("NVMe: Create I/O SQ 失败 status=%x\n", st); return -1; }

    g_nvme_disk.valid = 1;
    printk("NVMe: 初始化完成, 磁盘 NSID=%u 总扇区=%llu 块大小=%u\n",
           g_nvme_disk.nsid, (unsigned long long)nsze, g_nvme_disk.block_size);
    return 0;
}

/* 单笔最多几个逻辑块：PRP1+PRP2 只覆盖 2 页(8KB)，超过会写到未声明的物理页。
   512B 块 -> 16 块；4KB 块 -> 2 块。块层要求的大读由上层循环分批完成。 */
static uint32_t nvme_chunk_blocks(void) {
    uint32_t bs = g_nvme_disk.block_size ? g_nvme_disk.block_size : 512;
    uint32_t n = 8192u / bs;
    if (n == 0) n = 1;
    if (n > 16) n = 16;                 /* 命令队列深度上限 */
    return n;
}

/* 单笔读：调用方保证 count <= nvme_chunk_blocks() */
static int nvme_read_chunk(uint64_t lba, uint32_t count, void *buf) {
    static void *rd_buf;                       /* 复用缓冲(page_alloc_contig 无 free) */
    if (!rd_buf) { rd_buf = page_alloc_contig(8192); if (!rd_buf) return -1; }
    struct nvme_ctrl *c = &g_nvme;

    size_t bytes = (size_t)count * g_nvme_disk.block_size;
    uint64_t dma_phys = AURA_DMA(rd_buf);

    uint32_t cmd[16]; memset(cmd, 0, 64);
    cmd[0] = NVME_OPC_READ;                 /* OPC 在 bits7:0; SQ 由门铃号决定, 不拼 qid */
    cmd[1] = g_nvme_disk.nsid;
    cmd[2] = (uint32_t)(lba & 0xFFFFFFFF);
    cmd[3] = (uint32_t)(lba >> 32);
    cmd[6] = (uint32_t)dma_phys;            /* PRP1: 第 1 页 */
    cmd[7] = (uint32_t)(dma_phys >> 32);
    if (bytes > 4096) {                     /* PRP2: 第 2 页(缓冲连续, 直接 +4096) */
        cmd[8] = (uint32_t)(dma_phys + 4096);
        cmd[9] = (uint32_t)((dma_phys + 4096) >> 32);
    }
    cmd[12] = count - 1;                    /* NLB = 块数-1, 高 16 位保留不写脏 */

    int r = nvme_io_cmd(c, cmd);
    if (r != 0) {
        printk("NVMe: 读 LBA=%llu 失败 status=%x\n", (unsigned long long)lba, r);
        return -1;
    }
    memcpy(buf, rd_buf, bytes);
    return 0;
}

/* 读扇区: lba 起始, count 个逻辑块, 写入 buf(虚拟地址)。
   块层(FAT)一次可能要求读几十上百扇区 —— 原实现硬性限制 count<=16 直接返回 -1,
   表现为"根目录读得到、FAT 表一大就挂载失败"。现按 2 页上限自动分批。 */
int nvme_read_sectors(uint64_t lba, uint32_t count, void *buf) {
    if (!g_nvme_disk.valid || !buf) return -1;
    if (count == 0) return -1;
    if (g_nvme_disk.total_sectors) {
        if (lba >= g_nvme_disk.total_sectors) return -1;
        if ((uint64_t)count > g_nvme_disk.total_sectors - lba) return -1;  /* 回绕安全 */
    }
    uint32_t max = nvme_chunk_blocks();
    uint8_t *out = (uint8_t *)buf;
    while (count) {
        uint32_t n = (count > max) ? max : count;
        int r = nvme_read_chunk(lba, n, out);
        if (r != 0) return r;
        lba += n;
        out += (size_t)n * g_nvme_disk.block_size;
        count -= n;
    }
    return 0;
}

/* 单笔写：调用方保证 count <= nvme_chunk_blocks() */
static int nvme_write_chunk(uint64_t lba, uint32_t count, const void *buf) {
    static void *wr_buf;                       /* 复用暂存缓冲(设备写走 PRP, 需连续物理) */
    if (!wr_buf) { wr_buf = page_alloc_contig(8192); if (!wr_buf) return -1; }
    struct nvme_ctrl *c = &g_nvme;

    size_t bytes = (size_t)count * g_nvme_disk.block_size;
    memcpy(wr_buf, buf, bytes);
    uint64_t dma_phys = AURA_DMA(wr_buf);

    uint32_t cmd[16]; memset(cmd, 0, 64);
    cmd[0] = NVME_OPC_WRITE;
    cmd[1] = g_nvme_disk.nsid;
    cmd[2] = (uint32_t)(lba & 0xFFFFFFFF);
    cmd[3] = (uint32_t)(lba >> 32);
    cmd[6] = (uint32_t)dma_phys;
    cmd[7] = (uint32_t)(dma_phys >> 32);
    if (bytes > 4096) {
        cmd[8] = (uint32_t)(dma_phys + 4096);
        cmd[9] = (uint32_t)((dma_phys + 4096) >> 32);
    }
    cmd[12] = count - 1;

    int r = nvme_io_cmd(c, cmd);
    if (r != 0) {
        printk("NVMe: 写 LBA=%llu 失败 status=%x\n", (unsigned long long)lba, r);
        return -1;
    }
    return 0;
}

/* 写扇区：与读同样按 2 页上限分批。
   没有写能力时块层只能挂只读文件系统 —— 补上它，NVMe 盘才真正"能用"。 */
int nvme_write_sectors(uint64_t lba, uint32_t count, const void *buf) {
    if (!g_nvme_disk.valid || !buf) return -1;
    if (g_nvme_disk.readonly) return -1;          /* 盘自报只读(identify NSATTRIB) */
    if (count == 0) return -1;
    if (g_nvme_disk.total_sectors) {
        if (lba >= g_nvme_disk.total_sectors) return -1;
        if ((uint64_t)count > g_nvme_disk.total_sectors - lba) return -1;
    }
    uint32_t max = nvme_chunk_blocks();
    const uint8_t *in = (const uint8_t *)buf;
    while (count) {
        uint32_t n = (count > max) ? max : count;
        int r = nvme_write_chunk(lba, n, in);
        if (r != 0) return r;
        lba += n;
        in  += (size_t)n * g_nvme_disk.block_size;
        count -= n;
    }
    return 0;
}

/* 供块层查询容量与块大小（块设备层.c 的 blk_nvme_init 使用）。
   控制器就绪 ≠ 有盘: 未初始化/未识别出 namespace 时返回 0，让调用方如实上报失败。 */
uint64_t nvme_disk_sectors(void) {
    return g_nvme_disk.valid ? g_nvme_disk.total_sectors : 0;
}

uint32_t nvme_disk_block_size(void) {
    return g_nvme_disk.block_size ? g_nvme_disk.block_size : 512;
}

/* 1 = 盘自报只读（块层据此不申报写能力） */
uint32_t nvme_disk_readonly(void) {
    return g_nvme_disk.readonly;
}

/* ==================== 模块总线注册 ====================
   把 NVMe 的四种操作装进一个"统一入口"方法，块设备层不再按名调用
   nvme_init/read/write/sectors，而是走总线（未注册时回退直接调用）。 */
#include "模块总线.h"

static long nvme_方法_统一入口(void *参, uint32_t 参长, void *返, uint32_t 返长)
{
    if (!参 || 参长 < sizeof(块操作请求) || !返 || 返长 < sizeof(块操作应答))
        return 总线_错_参数;
    块操作请求 *问 = (块操作请求 *)参;
    块操作应答 *答 = (块操作应答 *)返;
    答->结果 = 0; 答->值 = 0;
    switch (问->操作) {
    case 块操作_初始化: 答->结果 = nvme_init(); break;
    case 块操作_读:     答->结果 = nvme_read_sectors(问->起始扇区, 问->扇区数, 问->缓冲); break;
    case 块操作_写:     答->结果 = nvme_write_sectors(问->起始扇区, 问->扇区数, 问->缓冲); break;
    case 块操作_容量:   答->值 = nvme_disk_sectors(); break;
    case 块操作_块大小: 答->值 = nvme_disk_block_size(); break;
    case 块操作_只读:   答->值 = nvme_disk_readonly(); break;
    default: return 总线_错_参数;
    }
    return 总线_成功;
}

static const 模块方法表项 nvme_方法表[] = {
    { 块操作方法_统一入口, 0, "块操作", nvme_方法_统一入口 },
};

static const 模块服务描述 nvme_服务描述 = {
    0x0502u, "NVMe驱动", nvme_方法表,
    (uint32_t)(sizeof(nvme_方法表)/sizeof(nvme_方法表[0]))
};

int nvme_模块注册总线(void)
{
    /* 顺便把自己登记进驱动管理器的运行时表：管理器不再点名 nvme_init。
       类别 5 = DRIVER_STORAGE，优先级 61（与原内置表一致）。 */
    extern int 驱动_自注册(const char *, int (*)(void), uint32_t, uint32_t, int);
    (void)驱动_自注册("NVMe控制器", nvme_init, 5u, 61u, 0);
    return 模块总线_注册(&nvme_服务描述);
}

