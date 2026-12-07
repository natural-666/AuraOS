// ============================================================================
/* 注释规则：二字词语，四字成语，五字短语，极简明了，只述所为，不作解释。 */
// AuraOS 块设备层
// 自研、轻量、与物理介质解耦的块设备接口。
// FAT 文件系统只认本层统一接口（read_sectors / write_sectors），
// 不再关心底层是 ATA PIO / AHCI / USB-MSC —— 后端可插拔。
// 设计目标：自研、不照搬任何现有块层实现，满足“每个后端是一个 .c 驱动”的约定。
// ============================================================================
// 【分层边界 · 标注】
// 本文件目前【同时】装着两层，改代码前先看清自己动的是哪一层：
//
//  A. 抽象层（真正的“块设备接口”，与介质无关）
//     · 注册表与选择：blk_register / blk_count / blk_get / blk_find /
//       blk_set_active / blk_active
//     · 统一读写分派：read_sectors / write_sectors（校验 → 落到
//       bd->read/write 函数指针）
//     · 上层（FAT、磁盘FAT.c）只允许调用这一层。
//
//  B. 具体后端（ATA PIO，硬件相关，不属于块层抽象）
//     · 端口原语：bd_inb / bd_outb / bd_inw / bd_outw
//     · 时序与状态机：ata_pio_wait / 扇区读写的 ATA 实现
//     · 探测与登记：blk_ata_init（探测主/从盘后 blk_register 并把
//       read/write 指向 ATA 实现）
//
// 【本轮不搬迁】按约定只标注不动代码。后续拆分时，B 部分应整体移到
// 驱动侧（如 文件系统/块设备层_ata.c 或 驱动文件(x86-64)/ata_pio.c），
// 抽象层不得直接 include 任何端口 I/O 头/原语；判断标准：
//   删除 B 部分后 A 层仍应能独立编译并通过“空表 + NULL 后端”自检。
// 误改风险提示：在 A 层里调 bd_inb/ata_pio_wait、或在 B 层里直接改
// g_active_blkdev，都是越界 —— 前者把抽象绑死到 ATA，后者让后端反向
// 依赖上层选择状态。
// ============================================================================

#include <stdint.h>

/* 模块总线注册（定义在文件末尾） */
int 块设备模块注册总线(void);
#include <stdbool.h>
#include <string.h>
#include "Aura内核唯一总契约头.h"

// ==================== 块设备抽象结构 ====================
// 结构定义见 Aura内核唯一总契约头.h。此处仅实现与注册表。

// 块设备注册表（静态数组，避免动态分配依赖）
static struct aura_blkdev g_blkdevs[AURA_BLK_MAX];
static int g_blkdev_count = 0;

// 当前被 FAT 使用的默认块设备（disk_init 选中后指向它）
static struct aura_blkdev *g_active_blkdev = NULL;

// ==================== 注册 / 查询 API ====================

/* 注册一个块设备后端，返回设备指针（供后端初始化填充），满则返回 NULL。
 * ----------------------------------------------------------------------------
 * 【同名幂等】后端探测函数可能被重复调用（disk_init 重试、设备重扫、热插拔）。
 * 原实现每次都新占一个槽位，AURA_BLK_MAX=8 很快被同一个设备吃满 ——
 * 之后真正的设备注册失败，表现为"磁盘用着用着突然消失"。
 * 现在同名设备直接复用槽位：清零后重新填充，容量/函数指针不会残留旧值。
 * 注意：复用返回的是同一个地址，调用方之前持有的指针仍然有效。 */
struct aura_blkdev *blk_register(const char *name) {
    if (!name || !*name) return NULL;

    struct aura_blkdev *exist = blk_find(name);
    if (exist) {
        uint32_t ssz = exist->sector_size ? exist->sector_size : 512;
        memset(exist, 0, sizeof(*exist));
        strncpy(exist->name, name, AURA_BLK_NAME_MAX - 1);
        exist->sector_size = ssz;
        exist->present = true;
        return exist;
    }
    if (g_blkdev_count >= AURA_BLK_MAX) {
        printk("[blk] 注册表已满(%d)，拒绝注册 %s\n", AURA_BLK_MAX, name);
        return NULL;
    }
    struct aura_blkdev *bd = &g_blkdevs[g_blkdev_count];
    memset(bd, 0, sizeof(*bd));
    strncpy(bd->name, name, AURA_BLK_NAME_MAX - 1);
    bd->sector_size = 512;
    bd->present = true;
    g_blkdev_count++;
    return bd;
}

