// ============================================================================
/* 注释规则：二字词语，四字成语，五字短语，极简明了，只述所为，不作解释。 */
// AuraOS Intel e1000e 千兆网卡驱动 —— 全自研
// 功能: PCI 扫描 -> MMIO 映射 -> 复位 -> MAC 读取 -> Tx/Rx 环收发
// 提供: e1000e_init() / e1000e_tx_packet() / e1000e_rx_poll()
// 适配Aura调度引擎
// ============================================================================

#include <stdint.h>
#include <stddef.h>
#include <string.h>
#include "Aura内核唯一总契约头.h"

extern int pci_device_total(void);
extern struct pci_device *pci_device_at(int i);
extern void *page_alloc_contig(size_t bytes);
extern int map_page_4k(uint64_t virt, uint64_t phys);

/* ---- 寄存器偏移(Intel 8257x 通用) ---- */
#define E1000_CTRL      0x00000
#define E1000_STATUS    0x00008
#define E1000_EERD      0x00014   /* EEPROM Read */
#define E1000_ICR       0x000C0   /* Interrupt Cause Read */
#define E1000_ICS       0x000C8
#define E1000_IMS       0x000D0
#define E1000_RCTL      0x00100
#define E1000_TCTL      0x00400
#define E1000_TDBAL     0x03800
#define E1000_TDBAH     0x03804
#define E1000_TDLEN     0x03808
#define E1000_TDH       0x03810
#define E1000_TDT       0x03818
#define E1000_RDBAL     0x02800
#define E1000_RDBAH     0x02804
#define E1000_RDLEN     0x02808
#define E1000_RDH       0x02810
#define E1000_RDT       0x02818
#define E1000_RAL       0x05400
#define E1000_RAH       0x05404
#define E1000_MTA       0x05200   /* Multicast Table Array, 128 项 x 4 字节 */

/* CTRL 位 */
#define CTRL_RST       (1u << 26)
#define CTRL_SLU       (1u << 6)    /* Set Link Up */
#define CTRL_ASDE      (1u << 5)
/* RCTL 位 */
#define RCTL_EN        (1u << 1)
#define RCTL_UPE       (1u << 3)    /* Unicast Promiscuous Enable */
#define RCTL_MPE       (1u << 4)    /* Multicast Promiscuous Enable */
#define RCTL_BAM       (1u << 15)   /* Broadcast Accept */
#define RCTL_SECRC     (1u << 26)   /* Strip CRC */
/* TCTL 位 */
#define TCTL_EN        (1u << 1)
#define TCTL_PSP       (1u << 3)    /* Pad Short Packet */
/* ICR/IMS 位（中断原因/屏蔽集，8257x 通用） */
#define IMS_TXDW       (1u << 0)    /* 发送描述符写回 */
#define IMS_RXDMT0     (1u << 4)    /* 接收描述符低于阈值 */
#define IMS_RXO        (1u << 6)    /* 接收溢出 */
#define IMS_RXT0       (1u << 7)    /* 接收定时器（有包入环） */

#define E1000_NUM_RX   16
#define E1000_NUM_TX   16

/* ============================================================================
 * 【网卡 DMA 必须用物理地址 —— 修"发不出去/收不回来"的真正根因】
 *
 * 问题：描述符里的 addr 与环基址原先把【高半区虚拟地址】直接当物理地址写进硬件。
 *   实测自检输出：
 *       buf=0xffffffff9de8a000(phys=0xffffffff9de8a000)   <- 虚拟地址冒充物理
 *   网卡按 DMA 去读物理地址 0xffffffff9de8a000 —— 该物理页不存在 ⇒
 *   发送失败、DD 位永不置位、收包同理。表现为 netstat 的
 *   "帧: 收 0 发 N"、ping 网关 100% 丢包（NAT 网关连 ARP 都不回）。
 *
 * 换算：内核高半区 = 物理 + 0xffffffff80000000（见 内存管理模块.c 的
 *   AURA_HIGHHALF_OFFSET / page_virt_to_phys）。此处调用内核提供的
 *   aura_virt_to_phys()，保持"单一换算点"，不在驱动里自己再写一份。
 * ==========================================================================*/
extern uint64_t aura_virt_to_phys(const void *virt);

static inline uint64_t e1_dma(const void *virt) {
    return aura_virt_to_phys(virt);
}

struct e1000_rx_desc {
    uint64_t addr;
    uint16_t length;
    uint16_t checksum;
    uint8_t  status;
    uint8_t  errors;
    uint16_t special;
};
/* ============================================================================
 * 发送错误位判读 —— 排除"硬件只是标记完成、实际没发出去"
 * ----------------------------------------------------------------------------
 * TX 描述符 status 里除 DD 外还有若干错误位；"DD 置位"只说明硬件处理过该
 * 描述符，不等于帧成功上线。实测 DD 在【等待 0 次】就置位，可疑，故必须把
 * 错误位读出来（网卡完美发送时 status 应为 DD|EC = 0x03）。
 * ==========================================================================*/
