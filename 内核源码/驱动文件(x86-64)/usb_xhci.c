// ============================================================================
/* 注释规则：二字词语，四字成语，五字短语，极简明了，只述所为，不作解释。 */
// AuraOS USB xHCI 驱动 (自研, 参考 xHCI 1.2 公开规范)
//   实现最小 xHCI 控制器 + HID 键盘, 让真实笔记本(Y9000P)的 USB 键盘可用。
//   轮询事件环模式(仿系统内 ps2_input_poll / ne2k_poll 风格), 不依赖中断路由,
//   先在 QEMU(-device nec-usb-xhci -device usb-kbd)验证, 再上真机。
//
//   结构: DCBAA / 命令环 / 事件环 / 设备上下文(Input: 8 槽)
//   流程: 复位 → 建环 → 运行 → 端口轮询连接 → Enable Slot
//         → 控制传输读设备/配置描述符 → Address Device → Configure Endpoint
//         → 中断 IN 传输 → HID boot 键盘报告解析
// ============================================================================

#include <stdint.h>
#include <stddef.h>
#include <string.h>
#include "Aura内核唯一总契约头.h"

/* ---------- PCI 枚举(设备枚举.c 提供) ---------- */
extern int pci_device_total(void);
extern struct pci_device *pci_device_at(int i);

/* ---------- 回调(复用上层键盘事件) ---------- */
/* keyboard_set_callback 已由 Aura内核唯一总契约头.h 声明 */

/* ---------- 内存(连续物理, 恒等映射) ---------- */
extern void *page_alloc_contig(size_t bytes);
extern int map_page_4k(uint64_t virt, uint64_t phys);

/* ==================== 常量 ==================== */
#define XHCI_MAX_SLOTS       64
#define XHCI_MAX_TRB         256

/* CAP */
#define XHCI_CAP_HCSPARAMS1  0x04
#define XHCI_CAP_HCCPARAMS1  0x08
#define XHCI_CAP_DBOFF       0x14
#define XHCI_CAP_RTSOFF      0x18

/* OPERATIONAL (cap_length 起) */
#define XHCI_OP_USBCMD       0x00
#define XHCI_OP_USBSTS       0x04
#define XHCI_OP_CRCR         0x18
#define XHCI_OP_DCBAAP       0x30
#define XHCI_OP_CONFIG       0x38
#define XHCI_OP_PORTSC       0x400

#define XHCI_CMD_RUN         0x00000001
#define XHCI_CMD_HCRST       0x00000002
#define XHCI_CMD_INTE        0x00000004
#define XHCI_STS_HCH         0x00000001
#define XHCI_STS_EINT        0x00000008   /* 事件环有未处理事件（写1清） */
#define XHCI_STS_CNR         0x00000800

#define PORTSC_CCS           0x00000001   /* bit0  连接状态            */
#define PORTSC_PED           0x00000002   /* bit1  端口使能            */
#define PORTSC_PR            0x00000010   /* bit4  端口复位            */
#define PORTSC_PRC           0x00000200   /* bit9  端口复位完成变更    */
#define PORTSC_CSC           0x00010000   /* bit16 连接状态变更        */
#define PORTSC_WRC           0x00040000   /* bit18 唤醒/resume 变更    */
#define PORTSC_SPEED_SHIFT   10           /* bit10-12 速度             */

/* TRB 类型(bit10-15) */
#define TRB_NORMAL           1
#define TRB_SETUP            2
#define TRB_DATA             3
#define TRB_STATUS           4
#define TRB_LINK             6
#define TRB_ENABLE_SLOT      9
#define TRB_DISABLE_SLOT     10
#define TRB_ADDRESS_DEV      11
#define TRB_CONFIGURE_EP     12
#define TRB_EVAL_CONTEXT     13
#define TRB_RESET_EP         14
#define TRB_SET_DEQ          16   /* Set TR Dequeue Pointer(传输超时回滚用) */
#define TRB_XFER             32   /* Transfer Event */
#define TRB_CMD_COMP         33   /* Command Completion Event */
#define TRB_PORT_STATUS      34

/* xHCI 1.2 §6.4.1：DWORD3 的字段位置。
   旧代码把 DIR / TRT / 长度塞在 bit0..bit3，而 bit0 是 Cycle（入队时被覆盖）、
   bit1..5 是控制位 ⇒ 方向、传输类型、长度全部错位。 */
#define TRB_D3_IDT           (1u << 6)   /* Setup Stage: Immediate Data，必须置 1 */
#define TRB_D3_DIR_IN        (1u << 16)  /* Data/Status Stage: 1=IN, 0=OUT */
#define TRB_D3_TRT_SHIFT     16          /* Setup Stage TRT: 0=无数据 2=OUT 3=IN */
#define TRB_D3_SETUP_LEN     (8u << 24)  /* Setup Stage 恒 8 字节(bits31:24) */
#define TRB_D2_LEN(n)        ((uint32_t)(n) & 0x1FFFFu) /* Data/Normal 长度(bits16:0) */
#define TRB_D3_TC            (1u << 1)   /* Link TRB: Toggle Cycle */
#define TRB_DIR_IN           TRB_D3_DIR_IN
#define TRB_DIR_OUT          0u
#define TRB_IOC              0x20   /* Interrupt On Completion (status bit5) */

/* 环末槽固定留给 Link TRB，可用槽数 = XHCI_MAX_TRB - 1 */
#define XHCI_RING_TRBS       (XHCI_MAX_TRB - 1)

#define EP_DIR_IN            0x80
#define EP_ADDR_SHIFT        3

/* USB 标准请求 */
#define USB_REQ_GET_DESCRIPTOR  0x06
#define USB_REQ_SET_CONFIGURATION 0x09
#define USB_DT_DEVICE           0x01
#define USB_DT_CONFIG           0x02
#define USB_DT_ENDPOINT         0x05
#define USB_DT_HID              0x21

/* 端点类型(端点上下文 EPType) */
#define EP_TYPE_INTERRUPT      3
#define EP_TYPE_INTERRUPT_IN   3
#define EP_TYPE_BULK           2

/* 默认控制端点: EP0 */
#define EP0_ADDR               0

/* HID boot 键盘报告: 8 字节 */
#define KBD_REPORT_SIZE        8
/* HID boot 鼠标报告: 3 字节(按钮 + X + Y) */
#define MOUSE_REPORT_SIZE      3

/* 键盘扫描码核心(usb_xhci.c 调用, ps2_km.c 提供) */
extern void keyboard_process_scancode(uint8_t scancode);
/* 鼠标状态更新(usb_xhci.c 调用, ps2_km.c 提供) */
extern void mouse_update_state(int16_t dx, int16_t dy, uint8_t buttons);

/* ==================== 结构 ==================== */
struct xhci_trb {
    uint32_t word0;
    uint32_t word1;
    uint32_t word2;
    uint32_t status;   /* bit0 CYC, bit10-15 TRB 类型, bit16-31 完成码等 */
};
struct xhci_slot_ctx {
    /* 【布局修复】规范 §7.2.3：Slot Context 恒为 32 字节（8 dwords）。
       原来只有 16 字节 —— 控制器会顺着读进紧邻的 EP 区域，
       于是它拿到的是"EP 上下文"当槽上下文用，设备枚举静默失败
       （无错误码、不打日志，故此前一直归因为"VM 无 xHCI 控制器"）。 */
    uint32_t word0;   /* bit0-2: context entries；bit31: 多投 */
    uint32_t word1;   /* route string(bit0-19) | speed(20-23) | type(24-31)=1 */
    uint32_t word2;   /* root hub port number / speed */
    uint32_t word3;   /* max exit latency */
    uint32_t word4;   /* rsvd */
    uint32_t word5;   /* rsvd */
    uint32_t word6;   /* rsvd */
    uint32_t word7;   /* rsvd */
};
struct xhci_ep_ctx {
    /* 【布局修复】规范 §7.2.4：EP Context 恒为 32 字节（8 dwords）。
       原来只有 16 字节 —— TR Dequeue Pointer 后面本该还有 Avg TRB Length /
       Max ESIT / 保留区，缺失导致控制器读到未定义的内容。 */
    uint32_t word0;   /* EP state / multiclad */
    uint32_t word1;   /* EP state 续 / 配置 */
    uint32_t word2;   /* TR Dequeue Pointer 低32 */
    uint32_t word3;   /* TR Dequeue Pointer 高32 */
    uint32_t word4;   /* Avg TRB Length / Max ESIT */
    uint32_t word5;   /* rsvd */
    uint32_t word6;   /* rsvd */
    uint32_t word7;   /* rsvd */
};
/* Input Context（xHCI 规范 §6.2.2 / 7.6.2）
 *
 * 【布局修复】原来这里的 Add(Context Data) 区只有 16 字节：
 *     add_flags / drop_flags / rsvd1 / rsvd2   →  slot 落在偏移 0x10
 * 但规范要求的 Add Context Data 区恒为 **32 字节（8 dwords）**：
 *     0x00 Add Flags（Drop Flags 在 bits 31:16）
 *     0x04 Drop Flags
 *     0x08..0x1F Reserved（6 dwords）
 *     0x20 Slot Context      ← 必须从 0x20 开始
 *     0x40 EP0 Context
 * 少 16 字节 ⇒ 控制器把"Slot Context"读在了 Add Flags+Drop Flags+rsvd 上，
 * 而把真正的 Slot Context 读成了 EP0 —— 表现为设备枚举"静默失败"：
 * 没有任何错误码，控制器只是不认这个 slot。本项目 USB 设备一直枚举不到，
 * 当年归因为"VM 没有 nec-usb-xhci 控制器"，这个布局错误是【更早、更隐蔽】的
 * 第二个原因（即使在真机上也会让它失效）。
 *
 * 顺带加 _Static_assert 钉死全部上下文尺寸：这些结构体是"直接交给硬件读的
 * 字节流"，布局错了没有任何编译期信号，也不会在串口日志里体现 ——
 * 属于"错了但没人知道"的一类，故用断言把它变成构建期失败。
 */
struct xhci_input_ctx {
    uint32_t add_flags;   /* Add Context Data word0 */
    uint32_t drop_flags;  /* word1 */
    uint32_t rsvd1;       /* word2 */
    uint32_t rsvd2;       /* word3 */
    uint32_t rsvd3;       /* word4 —— 以下 4 个 dword 补齐到规范的 32 字节 */
    uint32_t rsvd4;       /* word5 */
    uint32_t rsvd5;       /* word6 */
    uint32_t rsvd6;       /* word7 */
    struct xhci_slot_ctx slot;   /* 必须在偏移 0x20 */
    struct xhci_ep_ctx  ep[31];  /* DCI 1..31, 与 Device Context 对齐 */
};
struct xhci_dev_ctx {
    struct xhci_slot_ctx slot;   /* 0x00 */
    struct xhci_ep_ctx  ep[31];  /* 0x20 .. 0x3FF ⇒ 合计 1024 字节 */
};
struct xhci_erst_entry {
    uint64_t seg_base;
    uint32_t seg_size;
    uint32_t rsvd;
};

/* 布局断言：与 xHCI 规范硬性一致，不符即构建失败（见上方说明） */
_Static_assert(sizeof(struct xhci_trb)        ==  16, "xHCI TRB 必须 16 字节");
_Static_assert(sizeof(struct xhci_slot_ctx)   ==  32, "Slot Context 必须 32 字节");
_Static_assert(sizeof(struct xhci_ep_ctx)     ==  32, "EP Context 必须 32 字节");
_Static_assert(sizeof(struct xhci_erst_entry) ==  16, "ERST Entry 必须 16 字节");
_Static_assert(sizeof(struct xhci_dev_ctx)   == 1024, "Device Context 必须 1024 字节(0x400)");
_Static_assert(offsetof(struct xhci_input_ctx, slot) == 0x20,
               "Input Context 的 Slot Context 必须从偏移 0x20 开始(Add Context Data 恒 32 字节)");
_Static_assert(offsetof(struct xhci_dev_ctx,  ep)   == 0x20,
               "Device Context 的 EP0 Context 必须从偏移 0x20 开始");

struct xhci_event_ring {
    struct xhci_trb *trbs;
    uint64_t seg_base_phys;
    uint32_t deq_index;
    uint32_t cc;
};

struct xhci_ctrl {
    uint8_t  bus, slot_pci, func;
    uint64_t mmio_base;
    uint32_t cap_length;
    uint32_t db_offset;
    uint32_t rt_offset;
    uint32_t max_slots;
    uint32_t max_ports;
    uint32_t page_size;

    struct xhci_trb *cmd_ring;
    uint64_t cmd_ring_phys;
    uint32_t cmd_enq;
    uint32_t cmd_cycle;