/* 注销一个块设备（设备拔出 / 后端初始化失败回滚）。
   【为什么需要】只有注册没有注销时，任何"探测成功一半"的路径都会留下
   永久占位的僵尸设备，块层仍可能把它选中并下发 I/O。
   实现：用末尾元素填洞（顺序无关），并同步修正 active 指针。
   注意：调用后其它模块持有的该 bd 指针（以及被搬移的那个）可能失效。 */
int blk_unregister(struct aura_blkdev *bd) {
    if (!bd) return -1;
    int idx = -1;
    for (int i = 0; i < g_blkdev_count; i++) {
        if (&g_blkdevs[i] == bd) { idx = i; break; }
    }
    if (idx < 0) return -1;

    if (g_active_blkdev == bd) g_active_blkdev = NULL;

    int last = g_blkdev_count - 1;
    if (idx != last) {
        g_blkdevs[idx] = g_blkdevs[last];
        if (g_active_blkdev == &g_blkdevs[last])
            g_active_blkdev = &g_blkdevs[idx];
    }
    memset(&g_blkdevs[last], 0, sizeof(g_blkdevs[last]));
    g_blkdev_count = last;
    return 0;
}

int blk_count(void) { return g_blkdev_count; }

/* 按索引取设备（0..count-1） */
struct aura_blkdev *blk_get(int idx) {
    if (idx < 0 || idx >= g_blkdev_count) return NULL;
    return &g_blkdevs[idx];
}

/* 按名字取设备 */
struct aura_blkdev *blk_find(const char *name) {
    for (int i = 0; i < g_blkdev_count; i++) {
        if (strcmp(g_blkdevs[i].name, name) == 0) return &g_blkdevs[i];
    }
    return NULL;
}

/* 选定被文件系统使用的默认块设备（返回 0 成功） */
int blk_set_active(struct aura_blkdev *bd) {
    if (!bd || !bd->present) return -1;
    g_active_blkdev = bd;
    return 0;
}

struct aura_blkdev *blk_active(void) { return g_active_blkdev; }

/* 列出所有已注册块设备（供“此电脑”视图 / 调试） */
void blk_list(void) {
    for (int i = 0; i < g_blkdev_count; i++) {
        printk("[blk] %s: %llu 扇区 (%u 字节/扇区)%s%s\n",
               g_blkdevs[i].name,
               (unsigned long long)g_blkdevs[i].total_sectors,
               g_blkdevs[i].sector_size,
               g_blkdevs[i].readonly ? " [RO]" : "",
               (&g_blkdevs[i] == g_active_blkdev) ? " [ACTIVE]" : "");
    }
}

// ==================== 统一读写入口（FAT 层调用） ====================

/* ============================================================================
 * 【块层边界校验】
 * 第一性原理：块层是"逻辑扇区号 → 物理介质"的唯一翻译层，因此"请求是否落在
 *   设备容量内"这条不变式【只能在最外沿校验一次】——原实现 blk_read/blk_write
 *   完全不校验，上层（磁盘FAT.c）也不校验。后果不是"返回错误"，而是
 *   ATA/AHCI 按 LBA 直接访问介质 ⇒ 越界【读】到相邻设备/未分区区，
 *   越界【写】可覆写分区表/FAT/其它系统。
 *   另：设备可能已被移除（present=false），原实现也不看这个标志仍照发命令。
 * 故此处统一收口：设备存在 + 已就绪 + 容量内 + 可写性，任一不满足即拒绝。
 * 校验失败一律返回 -1 并（限速）打印，不静默。
 * ==========================================================================*/
static int blk_range_ok(struct aura_blkdev *bd, const char *op,
                        uint64_t lba, uint32_t count) {
    if (!bd) return 0;
    if (!bd->present) {
        printk("[blk] %s: 设备 %s 不存在 -> 拒绝\n", op, bd->name);
        return 0;
    }
    if (count == 0) return 1;
    /* 用减法形式避免 lba+count 溢出：count-1 是最后一个扇区号 */
    if (bd->total_sectors == 0 ||
        lba > bd->total_sectors - 1 ||
        (uint64_t)(count - 1) > (bd->total_sectors - 1 - lba)) {
        printk("[blk] %s: 越界 lba=%llu count=%u 容量=%llu 扇区 -> 拒绝\n",
               op, (unsigned long long)lba, count,
               (unsigned long long)bd->total_sectors);
        return 0;
    }
    return 1;
}

