// ============================================================================
/* 注释规则：二字词语，四字成语，五字短语，极简明了，只述所为，不作解释。 */
// AuraOS AHCI(SATA) 存储驱动 —— 全自研
// 功能: PCI 扫描 AHCI 控制器 -> 端口枚举 -> DMA 读扇区
// 提供: ahci_init() / ahci_read_sectors()
// 适配Aura调度引擎
// ============================================================================

#include <stdint.h>
#include <stddef.h>
#include <string.h>
#include "Aura内核唯一总契约头.h"

/* ---- 外部依赖(与 usb_xhci.c 一致的接口) ---- */
extern int pci_device_total(void);
extern struct pci_device *pci_device_at(int i);
extern void *page_alloc_contig(size_t bytes);
extern int map_page_4k(uint64_t virt, uint64_t phys);

/* ---- 全局寄存器(GHC)偏移 ---- */
#define AHCI_HOST_CAP       0x00   /* HBA Capabilities */
#define AHCI_HOST_GHC       0x04   /* Global Host Control */
#define AHCI_HOST_IS        0x08   /* Global Interrupt Status */
#define AHCI_HOST_PI        0x0C   /* Ports Implemented */
#define AHCI_HOST_VS        0x10   /* Version */
#define AHCI_HOST_CAP2      0x24
#define AHCI_HOST_BOHC      0x28   /* BIOS/OS Handoff Control and Status */

/* BOHC 位: 固件占有(BOS) / OS 占有(OOS) / 固件忙(BB) */
#define BOHC_BOS  (1u << 0)
#define BOHC_OOS  (1u << 1)
#define BOHC_BB   (1u << 2)

/* GHC 位 */
#define GHC_AHCI_ENABLE  (1u << 31)
#define GHC_RESET       (1u << 0)
#define GHC_IE          (1u << 1)

/* ---- 端口寄存器(偏移 = 0x100 + port*0x80) ---- */
#define PORT_BASE(port)     (0x100u + (uint32_t)(port) * 0x80u)
#define PORT_CLB(port)      (PORT_BASE(port) + 0x00)  /* Command List Base */
#define PORT_CLBU(port)     (PORT_BASE(port) + 0x04)
#define PORT_FB(port)       (PORT_BASE(port) + 0x08)  /* FIS Base */
#define PORT_FBU(port)      (PORT_BASE(port) + 0x0C)
#define PORT_IS(port)       (PORT_BASE(port) + 0x10)  /* Interrupt Status */
#define PORT_IE(port)       (PORT_BASE(port) + 0x14)
#define PORT_CMD(port)      (PORT_BASE(port) + 0x18)  /* Command */
#define PORT_TFD(port)      (PORT_BASE(port) + 0x20)  /* Task File Data */
#define PORT_SIG(port)      (PORT_BASE(port) + 0x24)  /* Signature(设备类型) */
#define PORT_SSTS(port)     (PORT_BASE(port) + 0x28)  /* SATA Status */
#define PORT_SCTL(port)     (PORT_BASE(port) + 0x2C)  /* SATA Control */
#define PORT_SERR(port)     (PORT_BASE(port) + 0x30)  /* SATA Error */
#define PORT_SACT(port)     (PORT_BASE(port) + 0x34)  /* SATA Active */
#define PORT_CI(port)       (PORT_BASE(port) + 0x38)   /* Command Issue */
#define PORT_SNTF(port)     (PORT_BASE(port) + 0x3C)

/* PORT_CMD 位 */
#define PORT_CMD_ST     (1u << 0)    /* Start */
#define PORT_CMD_SUD    (1u << 1)    /* Spin-Up Device */
#define PORT_CMD_POD    (1u << 2)    /* Power On Device */
#define PORT_CMD_FRE    (1u << 4)    /* FIS Receive Enable */
#define PORT_CMD_FR     (1u << 14)   /* FIS Running */
#define PORT_CMD_CR     (1u << 15)   /* Command List Running */

/* PORT_SSTS 检测 */
#define SSTS_DET_PRESENT   0x3
#define SSTS_IPM_ACTIVE    0x1

/* PORT_TFD 忙位 */
#define TFD_BSY  (1u << 7)
#define TFD_DRQ  (1u << 3)
#define TFD_ERR  (1u << 0)

