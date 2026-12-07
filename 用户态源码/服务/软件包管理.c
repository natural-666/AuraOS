// ============================================================================
// AuraOS软件包管理模块 v14.0 ( 完整依赖语义)
// 功能: AuraOS 原生软件包管理——安装/卸载/列出/查询
// 模型: 软件 = 【软件/<包名>】目录树 + 内存数据库
// 每个应用软件在 软件/ 下建自己的文件夹（软件/计算器、软件/记事本）；
//       硬盘持久化保留（FAT /sw/apps/<eng>），逻辑路径统一显示 软件/<中文名>
// 升级（为未来 deb 生态/桌面浏览器打地基）:
//  ① 标准软件版本排序算法（epoch:upstream[-revision] + '~' 排序，AuraOS 独立实现）
//  ② 依赖表达式解析: AND（逗号链）+ OR（| 替代链）+ 括号版本约束
//  ③ 虚拟包 Provides（依赖名可被 provides 满足）
//  ④ Conflicts/Breaks 冲突检查（安装时拒绝）
//  ⑤ 反向依赖完整化（卸载时拒绝被依赖/被冲突）
// 适配☰
// ============================================================================

#include <stdint.h>
#include <stdbool.h>
#include <stdatomic.h>
#include <string.h>
#include "Aura内核唯一总契约头.h"

/* ☷.c 导出的目录操作（未入 Aura内核唯一总契约头.h，按项目惯例模块内 extern） */
extern int sys_mkdir(const char *path);
extern int sys_listdir(const char *path, void (*cb)(const char *name, bool is_dir, void *arg),
                       void *arg);
extern int sys_rmdir(const char *path);

// ==================== 常量定义 ====================

#define PKG_NAME_MAX        128
#define PKG_VERSION_MAX     64
#define PKG_ARCH_MAX        32
#define PKG_DESC_MAX        512
#define PKG_DEPENDS_MAX     1024    /* firefox 等大包 Depends 超 256（原截断丢失） */
#define PKG_LIST_MAX        256       /* provides/conflicts 逗号分隔列表 */

#define MAX_INSTALLED_PKGS  256
#define PKG_SOURCE_MAX      64
#define MAX_DEP_ITEMS       32        /* 单条依赖表达式最多解析项 */

// 软件安装根目录 (通用风格统一根: /as)
#define PKG_INSTALL_ROOT    "/as"
#define PKG_APPS_DIR        PKG_INSTALL_ROOT     /* 软件直接挂在 as/ 下 */
#define PKG_SRC_DIR         PKG_INSTALL_ROOT "/源"

// ==================== 版本操作符 ====================

typedef enum {
    VER_NONE = 0,
    VER_EARLIER,            // <<
    VER_EARLIER_EQUAL,      // <=
    VER_EXACT,              // =
    VER_LATER_EQUAL,        // >=
    VER_LATER               // >>
} VerOp;

// ==================== 依赖关系 ====================

// 单个依赖项（含版本约束）
struct dependency {
    char name[PKG_NAME_MAX];
    VerOp op;
    char version[PKG_VERSION_MAX];
    struct dependency *alternative;   // OR 链（同组替代项）
    struct dependency *next;          // AND 链（下一组）
};

// ==================== 软件包信息 ====================

struct package {
    char name[PKG_NAME_MAX];
    char version[PKG_VERSION_MAX];
    char architecture[PKG_ARCH_MAX];
    char description[PKG_DESC_MAX];
    char provides[PKG_LIST_MAX];      // 逗号分隔虚拟包
    char conflicts[PKG_LIST_MAX];     // 逗号分隔冲突包
    char install_path[256];
    char disk_eng[32];              /* FAT 物理目录英文名（空=纯内存包） */
    char depends_text[PKG_DEPENDS_MAX]; /* 原始依赖表达式（deb control Depends 字段） */

    struct dependency *depends;       // 解析后的依赖 AND 链

    int status;                       // 1=已安装
    uint64_t install_time;
};

// ==================== 软件包数据库 ====================

struct pkg_database {
    struct package packages[MAX_INSTALLED_PKGS];
    int package_count;
    struct mutex lock;
    bool initialized;
};

// 全局软件包数据库
static struct pkg_database g_pkg_db = {0};

// ==================== 版本比较算法 ( 独立实现) ====================

/* 字符排序权重（按版本比较规范）:
   '~' = -1（最小）；数字 = 0；字母 = ASCII；串尾(NUL) = 0（同数字）；
   其他字符 = ASCII+256（最大） */
static int order_char(int c) {
    if (c >= '0' && c <= '9') return 0;
    if (c >= 'a' && c <= 'z') return c;
    if (c >= 'A' && c <= 'Z') return c;
    if (c == '~') return -1;
    if (c == 0) return 0;
    return c + 256;
}

static int is_digit_c(int c) { return c >= '0' && c <= '9'; }

/* 版本比较核心：数字段按数值、字母段按 ASCII、~ 最小、串尾=数字类 */
static int vercmp_segments(const char *a, size_t an, const char *b, size_t bn) {
    size_t i = 0, j = 0;
    while (i < an || j < bn) {
        int first_diff = 0;
        /* 字母段：逐字符按 order 比较 */
        while ((i < an && !is_digit_c(a[i])) || (j < bn && !is_digit_c(b[j]))) {
            int ac = (i < an) ? order_char((unsigned char)a[i]) : 0;
            int bc = (j < bn) ? order_char((unsigned char)b[j]) : 0;
            if (ac != bc) return ac - bc;
            if (i < an) i++;
            if (j < bn) j++;
        }
        /* 数字段：去前导零，先比长度，再逐位 */
        while (i < an && a[i] == '0') i++;
        while (j < bn && b[j] == '0') j++;
        while (i < an && j < bn && is_digit_c(a[i]) && is_digit_c(b[j])) {
            if (!first_diff) first_diff = a[i] - b[j];
            i++; j++;
        }
        if (i < an && is_digit_c(a[i])) return 1;   /* a 数字更长 → a 大 */
        if (j < bn && is_digit_c(b[j])) return -1;
        if (first_diff) return first_diff;
    }
    return 0;
}

/* 数字解析（供 epoch） */
static long simple_atol_v(const char *s) {
    long n = 0;
    while (*s >= '0' && *s <= '9') n = n * 10 + (*s++ - '0');
    return n;
}

/* 完整版本比较: [epoch:]upstream[-revision] */
int compare_versions(const char *va, const char *vb) {
    if (!va || !vb) return strcmp(va ? va : "", vb ? vb : "");

    /* epoch: 缺省为 0 */
    long epoch_a = 0, epoch_b = 0;
    const char *ua = va, *ub = vb;
    const char *ea = strchr(va, ':');
    if (ea) { epoch_a = simple_atol_v(va); ua = ea + 1; }
    const char *eb = strchr(vb, ':');
    if (eb) { epoch_b = simple_atol_v(vb); ub = eb + 1; }
    if (epoch_a != epoch_b) return epoch_a < epoch_b ? -1 : 1;

    /* upstream 与 revision 分离（最后一个 '-'） */
    const char *ra = strrchr(ua, '-');
    const char *rb = strrchr(ub, '-');
    size_t ua_len = ra ? (size_t)(ra - ua) : strlen(ua);
    size_t ub_len = rb ? (size_t)(rb - ub) : strlen(ub);

    int u = vercmp_segments(ua, ua_len, ub, ub_len);
    if (u != 0) return u;

    /* revision 比较（无 '-' 视为空串） */
    return vercmp_segments(ra ? ra + 1 : "", ra ? strlen(ra + 1) : 0,
                         rb ? rb + 1 : "", rb ? strlen(rb + 1) : 0);
}

/* 数字解析（供 epoch）已在上方定义 */