/* 【单次 I/O 上限】AHCI 后端的 ahci_read_sectors() 明确拒绝
   count > 255（扇数写进 8 位字段、且只用单项 PRD），NVMe 后端上限更小；
   但 FAT/上层会下发更大的请求。旧块层把 count 原样透传 ⇒ 大请求被后端
   静默拒绝或只处理前若干扇区却不报错，属数据一致性缺陷。
   按"后端能力是硬约束、必须在进入后端之前拆分"的原则，统一在抽象层拆。 */
#define BLK_MAX_IO_SECTORS 255

static int blk_read_chunked(struct aura_blkdev *bd, uint64_t lba,
                            uint32_t count, uint8_t *buf) {
    size_t ss = bd->sector_size ? bd->sector_size : 512;
    while (count > 0) {
        uint32_t n = count > BLK_MAX_IO_SECTORS ? BLK_MAX_IO_SECTORS : count;
        if (bd->read_sectors(bd, lba, n, buf) != 0) return -1;
        lba += n; buf += (size_t)n * ss; count -= n;
    }
    return 0;
}

static int blk_write_chunked(struct aura_blkdev *bd, uint64_t lba,
                             uint32_t count, const uint8_t *buf) {
    size_t ss = bd->sector_size ? bd->sector_size : 512;
    while (count > 0) {
        uint32_t n = count > BLK_MAX_IO_SECTORS ? BLK_MAX_IO_SECTORS : count;
        if (bd->write_sectors(bd, lba, n, buf) != 0) return -1;
        lba += n; buf += (size_t)n * ss; count -= n;
    }
    return 0;
}

/* 经抽象层读扇区：自动路由到当前活动设备。返回 0 成功。 */
int blk_read(uint64_t lba, uint32_t count, void *buf) {
    struct aura_blkdev *bd = g_active_blkdev;
    if (!bd || !bd->read_sectors || !buf) return -1;
    if (!blk_range_ok(bd, "read", lba, count)) return -1;
    return blk_read_chunked(bd, lba, count, (uint8_t *)buf);
}

int blk_write(uint64_t lba, uint32_t count, const void *buf) {
    struct aura_blkdev *bd = g_active_blkdev;
    if (!bd || !bd->write_sectors || !buf) return -1;
    if (bd->readonly) return -1;
    if (!blk_range_ok(bd, "write", lba, count)) return -1;
    return blk_write_chunked(bd, lba, count, (const uint8_t *)buf);
}

// ==================== 后端实现 ====================

// --- 通用端口 I/O 原语 ---
static inline uint8_t bd_inb(uint16_t port) {
    uint8_t v;
    __asm__ __volatile__("inb %%dx, %%al" : "=a"(v) : "d"(port));
    return v;
}
static inline void bd_outb(uint16_t port, uint8_t v) {
    __asm__ __volatile__("outb %%al, %%dx" : : "a"(v), "d"(port));
}
static inline uint16_t bd_inw(uint16_t port) {
    uint16_t v;
    __asm__ __volatile__("inw %%dx, %%ax" : "=a"(v) : "d"(port));
    return v;
}
static inline void bd_outw(uint16_t port, uint16_t v) {
    __asm__ __volatile__("outw %%ax, %%dx" : : "a"(v), "d"(port));
}

// ----------------------------------------------------------------------------
// 后端 1: ATA PIO（IDE 主通道，端口 0x1F0/0x1F7）—— 默认虚拟硬盘后端
// ----------------------------------------------------------------------------
#define ATA_PIO_DATA  0x1F0
#define ATA_PIO_SEC   0x1F2
#define ATA_PIO_LBA0  0x1F3
#define ATA_PIO_LBA1  0x1F4
#define ATA_PIO_LBA2  0x1F5
#define ATA_PIO_DRV   0x1F6
#define ATA_PIO_STAT  0x1F7
#define ATA_PIO_CMD   0x1F7