/* PxSIG 设备签名: 只有 ATA(0x101) 才能发 IDENTIFY DEVICE(0xEC) */
#define SIG_ATA     0x00000101u
#define SIG_ATAPI   0xEB140101u   /* PACKET 设备(光驱) */
#define SIG_SEMB    0xC33C0101u   /* 端口多路器背板 */
#define SIG_PM      0x96690101u   /* 端口多路器 */

/* IDENTIFY 读取预算: 2s。原实现 200×100µs=20ms —— 首条命令(尤其刚 COMRESET
   或机械盘刚上电)常有秒级延迟, 预算过短就把"还没回"误判成"超时"。 */
#define AHCI_IDENTIFY_BUDGET_US 2000000ULL
#define AHCI_IDENTIFY_SPINS     40000      /* udelay 失效时的时间兜底 */

/* 命令头(Command Header) 64 字节 */
struct ahci_cmd_hdr {
    uint8_t  cfl;        /* Command FIS Length (in DWORDS, *4 bytes) */
    uint8_t  a;          /* ATAPI/WRITE/PREFETCH */
    uint16_t prdtl;      /* PRD Table Length */
    uint32_t prdbc;      /* PRD Byte Count */
    uint32_t ctba;       /* Command Table Base (low) */
    uint32_t ctbau;      /* Command Table Base (high) */
    uint32_t rsv[4];
};

/* PRD 表项 */
struct ahci_prd {
    uint32_t dba;        /* Data Base (low) */
    uint32_t dbau;       /* Data Base (high) */
    uint32_t rsv;
    uint32_t dbc;        /* Byte Count (bit0..21) | interrupt (bit31) */
};

/* H2D 寄存器 FIS (含命令) — 自研布局, 非引用现有实现 */
struct ahci_fis_h2d {
    uint8_t  fis_type;   /* 0x27 */
    uint8_t  pm_port;    /* bit7=1(C)=1, bit0-3=port */
    uint8_t  command;    /* ATA 命令 */
    uint8_t  feature;    /* 特征(低) */
    uint8_t  lba0;
    uint8_t  lba1;
    uint8_t  lba2;
    uint8_t  device;
    uint8_t  lba3;
    uint8_t  lba4;
    uint8_t  lba5;
    uint8_t  feature_h;
    uint16_t count;      /* sector count */
    uint8_t  icc;
    uint8_t  control;
    uint8_t  rsv[4];
};

#define AHCI_MAX_PORTS 32

struct ahci_port {
    int      in_use;
    uint32_t port_no;
    uint32_t abar;        /* 映射后的 ABAR 虚拟基址(高半区) */
    uint64_t cmdlist_phys;
    uint64_t fis_phys;
    uint64_t cmdtable_phys;
    uint64_t prdt_phys;
};

struct ahci_disk {
    int      valid;
    int      port_idx;
    uint64_t total_sectors;
    uint32_t sector_size;
};

static volatile uint32_t *g_ahci_abar = NULL;  /* 控制器 ABAR 虚拟地址 */
static int g_ahci_initialized = 0;   /* 控制器已完成全局初始化（幂等用） */
static struct ahci_disk g_ahci_disk;
/* 读路径复用的命令列表/命令表(init 时分配一次; page_alloc_contig 无 free,
   原来每笔读扇区重新分配+重写 CLB —— 既违反"CR=1 不得改写 CLB"的规范,
   又每笔泄漏 5KB(A1)。命令表物理地址在 init 时已写入命令头 CTBA, 读路径只重填 FIS/PRD。 */
static void    *g_ahci_cl;        /* 命令列表(1KB) */
static void    *g_ahci_ct;        /* 命令表(4KB, PRDT 从 +0x80 起) */
static void    *g_ahci_bounce;    /* 512B 放不进页内时的中转缓冲 */

/* 读/写 AHCI 寄存器(32位) */
static inline uint32_t ahci_rd(volatile uint32_t *abar, uint32_t off) {
    return abar[off / 4];
}
static inline void ahci_wr(volatile uint32_t *abar, uint32_t off, uint32_t v) {
    abar[off / 4] = v;
}

/* 等待某寄存器位满足条件 */
static int ahci_wait_bit(volatile uint32_t *abar, uint32_t off,
                         uint32_t mask, uint32_t want, int ms) {
    int t = 0;
    while (t < ms * 10) {
        uint32_t v = ahci_rd(abar, off);
        if ((v & mask) == (want & mask)) return 0;
        udelay(100);
        t++;
    }
    return -1;
}