    struct xhci_event_ring ev;
    uint64_t dcbaa_phys;
    uint64_t *dcbaa;

    /* 控制传输缓冲区(共享) */
    uint8_t  *ctrl_buf;      /* 设备/配置描述符缓冲 */
    uint64_t  ctrl_buf_phys;

    /* 键盘设备 */
    int      kbd_slot;
    uint8_t  kbd_dev_addr;
    uint16_t kbd_max_packet;
    uint8_t  kbd_ep_in_addr;  /* 中断 IN 端点地址(含 0x80) */
    uint16_t kbd_ep_max_packet;
    uint8_t  kbd_buf[KBD_REPORT_SIZE];
    int      kbd_poll_pending;   /* 传输进行中 */
    uint8_t  *kbd_report_buf;    /* 中断 IN 数据缓冲 */
    uint64_t kbd_report_phys;

    /* 键盘状态 */
    uint8_t  kbd_prev_mod;
    uint8_t  kbd_prev_keys[6];

    /* 鼠标设备 ( 现代鼠标均为 USB, 走这里) */
    int      mouse_slot;
    uint8_t  mouse_dev_addr;
    uint8_t  mouse_ep_in_addr;
    uint16_t mouse_ep_max_packet;
    uint8_t  mouse_buf[MOUSE_REPORT_SIZE];
    uint8_t  *mouse_report_buf;
    uint64_t mouse_report_phys;
    uint8_t  mouse_prev[3];
    int      mouse_poll_pending;   /* 传输进行中(防止每帧重复 enqueue 导致 ring 累积) */

    /* 枚举状态机( 自研 xHCI 设备枚举) */
    int      enum_state;        /* 0=未开始 1=复位端口 2=等待端口就绪
                                   3=取描述符 4=设地址 5=取配置 6=配置设备
                                   7=配中断端点 8=开始中断轮询 9=完成 */
    uint32_t enum_port;         /* 正在枚举的端口 */
    uint32_t enum_timer;        /* 状态延时计数 */
    uint8_t  enum_dev_addr;     /* 枚举临时地址 */
    uint8_t  enum_iface;        /* 找到的 HID 接口号 */
    uint8_t  enum_ep_in;        /* 中断 IN 端点号(0x80|ep) */
    uint8_t  enum_kind;         /* 0=键盘 1=鼠标 */

    /* EP0 传输环(单键盘简化) */
    struct xhci_trb *ep0_ring;
    uint64_t ep0_phys;
    uint32_t ep0_enq;
    uint32_t ep0_cycle;

    /* 中断 IN 传输环(键盘) */
    struct xhci_trb *intr_ring;
    uint64_t intr_phys;
    uint32_t intr_enq;
    uint32_t intr_cycle;

    /* 中断 IN 传输环(鼠标, 独立 ring 避免与键盘混淆) */
    struct xhci_trb *mouse_ring;
    uint64_t mouse_ring_phys;
    uint32_t mouse_enq;
    uint32_t mouse_cycle;

    /* USB-MSC(大容量存储, 如 SATA 硬盘盒)后端支持。
       每个 MSC 设备占用独立 slot, 需要 bulk IN / bulk OUT 两个端点,
       各自独立传输环(规范: 每个 EP 一个环)。 */
    int      msc_slot;          /* 枚举到的 MSC 设备 slot(>=0 有效) */
    uint32_t msc_port;          /* 枚举到的 MSC 端口(供 poll 状态机跳过) */
    uint8_t  msc_dev_addr;
    uint8_t  msc_bulk_in_ep;    /* bulk IN 端点地址(含 0x80) */
    uint8_t  msc_bulk_out_ep;   /* bulk OUT 端点地址 */
    uint8_t  msc_max_lun;       /* Get Max LUN 返回值 */
    uint64_t msc_capacity;      /* READ CAPACITY 得到的扇区总数 */
    uint8_t  msc_ready;         /* 枚举完成标志 */

    /* bulk OUT / IN 传输环(独立) */
    struct xhci_trb *msc_out_ring;
    uint64_t msc_out_phys;
    uint32_t msc_out_enq;
    uint32_t msc_out_cycle;
    struct xhci_trb *msc_in_ring;
    uint64_t msc_in_phys;
    uint32_t msc_in_enq;
    uint32_t msc_in_cycle;
};

/* 前向声明(鼠标报告解析在文件后部定义, 主轮询/事件分发会调用) */
static void xhci_mouse_report(struct xhci_ctrl *c, const uint8_t *rep);
static void xhci_kbd_report(struct xhci_ctrl *c, const uint8_t *rep);

static struct xhci_ctrl g_xhci;
static int g_xhci_ready = 0;

/* ==================== IO/内存 ==================== */
static inline uint32_t xhci_read32(uint64_t a) { return *(volatile uint32_t *)(uintptr_t)a; }
static inline void xhci_write32(uint64_t a, uint32_t v) { *(volatile uint32_t *)(uintptr_t)a = v; }
static inline uint32_t op_read(struct xhci_ctrl *c, uint32_t off) {
    return xhci_read32(c->mmio_base + c->cap_length + off);
}
static inline void op_write(struct xhci_ctrl *c, uint32_t off, uint32_t v) {
    xhci_write32(c->mmio_base + c->cap_length + off, v);
}
static inline void db_write(struct xhci_ctrl *c, uint32_t db, uint32_t v) {
    xhci_write32(c->mmio_base + c->db_offset + db, v);
}

/* ----------------------------------------------------------------------------
 * 事件环的两个公共操作（单一真值源）
 * ----------------------------------------------------------------------------
 * 【为什么要抽出来】本文件有 4 处各自手写"推进 deq_index / 翻转 cc / 写 ERDP"，
 * 还有 3 处各自手写"判断 Transfer Event 属于哪个中断环"。回滚路径的等待循环
 * 当初漏抄了键鼠分发，一次控制传输超时就把键鼠事件吞掉 —— 同类漏改的根源
 * 就是同一语义存在多份实现。现在收敛到两个函数。 */

/* 推进一个事件槽并同步 ERDP。【调用方负责】先判断该槽确有新事件。 */
static void xhci_ev_advance(struct xhci_ctrl *c) {
    c->ev.deq_index = (c->ev.deq_index + 1) % XHCI_MAX_TRB;
    if (c->ev.deq_index == 0) c->ev.cc ^= 1;
    uint64_t erdp = c->ev.seg_base_phys + (uint64_t)c->ev.deq_index * 16;
    uint64_t erdp_reg = c->mmio_base + c->rt_offset + 0x18;
    xhci_write32(erdp_reg, (uint32_t)erdp);
    xhci_write32(erdp_reg + 4, (uint32_t)(erdp >> 32));
}

/* 识别一个 Transfer Event 是否属于键盘/鼠标中断环；是则就地分发并清 poll_pending。
   返回 1 = 键鼠事件已消费；0 = 属于 EP0/MSC 环，应交给对应等待者。
   【不推进事件环】—— 推进与否由调用方按自身策略决定（主轮询对非键鼠事件
   刻意不推进，留给 xhci_wait_xfer；等待循环则一律推进）。 */
static int xhci_dispatch_intr_event(struct xhci_ctrl *c, uint64_t ev_trb, uint8_t cc) {
    uint64_t kbase = (uint64_t)c->intr_phys;
    uint64_t ktop  = kbase + sizeof(struct xhci_trb) * XHCI_MAX_TRB;
    uint64_t mbase = (uint64_t)c->mouse_ring_phys;
    uint64_t mtop  = mbase + sizeof(struct xhci_trb) * XHCI_MAX_TRB;
    if (ev_trb >= kbase && ev_trb < ktop && c->kbd_slot >= 0) {
        if (cc == 1 && c->kbd_report_buf) xhci_kbd_report(c, c->kbd_report_buf);
        c->kbd_poll_pending = 0;       /* cc!=1(STALL 等)也清, 否则永久停轮询 */
        return 1;
    }
    if (ev_trb >= mbase && ev_trb < mtop && c->mouse_slot >= 0) {
        if (cc == 1 && c->mouse_report_buf) xhci_mouse_report(c, c->mouse_report_buf);
        c->mouse_poll_pending = 0;
        return 1;
    }
    return 0;
}

static void *xhci_alloc(size_t size, uint64_t *phys) {
    void *p = page_alloc_contig(size);
    if (p) { *phys = AURA_DMA(p); memset(p, 0, size); }
    return p;
}

/* 【环回绕】xHCI 规范要求命令环/传输环的末槽是 Link TRB：指向环首、TC=1，
   控制器读到它才回到 index 0 并翻转 Cycle。旧实现把 256 个槽全当数据 TRB 用，
   回绕时既没有 Link TRB、也不给控制器任何可识别的跳转 ⇒ 环写满即停摆。 */
static void xhci_ring_init_link(struct xhci_trb *ring, uint64_t ring_phys,
                                uint32_t cycle) {
    struct xhci_trb *l = &ring[XHCI_RING_TRBS];
    l->word0 = (uint32_t)(ring_phys & ~0xFULL);   /* 段指针 16 字节对齐 */
    l->word1 = (uint32_t)(ring_phys >> 32);
    l->word2 = 0;
    l->status = ((uint32_t)TRB_LINK << 10) | TRB_D3_TC | (cycle ? 1u : 0u);
}

/* 绕回环首时把 Link TRB 的 Cycle 位同步到新一圈（TC=1 会让控制器跨过后
   自行翻转，二者必须一致）。本驱动每笔传输都等完成事件后再入队，此刻
   控制器已跨过 Link TRB，改写它的 C 位不会与在途取指冲突。 */
static void xhci_ring_wrap(struct xhci_trb *ring, uint32_t *enq, uint32_t *cycle) {
    *enq = 0;
    *cycle ^= 1;
    struct xhci_trb *l = &ring[XHCI_RING_TRBS];
    l->status = (l->status & ~1u) | (*cycle ? 1u : 0u);
}

/* ==================== 命令环 ==================== */
static void xhci_ring_cmd(struct xhci_ctrl *c, struct xhci_trb *trb) {
    if (c->cmd_enq >= XHCI_RING_TRBS)
        xhci_ring_wrap(c->cmd_ring, &c->cmd_enq, &c->cmd_cycle);
    struct xhci_trb *slot = &c->cmd_ring[c->cmd_enq];
    slot->word0 = trb->word0;
    slot->word1 = trb->word1;
    slot->word2 = trb->word2;
    slot->status = (trb->status & ~0x1) | (c->cmd_cycle ? 1 : 0);
    c->cmd_enq++;
    db_write(c, 0, 0);   /* 命令环门铃: doorbell 0, target 必须=0(规范 §5.5.1) */
}

/* 刚提交的那条命令 TRB 的物理地址。
   Command Completion Event 的 Parameter(DWORD0/1) 正是这个地址，等待者据此
   区分"本次命令完成"与"之前残留的完成事件"。不改 xhci_ring_cmd 的签名，
   7 个既有调用点无需改动。 */
static uint64_t xhci_cmd_last_phys(struct xhci_ctrl *c) {
    if (c->cmd_enq == 0) return 0;
    return c->cmd_ring_phys + (uint64_t)(c->cmd_enq - 1) * 16;
}

/* ==================== 事件环 ==================== */
static int xhci_handle_events(struct xhci_ctrl *c, int max_events) {
    int handled = 0, guard = 0;
    while (handled < max_events && guard++ < 64) {
        struct xhci_trb *ev = &c->ev.trbs[c->ev.deq_index];
        if ((ev->status & 0x1) != c->ev.cc) break;
        uint8_t type = (ev->status >> 10) & 0x3F;
        uint8_t cc_code = (uint8_t)(ev->word2 >> 24);
        if (type == TRB_CMD_COMP) {
            /* word1 bit0-7: slot id; word2 高8: 完成码 */
            if (cc_code != 1 && cc_code != 0) { /* 1=Success */
                printk("xHCI: cmd err=0x%x slot=%u\n", cc_code, ev->status >> 24);
            }
        } else if (type == TRB_XFER) {
            uint64_t ev_trb = ((uint64_t)ev->word1 << 32) | ev->word0;
            /* 键鼠事件必须分发，否则 poll_pending 永不清、设备停轮询 */
            (void)xhci_dispatch_intr_event(c, ev_trb, cc_code);
        }
        xhci_ev_advance(c);
        handled++;
    }
    return handled;
}

/* ==================== MMIO 映射 ==================== */
/* 一律映射到高半区虚拟地址, 不再对 <4GB 做恒等映射假设。
   原因: 启动页表只恒等映射了 0-4GB 的 RAM, PCI 的 MMIO 孔(如 xHCI
   BAR 0x81406000)并不在恒等映射区内——直接把物理地址当虚拟地址读会
   得到 0xFFFFFFFF, 使 HCRST 位永远为 1、reset 永远超时(原 xHCI 与
   e1000e 的 <4GB 直返 phys 分支正是裸机/VM 下控制器起不来的根因)。
   AHCI/NVMe 早已用"高半区 map"的正确路子, 这里对齐。 */