static int ata_pio_wait(uint8_t mask, uint8_t want) {
    /* 空总线快速退出。无 ATA 设备(纯 CD-ROM/ISO 引导)时端口读恒为 0xFF
       (BSY 位持续为 1), 原 1M 次等待在虚拟机上每次 inb 都是一次 VM 退出, 会
       空转数分钟形似死锁。0xFF 是"总线悬空/无设备"特征, 连续读到几次即判失败快速返回。

       【超时按时间】原来用"迭代次数"当超时（100 万次）。迭代
       次数与真实时间是脱钩的：真机快 CPU 上可能只有几十毫秒（把仍在转的盘判死、
       反复复位端口），虚拟机上每次 inb 都是 VM 退出，又可能空转数分钟。
       改为 3 秒时间窗（按 平台_取微秒），语义确定、跨平台一致。 */
    extern uint64_t 平台_取微秒(void);
    const uint64_t deadline = 平台_取微秒() + 3000000ULL;   /* 3s */
    int idle = 0;
    while (平台_取微秒() < deadline) {
        uint8_t s = bd_inb(ATA_PIO_STAT);
        if (s == 0xFF) {            /* 空总线: 无设备响应 */
            if (++idle >= 4) return -1;
            continue;
        }
        idle = 0;
        if (s & 0x80) continue;          // BSY
        if (s & 0x01) return -1;         // ERR
        if ((s & mask) == want) return 0;
    }
    printk("[ata] 等待超时 3s (mask=%02x want=%02x) —— 设备无响应\n", mask, want);
    return -1;
}

/* 28-bit LBA PIO 读写: 兼容 VirtualBox/真机, 满足 100MB 级虚拟盘需求。
 *
 * 【越界拒绝】本后端用 28 位 LBA（`0xE0 | ((lba>>24)&0x0F)`），
 * 上限 2^28 = 268,435,456 扇区（128GiB）。而容量探测 ata_identify_capacity()
 *   会优先采用 LBA48 容量（最大 2^48）—— 于是 >128GiB 的盘上会出现
 *   "声明容量 1TB、实际读写只到 128GiB"：高位被静默丢弃，读写落到【错误扇区】，
 *   数据静默损坏且无任何告警。
 * 第一性原理：后端能力（28 位寻址）是硬约束，必须在【进入后端之前】与请求
 *   比对并拒绝，而不是把不可表达的高位悄悄截掉。故此处显式拒绝超范围请求。
 * （若将来要实现 LBA48，应在此处改为发 0x24/0x34 命令并写满 4 个 LBA 端口。） */
#define ATA_LBA28_LIMIT 0x10000000ULL   /* 2^28 扇区 */
static int ata_lba28_ok(uint64_t lba, uint32_t count, const char *op) {
    if (lba >= ATA_LBA28_LIMIT || (uint64_t)count > ATA_LBA28_LIMIT - lba) {
        printk("[ata_%s] 超出 LBA28 寻址上限(128GiB): lba=%llu count=%u -> 拒绝\n",
               op, (unsigned long long)lba, count);
        return 0;
    }
    return 1;
}

static int ata_pio_read(struct aura_blkdev *bd, uint64_t lba,
                        uint32_t count, void *buf) {
    /* ATA PIO 只有一个通道/一个主设备，容量校验已在 blk_range_ok 完成；
       这里保留 bd 参数只是为了与后端函数指针签名一致。 */
    (void)bd;
    uint8_t *p = (uint8_t *)buf;
    if (!ata_lba28_ok(lba, count, "read")) return -1;
    while (count > 0) {
        uint32_t batch = (count > 255) ? 255 : count;
        bd_outb(ATA_PIO_DRV, 0xE0 | ((lba >> 24) & 0x0F));
        /* 等 BSY 清 + DRDY 置 */
        if (ata_pio_wait(0xC0, 0x40) != 0) {
            uint8_t st = bd_inb(ATA_PIO_STAT);
            uint8_t er = bd_inb(0x1F1);
            printk("[ata_read] ready fail lba=%llu stat=0x%02X err=0x%02X\n",
                   (unsigned long long)lba, st, er);
            return -1;
        }
        bd_outb(ATA_PIO_SEC, (uint8_t)batch);
        bd_outb(ATA_PIO_LBA0, (uint8_t)lba);
        bd_outb(ATA_PIO_LBA1, (uint8_t)(lba >> 8));
        bd_outb(ATA_PIO_LBA2, (uint8_t)(lba >> 16));
        bd_outb(ATA_PIO_CMD, 0x20);                     // READ SECTORS
        for (uint32_t s = 0; s < batch; s++) {
            /* 等 DRQ 置 (读前) */
            uint8_t st; int tries = 0;
            do {
                st = bd_inb(ATA_PIO_STAT);
                if (st & 0x01) {
                    uint8_t er = bd_inb(0x1F1);
                    printk("[ata_read] DRQ ERR lba=%llu stat=0x%02X err=0x%02X\n",
                           (unsigned long long)(lba+s), st, er);
                    return -1;
                }
                tries++;
            } while (!(st & 0x08) && tries < 1000000);
            if (!(st & 0x08)) {
                printk("[ata_read] DRQ timeout lba=%llu stat=0x%02X\n",
                       (unsigned long long)(lba+s), st);
                return -1;
            }
            for (int i = 0; i < 256; i++)
                ((uint16_t *)p)[s * 256 + i] = bd_inw(ATA_PIO_DATA);
        }
        ata_pio_wait(0x08, 0x00);
        lba += batch;
        p += batch * 512;
        count -= batch;
    }
    return 0;
}

