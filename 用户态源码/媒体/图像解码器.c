/* ============================================================================
 * 图像解码器.c —— 自研最小图像解码器（不依赖任何外部库）
 *
 * 支持格式：
 *   - PNG：8bit、非隔行、颜色类型 2(RGB)/6(RGBA)/0(灰度)/4(灰度+Alpha)
 *          （IDAT 用 zlib 封装，本解码器复用内核的 inflate_raw 做 DEFLATE）
 *   - BMP：24bit / 32bit、自下而上存储
 *
 * 解码结果统一为 Bitmap：像素格式 0xAARRGGBB（与窗口管理模块 gc_draw_bitmap 一致）。
 * 调用方负责 kfree(bmp->data) 与 kfree(bmp)。
 *
 * 严禁复制/参考任何第三方图像库源码；以下算法均为自研实现。
 * ========================================================================== */

#include "Aura内核唯一总契约头.h"   /* kmalloc/kfree/GFP_KERNEL/inflate_raw/img_decode */
#include <stdint.h>
#include <string.h>

/* Bitmap 与窗口管理模块/gc_draw_bitmap 的内存布局保持一致：
 * 像素为 0xAARRGGBB（a<<24|r<<16|g<<8|b），pitch 为每行字节数。 */
typedef struct Bitmap {
    uint32_t width;
    uint32_t height;
    int32_t  pitch;     /* 每行字节数（= width*4 对于 32bit） */
    uint8_t  bpp;
    uint32_t *data;
} Bitmap;

/* ---------- 工具：大端读取 ---------- */
static uint32_t rd32(const uint8_t *p) {
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) |
           ((uint32_t)p[2] << 8)  |  (uint32_t)p[3];
}
static uint16_t rd16(const uint8_t *p) {
    return (uint16_t)(((uint16_t)p[0]) | ((uint16_t)p[1] << 8));
}

/* 把 RGB(A) 像素写为 0xAARRGGBB */
static inline uint32_t px(uint8_t r, uint8_t g, uint8_t b, uint8_t a) {
    return ((uint32_t)a << 24) | ((uint32_t)r << 16) | ((uint32_t)g << 8) | b;
}

/* ---------- Paeth 预测器（PNG 滤波器） ---------- */
static int paeth(int a, int b, int c) {
    int p = a + b - c;
    int pa = p > a ? p - a : a - p;
    int pb = p > b ? p - b : b - p;
    int pc = p > c ? p - c : c - p;
    if (pa <= pb && pa <= pc) return a;
    if (pb <= pc) return b;
    return c;
}

/* ---------- PNG 解码 ---------- */
static Bitmap *decode_png(const uint8_t *buf, size_t len) {
    /* 签名校验 */
    const uint8_t sig[8] = {0x89,0x50,0x4E,0x47,0x0D,0x0A,0x1A,0x0A};
    if (len < 33 || memcmp(buf, sig, 8) != 0) return NULL;

    uint32_t width = 0, height = 0;
    uint8_t bit_depth = 0, color_type = 0;
    size_t idat_off = 0, idat_total = 0;
    int found_ihdr = 0;

    /* 遍历 chunk（首个 chunk 从偏移 8 开始） */
    size_t pos = 8;
    while (pos + 8 <= len) {
        uint32_t clen = rd32(buf + pos);
        const uint8_t *ctype = buf + pos + 4;
        const uint8_t *cdata = buf + pos + 8;
        if (pos + 12 + clen > len) break;

        if (memcmp(ctype, "IHDR", 4) == 0 && clen >= 13) {
            width      = rd32(cdata);
            height     = rd32(cdata + 4);
            bit_depth  = cdata[8];
            color_type = cdata[9];
            found_ihdr = 1;
        } else if (memcmp(ctype, "IDAT", 4) == 0) {
            idat_total += clen;
        } else if (memcmp(ctype, "IEND", 4) == 0) {
            break;
        }
        pos += 12 + clen;
    }
    if (!found_ihdr || width == 0 || height == 0 || bit_depth != 8) return NULL;
    if (color_type != 0 && color_type != 2 && color_type != 4 && color_type != 6) return NULL;

    /* 再次遍历，拼接所有 IDAT */
    uint8_t *zbuf = (uint8_t *)kmalloc(idat_total, GFP_KERNEL);
    if (!zbuf) return NULL;
    idat_off = 0;
    pos = 8;
    while (pos + 8 <= len) {
        uint32_t clen = rd32(buf + pos);
        const uint8_t *ctype = buf + pos + 4;
        const uint8_t *cdata = buf + pos + 8;
        if (pos + 12 + clen > len) break;
        if (memcmp(ctype, "IDAT", 4) == 0) {
            memcpy(zbuf + idat_off, cdata, clen);
            idat_off += clen;
        } else if (memcmp(ctype, "IEND", 4) == 0) break;
        pos += 12 + clen;
    }

    /* 解压：zlib 流前 2 字节为 zlib 头，之后才是原始 DEFLATE */
    int channels = (color_type == 0) ? 1 : (color_type == 2) ? 3 :
                   (color_type == 4) ? 2 : 4;
    size_t raw_stride = width * channels;
    size_t raw_size = (raw_stride + 1) * height;   /* 每行 1 字节 filter + 数据 */
    uint8_t *raw = (uint8_t *)kmalloc(raw_size, GFP_KERNEL);
    if (!raw) { kfree(zbuf); return NULL; }
    size_t out_len = 0;
    int ir = inflate_raw(zbuf + 2, idat_total - 2, raw, raw_size, &out_len);
    kfree(zbuf);
    if (ir != 0 || out_len < raw_size) { kfree(raw); return NULL; }

    /* 反滤波 + 转 RGBA */
    Bitmap *bmp = (Bitmap *)kmalloc(sizeof(Bitmap), GFP_KERNEL);
    if (!bmp) { kfree(raw); return NULL; }
    bmp->width  = width;
    bmp->height = height;
    bmp->pitch  = (int32_t)(width * 4);
    bmp->bpp    = 32;
    bmp->data   = (uint32_t *)kmalloc((size_t)width * height * 4, GFP_KERNEL);
    if (!bmp->data) { kfree(bmp); kfree(raw); return NULL; }

    uint8_t *prev = (uint8_t *)kmalloc(raw_stride, GFP_KERNEL);
    uint8_t *cur  = (uint8_t *)kmalloc(raw_stride, GFP_KERNEL);
    if (!prev || !cur) {
        if (prev) kfree(prev);
        if (cur) kfree(cur);
        kfree(bmp->data); kfree(bmp); kfree(raw); return NULL;
    }
    memset(prev, 0, raw_stride);

    size_t rp = 0;
    for (uint32_t y = 0; y < height; y++) {
        uint8_t ft = raw[rp++];
        for (size_t i = 0; i < raw_stride; i++) cur[i] = raw[rp++];

        for (size_t i = 0; i < raw_stride; i++) {
            int a = (i >= (size_t)channels) ? cur[i - channels] : 0;
            int b = prev[i];
            int c = (i >= (size_t)channels) ? prev[i - channels] : 0;
            int v;
            switch (ft) {
                case 0: v = cur[i]; break;
                case 1: v = cur[i] + a; break;
                case 2: v = cur[i] + b; break;
                case 3: v = cur[i] + ((a + b) >> 1); break;
                case 4: v = cur[i] + paeth(a, b, c); break;
                default: v = cur[i]; break;
            }
            cur[i] = (uint8_t)(v & 0xFF);
        }

        uint32_t *dst = bmp->data + (size_t)y * width;
        for (uint32_t x = 0; x < width; x++) {
            uint8_t r, g, b, al = 255;
            const uint8_t *p = cur + (size_t)x * channels;
            if (color_type == 0)      { r = g = b = p[0]; }
            else if (color_type == 2) { r = p[0]; g = p[1]; b = p[2]; }
            else if (color_type == 4) { r = g = b = p[0]; al = p[1]; }
            else                      { r = p[0]; g = p[1]; b = p[2]; al = p[3]; }
            dst[x] = px(r, g, b, al);
        }
        memcpy(prev, cur, raw_stride);
    }

    kfree(prev);
    kfree(cur);
    kfree(raw);
    return bmp;
}

