// ============================================================================
/* 注释规则：二字词语，四字成语，五字短语，极简明了，只述所为，不作解释。 */
// AuraOS virtio-net 驱动 —— 全自研（legacy 接口）
// 功能: PCI 扫描 -> IO 寄存器 -> 特性协商(MAC) -> 双 virtqueue(0=RX 1=TX) -> 收发
// 提供: virtio_net_init() / virtio_net_tx_packet() / virtio_net_rx_poll() / virtio_net_poll()
// 说明: 与 virtio_blk 同为 legacy 寄存器布局；不协商 mergeable-rxbuf，
//       故接收头固定 10 字节，紧跟以太网帧。
// 适配Aura调度引擎
// ============================================================================

#include <stdint.h>
#include <stddef.h>
#include <string.h>
#include "Aura内核唯一总契约头.h"

extern int pci_device_total(void);
extern struct pci_device *pci_device_at(int i);
extern void *page_alloc_contig(size_t bytes);
extern uint64_t aura_virt_to_phys(const void *virt);
extern void udelay(uint32_t us);

/* ---- legacy virtio PCI 寄存器 ---- */
#define VIRTIO_PCI_HOST_FEATURES  0x00
#define VIRTIO_PCI_GUEST_FEATURES 0x04
#define VIRTIO_PCI_QUEUE_PFN      0x08
#define VIRTIO_PCI_QUEUE_SIZE     0x0C
#define VIRTIO_PCI_QUEUE_SEL      0x0E
#define VIRTIO_PCI_QUEUE_NOTIFY   0x10
#define VIRTIO_PCI_STATUS         0x12
#define VIRTIO_PCI_ISR            0x13
#define VIRTIO_PCI_DEV_CFG        0x14   /* net: MAC[6]，需协商 F_MAC */

#define VIRTIO_STATUS_ACK       0x01
#define VIRTIO_STATUS_DRIVER    0x02
#define VIRTIO_STATUS_DRIVER_OK 0x04
#define VIRTIO_STATUS_FEAT_OK   0x08

#define VIRTIO_NET_F_MAC        (1u << 5)

#define VDESC_F_NEXT   1
#define VDESC_F_WRITE  2

#define VN_Q_MAX       256
#define VN_RX_BUFS     16
#define VN_HDR_LEN     10                      /* virtio_net_hdr (无 mergeable) */
#define VN_RX_BUF      2048                    /* hdr + 1514 + 余量 */
#define VN_TX_BUF      2048
#define VN_QUEUE_RX    0
#define VN_QUEUE_TX    1

static struct {
    uint16_t  io;
    int       valid;
    uint8_t   mac[6];

    uint16_t *rxdesc, *rxavail, *rxused;
    uint16_t  rx_qsize, rx_last_used;
    void     *rxbuf[VN_RX_BUFS];

    uint16_t *txdesc, *txavail, *txused;
    uint16_t  tx_qsize, tx_last_used;
    void     *txbuf;
} g_vn;

/* ---- 端口 IO ---- */
static inline void vn_outb(uint16_t p, uint8_t v) { __asm__ __volatile__("outb %0, %1" :: "a"(v), "Nd"(p)); }
static inline uint8_t vn_inb(uint16_t p) { uint8_t v; __asm__ __volatile__("inb %1, %0" : "=a"(v) : "Nd"(p)); return v; }
static inline void vn_outw(uint16_t p, uint16_t v) { __asm__ __volatile__("outw %0, %1" :: "a"(v), "Nd"(p)); }
static inline uint16_t vn_inw(uint16_t p) { uint16_t v; __asm__ __volatile__("inw %1, %0" : "=a"(v) : "Nd"(p)); return v; }
static inline void vn_outl(uint16_t p, uint32_t v) { __asm__ __volatile__("outl %0, %1" :: "a"(v), "Nd"(p)); }
static inline uint32_t vn_inl(uint16_t p) { uint32_t v; __asm__ __volatile__("inl %1, %0" : "=a"(v) : "Nd"(p)); return v; }

/* 描述符表按 16 位字手工寻址，尺寸/对齐与设备约定无关 */
static inline void vn_desc_set(uint16_t *tbl, int i, uint64_t addr, uint32_t len,
                               uint16_t flags, uint16_t next) {
    uint16_t *w = tbl + i * 8;
    w[0] = (uint16_t)(addr & 0xFFFF);
    w[1] = (uint16_t)(addr >> 16);
    w[2] = (uint16_t)(addr >> 32);
    w[3] = (uint16_t)(addr >> 48);
    w[4] = (uint16_t)(len & 0xFFFF);
    w[5] = (uint16_t)(len >> 16);
    w[6] = flags;
    w[7] = next;
}

