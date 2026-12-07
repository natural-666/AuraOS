/* ============================================================================
 * 媒体/解压.c —— DEFLATE / gzip 解压（自研 RFC1951/1952 实现）
 * 从 服务/软件包管理.c 抽出为应用侧共享模块:
 *   · 媒体/图像解码器.c 的 PNG(IDAT, zlib 流) 需要 inflate_raw
 *   · HHLLQ/Aura浏览器.c 的网页 gzip 解码需要 gzip_decompress
 *   抽出后两者无需依赖 65KB 的软件包管理.c。
 * ==========================================================================*/
#include <stdint.h>
#include <stddef.h>
#include <string.h>

// ==================== GZIP/DEFLATE 解压 ( 自研 RFC1951) ====================
// 纯 C 实现 DEFLATE + gzip 头：支持存储块/固定 Huffman/动态 Huffman。
// 用于解析真实 .deb 的 control.tar.gz / data.tar.gz。

// LZ77 长度/距离表（RFC1951 固定值）
static const uint16_t LEN_BASE[29]  = {3,4,5,6,7,8,9,10,11,13,15,17,19,23,27,31,35,43,51,59,67,83,99,115,131,163,195,227,258};
static const uint8_t  LEN_EXTRA[29] = {0,0,0,0,0,0,0,0,1,1,1,1,2,2,2,2,3,3,3,3,4,4,4,4,5,5,5,5,0};
static const uint16_t DIST_BASE[30]  = {1,2,3,4,5,7,9,13,17,25,33,49,65,97,129,193,257,385,513,769,1025,1537,2049,3073,4097,6145,8193,12289,16385,24577};
static const uint8_t  DIST_EXTRA[30] = {0,0,0,0,1,1,2,2,3,3,4,4,5,5,6,6,7,7,8,8,9,9,10,10,11,11,12,12,13,13};

struct inflate_bits {
    const uint8_t *in;
    size_t in_len;
    size_t bit_pos;                 /* 位游标（LSB-first） */
};

static uint32_t bits_read(struct inflate_bits *b, int n) {
    uint32_t v = 0;
    for (int i = 0; i < n; i++) {
        size_t byte = b->bit_pos >> 3;
        if (byte >= b->in_len) return 0;          /* 防御越界 */
        v |= (uint32_t)((b->in[byte] >> (b->bit_pos & 7)) & 1) << i;
        b->bit_pos++;
    }
    return v;
}

struct huff_table {
    uint16_t counts[16];            /* counts[len] = 码长 len 的符号数 */
    uint16_t offs[16];              /* 码长 len 在 symbols 中的起始下标 */
    uint16_t first_code[16];        /* 码长 len 的首个码字 */
    uint16_t symbols[288];          /* canonical 排列后的符号 */
    int max_len;
};

/* 建表：每码长一个游标，符号按 canonical 顺序（即 symbols 表序）填入 */
static void huff_build_fixed(struct huff_table *h, const uint8_t *lengths, int n) {
    memset(h, 0, sizeof(*h));
    int max = 0;
    for (int i = 0; i < n; i++) {
        if (lengths[i] > 0) { h->counts[lengths[i]]++; if (lengths[i] > max) max = lengths[i]; }
    }
    h->max_len = max;
    uint32_t code = 0;
    for (int len = 1; len <= 15; len++) {
        code = (code + h->counts[len - 1]) << 1;
        h->first_code[len] = (uint16_t)code;
    }
    uint16_t cursor[16];
    uint16_t off = 0;
    for (int len = 1; len <= 15; len++) { h->offs[len] = off; cursor[len] = off; off += h->counts[len]; }
    for (int i = 0; i < n; i++) {
        int len = lengths[i];
        if (len > 0) h->symbols[cursor[len]++] = (uint16_t)i;
    }
}

/* 解码一个符号：逐位累积码字，在码长段内匹配 */
static int huff_decode(struct inflate_bits *b, const struct huff_table *h) {
    uint32_t code = 0;
    for (int len = 1; len <= h->max_len; len++) {
        code = (code << 1) | bits_read(b, 1);
        if (h->counts[len] && code >= h->first_code[len] && code < h->first_code[len] + h->counts[len]) {
            return h->symbols[h->offs[len] + (code - h->first_code[len])];
        }
    }
    return -1;   /* 无效码 */
}