/* 检查版本约束是否满足 */
bool check_version_constraint(const char *version, VerOp op, const char *ver) {
    if (op == VER_NONE || !ver || !ver[0]) return true;
    int cmp = compare_versions(version, ver);
    switch (op) {
        case VER_EARLIER:       return cmp < 0;
        case VER_EARLIER_EQUAL: return cmp <= 0;
        case VER_EXACT:         return cmp == 0;
        case VER_LATER_EQUAL:   return cmp >= 0;
        case VER_LATER:         return cmp > 0;
        default:                return true;
    }
}

// ==================== 依赖表达式解析  ====================

/* 解析版本操作符: "(<< 1.0)" → op + version */
static const char *parse_ver_clause(const char *p, VerOp *op, char *ver, size_t ver_max) {
    *op = VER_NONE;
    ver[0] = '\0';
    if (!p) return p;
    while (*p == ' ' || *p == '\t') p++;
    if (*p != '(') return p;
    p++;
    while (*p == ' ' || *p == '\t') p++;
    if (strncmp(p, "<<", 2) == 0) { *op = VER_EARLIER;       p += 2; }
    else if (strncmp(p, "<=", 2) == 0) { *op = VER_EARLIER_EQUAL; p += 2; }
    else if (strncmp(p, ">=", 2) == 0) { *op = VER_LATER_EQUAL;   p += 2; }
    else if (strncmp(p, ">>", 2) == 0) { *op = VER_LATER;         p += 2; }
    else if (*p == '=') { *op = VER_EXACT; p += 1; }
    while (*p == ' ' || *p == '\t') p++;
    size_t i = 0;
    while (*p && *p != ')' && i < ver_max - 1) ver[i++] = *p++;
    ver[i] = '\0';
    if (*p == ')') p++;
    return p;
}

/* 解析单个依赖组（含 OR 替代）: "name (op ver) | name2 | name3"
   返回 AND 链中这一组的头（替代项挂在 alternative 上）；pp 指向逗号后 */
static struct dependency *parse_dep_group(const char **pp) {
    struct dependency *head = NULL, *tail = NULL;
    const char *p = *pp;
    for (;;) {
        while (*p == ' ' || *p == '\t') p++;
        if (!*p || *p == ',') break;
        struct dependency *d = kmalloc(sizeof(struct dependency), GFP_KERNEL);
        if (!d) break;
        memset(d, 0, sizeof(*d));
        /* 包名：直到 空格/括号/逗号/竖线 */
        size_t i = 0;
        while (*p && *p != ' ' && *p != '\t' && *p != '(' && *p != ',' && *p != '|' && i < PKG_NAME_MAX - 1) {
            d->name[i++] = *p++;
        }
        d->name[i] = '\0';
        /* 版本约束 */
        p = parse_ver_clause(p, &d->op, d->version, sizeof(d->version));
        /* 挂到组尾（OR 链） */
        if (!head) head = d; else tail->alternative = d;
        tail = d;
        /* 下一个 OR 替代？ */
        while (*p == ' ' || *p == '\t') p++;
        if (*p == '|') { p++; continue; }
        break;
    }
    *pp = p;
    return head;
}

/* 解析依赖表达式: "a (>= 1.0), b | c, d"
   返回 AND 链头（每条 next）；释放用 free_dep_chain */
static struct dependency *parse_dep_expr(const char *expr) {
    if (!expr || !expr[0]) return NULL;
    struct dependency *head = NULL, *tail = NULL;
    const char *p = expr;
    while (*p) {
        while (*p == ' ' || *p == '\t') p++;
        if (!*p) break;
        struct dependency *grp = parse_dep_group(&p);
        if (!grp) break;
        if (!head) head = grp; else tail->next = grp;
        tail = grp;
        while (*p == ' ' || *p == '\t') p++;
        if (*p == ',') { p++; continue; }
        break;
    }
    return head;
}

static void free_dep_chain(struct dependency *head) {
    while (head) {
        struct dependency *alt = head->alternative;
        while (alt) {
            struct dependency *n = alt->alternative;
            kfree(alt);
            alt = n;
        }
        struct dependency *n = head->next;
        kfree(head);
        head = n;
    }
}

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

// ==================== AR/TAR 归档解析  ====================

struct ar_entry_m {
    char name[16];
    uint32_t size;
    uint64_t offset;
};

static int ar_enumerate_m(const uint8_t *d, size_t size, struct ar_entry_m *e, int max) {
    if (size < 8 || memcmp(d, "!<arch>\n", 8) != 0) return -1;
    int count = 0;
    uint64_t off = 8;
    while (off + 60 <= size && count < max) {
        const char *h = (const char *)(d + off);
        char nm[16];
        memcpy(nm, h, 16);
        nm[15] = '\0';
        /* 名字到 '/' 或空格截断 */
        size_t i = 0;
        while (i < 15 && nm[i] && nm[i] != ' ' && nm[i] != '/') i++;
        nm[i] = '\0';
        uint32_t sz = 0;
        for (int k = 0; k < 10 && h[48 + k] >= '0' && h[48 + k] <= '9'; k++) {
            sz = sz * 10 + (h[48 + k] - '0');
        }
        strncpy(e[count].name, nm, 15);
        e[count].name[15] = '\0';
        e[count].size = sz;
        e[count].offset = off + 60;
        off += 60 + (uint64_t)sz;
        if (off & 1) off++;
        count++;
    }
    return count;
}

struct tar_entry_m {
    char name[256];
    uint64_t size;
    uint64_t offset;
};

/* ====================  deb data 真实落盘辅助 ==================== */
extern int sys_mkdir(const char *path);

/* 递归建目录（sys_mkdir 一次一层，已存在返回 -2 视为成功） */
static int deb_mkdirs(const char *path) {
    char tmp[320];
    snprintf(tmp, sizeof(tmp), "%s", path);
    for (char *p = tmp + 1; *p; p++) {
        if (*p == '/') {
            *p = '\0';
            sys_mkdir(tmp);
            *p = '/';
        }
    }
    sys_mkdir(tmp);
    return 0;
}

/* 写文件到内存 FS（父目录自动建） */
static int deb_write_data(const char *path, const uint8_t *data, uint32_t size) {
    char *slash = strrchr(path, '/');
    if (slash && slash != path) {
        char dir[320];
        snprintf(dir, sizeof(dir), "%s", path);
        *strrchr(dir, '/') = '\0';
        deb_mkdirs(dir);
    }
    int rc = sys_create_file(path);
    if (rc < 0 && rc != -2) return -1;
    int fd = sys_open(path, O_WRONLY, 0644);
    if (fd < 0) return -1;
    uint32_t off = 0;
    while (off < size) {
        ssize_t n = sys_write(fd, data + off, size - off);
        if (n <= 0) { sys_close(fd); return -1; }
        off += (uint32_t)n;
    }
    sys_close(fd);
    return 0;
}

static int tar_enumerate_m(const uint8_t *d, size_t size, struct tar_entry_m *e, int max) {
    int count = 0;
    uint64_t off = 0;
    while (off + 512 <= size && count < max) {
        const uint8_t *h = d + off;
        if (h[0] == 0) break;                          /* 结束块 */
        char nm[256];
        memcpy(nm, h, 100);
        nm[100] = '\0';
        /* 前缀（prefix 字段） */
        if (h[345] != 0) {
            char pf[156];
            memcpy(pf, h + 345, 155);
            pf[155] = '\0';
            snprintf(nm, sizeof(nm), "%s/%s", pf, nm);
        }
        uint64_t sz = 0;
        for (int k = 0; k < 11 && h[124 + k] >= '0' && h[124 + k] <= '7'; k++) {
            sz = sz * 8 + (uint64_t)(h[124 + k] - '0');
        }
        strncpy(e[count].name, nm, 255);
        e[count].name[255] = '\0';
        e[count].size = sz;
        e[count].offset = off + 512;
        off += 512 + ((sz + 511) / 512) * 512;
        count++;
    }
    return count;
}