/* 说明：此处【不能】用 strcat —— 本内核构建开了 _FORTIFY_SOURCE，
   strcat 会展开成 __strcat_chk，而内核未提供该符号 ⇒ 链接失败
   （实测 ld: undefined reference to `__strcat_chk'）。
   手写追加，避免依赖 fortify 版本。 */
static void e1_app(char *dst, int cap, const char *s) {
    int n = 0;
    while (dst[n] && n < cap - 1) n++;
    while (*s && n < cap - 1) dst[n++] = *s++;
    dst[n] = 0;
}

static const char *e1_tx_err_str(uint8_t st) {
    static char buf[96];
    buf[0] = 0;
    if (st & (1u << 2)) e1_app(buf, (int)sizeof(buf), "EC(超额冲突) ");
    if (st & (1u << 3)) e1_app(buf, (int)sizeof(buf), "LC(迟到冲突) ");
    if (st & (1u << 4)) e1_app(buf, (int)sizeof(buf), "TU(发送欠载) ");
    if (st & (1u << 6)) e1_app(buf, (int)sizeof(buf), "FC(流控) ");
    if (st == 0)        return "(status=0，硬件未处理该描述符)";
    if (!buf[0])        return "无错误位";
    return buf;
}

/* 发送描述符 */
struct e1000_tx_desc {
    uint64_t addr;
    uint16_t length;
    uint8_t  cso;
    uint8_t  cmd;
    uint8_t  status;
    uint8_t  css;
    uint16_t special;
};

#define RXD_DD   (1u << 0)   /* Descriptor Done */
#define TXD_CMD_EOP (1u << 0) /* End Of Packet */
#define TXD_CMD_IFCS (1u << 1) /* Insert FCS(校验和): 不置位真机交换机丢帧 */
#define TXD_CMD_RS  (1u << 3) /* Report Status */
#define TXD_DD   (1u << 0)   /* Descriptor Done */

struct e1000e_dev {
    int      valid;
    volatile uint32_t *mmio;   /* 虚拟基址 */
    uint8_t  mac[6];
    struct e1000_rx_desc *rx;
    struct e1000_tx_desc *tx;
    uint64_t rx_phys, tx_phys;
    uint32_t rx_head, tx_head;
    /* 【TX 固定环】每个 TX 描述符一个【预分配、可复用】的发送缓冲。
       原实现每次发包都 page_alloc_contig(2048) 且从不释放 ⇒ 每包永久泄漏 2KB
       连续物理页（该分配器无对应 free 接口，属不可回收泄漏）。
       第一性原理：DMA 环的缓冲数量应【与环深度绑定】、在初始化时一次分配、
       运行期只做复用之 —— "每包分配"本身就是环语义的反面。
       RX 侧原本就是这么做的（init 里循环分配 16 个），TX 侧漏了同一件事。 */
    void    *tx_buf[E1000_NUM_TX];
    /* 【RX 缓冲虚拟地址】描述符 addr 存的是【物理地址】(DMA)，CPU 不能拿它
       当指针用：高半区映射下那是完全不同的地址空间。init 时把每槽对应的
       虚拟地址记在这里，rx_poll 取数据一律走它。 */
    void    *rx_buf[E1000_NUM_RX];
    /* INTx 中断号；-1 = 没有中断通路，收包退回 tick 轮询。 */
    int      irq;
};

static struct e1000e_dev g_e1000e;

static inline uint32_t e1_rd(volatile uint32_t *m, uint32_t o) { return m[o/4]; }
static inline void     e1_wr(volatile uint32_t *m, uint32_t o, uint32_t v) { m[o/4] = v; }
static inline uint32_t e1_rd64_lo(volatile uint32_t *m, uint32_t o) { return m[o/4]; }

/* ============================================================================
 * 【轮询 → 事件驱动】网卡中断上半部
 * ----------------------------------------------------------------------------
 * 为什么以前是轮询：内核侧 IO-APIC 只路由了 IRQ0/1/12，8259 的 IRQ1-15 又被
 * 整体 mask，任何设备都无法真正"开中断"。改成事件驱动后：
 *   IRQ 触发 → 本函数（BSP 的 INTERRUPT gate，IF=0）→ 读 ICR 清中断 →
 *   立即跑下半部 e1000e_poll() 收包并投递协议栈。
 * 并发安全：与 PIT tick 里的 e1000e_poll() 同核且都在 IF=0 的中断上下文，
 *   天然串行；协议栈因此不会被重入。
 * 共享线（IRQF_SHARED）必须自证归属：ICR 为 0 说明不是本设备，直接返回 0。
 * ==========================================================================*/
extern void e1000e_poll(void);
/* tick 侧判据：本网卡是否已由中断驱动（1=中断在跑，tick 只需低频兜底）。 */
int e1000e_irq_active(void) { return g_e1000e.irq > 0; }
static int e1000e_irq_handler(int irq, void *dev_id) {
    (void)irq; (void)dev_id;
    if (!g_e1000e.mmio) return 0;
    uint32_t icr = e1_rd(g_e1000e.mmio, E1000_ICR);   /* 读 ICR 自动清全部中断位 */
    if (!icr) return 0;
    e1000e_poll();                                    /* 下半部：收包 + 投递 */
    return 1;
}

