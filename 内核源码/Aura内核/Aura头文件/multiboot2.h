/* ============================================================================
 * multiboot2.h — Multiboot2 引导信息契约（唯一定义处）
 * ----------------------------------------------------------------------------
 * 【原理·机制单一实现】
 *
 * 为什么要有这个头文件：
 *   原先 multiboot2 的【结构体定义】与【标签遍历逻辑】在 `内存探测.c` 与
 *   `内核入口.c` 里各写了一遍。后果不是"代码重复"这么轻：
 *   · 内存探测.c 的那份后来加了完整的边界校验（标签头≥8B、整体落在 info 区内、
 *     entry_size 合法才遍历）；
 *   · 内核入口.c 的那份【零校验】—— 按 tag->size 直接推进指针、按固定偏移读
 *     帧缓冲字段、模块路径串扫到 NUL 为止，畸形/短标签即可越界读、可把 tag 指针
 *     带出缓冲区甚至回绕。
 *   即"同一逻辑两份实现、加固只做了一份"。修复的要点不是给第二份也补一遍校验
 *   （那只是把两份都改成对的，下次仍会分叉），而是**消除第二份**。
 *
 * 借用 Linux 式原理（非代码）：引导期契约应由一份共享定义表达，所有消费者
 *   读同一份布局与同一套校验；Linux 用共享的 boot protocol 头表达同一意图。
 *   此处为自研实现：结构体 + 遍历校验 + 边界工具集中在本文件，
 *   两个消费者（内存探测.c、内核入口.c）只调用，不再各自定义。
 *
 * 布局依据：Multiboot2 规范 —— 标签 8 字节对齐，头部为 {type u32, size u32}，
 *   size 含头部自身。帧缓冲标签的字段偏移见 MB2_FB_* 常量。
 * ==========================================================================*/
#ifndef AURA_MULTIBOOT2_H
#define AURA_MULTIBOOT2_H

#include <stdint.h>
#include <stdbool.h>

/* ---- 标签类型（只列内核实际使用的） ---- */
#define MB2_TAG_END             0
#define MB2_TAG_CMDLINE         1
#define MB2_TAG_BOOTLOADER      2
#define MB2_TAG_MODULE          3
#define MB2_TAG_BASIC_MEM       4
#define MB2_TAG_MMAP            6
#define MB2_TAG_FRAMEBUFFER     8
#define MB2_TAG_EFI_MMAP        17

/* ---- 帧缓冲标签内的字段偏移（相对标签起点） ---- */
#define MB2_FB_ADDR_OFF         8      /* u64 物理地址 */
#define MB2_FB_PITCH_OFF        16     /* u32 */
#define MB2_FB_WIDTH_OFF        20     /* u32 */
#define MB2_FB_HEIGHT_OFF       24     /* u32 */
#define MB2_FB_BPP_OFF          28     /* u32 */
#define MB2_FB_TYPE_OFF         32     /* u32 */
/* 帧缓冲标签——按上列偏移读到 type 所需的最小 size */
#define MB2_FB_MIN_SIZE         (MB2_FB_TYPE_OFF + 4)

/* ---- 模块标签内的字段偏移 ---- */
#define MB2_MOD_START_OFF       8      /* u32 物理起始 */
#define MB2_MOD_END_OFF         12     /* u32 物理结束 */
#define MB2_MOD_STR_OFF         16     /* NUL 结尾路径串 */
#define MB2_MOD_MIN_SIZE        MB2_MOD_STR_OFF

/* ---- 已解析的引导器模块（引导契约的一部分，唯一定义处） ----
   历史：本结构原先在 内核入口.c 与 文件系统模块.c 各定义一份，靠"两处字段
   恰好一致"维持正确。抽出 用户态引导.c 时暴露出来（第三份没法
   再靠巧合维持），故收进本头 —— 模块表是引导器交进来的事实，本就该由引导
   契约定义。字段布局改动必须同时看内核入口.c 的填充代码。 */
#define MB2_MAX_MODULES         256    /* 模块表上限（80B × 256 ≈ 20KB bss） */