static uint64_t xhci_map_mmio(uint64_t phys) {
    /* 4K 页 × 16 = 64KB: cap+op+runtime+doorbell 足够, 不再大页过映射 */
    uint64_t virt_base = 0xFFFF810000000000ULL;
    uint64_t phys_aligned = phys & ~0xFFFULL;
    uint64_t off = phys - phys_aligned;
    for (uint64_t i = 0; i < 16; i++)
        if (map_page_4k(virt_base + (i << 12), phys_aligned + (i << 12)) != 0)
            return 0;
    return virt_base + off;
}

/* ==================== 控制器初始化 ==================== */
/* 真机常见卡点——xHCI 被 BIOS/UEFI 以"USB Legacy Support"名义占有,
   若 OS 不显式接管所有权, HCRST 会被固件忽略(控制器不复位), 表现为 reset
   超时。这里沿扩展能力链表找到 Legacy Support 能力, 置 OS Owned 信号并等待
   BIOS 释放。无该能力或 BIOS 未占有时直接返回, 对 VM 无副作用。 */
static void xhci_take_ownership(struct xhci_ctrl *c) {
    uint32_t hcc1 = xhci_read32(c->mmio_base + XHCI_CAP_HCCPARAMS1);
    uint32_t xecp = (hcc1 >> 16) & 0xFFFF;   /* 扩展能力链表首址(相对 mmio 基址的字节偏移) */
    if (!xecp) return;
    uint64_t off = (uint64_t)xecp;
    for (int i = 0; i < 48; i++) {
        uint32_t cap = xhci_read32(c->mmio_base + off);
        uint32_t id  = cap & 0xFF;
        uint32_t next = (cap >> 8) & 0xFF;
        if (id == 1) {   /* USB Legacy Support Capability */
            uint32_t legsup = xhci_read32(c->mmio_base + off + 4);
            if (legsup & 0x1) {   /* bit0: BIOS Owned */
                /* 请求 OS 所有权(bit16)并关 SMI(bit24), 等 BIOS 释放(bit0 清零) */
                xhci_write32(c->mmio_base + off + 4, (legsup | 0x00010000) & ~0x01000000);
                uint32_t g = 0;
                while ((xhci_read32(c->mmio_base + off + 4) & 0x1) && g++ < 100)
                    udelay(1000);
                printk("xHCI: 已接管 OS 所有权(原 BIOS 占有)\n");
            }
            return;
        }
        if (next == 0) break;
        off += next;   /* 下一个扩展能力的相对字节偏移 */
    }
}

static int xhci_reset(struct xhci_ctrl *c) {
    op_write(c, XHCI_OP_USBCMD, XHCI_CMD_HCRST);
    uint32_t g = 0;
    while (op_read(c, XHCI_OP_USBCMD) & XHCI_CMD_HCRST) {
        udelay(1000);
        /* 【启动提速】超时预算 1000ms → 300ms。
           xHCI 规范要求 HCRST 在 ~100ms 内自清; 300ms 覆盖真机正常路径,
           而虚拟机上没有可用控制器时原来要白等整整 1 秒(日志里的
           "xHCI: reset timeout" 那条)。 */
        if (++g > 300) { printk("xHCI: reset timeout\n"); return -1; }
    }
    return 0;
}

static int xhci_init_controller(struct xhci_ctrl *c) {
    /* 真机先接管 BIOS/UEFI 的 xHCI 所有权, 否则后续 HCRST 可能被固件忽略 */
    xhci_take_ownership(c);

    uint32_t hcsp1 = xhci_read32(c->mmio_base + XHCI_CAP_HCSPARAMS1);
    uint32_t dboff = xhci_read32(c->mmio_base + XHCI_CAP_DBOFF);
    uint32_t rtsoff = xhci_read32(c->mmio_base + XHCI_CAP_RTSOFF);
    c->db_offset = dboff & ~0x3;
    c->rt_offset = rtsoff & ~0x1F;
    c->max_slots = hcsp1 & 0xFF;
    c->max_ports = (hcsp1 >> 24) & 0xFF;
    c->page_size = 4096;
    c->cap_length = xhci_read32(c->mmio_base) & 0xFF;
    if (c->max_slots > XHCI_MAX_SLOTS) c->max_slots = XHCI_MAX_SLOTS;

    if (!(op_read(c, XHCI_OP_USBSTS) & XHCI_STS_HCH)) {
        op_write(c, XHCI_OP_USBCMD, 0);
        uint32_t g = 0;
        while (!(op_read(c, XHCI_OP_USBSTS) & XHCI_STS_HCH) && g++ < 100) udelay(1000);
    }
    if (xhci_reset(c) != 0) return -1;

    c->dcbaa = xhci_alloc((c->max_slots + 1) * 8, &c->dcbaa_phys);
    if (!c->dcbaa) return -1;
    c->cmd_ring = xhci_alloc(sizeof(struct xhci_trb) * XHCI_MAX_TRB, &c->cmd_ring_phys);
    if (!c->cmd_ring) return -1;
    c->cmd_enq = 0; c->cmd_cycle = 1;
    xhci_ring_init_link(c->cmd_ring, c->cmd_ring_phys, 1);
    c->ev.trbs = xhci_alloc(sizeof(struct xhci_trb) * XHCI_MAX_TRB, &c->ev.seg_base_phys);
    if (!c->ev.trbs) return -1;
    c->ev.deq_index = 0; c->ev.cc = 1;
    c->ctrl_buf = xhci_alloc(512, &c->ctrl_buf_phys);
    if (!c->ctrl_buf) return -1;

    op_write(c, XHCI_OP_DCBAAP, (uint32_t)c->dcbaa_phys);
    op_write(c, XHCI_OP_DCBAAP + 4, (uint32_t)(c->dcbaa_phys >> 32));
    /* 先停止控制器(CRCR 只能在 stopped 状态写入) */
    op_write(c, XHCI_OP_USBCMD, op_read(c, XHCI_OP_USBCMD) & ~XHCI_CMD_RUN);
    int w = 0; while ((op_read(c, XHCI_OP_USBSTS) & 0x1) && w++ < 1000) udelay(100);
    uint64_t crcr = c->cmd_ring_phys | 0x1;
    op_write(c, XHCI_OP_CRCR, (uint32_t)crcr);
    op_write(c, XHCI_OP_CRCR + 4, (uint32_t)(crcr >> 32));

    uint64_t rt = c->mmio_base + c->rt_offset;
    uint64_t erst_phys = 0;
    struct xhci_erst_entry *erst = xhci_alloc(16, &erst_phys);
    if (!erst) return -1;
    memset(erst, 0, 16);
    erst->seg_base = c->ev.seg_base_phys;
    erst->seg_size = XHCI_MAX_TRB;
    xhci_write32(rt + 0x08, 1);                      /* ERSTSZ = 1 segment */
    xhci_write32(rt + 0x10, (uint32_t)erst_phys);    /* ERSTBA */
    xhci_write32(rt + 0x14, (uint32_t)(erst_phys >> 32));
    xhci_write32(rt + 0x18, (uint32_t)c->ev.seg_base_phys);   /* ERDP */
    xhci_write32(rt + 0x1C, (uint32_t)(c->ev.seg_base_phys >> 32));
    /* 使能 Interrupter 0 中断(轮询模式也需 IE 置位, 否者事件不投递) */
    xhci_write32(rt + 0x00, xhci_read32(rt + 0x00) | 0x2);  /* IMAN.IE = 1 */
    /* 清 USBSTS 中断 pending(EINT) */
    op_write(c, XHCI_OP_USBSTS, op_read(c, XHCI_OP_USBSTS) & 0x1FFF);

    op_write(c, XHCI_OP_CONFIG, c->max_slots);
    op_write(c, XHCI_OP_USBCMD, XHCI_CMD_RUN | XHCI_CMD_INTE);
    uint32_t g = 0;
    while ((op_read(c, XHCI_OP_USBSTS) & XHCI_STS_HCH) && g++ < 100) udelay(1000);
    {
        uint32_t sts = op_read(c, XHCI_OP_USBSTS);
        printk("xHCI: RUN 后 usbsts=0x%x (HCH=%u HSE=%u CNR=%u EINT=%u PCD=%u)\n",
               sts,
               (sts>>0)&1, (sts>>2)&1, (sts>>11)&1, (sts>>12)&1, (sts>>13)&1);
    }

    /* 分配 EP0 与中断 IN 传输环 */
    c->ep0_ring = xhci_alloc(sizeof(struct xhci_trb) * XHCI_MAX_TRB, &c->ep0_phys);
    if (!c->ep0_ring) return -1;
    c->ep0_enq = 0; c->ep0_cycle = 1;
    xhci_ring_init_link(c->ep0_ring, c->ep0_phys, 1);
    c->intr_ring = xhci_alloc(sizeof(struct xhci_trb) * XHCI_MAX_TRB, &c->intr_phys);
    if (!c->intr_ring) return -1;
    c->intr_enq = 0; c->intr_cycle = 1;
    xhci_ring_init_link(c->intr_ring, c->intr_phys, 1);

    /* 鼠标独立中断 IN 传输环 */
    c->mouse_ring = xhci_alloc(sizeof(struct xhci_trb) * XHCI_MAX_TRB, &c->mouse_ring_phys);
    if (!c->mouse_ring) return -1;
    c->mouse_enq = 0; c->mouse_cycle = 1;
    xhci_ring_init_link(c->mouse_ring, c->mouse_ring_phys, 1);

    /* MSC bulk IN/OUT 传输环 */
    c->msc_out_ring = xhci_alloc(sizeof(struct xhci_trb) * XHCI_MAX_TRB, &c->msc_out_phys);
    if (!c->msc_out_ring) return -1;
    c->msc_out_enq = 0; c->msc_out_cycle = 1;
    xhci_ring_init_link(c->msc_out_ring, c->msc_out_phys, 1);
    c->msc_in_ring = xhci_alloc(sizeof(struct xhci_trb) * XHCI_MAX_TRB, &c->msc_in_phys);
    if (!c->msc_in_ring) return -1;
    c->msc_in_enq = 0; c->msc_in_cycle = 1;
    xhci_ring_init_link(c->msc_in_ring, c->msc_in_phys, 1);
    c->msc_slot = -1;
    c->msc_port = 0;
    c->msc_ready = 0;

    c->kbd_slot = -1;
    c->mouse_slot = -1;
    c->kbd_dev_addr = 0;
    c->kbd_poll_pending = 0;
    c->mouse_poll_pending = 0;
    memset(c->kbd_prev_keys, 0, 6);
    c->kbd_prev_mod = 0;
    c->enum_state = 0;
    c->enum_port = 0;
    c->enum_timer = 0;
    c->enum_dev_addr = 0;
    g_xhci_ready = 1;
    printk("xHCI: 控制器就绪 slots=%u ports=%u\n", c->max_slots, c->max_ports);
    return 0;
}

/* ==================== 传输环通用入队 ==================== */
static void xhci_enq(struct xhci_trb *ring, uint32_t *enq, uint32_t *cycle,
                     uint32_t w0, uint32_t w1, uint32_t w2, uint32_t st) {
    /* 末槽是 Link TRB，不能覆盖；到达它时绕回首槽并同步 Cycle */
    if (*enq >= XHCI_RING_TRBS) xhci_ring_wrap(ring, enq, cycle);
    struct xhci_trb *t = &ring[*enq];
    t->word0 = w0; t->word1 = w1; t->word2 = w2;
    t->status = (st & ~0x1u) | (*cycle ? 1u : 0u);
    (*enq)++;                    /* 取值范围 1..XHCI_RING_TRBS，不会停在 0 */
}

/* 传输超时回滚上下文: Reset Endpoint + Set Dequeue Pointer 需要知道环身份 */
struct xhci_rb {
    int             slot;
    uint8_t         ep;         /* USB 端点地址(0=EP0 控制端点) */
    uint64_t        ring_phys;  /* 传输环起始物理地址 */
    uint32_t       *enq;        /* 软件环指针(回滚后复位到环首) */
    uint32_t       *cycle;
    struct xhci_trb *ring;      /* 传输环虚拟地址(回滚前清 cycle 位必需) */
};

/* 提交回滚命令前，先把事件环上【已到达】的事件全部消费掉：
   键鼠 Transfer Event 正常分发，其余（含此前命令的残留完成事件）丢弃。
   这样随后等到的第一个 CMD_COMP 必然属于本次命令，不会把
   "Address Device 的完成"误当成"Reset Endpoint 成功"。 */