/* 从 EEPROM 读一个字(自研位时序, 非引用现有实现) */
static uint16_t e1000e_eeprom_read(volatile uint32_t *mmio, uint8_t addr) {
    e1_wr(mmio, E1000_EERD, (uint32_t)addr << 8);   /* 设置地址 */
    e1_wr(mmio, E1000_EERD, ((uint32_t)addr << 8) | 0x1);  /* 启动读 */
    int t = 0;
    while (!(e1_rd(mmio, E1000_EERD) & 0x10) && t++ < 1000) udelay(10);  /* 等待 DONE */
    return (uint16_t)(e1_rd(mmio, E1000_EERD) >> 16);
}

int e1000e_init(void) {
    memset(&g_e1000e, 0, sizeof(g_e1000e));
    g_e1000e.irq = -1;                 /* 默认无中断通路 → tick 轮询 */
    int total = pci_device_total();
    uint64_t bar0 = 0;
    uint32_t vid = 0, did = 0;
    uint32_t dev_irq = 0;
    for (int i = 0; i < total; i++) {
        struct pci_device *dev = pci_device_at(i);
        if (!dev) continue;
        if (dev->class_code == 0x02 && dev->subclass == 0x00 &&
            dev->vendor_id == 0x8086) {  /* Ethernet(仅 Intel, 防 virtio-net 等被按 e1000 布局乱驱动) */
            uint32_t b0 = dev->bar[0];
            uint32_t b1 = dev->bar[1];
            if (b0 & 0x1) continue;  /* IO BAR */
            /* e1000e 的 BAR0 是 32 位 MMIO(如 0xfeb80000), 取低 32 位即可,
               不要拼接 BAR1(BAR1 是独立的 32 位 BAR/MSI-X 用途, 非高位扩展) */
            bar0 = (uint64_t)(b0 & ~0xFULL);
            vid = dev->vendor_id; did = dev->device_id;
            dev_irq = dev->irq;          /* 配置空间 0x3C 的 INTx 线 */
            break;
        }
    }
    if (bar0 == 0) {
        printk("e1000e: 未找到 Intel 千兆网卡\n");
        return -1;
    }
    printk("e1000e: 发现网卡 vid=%x did=%x bar0=%lx\n", vid, did, (unsigned long)bar0);

    /* 映射 MMIO: 一律映射到高半区虚拟地址。
        启动页表只恒等映射 0-4GB 的 RAM, 低 4GB 的 PCI MMIO 孔并不在
       恒等映射区内, 直接把物理地址当虚拟地址读会得到 0xFFFFFFFF(与 xHCI
       reset 超时同一根因)。AHCI/NVMe 早已用高半区映射, 这里对齐, 不再区分
       低地址做 identity-map。 */
    uint64_t mmio_virt = 0xFFFF840000000000ULL;
    /* 4K 页 × 32 = 128KB(82574 MMIO 窗口), 不再 2MB 大页 × 64 = 128MB 过映射;
       补回 BAR 内偏移, 原来 BAR 非 2M 对齐时寄存器访问整体错位 */
    uint64_t phys_aligned = bar0 & ~0xFFFULL;
    uint64_t off = bar0 - phys_aligned;
    /* 【修复】32 页任一映射失败都必须中止，否则后续 e1_rd/e1_wr
       会打到未映射的高半区地址，表现为启动期莫名 #PF。 */
    for (uint64_t i = 0; i < 32; i++) {
        if (map_page_4k(mmio_virt + (i << 12), phys_aligned + (i << 12)) != 0) {
            printk("e1000e: MMIO 映射失败(page %lu), 拒绝初始化\n",
                   (unsigned long)i);
            return -1;
        }
    }
    g_e1000e.mmio = (volatile uint32_t *)(mmio_virt + off);

    /* 软件复位 */
    uint32_t ctrl = e1_rd(g_e1000e.mmio, E1000_CTRL);
    e1_wr(g_e1000e.mmio, E1000_CTRL, ctrl | CTRL_RST);
    int g = 0; while ((e1_rd(g_e1000e.mmio, E1000_CTRL) & CTRL_RST) && g++ < 1000) udelay(1000);

    /* 读 MAC(EEPROM 0x00/0x01) */
    uint16_t w0 = e1000e_eeprom_read(g_e1000e.mmio, 0x00);
    uint16_t w1 = e1000e_eeprom_read(g_e1000e.mmio, 0x01);
    uint16_t w2 = e1000e_eeprom_read(g_e1000e.mmio, 0x02);
    g_e1000e.mac[0] = w0 & 0xFF; g_e1000e.mac[1] = w0 >> 8;
    g_e1000e.mac[2] = w1 & 0xFF; g_e1000e.mac[3] = w1 >> 8;
    g_e1000e.mac[4] = w2 & 0xFF; g_e1000e.mac[5] = w2 >> 8;

    /* 分配 Rx/Tx 环(连续物理) */
    g_e1000e.rx = page_alloc_contig(sizeof(struct e1000_rx_desc) * E1000_NUM_RX);
    g_e1000e.tx = page_alloc_contig(sizeof(struct e1000_tx_desc) * E1000_NUM_TX);
    if (!g_e1000e.rx || !g_e1000e.tx) return -1;
    /* 【DMA 用物理地址】原为 (uint64_t)(uintptr_t)g_e1000e.rx —— 那是高半区
       虚拟地址，写进 RDBAL/TDBAL 后硬件按不存在的物理地址取环 ⇒ 收发全废。
       这是"帧: 收 0 发 N"的真正根因（见文件上方 DMA 说明）。 */
    g_e1000e.rx_phys = e1_dma(g_e1000e.rx);
    g_e1000e.tx_phys = e1_dma(g_e1000e.tx);
    memset(g_e1000e.rx, 0, sizeof(struct e1000_rx_desc) * E1000_NUM_RX);
    memset(g_e1000e.tx, 0, sizeof(struct e1000_tx_desc) * E1000_NUM_TX);

    /* 为每个 Rx 描述符分配缓冲(2KB)。
       【DMA 用物理地址】硬件按描述符 addr 直接读物理内存，虚拟地址无效。 */
    for (int i = 0; i < E1000_NUM_RX; i++) {
        void *buf = page_alloc_contig(2048);
        if (!buf) return -1;
        g_e1000e.rx_buf[i] = buf;               /* CPU 侧取数用这个地址 */
        g_e1000e.rx[i].addr = e1_dma(buf);       /* 硬件侧只认物理地址 */
    }

    /* 【TX 固定环】为每个 Tx 描述符预分配一块 2KB 发送缓冲（一次性）。
       此后 e1000e_tx_packet 只写入对应槽的缓冲，不再每次分配 ——
       消除"每包泄漏 2KB"的同时也让 TX 环真正成立（N 个描述符 N 个缓冲）。 */
    for (int i = 0; i < E1000_NUM_TX; i++) {
        void *buf = page_alloc_contig(2048);
        if (!buf) return -1;
        g_e1000e.tx_buf[i] = buf;
        g_e1000e.tx[i].addr = e1_dma(buf);      /* 物理地址，见上 */
    }

    /* ========================================================================
     * 初始化 MTA（Multicast Table Array）—— * ------------------------------------------------------------------------
     * 为什么补这一步：RDH 恒为 0（硬件从不写收环），而环长度/对齐/次序/
     *   混杂模式都已逐一排除。按 Linux e1000 驱动的经验，接收路径的完整
     *   初始化还包含 MTA：它是硬件做组播过滤的查找表，若从未被写过，内容
     *   为未定义值，部分芯片/虚拟化实现会因此【不把包放进接收环】——
     *   表现正是"配置全对但 RDH 永为 0"。
     *   Linux 驱动在接收使能前把 MTA 清空（不接收组播时），这是"不依赖
     *   复位后默认值"的防御性初始化。此处照此原理清表。
     * ===================================================================== */
    for (int i = 0; i < 128; i++)
        e1_wr(g_e1000e.mmio, E1000_MTA + i * 4, 0);

    /* ========================================================================
     * 配置 Rx —— 【按 Linux 驱动经验重排次序】
     *
     * 症状：RDH 恒为 0（硬件从不往收环写描述符），而 TX 完全正常。
     * 环长度(256B，128 的整数倍)与页对齐都已核对无误，MAC 过滤也已开启
     * 混杂模式排除 —— 于是焦点落在【初始化次序】上，这是 e1000 收包不工作
     * 的头号原因。
     *
     * 从 Linux e1000/e1000e 驱动遵循的次序原则（只看原理，不用其代码）：
     *   ① 先填【环基址/长度】—— 让硬件知道环在哪；
     *   ② 再置 【RCTL.EN=1】  —— 使能接收器；
     *   ③ 【最后】写 RDT        —— 把描述符"交给"硬件。
     * 原因：RDT 的语义是"这些描述符归你了"。若在接收器使能【之前】写 RDT，
     *   该写入可能不被硬件采纳，接收环看起来配置齐全却永不产生 DD。
     *
     * 原实现正是先 RDT 再 RCTL（次序颠倒），与本项目 TX 侧"先配环、再写
     *   TDT 门铃"的正确模式也不一致 —— 收发热路径本该同构。
     * ===================================================================== */
    e1_wr(g_e1000e.mmio, E1000_RDBAL, (uint32_t)g_e1000e.rx_phys);
    e1_wr(g_e1000e.mmio, E1000_RDBAH, (uint32_t)(g_e1000e.rx_phys >> 32));
    e1_wr(g_e1000e.mmio, E1000_RDLEN, (uint32_t)(sizeof(struct e1000_rx_desc) * E1000_NUM_RX));
    e1_wr(g_e1000e.mmio, E1000_RDH, 0);
    /* ② 使能接收器。BSIZE(DMBS)=00 => 2048 字节缓冲，与下面每描述符 2KB 一致。
          UPE/MPE：当前开着混杂，用于排除 MAC 过滤丢包（查明后可收紧）。 */
    e1_wr(g_e1000e.mmio, E1000_RCTL,
          RCTL_EN | RCTL_BAM | RCTL_SECRC | RCTL_UPE | RCTL_MPE);
    /* ③ 接收器已使能，现在才把描述符交给硬件 */
    e1_wr(g_e1000e.mmio, E1000_RDT, E1000_NUM_RX - 1);

    /* 配置 Tx: 基址/长度/使能 */
    e1_wr(g_e1000e.mmio, E1000_TDBAL, (uint32_t)g_e1000e.tx_phys);
    e1_wr(g_e1000e.mmio, E1000_TDBAH, (uint32_t)(g_e1000e.tx_phys >> 32));
    e1_wr(g_e1000e.mmio, E1000_TDLEN, (uint32_t)(sizeof(struct e1000_tx_desc) * E1000_NUM_TX));
    e1_wr(g_e1000e.mmio, E1000_TDH, 0);
    e1_wr(g_e1000e.mmio, E1000_TDT, 0);
    e1_wr(g_e1000e.mmio, E1000_TCTL, TCTL_EN | TCTL_PSP);

    /* 设 Link Up */
    ctrl = e1_rd(g_e1000e.mmio, E1000_CTRL);
    e1_wr(g_e1000e.mmio, E1000_CTRL, ctrl | CTRL_SLU);

    g_e1000e.valid = 1;
    printk("e1000e: 初始化完成 MAC=%02x:%02x:%02x:%02x:%02x:%02x\n",
           g_e1000e.mac[0], g_e1000e.mac[1], g_e1000e.mac[2],
           g_e1000e.mac[3], g_e1000e.mac[4], g_e1000e.mac[5]);

    /* ========================================================================
       【轮询 → 事件驱动】接上真正的 INTx 中断
       ------------------------------------------------------------------------
       此前收包完全依赖 PIT tick 调 e1000e_poll()：延迟被量化成 tick 周期
       （100Hz → 10ms），突发时直接丢包，空闲时还要每拍白读一次 MMIO。
       这里做三件事，缺一不可：
         ① ioapic_route_irq：IRQ(经 MADT Interrupt Source Override 转 GSI)
            路由到 BSP LAPIC，向量 = 32+irq（IDT 已装 32..47）；
         ② request_irq：挂 handler（共享线，handler 内用 ICR 自证归属）；
         ③ IMS：只放行"收包/收包溢出/收包低水位/发送完成"，其余保持屏蔽。
       任一步失败都退回 g_e1000e.irq = -1，tick 兜底轮询照旧工作 ——
       中断是优化，不是启动的必要条件。
       ====================================================================== */
    if (dev_irq > 0 && dev_irq < 16) {
        extern int ioapic_route_irq(uint8_t irq, uint8_t vector, int unmask);
        extern int request_irq(unsigned int irq, irq_handler_t h, unsigned long flags,
                               const char *name, void *dev_id);
        /* 【自洽改造】中断注册优先走模块总线（中断控制 0x0100）；
           总线尚未注册时回退直接调用。返回 0 表示注册成功。 */
        int 中断就绪 = -1;
        {
            extern long 模块总线_调用(uint16_t, uint16_t, void *, uint32_t, void *, uint32_t);
            struct { uint32_t 中断号; uint64_t 处理函数; uint64_t 标志;
                     const char *名字; uint64_t 设备标识; } 问 =
                { (uint32_t)(32 + dev_irq), (uint64_t)(uintptr_t)e1000e_irq_handler,
                  (uint64_t)IRQF_SHARED, "e1000e", 0 };
            if (模块总线_调用(0x0100u, 0x0001u, &问, sizeof(问), &中断就绪, sizeof(中断就绪)) < 0)
                中断就绪 = request_irq((unsigned)(32 + dev_irq), e1000e_irq_handler,
                                       IRQF_SHARED, "e1000e", NULL);
        }
        if (ioapic_route_irq((uint8_t)dev_irq, (uint8_t)(32 + dev_irq), 1) == 0 &&
            中断就绪 == 0) {
            e1_wr(g_e1000e.mmio, E1000_IMS,
                  IMS_RXT0 | IMS_RXO | IMS_RXDMT0 | IMS_TXDW);
            g_e1000e.irq = (int)dev_irq;
            printk("e1000e: 中断已启用 IRQ=%u -> 向量%u (事件驱动收包)\n",
                   dev_irq, 32 + dev_irq);
        } else {
            printk("e1000e: 中断注册失败, 退回 tick 轮询\n");
        }
    } else {
        printk("e1000e: 无可用 INTx(irq=%u), 退回 tick 轮询\n", dev_irq);
    }
    return 0;
}