/* 建立一条队列并交出 PFN。布局: desc -> avail -> used(页对齐)，与规范一致 */
static int vn_setup_queue(uint16_t io, uint16_t sel,
                          uint16_t **desc, uint16_t **avail, uint16_t **used,
                          uint16_t *qsize) {
    vn_outw(io + VIRTIO_PCI_QUEUE_SEL, sel);
    uint16_t qsz = vn_inw(io + VIRTIO_PCI_QUEUE_SIZE);
    if (qsz < 4 || qsz > VN_Q_MAX) return -1;

    uint32_t desc_bytes  = 16u * qsz;
    uint32_t avail_bytes = 6u + 2u * qsz;
    uint32_t used_off    = (desc_bytes + avail_bytes + 4095u) & ~4095u;
    uint32_t bytes       = used_off + 6u + 8u * qsz;

    uint8_t *ring = page_alloc_contig(bytes);
    if (!ring) return -1;
    memset(ring, 0, bytes);

    *desc  = (uint16_t *)ring;
    *avail = (uint16_t *)(ring + desc_bytes);
    *used  = (uint16_t *)(ring + used_off);
    *qsize = qsz;

    vn_outl(io + VIRTIO_PCI_QUEUE_PFN, (uint32_t)(aura_virt_to_phys(ring) >> 12));
    return 0;
}

/* 把第 id 个 RX 描述符重新挂回 avail */
static void vn_rx_submit(uint16_t *avail, uint16_t qsize, uint16_t id) {
    uint16_t ai = avail[1];
    avail[2 + (uint16_t)(ai % qsize)] = id;
    __sync_synchronize();
    avail[1] = (uint16_t)(ai + 1);
}

/* 【轮询 → 事件驱动】virtio-net 中断上半部。
   读 legacy ISR(0x13) 即清中断；非 0 说明确实有队列事件，立即跑下半部。
   与 e1000e 同理：运行在 BSP 的 IF=0 中断上下文，与 tick 里的
   virtio_net_poll() 同核串行，协议栈不会被重入。
   g_vn_irq = -1 表示没有中断通路，收包继续由 tick 兜底轮询。 */
static int g_vn_irq = -1;
extern void virtio_net_poll(void);
/* tick 侧判据：1=中断在跑，tick 只需低频兜底。 */
int virtio_net_irq_active(void) { return g_vn_irq > 0; }
static int vn_irq_handler(int irq, void *dev_id) {
    (void)irq; (void)dev_id;
    if (!g_vn.valid) return 0;
    uint8_t isr = vn_inb((uint16_t)(g_vn.io + VIRTIO_PCI_ISR));
    if (!isr) return 0;
    virtio_net_poll();
    return 1;
}