static void xhci_ev_drain(struct xhci_ctrl *c) {
    for (int i = 0; i < XHCI_MAX_TRB; i++) {
        struct xhci_trb *ev = &c->ev.trbs[c->ev.deq_index];
        if ((ev->status & 0x1) != c->ev.cc) break;      /* 无新事件 */
        uint8_t type = (ev->status >> 10) & 0x3F;
        uint8_t cc = (uint8_t)(ev->word2 >> 24);
        uint64_t ev_trb = ((uint64_t)ev->word1 << 32) | ev->word0;
        if (type == TRB_XFER) (void)xhci_dispatch_intr_event(c, ev_trb, cc);
        xhci_ev_advance(c);
    }
}

/* 等待【指定命令】完成。cmd_phys 取自 xhci_cmd_last_phys()。
   · 只认 Parameter 指向 cmd_phys 的 Command Completion；部分控制器(QEMU)
     会把 Parameter 填 0，此时在已 drain 的前提下退化为"第一个 CMD_COMP"。
   · 期间到达的 Transfer Event 【必须分发】给键盘/鼠标：回滚路径原先整段
     吞掉它们，一次控制传输超时就让 poll_pending 永不清、键鼠停轮询。
   返回 0=成功, -1=命令完成码非 Success, -2=等待超时。 */
static int xhci_cmd_wait_first(struct xhci_ctrl *c, uint64_t cmd_phys, int guard_max) {
    int guard = 0;
    while (guard++ < guard_max) {
        struct xhci_trb *ev = &c->ev.trbs[c->ev.deq_index];
        if ((ev->status & 0x1) == c->ev.cc) {
            uint8_t type = (ev->status >> 10) & 0x3F;
            uint8_t cc = (uint8_t)(ev->word2 >> 24);
            uint64_t ev_trb = ((uint64_t)ev->word1 << 32) | ev->word0;
            int done = (type == TRB_CMD_COMP) &&
                       (ev_trb == cmd_phys || ev_trb == 0);
            if (type == TRB_XFER)
                (void)xhci_dispatch_intr_event(c, ev_trb, cc);
            xhci_ev_advance(c);
            if (done) return (cc == 1) ? 0 : -1;
        }
        udelay(50);
    }
    return -2;
}

/* 超时回滚(S8): Reset Endpoint 停掉悬空传输 → 清环 cycle → Set Dequeue
   Pointer 拉回环首 → 软件环指针复位。返回 0 才表示端点真的恢复可用。
 * ----------------------------------------------------------------------------
 * 【本轮修复】原实现有三处会制造比"不回滚"更危险的故障：
 *   ① Set TR Dequeue 一完成，xHC 立刻从 ring[0] 以 DCS=1 取指；而环里残留
 *      的旧 TRB 的 cycle 可能仍为 1 —— 它会被当成有效工作项执行，DMA 到
 *      可能已释放的旧缓冲地址。现在在发该命令【之前】把环里所有 TRB 的
 *      cycle 清 0（只清 C 位，保留 Link TRB 的段指针/type/TC）。
 *   ② 两条命令的完成结果被 (void) 丢弃，失败也照样复位软件 enq/cycle：
 *      此时 xHC 的 dequeue 仍在旧位置，软件却从环首重写，二者永久错位，
 *      之后每笔都超时、每次又回滚 → 正反馈死锁。现在只有两条命令都
 *      返回 Success 才动软件状态，失败如实上报并保持 halted。
 *   ③ 复位 cycle=1 时没有同步末槽 Link TRB 的 C 位，xHC 走到末槽不会绕回。
 */
static int xhci_ep_rollback(struct xhci_ctrl *c, const struct xhci_rb *rb) {
    int dci = (rb->ep == 0) ? 1 : (rb->ep & 0x0F) * 2 + ((rb->ep & 0x80) ? 1 : 0);
    struct xhci_trb t;

    if (!rb->ring) {
        printk("xHCI: 回滚失败: 缺少环虚拟地址 slot=%d\n", rb->slot);
        return -1;
    }

    /* 先清掉已到达的事件（键鼠事件正常分发），避免把残留 CMD_COMP 误认成本次结果 */
    xhci_ev_drain(c);

    /* 1) Reset Endpoint(Endpoint ID 在 DWORD2 bits20:16) */
    memset(&t, 0, sizeof(t));
    t.word2 = ((uint32_t)dci << 16);
    t.status = ((uint32_t)rb->slot << 24) | ((uint32_t)TRB_RESET_EP << 10);
    xhci_ring_cmd(c, &t);
    uint64_t cmd1 = xhci_cmd_last_phys(c);
    int r1 = xhci_cmd_wait_first(c, cmd1, 2000);
    if (r1 != 0) {
        printk("xHCI: 回滚失败: Reset Endpoint 未完成(rc=%d) slot=%d dci=%d\n",
               r1, rb->slot, dci);
        return -1;
    }

    /* 2) 端点已停，此刻清环是安全的；Set TR Dequeue 完成后就不再安全了。 */
    for (uint32_t i = 0; i < XHCI_RING_TRBS; i++)
        rb->ring[i].status &= ~1u;              /* C=0，与 DCS=1 不匹配 → xHC 视作空环 */
    struct xhci_trb *link = &rb->ring[XHCI_RING_TRBS];
    link->status = (link->status & ~1u) | 1u;   /* 与新软件 cycle=1 一致 */
    __asm__ __volatile__("" ::: "memory");      /* 清环写入必须先于后续 MMIO 门铃 */

    /* 3) Set TR Dequeue Pointer: 新 dequeue = 环首 | DCS(bit0)=1 */
    uint64_t deq = rb->ring_phys | 1u;
    memset(&t, 0, sizeof(t));
    t.word0 = (uint32_t)deq;
    t.word1 = (uint32_t)(deq >> 32);
    t.word2 = ((uint32_t)dci << 16);
    t.status = ((uint32_t)rb->slot << 24) | ((uint32_t)TRB_SET_DEQ << 10);
    xhci_ring_cmd(c, &t);
    uint64_t cmd2 = xhci_cmd_last_phys(c);
    int r2 = xhci_cmd_wait_first(c, cmd2, 2000);
    if (r2 != 0) {
        printk("xHCI: 回滚失败: Set TR Dequeue 未完成(rc=%d) slot=%d dci=%d\n",
               r2, rb->slot, dci);
        return -1;
    }

    /* 4) 两条命令都成功，才让软件状态与新的 dequeue/DCS 对齐 */
    if (rb->enq)   *rb->enq = 0;
    if (rb->cycle) *rb->cycle = 1;
    printk("xHCI: 端点回滚完成 slot=%d dci=%d\n", rb->slot, dci);
    return 0;
}

/* 等待某一传输环上的 Transfer Event 完成(指向 trb_phys 的那一笔) */
static int xhci_wait_xfer(struct xhci_ctrl *c, uint64_t trb_phys, int max_spin,
                          const struct xhci_rb *rb) {
    int guard = 0;
    while (guard++ < max_spin) {
        struct xhci_trb *ev = &c->ev.trbs[c->ev.deq_index];
        if ((ev->status & 0x1) == c->ev.cc) {
            uint8_t type = (ev->status >> 10) & 0x3F;
            if (type == TRB_XFER) {
                /* Transfer Event TRB 的参数是 64 位 TRB 指针:
                   DWORD0=低 32 位, DWORD1=高 32 位（不是 word2） */
                uint64_t ev_trb = ((uint64_t)ev->word1 << 32) | ev->word0;
                uint8_t cc = (uint8_t)(ev->word2 >> 24);
                if (ev_trb == trb_phys) {
                    xhci_ev_advance(c);
                    return (cc == 1) ? 0 : -1;
                }
                /* 互吞修复: 键鼠中断环事件必须分发，不能只推进丢弃 ——
                   否则 poll_pending 永远不清，设备停轮询。统一走公共函数。 */
                (void)xhci_dispatch_intr_event(c, ev_trb, cc);
            }
            /* 其它事件(命令完成等)跳过 */
            xhci_ev_advance(c);
        }
        udelay(50);
    }
    /* 回滚失败时保持端点 halted、软件状态不复位，由上层如实看到 -2 */
    if (rb) (void)xhci_ep_rollback(c, rb);
    return -2;  /* 超时 */
}

/* ==================== 控制传输(通过 EP0) ==================== */
static int xhci_control_transfer(struct xhci_ctrl *c, int slot_id,
                                 uint8_t bmRequestType, uint8_t bRequest,
                                 uint16_t wValue, uint16_t wIndex, uint16_t wLength,
                                 uint8_t *buf, int direction) {
    uint64_t ring_phys = c->ep0_phys;
    struct xhci_trb *ring = c->ep0_ring;
    uint32_t *enq = &c->ep0_enq;
    uint32_t *cyc = &c->ep0_cycle;

    if (wLength > 512) return -22;             /* 控制缓冲只有 512 字节 */

    /* Setup Stage TRB (§6.4.1.2.1): DWORD0/1 = 8 字节 Setup 包,
       DWORD2 保留必须为 0, DWORD3 = IDT | Type(2) | TRT(17:16) | 长度 8(31:24)。
       旧实现把 ctrl_buf_phys 塞进 DWORD2、把 8 塞进 bit3，字段全部错位。 */
    uint32_t w0 = bmRequestType | ((uint32_t)bRequest << 8) | ((uint32_t)wValue << 16);
    uint32_t w1 = wIndex | ((uint32_t)wLength << 16);
    int data_in = (bmRequestType & 0x80) ? 1 : 0;
    uint32_t trt = (wLength == 0) ? 0u : (data_in ? 3u : 2u);  /* 0=无数据 2=OUT 3=IN */
    xhci_enq(ring, enq, cyc, w0, w1, 0,
             ((uint32_t)TRB_SETUP << 10) | TRB_D3_IDT |
             (trt << TRB_D3_TRT_SHIFT) | TRB_D3_SETUP_LEN);

    /* Data Stage TRB (§6.4.1.2.2): DWORD0/1 = 64 位缓冲物理地址,
       DWORD2 = 传输长度(16:0), DWORD3 = Type(3) | DIR(bit16)。
       旧实现把长度放进 DWORD1、DWORD2 留 0，且 DIR 落在 Cycle 位上被覆盖。 */
    if (wLength > 0) {
        xhci_enq(ring, enq, cyc,
                 (uint32_t)c->ctrl_buf_phys, (uint32_t)(c->ctrl_buf_phys >> 32),
                 TRB_D2_LEN(wLength),
                 ((uint32_t)TRB_DATA << 10) | (data_in ? TRB_D3_DIR_IN : 0u));
    }

    /* Status Stage TRB (§6.4.1.2.3): 方向与数据阶段相反(无数据阶段时为 IN)，
       IOC=1 才会产生 Transfer Event 供 xhci_wait_xfer 匹配。 */
    int status_in = wLength ? !data_in : 1;
    xhci_enq(ring, enq, cyc, 0, 0, 0,
             ((uint32_t)TRB_STATUS << 10) |
             (status_in ? TRB_D3_DIR_IN : 0u) | TRB_IOC);

    /* 触发 slot doorbell(EP0 = 1) */
    db_write(c, (uint32_t)slot_id * 4, 1);

    /* 等待 EP0 上最后一笔 TRB(Status)完成。
       入队后 enq 恒 >= 1（0 号槽写入后 enq=1），故末笔就是 enq-1。 */
    uint64_t status_phys = ring_phys + (uint64_t)(*enq - 1) * 16;
    (void)buf; (void)direction;   /* 调用方均以 c->ctrl_buf 作缓冲，无需额外拷贝 */
    struct xhci_rb rb = { slot_id, 0, ring_phys, &c->ep0_enq, &c->ep0_cycle, ring };
    return xhci_wait_xfer(c, status_phys, 2000, &rb);
}

/* 两段式取配置描述符(G5 修复): 先取 9 字节拿 wTotalLength, 再整段取。
   原来一次只取 64 字节, HID 描述符簇常超过 64B, 端点描述符在后面就丢。 */
static int xhci_get_config(struct xhci_ctrl *c, int slot) {
    memset(c->ctrl_buf, 0, 64);
    int r = xhci_control_transfer(c, slot, 0x80, 0x06, 0x0200, 0, 9, c->ctrl_buf, 1);
    if (r != 0) return r;
    uint16_t total = (uint16_t)(c->ctrl_buf[2] | ((uint16_t)c->ctrl_buf[3] << 8));
    if (total < 9) total = 64;
    if (total > 512) total = 512;     /* ctrl_buf 只有 512 字节 */
    memset(c->ctrl_buf, 0, 512);
    return xhci_control_transfer(c, slot, 0x80, 0x06, 0x0200, 0, total, c->ctrl_buf, 1);
}

