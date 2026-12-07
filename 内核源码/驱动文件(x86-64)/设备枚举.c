// ============================================================================
/* 注释规则：二字词语，四字成语，五字短语，极简明了，只述所为，不作解释。 */
// AuraOS设备枚举模块
// 功能: PCI/ACPI设备扫描
// 适配Aura调度引擎
// ============================================================================

#include <stdint.h>
#include <stddef.h>
#include <string.h>
#include "Aura内核唯一总契约头.h"

void pci_scan_bus(uint8_t bus);
void acpi_init(void);

// PCI配置空间端口
#define PCI_CONFIG_ADDR 0xCF8
#define PCI_CONFIG_DATA 0xCFC

// PCI设备结构(定义见 Aura内核唯一总契约头.h, 本文件实例化数组)

// 最大PCI设备数
#define MAX_PCI_DEVICES 256
static struct pci_device pci_devices[MAX_PCI_DEVICES];
static int pci_device_count = 0;

// PCI类代码名称
static const char* pci_class_names[] = {
    "旧设备", "存储", "网络", "显示", "多媒体", "内存", "桥接",
    "通信", "系统", "输入", "坞站", "处理器", "串行总线", "无线",
    "智能IO", "卫星通信", "加密", "信号处理", "加速", "非标",
    "保留"
};

// 读取PCI配置空间 (32位)
uint32_t pci_read_config(uint8_t bus, uint8_t slot, uint8_t func, uint8_t offset) {
    uint32_t address = (uint32_t)((bus << 16) | (slot << 11) | (func << 8) | 
                                   (offset & 0xFC) | 0x80000000);
    
    __asm__ __volatile__ (
        "outl %0, %1"
        :
        : "a"(address), "d"(PCI_CONFIG_ADDR)
    );
    
    uint32_t data;
    __asm__ __volatile__ (
        "inl %1, %0"
        : "=a"(data)
        : "d"(PCI_CONFIG_DATA)
    );
    
    return data;
}

// 写入PCI配置空间 (32位)
void pci_write_config(uint8_t bus, uint8_t slot, uint8_t func, uint8_t offset, uint32_t value) {
    uint32_t address = (uint32_t)((bus << 16) | (slot << 11) | (func << 8) | 
                                   (offset & 0xFC) | 0x80000000);
    
    __asm__ __volatile__ (
        "outl %0, %1"
        :
        : "a"(address), "d"(PCI_CONFIG_ADDR)
    );
    
    __asm__ __volatile__ (
        "outl %0, %1"
        :
        : "a"(value), "d"(PCI_CONFIG_DATA)
    );
}

// 检查PCI设备是否存在
bool pci_device_exists(uint8_t bus, uint8_t slot, uint8_t func) {
    uint32_t vendor_device = pci_read_config(bus, slot, func, 0);
    return (vendor_device & 0xFFFF) != 0xFFFF;
}