static int ata_pio_write(struct aura_blkdev *bd, uint64_t lba,
                         uint32_t count, const void *buf) {
    (void)bd;      /* 与 ata_pio_read 同理：签名兼容用 */
    const uint8_t *p = (const uint8_t *)buf;
    if (!ata_lba28_ok(lba, count, "write")) return -1;
    while (count > 0) {
        uint32_t batch = (count > 255) ? 255 : count;
        bd_outb(ATA_PIO_DRV, 0xE0 | ((lba >> 24) & 0x0F));
        /* 等 BSY 清 + DRDY 置 (0xC0 mask, 0x40 want) */
        if (ata_pio_wait(0xC0, 0x40) != 0) {
            uint8_t st = bd_inb(ATA_PIO_STAT);
            uint8_t er = bd_inb(0x1F1);
            printk("[ata_write] ready fail lba=%llu stat=0x%02X err=0x%02X\n",
                   (unsigned long long)lba, st, er);
            return -1;
        }
        bd_outb(ATA_PIO_SEC, (uint8_t)batch);
        bd_outb(ATA_PIO_LBA0, (uint8_t)lba);
        bd_outb(ATA_PIO_LBA1, (uint8_t)(lba >> 8));
        bd_outb(ATA_PIO_LBA2, (uint8_t)(lba >> 16));
        bd_outb(ATA_PIO_CMD, 0x30);                     // WRITE SECTORS
        for (uint32_t s = 0; s < batch; s++) {
            /* 等 DRQ 置 (写前) */
            uint8_t st; int tries = 0;
            do {
                st = bd_inb(ATA_PIO_STAT);
                if (st & 0x01) {
                    uint8_t er = bd_inb(0x1F1);
                    printk("[ata_write] DRQ ERR lba=%llu stat=0x%02X err=0x%02X\n",
                           (unsigned long long)(lba+s), st, er);
                    return -1;
                }
                tries++;
            } while (!(st & 0x08) && tries < 1000000);
            if (!(st & 0x08)) {
                printk("[ata_write] DRQ timeout lba=%llu stat=0x%02X\n",
                       (unsigned long long)(lba+s), st);
                return -1;
            }
            for (int i = 0; i < 256; i++)
                bd_outw(ATA_PIO_DATA, ((const uint16_t *)p)[s * 256 + i]);
        }
        /* 等 BSY 清 (写完成) */
        if (ata_pio_wait(0x80, 0x00) != 0) {
            uint8_t st = bd_inb(ATA_PIO_STAT);
            uint8_t er = bd_inb(0x1F1);
            printk("[ata_write] BSY fail lba=%llu stat=0x%02X err=0x%02X\n",
                   (unsigned long long)lba, st, er);
            return -1;
        }
        lba += batch;
        p += batch * 512;
        count -= batch;
    }
    bd_outb(ATA_PIO_DRV, 0xE0);
    bd_outb(ATA_PIO_CMD, 0xE7);
    ata_pio_wait(0x80, 0x00);
    return 0;
}

/* 执行 IDENTIFY DEVICE, 从返回数据读取真实容量(扇区数)。
   返回 0 成功; 失败返回 -1(调用方保留默认值)。 */
static int ata_identify_capacity(uint64_t *out_sectors) {
    uint16_t buf[256];
    memset(buf, 0, sizeof(buf));
    bd_outb(ATA_PIO_DRV, 0xE0);
    if (ata_pio_wait(0xC0, 0x40) != 0) return -1;   // 等 BSY清 + DRDY置
    bd_outb(ATA_PIO_SEC, 0);
    bd_outb(ATA_PIO_LBA0, 0);
    bd_outb(ATA_PIO_LBA1, 0);
    bd_outb(ATA_PIO_LBA2, 0);
    bd_outb(ATA_PIO_CMD, 0xEC);                     // IDENTIFY DEVICE
    if (ata_pio_wait(0x08, 0x08) != 0) return -1;   // 等 DRQ
    for (int i = 0; i < 256; i++) buf[i] = bd_inw(ATA_PIO_DATA);
    /* word 100-103: LBA48 总扇区(64位) */
    uint64_t lba48 = (uint64_t)buf[100] | ((uint64_t)buf[101] << 16)
                   | ((uint64_t)buf[102] << 32) | ((uint64_t)buf[103] << 48);
    /* word 60-61: LBA28 总扇区(32位) */
    uint64_t lba28 = (uint64_t)buf[60] | ((uint64_t)buf[61] << 16);
    if (lba48 > 0 && lba48 < (1ULL << 40)) *out_sectors = lba48;
    else if (lba28 > 0) *out_sectors = lba28;
    else return -1;
    return 0;
}

