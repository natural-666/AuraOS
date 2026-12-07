// ============================================================================
// 视频解码器 v1.0  —— AuraOS 多媒体解码服务
//   Part 1: baseline JPEG 解码器（纯 C，自研）
//     · SOI/APPn/DQT/SOF0/DHT/SOS/EOI 标记流解析
//     · 规范 Huffman 解码（逐长度累积码匹配，zlib 风格）
//     · 反 zigzag + 反量化 + 浮点 2D IDCT（行列分解）
//     · YCbCr→RGB（整数系数 + 最近邻上采样，支持 4:4:4/4:2:2/4:2:0/4:1:1）
//     · 输出 32bpp ARGB（0xFFRRGGBB）
//   Part 2: MJPEG AVI 容器解析（RIFF hdrl/movi，'00dc' 帧块）
//   供：Aura浏览器（图片渲染）/ 视频播放器（逐帧解码播放）
// ============================================================================

#include <stdint.h>
#include <stdbool.h>
#include <string.h>
#include "Aura内核唯一总契约头.h"

/* ==================== 常量与表 ==================== */

/* 标准 zigzag 序 → 自然序 */
static const uint8_t zigzag[64] = {
     0,  1,  8, 16,  9,  2,  3, 10,
    17, 24, 32, 25, 18, 11,  4,  5,
    12, 19, 26, 33, 40, 48, 41, 34,
    27, 20, 13,  6,  7, 14, 21, 28,
    35, 42, 49, 56, 57, 50, 43, 36,
    29, 22, 15, 23, 30, 37, 44, 51,
    58, 59, 52, 45, 38, 31, 39, 46,
    53, 60, 61, 54, 47, 55, 62, 63
};

/* IDCT 定点余弦表：IDCT_COS[u][x] = round(cos((2x+1)*u*pi/16) * 2^14)
   （按 IDCT 定义式逐项算出的常量表，无需运行时三角函数）
   用户态适配：原实现用 float 做 IDCT，而应用侧为规避 SIMD 崩溃
   (历史 "非syscall #GP/#UD") 全局禁用 SIMD/SIMD 浮点(-mno-sse -msoft-float)，
   float 版本在该参数下无法编译("SSE register return with SSE disabled")。
   改为 2^14 定标的整数 IDCT：单点误差 < 0.5/16384，远小于 1 个灰度级，
   全程整数指令，与应用侧策略一致。 */
static const int16_t IDCT_COS[8][8] = {
    /* u=0 */ { 16384,  16384,  16384,  16384,  16384,  16384,  16384,  16384 },
    /* u=1 */ { 16069,  13623,   9102,   3196,  -3196,  -9102, -13623, -16069 },
    /* u=2 */ { 15137,   6270,  -6270, -15137, -15137,  -6270,   6270,  15137 },
    /* u=3 */ { 13623,  -3196, -16069,  -9102,   9102,  16069,   3196, -13623 },
    /* u=4 */ { 11585, -11585, -11585,  11585,  11585, -11585, -11585,  11585 },
    /* u=5 */ {  9102, -16069,   3196,  13623, -13623,  -3196,  16069,  -9102 },
    /* u=6 */ {  6270, -15137,  15137,  -6270,  -6270,  15137, -15137,   6270 },
    /* u=7 */ {  3196,  -9102,  13623, -16069,  16069, -13623,   9102,  -3196 },
};
#define IDCT_COS0 11585   /* u=0 的 1/sqrt(2) 因子 * 2^14 */

/* ==================== JPEG 解码状态 ==================== */

#define J_MAX_COMP   4
#define J_MAX_QTABLE 4
#define J_MAX_HUFF   4

typedef struct {
    uint8_t count[17];       /* 各码长符号数（1..16，0 未用） */
    uint8_t symbol[256];     /* 按码长顺序排列的符号表 */
    uint32_t min_code[17];   /* 各码长起始码 */
    int      offset[17];     /* symbol 表中该码长起始下标 */
    bool     present;
} JpegHuff;

