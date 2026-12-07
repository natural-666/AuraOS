// ============================================================================
/* 注释规则：二字词语，四字成语，五字短语，极简明了，只述所为，不作解释。 */
// AuraOS ACPI 电源管理驱动 —— 全自研
// 功能: 解析 ACPI 表(RSDP/RSDT/XSDT/FADT) -> 定位 PM1 控制寄存器
//       实现 acpi_poweroff() / acpi_reboot()
// 适配Aura调度引擎
// ============================================================================

#include <stdint.h>
#include <stddef.h>
#include <string.h>
#include "Aura内核唯一总契约头.h"

/* ---- ACPI 表头(所有 SDT 通用) ---- */
struct acpi_sdt_hdr {
    char     sig[4];
    uint32_t length;
    uint8_t  revision;
    uint8_t  checksum;
    char     oem_id[6];
    char     oem_table_id[8];
    uint32_t oem_revision;
    uint32_t creator_id;
    uint32_t creator_revision;
};

struct acpi_rsdp {
    char     sig[8];       /* "RSD PTR " */
    uint8_t  checksum;
    char     oem_id[6];
    uint8_t  revision;
    uint32_t rsdt_addr;    /* 32-bit RSDT 物理地址 */
    uint32_t length;       /* 从 revision 2 起 */
    uint64_t xsdt_addr;    /* 64-bit XSDT 物理地址 */
    uint8_t  xchecksum;
    uint8_t  reserved[3];
};

/* FADT 字段偏移(表头 36 字节后的标准布局) */
#define FADT_SMI_CMD       48   /* 4 字节: SMI Command Port */
#define FADT_ACPI_ENABLE   52   /* 1 字节: ACPI_ENABLE 命令值 */
#define FADT_PM1A_CNT_BLK  64   /* 4 字节: PM1a Control Block 端口 */
#define FADT_PM1B_CNT_BLK  68
#define FADT_PM1_CNT_LEN   89   /* 1 字节 */
#define FADT_RESET_REG     120  /* Generic Address Structure (12 字节), 由 116 修正 */
#define FADT_RESET_VAL     132  /* 1 字节, 由 128 修正 */

/* Generic Address Structure */
struct acpi_gas {
    uint8_t  space_id;     /* 0=系统内存 1=系统IO */
    uint8_t  bit_width;
    uint8_t  bit_offset;
    uint8_t  access_size;
    uint64_t address;
};

static uint16_t g_pm1a_cnt = 0;
static uint16_t g_pm1b_cnt = 0;
static uint8_t  g_pm1_cnt_len = 4;
static uint16_t g_smi_cmd = 0;          /* SMI_CMD 端口(0=固件不支持 ACPI 模式切换) */
static uint8_t  g_acpi_enable = 0;      /* ACPI_ENABLE 命令值 */
static struct acpi_gas g_reset_reg;
static uint8_t  g_reset_val = 0;

static inline void io_out8(uint16_t port, uint8_t v) {
    __asm__ __volatile__("outb %0, %1" : : "a"(v), "d"(port));
}
static inline uint8_t io_in8(uint16_t port) {
    uint8_t v;
    __asm__ __volatile__("inb %1, %0" : "=a"(v) : "d"(port));
    return v;
}
/* : PM1_CNT / SLP_CNT 是 16 位寄存器, 必须一次 outw——
   原先分两次 outb 写低/高字节, VirtualBox 的 ACPI 设备不认, 表现为
   "无法关机: 硬件未响应关机请求"。 */
static inline void io_out16(uint16_t port, uint16_t v) {
    __asm__ __volatile__("outw %0, %1" : : "a"(v), "d"(port));
}
/* 尝试之间留出固件响应时间(约数十 ms) */
static void acpi_try_delay(void) {
    for (volatile int i = 0; i < 1000000; i++) __asm__ __volatile__("pause");
}

/* 在 0xE0000-0xFFFFF 搜索 RSDP(16字节对齐) */
static struct acpi_rsdp *acpi_find_rsdp(void) {
    for (uint64_t addr = 0xE0000ULL; addr < 0x100000ULL; addr += 16) {
        struct acpi_rsdp *r = (struct acpi_rsdp *)(uintptr_t)addr;
        if (memcmp(r->sig, "RSD PTR ", 8) == 0)
            return r;
    }
    return NULL;
}

/* 取根表物理地址(RSDT 或 XSDT) */
static uint64_t acpi_get_root(struct acpi_rsdp *rsdp) {
    if (rsdp->revision >= 2 && rsdp->xsdt_addr != 0)
        return rsdp->xsdt_addr;
    return (uint64_t)rsdp->rsdt_addr;
}