/* ATA PIO 后端初始化：注册为 "ata0", 通过 IDENTIFY 读取真实容量。 */
int blk_ata_init(void) {
    struct aura_blkdev *bd = blk_register("ata0");
    if (!bd) return -1;
    /* 【修复】IDENTIFY 失败 = 总线上没有可用 ATA 盘（空总线读到 0xFF 即返回 -1）。
       原实现保留 64MB 兜底容量并把 present 置真、照样设为 active，属假成功：
       disk_init 会认为 ATA 可用而不再回退 AHCI/NVMe，随后 blk_range_ok 放行
       全部“落在 64MB 内”的请求，实际 I/O 必败，表现为“磁盘存在但读不出”。
       与本文件 blk_ahci_init 的策略一致：如实回滚注册并返回 -1，让调用方回退。 */
    uint64_t cap = 0;
    if (ata_identify_capacity(&cap) != 0 || cap == 0) {
        blk_unregister(bd);
        return -1;
    }
    bd->total_sectors = cap;
    bd->read_sectors  = ata_pio_read;
    bd->write_sectors = ata_pio_write;
    return blk_set_active(bd);
}

// ----------------------------------------------------------------------------
// 后端 2: AHCI（真机 SATA）—— 复用 驱动文件/ahci.c 的 ahci_read_sectors
// ----------------------------------------------------------------------------
static int ahci_blk_read(struct aura_blkdev *bd, uint64_t lba,
                         uint32_t count, void *buf) {
    (void)bd;   /* 签名兼容；容量/存在性校验在 blk_range_ok */
    // ahci_read_sectors 内部已支持 LBA48 多扇区；容量上限按后端已验证实现
    return ahci_read_sectors(lba, count, buf);
}

/* 【能力用"是否存在"表达，而不是"存在但永远失败"】
 * 只读设备（如 ahci.c，它本身只实现读，这是事实而非缺陷）不应注册
 * write_sectors，也不要靠 `readonly` 标志表达不可写。理由：
 *   若挂一个恒返 -1 的写函数、同时把 readonly 设为 false，两者自相矛盾 ——
 *   上层据 readonly==false 认为"可写"，于是 blk_write 里的只读回退逻辑
 *   永不生效，每次写都撞进必败路径，且失败被当成普通 I/O 错误，
 *   而不是明确的"设备没有写能力"。
 * 因此这里不注册 write_sectors：blk_write 在第一道判断 `!bd->write_sectors`
 * 就返回 -1，语义变成明确的"设备不支持写"；readonly 保持 false
 * （设备并非写保护介质，只是没有写实现）。 */

/* AHCI 后端初始化：先 ahci_init() 探测控制器，成功则注册 "ahci0" 并设为 active。 */
int blk_ahci_init(void) {
    if (ahci_init() != 0) return -1;
    // 容量由 ahci.c 的 g_ahci_disk 提供；此处从 ahci 暴露的接口读取
    extern uint64_t ahci_disk_sectors(void);
    /* 【修复】控制器就绪 ≠ 有磁盘。ahci_init() 在"无盘"时也返回 0
       (打印 "控制器就绪但无可用 ATA 磁盘")，原实现照样注册 ahci0 并把
       total_sectors 设成 0，还 blk_set_active 抢走默认设备 ——
       disk_init() 于是认为 AHCI 后端可用，不再回退 ATA PIO，
       而 blk_range_ok 又会拒绝容量为 0 的设备上的一切 I/O ⇒ FAT 永远挂不上。
       如实返回 -1，让调用方按优先级回退到下一后端。 */
    uint64_t sec = ahci_disk_sectors();
    if (!sec) return -1;
    struct aura_blkdev *bd = blk_register("ahci0");
    if (!bd) return -1;
    bd->total_sectors = sec;
    bd->readonly      = false;          /* 非写保护介质；写能力见下 */
    bd->read_sectors  = ahci_blk_read;
    bd->write_sectors = 0;              /* ahci.c 未实现写 -> 不申报该能力 */
    return blk_set_active(bd);
}

