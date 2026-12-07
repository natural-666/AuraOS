// ============================================================================
/* 注释规则：二字词语，四字成语，五字短语，极简明了，只述所为，不作解释。 */
// AuraOS 磁盘FAT ：MBR/GPT 分区 + FAT16/32 落盘
// 功能: ATA PIO (IDE 主通道) + FAT16 读写——虚拟硬盘持久化
//       系统/软件真实落盘, 重启不丢
// 磁盘布局: MBR(分区表) → FAT16 分区: /boot /sysfiles /sw/src /sw/apps
// 约定: FAT 内部路径用英文 8.3 名（FAT 短名不支持中文），软件中文元数据存 manifest
// 测试: user_disk_test.c 以真实 img 为扇区设备（USER_DISK_STUB）验证 FAT 读写
// 适配Aura调度引擎
// ============================================================================

#include <stdint.h>
#include <stdbool.h>
#include <string.h>
#include "Aura内核唯一总契约头.h"

// ==================== 扇区设备抽象 ====================
// 裸机: ATA PIO；用户态测试: #define USER_DISK_STUB 后提供同名函数（文件模拟）

#ifndef USER_DISK_STUB

/* 物理扇区读写已统一收口到 块设备层.c（ATA PIO / AHCI / USB-MSC 等
   后端各自实现）。本文件只通过 blk_read / blk_write 访问磁盘，不再直接
   操作 ATA 端口。 */

/* 运行期分区边界守卫（实现见 g_fat 定义之后；此处前向声明）。
   挂载完成前不受限 —— 那时读的正是 MBR/GPT/BPB 本身。 */
static int fat_lba_in_partition(uint32_t lba, uint32_t count);

/* 读 count 个扇区（LBA28, 主设备）。返回 0 成功。
    经块设备层，不再直接操作 ATA 端口。 */
int fat_disk_read(uint32_t lba, uint32_t count, void *buf) {
    if (!fat_lba_in_partition(lba, count)) return -1;
    /* 经块设备层，不再直接操作 ATA 端口 */
    {
        extern long 模块总线_调用(uint16_t, uint16_t, void *, uint32_t, void *, uint32_t);
        struct { uint64_t 起始扇区; uint32_t 扇区数; void *缓冲; } 问 =
            { (uint64_t)lba, count, buf };
        int 结果 = -1;
        if (模块总线_调用(0x0302u, 0x0002u, &问, sizeof(问), &结果, sizeof(结果)) >= 0)
            return 结果;
    }
    return blk_read((uint64_t)lba, count, buf);
}

/* 写 count 个扇区（含 flush）。返回 0 成功。 经块设备层 */
int fat_disk_write(uint32_t lba, uint32_t count, const void *buf) {
    if (!fat_lba_in_partition(lba, count)) return -1;
    {
        extern long 模块总线_调用(uint16_t, uint16_t, void *, uint32_t, void *, uint32_t);
        struct { uint64_t 起始扇区; uint32_t 扇区数; void *缓冲; } 问 =
            { (uint64_t)lba, count, (void *)buf };
        int 结果 = -1;
        if (模块总线_调用(0x0302u, 0x0003u, &问, sizeof(问), &结果, sizeof(结果)) >= 0)
            return 结果;
    }
    return blk_write((uint64_t)lba, count, buf);
}

#endif /* USER_DISK_STUB */

// ==================== FAT16 ====================

#define FAT_MAX_PATH 256

struct fat16_info {
    bool mounted;
    bool is_fat32;                /* FAT32（4 字节 FAT 项 + root 簇链） */
    uint32_t part_start;
    uint32_t part_sectors;        /* 分区扇区数（0=分区表未给，无法校验上界） */
    uint32_t sectors_per_cluster;
    uint32_t reserved_sectors;
    uint32_t num_fats;
    uint32_t root_entries;        /* FAT16 >0；FAT32 =0 */
    uint32_t sectors_per_fat;
    uint32_t root_sectors;        /* FAT16 */
    uint32_t root_cluster;        /* FAT32 */
    uint32_t fat_start;
    uint32_t root_start;          /* FAT16 */
    uint32_t data_start;
    uint32_t total_clusters;
    uint32_t fat_bytes;           /* FAT 表缓存字节数(spf×512, 挂载期已验无溢出) */
    uint8_t *fat;                 /* FAT 表缓存 */
};

static struct fat16_info g_fat;

/* 【致命-3 运行期防线】任何扇区读写都必须落在已挂载分区之内。
   挂载完成前（mounted=0）放行 —— 那时读的正是 MBR/GPT/BPB 本身；
   分区长度未知（part_sectors=0）也放行，由挂载阶段的告警负责提示。
   这里拦住的是"簇号算错 / FAT 元数据被写坏"造成的越界 I/O：
   宁可让这一次读写失败，也不能把结构写到邻居分区上。 */
static int fat_lba_in_partition(uint32_t lba, uint32_t count) {
    if (!g_fat.mounted || g_fat.part_sectors == 0) return 1;
    uint64_t end = (uint64_t)lba + (uint64_t)count;
    uint64_t pstart = g_fat.part_start;
    uint64_t pend = pstart + (uint64_t)g_fat.part_sectors;
    if ((uint64_t)lba < pstart || end > pend) {
        static bool warned = false;      /* 只报一次，避免损坏时刷屏 */
        if (!warned) {
            warned = true;
            printk("磁盘: 拒绝越界 I/O lba=%u count=%u（分区=[%lu,%lu)）\n",
                   lba, count, (unsigned long)pstart, (unsigned long)pend);
        }
        return 0;
    }
    return 1;
}

/* ============================================================================
 * 文件系统互斥（致命-2）
 * ----------------------------------------------------------------------------
 * 本内核单核但【可抢占】，而写盘是多步非原子序列：
 *     读 FAT → 改 FAT → 刷盘 → 找目录槽 → 改目录项 → 刷盘
 * 若中途发生任务切换，另一个任务看到的是"FAT 已指向新簇、目录项仍指向旧簇"
 * 的中间态 —— 它会把新簇当空闲再分配出去，两条簇链交叉，两个文件互相覆盖，
 * 而且没有任何报错，直到某天读出来的数据是别人的。
 *
 * 串行化方式：关中断置忙标志（单核下不存在第二个持锁者，因此不自旋 ——
 * 自旋必然死锁）。重入（同一任务在持锁期间再次进入）直接如实失败，
 * 而不是静默破坏数据。I/O 期间恢复中断：PIO 一次几百微秒，长关中断会丢键盘。
 * ==========================================================================*/
static volatile int g_fat_busy;

static uint64_t fat_irq_save(void) {
    uint64_t f;
    __asm__ __volatile__("pushfq; popq %0; cli" : "=r"(f) :: "memory");
    return f;
}
static void fat_irq_restore(uint64_t f) {
    if (f & 0x200ULL) __asm__ __volatile__("sti" ::: "memory");
}
static int fat_lock(void) {
    uint64_t f = fat_irq_save();
    if (g_fat_busy) {
        fat_irq_restore(f);
        printk("磁盘: 文件系统忙，拒绝重入（可能是中断/递归路径在写盘）\n");
        return -1;
    }
    g_fat_busy = 1;
    fat_irq_restore(f);
    return 0;
}
static void fat_unlock(void) {
    g_fat_busy = 0;
}

static inline uint32_t cluster_to_sector(uint32_t c) {
    return g_fat.data_start + (c - 2) * g_fat.sectors_per_cluster;
}

static inline uint32_t fat_get_entry(uint32_t c) {
    if (g_fat.is_fat32) {
        return (uint32_t)(g_fat.fat[c * 4] | (g_fat.fat[c * 4 + 1] << 8) |
                          (g_fat.fat[c * 4 + 2] << 16) | ((uint32_t)g_fat.fat[c * 4 + 3] << 24)) & 0x0FFFFFFF;
    }
    return (uint32_t)(g_fat.fat[c * 2] | (g_fat.fat[c * 2 + 1] << 8));
}

static inline int fat_is_eoc(uint32_t v) {
    return g_fat.is_fat32 ? (v >= 0x0FFFFFF8) : (v >= 0xFFF8);
}