/* 发送一个数据包 */
int e1000e_tx_packet(const void *buf, uint16_t len) {
    if (!g_e1000e.valid) return -1;
    if (!buf || len == 0 || len > 2048) return -1;   /* 缓冲是 2KB, 越界即拒 */
    /* 取下一个 Tx 描述符 */
    uint32_t idx = g_e1000e.tx_head % E1000_NUM_TX;
    struct e1000_tx_desc *d = &g_e1000e.tx[idx];
    /* 【复用预分配缓冲】不再每包 page_alloc_contig —— 见 struct 里 TX 固定环说明。
       缓冲在 init 时一次分好并与描述符 addr 绑定, 此处只写数据。 */
    void *txbuf = g_e1000e.tx_buf[idx];
    if (!txbuf) return -1;
    memcpy(txbuf, buf, len);
    /* ========================================================================
     * 【不要在这里写 d->addr —— 修复的真实回归】
     * ------------------------------------------------------------------------
     * 此处原有 `d->addr = (uint64_t)(uintptr_t)txbuf;`，它把【高半区虚拟地址】
     * 写进描述符，覆盖了 init 时（:240）已经写好的物理地址。
     *
     * 后果：硬件按一个不存在的物理地址去取发送数据 ⇒ 发送描述符永远拿不到
     *   数据、DD 位置不上、发送超时。这是"帧: 收 0 发 N"中【发送侧】的真正
     *   根因，且它与本文件 :217-219 的 DMA 说明、:312-313 的注释完全矛盾 ——
     *   典型症状是"自检通过、真实发包失败"：因为 e1000e_tx_selftest 走的是
     *   正确的 e1_dma() 路径，而热路径走了这条错误的。
     *
     * 为什么删掉就够：init 时已为每个描述符绑定物理地址（:240），
     *   且 TX 缓冲是【固定环】（每槽一块 2KB，永不复用别处），
     *   所以物理地址在整个生命周期内不变，热路径无需、也不该再写 addr。
     * ====================================================================== */
    d->length = len;
    d->cmd = TXD_CMD_EOP | TXD_CMD_IFCS | TXD_CMD_RS;
    d->status = 0;
    /* 推进 TDT */
    g_e1000e.tx_head = (g_e1000e.tx_head + 1) % E1000_NUM_TX;
    e1_wr(g_e1000e.mmio, E1000_TDT, g_e1000e.tx_head);
    /* 等待完成 */
    int t = 0;
    while (!(d->status & TXD_DD) && t++ < 1000) udelay(100);
    return (t < 1000) ? 0 : -1;
}