int virtio_net_init(void) {
    memset(&g_vn, 0, sizeof(g_vn));
    g_vn_irq = -1;

    int total = pci_device_total();
    uint16_t io = 0;
    uint32_t dev_irq = 0;
    for (int i = 0; i < total; i++) {
        struct pci_device *dev = pci_device_at(i);
        if (!dev) continue;
        if (dev->vendor_id != 0x1AF4) continue;
        if (dev->device_id != 0x1000 && dev->device_id != 0x1041) continue;
        uint32_t b0 = dev->bar[0];
        if (!(b0 & 0x1)) continue;                 /* 无 IO BAR ⇒ 现代独占，跳过 */
        io = (uint16_t)(b0 & ~0x3u);
        dev_irq = dev->irq;                        /* 配置空间 0x3C 的 INTx 线 */
        break;
    }
    if (!io) return -1;

    vn_outb(io + VIRTIO_PCI_STATUS, 0);
    for (int i = 0; i < 1000 && vn_inb(io + VIRTIO_PCI_STATUS) != 0; i++) udelay(100);
    vn_outb(io + VIRTIO_PCI_STATUS, VIRTIO_STATUS_ACK | VIRTIO_STATUS_DRIVER);

    /* 只协商 MAC：可读设备配置区的前 6 字节拿到稳定 MAC，避免随机地址 */
    uint32_t host_feat = vn_inl((uint16_t)(io + VIRTIO_PCI_HOST_FEATURES));
    uint32_t guest_feat = (host_feat & VIRTIO_NET_F_MAC) ? VIRTIO_NET_F_MAC : 0;
    vn_outl(io + VIRTIO_PCI_GUEST_FEATURES, guest_feat);
    vn_outb(io + VIRTIO_PCI_STATUS,
            VIRTIO_STATUS_ACK | VIRTIO_STATUS_DRIVER | VIRTIO_STATUS_FEAT_OK);
    if (!(vn_inb(io + VIRTIO_PCI_STATUS) & VIRTIO_STATUS_FEAT_OK)) {
        printk("virtio-net: 特性协商失败\n");
        return -1;
    }

    if (vn_setup_queue(io, VN_QUEUE_RX, &g_vn.rxdesc, &g_vn.rxavail, &g_vn.rxused, &g_vn.rx_qsize) != 0) {
        printk("virtio-net: RX 队列建立失败\n");
        return -1;
    }
    if (vn_setup_queue(io, VN_QUEUE_TX, &g_vn.txdesc, &g_vn.txavail, &g_vn.txused, &g_vn.tx_qsize) != 0) {
        printk("virtio-net: TX 队列建立失败\n");
        return -1;
    }

    /* RX 预填：每块缓冲一个描述符，整块交给设备写 */
    int nbuf = (g_vn.rx_qsize < VN_RX_BUFS) ? g_vn.rx_qsize : VN_RX_BUFS;
    for (int i = 0; i < nbuf; i++) {
        void *b = page_alloc_contig(VN_RX_BUF);
        if (!b) { nbuf = i; break; }
        g_vn.rxbuf[i] = b;
        vn_desc_set(g_vn.rxdesc, i, aura_virt_to_phys(b), VN_RX_BUF, VDESC_F_WRITE, 0);
        vn_rx_submit(g_vn.rxavail, g_vn.rx_qsize, (uint16_t)i);
    }
    if (nbuf <= 0) { printk("virtio-net: RX 缓冲分配失败\n"); return -1; }

    g_vn.txbuf = page_alloc_contig(VN_TX_BUF);
    if (!g_vn.txbuf) { printk("virtio-net: TX 缓冲分配失败\n"); return -1; }
    memset(g_vn.txbuf, 0, VN_TX_BUF);

    vn_outb(io + VIRTIO_PCI_STATUS,
            VIRTIO_STATUS_ACK | VIRTIO_STATUS_DRIVER |
            VIRTIO_STATUS_FEAT_OK | VIRTIO_STATUS_DRIVER_OK);

    /* 让设备开始收包 */
    vn_outw(io + VIRTIO_PCI_QUEUE_NOTIFY, VN_QUEUE_RX);

    g_vn.io = io;
    if (guest_feat & VIRTIO_NET_F_MAC) {
        for (int i = 0; i < 6; i++) g_vn.mac[i] = vn_inb((uint16_t)(io + VIRTIO_PCI_DEV_CFG + i));
    }
    g_vn.valid = 1;
    printk("virtio-net: 就绪 MAC=%02x:%02x:%02x:%02x:%02x:%02x RX=%d TX=%u\n",
           g_vn.mac[0], g_vn.mac[1], g_vn.mac[2], g_vn.mac[3], g_vn.mac[4], g_vn.mac[5],
           nbuf, (unsigned)g_vn.tx_qsize);

    /* 【轮询 → 事件驱动】接上 INTx：
       IO-APIC 路由 → request_irq → handler 读 ISR 清中断后立即收包。
       失败则保持 g_vn_irq = -1，由 PIT tick 兜底轮询（功能不受影响）。 */
    if (dev_irq > 0 && dev_irq < 16) {
        extern int ioapic_route_irq(uint8_t irq, uint8_t vector, int unmask);
        extern int request_irq(unsigned int irq, irq_handler_t h, unsigned long flags,
                               const char *name, void *dev_id);
        if (ioapic_route_irq((uint8_t)dev_irq, (uint8_t)(32 + dev_irq), 1) == 0 &&
            request_irq((unsigned)(32 + dev_irq), vn_irq_handler,
                        IRQF_SHARED, "virtio-net", NULL) == 0) {
            g_vn_irq = (int)dev_irq;
            printk("virtio-net: 中断已启用 IRQ=%u -> 向量%u (事件驱动收包)\n",
                   dev_irq, 32 + dev_irq);
        } else {
            printk("virtio-net: 中断注册失败, 退回 tick 轮询\n");
        }
    } else {
        printk("virtio-net: 无可用 INTx(irq=%u), 退回 tick 轮询\n", dev_irq);
    }
    return 0;
}

int virtio_net_ready(void) {
    return g_vn.valid;
}