/* 解析 root 表(RSDT 或 XSDT), 返回 FADT 物理地址 */
static uint64_t acpi_locate_fadt(uint64_t root_phys) {
    struct acpi_sdt_hdr *root = (struct acpi_sdt_hdr *)(uintptr_t)root_phys;
    uint32_t len = root->length;
    uint64_t entries_base;
    int is64 = (memcmp(root->sig, "XSDT", 4) == 0);
    if (is64)
        entries_base = root_phys + sizeof(struct acpi_sdt_hdr);
    else
        entries_base = root_phys + sizeof(struct acpi_sdt_hdr);

    int n = (int)((len - sizeof(struct acpi_sdt_hdr)) / (is64 ? 8 : 4));
    for (int i = 0; i < n; i++) {
        uint64_t tbl;
        if (is64) {
            uint64_t *p = (uint64_t *)(uintptr_t)entries_base;
            tbl = p[i];
        } else {
            uint32_t *p = (uint32_t *)(uintptr_t)entries_base;
            tbl = (uint64_t)p[i];
        }
        struct acpi_sdt_hdr *h = (struct acpi_sdt_hdr *)(uintptr_t)tbl;
        if (memcmp(h->sig, "FACP", 4) == 0)
            return tbl;
    }
    return 0;
}

/* 引导器 multiboot2 ACPI 标签给出的 RSDP 地址（UEFI 下 EBDA 常为空） */
uint64_t g_acpi_rsdp_hint = 0;

/* ACPI 初始化: 定位 PM 寄存器, 供关机/重启使用 */
void acpi_init(void) {
    struct acpi_rsdp *rsdp = NULL;
    if (g_acpi_rsdp_hint && g_acpi_rsdp_hint < 0x100000000ULL)
        rsdp = (struct acpi_rsdp *)(uintptr_t)g_acpi_rsdp_hint;
    if (!rsdp || memcmp(rsdp->sig, "RSD PTR ", 8) != 0)
        rsdp = acpi_find_rsdp();
    if (!rsdp) {
        printk("ACPI: 未找到 RSDP (无 ACPI/虚拟机未提供)\n");
        return;
    }
    printk("ACPI: 找到 RSDP (OEM: %.6s, ver %d)\n", rsdp->oem_id, rsdp->revision);

    uint64_t root = acpi_get_root(rsdp);
    uint64_t fadt = acpi_locate_fadt(root);
    if (fadt == 0) {
        printk("ACPI: 未找到 FADT\n");
        return;
    }
    uint8_t *f = (uint8_t *)(uintptr_t)fadt;
    /* PM1a/PM1b Control Block 端口(32位 LE) */
    g_pm1a_cnt = *(uint32_t *)(f + FADT_PM1A_CNT_BLK) & 0xFFFF;
    g_pm1b_cnt = *(uint32_t *)(f + FADT_PM1B_CNT_BLK) & 0xFFFF;
    g_pm1_cnt_len = f[FADT_PM1_CNT_LEN] ? f[FADT_PM1_CNT_LEN] : 4;

    /* SMI_CMD / ACPI_ENABLE: 真机进入 ACPI 模式用 */
    g_smi_cmd     = *(uint32_t *)(f + FADT_SMI_CMD) & 0xFFFF;
    g_acpi_enable = f[FADT_ACPI_ENABLE];

    /* RESET 寄存器(GAS, 12 字节) */
    memcpy(&g_reset_reg, f + FADT_RESET_REG, sizeof(g_reset_reg));
    g_reset_val = f[FADT_RESET_VAL];

    printk("ACPI: PM1a_CNT=0x%x PM1b_CNT=0x%x SMI_CMD=0x%x ACPI_EN=%d\n",
           g_pm1a_cnt, g_pm1b_cnt, g_smi_cmd, g_acpi_enable);
    printk("ACPI: reset(Space=%d Width=%d Port=0x%llx Val=0x%x)\n",
           g_reset_reg.space_id, g_reset_reg.bit_width,
           (unsigned long long)g_reset_reg.address, g_reset_val);
}

/* 写一次 S5 睡眠控制字: val = (SLP_TYP << 10) | SLP_EN(bit13=0x2000)。
   SLP_TYP 由平台 DSDT 的 \_S5 声明, 各虚拟机/真机不同:
     · VirtualBox / 多数真机: 5  → 0x3400
     · QEMU / Bochs        : 0  → 0x2000
   未声明的 SLP_TYP 会被固件忽略, 故可安全地按序尝试。 */
static void acpi_write_s5(uint16_t port, uint16_t slp_typ, const char *tag) {
    if (!port) return;
    uint16_t val = (uint16_t)((slp_typ << 10) | 0x2000);
    printk("  关机尝试 %s: outw(0x%x, 0x%x)\n", tag, port, val);
    io_out16(port, val);
    acpi_try_delay();
}