typedef struct {
    uint8_t id, hv, tq;      /* 分量：ID / 采样(高4=h,低4=v) / 量化表 */
    uint8_t td, ta;          /* SOS：DC 表 / AC 表 */
    int     h, v;
} JpegComp;

typedef struct {
    const uint8_t *data;
    uint32_t size;
    uint32_t pos;            /* 数据流游标（标记扫描） */

    /* 帧参数 */
    int width, height, ncomp;
    JpegComp comps[J_MAX_COMP];
    uint16_t qtable[J_MAX_QTABLE][64];
    JpegHuff huff_dc[J_MAX_HUFF], huff_ac[J_MAX_HUFF];

    /* MCU 布局 */
    int mcu_w, mcu_h;        /* 单个 MCU 像素尺寸 */
    int mcus_x, mcus_y;

    /* 位读取（SOS 数据流） */
    uint32_t bit_buf;
    int      bit_cnt;
    bool     eof;

    /* 分量缓冲（全图，按采样分辨率） */
    int16_t  *comp_buf[J_MAX_COMP];
    int      comp_w[J_MAX_COMP], comp_h[J_MAX_COMP];
} JpegDec;

/* 读一个字节（标记扫描阶段） */
static int j_byte(JpegDec *j) {
    if (j->pos >= j->size) { j->eof = true; return -1; }
    return j->data[j->pos++];
}

/* 读 16 位大端 */
static int j_word(JpegDec *j) {
    int a = j_byte(j), b = j_byte(j);
    if (a < 0 || b < 0) return -1;
    return (a << 8) | b;
}

/* 读量化表 DQT */
static int j_dqt(JpegDec *j) {
    int len = j_word(j); if (len < 0) return -1;
    int end = (int)j->pos + len - 2;
    while ((int)j->pos < end) {
        int pq_tq = j_byte(j); if (pq_tq < 0) return -1;
        int tq = pq_tq & 0x0F;
        if (tq >= J_MAX_QTABLE) return -1;
        int pq = (pq_tq >> 4) & 0x0F;
        if (pq > 1) return -1;
        for (int i = 0; i < 64; i++) {
            int v;
            if (pq == 0) v = j_byte(j);
            else { v = j_word(j); }
            if (v < 0) return -1;
            j->qtable[tq][i] = (uint16_t)v;
        }
    }
    return 0;
}

/* 读 Huffman 表 DHT */
static int j_dht(JpegDec *j, JpegHuff *dc, JpegHuff *ac) {
    int len = j_word(j); if (len < 0) return -1;
    int end = (int)j->pos + len - 2;
    while ((int)j->pos < end) {
        int tc_th = j_byte(j); if (tc_th < 0) return -1;
        int tc = (tc_th >> 4) & 0x0F, th = tc_th & 0x0F;
        if (th >= J_MAX_HUFF) return -1;
        JpegHuff *h = (tc == 0) ? &dc[th] : &ac[th];
        memset(h, 0, sizeof(*h));
        h->present = true;
        int total = 0;
        for (int i = 1; i <= 16; i++) {
            int c = j_byte(j); if (c < 0) return -1;
            h->count[i] = (uint8_t)c;
            total += c;
        }
        if (total > 256) return -1;
        for (int i = 0; i < total; i++) {
            int s = j_byte(j); if (s < 0) return -1;
            h->symbol[i] = (uint8_t)s;
        }
        /* 构建规范 Huffman 解码表 */
        uint32_t code = 0;
        int off = 0;
        for (int l = 1; l <= 16; l++) {
            h->min_code[l] = code;
            h->offset[l] = off;
            code = (code + h->count[l]) << 1;
            off += h->count[l];
        }
    }
    return 0;
}