/* 固件交接(BIOS/OS Handoff): 固件仍占着控制器时(BOHC.BOS=1), HBA 会忽略
   我们发的命令 —— 现象就是命令永不完成(PxCI 恒 1), 看起来像"超时"。
   置 OOS 并等 BB 清零即完成接管。未实现 BOHC 的 HBA 读到 0, 直接跳过。 */
static void ahci_bios_handoff(volatile uint32_t *abar) {
    uint32_t bohc = ahci_rd(abar, AHCI_HOST_BOHC);
    if (!(bohc & BOHC_BOS)) return;    /* 固件未占有: 无需交接 */
    ahci_wr(abar, AHCI_HOST_BOHC, bohc | BOHC_OOS);
    for (int i = 0; i < 2000; i++) {   /* 上限约 2s */
        if (!(ahci_rd(abar, AHCI_HOST_BOHC) & BOHC_BB)) {
            printk("AHCI: 固件交接完成\n");
            return;
        }
        udelay(1000);
    }
    printk("AHCI: 固件交接未完成, 继续尝试\n");
}

/* 端口引擎软复位: 停 ST → 清挂起命令/错误 → 重启 ST。
   一条命令卡在 slot 0 时(C1=1 永不清零), 后续每笔都会排队等死,
   必须先把引擎停下并清 CI, 否则重试也没有意义。 */
static void ahci_port_restart(volatile uint32_t *abar, uint32_t port) {
    uint32_t cmd = ahci_rd(abar, PORT_CMD(port));
    ahci_wr(abar, PORT_CMD(port), cmd & ~PORT_CMD_ST);
    ahci_wait_bit(abar, PORT_CMD(port), PORT_CMD_CR, 0, 500);
    ahci_wr(abar, PORT_SERR(port), (uint32_t)~0u);
    ahci_wr(abar, PORT_IS(port), (uint32_t)~0u);
    ahci_wr(abar, PORT_CI(port), 0);
    ahci_wr(abar, PORT_CMD(port), cmd | PORT_CMD_ST);
    ahci_wait_bit(abar, PORT_CMD(port), PORT_CMD_CR, PORT_CMD_CR, 500);
}

/* 发 IDENTIFY DEVICE(0xEC), 等命令完成。
   返回 0=完成, -1=迟迟不完成(可重试), -2=设备回绝(ERR 置位, 不是磁盘)。
   完成判据是 PxCI bit0 清零; 同时看 TFD 的 BSY/ERR —— 设备回绝时立刻退出,
   不必空等满预算(这也是原来"看着像超时"的另一半来源)。 */
static int ahci_identify_dev(volatile uint32_t *abar, uint32_t port,
                             struct ahci_cmd_hdr *hdr, void *ct,
                             uint64_t ct_phys, void *idbuf) {
    hdr->cfl   = 5;              /* 命令 FIS 20 字节 = 5 DWORD */
    hdr->a     = 0;
    hdr->prdtl = 1;
    hdr->prdbc = 0;
    hdr->ctba  = (uint32_t)ct_phys;
    hdr->ctbau = (uint32_t)(ct_phys >> 32);

    struct ahci_fis_h2d *fis = (struct ahci_fis_h2d *)((uint8_t *)ct + 0x40);
    memset(fis, 0, sizeof(*fis));
    fis->fis_type = 0x27;
    fis->pm_port  = 0x80;        /* C=1 */
    fis->command  = 0xEC;        /* IDENTIFY DEVICE */
    fis->device   = 0;

    memset(idbuf, 0, 512);
    uint64_t id_phys = AURA_DMA(idbuf);
    struct ahci_prd *prd = (struct ahci_prd *)((uint8_t *)ct + 0x80);
    prd->dba  = (uint32_t)id_phys;
    prd->dbau = (uint32_t)(id_phys >> 32);
    prd->rsv  = 0;
    prd->dbc  = 511;             /* 字节数-1 = 512 字节 */

    ahci_wr(abar, PORT_IS(port), (uint32_t)~0u);
    ahci_wr(abar, PORT_CI(port), 1);

    uint64_t t0 = 平台_取微秒();
    for (int i = 0; i < AHCI_IDENTIFY_SPINS; i++) {
        if ((ahci_rd(abar, PORT_CI(port)) & 1) == 0) return 0;
        uint32_t tfd = ahci_rd(abar, PORT_TFD(port));
        if (!(tfd & TFD_BSY) && (tfd & TFD_ERR)) return -2;   /* 设备已回绝 */
        if (t0 != 0 && 平台_取微秒() - t0 > AHCI_IDENTIFY_BUDGET_US)
            return -1;
        udelay(50);
    }
    return -1;
}