/* ==================== 命令辅助 ==================== */
static int xhci_cmd_enable_slot(struct xhci_ctrl *c) {
    struct xhci_trb trb; memset(&trb, 0, sizeof(trb));
    trb.status = ((uint32_t)TRB_ENABLE_SLOT << 10);
    xhci_ring_cmd(c, &trb);
    printk("xHCI: DBG 提交后 crcr=0x%x usbc=0x%x\n",
           op_read(c, XHCI_OP_CRCR), op_read(c, XHCI_OP_USBCMD));
    /* 等待命令完成, slot id 在 word3 低位 */
    int guard = 0;
    while (guard++ < 2000) {
        struct xhci_trb *ev = &c->ev.trbs[c->ev.deq_index];
        if ((ev->status & 0x1) == c->ev.cc) {
            uint8_t type = (ev->status >> 10) & 0x3F;
            uint8_t cc = (uint8_t)(ev->word2 >> 24);
            if (type == TRB_CMD_COMP) {
                int sid = (int)(ev->status >> 24);
                c->ev.deq_index = (c->ev.deq_index + 1) % XHCI_MAX_TRB;
                if (c->ev.deq_index == 0) c->ev.cc ^= 1;
                uint64_t erdp = c->ev.seg_base_phys + (uint64_t)c->ev.deq_index * 16;
                uint64_t erdp_reg = c->mmio_base + c->rt_offset + 0x18;
                xhci_write32(erdp_reg, (uint32_t)erdp);
                xhci_write32(erdp_reg + 4, (uint32_t)(erdp >> 32));
                return (cc == 1 && sid > 0 && sid <= (int)c->max_slots) ? sid : -1;
            }
            c->ev.deq_index = (c->ev.deq_index + 1) % XHCI_MAX_TRB;
            if (c->ev.deq_index == 0) c->ev.cc ^= 1;
            uint64_t erdp = c->ev.seg_base_phys + (uint64_t)c->ev.deq_index * 16;
            uint64_t erdp_reg = c->mmio_base + c->rt_offset + 0x18;
            xhci_write32(erdp_reg, (uint32_t)erdp);
            xhci_write32(erdp_reg + 4, (uint32_t)(erdp >> 32));
        }
        udelay(50);
    }
    {
        uint32_t sts = op_read(c, XHCI_OP_USBSTS);
        uint32_t cmd = op_read(c, XHCI_OP_USBCMD);
        uint32_t crcr_lo = op_read(c, XHCI_OP_CRCR);
        uint32_t cr0 = xhci_read32(c->mmio_base + c->db_offset);
        struct xhci_trb *t = &c->cmd_ring[0];
        printk("xHCI: enslot to usbsts=0x%x crcr=0x%x cmd_va=0x%lx ev_va=0x%lx cmd_phys=0x%lx ev_phys=0x%lx cmd0=0x%x ev0=0x%x\n",
               sts, crcr_lo,
               (unsigned long)c->cmd_ring, (unsigned long)c->ev.trbs,
               (unsigned long)c->cmd_ring_phys, (unsigned long)c->ev.seg_base_phys,
               t->status, c->ev.trbs[0].status);
    }
    return -2;
}

static int xhci_cmd_address_device(struct xhci_ctrl *c, int slot_id, uint64_t in_ctx_phys) {
    struct xhci_trb trb; memset(&trb, 0, sizeof(trb));
    trb.word0 = (uint32_t)in_ctx_phys;
    trb.word1 = (uint32_t)(in_ctx_phys >> 32);
    trb.word2 = (uint32_t)slot_id;
    /* Slot ID 规范位置 = DWORD3 bits31:24(真硬件按此读); word2 副本兼容 QEMU */
    trb.status = ((uint32_t)slot_id << 24) | ((uint32_t)TRB_ADDRESS_DEV << 10);
    xhci_ring_cmd(c, &trb);
    int guard = 0;
    while (guard++ < 2000) {
        struct xhci_trb *ev = &c->ev.trbs[c->ev.deq_index];
        if ((ev->status & 0x1) == c->ev.cc) {
            uint8_t type = (ev->status >> 10) & 0x3F;
            uint8_t cc = (uint8_t)(ev->word2 >> 24);
            c->ev.deq_index = (c->ev.deq_index + 1) % XHCI_MAX_TRB;
            if (c->ev.deq_index == 0) c->ev.cc ^= 1;
            uint64_t erdp = c->ev.seg_base_phys + (uint64_t)c->ev.deq_index * 16;
            uint64_t erdp_reg = c->mmio_base + c->rt_offset + 0x18;
            xhci_write32(erdp_reg, (uint32_t)erdp);
            xhci_write32(erdp_reg + 4, (uint32_t)(erdp >> 32));
            if (type == TRB_CMD_COMP) return (cc == 1) ? 0 : -1;
        }
        udelay(50);
    }
    return -2;
}

/* ==================== 设备枚举(自研状态机) ==================== */
/* HID usage(Keyboard/Keypad page) → PS/2 Set1 scancode。
   仅覆盖常用键, 未列出的键置 0(忽略)。 */
static uint8_t hid_to_scancode(uint8_t usage) {
    switch (usage) {
        case 0x04: return 0x1E; /* A */   case 0x05: return 0x30; /* B */
        case 0x06: return 0x2E; /* C */   case 0x07: return 0x20; /* D */
        case 0x08: return 0x12; /* E */   case 0x09: return 0x21; /* F */
        case 0x0A: return 0x22; /* G */   case 0x0B: return 0x23; /* H */
        case 0x0C: return 0x17; /* I */   case 0x0D: return 0x24; /* J */
        case 0x0E: return 0x25; /* K */   case 0x0F: return 0x26; /* L */
        case 0x10: return 0x32; /* M */   case 0x11: return 0x31; /* N */
        case 0x12: return 0x18; /* O */   case 0x13: return 0x19; /* P */
        case 0x14: return 0x10; /* Q */   case 0x15: return 0x13; /* R */
        case 0x16: return 0x1F; /* S */   case 0x17: return 0x14; /* T */
        case 0x18: return 0x16; /* U */   case 0x19: return 0x2F; /* V */
        case 0x1A: return 0x11; /* W */   case 0x1B: return 0x2D; /* X */
        case 0x1C: return 0x15; /* Y */   case 0x1D: return 0x2C; /* Z */
        case 0x1E: return 0x02; /* 1 */   case 0x1F: return 0x03; /* 2 */
        case 0x20: return 0x04; /* 3 */   case 0x21: return 0x05; /* 4 */
        case 0x22: return 0x06; /* 5 */   case 0x23: return 0x07; /* 6 */
        case 0x24: return 0x08; /* 7 */   case 0x25: return 0x09; /* 8 */
        case 0x26: return 0x0A; /* 9 */   case 0x27: return 0x0B; /* 0 */
        case 0x28: return 0x1C; /* Enter */ case 0x29: return 0x01; /* Esc */
        case 0x2A: return 0x0E; /* Backspace */ case 0x2B: return 0x0F; /* Tab */
        case 0x2C: return 0x39; /* Space */
        case 0x2D: return 0x0C; /* - */  case 0x2E: return 0x0D; /* = */
        case 0x2F: return 0x1A; /* [ */  case 0x30: return 0x1B; /* ] */
        case 0x33: return 0x27; /* ; */  case 0x34: return 0x28; /* ' */
        case 0x35: return 0x29; /* ` */  case 0x36: return 0x33; /* , */
        case 0x37: return 0x34; /* . */  case 0x38: return 0x35; /* / */
        case 0x39: return 0x3B; /* CapsLock */
        case 0x3A: return 0x2B; /* F1 */ case 0x3B: return 0x3C; /* F2 */
        case 0x3C: return 0x3D; /* F3 */ case 0x3D: return 0x3E; /* F4 */
        case 0x3E: return 0x3F; /* F5 */ case 0x3F: return 0x40; /* F6 */
        case 0x40: return 0x41; /* F7 */ case 0x41: return 0x42; /* F8 */
        case 0x42: return 0x43; /* F9 */ case 0x43: return 0x44; /* F10 */
        case 0x44: return 0x57; /* F11 */ case 0x45: return 0x58; /* F12 */
        case 0x49: return 0x45; /* Insert */ case 0x4A: return 0x46; /* Home */
        case 0x4B: return 0x47; /* PageUp */ case 0x4C: return 0x48; /* Delete */
        case 0x4D: return 0x49; /* End */ case 0x4E: return 0x4A; /* PageDown */
        case 0x4F: return 0x4B; /* Right */ case 0x50: return 0x4D; /* Left */
        case 0x51: return 0x50; /* Down */ case 0x52: return 0x48; /* Up */
        case 0x53: return 0x45; /* NumLock(切换) */ case 0x54: return 0x35; /* KP / */
        case 0x55: return 0x37; /* KP * */ case 0x56: return 0x4A; /* KP - */
        case 0x57: return 0x4E; /* KP + */ case 0x58: return 0x1C; /* KP Enter */
        case 0x59: return 0x4F; /* KP 1 */ case 0x5A: return 0x50; /* KP 2 */
        case 0x5B: return 0x51; /* KP 3 */ case 0x5C: return 0x4B; /* KP 4 */
        case 0x5D: return 0x4C; /* KP 5 */ case 0x5E: return 0x4D; /* KP 6 */
        case 0x5F: return 0x47; /* KP 7 */ case 0x60: return 0x48; /* KP 8 */
        case 0x61: return 0x49; /* KP 9 */ case 0x62: return 0x52; /* KP 0 */
        case 0x63: return 0x53; /* KP . */
        case 0xE0: return 0x1D; /* 虚拟 modifier: 右Ctrl(近似) */
        case 0xE1: return 0x2A; /* 右Shift(近似) */
        case 0xE2: return 0x38; /* 右Alt(近似) */
        case 0xE3: return 0x1D; /* 左Gui→Ctrl(近似) */
        case 0xE4: return 0x38; /* 右Gui→Alt(近似) */
        default: return 0;
    }
}

/* 解析 HID boot 键盘报告(8 字节)并转成 PS/2 扫描码喂给上层 */
static void xhci_kbd_report(struct xhci_ctrl *c, const uint8_t *rep) {
    uint8_t mod = rep[0];
    uint8_t keys[6];
    memcpy(keys, rep + 2, 6);

    /* modifier: 左Shift/右Shift/左Ctrl/左Alt —— 用 PS/2 风格 bit 触发 */
    uint8_t shift = (mod & 0x02) ? 1 : 0;   /* 左Shift */
    uint8_t shift_r = (mod & 0x20) ? 1 : 0; /* 右Shift */
    uint8_t ctrl = (mod & 0x01) ? 1 : 0;    /* 左Ctrl */
    uint8_t alt  = (mod & 0x04) ? 1 : 0;    /* 左Alt */
    if (shift && !(c->kbd_prev_mod & 0x02)) keyboard_process_scancode(0x2A);
    if (!shift && (c->kbd_prev_mod & 0x02)) keyboard_process_scancode(0xAA);
    if (shift_r && !(c->kbd_prev_mod & 0x20)) keyboard_process_scancode(0x36);
    if (!shift_r && (c->kbd_prev_mod & 0x20)) keyboard_process_scancode(0xB6);
    if (ctrl && !(c->kbd_prev_mod & 0x01)) keyboard_process_scancode(0x1D);
    if (!ctrl && (c->kbd_prev_mod & 0x01)) keyboard_process_scancode(0x9D);
    if (alt && !(c->kbd_prev_mod & 0x04)) keyboard_process_scancode(0x38);
    if (!alt && (c->kbd_prev_mod & 0x04)) keyboard_process_scancode(0xB8);

    /* 普通键: 比较 prev/new, 发出 make/break */
    for (int i = 0; i < 6; i++) {
        uint8_t k = keys[i];
        if (k == 0) continue;
        int found_old = 0;
        for (int j = 0; j < 6; j++) if (c->kbd_prev_keys[j] == k) { found_old = 1; break; }
        if (!found_old) {
            uint8_t sc = hid_to_scancode(k);
            if (sc) {
                /* 独立方向键簇(HID 0x4F..0x52 = Right/Left/Down/Up)在 PS/2 中带
                   E0 前缀, 与小键盘键是两套不同的物理键, 必须加 E0 前缀才走专属的
                   独立方向键处理函数。小键盘键(HID 0x53..0x63)映射出的 PS/2 码本就
                   不带 E0 前缀(交给 kbd_emit_numpad 按 NumLock 处理), 切勿加 E0。 */
                if (k >= 0x4F && k <= 0x52)
                    keyboard_process_scancode(0xE0);
                keyboard_process_scancode(sc);   /* make */
            }
        }
    }
    for (int i = 0; i < 6; i++) {
        uint8_t k = c->kbd_prev_keys[i];
        if (k == 0) continue;
        int found_new = 0;
        for (int j = 0; j < 6; j++) if (keys[j] == k) { found_new = 1; break; }
        if (!found_new) {
            uint8_t sc = hid_to_scancode(k);
            if (sc) {
                if (k >= 0x4F && k <= 0x52)
                    keyboard_process_scancode(0xE0);
                keyboard_process_scancode(sc | 0x80);   /* break */
            }
        }
    }
    c->kbd_prev_mod = mod;
    memcpy(c->kbd_prev_keys, keys, 6);
}