/* 发一帧：hdr(10) + 数据 走单描述符，轮询完成 */
int virtio_net_tx_packet(const void *buf, uint16_t len) {
    if (!g_vn.valid || !buf || len == 0) return -1;
    if ((uint32_t)len + VN_HDR_LEN > VN_TX_BUF) return -1;

    uint8_t *p = (uint8_t *)g_vn.txbuf;
    memset(p, 0, VN_HDR_LEN);                       /* hdr 全零：无 offload */
    memcpy(p + VN_HDR_LEN, buf, len);

    vn_desc_set(g_vn.txdesc, 0, aura_virt_to_phys(g_vn.txbuf),
                (uint32_t)len + VN_HDR_LEN, 0, 0);

    uint16_t ai = g_vn.txavail[1];
    g_vn.txavail[2 + (uint16_t)(ai % g_vn.tx_qsize)] = 0;
    __sync_synchronize();
    g_vn.txavail[1] = (uint16_t)(ai + 1);

    vn_outw(g_vn.io + VIRTIO_PCI_QUEUE_NOTIFY, VN_QUEUE_TX);

    uint16_t want = (uint16_t)(g_vn.tx_last_used + 1);
    int guard = 0;
    while (g_vn.txused[1] != want) {
        if (++guard > 200000) return -1;            /* 约 2 秒 */
        udelay(10);
    }
    g_vn.tx_last_used = want;
    return 0;
}

/* 取一帧：返回帧长，0=无包，<0=未就绪 */
int virtio_net_rx_poll(void *data, int maxlen) {
    if (!g_vn.valid) return -1;
    if (g_vn.rxused[1] == g_vn.rx_last_used) return 0;   /* 无新完成项 */

    uint16_t ui = (uint16_t)(g_vn.rx_last_used % g_vn.rx_qsize);
    uint32_t *u = (uint32_t *)g_vn.rxused;
    uint32_t id  = u[1 + ui * 2];                  /* used_elem.id */
    uint32_t len = u[2 + ui * 2];                  /* used_elem.len */
    g_vn.rx_last_used = (uint16_t)(g_vn.rx_last_used + 1);

    int n = 0;
    if (id < VN_RX_BUFS && g_vn.rxbuf[id] && len > VN_HDR_LEN) {
        n = (int)len - VN_HDR_LEN;
        if (n > maxlen) n = maxlen;                 /* 截断而不是丢弃整帧 */
        if (data && n > 0) memcpy(data, (uint8_t *)g_vn.rxbuf[id] + VN_HDR_LEN, (size_t)n);
        else n = 0;
    }
    /* 归还缓冲，设备可继续写入该槽 */
    vn_rx_submit(g_vn.rxavail, g_vn.rx_qsize, (uint16_t)id);
    vn_outw(g_vn.io + VIRTIO_PCI_QUEUE_NOTIFY, VN_QUEUE_RX);
    return n;
}

/* 时钟 tick 调用：排空设备并投递到协议栈（与 e1000e_poll 同形） */
/* 【重入保护】与 e1000e_poll 同理：tick/中断上半部 IF=0 互斥，但用户态版本
   会在 IF=1 下执行，可被中断插进来争用静态 rxbuf 与 avail 索引。 */
static volatile int g_vn_polling;
static volatile int g_vn_pending;
static void virtio_net_poll_once(void) {
    static uint8_t rxbuf[2048];
    int budget = 8;                                  /* 单次 tick 最多 8 帧，防饿死其它任务 */
    while (budget-- > 0) {
        int n = virtio_net_rx_poll(rxbuf, sizeof(rxbuf));
        if (n <= 0) break;
        struct sk_buff *skb = alloc_skb((uint16_t)n, GFP_ATOMIC);
        if (!skb) break;
        /* skb_put 越界返回 NULL：先判空再 memcpy，否则就是往地址 0 写数据。
           缓冲已归还设备，这里丢包即可，不重试本帧。 */
        unsigned char *dst = skb_put(skb, (uint16_t)n);
        if (!dst) {
            kfree_skb(skb);
            continue;
        }
        memcpy(dst, rxbuf, (uint16_t)n);
        extern void netif_receive_packet(struct sk_buff *skb);
        netif_receive_packet(skb);
    }
}
void virtio_net_poll(void) {
    if (!g_vn.valid) return;
    if (g_vn_polling) { g_vn_pending = 1; return; }
    g_vn_polling = 1;
    for (int round = 0; round < 8; round++) {
        g_vn_pending = 0;
        virtio_net_poll_once();
        if (!g_vn_pending || !g_vn.valid) break;
    }
    g_vn_polling = 0;
}

/* ==================== 驱动自注册 ====================
   不再由驱动管理器内置表点名；由本文件自己把初始化函数登记进运行时表。
   类别 4、优先级 50、延迟探测 1。 */
int virtio_net_模块注册总线(void)
{
    extern int 驱动_自注册(const char *, int (*)(void), uint32_t, uint32_t, int);
    return 驱动_自注册("virtio-net网卡", virtio_net_init, 4u, 50u, 1);
}