/* 初始化单个端口: 分配 cmdlist/cmdtable/fis/prdt, 复位, 识别 ATA 设备 */
static int ahci_port_init(volatile uint32_t *abar, uint32_t port) {
    /* 1) 停止命令/接收 */
    uint32_t cmd = ahci_rd(abar, PORT_CMD(port));
    cmd &= ~(PORT_CMD_ST | PORT_CMD_FRE);
    ahci_wr(abar, PORT_CMD(port), cmd);
    if (ahci_wait_bit(abar, PORT_CMD(port), PORT_CMD_CR | PORT_CMD_FR, 0, 500))
        return -1;

    /* 2) 分配 1K 命令列表 + 256 字节 FIS 接收区 + 命令表(含 PRDT) */
    uint64_t cl_phys, fis_phys, ct_phys;
    void *cl  = page_alloc_contig(1024);
    void *fis = page_alloc_contig(256);
    /* 命令表含: 0x40 FIS + 0x10 ACMD + 0x10 保留 + 64*16 PRDT = 需要约 1KB+ */
    void *ct  = page_alloc_contig(4096);
    if (!cl || !fis || !ct) return -1;
    /* cl_phys/fis_phys/ct_phys 是【给硬件看】的地址，必须物理地址。
       这里原来是"强转成 uint64_t"并配了一句"恒等映射: 虚拟=物理"的注释 ——
       那句注释是错的（page_alloc_contig 返回【高半区】虚拟地址，
       偏移 0xffffffff80000000），AHCI 因此按不存在的物理地址取命令表，
       表现为"Ata PIO 读失败 / global reset 超时"。改用 AURA_DMA 统一换算。
       详见 Aura内核唯一总契约头.h 的 AURA_DMA 说明。
       （注：此处刻意不写出块注释符号，因为 C 注释不能嵌套 —— 本项目已多次
         因中文注释里带星号斜杠导致注释提前闭合而编译失败。） */
    cl_phys  = AURA_DMA(cl);
    fis_phys = AURA_DMA(fis);
    ct_phys  = AURA_DMA(ct);
    /* PRDT 在命令表内的偏移：AHCI 规范为 0x80（CFIS 0x00-0x3F、
       ACMD 0x40-0x5F、保留 0x60-0x7F、PRDT 从 0x80 起）。
       原注释自问"0x60?"，代码写 0x80 是【对的】—— 现按规范写明依据。 */

    /* 3) 写 CLB/FB */
    ahci_wr(abar, PORT_CLB(port), (uint32_t)cl_phys);
    ahci_wr(abar, PORT_CLBU(port), (uint32_t)(cl_phys >> 32));
    ahci_wr(abar, PORT_FB(port), (uint32_t)fis_phys);
    ahci_wr(abar, PORT_FBU(port), (uint32_t)(fis_phys >> 32));
    memset(cl, 0, 1024);
    memset(fis, 0, 256);
    memset(ct, 0, 4096);
    /* 记下这套缓冲, 读扇区路径复用(见 g_ahci_ct 注释) */
    g_ahci_cl = cl;
    g_ahci_ct = ct;

    /* 4) 端口复位(COMRESET): SCTL.DET=1 然后 DET=0
       【启动提速】复位前先看 PxSSTS.DET。
       HBA 全局复位(第 3 步刚做过)本身就会对所有端口发起 COMRESET，所以这里的
       PxSSTS 已经反映真实链路状态：DET=0 是规范定义的"无设备"取值。
       原实现无条件再复位一次，然后等 300ms 链路建立 —— 空端口必然等满。
       实测 AHCI 510ms 里绝大部分就是这个（2 个端口，其中 1 个是空的）。
       只对 DET=0 提前退出；DET=1/2/3 等"有设备"取值仍走完整复位流程，
       避免真机上把一块正在起转的盘当成空端口跳过。 */
    if ((ahci_rd(abar, PORT_SSTS(port)) & 0xF) == 0) {
        printk("AHCI: 端口 %u 无设备(DET=0), 跳过\n", port);
        return 0;
    }
    ahci_wr(abar, PORT_SCTL(port), (ahci_rd(abar, PORT_SCTL(port)) & ~0xF) | 0x1);
    udelay(1000);   /* 规范: DET=1 至少保持 1ms */
    ahci_wr(abar, PORT_SCTL(port), (ahci_rd(abar, PORT_SCTL(port)) & ~0xF) | 0x0);
    /* 链路建立(DET=3)在 SATA 规范里是 10ms 量级。300ms 仍未建立即空端口:
       直接返回, 不要往下走命令流程 —— 原实现等 1000ms 且不断言, 每个未接
       设备的端口白等一秒。 */
    if (ahci_wait_bit(abar, PORT_SSTS(port), 0xF, 0x3, 300)) {
        return 0;   /* 空端口, 不算错误 */
    }
    /* 【启动提速】先分类, 再等电源管理。
       ATAPI 光驱 / 端口倍增器 / 背板的 PxSSTS.IPM 常常永远不进 active，
       原顺序是先白等 300ms"等激活"，再判定"这不是磁盘、跳过"——实测
       AHCI 一项占 505ms, 白白浪费的正是这一段。分类提前之后，这 300ms
       只花在真正的 ATA 磁盘上。
       为什么先看签名是安全的: PxSIG 在端口复位后即有效(SATA 规范 3.3.7)，
       而本函数第 4 步刚做完 COMRESET 并确认 DET=3。 */
    {
        uint32_t sig = ahci_rd(abar, PORT_SIG(port));
        if (sig == SIG_ATAPI || sig == SIG_SEMB || sig == SIG_PM) {
            printk("AHCI: 端口 %u 非 ATA 磁盘(SIG=%x), 跳过\n", port, sig);
            return 0;
        }
    }
    /* 接口电源管理须为 active(DET=3 只说明链路通, 设备可能仍在休眠)。
       走到这里的一定是 ATA 磁盘, 等它是值得的。 */
    (void)ahci_wait_bit(abar, PORT_SSTS(port), 0xF00, 0x100, 300);

    /* 5) 清错误/中断状态 */
    ahci_wr(abar, PORT_SERR(port), (uint32_t)~0u);
    ahci_wr(abar, PORT_IS(port), (uint32_t)~0u);

    /* 6) 启动 FIS 接收 + 设备 */
    cmd = ahci_rd(abar, PORT_CMD(port));
    cmd |= PORT_CMD_FRE | PORT_CMD_SUD | PORT_CMD_POD;
    ahci_wr(abar, PORT_CMD(port), cmd);
    if (ahci_wait_bit(abar, PORT_CMD(port), PORT_CMD_FR, PORT_CMD_FR, 500))
        return -1;
    cmd = ahci_rd(abar, PORT_CMD(port));
    cmd |= PORT_CMD_ST;
    ahci_wr(abar, PORT_CMD(port), cmd);
    if (ahci_wait_bit(abar, PORT_CMD(port), PORT_CMD_CR, PORT_CMD_CR, 500))
        return -1;

    /* 7) 等待设备就绪(非忙) —— 原来只有 5ms, 机械盘上电远不够(C13) */
    int busy = 1;
    for (int i = 0; i < 2000; i++) {
        uint32_t tfd = ahci_rd(abar, PORT_TFD(port));
        if (!(tfd & (TFD_BSY | TFD_DRQ))) { busy = 0; break; }
        udelay(100);
    }
    if (busy) return -1;   /* 仍忙: 不带忙状态发 IDENTIFY */

    /* 8) 识别设备(系统盘): 用 IDENTIFY(0xEC) 取总扇区数。
       DMA 目标不能放栈缓冲(栈页物理不连续, HBA 会写进相邻物理页砸栈),
       用堆上连续缓冲。首轮未完成时先复位端口引擎再试一次 —— 命令可能
       卡在 slot 0(PxCI 恒 1), 不清引擎重试也是白等。 */
    struct ahci_cmd_hdr *hdr = (struct ahci_cmd_hdr *)cl;
    void *idbuf = page_alloc_contig(512);
    if (!idbuf) return -1;
    int rc = ahci_identify_dev(abar, port, hdr, ct, ct_phys, idbuf);
    if (rc == -1) {
        ahci_port_restart(abar, port);
        rc = ahci_identify_dev(abar, port, hdr, ct, ct_phys, idbuf);
    }
    if (rc != 0) {
        /* 如实报告, 但不再用"超时"这种像驱动故障的词:
           -2 是设备自己回绝(不是磁盘); -1 是引擎不响应(该端口不可用)。 */
        if (rc == -2)
            printk("AHCI: 端口 %u 设备回绝 IDENTIFY, 非 ATA 磁盘\n", port);
        else
            printk("AHCI: 端口 %u ATA 设备无响应, 跳过\n", port);
        return 0;
    }
    /* IDENTIFY 解析: LBA48 总扇区在 word[100..103] */
    uint16_t *idw = (uint16_t *)idbuf;
    uint32_t lba28 = ((uint32_t)idw[61] << 16) | idw[60];
    uint64_t lba48 = ((uint64_t)idw[103] << 48) | ((uint64_t)idw[102] << 32) |
                     ((uint64_t)idw[101] << 16) | idw[100];
    if (lba48 != 0) {
        g_ahci_disk.valid = 1;
        g_ahci_disk.port_idx = (int)port;
        g_ahci_disk.total_sectors = lba48;
        g_ahci_disk.sector_size = 512;
        printk("AHCI: 端口 %u 识别为 ATA 磁盘, 总扇区=%llu (约 %llu MB)\n",
               port, (unsigned long long)lba48,
               (unsigned long long)(lba48 / 2048));
    } else if (lba28 != 0) {
        g_ahci_disk.valid = 1;
        g_ahci_disk.port_idx = (int)port;
        g_ahci_disk.total_sectors = lba28;
        g_ahci_disk.sector_size = 512;
        printk("AHCI: 端口 %u 识别为 ATA 磁盘(LBA28), 总扇区=%u\n", port, lba28);
    } else {
        printk("AHCI: 端口 %u 非磁盘设备(SIG 不匹配)\n", port);
    }
    return 0;
}