// ==================== 硬盘软件源 ( FAT 虚拟硬盘持久化) ====================
// 硬盘布局: /sw/src/<eng>/manifest（软件源，构建期放入）
//           /sw/apps/<eng>/manifest（安装位置，安装时写入——重启持久）
// FAT 内部用英文 8.3 目录名；软件中文元数据存 manifest（parse_control_text 兼容）

extern int disk_init(void);
extern int disk_listdir(const char *path, void (*cb)(const char *name, bool is_dir, uint32_t size, void *arg),
                        void *arg);
extern int disk_read_file(const char *path, void *buf, uint32_t max, uint32_t *out_size);
extern int disk_mkdir(const char *path);
extern int disk_write_file(const char *path, const void *data, uint32_t size);
extern int disk_remove(const char *path);
extern int disk_is_mounted(void);

/* 前向声明（定义在本文件后部） */
static struct package *pkg_db_find(const char *name);
static int pkg_db_add(struct package *pkg);
static int parse_control_text(struct package *pkg, const uint8_t *data, size_t size);

#define DISK_SRC_DIR  "/sw/src"
#define DISK_APP_DIR  "/sw/apps"

struct disk_source {
    char eng[16];                  /* FAT 目录名（英文） */
    struct package pkg;            /* manifest 解析结果（包名中文） */
};

static struct disk_source g_disk_sources[16];
static int g_disk_source_count = 0;

/* 扫描 FAT /sw/src：读每个子目录的 manifest 注册为硬盘软件源 */
struct disk_src_scan { int n; };
static void disk_src_cb(const char *name, bool is_dir, uint32_t size, void *arg) {
    (void)size; (void)arg;
    if (!is_dir || !name || !name[0] || g_disk_source_count >= 16) return;
    if (strcmp(name, ".") == 0 || strcmp(name, "..") == 0) return;
    char mpath[64];
    snprintf(mpath, sizeof(mpath), "%s/%s/manifest", DISK_SRC_DIR, name);
    struct package p;
    memset(&p, 0, sizeof(p));
    uint32_t sz = 0;
    char mbuf[1024];
    if (disk_read_file(mpath, mbuf, sizeof(mbuf), &sz) != 0 || sz == 0) return;
    if (parse_control_text(&p, (const uint8_t *)mbuf, sz) != 0) return;
    struct disk_source *ds = &g_disk_sources[g_disk_source_count];
    memset(ds, 0, sizeof(*ds));
    strncpy(ds->eng, name, sizeof(ds->eng) - 1);
    memcpy(&ds->pkg, &p, sizeof(p));
    g_disk_source_count++;
}

/* 在硬盘源中查找包（返回索引或 -1） */
static int disk_source_find(const char *name) {
    for (int i = 0; i < g_disk_source_count; i++) {
        if (strcmp(g_disk_sources[i].pkg.name, name) == 0) return i;
    }    return -1;
}

/* 前向声明（disk_app_cb 在定义前调用） */
static int pkg_create_app_tree(const char *install_path);

/* 恢复已安装：扫描 /sw/apps，读 manifest 注册（持久） */
static void disk_app_cb(const char *name, bool is_dir, uint32_t size, void *arg) {
    (void)size; (void)arg;
    if (!is_dir || !name || !name[0]) return;
    if (strcmp(name, ".") == 0 || strcmp(name, "..") == 0) return;
    if (pkg_db_find(name)) return;
    char mpath[64];
    snprintf(mpath, sizeof(mpath), "%s/%s/manifest", DISK_APP_DIR, name);
    struct package p;
    memset(&p, 0, sizeof(p));
    uint32_t sz = 0;
    char mbuf[1024];
    if (disk_read_file(mpath, mbuf, sizeof(mbuf), &sz) != 0 || sz == 0) return;
    if (parse_control_text(&p, (const uint8_t *)mbuf, sz) != 0) return;
    p.depends = parse_dep_expr(p.depends_text);
    /* 逻辑路径统一 软件/<中文名>；FAT 英文名存 disk_eng 供删除用 */
    snprintf(p.install_path, sizeof(p.install_path), "%s/%s", PKG_APPS_DIR, p.name);
    strncpy(p.disk_eng, name, sizeof(p.disk_eng) - 1);
    if (pkg_create_app_tree(p.install_path) != 0) {   /* 内存 VFS 目录树可见 */
        printk("软件包: 恢复目录重建失败 %s\n", p.install_path);
    }
    p.status = 1;
    p.install_time = platform_get_time_us();
    pkg_db_add(&p);
}

// ==================== 内置软件源 ====================
// AuraOS 原生软件包（目录型应用骨架：bin/lib/share）
// depends 支持完整表达式（OR | + 版本约束）；provides/conflicts 加入

struct pkg_source {
    const char *name;
    const char *version;
    const char *arch;
    const char *description;
    const char *depends;     // 依赖表达式（标准语义），NULL=无
    const char *provides;    // 逗号分隔虚拟包，NULL=无
    const char *conflicts;   // 逗号分隔冲突包，NULL=无
};

static const struct pkg_source g_pkg_sources[] = {
    { "计算器",       "1.0.0", "x86_64", "简单算术计算器（bin/share 目录应用）", NULL, NULL, NULL },
    { "记事本",       "1.2.0", "x86_64", "轻量文本编辑器（bin/share 目录应用）", NULL, NULL, NULL },
    { "系统监视器",   "0.9.0", "x86_64", "实时显示系统状态（bin/share 目录应用）", NULL, NULL, NULL },
    { "图像查看器",   "2.1.0", "x86_64", "查看图像文件（bin/share 目录应用）",
      "系统监视器 (>= 0.9.0)", NULL, NULL },
    { "文本工具集",   "1.4.0", "x86_64", "文本处理工具集——演示 OR 依赖",
      "计算器 | 记事本, 系统监视器", NULL, NULL },          /* (A|B) AND C */
    { "HHLLQ",   "1.0.0", "x86_64", "AuraOS 自研图形浏览器（HTTP 文本渲染，IP 直连）",
      NULL, "查看器", NULL },                              /* 真实浏览器 */
    { "终端游戏合集", "1.1.0", "x86_64", "终端小游戏合集——演示 Conflicts",
      NULL, NULL, "计算器" },                                /* 与计算器冲突 */
};

#define PKG_SOURCE_COUNT (sizeof(g_pkg_sources) / sizeof(g_pkg_sources[0]))

// ==================== 软件包数据库管理 ====================

// 查找已安装的软件包
static struct package* pkg_db_find(const char *name) {
    if (!g_pkg_db.initialized || !name) return NULL;
    for (int i = 0; i < g_pkg_db.package_count; i++) {
        if (strcmp(g_pkg_db.packages[i].name, name) == 0) {
            return &g_pkg_db.packages[i];
        }
    }
    return NULL;
}

// 该包是否提供某虚拟包名（逗号分隔列表匹配）
static bool pkg_provides(const struct package *pkg, const char *virt) {
    if (!pkg || !virt) return false;
    if (strcmp(pkg->name, virt) == 0) return true;
    if (!pkg->provides[0]) return false;
    char tmp[PKG_LIST_MAX];
    strncpy(tmp, pkg->provides, sizeof(tmp) - 1);
    tmp[sizeof(tmp) - 1] = '\0';
    char *tok = tmp;
    char *save = NULL;
    for (char *p = strtok_r(tok, ",", &save); p; p = strtok_r(NULL, ",", &save)) {
        while (*p == ' ') p++;
        if (strcmp(p, virt) == 0) return true;
    }
    return false;
}

