// ============================================================================
/* 注释规则：二字词语，四字成语，五字短语，极简明了，只述所为，不作解释。 */
// AuraOS USB-MSC 后端
// 自研 USB 大容量存储(Bulk-Only Transport)驱动, 不参考现有实现。
// 配合 usb_xhci.c 的 MSC 端点(ums0), 让 SATA 硬盘盒(走 USB)被 FAT 认识。
// 协议: CBW(命令块封包) -> 数据阶段(bulk IN/OUT) -> CSW(状态), SCSI 命令承载读写。
// ============================================================================

#include <stdint.h>
#include <stddef.h>
#include <string.h>
#include "Aura内核唯一总契约头.h"

/* Bulk-Only Transport 封包缓冲(需物理连续, 供 xHCI DMA) */
static uint8_t *ums_cbw;     /* 31 字节命令块封包 */
static uint8_t *ums_csw;     /* 13 字节命令状态封包 */
static uint8_t *ums_dma_buf; /* 数据阶段临时缓冲(64KB, 单笔 ≤ 128 扇区) */
static uint8_t  ums_tag;     /* CBW 标签(递增) */
static uint64_t ums_capacity;/* 容量(扇区) */
static int      ums_ready;

#define UMS_DMA_SECTORS 128          /* 单笔 DMA 上限 = 64KB */
#define UMS_CBW_LEN     31
#define UMS_CSW_LEN     13

/* 构造 CBW(Command Block Wrapper) */
static void ums_build_cbw(uint32_t tag, uint32_t xfer_len, int dir_in,
                          const uint8_t *cb, uint8_t cb_len) {
    memset(ums_cbw, 0, UMS_CBW_LEN);
    ums_cbw[0] = 0x55; ums_cbw[1] = 0x53; ums_cbw[2] = 0x42; ums_cbw[3] = 0x43; /* "USBC" */
    ums_cbw[4] = (uint8_t)tag;  ums_cbw[5] = (uint8_t)(tag >> 8);
    ums_cbw[6] = (uint8_t)(tag >> 16); ums_cbw[7] = (uint8_t)(tag >> 24);
    ums_cbw[8]  = (uint8_t)xfer_len;  ums_cbw[9]  = (uint8_t)(xfer_len >> 8);
    ums_cbw[10] = (uint8_t)(xfer_len >> 16); ums_cbw[11] = (uint8_t)(xfer_len >> 24);
    ums_cbw[12] = dir_in ? 0x80 : 0x00;   /* Flags: bit7=1 表示数据阶段为 IN */
    ums_cbw[13] = 0;                      /* LUN */
    ums_cbw[14] = cb_len;                 /* CB 长度 */
    memcpy(ums_cbw + 15, cb, cb_len);
}

/* 执行一次 BOT 事务: 发 CBW -> (可选)数据阶段 -> 收 CSW。返回 0 成功。 */
static int ums_cmd(const uint8_t *cb, uint8_t cb_len, uint32_t xfer_len,
                   int dir_in, void *data) {
    ums_tag++;
    if (ums_tag == 0) ums_tag = 1;        /* 回绕 0 部分设备拒收, 跳成 1 */
    ums_build_cbw(ums_tag, xfer_len, dir_in, cb, cb_len);
    if (xhci_msc_bulk_xfer(0 /*OUT 发 CBW*/, ums_cbw, UMS_CBW_LEN) != 0) return -1;
    if (xfer_len > 0) {
        if (xhci_msc_bulk_xfer(dir_in, data, xfer_len) != 0) return -2;
    }
    memset(ums_csw, 0, UMS_CSW_LEN);
    if (xhci_msc_bulk_xfer(1 /*IN 收 CSW*/, ums_csw, UMS_CSW_LEN) != 0) return -3;
    /* 校验 CSW 签名与标签 */
    if (ums_csw[0] != 0x55 || ums_csw[1] != 0x53 || ums_csw[2] != 0x42 || ums_csw[3] != 0x53)
        return -4;
    if (ums_csw[4] != (uint8_t)ums_tag || ums_csw[5] != (uint8_t)(ums_tag >> 8) ||
        ums_csw[6] != (uint8_t)(ums_tag >> 16) || ums_csw[7] != (uint8_t)(ums_tag >> 24))
        return -5;
    if (ums_csw[12] != 0x00) return -6;   /* Status: 0=命令通过 */
    return 0;
}