/* 启动一次中断 IN 轮询(请求一笔 IN 传输)
    仅当无进行中传输(poll_pending==0)才 enqueue——保证同一时刻只有一笔
   未完成传输在 ring 上(标准 one-outstanding-transfer 模型), 杜绝每帧重复
   enqueue 导致 TRB 无限累积、越用越卡的膨胀问题。 */
static void xhci_kbd_intr_poll_start(struct xhci_ctrl *c) {
    if (c->kbd_slot < 0) return;
    if (c->kbd_poll_pending) return;
    uint64_t ring_phys = c->intr_phys;
    struct xhci_trb *ring = c->intr_ring;
    uint32_t *enq = &c->intr_enq;
    uint32_t *cyc = &c->intr_cycle;
    /* Normal TRB (§6.4.1.1): DWORD0/1 = 64 位缓冲物理地址,
       DWORD2 = 长度(16:0), DWORD3 = Type(1) | IOC */
    xhci_enq(ring, enq, cyc, (uint32_t)c->kbd_report_phys,
             (uint32_t)(c->kbd_report_phys >> 32), TRB_D2_LEN(KBD_REPORT_SIZE),
             ((uint32_t)TRB_NORMAL << 10) | TRB_IOC);
    db_write(c, (uint32_t)c->kbd_slot * 4,
             (uint32_t)((c->enum_ep_in & 0x0F) * 2 + 1));   /* IN EPn -> DCI 2n+1 */
    c->kbd_poll_pending = 1;
    (void)ring_phys;
}

/* 检查中断 IN 是否有数据返回 ( 统一处理键盘 ring 与鼠标 ring 的事件,
   仅推进事件环一次, 避免键盘/鼠标各自推进导致漏事件)
    FIX: 仅当事件环当前槽【确有未处理事件】(CC 位匹配)时才推进 dequeue——
   原实现无条件推进, 会把尚未产生的事件槽"吃掉", 导致 enqueue 笔数永远
   追不上、ring 索引错乱、CPU/DMA 负载随时间线性膨胀(鼠标越用越卡)。 */
static void xhci_kbd_intr_check(struct xhci_ctrl *c) {
    struct xhci_trb *ev = &c->ev.trbs[c->ev.deq_index];
    if ((ev->status & 0x1) != c->ev.cc) return;   /* 无事件: 不动 dequeue */
    uint8_t type = (ev->status >> 10) & 0x3F;
    uint8_t cc = (uint8_t)(ev->word2 >> 24);
    if (type != TRB_XFER)
        return;   /* 命令完成等事件: 不消费, 留给对应命令的等待者(防互吞) */
    uint64_t trb_ptr = ((uint64_t)ev->word1 << 32) | ev->word0;
    /* 只消费键鼠环事件；MSC/EP0 环的传输事件留给 xhci_wait_xfer(防互吞)。
       分发与等待循环共用同一函数，避免"某条路径漏抄分发"再次发生。 */
    if (!xhci_dispatch_intr_event(c, trb_ptr, cc)) return;
    xhci_ev_advance(c);
}

/* 端口复位 */
static int xhci_port_reset(struct xhci_ctrl *c, uint32_t port) {
    uint32_t off = XHCI_OP_PORTSC + port * 16;
    uint32_t v = op_read(c, off);
    v &= ~PORTSC_PED;                 /* 清使能 */
    v |= PORTSC_PR;                   /* 置位端口复位 */
    op_write(c, off, v);
    uint32_t g = 0;
    while ((op_read(c, off) & PORTSC_PR) && g++ < 200) udelay(1000);
    if (g >= 200) return -1;
    /* 等待端口使能与连接稳定 */
    g = 0;
    while (!(op_read(c, off) & PORTSC_PED) && g++ < 200) udelay(1000);
    return (op_read(c, off) & PORTSC_PED) ? 0 : -1;
}

/* Disable Slot 命令(定义在后, 枚举失败收尾要用) */
static int xhci_cmd_disable_slot(struct xhci_ctrl *c, int slot);

/* 枚举失败统一收尾: 回收 slot —— 原来失败路径直接 return, 每次重试泄漏一个,
   64 个 slot 耗尽后设备永远无法再枚举 */
static void xhci_enum_fail(struct xhci_ctrl *c, int slot, const char *msg) {
    printk("xHCI: %s\n", msg);
    if (slot > 0) xhci_cmd_disable_slot(c, slot);
}

/* 枚举一个 HID 键盘 */
static int xhci_enumerate_keyboard(struct xhci_ctrl *c, uint32_t port) {
    printk("xHCI: 枚举端口 %u\n", port);
    if (xhci_port_reset(c, port) != 0) { printk("xHCI: 端口复位失败\n"); return -1; }

    int slot = xhci_cmd_enable_slot(c);
    if (slot <= 0) { printk("xHCI: enable slot 失败\n"); return -1; }

    /* 分配 Input Context + Device Context */
    uint64_t in_ctx_phys;
    struct xhci_input_ctx *ictx = xhci_alloc(sizeof(struct xhci_input_ctx), &in_ctx_phys);
    if (!ictx) return -1;
    memset(ictx, 0, sizeof(*ictx));
    uint64_t dev_ctx_phys;
    struct xhci_dev_ctx *dctx = xhci_alloc(sizeof(struct xhci_dev_ctx), &dev_ctx_phys);
    if (!dctx) return -1;
    memset(dctx, 0, sizeof(*dctx));

    /* 写 Slot Context: route=port, 1 个上下文条目(EP0) */
    ictx->add_flags = (1 << 0) | (1 << 1);   /* 增加 slot ctx + ep0 ctx */
    ictx->slot.word0 = 0;                    /* context entries = 1 (EP0) */
    ictx->slot.word1 = (port << 16);         /* route string = port */
    ictx->slot.word3 = 0;
    /* EP0 Context: 控制端点(EPType=4), 最大包 64, DCS=1 与 ep0_cycle 初值一致 */
    ictx->ep[0].word1 = (64 << 16) | (4u << 3);
    ictx->ep[0].word2 = (uint32_t)c->ep0_phys;
    ictx->ep[0].word3 = (uint32_t)(c->ep0_phys >> 32) | 1u;

    if (xhci_cmd_address_device(c, slot, in_ctx_phys) != 0) {
        xhci_enum_fail(c, slot, "address device 失败"); return -1;
    }
    /* 把设备上下文指针写入 DCBAA[slot] */
    c->dcbaa[slot] = dev_ctx_phys;

    /* 取设备描述符(前 8 字节, 探最大包) */
    memset(c->ctrl_buf, 0, 8);
    int r = xhci_control_transfer(c, slot, 0x80, 0x06, 0x0100, 0, 8, c->ctrl_buf, 1);
    if (r != 0) { xhci_enum_fail(c, slot, "取设备描述符失败"); return -1; }

    /* 取配置描述符(含接口/端点): 两段式取全 wTotalLength */
    r = xhci_get_config(c, slot);
    if (r != 0) { xhci_enum_fail(c, slot, "取配置描述符失败"); return -1; }
    /* 解析配置描述符找 HID 键盘接口与中断 IN 端点 */
    uint8_t *d = c->ctrl_buf;
    int cfg_len = d[0] > 0 ? d[0] : 9;
    (void)cfg_len;
    int iface = -1, ep_in = -1;
    /* 直接扫描描述符簇(类特定, 简化: 找 bInterfaceClass=3 HID 且
       bInterfaceProtocol=1 keyboard; 端点 bEndpointAddress 含 IN) */
    for (int i = 0; i + 9 < 512; ) {   /* wTotalLength 可达 512(ctrl_buf 上限) */
        uint8_t len = d[i];
        if (len < 2) break;
        uint8_t dtype = d[i + 1];
        if (dtype == 0x04) { /* Interface */
            uint8_t cls = d[i + 5];
            uint8_t proto = d[i + 7];
            if (cls == 0x03 && proto == 0x01) iface = d[i + 2];
        } else if (dtype == 0x05 && iface >= 0) { /* Endpoint */
            uint8_t addr = d[i + 2];
            uint8_t attr = d[i + 3];
            if ((addr & 0x80) && (attr & 0x03) == 0x03) { ep_in = addr; break; }
        }
        i += len;
    }
    if (ep_in < 0) { xhci_enum_fail(c, slot, "未找到键盘中断端点"); return -1; }
    c->enum_iface = (uint8_t)(iface < 0 ? 0 : iface);
    c->enum_ep_in = (uint8_t)ep_in;

    /* Set Configuration(配置值=1) */
    r = xhci_control_transfer(c, slot, 0x00, 0x09, 0x0001, 0, 0, c->ctrl_buf, 0);
    if (r != 0) { xhci_enum_fail(c, slot, "Set Config 失败"); return -1; }

    /* Set Idle / Set Protocol(boot) —— 让键盘用 boot 协议 */
    (void)xhci_control_transfer(c, slot, 0x21, 0x0A, 0x0000, c->enum_iface, 0, c->ctrl_buf, 0);
    (void)xhci_control_transfer(c, slot, 0x21, 0x0B, 0x0000, c->enum_iface, 0, c->ctrl_buf, 0);

    printk("xHCI: 键盘就绪 slot=%d iface=%d ep_in=%02x\n", slot, c->enum_iface, ep_in);
    c->kbd_slot = slot;
    c->kbd_dev_addr = (uint8_t)slot;
    c->kbd_ep_in_addr = (uint8_t)ep_in;
    return 0;
}

/* 枚举一个 HID 鼠标(boot 协议, protocol=2) —— 与键盘对称,
   仅接口协议改为 0x02, 中断端点报告为 3 字节相对包。 */
static int xhci_enumerate_mouse(struct xhci_ctrl *c, uint32_t port) {
    printk("xHCI: 枚举鼠标 端口 %u\n", port);
    if (xhci_port_reset(c, port) != 0) { printk("xHCI: 鼠标端口复位失败\n"); return -1; }

    int slot = xhci_cmd_enable_slot(c);
    if (slot <= 0) { printk("xHCI: 鼠标 enable slot 失败\n"); return -1; }

    uint64_t in_ctx_phys;
    struct xhci_input_ctx *ictx = xhci_alloc(sizeof(struct xhci_input_ctx), &in_ctx_phys);
    if (!ictx) return -1;
    memset(ictx, 0, sizeof(*ictx));
    uint64_t dev_ctx_phys;
    struct xhci_dev_ctx *dctx = xhci_alloc(sizeof(struct xhci_dev_ctx), &dev_ctx_phys);
    if (!dctx) return -1;
    memset(dctx, 0, sizeof(*dctx));

    ictx->add_flags = (1 << 0) | (1 << 1);
    ictx->slot.word0 = 0;
    ictx->slot.word1 = (port << 16);
    ictx->slot.word3 = 0;
    ictx->ep[0].word1 = (64 << 16) | (4u << 3);   /* EPType=4(Control) */
    ictx->ep[0].word2 = (uint32_t)c->ep0_phys;
    ictx->ep[0].word3 = (uint32_t)(c->ep0_phys >> 32) | 1u;   /* DCS=1 */
    if (xhci_cmd_address_device(c, slot, in_ctx_phys) != 0) {
        xhci_enum_fail(c, slot, "鼠标 address device 失败"); return -1;
    }
    c->dcbaa[slot] = dev_ctx_phys;

    memset(c->ctrl_buf, 0, 8);
    int r = xhci_control_transfer(c, slot, 0x80, 0x06, 0x0100, 0, 8, c->ctrl_buf, 1);
    if (r != 0) { xhci_enum_fail(c, slot, "鼠标取设备描述符失败"); return -1; }

    r = xhci_get_config(c, slot);
    if (r != 0) { xhci_enum_fail(c, slot, "鼠标取配置描述符失败"); return -1; }
    uint8_t *d = c->ctrl_buf;
    int iface = -1, ep_in = -1;
    for (int i = 0; i + 9 < 512; ) {
        uint8_t len = d[i];
        if (len < 2) break;
        uint8_t dtype = d[i + 1];
        if (dtype == 0x04) {
            uint8_t cls = d[i + 5];
            uint8_t proto = d[i + 7];
            if (cls == 0x03 && proto == 0x02) iface = d[i + 2];  /* 鼠标 protocol=2 */
        } else if (dtype == 0x05 && iface >= 0) {
            uint8_t addr = d[i + 2];
            uint8_t attr = d[i + 3];
            if ((addr & 0x80) && (attr & 0x03) == 0x03) { ep_in = addr; break; }
        }
        i += len;
    }
    if (ep_in < 0) { xhci_enum_fail(c, slot, "未找到鼠标中断端点"); return -1; }
    c->enum_iface = (uint8_t)(iface < 0 ? 0 : iface);
    c->enum_ep_in = (uint8_t)ep_in;

    r = xhci_control_transfer(c, slot, 0x00, 0x09, 0x0001, 0, 0, c->ctrl_buf, 0);
    if (r != 0) { xhci_enum_fail(c, slot, "鼠标 Set Config 失败"); return -1; }
    (void)xhci_control_transfer(c, slot, 0x21, 0x0A, 0x0000, c->enum_iface, 0, c->ctrl_buf, 0);
    (void)xhci_control_transfer(c, slot, 0x21, 0x0B, 0x0000, c->enum_iface, 0, c->ctrl_buf, 0);

    printk("xHCI: 鼠标就绪 slot=%d iface=%d ep_in=%02x\n", slot, c->enum_iface, ep_in);
    c->mouse_slot = slot;
    c->mouse_dev_addr = (uint8_t)slot;
    c->mouse_ep_in_addr = (uint8_t)ep_in;
    return 0;
}