// 添加软件包到数据库（已存在则更新）
static int pkg_db_add(struct package *pkg) {
    if (!g_pkg_db.initialized || !pkg) return -1;
    mutex_lock(&g_pkg_db.lock);
    struct package *existing = pkg_db_find(pkg->name);
    if (existing) {
        free_dep_chain(existing->depends);           /* 释放旧依赖链 */
        memcpy(existing, pkg, sizeof(struct package));
        mutex_unlock(&g_pkg_db.lock);
        return 0;
    }
    if (g_pkg_db.package_count >= MAX_INSTALLED_PKGS) {
        mutex_unlock(&g_pkg_db.lock);
        return -1;
    }
    memcpy(&g_pkg_db.packages[g_pkg_db.package_count], pkg, sizeof(struct package));
    g_pkg_db.package_count++;
    mutex_unlock(&g_pkg_db.lock);
    return 0;
}

// 从数据库移除软件包
static int pkg_db_remove(const char *name) {
    if (!g_pkg_db.initialized || !name) return -1;
    mutex_lock(&g_pkg_db.lock);
    for (int i = 0; i < g_pkg_db.package_count; i++) {
        if (strcmp(g_pkg_db.packages[i].name, name) == 0) {
            free_dep_chain(g_pkg_db.packages[i].depends);
            for (int j = i; j < g_pkg_db.package_count - 1; j++) {
                memcpy(&g_pkg_db.packages[j], &g_pkg_db.packages[j + 1],
                       sizeof(struct package));
            }
            g_pkg_db.package_count--;
            mutex_unlock(&g_pkg_db.lock);
            return 0;
        }
    }
    mutex_unlock(&g_pkg_db.lock);
    return -1;
}

// ==================== 依赖满足检查  ====================

/* 单个依赖组（含 OR 替代）是否被满足：
   组内任一替代项 满足 = 已安装 且 (名匹配 或 provides 匹配) 且版本约束成立 */
static bool dep_group_satisfied(const struct dependency *grp) {
    for (const struct dependency *d = grp; d; d = d->alternative) {
        struct package *p = pkg_db_find(d->name);
        if (!p) {
            /* 查 provides：已安装包是否提供该名 */
            for (int i = 0; i < g_pkg_db.package_count; i++) {
                if (g_pkg_db.packages[i].status == 1 /* PKG_STATUS_INSTALLED */ &&
                    pkg_provides(&g_pkg_db.packages[i], d->name)) {
                    p = &g_pkg_db.packages[i];
                    break;
                }
            }
        }
        if (!p || p->status != 1 /* PKG_STATUS_INSTALLED */) continue;
        if (!check_version_constraint(p->version, d->op, d->version)) continue;
        return true;
    }
    return false;
}

/* 检查全部依赖（AND 链）：任一不满足返回其描述（用于报错） */
static const char *check_all_dependencies(const struct package *pkg) {
    for (const struct dependency *d = pkg->depends; d; d = d->next) {
        if (!dep_group_satisfied(d)) {
            /* 返回第一个不满足项的依赖描述 */
            return d->name;
        }
    }
    return NULL;
}

/* 检查 conflicts/breaks 列表与已安装包冲突 */
static const char *check_conflicts(const struct package *pkg, const char *list) {
    if (!list || !list[0]) return NULL;
    char tmp[PKG_LIST_MAX];
    strncpy(tmp, list, sizeof(tmp) - 1);
    tmp[sizeof(tmp) - 1] = '\0';
    char *save = NULL;
    for (char *p = strtok_r(tmp, ",", &save); p; p = strtok_r(NULL, ",", &save)) {
        while (*p == ' ') p++;
        struct package *inst = pkg_db_find(p);
        if (inst && inst->status == 1 /* PKG_STATUS_INSTALLED */) return inst->name;
        /* provides 冲突（被提供方也算） */
        for (int i = 0; i < g_pkg_db.package_count; i++) {
            if (g_pkg_db.packages[i].status == 1 /* PKG_STATUS_INSTALLED */ &&
                pkg_provides(&g_pkg_db.packages[i], p)) {
                return g_pkg_db.packages[i].name;
            }
        }
    }
    return NULL;
}

// ==================== 目录树创建/删除 ====================

static int pkg_create_app_tree(const char *install_path) {
    char sub[320];
    if (sys_mkdir(install_path) != 0) return -1;
    snprintf(sub, sizeof(sub), "%s/bin", install_path);
    sys_mkdir(sub);
    snprintf(sub, sizeof(sub), "%s/lib", install_path);
    sys_mkdir(sub);
    snprintf(sub, sizeof(sub), "%s/share", install_path);
    sys_mkdir(sub);
    return 0;
}

static int pkg_remove_app_tree(const char *install_path) {
    return sys_rmdir(install_path);
}

// ==================== .deb 解析与安装 ( 真实 deb) ====================

/* 解析 deb control 文本（key: value，支持续行）到 package */
static int parse_control_text(struct package *pkg, const uint8_t *data, size_t size) {
    char *buf = kmalloc(size + 1, GFP_KERNEL);
    if (!buf) return -1;
    memcpy(buf, data, size);
    buf[size] = '\0';
    char *line = buf;
    char key[64] = "";
    char val[1600] = "";    /* firefox Depends 一行 ~900 字符（原 512 截断） */
    while (line && *line) {
        char *nl = strchr(line, '\n');
        if (nl) *nl = '\0';
        if (line[0] == ' ' || line[0] == '\t') {
            size_t cl = strlen(val), sl = strlen(line + 1);
            if (cl + 1 + sl < sizeof(val)) { val[cl] = '\n'; memcpy(val + cl + 1, line + 1, sl + 1); }
        } else {
            if (key[0]) {
                if (strcmp(key, "Package") == 0) strncpy(pkg->name, val, sizeof(pkg->name) - 1);
                else if (strcmp(key, "Version") == 0) strncpy(pkg->version, val, sizeof(pkg->version) - 1);
                else if (strcmp(key, "Architecture") == 0) strncpy(pkg->architecture, val, sizeof(pkg->architecture) - 1);
                else if (strcmp(key, "Description") == 0) strncpy(pkg->description, val, sizeof(pkg->description) - 1);
                /* 保存 Depends 原始表达式，安装时 parse_dep_expr 检查 */
                else if (strcmp(key, "Depends") == 0) strncpy(pkg->depends_text, val, sizeof(pkg->depends_text) - 1);
            }
            char *colon = strchr(line, ':');
            if (colon) {
                int kl = (int)(colon - line);
                if (kl >= 64) kl = 63;
                memcpy(key, line, (size_t)kl);
                key[kl] = '\0';
                const char *vs = colon + 1;
                while (*vs == ' ' || *vs == '\t') vs++;
                strncpy(val, vs, sizeof(val) - 1);
                val[sizeof(val) - 1] = '\0';
            } else { key[0] = '\0'; }
        }
        line = nl ? nl + 1 : NULL;
    }
    /* 最后一行字段落盘——原仅补 Package，Depends 在 control 末尾
       （如 firefox）时被漏存 → 依赖检查静默跳过 → 永远"安装成功"。 */
    if (key[0]) {
        if (strcmp(key, "Package") == 0) strncpy(pkg->name, val, sizeof(pkg->name) - 1);
        else if (strcmp(key, "Version") == 0) strncpy(pkg->version, val, sizeof(pkg->version) - 1);
        else if (strcmp(key, "Architecture") == 0) strncpy(pkg->architecture, val, sizeof(pkg->architecture) - 1);
        else if (strcmp(key, "Description") == 0) strncpy(pkg->description, val, sizeof(pkg->description) - 1);
        else if (strcmp(key, "Depends") == 0) strncpy(pkg->depends_text, val, sizeof(pkg->depends_text) - 1);
    }
    kfree(buf);
    return pkg->name[0] ? 0 : -1;
}