/* 构造 SCSI READ(10) / WRITE(10) 命令块(10 字节, LBA 大端) */
static void ums_make_rw_cb(uint8_t op, uint64_t lba, uint32_t count, uint8_t *cb) {
    memset(cb, 0, 16);
    cb[0] = op;                  /* 0x28=READ(10) 0x2A=WRITE(10) */
    cb[2] = (uint8_t)(lba >> 24);
    cb[3] = (uint8_t)(lba >> 16);
    cb[4] = (uint8_t)(lba >> 8);
    cb[5] = (uint8_t)lba;
    cb[7] = (uint8_t)(count >> 8);
    cb[8] = (uint8_t)count;
}

static int ums_read_sectors(struct aura_blkdev *bd, uint64_t lba,
                            uint32_t count, void *buf) {
    uint8_t *dst = (uint8_t *)buf;
    uint32_t done = 0;
    while (done < count) {
        uint32_t n = count - done;
        if (n > UMS_DMA_SECTORS) n = UMS_DMA_SECTORS;
        uint8_t cb[16];
        ums_make_rw_cb(0x28, lba + done, n, cb);   /* READ(10) */
        if (ums_cmd(cb, 10, n * 512, 1 /*IN*/, ums_dma_buf) != 0) return -1;
        memcpy(dst + (size_t)done * 512, ums_dma_buf, (size_t)n * 512);
        done += n;
    }
    return 0;
}

static int ums_write_sectors(struct aura_blkdev *bd, uint64_t lba,
                             uint32_t count, const void *buf) {
    const uint8_t *src = (const uint8_t *)buf;
    uint32_t done = 0;
    while (done < count) {
        uint32_t n = count - done;
        if (n > UMS_DMA_SECTORS) n = UMS_DMA_SECTORS;
        memcpy(ums_dma_buf, src + (size_t)done * 512, (size_t)n * 512);
        uint8_t cb[16];
        ums_make_rw_cb(0x2A, lba + done, n, cb);   /* WRITE(10) */
        if (ums_cmd(cb, 10, n * 512, 0 /*OUT*/, ums_dma_buf) != 0) return -1;
        done += n;
    }
    return 0;
}

/* 后端初始化: 枚举 xHCI 上的 MSC 设备, 取容量, 注册为块设备 ums0。 */
int blk_ums_init(void) {
    if (ums_ready) return 0;
    if (xhci_msc_enumerate() != 0) return -1;

    ums_cbw = page_alloc_contig(4096);
    ums_csw = page_alloc_contig(4096);
    ums_dma_buf = page_alloc_contig(64 * 1024);   /* 数据阶段缓冲(单笔 ≤ 128 扇区) */
    if (!ums_cbw || !ums_csw || !ums_dma_buf) return -1;

    /* SCSI READ CAPACITY(10): 取最后 LBA + 块大小 */
    uint8_t cap[8]; memset(cap, 0, 8);
    uint8_t cb[16]; memset(cb, 0, 16); cb[0] = 0x25;
    int r = ums_cmd(cb, 10, 8, 1 /*IN*/, cap);
    uint32_t blklen = 512;
    if (r == 0) {
        uint32_t last_lba = ((uint32_t)cap[0] << 24) | ((uint32_t)cap[1] << 16) |
                            ((uint32_t)cap[2] << 8) | cap[3];
        blklen = ((uint32_t)cap[4] << 24) | ((uint32_t)cap[5] << 16) |
                 ((uint32_t)cap[6] << 8) | cap[7];
        ums_capacity = (uint64_t)last_lba + 1;
        printk("USB-MSC: 容量 %llu 扇区 (block=%u 字节)\n",
               (unsigned long long)ums_capacity, blklen);
    } else {
        ums_capacity = 0;
        printk("USB-MSC: READ CAPACITY 失败(%d), 容量未知\n", r);
    }

    if (ums_capacity == 0) {
        printk("USB-MSC: 无有效容量, 不注册块设备\n");
        return -1;
    }
    struct aura_blkdev *bd = blk_register("ums0");
    if (!bd) return -1;
    bd->total_sectors = ums_capacity;
    bd->sector_size   = (blklen == 0) ? 512 : blklen;
    bd->read_sectors  = ums_read_sectors;
    bd->write_sectors = ums_write_sectors;
    ums_ready = 1;
    return blk_set_active(bd);
}