/* 解析 HID boot 鼠标 3 字节报告: [按钮, dx, dy] (Intel 格式: X/Y 负值补码) */
static void xhci_mouse_report(struct xhci_ctrl *c, const uint8_t *rep) {
    (void)c;                           /* 报告解析不依赖控制器状态 */
    uint8_t buttons = rep[0] & 0x07;   /* bit0=左 bit1=右 bit2=中 */
    int8_t dx = (int8_t)rep[1];
    int8_t dy = (int8_t)rep[2];
    mouse_update_state(dx, dy, buttons);
}

/* 鼠标中断 IN 轮询: 用独立 mouse_ring
    同键盘, 仅当无进行中传输时才 enqueue 一笔, 防止每帧累积。 */
static void xhci_mouse_intr_poll_start(struct xhci_ctrl *c) {
    if (c->mouse_slot < 0) return;
    if (c->mouse_poll_pending) return;
    struct xhci_trb *ring = c->mouse_ring;
    uint32_t *enq = &c->mouse_enq;
    uint32_t *cyc = &c->mouse_cycle;
    xhci_enq(ring, enq, cyc, (uint32_t)c->mouse_report_phys,
             (uint32_t)(c->mouse_report_phys >> 32), TRB_D2_LEN(MOUSE_REPORT_SIZE),
             ((uint32_t)TRB_NORMAL << 10) | TRB_IOC);
    db_write(c, (uint32_t)c->mouse_slot * 4,
             (uint32_t)((c->mouse_ep_in_addr & 0x0F) * 2 + 1));   /* IN EPn -> DCI 2n+1 */
    c->mouse_poll_pending = 1;
}

/* ============================================================================
 * 【轮询 → 事件驱动】xHCI 中断
 * ----------------------------------------------------------------------------
 * 事实：xhci_init_controller 里早就写了 USBCMD = RUN | INTE（硬件中断使能），
 * 但内核侧从来没有 IO-APIC 路由与 handler ⇒ EINT 位只能一直挂着，
 * 键盘/鼠标/热插拔全靠 tick 调 usb_xhci_poll() 轮询事件环。
 * 这里补上后半段：路由 IRQ → handler 清 EINT → 立即处理事件环。
 * 失败（未分配 INTx/注册失败）则保持 tick 轮询，功能不受影响。
 * ==========================================================================*/
void usb_xhci_poll(void);          /* 前向声明：handler 与下面的实现互相引用 */
static int g_xhci_irq = -1;
int usb_xhci_irq_active(void) { return g_xhci_irq > 0; }

/* 【重入保护】事件环只有一个 dequeue 游标，keyboard/mouse 事件由
   xhci_kbd_intr_check() 单一函数消费（见注释）。中断上半部与用户态
   usb_xhci_poll()（桌面/终端每帧调一次）可能同时在跑 —— 让 IRQ 恰好插进
   "dispatch 已完成、游标尚未推进"那一瞬间，同一条报文体就会被分发两次
   （表现为按键重复/鼠标双倍位移），游标也可能被双推进而跳过事件。
   因此：任何时刻只允许一个执行者进入，另一个只登记"有事件待处理"，
   由持锁者收尾后再补跑一轮。 */
static volatile int g_xhci_poll_busy;
static volatile int g_xhci_irq_pending;

static int xhci_irq_handler(int irq, void *dev_id) {
    (void)irq; (void)dev_id;
    if (!g_xhci_ready) return 0;
    uint32_t sts = op_read(&g_xhci, XHCI_OP_USBSTS);
    if (!(sts & XHCI_STS_EINT)) return 0;              /* 共享线：不是本设备 */
    op_write(&g_xhci, XHCI_OP_USBSTS, XHCI_STS_EINT);  /* 写 1 清 */
    if (g_xhci_poll_busy) { g_xhci_irq_pending = 1; return 1; }
    /* 只在"稳态"（键鼠已枚举）里做事件处理：此时 usb_xhci_poll 的路径只碰
       intr ring + 键鼠事件，不会去动命令环。枚举阶段要下发 Address Device /
       Configure Endpoint 并自旋等 CMD_COMP，那套流程必须留在用户态/主线上跑：
       放进 IF=0 的 IRQ 里既长时间关中断，又可能和正在等 MSC 传输事件的
       主线自旋循环抢同一个事件环。所以枚举期只登记 pending，由每帧的
       usb_xhci_poll() 正常推进。 */
    if (g_xhci.kbd_slot < 0 && g_xhci.mouse_slot < 0) { g_xhci_irq_pending = 1; return 1; }
    usb_xhci_poll();                                   /* 事件环：键鼠中断 IN 事件 */
    return 1;
}

void usb_xhci_poll(void);

static void xhci_try_irq(void) {
    extern int pci_device_total(void);
    extern struct pci_device *pci_device_at(int);
    extern int ioapic_route_irq(uint8_t irq, uint8_t vector, int unmask);
    extern int request_irq(unsigned int irq, irq_handler_t h, unsigned long flags,
                           const char *name, void *dev_id);
    int total = pci_device_total();
    for (int i = 0; i < total; i++) {
        struct pci_device *d = pci_device_at(i);
        if (!d) continue;
        if (d->class_code != 0x0C || d->subclass != 0x03) continue;
        if (d->prog_if != 0x30) continue;              /* xHCI(USB3) 而非 EHCI */
        uint32_t irq = d->irq;
        if (irq == 0 || irq >= 16) break;              /* IDT 只装了 32..47 */
        if (ioapic_route_irq((uint8_t)irq, (uint8_t)(32 + irq), 1) != 0) break;
        if (request_irq((unsigned)(32 + irq), xhci_irq_handler,
                        IRQF_SHARED, "xhci", NULL) != 0) break;
        g_xhci_irq = (int)irq;
        printk("xHCI: 中断已启用 IRQ=%u -> 向量%u (事件驱动)\n", irq, 32 + irq);
        return;
    }
    printk("xHCI: 无可用 INTx, 保持 tick 轮询\n");
}

/* ==================== 主轮询/状态机 ==================== */
static void xhci_poll_body(struct xhci_ctrl *c) {
    if (!g_xhci_ready) return;

    /* 已枚举的设备: 统一检查事件(键盘+鼠标) + 各补一笔轮询 */
    if (c->kbd_slot >= 0 || c->mouse_slot >= 0) {
        xhci_kbd_intr_check(c);          /* 统一事件分发(键盘/鼠标 ring) */
        if (c->kbd_slot >= 0)   xhci_kbd_intr_poll_start(c);
        if (c->mouse_slot >= 0) xhci_mouse_intr_poll_start(c);
        return;
    }

    /* 枚举中: 在已连接端口上枚举键盘/鼠标(各 HID 设备独立 slot) */
    if (c->enum_state == 0) {
        /* 找第一个尚未枚举的连接端口 */
        int p = -1;
        for (uint32_t pp = 1; pp <= c->max_ports; pp++) {
            if (pp == c->msc_port) continue;     /* 跳过已被 MSC 后端占用的端口 */
            if (op_read(c, XHCI_OP_PORTSC + pp * 16) & PORTSC_CCS) { p = (int)pp; break; }
        }
        if (p > 0) { c->enum_port = (uint32_t)p; c->enum_state = 1; c->enum_timer = 0; }
        return;
    }
    if (c->enum_state == 1) {
        if (++c->enum_timer > 5) {   /* 稍等端口稳定 */
            /* 先枚举键盘, 再枚举鼠标(下一轮枚举找下一个端口) */
            int ok = -1;
            if (c->kbd_slot < 0) {
                if (xhci_enumerate_keyboard(c, c->enum_port) == 0) {
                    c->kbd_report_buf = xhci_alloc(KBD_REPORT_SIZE, &c->kbd_report_phys);
                    if (c->kbd_report_buf) xhci_kbd_intr_poll_start(c);
                    ok = 1;
                }
            } else if (c->mouse_slot < 0) {
                if (xhci_enumerate_mouse(c, c->enum_port) == 0) {
                    c->mouse_report_buf = xhci_alloc(MOUSE_REPORT_SIZE, &c->mouse_report_phys);
                    if (c->mouse_report_buf) xhci_mouse_intr_poll_start(c);
                    ok = 1;
                }
            }
            (void)ok;
            c->enum_state = 0;   /* 完成或失败, 下次再找下一个端口 */
        }
        return;
    }
}

/* 对外入口：唯一进入点 + 重入保护（见文件上方 g_xhci_poll_busy 注释）。
   pending 补跑上限 8 轮：键鼠各只有一笔未完成传输，正常一轮就排空；
   上限只为防御"设备疯狂报事件"把内核锁在这条路径上。 */
void usb_xhci_poll(void) {
    if (!g_xhci_ready) return;
    if (g_xhci_poll_busy) { g_xhci_irq_pending = 1; return; }
    g_xhci_poll_busy = 1;
    for (int round = 0; round < 8; round++) {
        g_xhci_irq_pending = 0;
        xhci_poll_body(&g_xhci);
        if (!g_xhci_irq_pending || !g_xhci_ready) break;
    }
    g_xhci_poll_busy = 0;
}

/* ====================  USB-MSC(大容量存储)后端 ==================== */
/* 复用同一 xHCI 控制器的命令环/事件环, 为 MSC 设备(如 SATA 硬盘盒)提供
   独立的 bulk IN / bulk OUT 两个端点与各自传输环。CBW/CSW 与 SCSI 命令
   封装在 usb_msc.c, 这里只负责: 枚举 MSC 设备 + 一笔 bulk 数据传输。 */

/* Disable Slot 命令(回收 slot 以兼容重试) */
static int xhci_cmd_disable_slot(struct xhci_ctrl *c, int slot) {
    struct xhci_trb trb; memset(&trb, 0, sizeof(trb));
    trb.word2 = (uint32_t)slot;
    trb.status = ((uint32_t)slot << 24) | ((uint32_t)TRB_DISABLE_SLOT << 10);
    xhci_ring_cmd(c, &trb);
    int guard = 0;
    while (guard++ < 2000) {
        struct xhci_trb *ev = &c->ev.trbs[c->ev.deq_index];
        if ((ev->status & 0x1) == c->ev.cc) {
            uint8_t type = (ev->status >> 10) & 0x3F;
            if (type == TRB_CMD_COMP) {
                uint64_t erdp = c->ev.seg_base_phys + (uint64_t)c->ev.deq_index * 16;
                xhci_write32(c->mmio_base + c->rt_offset + 0x18, (uint32_t)erdp);
                xhci_write32(c->mmio_base + c->rt_offset + 0x1C, (uint32_t)(erdp >> 32));
                c->ev.deq_index = (c->ev.deq_index + 1) % XHCI_MAX_TRB;
                if (c->ev.deq_index == 0) c->ev.cc ^= 1;
                return 0;
            }
            c->ev.deq_index = (c->ev.deq_index + 1) % XHCI_MAX_TRB;
            if (c->ev.deq_index == 0) c->ev.cc ^= 1;
        }
        udelay(50);
    }
    return -2;
}