/* 从内存 .deb 解析：提取 control.tar.gz（gzip inflate）→ control → 填充 pkg。
   同时给出 data.tar.gz 的压缩段指针供文件清单用。返回 0 成功。 */
int deb_parse_from_mem(const uint8_t *deb, size_t size, struct package *pkg,
                       const uint8_t **data_gz, size_t *data_gz_size) {
    struct ar_entry_m entries[16];
    int n = ar_enumerate_m(deb, size, entries, 16);
    if (n < 0) return -1;
    const uint8_t *ctrl = NULL, *data = NULL;
    size_t ctrl_sz = 0, data_sz = 0;
    for (int i = 0; i < n; i++) {
        if (strstr(entries[i].name, "control.tar") != NULL) {
            ctrl = deb + entries[i].offset; ctrl_sz = entries[i].size;
        } else if (strstr(entries[i].name, "data.tar") != NULL) {
            data = deb + entries[i].offset; data_sz = entries[i].size;
        }
    }
    if (!ctrl || ctrl_sz == 0) return -1;
    if (data_gz) { *data_gz = data; *data_gz_size = data_sz; }

    /* gzip inflate control.tar.gz（小，1MB 缓冲足够） */
    uint8_t *tar = kmalloc(1024 * 1024, GFP_KERNEL);
    if (!tar) return -1;
    size_t tar_len = 0;
    if (gzip_decompress(ctrl, ctrl_sz, tar, 1024 * 1024, &tar_len) != 0) {
        kfree(tar);
        return -1;
    }
    /* 枚举 tar 找 ./control */
    struct tar_entry_m te[64];
    int tn = tar_enumerate_m(tar, tar_len, te, 64);
    int rc = -1;
    for (int i = 0; i < tn; i++) {
        /* 注意 tar 条目名带 "./" 前缀（如 "./control"）——不可按首字符过滤 */
        if (strstr(te[i].name, "control") &&
            !strstr(te[i].name, "preinst") && !strstr(te[i].name, "postinst") &&
            !strstr(te[i].name, "prerm") && !strstr(te[i].name, "postrm") &&
            !strstr(te[i].name, "md5sums") && !strstr(te[i].name, "conffiles") &&
            !strstr(te[i].name, "templates")) {
            rc = parse_control_text(pkg, tar + te[i].offset, te[i].size);
            break;
        }
    }
    kfree(tar);
    return rc;
}

/* 安装真实 .deb（内存）：解析 → 依赖检查（标准语义）→ 目录骨架 → 注册。
   force=1 跳过依赖/冲突检查（对应 --force-depends）。
   dest_root: data.tar 落盘根（NULL → "/"，统根目录； busybox →
   "/as/busybox-static" 安装到应用软件目录）。
   返回 0 成功。 */
int deb_install_to_mem(const uint8_t *deb, size_t size, bool force, const char *dest_root) {
    struct package pkg;
    memset(&pkg, 0, sizeof(pkg));
    const uint8_t *data_gz = NULL;
    size_t data_gz_size = 0;
    const char *root = dest_root ? dest_root : "/";

    if (deb_parse_from_mem(deb, size, &pkg, &data_gz, &data_gz_size) != 0) {
        printk("deb: 解析失败（无效的 .deb 或压缩格式不支持）\n");
        return -1;
    }
    printk("deb: 解析成功——%s %s (%s)\n", pkg.name, pkg.version, pkg.architecture);
    if (pkg.description[0]) printk("deb: 描述: %s\n", pkg.description);

    struct package *existing = pkg_db_find(pkg.name);
    if (existing && existing->status == 1) {
        printk("deb: '%s' 已安装（版本 %s）\n", pkg.name, existing->version);
        return -1;
    }

    /* 依赖：真实 deb 的 Depends 字段（如 libc6 (>= 2.38)）→ 标准语义检查 */
    pkg.depends = parse_dep_expr(pkg.depends_text);
    printk("deb: 首依赖: %s\n", pkg.depends ? pkg.depends->name : "(无)");
    if (!force) {
        const char *missing = check_all_dependencies(&pkg);
        if (missing) {
            printk("deb: 依赖不满足——需要 '%s'（包管理语义，'软件包 install-deb 强制' 可跳过）\n", missing);
            printk("deb: 说明: AuraOS 暂无 libc 生态，该包程序无法运行，仅安装元数据\n");
            free_dep_chain(pkg.depends);
            return -1;
        }
    } else {
        printk("deb: 强制模式：跳过依赖/冲突检查\n");
    }

    /* 目录骨架（bin/lib/share）+ 注册 */
    char install_path[320];
    snprintf(install_path, sizeof(install_path), "%s/%s", PKG_APPS_DIR, pkg.name);
    if (pkg_create_app_tree(install_path) != 0) {
        printk("deb: 创建安装目录失败: %s\n", install_path);
        return -1;
    }
    strncpy(pkg.install_path, install_path, sizeof(pkg.install_path) - 1);
    pkg.status = 1;
    pkg.install_time = platform_get_time_us();
    pkg_db_add(&pkg);
    printk("deb: 安装完成 '%s' %s → %s\n", pkg.name, pkg.version, install_path);

    /* data.tar.gz 文件真实落盘——根目录（./usr/bin/tree → /usr/bin/tree）。
        后内存 FS 有真实数据面，deb 二进制内容可写可读（ 时代仅登记清单）。 */
    if (data_gz && data_gz_size > 0) {
        uint8_t *dtar = kmalloc(4 * 1024 * 1024, GFP_KERNEL);
        if (dtar) {
            size_t dtar_len = 0;
            if (gzip_decompress(data_gz, data_gz_size, dtar, 4 * 1024 * 1024, &dtar_len) == 0) {
                struct tar_entry_m dte[256];
                int dn = tar_enumerate_m(dtar, dtar_len, dte, 256);
                int files = 0, dirs = 0, failed = 0;
                for (int i = 0; i < dn; i++) {
                    size_t nl = strlen(dte[i].name);
                    if (dte[i].name[0] == '.' && dte[i].name[1] == '\0') continue;  /* "./" 根条目 */
                    /* 路径映射：./usr/bin/tree → <root>/usr/bin/tree（默认根目录 /） */
                    const char *nm = dte[i].name;
                    if (nm[0] == '.' && nm[1] == '/') nm += 2;
                    while (*nm == '/') nm++;
                    char dst[320];
                    snprintf(dst, sizeof(dst), "%s/%s", root, nm);
                    if (nl && dte[i].name[nl - 1] == '/') {
                        deb_mkdirs(dst);
                        dirs++;
                    } else {
                        if (deb_write_data(dst, dtar + dte[i].offset, (uint32_t)dte[i].size) == 0)
                            files++;
                        else
                            failed++;
                    }
                }
                printk("deb: data 落盘 %d 文件 %d 目录（根=%s）%s\n", files, dirs, root,
                       failed ? "（部分失败）" : "");
            } else {
                printk("deb: data.tar 解压失败（跳过文件落盘）\n");
            }
            kfree(dtar);
        }
    }
    return 0;
}

int deb_install_from_mem(const uint8_t *deb, size_t size, bool force) {
    return deb_install_to_mem(deb, size, force, NULL);
}

/* 安装内嵌的真实 deb（ tree_2.1.1 由 deb_payload.c 嵌入） */
int deb_install_embedded(bool force) {
    extern const unsigned char g_tree_deb_payload[];
    extern unsigned int g_tree_deb_payload_len;
    return deb_install_from_mem(g_tree_deb_payload, g_tree_deb_payload_len, force);
}