// ----------------------------------------------------------------------------
// 后端 3: NVMe（真机 PCIe SSD）—— 复用 驱动文件/nvme.c 的 nvme_read_sectors
// ----------------------------------------------------------------------------
/* 【自洽改造】不再按名调用 NVMe 驱动：驱动自己注册到模块总线
   （模块号 0x0502，方法「块操作」），本层通过总线下发。总线未注册即视为
   设备不存在 —— 注册发生在内核引导段，早于本层的探测，顺序有保证。 */
#include "模块总线.h"

static int nvme_操作(uint32_t 操作, uint64_t lba, uint32_t 数, void *缓冲, uint64_t *值)
{
    extern long 模块总线_调用(uint16_t, uint16_t, void *, uint32_t, void *, uint32_t);
    块操作请求 问 = { 操作, lba, 数, 缓冲 };
    块操作应答 答 = { -1, 0 };
    if (模块总线_调用(0x0502u, 块操作方法_统一入口, &问, sizeof(问), &答, sizeof(答)) < 0)
        return -1;
    if (值) *值 = 答.值;
    return 答.结果;
}

static int nvme_blk_read(struct aura_blkdev *bd, uint64_t lba,
                         uint32_t count, void *buf) {
    (void)bd;   /* 签名兼容；容量/存在性校验在 blk_range_ok */
    return nvme_操作(块操作_读, lba, count, buf, (uint64_t *)0);
}

static int nvme_blk_write(struct aura_blkdev *bd, uint64_t lba,
                          uint32_t count, const void *buf) {
    (void)bd;
    return nvme_操作(块操作_写, lba, count, (void *)buf, (uint64_t *)0);
}

/* NVMe 后端初始化：探测控制器 → 注册 "nvme0" → 设为 active。
 * 只在逻辑块 512B 时注册：块层统一按 512B 扇区寻址，4K 原生盘需要"块内偏移"换算，
 * 归到"统一 4K 块层"一起做。这里如实返回 -1，而不是注册一个读到错数据的设备。 */
int blk_nvme_init(void) {
    if (nvme_操作(块操作_初始化, 0, 0, (void *)0, (uint64_t *)0) != 0) return -1;
    uint64_t sec = 0;
    (void)nvme_操作(块操作_容量, 0, 0, (void *)0, &sec);
    if (!sec) return -1;                    /* 控制器在但没有可用 namespace */
    uint64_t 块大小 = 0;
    (void)nvme_操作(块操作_块大小, 0, 0, (void *)0, &块大小);
    if (块大小 != 512) {
        printk("磁盘: NVMe 逻辑块 %uB, 块层按 512B 寻址 -> 暂不注册\n",
               (unsigned)块大小);
        return -1;
    }
    struct aura_blkdev *bd = blk_register("nvme0");
    if (!bd) return -1;
    /* 只读 namespace（NSATTRIB bit0）上不申报写能力：
       否则 FAT 会尝试写入并把失败当成功，最终挂掉的是文件系统一致性。 */
    uint64_t 只读值 = 0;
    (void)nvme_操作(块操作_只读, 0, 0, (void *)0, &只读值);
    int ro = 只读值 ? 1 : 0;
    bd->total_sectors = sec;
    bd->sector_size   = 512;
    bd->readonly      = ro ? true : false;
    bd->read_sectors  = nvme_blk_read;
    bd->write_sectors = ro ? 0 : nvme_blk_write;
    printk("磁盘: NVMe 就绪 %llu 扇区(512B)%s\n",
           (unsigned long long)sec, ro ? " [只读]" : "");
    return blk_set_active(bd);
}

// ----------------------------------------------------------------------------
// 后端 4: virtio-blk（QEMU/KVM、VirtualBox VirtIO 控制器）—— 驱动文件/virtio_blk.c
// ----------------------------------------------------------------------------
/* 【自洽改造】同 NVMe：virtio-blk 自己注册到总线（0x0503）。 */
static int vblk_操作(uint32_t 操作, uint64_t lba, uint32_t 数, void *缓冲, uint64_t *值)
{
    extern long 模块总线_调用(uint16_t, uint16_t, void *, uint32_t, void *, uint32_t);
    块操作请求 问 = { 操作, lba, 数, 缓冲 };
    块操作应答 答 = { -1, 0 };
    if (模块总线_调用(0x0503u, 块操作方法_统一入口, &问, sizeof(问), &答, sizeof(答)) < 0)
        return -1;
    if (值) *值 = 答.值;
    return 答.结果;
}