/* ---------- BMP 解码（24/32bit，自下而上） ---------- */
static Bitmap *decode_bmp(const uint8_t *buf, size_t len) {
    if (len < 54) return NULL;
    if (buf[0] != 'B' || buf[1] != 'M') return NULL;
    uint32_t data_off = rd32(buf + 10);
    uint32_t w = rd32(buf + 18);
    uint32_t h = (uint32_t)(int32_t)rd32(buf + 22);
    uint16_t bpp = rd16(buf + 28);
    if (bpp != 24 && bpp != 32) return NULL;
    if (w == 0 || h == 0 || w > 8192 || h > 8192) return NULL;

    int32_t hh = (int32_t)h;          /* 可能为负（自上而下），这里按常规自下而上处理 */
    int neg = (hh < 0);
    uint32_t H = neg ? (uint32_t)(-hh) : (uint32_t)hh;

    uint32_t bytespp = bpp / 8;
    uint32_t row_bytes = (w * bytespp + 3) & ~3u;   /* 4 字节对齐 */

    Bitmap *bmp = (Bitmap *)kmalloc(sizeof(Bitmap), GFP_KERNEL);
    if (!bmp) return NULL;
    bmp->width  = w;
    bmp->height = H;
    bmp->pitch  = (int32_t)(w * 4);
    bmp->bpp    = 32;
    bmp->data   = (uint32_t *)kmalloc((size_t)w * H * 4, GFP_KERNEL);
    if (!bmp->data) { kfree(bmp); return NULL; }

    for (uint32_t y = 0; y < H; y++) {
        uint32_t src_row = neg ? y : (H - 1 - y);
        const uint8_t *row = buf + data_off + (size_t)src_row * row_bytes;
        uint32_t *dst = bmp->data + (size_t)y * w;
        for (uint32_t x = 0; x < w; x++) {
            const uint8_t *p = row + (size_t)x * bytespp;
            uint8_t r = p[2], g = p[1], b = p[0];
            uint8_t a = (bytespp == 4) ? p[3] : 255;
            dst[x] = px(r, g, b, a);
        }
    }
    return bmp;
}

/* ---------- 对外统一入口 ---------- */
Bitmap *img_decode(const uint8_t *buf, size_t len) {
    if (!buf || len < 8) return NULL;
    if (buf[0] == 0x89 && buf[1] == 'P' && buf[2] == 'N' && buf[3] == 'G')
        return decode_png(buf, len);
    if (buf[0] == 'B' && buf[1] == 'M')
        return decode_bmp(buf, len);
    return NULL;
}