/* 读帧头 SOF0 */
static int j_sof0(JpegDec *j) {
    int len = j_word(j); if (len < 0) return -1;
    int prec = j_byte(j); if (prec < 0 || prec != 8) return -1;
    j->height = j_word(j);
    j->width = j_word(j);
    j->ncomp = j_byte(j);
    if (j->height <= 0 || j->width <= 0 || j->ncomp <= 0 || j->ncomp > J_MAX_COMP) return -1;
    for (int i = 0; i < j->ncomp; i++) {
        int id = j_byte(j); if (id < 0) return -1;
        int hv = j_byte(j); if (hv < 0) return -1;
        int tq = j_byte(j); if (tq < 0 || tq >= J_MAX_QTABLE) return -1;
        JpegComp *c = &j->comps[i];
        c->id = (uint8_t)id;
        c->hv = (uint8_t)hv;
        c->tq = (uint8_t)tq;
        c->h = (hv >> 4) & 0x0F;
        c->v = hv & 0x0F;
        if (c->h < 1 || c->h > 4 || c->v < 1 || c->v > 4) return -1;
    }
    /* MCU 尺寸 = max 采样 × 8 */
    int mh = 1, mv = 1;
    for (int i = 0; i < j->ncomp; i++) {
        if (j->comps[i].h > mh) mh = j->comps[i].h;
        if (j->comps[i].v > mv) mv = j->comps[i].v;
    }
    j->mcu_w = mh * 8;
    j->mcu_h = mv * 8;
    j->mcus_x = (j->width + j->mcu_w - 1) / j->mcu_w;
    j->mcus_y = (j->height + j->mcu_h - 1) / j->mcu_h;
    return 0;
}

/* 读扫描头 SOS */
static int j_sos(JpegDec *j) {
    int len = j_word(j); if (len < 0) return -1;
    int ns = j_byte(j); if (ns < 0 || ns != j->ncomp) return -1;
    for (int i = 0; i < ns; i++) {
        int id = j_byte(j); if (id < 0) return -1;
        int tdta = j_byte(j); if (tdta < 0) return -1;
        for (int k = 0; k < j->ncomp; k++) {
            if (j->comps[k].id == (uint8_t)id) {
                j->comps[k].td = (uint8_t)((tdta >> 4) & 0x0F);
                j->comps[k].ta = (uint8_t)(tdta & 0x0F);
                break;
            }
        }
    }
    /* 忽略 Ss/Se/Ah/Al（baseline 应为 0/63/0/0） */
    j_byte(j); j_byte(j); j_byte(j);
    return 0;
}

/* ==================== 位读取（SOS 数据流） ==================== */

static int j_fill(JpegDec *j) {
    if (j->pos >= j->size) { j->eof = true; return -1; }
    int b = j->data[j->pos++];
    if (b == 0xFF) {
        /* 填充字节：0xFF00 → 数据 0xFF；0xFFD9(EOI) → 结束 */
        if (j->pos >= j->size) { j->eof = true; return -1; }
        int b2 = j->data[j->pos++];
        if (b2 == 0x00) return 0xFF;
        if (b2 == 0xD9) { j->eof = true; return -1; }
        return b2;   /* 其他标记字节（罕见），按数据继续 */
    }
    return b;
}

static int j_bit(JpegDec *j) {
    if (j->bit_cnt == 0) {
        int b = j_fill(j);
        if (b < 0) return -1;
        j->bit_buf = (uint32_t)b;
        j->bit_cnt = 8;
    }
    j->bit_cnt--;
    return (int)((j->bit_buf >> j->bit_cnt) & 1);
}

/* 读 n 位（1..16） */
static int j_bits(JpegDec *j, int n) {
    int v = 0;
    for (int i = 0; i < n; i++) {
        int b = j_bit(j);
        if (b < 0) return -1;
        v = (v << 1) | b;
    }
    return v;
}

/* Huffman 解码一个符号 */
static int j_huff_sym(JpegDec *j, JpegHuff *h) {
    uint32_t code = 0;
    for (int len = 1; len <= 16; len++) {
        int b = j_bit(j);
        if (b < 0) return -1;
        code = (code << 1) | (uint32_t)b;
        if (h->count[len] && code - h->min_code[len] < h->count[len])
            return h->symbol[h->offset[len] + (int)(code - h->min_code[len])];
    }
    return -1;   /* 非法码 */
}