// 扫描单个PCI设备
void pci_scan_device(uint8_t bus, uint8_t slot, uint8_t func) {
    if (pci_device_count >= MAX_PCI_DEVICES) return;
    
    uint32_t vendor_device = pci_read_config(bus, slot, func, 0);
    uint16_t vendor_id = vendor_device & 0xFFFF;
    uint16_t device_id = vendor_device >> 16;
    
    if (vendor_id == 0xFFFF) return;  // 无设备
    
    struct pci_device *dev = &pci_devices[pci_device_count];
    dev->vendor_id = vendor_id;
    dev->device_id = device_id;
    dev->bus = bus;
    dev->slot = slot;
    dev->func = func;
    
    // 读取更多配置
    uint32_t reg04 = pci_read_config(bus, slot, func, 0x04);
    dev->command = reg04 & 0xFFFF;
    dev->status = reg04 >> 16;
    
    uint32_t reg08 = pci_read_config(bus, slot, func, 0x08);
    dev->revision = reg08 & 0xFF;
    dev->prog_if = (reg08 >> 8) & 0xFF;
    dev->subclass = (reg08 >> 16) & 0xFF;
    dev->class_code = (reg08 >> 24) & 0xFF;
    
    uint32_t reg0C = pci_read_config(bus, slot, func, 0x0C);
    dev->header_type = (reg0C >> 16) & 0x7F;
    
    // 读取BAR(64 位 MMIO BAR 占两个寄存器, 高半截跳过, 防后续 BAR 全部错位)
    for (int i = 0; i < 6; i++) {
        uint32_t bar = pci_read_config(bus, slot, func, 0x10 + i * 4);
        dev->bar[i] = bar;
        if ((bar & 0x6) == 0x4 && i < 5) {
            i++;   /* 高 32 位记 0 占位(当前消费方均 <4GB) */
        }
    }

    /* 中断线：0x3C 低 8 位是 INTx 的 IRQ 号（固件/引导器分配）。
       0 与 0xFF 都表示"未接/未分配"，驱动据此决定退回轮询。
       同时清掉 command 的 bit10（INTx Disable）：PCIe 设备常被固件置位，
       不清的话即使 IO-APIC 路由正确、handler 注册正确，也永远不会来中断 ——
       这是"驱动看着都写对了但不响应"的经典陷阱。 */
    dev->irq = (uint8_t)(pci_read_config(bus, slot, func, 0x3C) & 0xFF);
    if (dev->command & 0x0400) {
        uint32_t cmd = pci_read_config(bus, slot, func, 0x04);
        cmd &= ~0x0400u;
        pci_write_config(bus, slot, func, 0x04, cmd);
        dev->command = (uint16_t)(cmd & 0xFFFF);
    }

    pci_device_count++;

    // 仅 PCI-PCI 桥(subclass 0x04, header type 1)才递归扫描 secondary bus:
    // host bridge(0x06/0x00)等设备的 0x18 寄存器不是 bus 号, 乱读会去扫幽灵总线
    if (dev->class_code == 0x06 && dev->subclass == 0x04 && dev->header_type == 0x01) {
        uint32_t reg18 = pci_read_config(bus, slot, func, 0x18);
        uint8_t secondary_bus = (reg18 >> 8) & 0xFF;
        if (secondary_bus != 0 && secondary_bus > bus) {
            pci_scan_bus(secondary_bus);
        }
    }
}

// 已扫描总线标记: 防"全盲扫 256 总线 + 桥递归"重复枚举同一总线
static uint8_t pci_bus_scanned[256];

// 扫描PCI总线
void pci_scan_bus(uint8_t bus) {
    if (pci_bus_scanned[bus]) return;
    pci_bus_scanned[bus] = 1;
    for (uint8_t slot = 0; slot < 32; slot++) {
        if (!pci_device_exists(bus, slot, 0)) continue;
        
        pci_scan_device(bus, slot, 0);
        
        // 检查是否是多功能设备
        uint32_t reg0C = pci_read_config(bus, slot, 0, 0x0C);
        if (reg0C & 0x00800000) {  // 多功能位
            for (uint8_t func = 1; func < 8; func++) {
                if (pci_device_exists(bus, slot, func)) {
                    pci_scan_device(bus, slot, func);
                }
            }
        }
    }
}

// PCI初始化
void pci_init(void) {
    pci_device_count = 0;
    memset(pci_devices, 0, sizeof(pci_devices));
}

// 扫描所有PCI设备
void pci_scan_devices(void) {
    /* 配置机制1在 x86 上恒可用。原实现用"读回 0xCF8 的 bit31"做自检，
       VMware 的 0xCF8 读回值不保留 bit31 ⇒ 直接 return，设备表为空，
       SVGA/网卡等全部探测不到。删掉该自检，直接扫描。 */
    /* 重复扫描时重置设备表与总线标记, 否则旧记录残留+重复项顶满上限(G7) */
    pci_device_count = 0;
    memset(pci_devices, 0, sizeof(pci_devices));
    memset(pci_bus_scanned, 0, sizeof(pci_bus_scanned));
    for (uint16_t bus = 0; bus < 256; bus++) {
        pci_scan_bus((uint8_t)bus);
    }
}