/* 目录遍历起始簇：根目录（0）→ FAT32 用 root_cluster */
static inline uint32_t dir_first_cluster(uint32_t first) {
    return (first == 0) ? g_fat.root_cluster : first;
}

static inline void fat_set_entry(uint32_t c, uint32_t v) {
    if (g_fat.is_fat32) {
        v &= 0x0FFFFFFF;
        g_fat.fat[c * 4] = (uint8_t)(v & 0xFF);
        g_fat.fat[c * 4 + 1] = (uint8_t)((v >> 8) & 0xFF);
        g_fat.fat[c * 4 + 2] = (uint8_t)((v >> 16) & 0xFF);
        g_fat.fat[c * 4 + 3] = (uint8_t)((v >> 24) & 0xFF);
    } else {
        g_fat.fat[c * 2] = (uint8_t)(v & 0xFF);
        g_fat.fat[c * 2 + 1] = (uint8_t)(v >> 8);
    }
}

/* 挂载: 读 MBR → 分区 → BPB → FAT 缓存（FAT16/FAT32 自动识别）。返回 0 成功。 */
int fat16_mount(void) {
    uint8_t mbr[512];
    if (fat_disk_read(0, 1, mbr) != 0) {
        printk("磁盘: ATA 读 MBR 失败\n");
        return -1;
    }
    if (mbr[510] != 0x55 || mbr[511] != 0xAA) {
        printk("磁盘: MBR 无 55AA (got %02x %02x)\n", mbr[510], mbr[511]);
        return -1;
    }

    int idx = -1;
    int is_gpt = 0;
    for (int i = 0; i < 4; i++) {
        uint8_t t = mbr[446 + i * 16 + 4];
        if (t == 0x06 || t == 0x0E || t == 0x0B || t == 0x0C) { idx = i; break; }
        /* GPT 保护性 MBR: 第 0 分区类型 0xEE → 尝试解析 GPT */
        if (t == 0xEE && idx < 0) { idx = i; is_gpt = 1; }
    }
    if (idx < 0) {
        printk("磁盘: 分区表异常 p0=%02x p1=%02x p2=%02x p3=%02x lba0=%02x%02x%02x%02x\n",
               mbr[446 + 4], mbr[446 + 20], mbr[446 + 36], mbr[446 + 52],
               mbr[446 + 8], mbr[446 + 9], mbr[446 + 10], mbr[446 + 11]);
        return -1;
    }
    uint8_t *pe = mbr + 446 + idx * 16;
    uint32_t start = (uint32_t)pe[8] | ((uint32_t)pe[9] << 8) |
                     ((uint32_t)pe[10] << 16) | ((uint32_t)pe[11] << 24);
    /* 【致命-3】分区长度必须一起读出来（偏移 12..15）。
       原实现只取起始 LBA，于是 BPB 里声明的 total_sectors 完全不受约束：
       只要它比分区实际长度大，簇号就会越过分区末尾写进【邻居分区】——
       双系统机器上直接毁掉 Windows 分区，而且内核这边毫无察觉。 */
    uint32_t part_sectors = (uint32_t)pe[12] | ((uint32_t)pe[13] << 8) |
                            ((uint32_t)pe[14] << 16) | ((uint32_t)pe[15] << 24);

    /* -GPT: 若保护性 MBR(0xEE), 解析 GPT 定位 ESP 分区 */
    if (is_gpt) {
        uint8_t gpt[512];
        if (fat_disk_read(1, 1, gpt) != 0) {
            printk("磁盘: 读 GPT 头失败\n");
            return -1;
        }
        if (memcmp(gpt, "EFI PART", 8) != 0) {
            printk("磁盘: GPT 签名缺失\n");
            return -1;
        }
        uint32_t ent_lba = (uint32_t)gpt[72] | ((uint32_t)gpt[73] << 8) |
                           ((uint32_t)gpt[74] << 16) | ((uint32_t)gpt[75] << 24);
        uint32_t ent_count = (uint32_t)gpt[80] | ((uint32_t)gpt[81] << 8) |
                             ((uint32_t)gpt[82] << 16) | ((uint32_t)gpt[83] << 24);
        uint32_t ent_size = (uint32_t)gpt[84] | ((uint32_t)gpt[85] << 8) |
                            ((uint32_t)gpt[86] << 16) | ((uint32_t)gpt[87] << 24);
        /* 【GPT 项解析加固】原实现有三个问题：
           ① 注释"ent_size<=128 必在一扇区内"是错的：要落在一扇区内需要
              ent_off + ent_size <= 512，而 ent_off = off % 512 可达 511 ——
              两者无关。于是 `memcpy(ent, esec+ent_off, len)` 可越界读最多 127B
              栈内存（ent_off=511 且 len=128 时读 esec[511..638]）。
           ② ent_size 取自磁盘未校验：<128 时只填部分 ent，随后无条件读
              ent[32..39]/ent[48..55]，读到的是【未初始化的栈残留】；
              为 0 时除零/无进展。
           ③ 依赖"项不跨扇区"来少读一次磁盘，属把实现便利当规范。
           现按 UEFI 规范：ent_size 必须 >= 128（规范最小值），并显式处理
           "项跨扇区"——按两段读取拼进局部缓冲，彻底消除越界与未初始化读。 */
        uint8_t ent[128];
        if (ent_count == 0 || ent_size < 128 || ent_size > 4096) {
            printk("磁盘: GPT 项参数非法(ent_count=%u ent_size=%u) 拒绝\n",
                   ent_count, ent_size);
            return -1;
        }
        uint32_t ent_max = ent_count;
        if (ent_max > 128) ent_max = 128;      /* 只找 ESP, 扫前 128 项足够 */
        uint32_t esp_start = 0;
        const uint8_t esp_guid[16] = {0x28,0x73,0x2A,0xC1,0x1F,0xF8,0xD2,0x11,
                                      0xBA,0x4B,0x00,0xA0,0xC9,0x3E,0xCB,0x9B};
        for (uint32_t e = 0; e < ent_max; e++) {
            uint64_t off = (uint64_t)ent_lba * 512 + (uint64_t)e * ent_size;
            uint64_t ent_sec = off / 512;
            uint32_t ent_off = (uint32_t)(off % 512);
            uint8_t esec[512];
            if (fat_disk_read((uint32_t)ent_sec, 1, esec) != 0) break;
            /* 需要多少字节（只用到属性字段为止，即前 56 字节） */
            uint32_t need = (ent_size < 56u) ? ent_size : 56u;
            uint32_t first = 512u - ent_off;
            if (first > need) first = need;
            memcpy(ent, esec + ent_off, first);
            if (need > first) {
                /* 项跨越扇区边界：再读下一扇区补齐（消除"跨扇区"这一未表达前提） */
                uint8_t esec2[512];
                if (fat_disk_read((uint32_t)(ent_sec + 1), 1, esec2) != 0) break;
                memcpy(ent + first, esec2, need - first);
            }
            /* 跳过全零项 */
            int empty = 1;
            for (uint32_t k = 0; k < 16; k++) if (ent[k] != 0) { empty = 0; break; }
            if (empty) continue;
            uint64_t pstart = 0;
            for (int k = 7; k >= 0; k--) pstart = (pstart << 8) | ent[32 + k];
            uint64_t pattr = 0;
            for (int k = 7; k >= 0; k--) pattr = (pattr << 8) | ent[48 + k];
            /* ESP 判定: 引导标志(属性 bit60) 或 类型 GUID 匹配 */
            int is_esp = (pattr & 0x1000000000000000ULL) != 0;
            if (!is_esp) {
                int guid_match = 1;
                for (int k = 0; k < 16; k++) if (ent[k] != esp_guid[k]) { guid_match = 0; break; }
                if (guid_match) is_esp = 1;
            }
            if (is_esp) {
                if (pstart == 0 || pstart > 0xFFFFFFFFULL) {
                    printk("磁盘: GPT ESP 起始 LBA 非法(%lu) 忽略\n",
                           (unsigned long)pstart);
                    continue;
                }
                /* GPT 分区项的 LastLBA 在偏移 40，同样必须取：
                   与 MBR 分支同理，缺它就无法约束 BPB 的 total_sectors。 */
                uint64_t plast = 0;
                for (int k = 7; k >= 0; k--) plast = (plast << 8) | ent[40 + k];
                if (plast < pstart) {
                    printk("磁盘: GPT ESP 末尾 LBA 非法(%lu < %lu) 忽略\n",
                           (unsigned long)plast, (unsigned long)pstart);
                    continue;
                }
                uint64_t span = plast - pstart + 1;
                part_sectors = (span > 0xFFFFFFFFULL) ? 0 : (uint32_t)span;
                esp_start = (uint32_t)pstart;
                break;
            }
        }
        if (esp_start == 0) {
            printk("磁盘: GPT 未找到 ESP 分区\n");
            return -1;
        }
        start = esp_start;
        printk("磁盘: GPT 定位 ESP 分区 @LBA %u\n", start);
    }

    uint8_t bpb[512];
    if (fat_disk_read(start, 1, bpb) != 0) {
        printk("磁盘: ATA 读 BPB 失败 (lba=%u)\n", start);
        return -1;
    }
    if (bpb[510] != 0x55 || bpb[511] != 0xAA) {
        printk("磁盘: BPB 无 55AA (got %02x %02x, spc=%u res=%u nf=%u re=%u spf16=%u spf32=%u)\n",
               bpb[510], bpb[511], bpb[13],
               (uint32_t)bpb[14] | ((uint32_t)bpb[15] << 8), bpb[16],
               (uint32_t)bpb[17] | ((uint32_t)bpb[18] << 8),
               (uint32_t)bpb[22] | ((uint32_t)bpb[23] << 8),
               (uint32_t)bpb[36] | ((uint32_t)bpb[37] << 8) |
               ((uint32_t)bpb[38] << 16) | ((uint32_t)bpb[39] << 24));
        return -1;
    }

    g_fat.part_start = start;
    g_fat.sectors_per_cluster = bpb[13];
    g_fat.reserved_sectors = (uint32_t)bpb[14] | ((uint32_t)bpb[15] << 8);
    g_fat.num_fats = bpb[16];
    g_fat.root_entries = (uint32_t)bpb[17] | ((uint32_t)bpb[18] << 8);
    uint32_t spf16 = (uint32_t)bpb[22] | ((uint32_t)bpb[23] << 8);
    uint32_t total16 = (uint32_t)bpb[19] | ((uint32_t)bpb[20] << 8);
    uint32_t spf32 = (uint32_t)bpb[36] | ((uint32_t)bpb[37] << 8) |
                     ((uint32_t)bpb[38] << 16) | ((uint32_t)bpb[39] << 24);
    uint32_t total32 = (uint32_t)bpb[32] | ((uint32_t)bpb[33] << 8) |
                       ((uint32_t)bpb[34] << 16) | ((uint32_t)bpb[35] << 24);
    if (g_fat.sectors_per_cluster == 0) { printk("磁盘: spc=0\n"); return -1; }

    /* FAT32 识别（root_entries==0 且 spf32 有效） */
    if (g_fat.root_entries == 0 && spf32 != 0) {
        g_fat.is_fat32 = true;
        g_fat.sectors_per_fat = spf32;
        g_fat.root_cluster = (uint32_t)bpb[44] | ((uint32_t)bpb[45] << 8) |
                             ((uint32_t)bpb[46] << 16) | ((uint32_t)bpb[47] << 24);
    } else {
        g_fat.is_fat32 = false;
        g_fat.sectors_per_fat = spf16;
    }
    uint32_t total_sectors = total16 ? total16 : total32;
    if (total_sectors == 0 || g_fat.sectors_per_fat == 0) { printk("磁盘: total/spf=0 (spf16=%u spf32=%u)\n", spf16, spf32); return -1; }

    /* 【致命-3】分区上界校验：BPB 声明的卷长度不得超过分区实际长度。
       否则每个簇号都是"分区内合法、分区外越界"的地址，写盘会直接落进
       邻居分区（双系统机器上就是毁掉 Windows）。宁可拒绝挂载，
       也不能在别人的分区上写文件系统结构。 */
    g_fat.part_sectors = part_sectors;
    if (part_sectors) {
        if (total_sectors > part_sectors) {
            printk("磁盘: BPB 声明 %u 扇区 > 分区实际 %u 扇区 → 拒绝挂载"
                   "（否则写入会越过分区边界）\n",
                   total_sectors, part_sectors);
            return -1;
        }
    } else {
        printk("磁盘: 分区表未提供长度，无法校验卷上界（仅在确认分区表可信时继续）\n");
    }
/*
 * 【几何合法性·根治】BPB 是【外部输入】，挂载前必须证明它自洽。
 *
 * 原实现直接进入下面的"容量 − 元数据开销"无符号减法：
 *     data_sectors = total_sectors - (reserved + num_fats*spf + root_sectors)
 * 当 total_sectors 小于元数据开销时发生 uint32 无符号【下溢】，data_sectors 变成
 * 接近 4G 的巨大值 → total_clusters 巨大 → 随后按簇号索引 FAT 缓存即【越界读】。
 * 且 g_fat.sectors_per_fat * 512 与 num_fats * sectors_per_fat 两处 32 位乘法
 * 同样可溢出：kmalloc 得到小缓冲，却按 sectors_per_fat 个大扇区去读 —— 直接
 * 造成【内核堆溢出】(恶意/损坏 BPB 即可触发)。故此处必须：
 *   ① 乘法先提升到 64 位并校验回代(无溢出);
 *   ② 校验元数据开销严格小于总扇区数(消除下溢);
 *   ③ 校验簇数可容纳，且簇号字段宽(FAT16 仅 16 位)与簇数相容。
 */
    {
        /* ① 64 位乘法 + 回代校验，拒绝溢出 */
        uint64_t nfats = g_fat.num_fats ? g_fat.num_fats : 1u;  /* BPB 允许 nfats=0 表示"1 份" */
        uint64_t fat_bytes  = (uint64_t)g_fat.sectors_per_fat * 512u;      /* ② FAT 缓存字节数 */
        uint64_t fat_sects  = nfats * (uint64_t)g_fat.sectors_per_fat;     /* ③ 全部 FAT 表扇区数 */
        uint64_t root_bytes = (uint64_t)g_fat.root_entries * 32u;
        uint64_t root_sects = (root_bytes + 511u) / 512u;
        uint64_t overhead   = (uint64_t)g_fat.reserved_sectors + fat_sects + root_sects;
        if (fat_sects  / nfats != (uint64_t)g_fat.sectors_per_fat ||
            root_bytes / 32u    != (uint64_t)g_fat.root_entries) {
            printk("磁盘: BPB 几何乘法溢出 (nf=%u spf=%u re=%u)\n",
                   g_fat.num_fats, g_fat.sectors_per_fat, g_fat.root_entries);
            return -1;
        }
        if (fat_bytes > (uint64_t)UINT32_MAX) {
            printk("磁盘: FAT 缓存过大 (%llu 字节) 拒绝挂载\n", (unsigned long long)fat_bytes);
            return -1;
        }
        /* ② 元数据开销必须严格小于总扇区数(否则 data_sectors 下溢) */
        if (overhead >= (uint64_t)total_sectors) {
            printk("磁盘: BPB 元数据开销(%llu) >= 总扇区(%u) 下溢拒绝 (res=%u spf=%u 份数=%u re=%u)\n",
                   (unsigned long long)overhead, total_sectors,
                   g_fat.reserved_sectors, g_fat.sectors_per_fat,
                   g_fat.num_fats, g_fat.root_entries);
            return -1;
        }
        uint64_t data_sectors = (uint64_t)total_sectors - overhead;
        uint64_t clusters     = data_sectors / g_fat.sectors_per_cluster;
        if (clusters == 0) {
            printk("磁盘: BPB 簇数为 0 拒绝 (data=%llu spc=%u)\n",
                   (unsigned long long)data_sectors, g_fat.sectors_per_cluster);
            return -1;
        }
        /* ④ FAT 表位宽必须容得下簇号：FAT 表项数 >= 簇数 + 2(保留项 0/1) */
        {
            uint64_t entries = fat_bytes / (g_fat.is_fat32 ? 4u : 2u);
            if (entries < clusters + 2u) {
                printk("磁盘: FAT 表项(%llu) 小于 簇数+2(%llu) 几何不自洽, 拒绝挂载\n",
                       (unsigned long long)entries, (unsigned long long)(clusters + 2u));
                return -1;
            }
        }
        /* 【致命级修复】FAT12 必须拒绝。
           规范按簇数定型：< 4085 → FAT12（12 位表项），< 65525 → FAT16，
           否则 FAT32。原实现只按"root_entries==0 且 spf32 有效"分 FAT16/FAT32，
           于是 FAT12 卷（老 U 盘、软盘镜像、很多小容量 SD 卡）被当成 FAT16：
           读时按 2 字节取表项（错位一半），写时按 16 位写回 —— 直接把整张
           FAT 表写坏，用户的数据结构彻底不可恢复。
           FAT12 的 12 位打包需要单独的取/存与簇链遍历，属独立工作量；
           在那之前唯一负责的做法是拒绝挂载并明确告知。 */
        if (!g_fat.is_fat32 && clusters < 4085) {
            printk("磁盘: 簇数 %llu < 4085 → 这是 FAT12 卷，本内核不支持"
                   "（按 FAT16 处理会写坏 FAT 表），拒绝挂载\n",
                   (unsigned long long)clusters);
            return -1;
        }
        g_fat.total_clusters = (uint32_t)clusters;  /* 已证 <= total_sectors < 2^32 */
        g_fat.fat_bytes      = (uint32_t)fat_bytes;
        g_fat.root_sectors   = (uint32_t)root_sects;
        /* ④ 派生布局：全部已证在 32 位内且不自相重叠(见上方 overhead < total_sectors) */
        g_fat.fat_start  = start + g_fat.reserved_sectors;
        g_fat.root_start = g_fat.fat_start + (uint32_t)fat_sects;
        g_fat.data_start = g_fat.root_start + g_fat.root_sectors;
    }

    g_fat.fat    = kmalloc((size_t)g_fat.fat_bytes, GFP_KERNEL);
    if (!g_fat.fat) { printk("磁盘: FAT 缓存 kmalloc 失败 (%u KB)\n", g_fat.sectors_per_fat / 2); return -1; }
    if (fat_disk_read(g_fat.fat_start, g_fat.sectors_per_fat, g_fat.fat) != 0) {
        printk("磁盘: FAT 表读取失败 (lba=%u n=%u)\n", g_fat.fat_start, g_fat.sectors_per_fat);
        kfree(g_fat.fat);
        g_fat.fat = NULL;
        return -1;
    }
    g_fat.mounted = true;
    return 0;
}