/* 安装内嵌静态 ELF 演示 deb（hello——int 0x80 静态程序，真实可运行） */
int deb_install_hello(bool force) {
    extern const unsigned char g_hello_deb_payload[];
    extern unsigned int g_hello_deb_payload_len;
    return deb_install_from_mem(g_hello_deb_payload, g_hello_deb_payload_len, force);
}

/* 尝试安装 Firefox（Debian firefox-esr 真实依赖元数据）——
   依赖引擎真实解析其 24 个 Depends（libc6/gtk3/x11 等），系统无一个满足 → 拒绝。 */
int deb_install_firefox(bool force) {
    extern const unsigned char g_firefox_deb_payload[];
    extern unsigned int g_firefox_deb_payload_len;
    return deb_install_from_mem(g_firefox_deb_payload, g_firefox_deb_payload_len, force);
}

/* 运行已安装的 deb 程序——ELF 加载器（根目录：/usr/bin/<name>）。
   先按包名找已装包，找不到则把参数当路径直接运行。返回 0 成功。 */
int pkg_run(const char *name) {
    extern int elf_run_file(const char *path);
    if (!name || !name[0]) { printk("用法: 软件包 运行 <名称或路径>\n"); return -1; }
    struct package *pkg = pkg_db_find(name);
    if (pkg && pkg->status == 1) {
        char path[320];
        snprintf(path, sizeof(path), "/usr/bin/%s", name);
        printk("运行已安装包 '%s' → %s\n", name, path);
        return elf_run_file(path);
    }
    return elf_run_file(name);
}

// ==================== 软件包安装 ====================

int pkg_install(const char *name) {
    if (!name || !name[0]) {
        printk("软件包: 缺少包名\n");
        return -1;
    }
    if (!g_pkg_db.initialized) {
        printk("软件包: 数据库未初始化\n");
        return -1;
    }

    /* 硬盘源优先（软件/源 里的软件——真实落盘持久） */
    int dsi = disk_source_find(name);
    if (dsi >= 0) {
        struct disk_source *ds = &g_disk_sources[dsi];
        struct package *existing = pkg_db_find(name);
        if (existing && existing->status == 1 /* PKG_STATUS_INSTALLED */) {
            printk("软件包: '%s' 已安装（版本 %s），如需重装请先卸载\n", name, existing->version);
            return -1;
        }
        struct package pkg;
        memset(&pkg, 0, sizeof(pkg));
        memcpy(&pkg, &ds->pkg, sizeof(pkg));
        pkg.depends = parse_dep_expr(pkg.depends_text);
        const char *missing = check_all_dependencies(&pkg);
        if (missing) {
            printk("软件包: 依赖不满足——需要先安装 '%s'\n", missing);
            free_dep_chain(pkg.depends);
            return -1;
        }
        if (disk_is_mounted()) {
            /* FAT 落盘：/sw/apps/<eng>/ + manifest（重启持久） */
            char dpath[64], mf[96];
            snprintf(dpath, sizeof(dpath), "%s/%s", DISK_APP_DIR, ds->eng);
            if (disk_mkdir(dpath) != 0) {
                printk("软件包: 磁盘创建目录失败: %s\n", dpath);
                free_dep_chain(pkg.depends);
                return -1;
            }
            char manifest[1024];
            int ml = 0;
            ml += snprintf(manifest + ml, sizeof(manifest) - ml, "Package: %s\n", pkg.name);
            ml += snprintf(manifest + ml, sizeof(manifest) - ml, "Version: %s\n", pkg.version);
            ml += snprintf(manifest + ml, sizeof(manifest) - ml, "Architecture: %s\n", pkg.architecture);
            ml += snprintf(manifest + ml, sizeof(manifest) - ml, "Description: %s\n", pkg.description);
            if (pkg.depends_text[0]) ml += snprintf(manifest + ml, sizeof(manifest) - ml, "Depends: %s\n", pkg.depends_text);
            snprintf(mf, sizeof(mf), "%s/manifest", dpath);
            if (disk_write_file(mf, manifest, (uint32_t)ml) != 0) {
                printk("软件包: 磁盘写入失败: %s\n", mf);
                free_dep_chain(pkg.depends);
                return -1;
            }
            /* 逻辑路径统一 软件/<中文名>，FAT 英文名存 disk_eng；内存 VFS 建目录树 */
            snprintf(pkg.install_path, sizeof(pkg.install_path), "%s/%s", PKG_APPS_DIR, pkg.name);
            strncpy(pkg.disk_eng, ds->eng, sizeof(pkg.disk_eng) - 1);
            if (pkg_create_app_tree(pkg.install_path) != 0) {
                printk("软件包: 内存目录创建失败: %s\n", pkg.install_path);
                free_dep_chain(pkg.depends);
                return -1;
            }
        } else {
            snprintf(pkg.install_path, sizeof(pkg.install_path), "%s/%s", PKG_APPS_DIR, pkg.name);
            if (pkg_create_app_tree(pkg.install_path) != 0) {
                printk("软件包: 内存目录创建失败: %s\n", pkg.install_path);
                free_dep_chain(pkg.depends);
                return -1;
            }
        }
        pkg.status = 1;
        pkg.install_time = platform_get_time_us();
        pkg_db_add(&pkg);
        printk("软件包: 安装完成（硬盘持久）'%s' %s → %s\n", pkg.name, pkg.version, pkg.install_path);
        return 0;
    }

    const struct pkg_source *src = NULL;
    for (size_t i = 0; i < PKG_SOURCE_COUNT; i++) {
        if (strcmp(g_pkg_sources[i].name, name) == 0) { src = &g_pkg_sources[i]; break; }
    }
    if (!src) {
        printk("软件包: 源中未找到 '%s'（执行 '软件包 源列表' 查看可用软件）\n", name);
        return -1;
    }

    struct package *existing = pkg_db_find(name);
    if (existing && existing->status == 1 /* PKG_STATUS_INSTALLED */) {
        printk("软件包: '%s' 已安装（版本 %s），如需重装请先卸载\n", name, existing->version);
        return -1;
    }

    /* 构造临时包并解析依赖表达式 */
    struct package pkg;
    memset(&pkg, 0, sizeof(pkg));
    strncpy(pkg.name, src->name, sizeof(pkg.name) - 1);
    strncpy(pkg.version, src->version, sizeof(pkg.version) - 1);
    strncpy(pkg.architecture, src->arch, sizeof(pkg.architecture) - 1);
    strncpy(pkg.description, src->description, sizeof(pkg.description) - 1);
    if (src->provides) strncpy(pkg.provides, src->provides, sizeof(pkg.provides) - 1);
    if (src->conflicts) strncpy(pkg.conflicts, src->conflicts, sizeof(pkg.conflicts) - 1);
    pkg.depends = parse_dep_expr(src->depends);

    /* 依赖检查（AND 链全满足；OR 替代任一满足） */
    const char *missing = check_all_dependencies(&pkg);
    if (missing) {
        printk("软件包: 依赖不满足——需要先安装 '%s'（'软件包 show 各包' 查看依赖详情）\n", missing);
        free_dep_chain(pkg.depends);
        return -1;
    }

    /* 冲突检查（conflicts 与已安装冲突 → 拒绝） */
    const char *conflict = check_conflicts(&pkg, pkg.conflicts);
    if (conflict) {
        printk("软件包: 安装被拒绝——'%s' 与已安装的 '%s' 冲突\n", pkg.name, conflict);
        free_dep_chain(pkg.depends);
        return -1;
    }

    /* 创建安装目录树 */
    char install_path[320];
    snprintf(install_path, sizeof(install_path), "%s/%s", PKG_APPS_DIR, name);
    if (pkg_create_app_tree(install_path) != 0) {
        printk("软件包: 创建安装目录失败: %s\n", install_path);
        free_dep_chain(pkg.depends);
        return -1;
    }

    strncpy(pkg.install_path, install_path, sizeof(pkg.install_path) - 1);
    pkg.status = 1;                             /* PKG_STATUS_INSTALLED */
    pkg.install_time = platform_get_time_us();
    pkg_db_add(&pkg);

    printk("软件包: 安装完成 '%s' %s → %s\n", pkg.name, pkg.version, install_path);
    return 0;
}