static int vblk_read(struct aura_blkdev *bd, uint64_t lba,
                     uint32_t count, void *buf) {
    (void)bd;
    return vblk_操作(块操作_读, lba, count, buf, (uint64_t *)0);
}

static int vblk_write(struct aura_blkdev *bd, uint64_t lba,
                      uint32_t count, const void *buf) {
    (void)bd;
    return vblk_操作(块操作_写, lba, count, (void *)buf, (uint64_t *)0);
}

/* virtio-blk 后端初始化。虚拟机里这是首选盘控制器（半虚拟化，性能远高于模拟 IDE）。 */
int blk_virtio_init(void) {
    if (vblk_操作(块操作_初始化, 0, 0, (void *)0, (uint64_t *)0) != 0) return -1;
    uint64_t sec = 0;
    (void)vblk_操作(块操作_容量, 0, 0, (void *)0, &sec);
    if (!sec) return -1;
    struct aura_blkdev *bd = blk_register("vblk0");
    if (!bd) return -1;
    bd->total_sectors = sec;
    bd->sector_size   = 512;
    bd->readonly      = false;
    bd->read_sectors  = vblk_read;
    bd->write_sectors = vblk_write;
    printk("磁盘: virtio-blk 就绪 %llu 扇区(512B)\n", (unsigned long long)sec);
    return blk_set_active(bd);
}

/* ==================== 后端探测（从文件系统搬过来） ====================
   【自洽改造】"该试哪些后端、按什么优先级"属于块层自己的知识，
   不该由文件系统点名驱动。文件系统只需要问一句"给我一个可用的块设备"。 */
int blk_探测默认后端(void)
{
    if (blk_ums_init()    == 0) { printk("磁盘: 块设备后端 = USB-MSC\n");   return 0; }
    if (blk_virtio_init() == 0) { printk("磁盘: 块设备后端 = virtio-blk\n"); return 0; }
    if (blk_nvme_init()   == 0) { printk("磁盘: 块设备后端 = NVMe\n");      return 0; }
    if (blk_ahci_init()   == 0) { printk("磁盘: 块设备后端 = AHCI\n");      return 0; }
    if (blk_ata_init()    == 0) { printk("磁盘: 块设备后端 = ATA PIO\n");   return 0; }
    printk("磁盘: 未检测到任何块设备后端（继续纯内存运行）\n");
    return -1;
}

/* ==================== 模块总线注册 ==================== */
#include "模块总线.h"

static long 块层_方法_探测激活(void *参, uint32_t 参长, void *返, uint32_t 返长)
{
    (void)参; (void)参长;
    int 结果 = blk_探测默认后端();
    if (返 && 返长 >= sizeof(int)) *(int *)返 = 结果;
    return 总线_成功;
}

static long 块层_方法_读块(void *参, uint32_t 参长, void *返, uint32_t 返长)
{
    if (!参 || 参长 < sizeof(块层_读写请求) || !返 || 返长 < sizeof(int))
        return 总线_错_参数;
    块层_读写请求 *问 = (块层_读写请求 *)参;
    *(int *)返 = blk_read(问->起始扇区, 问->扇区数, 问->缓冲);
    return 总线_成功;
}

static long 块层_方法_写块(void *参, uint32_t 参长, void *返, uint32_t 返长)
{
    if (!参 || 参长 < sizeof(块层_读写请求) || !返 || 返长 < sizeof(int))
        return 总线_错_参数;
    块层_读写请求 *问 = (块层_读写请求 *)参;
    *(int *)返 = blk_write(问->起始扇区, 问->扇区数, 问->缓冲);
    return 总线_成功;
}

static const 模块方法表项 块层_方法表[] = {
    { 0x0001u, 0, "探测激活", 块层_方法_探测激活 },
    { 块层方法_读块, 0, "读块", 块层_方法_读块 },
    { 块层方法_写块, 0, "写块", 块层_方法_写块 },
};

static const 模块服务描述 块层_服务描述 = {
    0x0302u, "块设备层", 块层_方法表,
    (uint32_t)(sizeof(块层_方法表)/sizeof(块层_方法表[0]))
};

int 块设备模块注册总线(void) { return 模块总线_注册(&块层_服务描述); }