/* 目录项（32 字节 FAT 格式） */
struct fat_dir_entry {
    uint8_t name[11];
    uint8_t attr;
    uint8_t ntres;
    uint8_t ctime_tenth;
    uint16_t ctime;
    uint16_t cdate;
    uint16_t adate;
    uint16_t cluster_hi;
    uint16_t mtime;
    uint16_t mdate;
    uint16_t cluster_lo;
    uint32_t size;
} __attribute__((packed));

#define DIR_ATTR_DIR    0x10
#define DIR_ATTR_LFN    0x0F
#define DIR_ATTR_VOL    0x08

/* LFN 项的 attr 恰为 R|H|S|V(0x0F)。不能用 `attr & 0x0F` 当真值判断：
   那会把任何带只读/隐藏/系统位的普通项也当成 LFN 过滤掉（文件"消失"）。
   正确做法：低 6 位整体等于 0x0F 才是 LFN（目录位 0x10/归档位 0x20 不参与）。 */
static inline int dir_attr_is_lfn(uint8_t attr) {
    return (attr & 0x3F) == DIR_ATTR_LFN;
}

/* 读目录所有项（起始簇；根目录=0 → FAT16 连续扇区 / FAT32 root_cluster 簇链） */
static int dir_read_entries(uint32_t first_cluster, struct fat_dir_entry *out, int max_out, int *count_out) {
    int n = 0;
    /* 【读写一致性】目录项数超过调用方容量时必须【报告】，不能静默截断。
       原实现在 n == max_out 后继续遍历但不再收集，返回 0 和一个"看起来完整"
       的列表 —— path_find 因此看不到后面的项，判定"文件不存在"，
       disk_write_file 于是新建一条同短名的目录项：磁盘上出现重复项，
       旧项指向的簇链再也没人引用（永久泄漏），而按名访问只会命中第一条。
       现在用 -2 表示"结果被容量截断"，调用方必须按失败处理。 */
    bool more = false;
    if (first_cluster == 0 && !g_fat.is_fat32) {
        /* FAT16 根目录：连续 root_sectors */
        for (uint32_t s = 0; s < g_fat.root_sectors; s++) {
            uint8_t sec[512];
            if (fat_disk_read(g_fat.root_start + s, 1, sec) != 0) return -1;
            for (int i = 0; i < 16; i++) {
                struct fat_dir_entry *e = (struct fat_dir_entry *)(sec + i * 32);
                if (e->name[0] == 0x00) {                        /* 目录结束 */
                    *count_out = n;
                    return more ? -2 : 0;
                }
                if (e->name[0] != 0xE5 && !dir_attr_is_lfn(e->attr) && !(e->attr & DIR_ATTR_VOL)) {
                    if (n >= max_out) { more = true; continue; } /* 只统计，不越界 */
                    out[n++] = *e;
                }
            }
        }
        *count_out = n;
        return more ? -2 : 0;
    }
    /* 簇链（FAT16 子目录 / FAT32 所有目录含根） */
    uint32_t c = dir_first_cluster(first_cluster);
    /* 【原理⑦·遍历必须显式有界】链遍历的终止原先只依赖
       "簇号落在 [2, total_clusters+2)" 这一数据性条件（畸形 FAT 的越界值恰好
       被上界挡住从而退出）。正确性依赖数据巧合不够：这里补一个与数据无关的
       步数预算 —— 簇链最多经过 total_clusters 个不同簇，超过即判定为环/畸形。
       预算取 total_clusters + 2（容 0/1 保留项语义），32 位溢出由 +2 前的判断规避。 */
    uint32_t steps = 0;
    const uint32_t step_budget = g_fat.total_clusters + 2;
    while (c >= 2 && c < g_fat.total_clusters + 2) {
        if (++steps > step_budget) {
            printk("磁盘: 目录簇链异常(步数>%u, c=%u) -> 中断遍历\n",
                   step_budget, c);
            break;
        }
        for (uint32_t s = 0; s < g_fat.sectors_per_cluster; s++) {
            uint8_t sec[512];
            if (fat_disk_read(cluster_to_sector(c) + s, 1, sec) != 0) return -1;
            for (int i = 0; i < 16; i++) {
                struct fat_dir_entry *e = (struct fat_dir_entry *)(sec + i * 32);
                if (e->name[0] == 0x00) {
                    *count_out = n;
                    return more ? -2 : 0;
                }
                if (e->name[0] != 0xE5 && !dir_attr_is_lfn(e->attr) && !(e->attr & DIR_ATTR_VOL)) {
                    if (n >= max_out) { more = true; continue; }
                    out[n++] = *e;
                }
            }
        }
        uint32_t nx = fat_get_entry(c);
        if (fat_is_eoc(nx)) break;
        c = nx;
    }
    *count_out = n;
    return more ? -2 : 0;
}