/* ============================================================================
 * 网卡寄存器级诊断 —— 用于定位"帧: 收 0 发 4"（包发不出去/收不回来）
 * ----------------------------------------------------------------------------
 * 光看协议栈的收发计数不足以判断故障层：计数在协议栈侧自增，与硬件是否真的
 * 收发了无关。本函数读【硬件寄存器与描述符状态】，把故障定位到具体一层：
 *   · TCTL.EN=0        -> 发送器未使能（配置问题）
 *   · 所有 TX 描述符 DD=0 -> 硬件从未完成任何发送（包没出去，或 TDT 没生效）
 *   · 有 TX 描述符 DD=1   -> 硬件确实发过包（问题在对端/接收侧）
 *   · RDH 不为 0        -> 硬件收到过包（问题在驱动取包/上交协议栈）
 *   · RDT=0 且 RDH=0    -> 接收环可能无可用描述符（软件没给硬件留位置）
 * STATUS 的 bit1 是 Link Up，可判断链路是否真的起来了。
 * ==========================================================================*/
int e1000e_diag(char *out, int cap) {
    if (!out || cap < 64) return -1;
    if (!g_e1000e.valid) {
        int n = snprintf(out, (size_t)cap, "e1000e: 未初始化");
        return n;
    }
    /* MMIO 页表映射可能已被回收/覆盖。valid 只说明"初始化
       成功过"，不代表此刻仍可安全读取；先只读探测，避免把诊断接口变成
       内核 #PF 的触发点。描述符环同理（后面要遍历 status）。 */
    extern int pt_is_mapped(uint64_t virt);
    if (!g_e1000e.mmio || !g_e1000e.rx || !g_e1000e.tx ||
        !pt_is_mapped((uint64_t)(uintptr_t)g_e1000e.mmio + 8))
        return snprintf(out, (size_t)cap, "e1000e: MMIO 映射丢失(禁止读取)");
    uint32_t st   = e1_rd(g_e1000e.mmio, E1000_STATUS);
    uint32_t tctl = e1_rd(g_e1000e.mmio, E1000_TCTL);
    uint32_t rctl = e1_rd(g_e1000e.mmio, E1000_RCTL);
    uint32_t tdh  = e1_rd(g_e1000e.mmio, E1000_TDH);
    uint32_t tdt  = e1_rd(g_e1000e.mmio, E1000_TDT);
    uint32_t rdh  = e1_rd(g_e1000e.mmio, E1000_RDH);
    uint32_t rdt  = e1_rd(g_e1000e.mmio, E1000_RDT);

    /* 统计 TX 描述符中 DD（发送完成）置位的个数 */
    int tx_dd = 0;
    for (int i = 0; i < E1000_NUM_TX; i++)
        if (g_e1000e.tx[i].status & TXD_DD) tx_dd++;

    /* 统计 RX 描述符中 DD（收到包）置位的个数 */
    int rx_dd = 0;
    for (int i = 0; i < E1000_NUM_RX; i++)
        if (g_e1000e.rx[i].status & RXD_DD) rx_dd++;

    int n = snprintf(out, (size_t)cap,
        "  [网卡寄存器诊断]\n"
        "    STATUS=%08x (LinkUp=%d)  TCTL=%08x(EN=%d)  RCTL=%08x(EN=%d)\n"
        "    TDH=%u TDT=%u  RDH=%u RDT=%u\n"
        "    TX 描述符 DD=1 的个数: %d / %d   %s\n"
        "    RX 描述符 DD=1 的个数: %d / %d\n",
        st, (st >> 1) & 1, tctl, (tctl >> 1) & 1, rctl, (rctl >> 1) & 1,
        tdh, tdt, rdh, rdt,
        tx_dd, E1000_NUM_TX,
        tx_dd ? "=> 硬件确实完成过发送" : "=> 硬件【从未】完成发送（包没出去）",
        rx_dd, E1000_NUM_RX);
    return n;
}