/* 解压单个 DEFLATE 数据流到 out（cap 为容量）。返回 0 成功。 */
static int inflate_stream(const uint8_t *in, size_t in_len, uint8_t *out, size_t out_cap, size_t *out_len) {
    struct inflate_bits b = { in, in_len, 0 };
    size_t o = 0;
    int final = 0;
    while (!final) {
        final = (int)bits_read(&b, 1);
        int btype = (int)bits_read(&b, 2);
        if (btype == 0) {
            /* 存储块：字节对齐 + LEN/NLEN */
            b.bit_pos = (b.bit_pos + 7) & ~(size_t)7;
            size_t pos = b.bit_pos >> 3;
            if (pos + 4 > in_len) return -1;
            uint16_t len = (uint16_t)(in[pos] | (in[pos + 1] << 8));
            uint16_t nlen = (uint16_t)(in[pos + 2] | (in[pos + 3] << 8));
            if ((uint16_t)(len ^ 0xFFFF) != nlen) return -1;
            pos += 4;
            if (pos + len > in_len || o + len > out_cap) return -1;
            memcpy(out + o, in + pos, len);
            o += len;
            b.bit_pos = (pos + len) << 3;
            continue;
        }
        struct huff_table lit, dist;
        if (btype == 1) {
            /* 固定 Huffman：lit 0-143@8,144-255@9,256-279@7,280-287@8；dist 全 5 */
            uint8_t ll[288];
            for (int i = 0; i <= 143; i++) ll[i] = 8;
            for (int i = 144; i <= 255; i++) ll[i] = 9;
            for (int i = 256; i <= 279; i++) ll[i] = 7;
            for (int i = 280; i <= 287; i++) ll[i] = 8;
            huff_build_fixed(&lit, ll, 288);
            uint8_t dd[30];
            for (int i = 0; i < 30; i++) dd[i] = 5;
            huff_build_fixed(&dist, dd, 30);
        } else if (btype == 2) {
            /* 动态 Huffman */
            int hlit = (int)bits_read(&b, 5) + 257;
            int hdist = (int)bits_read(&b, 5) + 1;
            int hclen = (int)bits_read(&b, 4) + 4;
            static const uint8_t CL_ORDER[19] = {16,17,18,0,8,7,9,6,10,5,11,4,12,3,13,2,14,1,15};
            uint8_t clcl[19] = {0};
            for (int i = 0; i < hclen; i++) clcl[CL_ORDER[i]] = (uint8_t)bits_read(&b, 3);
            struct huff_table cltab;
            huff_build_fixed(&cltab, clcl, 19);
            uint8_t lengths[288 + 32];
            int n = 0;
            while (n < hlit + hdist) {
                int sym = huff_decode(&b, &cltab);
                if (sym < 0) return -1;
                if (sym < 16) { lengths[n++] = (uint8_t)sym; }
                else if (sym == 16) {
                    if (n == 0) return -1;
                    int rep = 3 + (int)bits_read(&b, 2);
                    uint8_t prev = lengths[n - 1];
                    while (rep-- && n < hlit + hdist) lengths[n++] = prev;
                } else if (sym == 17) {
                    int rep = 3 + (int)bits_read(&b, 3);
                    while (rep-- && n < hlit + hdist) lengths[n++] = 0;
                } else {
                    int rep = 11 + (int)bits_read(&b, 7);
                    while (rep-- && n < hlit + hdist) lengths[n++] = 0;
                }
            }
            huff_build_fixed(&lit, lengths, hlit);
            huff_build_fixed(&dist, lengths + hlit, hdist);
        } else {
            return -1;   /* 保留类型 3 */
        }
        /* 符号解码循环 */
        for (;;) {
            int sym = huff_decode(&b, &lit);
            if (sym < 0) return -1;
            if (sym < 256) {
                if (o >= out_cap) return -1;
                out[o++] = (uint8_t)sym;
            } else if (sym == 256) {
                break;
            } else {
                int li = sym - 257;
                if (li < 0 || li > 28) return -1;
                int len = LEN_BASE[li] + (int)bits_read(&b, LEN_EXTRA[li]);
                int dsym = huff_decode(&b, &dist);
                if (dsym < 0 || dsym > 29) return -1;
                int d = DIST_BASE[dsym] + (int)bits_read(&b, DIST_EXTRA[dsym]);
                if (d > o) return -1;                 /* 距离超过已输出 */
                if (o + len > out_cap) return -1;
                for (int k = 0; k < len; k++) {
                    out[o] = out[o - d];              /* 逐字节（重叠复制安全） */
                    o++;
                }
            }
        }
    }
    *out_len = o;
    return 0;
}

/* gzip 解压（RFC1952）：解析头部后调 inflate_stream。返回 0 成功。 */
int gzip_decompress(const uint8_t *src, size_t src_size, uint8_t *dst, size_t dst_cap, size_t *dst_len) {
    if (!src || src_size < 10 || src[0] != 0x1F || src[1] != 0x8B) return -1;
    if (src[2] != 8) return -1;                        /* CM=deflate */
    size_t p = 10;
    uint8_t flg = src[3];
    if (flg & 0x04) { if (p + 2 > src_size) return -1; p += 2 + (src[p] | (src[p + 1] << 8)); }
    if (flg & 0x08) { while (p < src_size && src[p]) p++; p++; }
    if (flg & 0x10) { while (p < src_size && src[p]) p++; p++; }
    if (flg & 0x02) p += 2;
    if (p >= src_size) return -1;
    return inflate_stream(src + p, src_size - p, dst, dst_cap, dst_len);
}

/* 裸 DEFLATE 解压（无 gzip/zlib 头），供 PNG 的 IDAT（zlib 流跳过 2 字节头）复用。
 * 返回 0 成功。 */
int inflate_raw(const uint8_t *in, size_t in_len, uint8_t *out, size_t out_cap, size_t *out_len) {
    if (!in || in_len == 0) return -1;
    return inflate_stream(in, in_len, out, out_cap, out_len);
}