/* 8.3 名字转显示名（去空格、补点） */
static void dir_name_str(const struct fat_dir_entry *e, char *out, int max) {
    int k = 0;
    for (int i = 0; i < 8 && e->name[i] != ' ' && k < max - 1; i++) out[k++] = (char)e->name[i];
    int has_ext = 0;
    for (int i = 8; i < 11 && e->name[i] != ' '; i++) has_ext = 1;
    if (has_ext && k < max - 1) out[k++] = '.';
    for (int i = 8; i < 11 && e->name[i] != ' ' && k < max - 1; i++) out[k++] = (char)e->name[i];
    out[k] = '\0';
    /* 小写化（FAT 全大写存储） */
    for (int i = 0; out[i]; i++) {
        if (out[i] >= 'A' && out[i] <= 'Z') out[i] = (char)(out[i] - 'A' + 'a');
    }
}

/* 路径拆分："/sw/src/calc/manifest" → 组件数组。
   8.3 显示名最长 12 字符；超长组件或组件数超限返回 -1（报错），
   不再静默截断（截断会把长名 remainder 误当成新组件，解析到错误路径）。 */
static int path_split(const char *path, char comps[][13], int max) {
    int n = 0;
    const char *p = path;
    while (*p) {
        while (*p == '/' || *p == '\\') p++;
        if (!*p) break;
        if (n >= max) return -1;                 /* 组件数超限 */
        int k = 0;
        /* 【大小写域统一】FAT 短名全大写存储，dir_name_str 输出全小写；
           若这里保留用户输入的原样大小写，路径 "/ABC.TXT" 与目录里的
           "abc.txt" 就匹配不上 → path_find 判定"不存在" → 新建一条同短名
           目录项（磁盘上出现两个同名项，后续按名访问只会命中第一个）。
           统一在解析入口转小写，比较双方就落在同一个域里。 */
        while (*p && *p != '/' && *p != '\\' && k < 12) {
            char c = *p++;
            if (c >= 'A' && c <= 'Z') c = (char)(c - 'A' + 'a');
            comps[n][k++] = c;
        }
        if (*p && *p != '/' && *p != '\\') return -1;   /* 组件超 12 字符 */
        comps[n][k] = '\0';
        n++;
    }
    return n;
}