/* ============================================================================
 * 发送路径自检 —— 直接驱动硬件发一个最小以太网帧，并报告每一环的结果。
 * ----------------------------------------------------------------------------
 * 为什么需要它：netstat 显示 TDH==TDT（硬件从未取走描述符），但配置位全对
 * （TCTL.EN=1 / LinkUp=1），且 MMIO 读写本身正常（TCTL 能读回 0xa）。
 * 只能逐环验证才能定位：描述符字段 → 写 TDT 的可见性 → 硬件是否置 DD。
 * 本函数不经过协议栈，因此能把"发送硬件路径"与"协议栈组包"彻底分开。
 * ==========================================================================*/
int e1000e_tx_selftest(char *out, int cap) {
    if (!out || cap < 64) return -1;
    if (!g_e1000e.valid) return snprintf(out, (size_t)cap, "e1000e: 未初始化");

    /* ① 读回当前寄存器基线 */
    uint32_t tdh0 = e1_rd(g_e1000e.mmio, E1000_TDH);
    uint32_t tdt0 = e1_rd(g_e1000e.mmio, E1000_TDT);
    uint32_t tctl = e1_rd(g_e1000e.mmio, E1000_TCTL);
    uint32_t tdb = e1_rd(g_e1000e.mmio, E1000_TDBAL);

    /* ② 构造一个 60 字节最小帧（广播 + 全 0xA5 载荷），写入当前 TX 槽缓冲 */
    uint32_t idx = (tdt0 % E1000_NUM_TX);
    struct e1000_tx_desc *d = &g_e1000e.tx[idx];
    void *buf = g_e1000e.tx_buf[idx];
    if (!buf) return snprintf(out, (size_t)cap, "TX 缓冲[%u] 为空", idx);
    uint8_t *p = (uint8_t *)buf;
    for (int i = 0; i < 6; i++) p[i] = 0xFF;                 /* 目的: 广播 */
    for (int i = 6; i < 12; i++) p[i] = g_e1000e.mac[i - 6]; /* 源: 本机 MAC */
    p[12] = 0x88; p[13] = 0xB5;                              /* 实验 EtherType */
    for (int i = 14; i < 60; i++) p[i] = 0xA5;

    /* ③ 填描述符（顺序：先数据/字段，最后 cmd，与硬件语义一致）
       【DMA 地址必须是物理地址】原为 (uint64_t)(uintptr_t)buf（虚拟）——
       这正是发送失败的原因：硬件按不存在的物理地址取数据，DD 永不置位。 */
    uint64_t addr_before = d->addr;
    d->addr   = e1_dma(buf);
    d->length = 60;
    d->status = 0;
    d->cmd    = TXD_CMD_EOP | TXD_CMD_IFCS | TXD_CMD_RS;

    /* ④ 写 TDT 通知硬件（这是"门铃"） */
    uint32_t next = (tdt0 + 1) % E1000_NUM_TX;
    e1_wr(g_e1000e.mmio, E1000_TDT, next);

    /* ⑤ 轮询硬件是否置 DD（最多 ~200ms） */
    int waited = 0;
    while (!(d->status & TXD_DD) && waited < 2000) { udelay(100); waited++; }

    uint32_t tdh1 = e1_rd(g_e1000e.mmio, E1000_TDH);
    uint32_t tdt1 = e1_rd(g_e1000e.mmio, E1000_TDT);

    /* A3 修复: 自检直接推了硬件 TDT, 必须同步软件 tx_head——否则热路径
       写 slot0/推 TDT=1 与硬件尾错位, 第一笔真包永远不被取走(DD 轮询超时) */
    g_e1000e.tx_head = next;

    return snprintf(out, (size_t)cap,
        "  [发送自检] idx=%u\n"
        "    描述符 addr: 原=%lx 现=%lx(物理)  len=%u cmd=%02x\n"
        "    TDT: %u -> 写入 %u -> 读回 %u   TDH: %u -> %u\n"
        "    TCTL=%08x  TDBAL=%08x(环基址低32)\n"
        "    DD 位: %s (等 %d x100us)\n"
        "    描述符 status=%02x  错误位: %s\n"
        "    => %s\n",
        idx,
        (unsigned long)addr_before, (unsigned long)d->addr,
        (unsigned)d->length, (unsigned)d->cmd,
        tdt0, next, tdt1, tdh0, tdh1,
        tctl, tdb,
        (d->status & TXD_DD) ? "已置位(硬件处理了描述符)" : "【未置位】",
        waited,
        (unsigned)d->status, e1_tx_err_str(d->status),
        (d->status & TXD_DD) ? "描述符被硬件处理（是否为真发送见错误位）" :
        (tdt1 != next ? "TDT 写入未生效(MMIO 问题)" :
         (tdh1 == tdh0 ? "硬件未推进 TDH —— 描述符未被取走" :
          "TDH 推进了但 DD 未置位")));
}