/* 单笔读(≤页内剩余): 复用 init 的命令列表/命令表, 只重填 FIS/PRD。
   不重写 CLB/CLBU —— CR=1 时规范禁止, 且原实现每笔泄漏 5KB(A1)。 */
static int ahci_read_once(uint64_t lba, uint32_t count, uint8_t *dst) {
    volatile uint32_t *abar = g_ahci_abar;
    uint32_t port = (uint32_t)g_ahci_disk.port_idx;
    struct ahci_fis_h2d *fis = (struct ahci_fis_h2d *)((uint8_t *)g_ahci_ct + 0x40);
    struct ahci_prd *prd = (struct ahci_prd *)((uint8_t *)g_ahci_ct + 0x80);
    uint32_t xfer = count;

    /* PRD 是单段 DMA: 目标缓冲跨物理页时把 HBA 数据写进相邻物理页=静默损坏(A2)。
       每笔拆到物理页界内, 由外层循环续接。 */
    uint64_t buf_phys = AURA_DMA(dst);
    uint64_t page_rem = ((buf_phys | 0xFFFULL) + 1) - buf_phys;
    if ((uint64_t)xfer * 512 > page_rem) {
        xfer = (uint32_t)(page_rem / 512);
        if (xfer == 0) {
            /* 512B 都放不下(缓冲未对齐): 走页对齐中转 */
            if (!g_ahci_bounce) g_ahci_bounce = page_alloc_contig(4096);
            if (!g_ahci_bounce) return -1;
            if (ahci_read_once(lba, 1, (uint8_t *)g_ahci_bounce) != 0) return -1;
            memcpy(dst, g_ahci_bounce, 512);
            return 0;
        }
    }

    memset(fis, 0, sizeof(*fis));
    fis->fis_type = 0x27;
    fis->pm_port = 0x80;
    fis->command = 0x25;            /* READ DMA EXT (LBA48) */
    fis->feature = 0;
    fis->lba0 = (uint8_t)(lba & 0xFF);
    fis->lba1 = (uint8_t)((lba >> 8) & 0xFF);
    fis->lba2 = (uint8_t)((lba >> 16) & 0xFF);
    fis->lba3 = (uint8_t)((lba >> 24) & 0xFF);
    fis->lba4 = (uint8_t)((lba >> 32) & 0xFF);
    fis->lba5 = (uint8_t)((lba >> 40) & 0xFF);
    fis->device = 1 << 6;           /* LBA 模式 */
    fis->count = (uint16_t)xfer;
    prd->dba = (uint32_t)buf_phys;
    prd->dbau = (uint32_t)(buf_phys >> 32);
    prd->dbc = xfer * 512 - 1;      /* 字节数-1 */
    prd->rsv = 0;

    /* 确保端口在运行 */
    ahci_wr(abar, PORT_IS(port), (uint32_t)~0u);
    ahci_wr(abar, PORT_CI(port), 1);

    int done = 0;
    for (int i = 0; i < 400; i++) {
        if ((ahci_rd(abar, PORT_CI(port)) & 1) == 0) { done = 1; break; }
        udelay(100);
    }
    if (!done) {
        /* 超时恢复(C11): 旧命令还挂在 slot 0, 不复位则后续每笔都失败 */
        uint32_t cmd = ahci_rd(abar, PORT_CMD(port));
        cmd &= ~PORT_CMD_ST;
        ahci_wr(abar, PORT_CMD(port), cmd);
        ahci_wait_bit(abar, PORT_CMD(port), PORT_CMD_CR, 0, 500);
        ahci_wr(abar, PORT_SERR(port), (uint32_t)~0u);
        ahci_wr(abar, PORT_CI(port), 0);
        cmd |= PORT_CMD_ST;
        ahci_wr(abar, PORT_CMD(port), cmd);
        ahci_wait_bit(abar, PORT_CMD(port), PORT_CMD_CR, PORT_CMD_CR, 500);
        printk("AHCI: 读扇区 LBA=%llu 超时(端口已复位)\n", (unsigned long long)lba);
        return -1;
    }
    return 0;
}