// 导出 PCI 设备数组访问(供 USB xHCI 驱动等按类扫描)
int pci_device_total(void) { return pci_device_count; }
struct pci_device *pci_device_at(int i) {
    if (i < 0 || i >= pci_device_count) return NULL;
    return &pci_devices[i];
}

// 查找PCI设备
struct pci_device* pci_find_device(uint16_t vendor_id, uint16_t device_id) {
    for (int i = 0; i < pci_device_count; i++) {
        if (pci_devices[i].vendor_id == vendor_id && 
            pci_devices[i].device_id == device_id) {
            return &pci_devices[i];
        }
    }
    return NULL;
}

// 按类查找PCI设备
struct pci_device* pci_find_class(uint8_t class_code, uint8_t subclass) {
    for (int i = 0; i < pci_device_count; i++) {
        if (pci_devices[i].class_code == class_code && 
            pci_devices[i].subclass == subclass) {
            return &pci_devices[i];
        }
    }
    return NULL;
}

// 获取PCI设备数量
int pci_get_device_count(void) {
    return pci_device_count;
}

// 获取PCI设备
struct pci_device* pci_get_device(int index) {
    if (index < 0 || index >= pci_device_count) return NULL;
    return &pci_devices[index];
}

// 打印PCI设备列表
void pci_print_devices(void) {
    printk("PCI设备列表 (%d个设备):\n", pci_device_count);
    
    for (int i = 0; i < pci_device_count; i++) {
        struct pci_device *dev = &pci_devices[i];
        const char *class_name = (dev->class_code < 20) ? 
                                  pci_class_names[dev->class_code] : "未知";
        
        printk("  [%02x:%02x.%x] %04x:%04x - %s\n",
               dev->bus, dev->slot, dev->func,
               dev->vendor_id, dev->device_id,
               class_name);
    }
}

// ============================================================================
// ACPI初始化 (简化版)
// ============================================================================

// ACPI RSDP结构
struct acpi_rsdp {
    char signature[8];
    uint8_t checksum;
    char oem_id[6];
    uint8_t revision;
    uint32_t rsdt_addr;
    uint32_t length;
    uint64_t xsdt_addr;
    uint8_t ext_checksum;
    uint8_t reserved[3];
} __attribute__((packed));

// ACPI SDT头
struct acpi_sdt_header {
    char signature[4];
    uint32_t length;
    uint8_t revision;
    uint8_t checksum;
    char oem_id[6];
    char oem_table_id[8];
    uint32_t oem_revision;
    uint32_t creator_id;
    uint32_t creator_revision;
} __attribute__((packed));

// 查找RSDP
struct acpi_rsdp* acpi_find_rsdp(void) {
    // 在EBDA和0xE0000-0xFFFFF范围内查找
    uint16_t *ebda_ptr = (uint16_t*)0x40E;
    uint64_t ebda = (*ebda_ptr) << 4;
    
    // 搜索EBDA
    for (uint64_t addr = ebda; addr < ebda + 1024; addr += 16) {
        struct acpi_rsdp *rsdp = (struct acpi_rsdp*)addr;
        if (memcmp(rsdp->signature, "RSD PTR ", 8) == 0) {
            return rsdp;
        }
    }
    
    // 搜索0xE0000-0xFFFFF
    for (uint64_t addr = 0xE0000; addr < 0x100000; addr += 16) {
        struct acpi_rsdp *rsdp = (struct acpi_rsdp*)addr;
        if (memcmp(rsdp->signature, "RSD PTR ", 8) == 0) {
            return rsdp;
        }
    }
    
    return NULL;
}

/* ACPI 电源管理已迁移至独立 acpi.c (acpi_poweroff/acpi_reboot) */

// ============================================================================
// ACPI 表遍历 + MADT 解析
// 目的: IO-APIC 基址与 IRQ→GSI 映射必须来自固件，不能写死。
//   真机上 GSI 常被 Interrupt Source Override 重映射（笔记本 EC、PCI 链路、
//   中断线共享），照搬"IRQ1=键盘、IRQ12=鼠标"会把键盘中断送到错误的引脚；
//   IO-APIC 基址也未必是惯例的 0xFEC00000。
// ============================================================================