/* 轮询接收, 返回收到的字节数(单包), data 至少 2048 字节; 无包返回 0 */
int e1000e_rx_poll(void *data, int maxlen) {
    if (!g_e1000e.valid || !data || maxlen <= 0) return -1;
    uint32_t idx = g_e1000e.rx_head % E1000_NUM_RX;
    struct e1000_rx_desc *d = &g_e1000e.rx[idx];
    if (!(d->status & RXD_DD)) return 0;   /* 无包 */
    if (d->errors) {                       /* CRC/对齐等错误帧: 丢弃不上交协议栈 */
        d->status = 0;
        g_e1000e.rx_head = (g_e1000e.rx_head + 1) % E1000_NUM_RX;
        uint32_t rdt = (g_e1000e.rx_head == 0) ? (E1000_NUM_RX - 1) : (g_e1000e.rx_head - 1);
        e1_wr(g_e1000e.mmio, E1000_RDT, rdt);
        return 0;
    }
    /* 【DMA 地址 ≠ CPU 指针】d->addr 是 init 时写入的【物理地址】，
       旧实现把它强转成 void* 直接 memcpy —— 在高半区映射下那是完全
       不同的地址空间，读到的是无关内存甚至 #PF。改用 init 保存的虚拟地址。 */
    void *src = g_e1000e.rx_buf[idx];
    if (!src) return -1;
    uint16_t len = d->length;
    if (len > 2048) len = 2048;            /* 缓冲 2KB，钳住异常的硬件长度 */
    if ((int)len > maxlen) len = (uint16_t)maxlen;
    memcpy(data, src, len);
    /* 该描述符回收: 清 DD 位, 推进 RDT */
    d->status = 0;
    g_e1000e.rx_head = (g_e1000e.rx_head + 1) % E1000_NUM_RX;
    uint32_t rdt = (g_e1000e.rx_head == 0) ? (E1000_NUM_RX - 1) : (g_e1000e.rx_head - 1);
    e1_wr(g_e1000e.mmio, E1000_RDT, rdt);
    return (int)len;
}