/* 读扇区: lba 起始, count 个 512 字节扇区, 写入 buf(虚拟地址) */
int ahci_read_sectors(uint64_t lba, uint32_t count, void *buf) {
    if (!g_ahci_disk.valid || g_ahci_abar == NULL) return -1;
    if (count == 0 || count > 255) return -1;
    if (!g_ahci_cl || !g_ahci_ct) return -1;   /* init 未完成 */
    uint8_t *dst = (uint8_t *)buf;
    uint32_t done = 0;
    /* 逐段按物理页界推进(每次至少 1 扇区; 未对齐的 bounce 在 read_once 内处理) */
    while (done < count) {
        uint32_t left = count - done;
        uint8_t *p = dst + (size_t)done * 512;
        uint64_t phys = AURA_DMA(p);
        uint64_t page_rem = ((phys | 0xFFFULL) + 1) - phys;
        uint32_t n = (uint32_t)(page_rem / 512);
        if (n == 0) n = 1;              /* 未对齐: bounce 路径在 read_once 内处理 */
        if (n > left) n = left;
        if (ahci_read_once(lba + done, n, p) != 0) return -1;
        done += n;
    }
    return 0;
}

/* 初始化入口(由驱动表调用) */
int ahci_init(void) {
    /* 【修复】磁盘挂载移到驱动加载之后，本函数每次启动会被调用两次：
       驱动管理(优先级 60)一次、blk_ahci_init() 一次。原实现每次都清零
       g_ahci_disk、重新映射 ABAR、做全局复位 + 端口 IDENTIFY —— 第二次
       复位会把刚注册的 ahci0 弄回未就绪，还白等一次 IDENTIFY 超时。
       控制器初始化本身是幂等的，已完成就直接返回。 */
    if (g_ahci_initialized && g_ahci_abar) return 0;
    memset(&g_ahci_disk, 0, sizeof(g_ahci_disk));
    int total = pci_device_total();
    uint64_t abar_phys = 0;
    for (int i = 0; i < total; i++) {
        struct pci_device *dev = pci_device_at(i);
        if (!dev) continue;
        if (dev->class_code == 0x01 && dev->subclass == 0x06) {  /* AHCI */
            uint32_t bar5 = dev->bar[5];
            if (bar5 & 0x1) {   /* IO BAR 不支持 */
                printk("AHCI: 控制器使用 IO BAR, 跳过\n");
                continue;
            }
            abar_phys = bar5 & ~0xFULL;
            printk("AHCI: 发现控制器 vendor=%x device=%x abar_phys=%lx\n",
                   dev->vendor_id, dev->device_id, (unsigned long)abar_phys);
            break;
        }
    }
    if (abar_phys == 0) {
        printk("AHCI: 未找到 AHCI 控制器\n");
        return -1;
    }

    /* 映射 ABAR 到高半区: 4K 页 × 4 = 16KB, 不再 2MB 大页过映射。
       并补回 BAR 内偏移 —— ABAR 不一定对齐映射基址, 原来直接访问 virt 会错位。 */
    uint64_t virt = 0xFFFF820000000000ULL;
    uint64_t aligned = abar_phys & ~0xFFFULL;
    uint64_t off = abar_phys - aligned;
    /* 【修复】必须检查映射返回值：map_page_4k_impl 会因页表页分配失败或
       目标 PML4 项是共享内核表(PTE_SHARED)返回非 0。原来忽略返回值，
       一旦映射没建立，首次寄存器访问就是 #PF —— 且现场离根因极远。 */
    for (uint64_t i = 0; i < 4; i++) {
        if (map_page_4k(virt + (i << 12), aligned + (i << 12)) != 0) {
            printk("AHCI: MMIO 映射失败(page %lu), 拒绝初始化\n",
                   (unsigned long)i);
            return -1;
        }
    }
    g_ahci_abar = (volatile uint32_t *)(virt + off);

    /* 全局使能 AHCI */
    uint32_t ghc = ahci_rd(g_ahci_abar, AHCI_HOST_GHC);
    ahci_wr(g_ahci_abar, AHCI_HOST_GHC, ghc | GHC_AHCI_ENABLE);
    /* 全局复位 */
    extern uint64_t 平台_取微秒(void);
    uint64_t t_reset0 = 平台_取微秒();
    ahci_wr(g_ahci_abar, AHCI_HOST_GHC, GHC_AHCI_ENABLE | GHC_RESET);
    if (ahci_wait_bit(g_ahci_abar, AHCI_HOST_GHC, GHC_RESET, 0, 1000)) {
        printk("AHCI: 全局复位超时\n");
        return -1;
    }
    uint64_t t_reset1 = 平台_取微秒();
    /* 重新置 AHCI_EN */
    ahci_wr(g_ahci_abar, AHCI_HOST_GHC, GHC_AHCI_ENABLE);
    /* 关全局中断(我们用轮询) */
    ghc = ahci_rd(g_ahci_abar, AHCI_HOST_GHC);
    ahci_wr(g_ahci_abar, AHCI_HOST_GHC, ghc & ~GHC_IE);

    /* 固件交接: 未接管前固件可能吞掉端口命令(表现为命令永不完成) */
    ahci_bios_handoff(g_ahci_abar);

    /* 枚举实现的端口 */
    uint64_t t_port0 = 平台_取微秒();
    uint32_t pi = ahci_rd(g_ahci_abar, AHCI_HOST_PI);
    int ports = 0;
    for (uint32_t p = 0; p < AHCI_MAX_PORTS; p++) {
        if (!(pi & (1u << p))) continue;
        ports++;
        ahci_port_init(g_ahci_abar, p);
        if (g_ahci_disk.valid) break;  /* 找到第一个磁盘即可 */
    }
    uint64_t t_port1 = 平台_取微秒();
    /* 分项耗时：实测本驱动整体 477ms，需要区分是 HBA 全局复位慢还是端口
       复位慢，否则只能继续猜。 */
    printk("AHCI: 耗时 全局复位=%lu ms 端口枚举=%lu ms (端口数=%d)\n",
           (unsigned long)((t_reset1 - t_reset0) / 1000),
           (unsigned long)((t_port1 - t_port0) / 1000), ports);
    if (ports == 0) {
        printk("AHCI: 控制器无已实现端口\n");
        return -1;
    }
    if (g_ahci_disk.valid)
        printk("AHCI: 初始化完成, 可用磁盘位于端口 %d\n", g_ahci_disk.port_idx);
    else
        printk("AHCI: 控制器就绪但无可用 ATA 磁盘(虚拟机/无硬盘场景)\n");
    g_ahci_initialized = 1;
    return 0;
}

/* 返回已识别磁盘的总扇区数（>0 表示有效）。供块设备层获取容量。 */
uint64_t ahci_disk_sectors(void) {
    if (!g_ahci_disk.valid) return 0;
    return g_ahci_disk.total_sectors;
}

/* ==================== 驱动自注册 ====================
   不再由驱动管理器内置表点名；由本文件自己把初始化函数登记进运行时表。
   类别 5、优先级 60、延迟探测 0。 */
int ahci_模块注册总线(void)
{
    extern int 驱动_自注册(const char *, int (*)(void), uint32_t, uint32_t, int);
    return 驱动_自注册("AHCI/SATA控制器", ahci_init, 5u, 60u, 0);
}