/* 接收扩展位：值 = 前导 1 位 + 其余位（差分幅值） */
static int j_receive_extend(JpegDec *j, int ssss) {
    if (ssss == 0) return 0;
    int v = j_bits(j, ssss);
    if (v < 0) return -1;
    if (v < (1 << (ssss - 1))) v -= (1 << ssss) - 1;
    return v;
}

/* ==================== IDCT ==================== */

/* 8x8 定点 2D IDCT（行列分解），输入为已反 zigzag+反量化的整数系数块。
   缩放推导：每趟 1D 变换把实数结果放大 2^14 倍，两趟后原始和 S 定标 2^28；
   IDCT 定义式真值 f = S/4（1/4 因子），故最终 (S + 2^15) >> 16 即得
   0..255 量纲的像素值（未加 +128 电平偏置，与调用方约定一致）。 */
static void j_idct(const int32_t *in, int32_t *out) {
    int64_t tmp[64];          /* 中间量用 64 位: 异常/极端系数下不会窄化溢出 */
    /* 第一趟：按行（u 为行内频率），u=0 用 1/sqrt(2) 因子 */
    for (int y = 0; y < 8; y++) {
        for (int x = 0; x < 8; x++) {
            int64_t s = (int64_t)in[y * 8] * IDCT_COS0;
            for (int u = 1; u < 8; u++)
                s += (int64_t)in[y * 8 + u] * IDCT_COS[u][x];
            tmp[y * 8 + x] = (s + 8192) >> 14;
        }
    }
    /* 第二趟：按列（v 为列内频率），含 1/4 因子的等价 >>16；
       末值钳到 ±32767（正常码流远不会触及, 仅防异常系数外扩） */
    for (int y = 0; y < 8; y++) {
        for (int x = 0; x < 8; x++) {
            int64_t s = tmp[x] * IDCT_COS0;
            for (int v = 1; v < 8; v++)
                s += tmp[v * 8 + x] * IDCT_COS[v][y];
            int64_t f = (s + 32768) >> 16;
            if (f > 32767) f = 32767;
            else if (f < -32768) f = -32768;
            out[y * 8 + x] = (int32_t)f;
        }
    }
}

/* ==================== 解码一个 8x8 块 ==================== */

static int j_decode_block(JpegDec *j, JpegComp *c, int *prev_dc, int32_t *out) {
    JpegHuff *dc = &j->huff_dc[c->td];
    JpegHuff *ac = &j->huff_ac[c->ta];
    int coef[64];
    memset(coef, 0, sizeof(coef));

    /* DC 差分 */
    int s = j_huff_sym(j, dc);
    if (s < 0) return -1;
    int diff = j_receive_extend(j, s);
    if (diff < -65535 || diff > 65535) return -1;
    *prev_dc += diff;
    coef[0] = *prev_dc;

    /* AC 系数 */
    int idx = 1;
    while (idx < 64) {
        int rs = j_huff_sym(j, ac);
        if (rs < 0) return -1;
        if (rs == 0x00) break;               /* EOB */
        int r = (rs >> 4) & 0x0F;
        int ssss = rs & 0x0F;
        if (ssss == 0) return -1;            /* ZRL 需 r=15（已在上面判断） */
        idx += r;
        if (idx >= 64) return -1;
        int v = j_receive_extend(j, ssss);
        if (v < -32767 || v > 32767) return -1;
        coef[idx] = v;
        idx++;
    }

    /* 反 zigzag + 反量化（整数, 极端值饱和）+ 定点 IDCT */
    int32_t iblk[64];
    const uint16_t *qt = j->qtable[c->tq];
    for (int i = 0; i < 64; i++) {
        int64_t prod = (int64_t)coef[i] * (int)qt[i];
        if (prod >  2147483647LL) prod =  2147483647LL;
        if (prod < -2147483647LL) prod = -2147483647LL;
        iblk[zigzag[i]] = (int32_t)prod;
    }
    j_idct(iblk, out);
    return 0;
}