struct mb2_module {
    uint64_t start;        /* 内核虚拟地址（__mb2_stage 暂存区或 kmalloc 副本） */
    uint64_t size;         /* 字节数 */
    char     cmdline[64];  /* 引导器给的模块路径（即 VFS 相对路径） */
    /* 是否已从 __mb2_stage 转存到 kmalloc 副本。
       必须有这个显式标记，不能用"地址是否在高半区"来判断：__mb2_stage 本身就
       落在高半区（内核链接在 0xffffffff80000000+，暂存区是 0xffffffff81xxxxxx），
       用地址判据会把所有待转存的模块误判成"已转存"——实测踩到，
       表现是 [XFER] 应用包 0 个已转存，而 VFS 里注册的仍是指向暂存区的指针。 */
    uint8_t  copied;
};

/* ---- 信息块与标签 ---- */
struct mb2_info {
    uint32_t total_size;
    uint32_t reserved;
} __attribute__((packed));

struct mb2_tag {
    uint32_t type;
    uint32_t size;
} __attribute__((packed));

struct mb2_tag_mmap {
    struct mb2_tag tag;
    uint32_t entry_size;
    uint32_t entry_version;
    uint8_t  entries[];        /* entry_size 步进 */
} __attribute__((packed));

/* UEFI 内存描述符（UEFI 规范布局，按 descr_size 步进） */
struct efi_mem_desc {
    uint32_t type;
    uint32_t pad;
    uint64_t phys_start;
    uint64_t virt_start;
    uint64_t num_pages;        /* offset 24 */
    uint64_t attribute;
} __attribute__((packed));

struct mb2_tag_efi_mmap {
    struct mb2_tag tag;
    uint32_t descr_size;
    uint32_t descr_vers;
    uint8_t  data[];
} __attribute__((packed));

/* ============================================================================
 * 边界校验（唯一定义处）——所有消费者必须经此判断，不得自行推导
 * ==========================================================================*/

/* 已知 info 块范围：[base, base+total_size) */
static inline const uint8_t *mb2_end(const struct mb2_info *info) {
    return (const uint8_t *)info + info->total_size;
}

/* 标签头部是否完整可读（≥8B 且不越过 info 块末尾） */
static inline bool mb2_tag_hdr_ok(const struct mb2_tag *t,
                                  const struct mb2_info *info) {
    const uint8_t *p = (const uint8_t *)t;
    const uint8_t *end = mb2_end(info);
    if (p + sizeof(struct mb2_tag) > end) return false;
    return true;
}

/* 标签【整体】是否落在 info 块内，且 size >= 最小合法值（含头部，故 >=8）。
   返回 true 时 *out_size 为已校验的 size。 */
static inline bool mb2_tag_ok(const struct mb2_tag *t,
                              const struct mb2_info *info,
                              uint32_t min_size,
                              uint32_t *out_size) {
    if (!mb2_tag_hdr_ok(t, info)) return false;
    uint32_t sz = t->size;
    if (sz < 8 || sz < min_size) return false;
    const uint8_t *p = (const uint8_t *)t;
    if (p + sz > mb2_end(info)) return false;
    if (out_size) *out_size = sz;
    return true;
}

/* 推进到下一个标签（8 字节对齐）。前提：mb2_tag_ok 已通过，
   否则 size 不可信 —— 调用方必须先校验再调用本函数。 */
static inline const struct mb2_tag *mb2_tag_next(const struct mb2_tag *t,
                                                 uint32_t size) {
    return (const struct mb2_tag *)
           (((uintptr_t)t + size + 7u) & ~(uintptr_t)7u);
}

/* 在标签内安全读 u32/u64（仅用于已通过 mb2_tag_ok(min_size) 的标签） */
static inline uint32_t mb2_u32(const struct mb2_tag *t, uint32_t off) {
    return *(const uint32_t *)((const uint8_t *)t + off);
}
static inline uint64_t mb2_u64(const struct mb2_tag *t, uint32_t off) {
    return *(const uint64_t *)((const uint8_t *)t + off);
}

#endif /* AURA_MULTIBOOT2_H */