/* 查找路径末级目录项。parent_cluster 输出父目录首簇（根=0）。返回 0 找到。
   entries 改堆分配：原栈上 entries[512]=16KB，叠加递归/其它缓冲易溢出
   16KB 任务栈。容量仍 512 项，不损失大目录可见性。 */
/* path_find 的"结果不可信"标志：目录项数超过 512 的读容量时为 true。
   调用方（写入路径）必须据此拒绝操作，不能把"没找到"当成"不存在"。 */
static bool g_dir_truncated;

static int path_find(const char *path, struct fat_dir_entry *out, uint32_t *parent_cluster) {
    char comps[16][13];
    int nc = path_split(path, comps, 16);
    if (nc <= 0) return -1;

    struct fat_dir_entry *entries = kmalloc(sizeof(*entries) * 512, GFP_KERNEL);
    if (!entries) return -1;
    int ret = -1;
    g_dir_truncated = false;
    uint32_t cur = 0;            /* 当前目录首簇（0=根） */
    for (int i = 0; i < nc; i++) {
        int cnt = 0;
        int drc = dir_read_entries(cur, entries, 512, &cnt);
        if (drc != 0) {
            if (drc == -2) g_dir_truncated = true;   /* 目录太大，查找结果不完整 */
            goto out;
        }
        int found = -1;
        for (int j = 0; j < cnt; j++) {
            char nm[13];
            dir_name_str(&entries[j], nm, sizeof(nm));
            if (strcmp(nm, comps[i]) == 0) { found = j; break; }
        }
        if (found < 0) goto out;
        if (i == nc - 1) {
            *out = entries[found];
            if (parent_cluster) *parent_cluster = cur;
            ret = 0;
            goto out;
        }
        if (!(entries[found].attr & DIR_ATTR_DIR)) goto out;   /* 中间组件必须是目录 */
        cur = (uint32_t)entries[found].cluster_hi << 16 | entries[found].cluster_lo;
    }
out:
    kfree(entries);
    return ret;
}

/* 读文件到 buf（max 为容量）。返回 0 成功，out_size 输出实际大小。 */
static int disk_read_file_locked(const char *path, void *buf, uint32_t max, uint32_t *out_size) {
    if (!g_fat.mounted || !path) return -1;
    struct fat_dir_entry e;
    if (path_find(path, &e, NULL) != 0) return -1;
    if (e.attr & DIR_ATTR_DIR) return -1;
    uint32_t size = e.size;
    uint32_t left = size > max ? max : size;
    uint32_t c = (uint32_t)e.cluster_hi << 16 | e.cluster_lo;
    uint32_t off = 0;
    uint8_t *out = (uint8_t *)buf;
    /* 【原理⑦】显式步数预算，不依赖数据条件兜底（同上方目录遍历） */
    uint32_t steps = 0;
    const uint32_t step_budget = g_fat.total_clusters + 2;
    while (left > 0 && c >= 2 && c < g_fat.total_clusters + 2) {
        if (++steps > step_budget) {
            printk("磁盘: 文件簇链异常(步数>%u, c=%u) -> 中断读取\n", step_budget, c);
            break;
        }
        for (uint32_t s = 0; s < g_fat.sectors_per_cluster && left > 0; s++) {
            uint8_t sec[512];
            if (fat_disk_read(cluster_to_sector(c) + s, 1, sec) != 0) return -1;
            uint32_t chunk = left > 512 ? 512 : left;
            memcpy(out + off, sec, chunk);
            off += chunk;
            left -= chunk;
        }
        c = fat_get_entry(c);
        if (fat_is_eoc(c)) break;
    }
    if (out_size) *out_size = off;
    /* 【S 修复】短读必须如实报错。原实现簇链提前结束（EOC/簇号越界/预算耗尽）
       时直接 break，仍然返回 0 —— 调用方（模块加载、配置读取）拿到的是
       "成功但只读到一半"的缓冲，随后把截断的镜像/配置当作完整的用，
       故障现场离真正原因极远（表现为莫名其妙的解析失败）。 */
    if (left > 0) {
        printk("磁盘: 文件 %s 短读（还差 %u 字节），按读取失败处理\n", path, left);
        return -1;
    }
    return 0;
}

/* 列出目录。cb(name, is_dir, size, arg)。返回 0 成功。 */
int disk_listdir(const char *path, void (*cb)(const char *name, bool is_dir, uint32_t size, void *arg),
                 void *arg) {
    if (!g_fat.mounted || !path || !cb) return -1;

    uint32_t first = 0;   /* 根目录（内部约定 0） */
    if (path[0] != '\0' && strcmp(path, "/") != 0) {
        struct fat_dir_entry e;
        uint32_t parent;
        if (path_find(path, &e, &parent) != 0) return -1;
        if (!(e.attr & DIR_ATTR_DIR)) return -1;
        first = (uint32_t)e.cluster_hi << 16 | e.cluster_lo;
    }
    struct fat_dir_entry *entries = kmalloc(sizeof(*entries) * 512, GFP_KERNEL);   /* 堆分配 */
    if (!entries) return -1;
    int cnt = 0;
    if (dir_read_entries(first, entries, 512, &cnt) != 0) { kfree(entries); return -1; }
    for (int i = 0; i < cnt; i++) {
        char nm[13];
        dir_name_str(&entries[i], nm, sizeof(nm));
        if (strcmp(nm, ".") == 0 || strcmp(nm, "..") == 0) continue;
        bool isd = (entries[i].attr & DIR_ATTR_DIR) != 0;
        cb(nm, isd, entries[i].size, arg);
    }
    kfree(entries);
    return 0;
}

/* ==================== FAT 写入 ==================== */

/* 分配一个空闲簇（扫 FAT 表找 0x0000），返回簇号或 0 */
static uint32_t fat_alloc_cluster(void) {
    for (uint32_t c = 2; c < g_fat.total_clusters + 2; c++) {
        if (fat_get_entry(c) == 0x0000) {
            fat_set_entry(c, g_fat.is_fat32 ? 0x0FFFFFFF : 0xFFFF);   /* EOC */
            return c;
        }
    }
    return 0;
}

/* 释放从 first 开始的整条簇链（标记空闲）。写失败回滚复用；
   显式步数预算 + 簇号范围，畸形链不会挂死。 */