struct acpi_madt_hdr {
    struct acpi_sdt_header h;   /* 36 字节 */
    uint32_t lapic_addr;
    uint32_t flags;
} __attribute__((packed));

struct acpi_madt_ioapic {
    uint8_t  type;              /* 1 = IOAPIC */
    uint8_t  length;
    uint8_t  id;
    uint8_t  reserved;
    uint32_t addr;              /* MMIO 基址 */
    uint32_t gsi_base;
} __attribute__((packed));

struct acpi_madt_iso {
    uint8_t  type;              /* 2 = Interrupt Source Override */
    uint8_t  length;
    uint8_t  bus;               /* 0 = ISA */
    uint8_t  source;            /* 原 IRQ */
    uint32_t gsi;               /* 实际 GSI */
    uint16_t flags;
} __attribute__((packed));

/* ACPI 表物理地址 → 可访问指针。
   physmap 覆盖范围内（物理 0..AURA_PHYSMAP_LIMIT，现为 4GB）一律走
   aura_phys_to_virt()：<2GB 落老高半区窗口，2–4GB 落 physmap。
   超出 physmap 的表地址退回低区恒等（启动页表只覆盖 0-4GB，属兜底）。 */
static void *acpi_phys_ptr(uint64_t p) {
    if (p < AURA_PHYSMAP_LIMIT) return (void *)(uintptr_t)aura_phys_to_virt(p);
    return (void *)(uintptr_t)p;
}

/* 按签名在 XSDT(优先)/RSDT 中查表，返回表物理地址；0 = 未找到 */
uint64_t acpi_find_table(const char *sig) {
    struct acpi_rsdp *r = acpi_find_rsdp();
    if (!r) return 0;
    if (r->revision >= 2 && r->xsdt_addr) {
        struct acpi_sdt_header *xs = (struct acpi_sdt_header *)acpi_phys_ptr(r->xsdt_addr);
        if (xs && memcmp(xs->signature, "XSDT", 4) == 0 && xs->length >= 36) {
            uint32_t n = (xs->length - 36) / 8;
            uint64_t *ent = (uint64_t *)((uint8_t *)xs + 36);
            for (uint32_t i = 0; i < n; i++) {
                struct acpi_sdt_header *t = (struct acpi_sdt_header *)acpi_phys_ptr(ent[i]);
                if (t && memcmp(t->signature, sig, 4) == 0) return ent[i];
            }
        }
    }
    if (r->rsdt_addr) {
        struct acpi_sdt_header *rs = (struct acpi_sdt_header *)acpi_phys_ptr(r->rsdt_addr);
        if (rs && memcmp(rs->signature, "RSDT", 4) == 0 && rs->length >= 36) {
            uint32_t n = (rs->length - 36) / 4;
            uint32_t *ent = (uint32_t *)((uint8_t *)rs + 36);
            for (uint32_t i = 0; i < n; i++) {
                struct acpi_sdt_header *t = (struct acpi_sdt_header *)acpi_phys_ptr(ent[i]);
                if (t && memcmp(t->signature, sig, 4) == 0) return ent[i];
            }
        }
    }
    return 0;
}

static int      g_madt_done;
static uint64_t g_ioapic_base;
static uint32_t g_ioapic_gsi_base;
static uint32_t g_madt_cpu_cnt;
static uint8_t  g_iso_gsi[256];        /* IRQ → GSI（默认恒等） */
/* 【SMP 串行上线】固件报告的 LAPIC ID 列表（MADT type 0，仅 Enabled）。
   为什么需要它：先前 smp_boot_all() 用 "all-excluding-self" 广播一次叫醒全部 AP，
   于是哪个核先报到、拿到哪个逻辑核号全靠赛跑；串行上线必须能【逐个点名】。 */
#define MADT_LAPIC_MAX 256
static uint8_t  g_madt_lapic[MADT_LAPIC_MAX];
static uint32_t g_madt_lapic_cnt;