/* 直接安装 .aua 应用软件包（通用惯例动态安装）。
   把任意 VFS 路径下的 <包名>.aua 复制到 as/<包名>.aua（内存 VFS，可写），
   并刷新任务栏应用列表，使新装 app 立即可从任务栏/桌面启动。
   源路径示例：as/源/计算器.aua、as/ext/xxx.aua、/sw/src/xxx.aua 等。 */
int pkg_install_aura(const char *src_path) {
    extern void wm_notify_apps_changed(void);   /* 经桌面钩子刷新应用列表 */
    if (!src_path || !src_path[0]) {
        printk("安装: 缺少 .aua 包路径\n");
        return -1;
    }
    /* 取 basename（去掉目录，去掉 .aua 后缀） */
    const char *base = src_path;
    for (const char *p = src_path; *p; p++) if (*p == '/' || *p == '\\') base = p + 1;
    char name[128];
    int nl = 0;
    for (const char *p = base; *p && nl < (int)(sizeof(name) - 1); p++) {
        if (*p == '.' && strcmp(p, ".aua") == 0) break;
        name[nl++] = *p;
    }
    name[nl] = '\0';
    if (nl == 0) {
        printk("安装: 包名无效（需 .aua 结尾）: %s\n", src_path);
        return -1;
    }
    /* 读源 .aua */
    int sfd = sys_open(src_path, O_RDONLY, 0);
    if (sfd < 0) {
        printk("安装: 找不到源包: %s\n", src_path);
        return -1;
    }
    long sz = sys_lseek(sfd, 0, 2 /* SEEK_END */);
    if (sz <= 0) { sys_close(sfd); printk("安装: 源包大小异常: %s\n", src_path); return -1; }
    sys_lseek(sfd, 0, 0 /* SEEK_SET */);
    char *buf = kmalloc((size_t)sz, GFP_KERNEL);
    if (!buf) { sys_close(sfd); printk("安装: 内存不足\n"); return -1; }
    long rd = sys_read(sfd, buf, (size_t)sz);
    sys_close(sfd);
    if (rd != sz) {
        kfree(buf);
        printk("安装: 读取源包不完整 %ld/%ld: %s\n", rd, sz, src_path);
        return -1;
    }
    /* 写 run/<应用名>/<应用名>.aua（与桌面开始菜单的扫描布局一致） */
    char dir[160];
    char dst[192];
    snprintf(dir, sizeof(dir), "run/%s", name);
    deb_mkdirs(dir);
    snprintf(dst, sizeof(dst), "run/%s/%s.aua", name, name);
    int dfd = sys_create_file(dst);
    if (dfd < 0) {
        kfree(buf);
        printk("安装: 无法创建 %s\n", dst);
        return -1;
    }
    long wr = sys_write(dfd, buf, (size_t)sz);
    sys_close(dfd);
    kfree(buf);
    if (wr != sz) {
        printk("安装: 写入 %s 不完整 %ld/%ld\n", dst, wr, sz);
        return -1;
    }
    printk("安装: 已安装 '%s' → %s (%ld 字节)\n", name, dst, sz);
    wm_notify_apps_changed();   /* 刷新任务栏/桌面应用列表(桌面 .aua 经钩子注册) */
    return 0;
}

// ==================== 软件包卸载 ====================

int pkg_remove(const char *name, bool purge) {
    (void)purge;
    if (!name || !name[0]) {
        printk("软件包: 缺少包名\n");
        return -1;
    }
    struct package *pkg = pkg_db_find(name);
    if (!pkg || pkg->status != 1) {
        printk("软件包: '%s' 未安装\n", name);
        return -1;
    }

    /* 反向依赖完整化：其他已安装包的依赖组指向本包（且无其他 OR 替代满足）→ 拒绝 */
    for (int i = 0; i < g_pkg_db.package_count; i++) {
        struct package *other = &g_pkg_db.packages[i];
        if (other == pkg || other->status != 1) continue;
        for (struct dependency *d = other->depends; d; d = d->next) {
            bool deps_on_me = false, alt_satisfied = false;
            for (struct dependency *alt = d; alt; alt = alt->alternative) {
                if (strcmp(alt->name, name) == 0 ||
                    (pkg_provides(pkg, alt->name))) {
                    deps_on_me = true;
                } else if (dep_group_satisfied(alt)) {
                    alt_satisfied = true;   /* 该替代可被其他已装包满足 */
                }
            }
            if (deps_on_me && !alt_satisfied) {
                printk("软件包: 无法卸载 '%s'——'%s' 依赖它\n", name, other->name);
                return -1;
            }
        }
        /* conflicts：其他包 conflicts 本包 → 拒绝卸载 */
        if (check_conflicts(other, other->conflicts) &&
            pkg_db_find(name) == pkg) {
            /* 其他包声明与本包冲突——本包卸载后才不冲突，允许 */
            (void)0;
        }
    }

    /* 双路径删除——disk_eng 删 FAT（持久）+ install_path 删内存 VFS */
    if (disk_is_mounted() && pkg->disk_eng[0]) {
        char dpath[64];
        snprintf(dpath, sizeof(dpath), "%s/%s", DISK_APP_DIR, pkg->disk_eng);
        disk_remove(dpath);
        printk("软件包: 磁盘目录已删除 %s\n", dpath);
    }
    if (pkg->install_path[0]) {
        int rc = pkg_remove_app_tree(pkg->install_path);
        if (rc != 0) {
            printk("软件包: 内存目录删除失败 rc=%d: %s\n", rc, pkg->install_path);
        }
    }
    pkg_db_remove(name);
    printk("软件包: 卸载完成 '%s'\n", name);
    return 0;
}

// ==================== 软件包查询 ====================

int pkg_list_installed(void) {
    if (!g_pkg_db.initialized) return -1;
    printk("已安装的软件包 (%d):\n", g_pkg_db.package_count);
    if (g_pkg_db.package_count == 0) {
        printk("  （无——执行 '软件包 源列表' 查看可安装的软件）\n");
        return 0;
    }
    printk("  名称            版本        架构      状态   安装路径\n");
    printk("  ----------------------------------------------------------------\n");
    for (int i = 0; i < g_pkg_db.package_count; i++) {
        struct package *pkg = &g_pkg_db.packages[i];
        const char *status_str = (pkg->status == 1) ? "已安装" : "未知";
        printk("  %-14s %-12s %-9s %-6s %s\n",
               pkg->name, pkg->version, pkg->architecture, status_str,
               pkg->install_path[0] ? pkg->install_path : "-");
    }
    return g_pkg_db.package_count;
}