/* 关机(S5): 多路尝试。
   修复"无法关机(VirtualBox)":
     1) 端口必须用 FADT 声明的 PM1a_CNT(本机 0xB004), 原先硬编码 0x4004
        (PIIX 版 VBox 端口) 在本机不存在;
     2) SLP_TYP 原先硬编码 7(0x3C00) —— VBox 的 S5 是 5(0x3400), 写错无效;
     3) PM1_CNT 是 16 位寄存器, 原先分两次 outb 写, VBox 不识别 → 改用 outw。 */
void acpi_poweroff(void) {
    printk("K69: 执行关机 (ACPI S5 多路尝试)...\n");
    /* 0) 请求进入 ACPI 模式(真机必需; SMI_CMD 为 0 时跳过) */
    if (g_smi_cmd != 0 && g_acpi_enable != 0) {
        printk("  ACPI 模式请求: outb(0x%x, 0x%x)\n", g_smi_cmd, g_acpi_enable);
        io_out8(g_smi_cmd, g_acpi_enable);
        acpi_try_delay();
    }
    /* 1) FADT 声明的 PM1 控制寄存器(权威端口): 先 TYP=5, 再 TYP=0 */
    if (g_pm1a_cnt) {
        acpi_write_s5(g_pm1a_cnt, 5, "PM1a TYP=5");
        acpi_write_s5(g_pm1a_cnt, 0, "PM1a TYP=0");
    }
    if (g_pm1b_cnt) {
        acpi_write_s5(g_pm1b_cnt, 5, "PM1b TYP=5");
        acpi_write_s5(g_pm1b_cnt, 0, "PM1b TYP=0");
    }
    /* 2) 模拟器固定端口(与固件无关的"立即断电"后门), 与上面重复的跳过 */
    if (g_pm1a_cnt != 0x0604 && g_pm1b_cnt != 0x0604)
        acpi_write_s5(0x0604, 0, "QEMU 0x604");
    if (g_pm1a_cnt != 0xB004 && g_pm1b_cnt != 0xB004)
        acpi_write_s5(0xB004, 0, "Bochs 0xB004");
    if (g_pm1a_cnt != 0x4004 && g_pm1b_cnt != 0x4004)
        acpi_write_s5(0x4004, 5, "VBox 0x4004");
    /* 3) 再重试一轮(部分固件需第二次写入才生效) */
    if (g_pm1a_cnt) {
        acpi_write_s5(g_pm1a_cnt, 5, "PM1a TYP=5 重试");
        acpi_write_s5(g_pm1a_cnt, 0, "PM1a TYP=0 重试");
    }
    /* 2b) ACPI 未初始化时，探测 VMware 的 PM1 块（0x4000 段） */
    if (g_pm1a_cnt == 0) {
        for (uint16_t p = 0x4000; p <= 0x400C; p += 4)
            acpi_write_s5(p, 5, "VMware PM");
    }
    /* 3) VMware backdoor 关机：VMware 不认上面的通用端口，也不保证暴露 PM1a */
    {
        uint32_t eax = 0x564D5868u;   /* 'VMXh' magic */
        uint32_t ebx = 6;             /* BDOOR_CMD_POWEROFF */
        uint32_t ecx = 0;
        uint32_t edx = 0x5658;        /* BDOOR_PORT */
        printk("  关机尝试 VMware backdoor: inl(0x5658)\n");
        __asm__ __volatile__("inl %%dx, %%eax"
                             : "+a"(eax)
                             : "b"(ebx), "c"(ecx), "d"(edx));
        acpi_try_delay();
    }
    printk("K69: 硬件未响应关机请求(已尽力)\n");
    /* 保留短等待: 若固件正在断电, 此期间内不再继续输出 */
    for (volatile int i = 0; i < 3000000; i++) __asm__ __volatile__("pause");
}

/* 重启: 优先 ACPI reset 寄存器, 否则 0xCF9/键盘控制器 */
void acpi_reboot(void) {
    printk("ACPI: 执行重启...\n");
    /* 方法1: ACPI RESET 寄存器(通常 IO 0x0CF9 或 0x64) */
    if (g_reset_reg.space_id == 1 && g_reset_reg.address != 0) {
        io_out8((uint16_t)g_reset_reg.address, g_reset_val);
    }
    /* 方法2: Reset Control Register 0xCF9 */
    io_out8(0xCF9, 0x02);
    io_out8(0xCF9, 0x06);
    /* 方法3: 键盘控制器(8042) */
    uint8_t good = 0;
    for (int i = 0; i < 100; i++) {
        if ((io_in8(0x64) & 0x02) == 0) { good = 1; break; }
    }
    if (good) io_out8(0x64, 0xFE);
    /* 方法4: 三键重启端口 */
    io_out8(0x92, 0x01);
    for (volatile int i = 0; i < 1000000; i++);
    /* 最后手段: 停机等待硬件动作（不再满核空转） */
    for (;;) __asm__ __volatile__("cli; hlt");
}