/* ==================== 主解码入口 ==================== */

/* 解码 JPEG → ARGB 缓冲（调用方负责 kfree；返回 0 成功） */
int jpeg_decode(const uint8_t *data, uint32_t size, uint32_t **out, int *out_w, int *out_h) {
    if (!data || size < 4 || !out || !out_w || !out_h) return -1;
    JpegDec j;
    memset(&j, 0, sizeof(j));
    j.data = data;
    j.size = size;

    /* 余弦表已改为编译期定点常量表(IDCT_COS)，无需运行时预计算 */

    /* 标记扫描 */
    int expect_sof = 1;
    int have_sof = 0, have_sos = 0;
    while (!j.eof && (int)j.pos < (int)j.size) {
        int b = j_byte(&j);
        if (b != 0xFF) continue;             /* 填充/数据，跳过 */
        int m = j_byte(&j);
        if (m == -1) break;
        if (m == 0xFF) continue;             /* 连续 FF */
        switch (m) {
            case 0xD8: break;                /* SOI */
            case 0xD9: goto done_scan;       /* EOI */
            case 0xDB: if (j_dqt(&j) != 0) { printk("JPEG: DQT 失败 @pos=%u\n", j.pos); return -1; } break;
            case 0xC0:                       /* SOF0 baseline */
                if (j_sof0(&j) != 0) { printk("JPEG: SOF0 失败\n"); return -1; }
                have_sof = 1;
                break;
            case 0xC4: if (j_dht(&j, j.huff_dc, j.huff_ac) != 0) { printk("JPEG: DHT 失败\n"); return -1; } break;
            case 0xDA:                       /* SOS */
                if (!have_sof) { printk("JPEG: SOS 出现在 SOF 之前\n"); return -1; }
                if (j_sos(&j) != 0) { printk("JPEG: SOS 头失败\n"); return -1; }
                have_sos = 1;
                goto start_scan;
            default:
                /* APPn/COM/DRI 等：跳过长度 */
                { int l = j_word(&j); if (l < 2) { printk("JPEG: 标记 0x%02X 长度无效\n", m); return -1; } j.pos += (uint32_t)(l - 2); }
                break;
        }
        (void)expect_sof;
    }
done_scan:
    if (!have_sos) { printk("JPEG: 未找到 SOS\n"); return -1; }
    goto after_scan;
start_scan:
    /* ============ 熵编码数据扫描 ============ */
    {
        /* 分配分量缓冲 */
        for (int i = 0; i < j.ncomp; i++) {
            JpegComp *c = &j.comps[i];
            j.comp_w[i] = j.mcus_x * c->h * 8;
            j.comp_h[i] = j.mcus_y * c->v * 8;
            j.comp_buf[i] = (int16_t *)kmalloc((size_t)j.comp_w[i] * j.comp_h[i] * 2, GFP_KERNEL);
            if (!j.comp_buf[i]) {
                for (int k = 0; k < i; k++) kfree(j.comp_buf[k]);
                return -1;
            }
            /* : 分量缓冲初始化为中性值 128（灰度）——熵解码中途失败或提前
               结束时, 未写入的 8x8 块原先是 kmalloc 的堆垃圾(表现为随机大色块)。
               分量缓冲存的是"电平偏置后"的样值(Y 直用, Cb/Cr 减 128), 故 128 为中性。 */
            for (size_t k = 0; k < (size_t)j.comp_w[i] * j.comp_h[i]; k++)
                j.comp_buf[i][k] = 128;
        }
        /* 逐 MCU 解码 */
        int prev_dc[J_MAX_COMP] = {0};
        int total_mcus = j.mcus_x * j.mcus_y;
        int fail_count = 0;
        for (int mcu = 0; mcu < total_mcus && !j.eof; mcu++) {
            int mx = mcu % j.mcus_x, my = mcu / j.mcus_x;
            for (int ci = 0; ci < j.ncomp; ci++) {
                JpegComp *c = &j.comps[ci];
                for (int v = 0; v < c->v; v++) {
                    for (int h = 0; h < c->h; h++) {
                        int bx = mx * c->h + h, by = my * c->v + v;
                        int32_t block[64];
                        int r = j_decode_block(&j, c, &prev_dc[ci], block);
                        if (r != 0) {
                            fail_count++;
                            if (fail_count > 100) goto scan_done;
                            memset(block, 0, sizeof(block));
                        }
                        /* 写入分量缓冲 */
                        int16_t *dst = j.comp_buf[ci] + (size_t)by * 8 * j.mcus_x * c->h + bx * 8;
                        int bw = j.mcus_x * c->h;
                        for (int yy = 0; yy < 8; yy++)
                            for (int xx = 0; xx < 8; xx++) {
                                int vv = block[yy * 8 + xx] + 128;   /* +128 电平偏置 */
                                if (vv < 0) vv = 0;
                                else if (vv > 255) vv = 255;
                                dst[yy * bw + xx] = (int16_t)vv;
                            }
                    }
                }
            }
        }
scan_done:
        /* 等待 EOI（或直接结束） */
        while (!j.eof && j.bit_cnt > 0) j_bit(&j);
    }
after_scan:
    /* ============ 组装 ARGB ============ */
    {
        int W = j.width, H = j.height;
        if (W <= 0 || H <= 0 || W > 4096 || H > 4096) return -1;
        uint32_t *argb = (uint32_t *)kmalloc((size_t)W * H * 4, GFP_KERNEL);
        if (!argb) return -1;
        /* 找 Y/Cb/Cr（Y 通常第一个分量） */
        const int16_t *Y = j.comp_buf[0];
        const int16_t *Cb = (j.ncomp >= 3) ? j.comp_buf[1] : j.comp_buf[0];
        const int16_t *Cr = (j.ncomp >= 3) ? j.comp_buf[2] : j.comp_buf[0];
        int yw = j.comp_w[0], yh = j.comp_h[0];
        int cbw = j.comp_w[j.ncomp >= 3 ? 1 : 0], cbh = j.comp_h[j.ncomp >= 3 ? 1 : 0];
        int crw = j.comp_w[j.ncomp >= 3 ? 2 : 0], crh = j.comp_h[j.ncomp >= 3 ? 2 : 0];
        int sx = (cbw << 16) / (yw ? yw : 1);
        int sy = (cbh << 16) / (yh ? yh : 1);
        int sxr = (crw << 16) / (yw ? yw : 1);
        int syr = (crh << 16) / (yh ? yh : 1);
        for (int y = 0; y < H; y++) {
            int yq = (y >= yh) ? yh - 1 : y;
            int cb_y = ((y * sy) >> 16); if (cb_y >= cbh) cb_y = cbh - 1;
            int cr_y = ((y * syr) >> 16); if (cr_y >= crh) cr_y = crh - 1;
            uint32_t *row = argb + (size_t)y * W;
            for (int x = 0; x < W; x++) {
                int xq = (x >= yw) ? yw - 1 : x;
                int cb_x = ((x * sx) >> 16); if (cb_x >= cbw) cb_x = cbw - 1;
                int cr_x = ((x * sxr) >> 16); if (cr_x >= crw) cr_x = crw - 1;
                int Yv = Y[(size_t)yq * yw + xq];
                int Cbv = Cb[(size_t)cb_y * cbw + cb_x] - 128;
                int Crv = Cr[(size_t)cr_y * crw + cr_x] - 128;
                int r = Yv + ((91881 * Crv) >> 16);
                int g = Yv - ((22554 * Cbv) >> 16) - ((46802 * Crv) >> 16);
                int b = Yv + ((116130 * Cbv) >> 16);
                if (r < 0) r = 0; else if (r > 255) r = 255;
                if (g < 0) g = 0; else if (g > 255) g = 255;
                if (b < 0) b = 0; else if (b > 255) b = 255;
                row[x] = 0xFF000000u | ((uint32_t)r << 16) | ((uint32_t)g << 8) | (uint32_t)b;
            }
        }
        for (int i = 0; i < j.ncomp; i++) if (j.comp_buf[i]) kfree(j.comp_buf[i]);
        *out = argb;
        *out_w = W;
        *out_h = H;
        return 0;
    }
}