static void madt_parse_once(void) {
    if (g_madt_done) return;
    g_madt_done = 1;
    for (int i = 0; i < 256; i++) g_iso_gsi[i] = (uint8_t)i;

    uint64_t mp = acpi_find_table("APIC");
    if (!mp) return;                    /* 无 MADT：调用方回退默认值 */
    struct acpi_madt_hdr *m = (struct acpi_madt_hdr *)acpi_phys_ptr(mp);
    if (!m || m->h.length < sizeof(struct acpi_madt_hdr)) return;

    uint8_t *p   = (uint8_t *)m + 44;    /* 表头(36) + lapic_addr + flags */
    uint8_t *end = (uint8_t *)m + m->h.length;
    int iso_cnt = 0;
    while (p + 2 <= end) {
        uint8_t type = p[0], len = p[1];
        if (len < 2 || p + len > end) break;
        if (type == 0 && len >= 8) {                       /* Processor Local APIC */
            g_madt_cpu_cnt++;
            /* 布局: [0]=type [1]=len [2]=ACPI Processor ID [3]=APIC ID [4..7]=flags
               flags.bit0 = Enabled：禁用的核发 SIPI 永远不会响应，收进列表只会
               让串行上线白等一个超时，故按位过滤。 */
            uint32_t fl = 0;
            memcpy(&fl, p + 4, 4);
            uint8_t aid = p[3];
            if ((fl & 1u) && g_madt_lapic_cnt < MADT_LAPIC_MAX) {
                int dup = 0;
                for (uint32_t i = 0; i < g_madt_lapic_cnt; i++)
                    if (g_madt_lapic[i] == aid) { dup = 1; break; }
                if (!dup) g_madt_lapic[g_madt_lapic_cnt++] = aid;
            }
        } else if (type == 1 && len >= sizeof(struct acpi_madt_ioapic)) {
            struct acpi_madt_ioapic *io = (struct acpi_madt_ioapic *)p;
            if (!g_ioapic_base) {           /* 多 IOAPIC 时只取第一个（全局限定） */
                g_ioapic_base = io->addr;
                g_ioapic_gsi_base = io->gsi_base;
            }
        } else if (type == 2 && len >= sizeof(struct acpi_madt_iso)) {
            struct acpi_madt_iso *iso = (struct acpi_madt_iso *)p;
            if (iso->bus == 0) { g_iso_gsi[iso->source] = (uint8_t)iso->gsi; iso_cnt++; }
        }
        p += len;
    }
    printk("ACPI: MADT IOAPIC=0x%lx gsi_base=%u ISO=%d CPU=%u\n",
           (unsigned long)g_ioapic_base, (unsigned)g_ioapic_gsi_base,
           iso_cnt, (unsigned)g_madt_cpu_cnt);
}

/* IO-APIC MMIO 基址；0 = 固件没给，调用方用 0xFEC00000 兜底 */
uint64_t acpi_ioapic_base(void)        { madt_parse_once(); return g_ioapic_base; }
/* 重定向表索引 = GSI - gsi_base */
uint32_t acpi_ioapic_gsi_base(void)    { madt_parse_once(); return g_ioapic_gsi_base; }
/* 传统 IRQ → 实际 GSI（应用 Interrupt Source Override） */
uint32_t acpi_irq_gsi(uint32_t irq)    { madt_parse_once(); return (irq < 256) ? g_iso_gsi[irq] : irq; }
/* 固件报告的 CPU 数；0 = 无 MADT */
uint32_t acpi_madt_cpu_count(void)     { madt_parse_once(); return g_madt_cpu_cnt; }

/* 可用 LAPIC ID 列表（升序按 MADT 表项顺序）。串行 AP 上线用：
   调用方逐个点名唤醒，前一个报到后才唤醒下一个。返回写入个数；0 = 无 MADT。 */
uint32_t acpi_madt_lapic_ids(uint8_t *out, uint32_t cap) {
    madt_parse_once();
    if (!out || cap == 0) return 0;
    uint32_t n = g_madt_lapic_cnt;
    if (n > cap) n = cap;
    for (uint32_t i = 0; i < n; i++) out[i] = g_madt_lapic[i];
    return n;
}