/* Configure Endpoint 命令(增加 bulk 端点上下文) */
static int xhci_cmd_configure_ep(struct xhci_ctrl *c, int slot, uint64_t in_ctx_phys) {
    struct xhci_trb trb; memset(&trb, 0, sizeof(trb));
    trb.word0 = (uint32_t)in_ctx_phys;
    trb.word1 = (uint32_t)(in_ctx_phys >> 32);
    trb.word2 = (uint32_t)slot;
    trb.status = ((uint32_t)slot << 24) | ((uint32_t)TRB_CONFIGURE_EP << 10);
    xhci_ring_cmd(c, &trb);
    int guard = 0;
    while (guard++ < 2000) {
        struct xhci_trb *ev = &c->ev.trbs[c->ev.deq_index];
        if ((ev->status & 0x1) == c->ev.cc) {
            uint8_t type = (ev->status >> 10) & 0x3F;
            if (type == TRB_CMD_COMP) {
                uint8_t cc = (uint8_t)(ev->word2 >> 24);
                uint64_t erdp = c->ev.seg_base_phys + (uint64_t)c->ev.deq_index * 16;
                xhci_write32(c->mmio_base + c->rt_offset + 0x18, (uint32_t)erdp);
                xhci_write32(c->mmio_base + c->rt_offset + 0x1C, (uint32_t)(erdp >> 32));
                c->ev.deq_index = (c->ev.deq_index + 1) % XHCI_MAX_TRB;
                if (c->ev.deq_index == 0) c->ev.cc ^= 1;
                return (cc == 1) ? 0 : -1;
            }
            c->ev.deq_index = (c->ev.deq_index + 1) % XHCI_MAX_TRB;
            if (c->ev.deq_index == 0) c->ev.cc ^= 1;
        }
        udelay(50);
    }
    return -2;
}

/* 一笔 bulk 传输: 在已枚举的 bulk 端点收发 len 字节(内部按 64KB 拆 TRB)。
   返回 0 成功。dir_in: 1=IN(bulk IN 收数据) 0=OUT(bulk OUT 发数据)。 */
int xhci_msc_bulk_xfer(int dir_in, void *buf, uint32_t len) {
    struct xhci_ctrl *c = &g_xhci;
    if (!c->msc_ready) return -1;
    struct xhci_trb *ring = dir_in ? c->msc_in_ring : c->msc_out_ring;
    uint32_t *enq = dir_in ? &c->msc_in_enq : &c->msc_out_enq;
    uint32_t *cyc = dir_in ? &c->msc_in_cycle : &c->msc_out_cycle;
    uint64_t phys = AURA_DMA(buf);
    uint32_t off = 0;
    uint64_t last_phys = 0;
    while (len - off > 0) {
        uint32_t chunk = len - off;
        if (chunk > 65536) chunk = 65536;
        xhci_enq(ring, enq, cyc, (uint32_t)(phys + off),
                 (uint32_t)((phys + off) >> 32), TRB_D2_LEN(chunk),
                 ((uint32_t)TRB_NORMAL << 10) | TRB_IOC);
        struct xhci_trb *last = &ring[*enq - 1];
        last_phys = AURA_DMA(last);
        off += chunk;
    }
    uint8_t ep = dir_in ? c->msc_bulk_in_ep : c->msc_bulk_out_ep;
    db_write(c, (uint32_t)c->msc_slot * 4,
             (uint32_t)(((ep & 0x0F) * 2) + ((ep & 0x80) ? 1u : 0u)));   /* target=DCI */
    struct xhci_rb rb = { c->msc_slot, ep,
                          dir_in ? c->msc_in_phys : c->msc_out_phys, enq, cyc, ring };
    return xhci_wait_xfer(c, last_phys, 3000000, &rb);
}

/* 枚举 USB-MSC 设备: 找 Mass Storage + Bulk-Only 接口, 配置 bulk 端点。
   成功返回 0 并置 msc_ready; 否则 -1。 */
int xhci_msc_enumerate(void) {
    struct xhci_ctrl *c = &g_xhci;
    if (!g_xhci_ready) return -1;
    if (c->msc_ready) return 0;

    for (uint32_t port = 1; port <= c->max_ports; port++) {
        if (!(op_read(c, XHCI_OP_PORTSC + port * 16) & PORTSC_CCS)) continue;

        int slot = xhci_cmd_enable_slot(c);
        if (slot <= 0) continue;

        uint64_t in_ctx_phys;
        struct xhci_input_ctx *ictx = xhci_alloc(sizeof(*ictx), &in_ctx_phys);
        if (!ictx) { xhci_cmd_disable_slot(c, slot); continue; }
        memset(ictx, 0, sizeof(*ictx));
        uint64_t dev_ctx_phys;
        struct xhci_dev_ctx *dctx = xhci_alloc(sizeof(*dctx), &dev_ctx_phys);
        if (!dctx) { xhci_cmd_disable_slot(c, slot); continue; }
        memset(dctx, 0, sizeof(*dctx));

        ictx->add_flags = (1 << 0) | (1 << 1);
        ictx->slot.word0 = 0;
        ictx->slot.word1 = (port << 16);
        ictx->slot.word3 = 0;
        ictx->ep[0].word1 = (64 << 16) | (4u << 3);   /* EPType=4(Control) */
        ictx->ep[0].word2 = (uint32_t)c->ep0_phys;
        ictx->ep[0].word3 = (uint32_t)(c->ep0_phys >> 32) | 1u;   /* DCS=1 */
        if (xhci_cmd_address_device(c, slot, in_ctx_phys) != 0) {
            printk("xHCI MSC: port %u address 失败\n", port);
            xhci_cmd_disable_slot(c, slot); continue;
        }
        c->dcbaa[slot] = dev_ctx_phys;

        memset(c->ctrl_buf, 0, 8);
        if (xhci_control_transfer(c, slot, 0x80, 0x06, 0x0100, 0, 8, c->ctrl_buf, 1) != 0) {
            xhci_cmd_disable_slot(c, slot); continue;
        }
        if (xhci_get_config(c, slot) != 0) {
            xhci_cmd_disable_slot(c, slot); continue;
        }
        /* 解析配置描述符找 MSC(Bulk-Only)接口与 bulk 端点 */
        uint8_t *d = c->ctrl_buf;
        int iface = -1; uint8_t bout = 0, bin = 0; uint16_t mps_out = 512, mps_in = 512;
        for (int i = 0; i + 9 < 512; ) {   /* 同上 */
            uint8_t len = d[i]; if (len < 2) break;
            uint8_t dtype = d[i + 1];
            if (dtype == 0x04) {                       /* Interface */
                uint8_t cls = d[i + 5], sub = d[i + 6], proto = d[i + 7];
                if (cls == 0x08 && sub == 0x06) iface = d[i + 2];
            } else if (dtype == 0x05 && iface >= 0) {  /* Endpoint */
                uint8_t addr = d[i + 2], attr = d[i + 3];
                uint16_t mps = (uint16_t)(d[i + 4] | (d[i + 5] << 8));
                if ((attr & 0x03) == 0x02) {           /* bulk */
                    if (addr & 0x80) { bin = addr; mps_in = mps; }
                    else { bout = addr; mps_out = mps; }
                }
            }
            i += len;
        }
        if (iface < 0 || !bout || !bin) { xhci_cmd_disable_slot(c, slot); continue; }

        (void)xhci_control_transfer(c, slot, 0x00, 0x09, 0x0001, 0, 0, c->ctrl_buf, 0); /* Set Config */
        (void)xhci_control_transfer(c, slot, 0x21, 0xFF, 0, 0, 0, c->ctrl_buf, 0);       /* BOT Mass Storage Reset */
        memset(c->ctrl_buf, 0, 1);
        (void)xhci_control_transfer(c, slot, 0xA1, 0xFE, 0, 0, 1, c->ctrl_buf, 1);       /* Get Max LUN */
        c->msc_max_lun = c->ctrl_buf[0];

        int dci_out = (bout & 0x0F) * 2;            /* OUT EPn -> DCI 2n */
        int dci_in  = (bin & 0x0F) * 2 + 1;         /* IN  EPn -> DCI 2n+1 */
        memset(ictx, 0, sizeof(*ictx));
        ictx->add_flags = (1u << 0) | (1u << dci_out) | (1u << dci_in);
        /* EP Context DW0=Interval(bulk=0), DW1=CErr|EPType|MaxPacket(bits31:16):
           Bulk OUT=2, Bulk IN=6(原写 3 是 Interrupt IN) */
        ictx->ep[dci_out - 1].word0 = 0;
        ictx->ep[dci_out - 1].word1 = (3u << 1) | (2u << 3) | ((uint32_t)mps_out << 16);
        ictx->ep[dci_out - 1].word2 = (uint32_t)c->msc_out_phys;
        ictx->ep[dci_out - 1].word3 = (uint32_t)(c->msc_out_phys >> 32) | (c->msc_out_cycle ? 1u : 0u);
        ictx->ep[dci_in - 1].word0 = 0;
        ictx->ep[dci_in - 1].word1 = (3u << 1) | (6u << 3) | ((uint32_t)mps_in << 16);
        ictx->ep[dci_in - 1].word2 = (uint32_t)c->msc_in_phys;
        ictx->ep[dci_in - 1].word3 = (uint32_t)(c->msc_in_phys >> 32) | (c->msc_in_cycle ? 1u : 0u);
        if (xhci_cmd_configure_ep(c, slot, in_ctx_phys) != 0) {
            printk("xHCI MSC: port %u configure endpoint 失败\n", port);
            xhci_cmd_disable_slot(c, slot); continue;
        }

        c->msc_slot = slot;
        c->msc_port = port;
        c->msc_dev_addr = (uint8_t)slot;
        c->msc_bulk_in_ep = bin;
        c->msc_bulk_out_ep = bout;
        c->msc_ready = 1;
        printk("xHCI MSC: 已枚举 slot=%d port=%u bulk_out=%02x bulk_in=%02x max_lun=%u\n",
               slot, port, bout, bin, c->msc_max_lun);
        return 0;
    }
    printk("xHCI MSC: 未找到 Mass Storage 设备(硬盘盒未接或走其他控制器)\n");
    return -1;
}

/* ==================== 初始化入口(由驱动表调用) ==================== */
int usb_xhci_init(void) {
    struct xhci_ctrl *c = &g_xhci;
    memset(c, 0, sizeof(*c));
    c->kbd_slot = -1;
    c->mouse_slot = -1;
    int found = 0;
    int total = pci_device_total();
    for (int i = 0; i < total; i++) {
        struct pci_device *dev = pci_device_at(i);
        if (!dev) continue;
        if (dev->class_code == 0x0C && dev->subclass == 0x03) {
            uint64_t base = 0;
            uint32_t b0 = dev->bar[0];
            uint32_t b1 = dev->bar[1];
            if (b0 & 0x1) {          /* I/O BAR: xHCI 规范不允许，跳过 */
                printk("xHCI: 控制器使用 IO BAR, 跳过\n");
                continue;
            }
            /* 【修复】只有 64 位 Memory BAR(bit2:1=10)才把 BAR1 当高 32 位。
               原实现无条件 `base |= bar[1] << 32`：xHCI 的 BAR0 通常是 32 位
               MMIO，BAR1 常是 MSI-X/其它独立 BAR —— 盲拼会污染高 32 位，
               MMIO 基址整体错位，读回 0xFFFFFFFF，HCRST 恒 1、reset 超时。
               这正是想修的现象；nvme.c:157 / e1000e.c:182 已按 bit2:1
               判定并写过注释，这里补齐，避免同一坑在第三个驱动复发。 */
            if ((b0 & 0x6) == 0x4)
                base = ((uint64_t)b1 << 32) | (uint64_t)(b0 & ~0xFULL);
            else
                base = (uint64_t)(b0 & ~0xFULL);
            c->bus = dev->bus;
            c->slot_pci = dev->slot;
            c->func = dev->func;
            c->mmio_base = base;
            found = 1;
            break;
        }
    }
    if (!found) {
        printk("xHCI: 未找到 USB3 控制器(无真机/无QEMU nec-usb-xhci)\n");
        return -1;
    }
    printk("xHCI: 发现控制器 phys=%lx\n", (unsigned long)c->mmio_base);
    c->mmio_base = xhci_map_mmio(c->mmio_base);
    if (c->mmio_base == 0) { printk("xHCI: MMIO 映射失败\n"); return -1; }
    int rc = xhci_init_controller(c);
    /* 控制器起好之后才接中断：此前事件环尚未建立，handler 会读到无效环。 */
    if (rc == 0) xhci_try_irq();
    return rc;
}

/* ==================== 驱动自注册 ====================
   不再由驱动管理器内置表点名；由本文件自己把初始化函数登记进运行时表。
   类别 3、优先级 30、延迟探测 1。 */
int xhci_模块注册总线(void)
{
    extern int 驱动_自注册(const char *, int (*)(void), uint32_t, uint32_t, int);
    return 驱动_自注册("USB子系统", usb_xhci_init, 3u, 30u, 1);
}