/* ==================== MJPEG AVI 容器解析 ==================== */
/* AviInfo / AVI_MAX_FRAMES / 对外接口声明见 媒体/视频解码器.h
   (抽出, 供 媒体部署.c、视频播放器、浏览器共用同一布局) */

#include "视频解码器.h"

static uint32_t a_fourcc(const uint8_t *p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

/* 解析 AVI（MJPEG）：返回 0 成功 */
int avi_open(const uint8_t *data, uint32_t size, AviInfo *avi) {
    if (!data || size < 200 || !avi) return -1;
    memset(avi, 0, sizeof(*avi));
    avi->data = (uint8_t *)data;
    avi->size = size;
    avi->fps_num = 10; avi->fps_den = 1;

    uint32_t pos = 0;
    if (a_fourcc(data) != 0x46464952u) { printk("AVI: 魔数非 RIFF\n"); return -1; }        /* "RIFF" */
    uint32_t riff_size = (uint32_t)data[4] | ((uint32_t)data[5] << 8) |
                         ((uint32_t)data[6] << 16) | ((uint32_t)data[7] << 24);
    if (a_fourcc(data + 8) != 0x20495641u) { printk("AVI: 格式非 AVI\n"); return -1; }      /* "AVI " */
    (void)riff_size;
    pos = 12;

    /* 扫描顶层块：找 hdrl 与 movi */
    uint32_t movi_off = 0, movi_end = size;
    while (pos + 8 <= size) {
        uint32_t four = a_fourcc(data + pos);
        uint32_t len = (uint32_t)data[pos + 4] | ((uint32_t)data[pos + 5] << 8) |
                       ((uint32_t)data[pos + 6] << 16) | ((uint32_t)data[pos + 7] << 24);
        if (four == 0x5453494Cu) {                 /* "LIST" */
            uint32_t ltype = a_fourcc(data + pos + 8);
            if (ltype == 0x6C726468u) {            /* "hdrl" */
                uint32_t p = pos + 12;
                uint32_t lend = pos + 8 + len;
                while (p + 8 <= lend) {
                    uint32_t f = a_fourcc(data + p);
                    uint32_t l = (uint32_t)data[p + 4] | ((uint32_t)data[p + 5] << 8) |
                                 ((uint32_t)data[p + 6] << 16) | ((uint32_t)data[p + 7] << 24);
                    if (f == 0x68697661u && l >= 56) {    /* "avih" */
                        uint32_t uspf = (uint32_t)data[p + 8] | ((uint32_t)data[p + 9] << 8) |
                                        ((uint32_t)data[p + 10] << 16) | ((uint32_t)data[p + 11] << 24);
                        if (uspf > 0) { avi->fps_num = 1000000; avi->fps_den = (int)uspf; }
                    } else if (f == 0x5453494Cu && l >= 8) {   /* "LIST" nested: 'strl' */
                        uint32_t ltype2 = a_fourcc(data + p + 8);
                        if (ltype2 == 0x6C727473u) {   /* "strl" */
                            uint32_t q = p + 12;
                            uint32_t qend = p + 8 + l;
                            while (q + 8 <= qend) {
                                uint32_t f2 = a_fourcc(data + q);
                                uint32_t l2 = (uint32_t)data[q + 4] | ((uint32_t)data[q + 5] << 8) |
                                              ((uint32_t)data[q + 6] << 16) | ((uint32_t)data[q + 7] << 24);
                                if (f2 == 0x66727473u && l2 >= 40) {   /* "strf" BITMAPINFOHEADER：biWidth@+4 biHeight@+8 */
                                    int bw = (int32_t)((uint32_t)data[q + 12] | ((uint32_t)data[q + 13] << 8) |
                                                       ((uint32_t)data[q + 14] << 16) | ((uint32_t)data[q + 15] << 24));
                                    int bh = (int32_t)((uint32_t)data[q + 16] | ((uint32_t)data[q + 17] << 8) |
                                                       ((uint32_t)data[q + 18] << 16) | ((uint32_t)data[q + 19] << 24));
                                    if (bw < 0) bw = -bw;
                                    if (bh < 0) bh = -bh;
                                    if (bw > 0 && bw <= 4096) avi->width = bw;
                                    if (bh > 0 && bh <= 4096) avi->height = bh;
                                }
                                q += 8 + l2 + (l2 & 1);
                            }
                        }
                    }
                    p += 8 + l + (l & 1);
                }
            } else if (ltype == 0x69766F6Du) {     /* "movi" */
                movi_off = pos + 12;
                movi_end = pos + 8 + len;
            }
        }
        pos += 8 + len + (len & 1);
        if (movi_off && pos >= movi_end) break;
    }
    if (!movi_off || avi->width <= 0 || avi->height <= 0) {
        printk("AVI: 缺 movi(%u) 或 width(%d)/height(%d)\n",
               movi_off, avi->width, avi->height);
        return -1;
    }

    /* 预扫描 movi 里 '00dc'/'00db' 帧块 */
    uint32_t *off = (uint32_t *)kmalloc(AVI_MAX_FRAMES * 8, GFP_KERNEL);
    if (!off) return -1;
    uint32_t *lens = off + AVI_MAX_FRAMES;
    int nf = 0;
    uint32_t p = movi_off;
    while (p + 8 <= movi_end && nf < AVI_MAX_FRAMES) {
        uint32_t four = a_fourcc(data + p);
        uint32_t len = (uint32_t)data[p + 4] | ((uint32_t)data[p + 5] << 8) |
                       ((uint32_t)data[p + 6] << 16) | ((uint32_t)data[p + 7] << 24);
        if (four == 0x5453494Cu) { p += 8; continue; }     /* 子 LIST（跳过头） */
        /* 'XXdc'（压缩帧）：低 16 位 'dc'=0x6364；'XXdb'（raw）同路径兼容 */
        if ((four & 0xFFFF0000u) == 0x63640000u || (four & 0xFFFF0000u) == 0x62640000u) {
            if (len >= 4 && p + 8 + len <= movi_end) {
                off[nf] = p + 8;
                lens[nf] = len;
                nf++;
            }
        }
        p += 8 + len + (len & 1);
    }
    if (nf == 0) { kfree(off); return -1; }
    avi->frames = nf;
    avi->frame_off = off;
    avi->frame_len = lens;
    return 0;
}

/* 解码第 idx 帧 → ARGB（jpeg_decode 内部分配；返回 0 成功） */
int avi_frame_decode(const AviInfo *avi, int idx, uint32_t **out, int *w, int *h) {
    if (!avi || idx < 0 || idx >= avi->frames) return -1;
    return jpeg_decode(avi->data + avi->frame_off[idx], avi->frame_len[idx], out, w, h);
}

/* 释放 AVI 解析资源 */
void avi_close(AviInfo *avi) {
    if (!avi) return;
    if (avi->frame_off) kfree(avi->frame_off);
    memset(avi, 0, sizeof(*avi));
}

const char *codec_get_version(void) {
    return "Aura视频解码器 v1.0 (JPEG baseline + MJPEG AVI)";
}


/* 注: 内嵌素材落盘(media_deploy)与自检已拆分到 媒体/媒体部署.c —— 解码库与素材
   数据解耦(浏览器只需解码库, 播放器/桌面才需要部署演示素材)。 */