static void fat_free_chain(uint32_t first) {
    uint32_t c = first;
    uint32_t steps = 0;
    const uint32_t step_budget = g_fat.total_clusters + 2;
    while (c >= 2 && c < g_fat.total_clusters + 2) {
        if (++steps > step_budget) {
            printk("磁盘: 簇链异常(步数>%u, c=%u) -> 中断释放\n", step_budget, c);
            break;
        }
        uint32_t next = fat_get_entry(c);
        fat_set_entry(c, 0x0000);
        if (fat_is_eoc(next)) break;
        c = next;
    }
}

/* FAT 表写回磁盘。返回 0 成功 / -1 任一副本写失败，调用方据此回滚。 */
static int fat_flush(void) {
    uint32_t nf = g_fat.num_fats ? g_fat.num_fats : 1u;   /* 与挂载几何一致：0 视为 1 份 */
    int rc = 0;
    for (uint32_t f = 0; f < nf; f++) {
        if (fat_disk_write(g_fat.fat_start + f * g_fat.sectors_per_fat,
                           g_fat.sectors_per_fat, g_fat.fat) != 0) rc = -1;
    }
    return rc;
}

/* 写一个簇的数据（不足一簇按零填充）。
   缓冲按 spc 动态分配：原固定 sec[512*8] 在 spc>8 时 memcpy/写盘
   均越界（栈溢出）。spc 取自 BPB 单字节(<=255)，cap<=130560，堆分配安全。
   data 可为 NULL 且 len=0，表示整簇清零（建目录/空文件用）。 */
static int cluster_write(uint32_t c, const uint8_t *data, uint32_t len) {
    uint32_t cap = g_fat.sectors_per_cluster * 512;
    uint8_t *sec = kmalloc((size_t)cap, GFP_KERNEL);
    if (!sec) return -1;
    memset(sec, 0, cap);
    if (len > cap) len = cap;
    if (len > 0) memcpy(sec, data, len);
    int rc = fat_disk_write(cluster_to_sector(c), g_fat.sectors_per_cluster, sec);
    kfree(sec);
    return rc;
}

/* 在父目录（first_cluster=0 根）找空目录槽，写目录项。
   FAT16 根=连续扇区；FAT32 根/子目录=簇链 */
static int dir_write_entry(uint32_t first_cluster, const struct fat_dir_entry *entry) {
    uint8_t sec[512];
    if (first_cluster == 0 && !g_fat.is_fat32) {
        for (uint32_t s = 0; s < g_fat.root_sectors; s++) {
            if (fat_disk_read(g_fat.root_start + s, 1, sec) != 0) return -1;
            for (int i = 0; i < 16; i++) {
                struct fat_dir_entry *e = (struct fat_dir_entry *)(sec + i * 32);
                if (e->name[0] == 0x00 || e->name[0] == 0xE5) {
                    *e = *entry;
                    return fat_disk_write(g_fat.root_start + s, 1, sec);
                }
            }
        }
        return -1;    /* FAT16 根目录满 */
    }
    uint32_t c = dir_first_cluster(first_cluster);
    /* 与 dir_read_entries 一致：簇号范围 + 显式步数预算，
       否则畸形/循环目录链会无限循环，c=0/1 时还会把 FAT 表区当目录写坏。 */
    uint32_t steps = 0;
    const uint32_t step_budget = g_fat.total_clusters + 2;
    while (c >= 2 && c < g_fat.total_clusters + 2) {
        if (++steps > step_budget) {
            printk("磁盘: 目录簇链异常(步数>%u, c=%u) -> 中断写入\n", step_budget, c);
            return -1;
        }
        for (uint32_t s = 0; s < g_fat.sectors_per_cluster; s++) {
            uint32_t lba = cluster_to_sector(c) + s;
            if (fat_disk_read(lba, 1, sec) != 0) return -1;
            for (int i = 0; i < 16; i++) {
                struct fat_dir_entry *e = (struct fat_dir_entry *)(sec + i * 32);
                if (e->name[0] == 0x00 || e->name[0] == 0xE5) {
                    *e = *entry;
                    return fat_disk_write(lba, 1, sec);
                }
            }
        }
        uint32_t next = fat_get_entry(c);
        if (fat_is_eoc(next)) {
            /* 目录满：追加新簇 */
            uint32_t nc = fat_alloc_cluster();
            if (!nc) return -1;
            fat_set_entry(c, nc);
            if (fat_flush() != 0) return -1;
            /* 整簇清零须按 spc 写满；原 memset(sec,0,512) 后
               写 spc 扇区会从 512B 栈缓冲越界读。统一走 cluster_write。 */
            if (cluster_write(nc, NULL, 0) != 0) return -1;
            c = nc;
        } else {
            c = next;
        }
    }
    return -1;
}

/* 构造 8.3 目录项（名/扩展拆分，大写） */
static char toupper_c(char c) {
    if (c >= 'a' && c <= 'z') return (char)(c - 'a' + 'A');
    return c;
}

/* 构造 8.3 目录项（名/扩展拆分，大写）。返回 0 成功，-1 = 名字无法用 8.3 表示。
 * ----------------------------------------------------------------------------
 * 【致命-1 修复】原实现静默截断 base>8 / ext>3 的名字。后果不是"名字变短"，
 * 而是【两个不同的文件落到同一个 11 字节短名】：
 *   · 写 "abcdefghi.c" 时目录项变成 ABCDEFGH.C；
 *   · 再写 "abcdefgh.c" 时 path_find 按显示名匹配，看到的正是 ABCDEFGH.C，
 *     于是判定"文件已存在" → 走覆盖路径 → 释放旧簇链、写入新内容。
 *   用户视角：新建一个文件，另一个文件的数据凭空消失（且簇链被释放，
 *   磁盘上出现交叉/悬空簇）。无 LFN 支持时唯一诚实的做法是拒绝，
 *   而不是把两个名字折叠成一个。 */
static int make_dir_entry(const char *name, uint8_t attr, uint32_t cluster, uint32_t size,
                          struct fat_dir_entry *e) {
    memset(e, 0, sizeof(*e));
    memset(e->name, ' ', 11);
    const char *dot = strchr(name, '.');
    int base_len = dot ? (int)(dot - name) : (int)strlen(name);
    int ext_len = dot ? (int)strlen(dot + 1) : 0;
    if (base_len <= 0 || base_len > 8 || ext_len > 3) return -1;
    /* 只支持一个点（a.b.c 无法用 8.3 表示，截断同样会造成重名） */
    if (dot && strchr(dot + 1, '.') != NULL) return -1;
    for (int i = 0; i < base_len; i++) e->name[i] = (uint8_t)toupper_c(name[i]);
    for (int i = 0; i < ext_len; i++) e->name[8 + i] = (uint8_t)toupper_c(dot[i + 1]);
    e->attr = attr;
    e->cluster_lo = (uint16_t)(cluster & 0xFFFF);
    e->cluster_hi = (uint16_t)(cluster >> 16);
    e->size = size;
    return 0;
}

/* 创建目录（多级自动建父）。返回 0 成功。 */
static int disk_mkdir_locked(const char *path) {
    if (!g_fat.mounted || !path) return -1;
    struct fat_dir_entry exist;
    if (path_find(path, &exist, NULL) == 0) return 0;   /* 已存在幂等 */
    if (g_dir_truncated) {                              /* 目录过大：不能判断是否已存在 */
        printk("磁盘: 目录项超过 512（本内核读容量），拒绝创建目录 %s\n", path);
        return -1;
    }

    char comps[16][13];
    int nc = path_split(path, comps, 16);
    if (nc <= 0) return -1;
    struct fat_dir_entry *entries = kmalloc(sizeof(*entries) * 512, GFP_KERNEL);   /* 堆分配 */
    if (!entries) return -1;
    int ret = -1;
    /* 找到最深已存在目录 */
    uint32_t cur = 0;
    int i = 0;
    for (; i < nc; i++) {
        int cnt = 0;
        if (dir_read_entries(cur, entries, 512, &cnt) != 0) break;
        int found = -1;
        for (int j = 0; j < cnt; j++) {
            char nm[13];
            dir_name_str(&entries[j], nm, sizeof(nm));
            if (strcmp(nm, comps[i]) == 0) { found = j; break; }
        }
        if (found < 0) break;
        if (!(entries[found].attr & DIR_ATTR_DIR)) goto out;
        cur = (uint32_t)entries[found].cluster_hi << 16 | entries[found].cluster_lo;
    }
    /* 从 i 起逐级建目录 */
    for (; i < nc; i++) {
        uint32_t nc2 = fat_alloc_cluster();
        if (!nc2) goto out;
        /* 初始化新目录簇：整簇清零（dir_read_entries 遇 0x00 结束）。
           按 spc 写满，不用固定 4KB 栈缓冲。 */
        if (cluster_write(nc2, NULL, 0) != 0) { fat_free_chain(nc2); goto out; }
        struct fat_dir_entry e;
        if (make_dir_entry(comps[i], DIR_ATTR_DIR, nc2, 0, &e) != 0) {
            fat_free_chain(nc2);          /* 名字超 8.3：如实拒绝，不截断 */
            goto out;
        }
        if (dir_write_entry(cur, &e) != 0) { fat_free_chain(nc2); goto out; }
        if (fat_flush() != 0) goto out;   /* 传播写盘错误 */
        cur = nc2;
    }
    ret = 0;
out:
    kfree(entries);
    return ret;
}