/* 导出 MAC 给协议栈（源 MAC 必须 = 网卡真实 MAC，否则 QEMU 收包过滤丢弃回包） */
int e1000e_get_mac(uint8_t out[6]) {
    if (!g_e1000e.valid || !out) return -1;
    for (int i = 0; i < 6; i++) out[i] = g_e1000e.mac[i];
    return 0;
}

/* 网卡轮询收包入口（供协议栈/终端空闲循环调用）：收到一包即上交协议栈 */
/* 【重入保护】tick 与中断上半部都在 IF=0 里跑，天然互斥；但本函数同样会被
   用户态（导出的 "e1000e_poll"）在 IF=1 的上下文里调用，此时网卡中断可能
   插进来 → 静态 rxbuf 被两路同时写、RX 尾指针被双推进（重复上交/截断的帧）。
   用一个执行者标志 + pending 标记串行化：被打断的一路只登记，由持旗者补跑。 */
static volatile int g_e1000e_polling;
static volatile int g_e1000e_pending;
static void e1000e_poll_once(void) {
    static uint8_t rxbuf[2048];   /* 与 RX 描述符缓冲同宽, 防 >1514 帧(VLAN 等)被静默截断 */
    int n = e1000e_rx_poll(rxbuf, sizeof(rxbuf));
    if (n > 0) {
        struct sk_buff *skb = alloc_skb((uint16_t)n, GFP_ATOMIC);
        if (skb) {
            /* skb_put 越界会返回 NULL，直接喂给 memcpy 就是写 NULL。
               这里分配长度与 n 等长、正常不可达，属防御性判空：取不到就丢包。 */
            unsigned char *dst = skb_put(skb, (uint16_t)n);
            if (!dst) {
                kfree_skb(skb);
            } else {
                memcpy(dst, rxbuf, (uint16_t)n);
                extern void netif_receive_packet(struct sk_buff *skb);
                netif_receive_packet(skb);
            }
        }
    }
}
void e1000e_poll(void) {
    if (!g_e1000e.valid) return;
    if (g_e1000e_polling) { g_e1000e_pending = 1; return; }
    g_e1000e_polling = 1;
    for (int round = 0; round < 8; round++) {
        g_e1000e_pending = 0;
        e1000e_poll_once();
        if (!g_e1000e_pending || !g_e1000e.valid) break;
    }
    g_e1000e_polling = 0;
}

/* ==================== 驱动自注册 ====================
   不再由驱动管理器内置表点名；由本文件自己把初始化函数登记进运行时表。
   类别 4、优先级 51、延迟探测 1。 */
int e1000e_模块注册总线(void)
{
    extern int 驱动_自注册(const char *, int (*)(void), uint32_t, uint32_t, int);
    return 驱动_自注册("Intel e1000e网卡", e1000e_init, 4u, 51u, 1);
}