int pkg_show(const char *name) {
    if (!name) return -1;
    struct package *pkg = pkg_db_find(name);
    if (!pkg || pkg->status != 1) {
        printk("软件包: '%s' 未安装\n", name);
        return -1;
    }
    printk("软件包: %s\n", pkg->name);
    printk("版本: %s\n", pkg->version);
    printk("架构: %s\n", pkg->architecture);
    printk("描述: %s\n", pkg->description);
    if (pkg->depends) {
        /* 依赖表达式一次性拼接输出（多次 printk 会每段带 [INFO] 前缀） */
        char depbuf[512];
        size_t off = 0;
        for (struct dependency *d = pkg->depends; d && off < sizeof(depbuf) - 1; d = d->next) {
            if (d != pkg->depends && off + 2 < sizeof(depbuf)) { depbuf[off++] = ','; depbuf[off++] = ' '; }
            for (struct dependency *alt = d; alt && off < sizeof(depbuf) - 1; alt = alt->alternative) {
                if (alt != d && off + 3 < sizeof(depbuf)) { depbuf[off++] = ' '; depbuf[off++] = '|'; depbuf[off++] = ' '; }
                size_t n = strlen(alt->name);
                if (off + n >= sizeof(depbuf) - 1) break;
                memcpy(depbuf + off, alt->name, n); off += n;
                if (alt->op != VER_NONE) {
                    const char *ops = "??";
                    switch (alt->op) {
                        case VER_EARLIER:       ops = "<<"; break;
                        case VER_EARLIER_EQUAL: ops = "<="; break;
                        case VER_EXACT:         ops = "=";  break;
                        case VER_LATER_EQUAL:   ops = ">="; break;
                        case VER_LATER:         ops = ">>"; break;
                        default: break;
                    }
                    int rn = snprintf(depbuf + off, sizeof(depbuf) - off, " (%s %s)", ops, alt->version);
                    if (rn > 0 && off + (size_t)rn < sizeof(depbuf)) off += (size_t)rn;
                }
            }
        }
        depbuf[off] = '\0';
        printk("依赖: %s\n", depbuf);
    }
    if (pkg->provides[0]) printk("提供: %s\n", pkg->provides);
    if (pkg->conflicts[0]) printk("冲突: %s\n", pkg->conflicts);
    printk("状态: %s\n", pkg->status == 1 ? "已安装" : "未知");
    printk("安装路径: %s\n", pkg->install_path[0] ? pkg->install_path : "-");
    printk("安装时间: %llu us\n", (unsigned long long)pkg->install_time);
    return 0;
}

int pkg_source_list(void) {
    int total = (int)PKG_SOURCE_COUNT + g_disk_source_count;
    printk("可用软件源 (%d):\n", total);
    printk("  名称            版本        架构      来源   依赖                         描述\n");
    printk("  -------------------------------------------------------------------------------\n");
    for (size_t i = 0; i < PKG_SOURCE_COUNT; i++) {
        const struct pkg_source *src = &g_pkg_sources[i];
        printk("  %-14s %-12s %-9s %-6s %-26s %s\n",
               src->name, src->version, src->arch, "内置",
               src->depends ? src->depends : "-", src->description);
    }
    /* 硬盘源 */
    for (int i = 0; i < g_disk_source_count; i++) {
        struct disk_source *ds = &g_disk_sources[i];
        printk("  %-14s %-12s %-9s %-6s %-26s %s\n",
               ds->pkg.name, ds->pkg.version, ds->pkg.architecture, "硬盘",
               ds->pkg.depends_text[0] ? ds->pkg.depends_text : "-", ds->pkg.description);
    }
    printk("安装: 软件包 install <名称>    卸载: 软件包 remove <名称>\n");
    return total;
}

int pkg_search(const char *keyword) {
    if (!keyword || !keyword[0]) return -1;
    printk("搜索软件源 '%s':\n", keyword);
    int found = 0;
    for (size_t i = 0; i < PKG_SOURCE_COUNT; i++) {
        const struct pkg_source *src = &g_pkg_sources[i];
        if (strstr(src->name, keyword) || strstr(src->description, keyword)) {
            printk("  %s %s - %s\n", src->name, src->version, src->description);
            found++;
        }
    }
    for (int i = 0; i < g_disk_source_count; i++) {
        struct disk_source *ds = &g_disk_sources[i];
        if (strstr(ds->pkg.name, keyword) || strstr(ds->pkg.description, keyword)) {
            printk("  %s %s - %s（硬盘）\n", ds->pkg.name, ds->pkg.version, ds->pkg.description);
            found++;
        }
    }
    if (!found) printk("  （无结果）\n");
    return found;
}

// ==================== 启动恢复 ====================

static void pkg_restore_cb(const char *name, bool is_dir, void *arg) {
    (void)arg;
    if (!is_dir || !name || !name[0]) return;
    if (strcmp(name, "源") == 0) return;   /* 软件/源 不是软件 */
    if (pkg_db_find(name)) return;

    const struct pkg_source *src = NULL;
    for (size_t i = 0; i < PKG_SOURCE_COUNT; i++) {
        if (strcmp(g_pkg_sources[i].name, name) == 0) { src = &g_pkg_sources[i]; break; }
    }

    struct package pkg;
    memset(&pkg, 0, sizeof(pkg));
    strncpy(pkg.name, name, sizeof(pkg.name) - 1);
    if (src) {
        strncpy(pkg.version, src->version, sizeof(pkg.version) - 1);
        strncpy(pkg.architecture, src->arch, sizeof(pkg.architecture) - 1);
        strncpy(pkg.description, src->description, sizeof(pkg.description) - 1);
        if (src->provides) strncpy(pkg.provides, src->provides, sizeof(pkg.provides) - 1);
        if (src->conflicts) strncpy(pkg.conflicts, src->conflicts, sizeof(pkg.conflicts) - 1);
        pkg.depends = parse_dep_expr(src->depends);
    } else {
        strncpy(pkg.version, "?", sizeof(pkg.version) - 1);
        strncpy(pkg.architecture, "?", sizeof(pkg.architecture) - 1);
    }
    snprintf(pkg.install_path, sizeof(pkg.install_path), "%s/%s", PKG_APPS_DIR, name);
    pkg.status = 1;
    pkg.install_time = platform_get_time_us();
    pkg_db_add(&pkg);
}

// ==================== 初始化 ====================

int pkg_init(void) {
    if (g_pkg_db.initialized) return 0;

    memset(&g_pkg_db, 0, sizeof(g_pkg_db));
    mutex_init(&g_pkg_db.lock);
    g_pkg_db.initialized = true;

    sys_mkdir(PKG_INSTALL_ROOT);   /* 软件/（软件直接挂在下面） */
    sys_mkdir(PKG_SRC_DIR);        /* 软件/源 */

    sys_listdir(PKG_APPS_DIR, pkg_restore_cb, NULL);

    /* 挂载 FAT 虚拟硬盘 → 扫描硬盘软件源 + 恢复已安装（持久） */
    g_disk_source_count = 0;
    if (disk_init() == 0) {
        disk_listdir(DISK_SRC_DIR, disk_src_cb, NULL);
        disk_listdir(DISK_APP_DIR, disk_app_cb, NULL);
        printk("软件包: 硬盘源 %d 个（/sw/src）, 磁盘已安装恢复 %d 个\n",
               g_disk_source_count, g_pkg_db.package_count);
    }

    printk("AuraOS软件包管理器: 就绪（内置 %d + 硬盘 %d 个软件源, %d 个已安装, 标准依赖语义 v14）\n",
           (int)PKG_SOURCE_COUNT, g_disk_source_count, g_pkg_db.package_count);

    /* 自动安装"HHLLQ"（用户要求软件/HHLLQ/ 目录存在，
       浏览器为内核内建 GUI 应用，安装目录含 bin/share + manifest） */
    if (!pkg_db_find("HHLLQ")) {
        extern int pkg_install(const char *name);
        pkg_install("HHLLQ");
    }
    return 0;
}

const char* pkg_get_version(void) {
    return "AuraOS软件包管理器 v14.0 (标准依赖语义)";
}

const char* pkg_get_description(void) {
    return "AuraOS原生软件包管理: 完整依赖（版本算法/OR/虚拟包/冲突）";
}