/* 写文件（覆盖式：分配新簇链 + 目录项）。返回 0 成功。 */
static int dir_update_entry(uint32_t parent, const uint8_t *name11, const struct fat_dir_entry *entry);  /* 前向 */

static int disk_write_file_locked(const char *path, const void *data, uint32_t size) {
    if (!g_fat.mounted || !path || !data) return -1;
    struct fat_dir_entry old;
    uint32_t parent = 0;
    bool update_mode = false;
    uint32_t old_first = 0;
    if (path_find(path, &old, &parent) == 0) {
        /* 已存在：记录旧链首簇，待新目录项提交成功后再释放（事务序，
           避免"先释放旧链、后续失败"导致文件内容丢失）。 */
        update_mode = true;
        old_first = (uint32_t)old.cluster_hi << 16 | old.cluster_lo;
    } else {
        /* 父目录项数超过读容量：查找结果不完整，"没找到"不代表"不存在"。
           此时若继续新建，就会在同一目录里插入重复/重名项并泄漏旧簇链。 */
        if (g_dir_truncated) {
            printk("磁盘: 目录项超过 512（本内核读容量），拒绝写入 %s\n", path);
            return -1;
        }
        /* 父目录必须存在 */
        char comps[16][13];
        int nc = path_split(path, comps, 16);
        if (nc < 1) return -1;
        char parent_path[FAT_MAX_PATH];
        parent_path[0] = '\0';
        size_t pp = 0;
        for (int i = 0; i < nc - 1; i++) {
            pp += (size_t)snprintf(parent_path + pp, sizeof(parent_path) - pp, "/%s", comps[i]);
            if (pp >= sizeof(parent_path) - 1) break;
        }
        if (parent_path[0] == '\0') parent = 0;
        else {
            /* 取父目录自身 cluster（path_find 返回的是祖父） */
            struct fat_dir_entry pd;
            uint32_t grand;
            if (path_find(parent_path, &pd, &grand) != 0) return -1;
            if (!(pd.attr & DIR_ATTR_DIR)) return -1;
            parent = (uint32_t)pd.cluster_hi << 16 | pd.cluster_lo;
        }
    }

    /* 分配新簇链并写数据；任一步失败回滚新链（update_mode 下旧文件保持完整）。 */
    uint32_t first = 0, prev = 0;
    uint32_t left = size;
    const uint8_t *p = (const uint8_t *)data;
    uint32_t cap = g_fat.sectors_per_cluster * 512;
    int werr = 0;
    while (left > 0) {
        uint32_t c = fat_alloc_cluster();
        if (!c) { werr = 1; break; }
        if (!first) first = c;
        if (prev) fat_set_entry(prev, c);   /* FAT32 簇号 28 位，去掉 16 位强转 */
        uint32_t chunk = left > cap ? cap : left;
        if (cluster_write(c, p, chunk) != 0) { werr = 1; break; }
        p += chunk;
        left -= chunk;
        prev = c;
    }
    if (!werr && size == 0) {
        /* 空文件也要一个簇（整簇清零按 spc 写满，不用固定栈缓冲） */
        uint32_t c = fat_alloc_cluster();
        if (!c) werr = 1;
        else { first = c; if (cluster_write(c, NULL, 0) != 0) werr = 1; }
    }
    if (werr || fat_flush() != 0) {
        if (first) fat_free_chain(first);   /* 回滚本次已分配簇，避免 FAT 泄漏 */
        fat_flush();
        return -1;
    }

    /* 写目录项（覆盖写=原地更新，新建=找空槽） */
    char comps2[16][13];
    int nc2 = path_split(path, comps2, 16);
    if (nc2 < 1) { if (first) fat_free_chain(first); fat_flush(); return -1; }
    struct fat_dir_entry e;
    if (make_dir_entry(comps2[nc2 - 1], 0, first, size, &e) != 0) {
        /* 名字无法用 8.3 表示：宁可失败，也不能截断成另一个已有文件的名字 */
        if (first) fat_free_chain(first);
        fat_flush();
        return -1;
    }
    int rc = update_mode ? dir_update_entry(parent, e.name, &e)
                         : dir_write_entry(parent, &e);
    if (rc != 0) {
        /* 目录项未提交：释放新链；旧文件（若有）因旧链未动而不受影响 */
        if (first) fat_free_chain(first);
        fat_flush();
        return -1;
    }

    /* 目录项已成功指向新链 → 此刻才释放旧链（事务序） */
    if (update_mode && old_first) {
        fat_free_chain(old_first);
        fat_flush();
    }
    return 0;
}

/* 原地更新父目录中的目录项（按 8.3 名匹配，覆盖写用） */
static int dir_update_entry(uint32_t parent, const uint8_t *name11, const struct fat_dir_entry *entry) {
    uint8_t sec[512];
    if (parent == 0 && !g_fat.is_fat32) {
        for (uint32_t s = 0; s < g_fat.root_sectors; s++) {
            if (fat_disk_read(g_fat.root_start + s, 1, sec) != 0) return -1;
            for (int i = 0; i < 16; i++) {
                struct fat_dir_entry *de = (struct fat_dir_entry *)(sec + i * 32);
                if (de->name[0] != 0x00 && de->name[0] != 0xE5 &&
                    memcmp(de->name, name11, 11) == 0) {
                    *de = *entry;
                    return fat_disk_write(g_fat.root_start + s, 1, sec);
                }
            }
        }
        return -1;
    }
    uint32_t c = dir_first_cluster(parent);
    /* 【原理⑦】目录项改写查找：显式步数预算（同上方遍历） */
    uint32_t steps = 0;
    const uint32_t step_budget = g_fat.total_clusters + 2;
    while (c >= 2 && c < g_fat.total_clusters + 2) {
        if (++steps > step_budget) {
            printk("磁盘: 目录簇链异常(步数>%u, c=%u) -> 中断查找\n", step_budget, c);
            return -1;
        }
        for (uint32_t s = 0; s < g_fat.sectors_per_cluster; s++) {
            uint32_t lba = cluster_to_sector(c) + s;
            if (fat_disk_read(lba, 1, sec) != 0) return -1;
            for (int i = 0; i < 16; i++) {
                struct fat_dir_entry *de = (struct fat_dir_entry *)(sec + i * 32);
                if (de->name[0] != 0x00 && de->name[0] != 0xE5 &&
                    memcmp(de->name, name11, 11) == 0) {
                    *de = *entry;
                    return fat_disk_write(lba, 1, sec);
                }
            }
        }
        uint32_t nx = fat_get_entry(c);
        if (fat_is_eoc(nx)) break;
        c = nx;
    }
    return -1;
}

static const char *basename_c(const char *path);   /* 前向声明 */

/* ============================================================================
 * 目录递归删除的深度上限。
 *
 * 【之后】path_find 的 entries 与本函数的 subs 均已改堆分配，不再每层
 *   递归吃 32KB 栈（原 entries[512]+subs[512] 在 16KB 任务栈上嵌套 1 层即爆栈）。
 *   此上限现为防止畸形/超深目录树导致无界递归与堆分配压力的显式护栏；
 *   真正稳妥的做法是把递归改为显式队列，属后续优化。
 * ==========================================================================*/
#define FAT_RMDIR_MAX_DEPTH 4

static int disk_remove_depth(const char *path, int depth);

/* 删除文件/目录（清簇链 + 目录项标记 0xE5）。递归删目录。返回 0 成功。 */
static int disk_remove_locked(const char *path) {
    return disk_remove_depth(path, 0);
}

static int disk_remove_depth(const char *path, int depth) {
    if (!g_fat.mounted || !path) return -1;
    if (depth > FAT_RMDIR_MAX_DEPTH) {
        printk("磁盘: 目录嵌套超过 %d 层 -> 拒绝递归删除 %s\n",
               FAT_RMDIR_MAX_DEPTH, path);
        return -1;
    }
    struct fat_dir_entry e;
    uint32_t parent = 0;
    if (path_find(path, &e, &parent) != 0) return -1;
    uint32_t first = (uint32_t)e.cluster_hi << 16 | e.cluster_lo;

    if (e.attr & DIR_ATTR_DIR) {
        /* 递归删除子项。subs 堆分配，避免每层递归再吃 16KB 栈。 */
        struct fat_dir_entry *subs = kmalloc(sizeof(*subs) * 512, GFP_KERNEL);
        if (!subs) return -1;
        int cnt = 0;
        if (dir_read_entries(first, subs, 512, &cnt) != 0) { kfree(subs); return -1; }
        for (int i = 0; i < cnt; i++) {
            char nm[13];
            dir_name_str(&subs[i], nm, sizeof(nm));
            if (strcmp(nm, ".") == 0 || strcmp(nm, "..") == 0) continue;
            char sub[FAT_MAX_PATH];
            snprintf(sub, sizeof(sub), "%s/%s", path, nm);
            if (disk_remove_depth(sub, depth + 1) != 0) { kfree(subs); return -1; }
        }
        kfree(subs);
    }

    /* 先把父目录中的匹配项标记删除(0xE5)，成功后才释放数据簇链。
       原实现先释放簇链再扫描目录项，且 FAT32 根目录 root_sectors==0 → 扫描 0 扇区
       必然失败：内容已毁、目录项却还在，后续写入串数据。FAT32 根目录须走 root_cluster
       簇链（dir_first_cluster 把 0 映射到 root_cluster），FAT16 根目录走连续扇区。 */
    const char *base = basename_c(path);
    int fat16_root = (parent == 0 && !g_fat.is_fat32);
    uint32_t scan_cluster = dir_first_cluster(parent);
    uint32_t steps = 0;
    const uint32_t step_budget = g_fat.total_clusters + 2;
    int marked = 0;
    while (!marked) {
        if (!fat16_root) {
            if (!(scan_cluster >= 2 && scan_cluster < g_fat.total_clusters + 2)) break;
            if (++steps > step_budget) {
                printk("磁盘: 删除目录项链异常(步数>%u, c=%u) -> 中断\n", step_budget, scan_cluster);
                break;
            }
        }
        uint32_t sc = fat16_root ? g_fat.root_sectors : g_fat.sectors_per_cluster;
        for (uint32_t s = 0; s < sc && !marked; s++) {
            uint32_t lba = fat16_root ? g_fat.root_start + s : cluster_to_sector(scan_cluster) + s;
            uint8_t sec[512];
            if (fat_disk_read(lba, 1, sec) != 0) return -1;
            for (int i = 0; i < 16; i++) {
                struct fat_dir_entry *de = (struct fat_dir_entry *)(sec + i * 32);
                if (de->name[0] == 0x00 || de->name[0] == 0xE5) continue;
                char nm[13];
                dir_name_str(de, nm, sizeof(nm));
                if (strcmp(nm, base) == 0) {
                    de->name[0] = 0xE5;
                    if (fat_disk_write(lba, 1, sec) != 0) return -1;
                    marked = 1;
                    break;
                }
            }
        }
        if (marked || fat16_root) break;
        uint32_t nx = fat_get_entry(scan_cluster);
        if (fat_is_eoc(nx)) break;
        scan_cluster = nx;
    }
    if (!marked) return -1;   /* 目录项未标记 → 不释放数据链，文件保持原状 */

    /* 目录项已删除 → 释放数据簇链并写回 FAT（传播 flush 错误）。 */
    fat_free_chain(first);
    if (fat_flush() != 0) return -1;
    return 0;
}

static const char *basename_c(const char *path) {
    const char *b = strrchr(path, '/');
    return b ? b + 1 : path;
}

/* 初始化: 先探测并选中块设备后端，再挂载 FAT。
   返回 0 成功（未挂载时系统继续纯内存运行）。  经块设备层 */
int disk_init(void) {
    if (g_fat.mounted) return 0;

    /* 1) 探测块设备后端, 优先级:
          USB-MSC(硬盘盒/优盘) → virtio-blk(虚拟机首选) → NVMe(真机 PCIe SSD)
          → AHCI(真机 SATA) → ATA PIO(虚拟/老主板)
          现代笔记本/台式基本只有 NVMe，故它必须排在 AHCI 之前。 */
    /* 【自洽改造】不再点名驱动：向块设备层要"一个可用后端"。
       优先级与探测逻辑都在块层（blk_探测默认后端：USB-MSC → virtio-blk →
       NVMe → AHCI → ATA PIO），本层不认识任何驱动。
       时机：本函数在 PCI 扫描之后调用（内核入口阶段18），块层此时能看到设备。 */
    {
        extern long 模块总线_调用(uint16_t, uint16_t, void *, uint32_t, void *, uint32_t);
        int 结果 = -1;
        if (模块总线_调用(0x0302u, 0x0001u, (void *)0, 0, &结果, sizeof(结果)) < 0
            || 结果 != 0) {
            printk("磁盘: 持久化不可用 —— 运行时的文件创建/修改只存在内存中，重启后不会保存\n");
            return -1;
        }
    }
    blk_list();

    /* 2) 经抽象层挂载 FAT */
    int rc = fat16_mount();
    if (rc != 0) {
        printk("磁盘: 未检测到 FAT16/FAT32 文件系统（rc=%d, 继续纯内存运行）\n", rc);
        printk("磁盘: 持久化不可用 —— 运行时的文件创建/修改只存在内存中，重启后不会保存\n");
        return -1;
    }
    printk("磁盘: %s 已挂载（%u 簇, %u 扇/簇）\n",
           g_fat.is_fat32 ? "FAT32" : "FAT16", g_fat.total_clusters,
           g_fat.sectors_per_cluster);
    return 0;
}

int disk_is_mounted(void) { return g_fat.mounted ? 1 : 0; }

/* ============================================================================
 * 对外入口（统一加锁）
 * ----------------------------------------------------------------------------
 * 所有会读/改 FAT 与目录项的 API 都从这里进：成功拿到锁才进入实现，
 * 无论如何都归还。disk_listdir 是唯一的例外 —— 它在持锁期间调用调用方
 * 回调，若回调再次访问文件系统就会撞上重入拒绝；目录遍历本身是只读的，
 * 最坏读到半更新状态（表现为条目暂时看不见），不会破坏数据。
 * ==========================================================================*/
int disk_read_file(const char *path, void *buf, uint32_t max, uint32_t *out_size) {
    if (fat_lock() != 0) return -1;
    int r = disk_read_file_locked(path, buf, max, out_size);
    fat_unlock();
    return r;
}

int disk_mkdir(const char *path) {
    if (fat_lock() != 0) return -1;
    int r = disk_mkdir_locked(path);
    fat_unlock();
    return r;
}

int disk_write_file(const char *path, const void *data, uint32_t size) {
    if (fat_lock() != 0) return -1;
    int r = disk_write_file_locked(path, data, size);
    fat_unlock();
    return r;
}

int disk_remove(const char *path) {
    if (fat_lock() != 0) return -1;
    int r = disk_remove_locked(path);
    fat_unlock();
    return r;
}
