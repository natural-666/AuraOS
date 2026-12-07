// ============================================================================
/* 注释规则：二字词语，四字成语，五字短语，极简明了，只述所为，不作解释。 */
// AuraOS 内存探测：E820 解析 + bitmap 页分配器 + 帧缓冲信息解析
// 功能: E820内存映射解析、页分配器初始化、帧缓冲信息解析
// 适配Aura调度引擎
// ============================================================================

#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>
#include <string.h>
#include "Aura内核唯一总契约头.h"
#include "multiboot2.h"   /* 引导契约唯一定义处 */

void page_allocator_init(void);

// E820内存映射条目
struct e820_entry {
    uint64_t base;
    uint64_t length;
    uint32_t type;
    uint32_t acpi;
} __attribute__((packed));

// 内存类型
#define E820_TYPE_USABLE        1
#define E820_TYPE_RESERVED      2
#define E820_TYPE_ACPI_RECLAIM  3
#define E820_TYPE_ACPI_NVS      4
#define E820_TYPE_BAD           5

// 内存区域结构
struct mem_region {
    uint64_t base;
    uint64_t size;
    uint32_t type;
};

/* 最大区域数。
   32 → 128。原值 32 在 UEFI(VirtualBox EFI mmap) 下【不够】:
   4GB 客户机的 EFI 映射条目通常在 40~60 条(大量小保留区/MMIO 空洞),
   前 32 条只累加到 2047MB 就填满数组, 后面整段 RAM 被静默丢弃 ——
   表现为顶栏"内存占用率"总量只显示 2.4G(实测可用仅 2047MB + 高半区 512MB),
   与虚拟机实际 4GB 明显不符。数组元素 16 字节, 128 项仅 2KB。 */
#define MAX_MEM_REGIONS 128

/* 溢出标志: 映射条目超过 MAX_MEM_REGIONS 时置位(不再静默丢弃) */
int g_mem_region_overflow = 0;

/* 内存图是否已解析过。
   【修复重复解析】启动器(multiboot2)可能【同时】给 mmap(5) 和 EFI mmap(17),
   原实现两个标签都解析 —— 同一批区间被登记两次, 区域表瞬间填满 128 项(溢出),
   且总量翻倍: 4GB 客户机实测报告 8153MB。只认第一份即可。 */
static int g_memmap_done = 0;

// 全局内存信息
static struct {
    struct mem_region regions[MAX_MEM_REGIONS];
    int region_count;
    uint64_t total_memory;
    uint64_t available_memory;
    uint64_t kernel_start;
    uint64_t kernel_end;
} g_memory_info = {0};

// 页分配器
#ifndef PAGE_SIZE
#define PAGE_SIZE 4096
#endif
// 64位系统理论最大物理内存：256TB (2^48字节)
#define MAX_PAGES (256ULL * 1024 * 1024 * 1024ULL * 1024ULL / PAGE_SIZE)

/* 位图存放的是【高半区虚拟地址】，不是物理地址。
   原实现 `page_bitmap = (uint8_t *)kernel_end`（kernel_end 是物理地址）——
   整个位图分配器因此隐式依赖"低半区恒等映射永远存在"。内核已链接在高半区，
   一旦低半区恒等映射被窄化/取消（pt_create_app_space 会拆大页），位图访问
   立即 #PF，而失败点还落在最热的分配/释放路径上。统一成高半区换算后，
   位图与 pt_page_ptr 等其它路径使用同一套寻址规则。 */
static uint8_t *page_bitmap = NULL;
/* 预留位图：与"已使用"分开记账。
   原先只有一张位图，"内核/引导器占用的页"与"分配器发出去的页"都是 1。
   于是任何一次误 free（双释放、释放恒等页、释放本不该还的地址）都会把
   预留页清成空闲，下一次分配就发出去 —— 直接把内核代码/页表/BOOT 区
   覆盖掉。预留位一旦置位，page_free 永久拒绝清除。 */
static uint8_t *page_reserved = NULL;
static uint64_t total_pages = 0;
static uint64_t used_pages = 0;
static uint64_t bitmap_size = 0;
/* 位图索引 -> 物理地址的基准（唯一被管理的最大可用 region 基址）。
   位图位 i 恒对应物理页 g_page_base + i*PAGE_SIZE。*/
static uint64_t g_page_base = 0;
#define MAX_ALLOC_ORDER 13  /* 支持 16MB 连续分配（真机2560x1600离屏=order 12），原 12 使 order 12 恰被拒 */

/* ============================================================================
 * 【如实标注】本文件的页分配器是【分阶位图】，不是伙伴系统
 * ----------------------------------------------------------------------------
 * 这里的 order 只有两个含义：
 *   · 分配：在 page_bitmap 中找一段【连续 2^order 个空闲位】（首次适配）；
 *   · 释放：把对应的 2^order 位清掉。
 * 它【没有】buddy 的拆分(split)与合并(coalesce)：释放后不会与相邻空闲块
 * 合成更大的块，分配也不会把大块劈成小块。所以：
 *   · 不存在"order>0 释放后只归还一块中的第一页"这种 buddy 语义问题——
 *     只要清位循环覆盖 2^order 位，整块就确实回到了空闲集；
 *   · 也不会因为"未合并"而浪费：连续分配靠位图重新扫描，不依赖空闲链。
 * 真正的伙伴系统在 内存管理模块.c（mm_init 之后由它接管运行期分配）；本文件只负责
 * 启动早期（buddy 未就绪）的位图分配，以及高位内存池的位图管理。
 * ==========================================================================*/

// Multiboot2标签类型
#define MB2_TAG_BOOTLOADER  2
#define MB2_TAG_MEMINFO     4
#define MB2_TAG_BOOTDEV     5
#define MB2_TAG_VBE         7
#define MB2_TAG_ELF_SECTIONS    9
#define MB2_TAG_APM         10
#define MB2_TAG_EFI_32      11
#define MB2_TAG_EFI_64      12
#define MB2_TAG_SMBIOS      13
#define MB2_TAG_ACPI_OLD    14
#define MB2_TAG_ACPI_NEW    15
#define MB2_TAG_NETWORK     16
#define MB2_TAG_EFI_BS      18
#define MB2_TAG_EFI_IMAGE_HANDLE    19
#define MB2_TAG_LOAD_BASE   21

// Multiboot2信息头
// Multiboot2标签头
// 内存信息标签
// 内存映射标签
// EFI 内存描述符 (UEFI 规范布局, 按 descr_size 步进)
// Multiboot2 EFI 内存映射标签 (类型 17)
// ============================================================================
// 帧缓冲信息 (Multiboot2 类型 8)
// ============================================================================

// 帧缓冲全局变量 (供 Aura显示.c 与用户态导出使用)
uint64_t g_fb_phys_addr  = 0;
uint64_t g_fb_virt_addr  = 0;
uint32_t g_fb_width      = 0;
uint32_t g_fb_height     = 0;
uint32_t g_fb_bpp        = 0;
uint32_t g_fb_pitch      = 0;
uint8_t  g_fb_type       = 0;  // 0=未初始化

// 内核启动命令行 (GRUB multiboot2 cmdline 标签, 类型 1)
#define BOOT_CMDLINE_MAX 512
char g_boot_cmdline[BOOT_CMDLINE_MAX] = {0};

// 终端模式标志: GRUB 内核参数含 "term=1" 时置位, 内核入口据此进入终端而非桌面
bool g_boot_terminal_mode = false;

// Multiboot2 帧缓冲标签结构
struct mb2_tag_framebuffer {
    struct mb2_tag tag;
    uint64_t fb_addr;         // 帧缓冲物理地址
    uint32_t fb_pitch;        // 每行字节数
    uint32_t fb_width;        // 宽度(像素)
    uint32_t fb_height;       // 高度(像素)
    uint8_t  fb_bpp;          // 每像素位数
    uint8_t  fb_type;         // 帧缓冲类型: 0=索引色, 1=RGB, 2=EGA文本
    uint16_t reserved;
} __attribute__((packed));

// 串口输出辅助宏
#define COM1_OUTB(val, port) \
    __asm__ __volatile__ ("outb %%al, %%dx" :: "a"(val), "d"(port))

// 解析E820内存映射 + 帧缓冲信息
/* ============================================================================
 * 【修复：不得静默伪造内存图】
 * ----------------------------------------------------------------------------
 * 原来两处兜底都做同一件事：设 regions[0] = {base 0, size 128MB, USABLE}
 * 【然后直接 return】—— 没有 printk、没有标志位。
 *
 * 为什么这是严重缺陷（本项目点名的"假成功"）：
 *   · 分配器会以物理 0 为基址管理 128MB。而物理 0 起是实模式 IVT/BIOS 数据，
 *     且该区间【可能根本不全是 RAM】—— 写它就是在写不存在或已被占用的内存；
 *   · get_available_memory() 会把编造的数字当真实值报给终端，
 *     真实原因（引导器没给标签 / total_size 非法）被完全掩盖；
 *   · 对照同文件 388-397 行：那边对"找不到可用区"用的是【打印 + 停机】。
 *     同一个文件里两种态度，说明不是设计选择而是遗漏。
 *
 * 修法：改为与 388-397 行一致的"打印诊断 + 停机"。若将来确实需要
 *   "无引导信息也能测"的模式，必须显式标注来源（例如 g_mem_info_faked=1）
 *   并在终端显示"内存图: 伪造/降级"，而不是让调用方无从分辨。
 * ==========================================================================*/
static void mem_info_fatal(const char *why) {
    printk("[MEM] 致命: 无法获得可信的内存图: %s\n", why);
    printk("[MEM] 拒绝继续 —— 用伪造的内存图启动只会得到一个随时写坏内存的假系统。\n");
    printk("[MEM] 检查: 引导器是否提供 multiboot2 mmap(6) 或 EFI mmap(17) 标签?\n");
    for (;;) { __asm__ __volatile__("cli; hlt"); }
}

void parse_e820_map(uint64_t mb2_info_addr) {
    if (mb2_info_addr == 0 || mb2_info_addr > 0x100000000ULL) {
        /* 无效的 multiboot2 信息指针 —— 不再伪造默认值，如实停机 */
        mem_info_fatal("multiboot2 信息指针无效");
    }

    struct mb2_info *info = (struct mb2_info *)mb2_info_addr;

    /* 安全检查: 验证 mb2_info 的 magic */
    if (info->total_size == 0 || info->total_size > 0x10000) {
        COM1_OUTB('B', 0x3F8); /* bad size */
        mem_info_fatal("multiboot2 信息块 total_size 非法");
    }

    struct mb2_tag *tag = (struct mb2_tag *)((uint8_t *)info + 8);
    /* 【原理③·边界立即拒绝】把 multiboot2 标签区当作【不可信输入】。
       借用 Linux 式原理（非代码）：校验必须在数据进入系统的最外沿完成，且
       "任何一条不满足即拒绝"，不得让畸形值带着默认语义继续往下走。
       这里的总上界 = info + total_size（total_size 已在上方限制到 ≤64KB）。 */
    uint8_t *const tag_limit = (uint8_t *)info + info->total_size;

    g_memory_info.region_count = 0;
    g_memory_info.total_memory = 0;
    g_memory_info.available_memory = 0;

    /* 遍历所有标签
       ========================================================================
       【修复"使用先于校验"】
       原写法是 `while (tag->type != MB2_TAG_END)` —— 循环条件本身就在读
       tag->type，而边界检查在【循环体内】。当某个合法 size 恰好把指针推到
       tag_limit 时，下一轮的条件判断读的就是信息块末尾【之后】的 4 字节
       （越界读）。循环体内那句注释自己写明"畸形 size 会把 tag 指针带出缓冲区，
       下一轮 while 即越界读 tag->type"，却只修了体内、没修条件 ——
       加固只做了一半。
       对照 内核入口.c 的同类循环：那边是"先 mb2_tag_hdr_ok 再读 tag->type"，
       同一逻辑两份实现、加固只做了一份。
       修法：改为 for(;;) + 体内先校验再判断 type，与 内核入口.c 同构。
       ====================================================================== */
    for (;;) {
        /* ① 先确认头部本身在标签区内（才能安全读 type/size） */
        if ((uint8_t *)tag + sizeof(*tag) > tag_limit) break;
        /* ② 再看是不是结束标签（安全：头部已校验） */
        if (tag->type == MB2_TAG_END) break;
        /* ③ 长度合法且整体落在标签区内 */
        if (tag->size < 8 || (uint8_t *)tag + tag->size > tag_limit) {
            COM1_OUTB('T', 0x3F8);      /* 诊断: 畸形标签长度 -> 停止解析 */
            break;
        }
        /* 已有内存图: 另一个(等价)内存映射标签整体跳过, 见 g_memmap_done 注释 */
        if ((tag->type == MB2_TAG_MMAP || tag->type == MB2_TAG_EFI_MMAP) && g_memmap_done) {
            tag = (struct mb2_tag *)((uint8_t *)tag + ((tag->size + 7) & ~7));
            continue;
        }

        if (tag->type == MB2_TAG_MMAP) {
            struct mb2_tag_mmap *mmap = (struct mb2_tag_mmap *)tag;
            /* 【原理③】entry_size 必须已定义，且整条 mmap 头（16B）必须在标签内。
               原实现 `(tag->size - 16) / mmap->entry_size`：
                 · entry_size == 0  -> 除零 #DE（发生在 idt_init 之前，
                   叠加 isr_0 空实现 => 死循环，见"异常入口"不变式）；
                 · tag->size  < 16  -> 无符号下溢成天文数字 -> 越界遍历。
               拒绝阈值取 sizeof(e820_entry)（20B）作为最小合法项宽下界。 */
            if (tag->size < 16 || mmap->entry_size < sizeof(struct e820_entry)) {
                COM1_OUTB('M', 0x3F8);  /* 诊断: mmap 项宽非法 -> 跳过该标签 */
            } else {
            int num_entries = (int)((tag->size - 16) / mmap->entry_size);

            for (int i = 0; i < num_entries; i++) {
                struct e820_entry *entry = (struct e820_entry *)((uint8_t *)mmap->entries + i * mmap->entry_size);

                /* 统计与区域表解耦: 表满时仍要把总量/可用量累加完,
                   否则"物理可用"会被截断成与页池同量级, 上层无法解释真实内存图。 */
                g_memory_info.total_memory += entry->length;
                if (entry->type == E820_TYPE_USABLE) {
                    g_memory_info.available_memory += entry->length;
                }

                if (g_memory_info.region_count < MAX_MEM_REGIONS) {
                    g_memory_info.regions[g_memory_info.region_count].base = entry->base;
                    g_memory_info.regions[g_memory_info.region_count].size = entry->length;
                    g_memory_info.regions[g_memory_info.region_count].type = entry->type;
                    g_memory_info.region_count++;
                } else if (!g_mem_region_overflow) {
                    g_mem_region_overflow = 1;
                    COM1_OUTB('R', 0x3F8);
                }
            }
            g_memmap_done = 1;   /* 内存图已建立: 后续等价标签整体跳过 */
            }   /* end else: 项宽合法才遍历（原理③） */
        }

        // 解析 EFI 内存映射标签 (类型 17) —— Limine UEFI 模式只给此标签,
        // 不给 tag 5 mmap。若无此分支, UEFI 下 region_count=0 -> 伙伴系统空
        // -> kmalloc 返回 NULL -> 模块转拷失败 -> 在 idt_init 前 #PF -> triple fault
        if (tag->type == MB2_TAG_EFI_MMAP) {
            struct mb2_tag_efi_mmap *emmap = (struct mb2_tag_efi_mmap *)tag;
            /* ================================================================
             * 【修复：descr_size 不能在读取它之前被使用，且不得抬高】
             * ----------------------------------------------------------------
             * 原实现有两个错叠在一起：
             *   ① 第 226 行先读 emmap->descr_size（偏移 8），而第 229 行才判
             *      tag->size < 16 —— 而循环顶只保证头部 8 字节完整。
             *      即"使用先于校验"：标签只给 8 字节时就会读到标签之外。
             *   ② 把小于 sizeof(efi_mem_desc) 的 descr_size【抬高】到
             *      sizeof(efi_mem_desc)，再按其步进遍历。固件若按更小的项宽
             *      给表（规范允许），抬高会让遍历【整段错位】——
             *      把保留区/MMIO 当成可用 RAM 交给页分配器，最坏是往 MMIO 写。
             *
             * 正确做法（与同文件 154-157 行自己写下的纪律一致：
             *   "任何一条不满足即拒绝，不得让畸形值带着默认语义继续往下走"）：
             *   · 先判 tag->size 是否够容纳完整头部（16B），再读字段；
             *   · descr_size 不合法（< 结构体大小）就【跳过该标签并诊断】，
             *     而不是抬高后再解析。
             * ============================================================== */
            if (tag->size < 16) {
                COM1_OUTB('E', 0x3F8);  /* 诊断: EFI mmap 标签头不完整 -> 跳过 */
                tag = (struct mb2_tag *)((uint8_t *)tag + ((tag->size + 7) & ~7));
                continue;
            }
            uint32_t descr_size = emmap->descr_size;   /* 头部已校验，此处读取安全 */
            if (descr_size < (uint32_t)sizeof(struct efi_mem_desc)) {
                /* 不抬高：项宽小于本内核理解的结构体就【跳过】并诊断。
                   抬高会让步进与固件实际布局不一致 -> 整段解析错位。 */
                COM1_OUTB('e', 0x3F8);
                tag = (struct mb2_tag *)((uint8_t *)tag + ((tag->size + 7) & ~7));
                continue;
            }
            int num_entries = (int)((tag->size - 16) / descr_size);
            for (int i = 0; i < num_entries; i++) {
                struct efi_mem_desc *d =
                    (struct efi_mem_desc *)((uint8_t *)emmap->data + (uint64_t)i * descr_size);
                uint64_t base = d->phys_start;
                uint64_t len  = d->num_pages * PAGE_SIZE;
                if (len == 0) continue;
                uint32_t e820_type;
                switch (d->type) {
                    /* loader / boot-services / conventional 皆为可用 RAM
                       (boot services 已退出, 可回收; 内核/模块加载区由
                       page_allocator_init 按物理基址预留, 不会被分配覆盖) */
                    case 1: case 2: case 3: case 4: case 7:
                        e820_type = E820_TYPE_USABLE; break;
                    case 9:  e820_type = E820_TYPE_ACPI_RECLAIM; break;
                    case 10: e820_type = E820_TYPE_ACPI_NVS; break;
                    default: e820_type = E820_TYPE_RESERVED; break;
                }
                g_memory_info.total_memory += len;
                if (e820_type == E820_TYPE_USABLE)
                    g_memory_info.available_memory += len;
                if (g_memory_info.region_count < MAX_MEM_REGIONS) {
                    g_memory_info.regions[g_memory_info.region_count].base = base;
                    g_memory_info.regions[g_memory_info.region_count].size = len;
                    g_memory_info.regions[g_memory_info.region_count].type = e820_type;
                    g_memory_info.region_count++;
                } else if (!g_mem_region_overflow) {
                    g_mem_region_overflow = 1;
                    COM1_OUTB('R', 0x3F8);
                }
            }
            g_memmap_done = 1;   /* 内存图已建立: 后续等价标签整体跳过 */
        }

        // 解析帧缓冲信息标签 (类型 8)
        if (tag->type == MB2_TAG_FRAMEBUFFER) {
            /* 【修复】必须校验标签长度。
               循环顶只保证 8 字节头部；畸形标签（size=8）会让下面读到标签
               之外，把相邻内存当 fb_addr/宽/高/pitch —— 后续 fbcon 会按天文
               数字尺寸映射与绘制，表现为"全黑/启动即崩"，且日志里看不出
               根因是引导器给的标签坏了。
               用统一的最小长度常量（multiboot2.h 单一真值源），不手写魔数。 */
            if (!mb2_tag_ok(tag, info, MB2_FB_MIN_SIZE, NULL)) {
                COM1_OUTB('f', 0x3F8);      /* 诊断: 帧缓冲标签不完整 -> 跳过 */
            } else {
                const struct mb2_tag_framebuffer *fb_tag =
                    (const struct mb2_tag_framebuffer *)tag;

                g_fb_phys_addr = fb_tag->fb_addr;
                g_fb_width     = fb_tag->fb_width;
                g_fb_height    = fb_tag->fb_height;
                g_fb_bpp       = fb_tag->fb_bpp;
                g_fb_pitch     = fb_tag->fb_pitch;
                g_fb_type      = fb_tag->fb_type;

                /* 串口调试: 发送 'F' 表示检测到帧缓冲 */
                COM1_OUTB('F', 0x3F8);
            }
        }

        // 解析内核命令行标签 (类型 1): GRUB 传给内核的参数
        /* 阶段2（内核入口.c）已经在引导早期解析过 cmdline，
           这里只做【兜底】：仅在为空时写入。理由：两份实现各自维护长度/
           边界规则，谁最后跑谁覆盖 —— 一旦规则不一致，出现"某开关时灵
           时不灵"极难定位。优先级固定为：早期那份（阶段2）> 这份（阶段7）。 */
        if (tag->type == MB2_TAG_CMDLINE && g_boot_cmdline[0] == 0) {
            const char *s = (const char *)(tag + 1);
            uint32_t len = (tag->size > 8) ? (tag->size - 8) : 0;
            if (len >= BOOT_CMDLINE_MAX) len = BOOT_CMDLINE_MAX - 1;
            for (uint32_t i = 0; i < len; i++) g_boot_cmdline[i] = s[i];
            g_boot_cmdline[len] = 0;
            /* ================================================================
             * 【删除重复的终端模式判定与死变量】
             * 原来这里是：
             *     if (strstr(g_boot_cmdline, "term=1") != NULL)
             *         g_boot_terminal_mode = true;
             * 两处问题：
             *   ① g_boot_terminal_mode 【全仓库只写不读】—— 真正的判定在
             *      内核入口.c（按 token 边界匹配）。一个写了没人读的变量
             *      会让读者以为"终端模式在这里决定"。
             *   ② strstr 是【子串】匹配，于是 "noterm=1" / "xterm=1" 都会
             *      置真 —— 而 noterm 恰恰是"关闭终端"的诊断开关，语义完全相反。
             * 终端模式判定只保留 内核入口.c 的那一处（token 边界匹配）。
             * ============================================================== */
        }

        // 下一个标签 (8字节对齐)
        tag = (struct mb2_tag *)((uint8_t *)tag + ((tag->size + 7) & ~7));
    }
}

// 查询内核命令行是否包含某选项。opt 为空格分隔的 token，支持 name=value 形式。
// 用于 gate 危险功能（如 'mouse' 开启 PS/2 鼠标数据流），默认安全关闭。
bool boot_cmdline_has(const char *opt) {
    const char *p = g_boot_cmdline;
    size_t olen = 0;
    while (opt[olen]) olen++;
    while (*p) {
        while (*p == ' ' || *p == '\t') p++;
        if (*p == 0) break;
        // 比较 token 前缀
        int match = 1;
        for (size_t i = 0; i < olen; i++) {
            if (p[i] != opt[i]) { match = 0; break; }
        }
        if (match) {
            char c = p[olen];
            if (c == ' ' || c == '\t' || c == '=' || c == 0) return true;
        }
        while (*p && *p != ' ' && *p != '\t') p++;
    }
    return false;
}

// 内存初始化
void memory_init(uint64_t mb2_info) {
    // 解析E820内存映射 (同时解析帧缓冲信息)
    parse_e820_map(mb2_info);

    // 设置内核地址范围 (需要在链接脚本中定义)
    extern char _kernel_start[], _kernel_end[];
    /* 高半区内核 虚拟地址 = 物理 + AURA_HIGHHALF_OFFSET
       （偏移取自 Aura内核唯一总契约头.h 的单一真值源，不再是本文件第 6 份手写副本）。
       page_allocator_init 用物理基址(g_page_base)做内核页预留, 故这里必须
       存物理地址; 否则 koff 无符号下溢 -> 内核页不预留 -> 分配器覆盖内核。 */
    uint64_t khigh_off = AURA_HIGHHALF_OFFSET;
    uint64_t ks = (uint64_t)_kernel_start;
    uint64_t ke = (uint64_t)_kernel_end;
    if (ks >= khigh_off) { ks -= khigh_off; ke -= khigh_off; }
    g_memory_info.kernel_start = ks;
    g_memory_info.kernel_end = ke;

    // page_allocator_init 由调用方统一调用一次（内核入口.c），
    // 避免重复初始化导致保留位被 memset 清空、内核页可被分配。
}

/* ---- 位图位操作：全文件唯一实现（避免 8 处手写位运算各写错一位） ---- */
static inline bool page_bit_test(const uint8_t *bm, uint64_t i) {
    return bm && (bm[i >> 3] & (uint8_t)(1u << (i & 7))) != 0;
}
static inline void page_bit_set(uint8_t *bm, uint64_t i) {
    if (bm) bm[i >> 3] |= (uint8_t)(1u << (i & 7));
}
static inline void page_bit_clear(uint8_t *bm, uint64_t i) {
    if (bm) bm[i >> 3] &= (uint8_t)~(1u << (i & 7));
}

/* 把一段物理区间标为"预留"：既占位（不参与分配）又不可释放。
   所有"不属于分配器"的内存都必须走这里：内核映像、引导期 BOOT 区、
   应用栈/堆窗口带、顶部保护带、位图自身、以及 E820 里非 USABLE 的
   MMIO/ACPI/固件区与帧缓冲。
   区间会被钳制到分配器管理范围 [g_page_base, g_page_base+total_pages*4K)，
   物理地址溢出（lo>hi）或完全在范围外时安全返回。 */
static void page_mark_reserved(uint64_t phys_lo, uint64_t phys_hi) {
    if (!page_reserved || phys_hi <= phys_lo) return;
    if (phys_hi <= g_page_base) return;
    uint64_t lo = (phys_lo > g_page_base) ? (phys_lo - g_page_base) : 0;
    uint64_t hi = phys_hi - g_page_base;
    /* total_pages ≤ 1M（初始化时已钳制），乘 4096 不会溢出 */
    uint64_t limit = total_pages * PAGE_SIZE;
    if (lo >= limit) return;
    if (hi > limit) hi = limit;
    uint64_t p0 = lo >> PAGE_SHIFT;
    uint64_t p1 = (hi + PAGE_SIZE - 1) >> PAGE_SHIFT;
    if (p1 > total_pages) p1 = total_pages;
    for (uint64_t i = p0; i < p1; i++) {
        page_bit_set(page_reserved, i);
        page_bit_set(page_bitmap, i);
    }
}

/* 如实呈现用: 引导器报告的全部可用物理内存(含页池未纳入的高位段)。
   页池只管理 physmap 覆盖的部分(物理 0~AURA_PHYSMAP_LIMIT，现为 4GB),
   所以 mem_get_total_bytes() 会明显小于本函数返回值。上层(free/内存面板)可用两者之差
   解释"为什么 8GB 机器只显示 3.x GB", 而不是让用户以为统计坏了。 */
uint64_t mem_phys_usable_bytes(void) { return g_memory_info.available_memory; }

// 页分配器初始化
void page_allocator_init(void) {
    /* 只选择【内核 0-4GB 恒等映射可访问】的可用 region。
       原实现选"最大 region"，大内存真机(16GB)下最大 region 常落在 >4GB 高位，
       g_page_base 变高位 → mem_map/分配的内存都在高物理地址，而内核恒等映射
       只有 0-4GB，访问高位内存 page fault → 启动卡死/黑屏。
       改为在低 4GB 内选最大可用 region，保证所有分配的内存恒等映射可访问。
       (AuraOS 暂不实现高内存映射，高位物理内存不使用。) */
    /* 页池上限 2GB -> 4GB。
       physmap(PML4[510] => 0xFFFFFF8000000000) 覆盖物理 0..4GB 的线性映射，
       >=2GB 的页由 page_address() 转到新窗口，不再回绕成 0。
       建立 physmap 必须早于任何 page_alloc_*：其页表页是静态数组，
       但页池从这之后开始发页，之后分配的页才可能落在 2GB 以上。
       cmdline 加 mem_hi=0 退回旧的 2GB 上限（大内存异常时的二分开关）。 */
    uint64_t pool_limit = boot_cmdline_has("mem_hi=0") ? 0x80000000ULL : AURA_PHYSMAP_LIMIT;
    if (pool_limit > AURA_PHYSMAP_LIMIT) pool_limit = AURA_PHYSMAP_LIMIT;
    pt_physmap_init();

    uint64_t max_usable = 0;
    uint64_t max_base = 0;

    for (int i = 0; i < g_memory_info.region_count; i++) {
        uint64_t rbase = g_memory_info.regions[i].base;
        uint64_t rsize = g_memory_info.regions[i].size;
        if (g_memory_info.regions[i].type != E820_TYPE_USABLE) continue;
        /* region 必须落在 physmap 覆盖范围内（物理 0..4GB） */
        if (rbase >= pool_limit) continue;
        /* 上界钳到 pool_limit。
           【修复回绕】原写法 `rbase + rsize > LIMIT`：
           固件若给出 rsize 接近 2^64 的畸形项，rbase+rsize 会【回绕】成小值，
           判据为假 ⇒ 钳制被跳过 ⇒ total_pages 被截到 1048576(4GB) ⇒
           页分配器发出【不存在的物理页】，写它即越界/踩 MMIO。
           减法形式不存在回绕：rsize > LIMIT - rbase 就说明越界。 */
        if (rsize > pool_limit - rbase)
            rsize = pool_limit - rbase;
        if (rsize > max_usable) {
            max_usable = rsize;
            max_base = rbase;
        }
    }

    if (max_usable == 0) {
        /* 【不得静默失败】原实现静默 return: 不设 g_page_base(留 0)、
           不设 total_pages(留 0) ⇒ 后续 mm_init(0) 被抬到 MIN_PAGE_COUNT=256
           ⇒ 全系统只剩 1MB 页池，而调用方毫无察觉、不报错。
           现在把"缺内存"变成可诊断的显式失败并停机 —— 继续跑只会得到一个
           随时 OOM 的假系统，比停下更难排查。 */
        printk("[MEM] 致命: 低 4GB 内找不到任何可用内存 region\n");
        printk("[MEM] (memory_init 是否已解析 multiboot2/EFI mmap? 引导器是否给了标签?)\n");
        for (;;) { __asm__ __volatile__("cli; hlt"); }
    }

    g_page_base = max_base;

    // 计算页数
    total_pages = max_usable / PAGE_SIZE;
    /* 限制最大页数，防止 bitmap 越界 */
    if (total_pages > 1048576) total_pages = 1048576; /* 最多4GB */
    bitmap_size = (total_pages + 7) / 8;
    /* 【诊断】页池规模: 离屏 1920x1080 需要 2048 个连续页(order 11) */
    printk("[MEM] 页池: base=0x%lx usable=%lu MB pages=%lu regions=%d%s\n",
           (unsigned long)g_page_base, (unsigned long)(max_usable / (1024 * 1024)),
           (unsigned long)total_pages, (int)g_memory_info.region_count,
           g_mem_region_overflow ? "  [区域表溢出: 内存图不完整, 总量偏低]" : "");
    /* 【诊断】物理可用总量 vs 页池规模 —— 两者的差额就是"未被页池纳入"的 RAM,
       也是内存面板只显示 2.x GB 而机器配置 4GB 的原因。 */
    printk("[MEM] 物理可用(引导器报告)=%lu MB, 页池=%lu MB, 差额=%lu MB\n",
           (unsigned long)(g_memory_info.available_memory / (1024 * 1024)),
           (unsigned long)(max_usable / (1024 * 1024)),
           (unsigned long)((g_memory_info.available_memory > max_usable)
                           ? (g_memory_info.available_memory - max_usable) / (1024 * 1024) : 0));

    /* 位图放在内核映像之后。
       bm_phys 是【物理地址】，用作指针前必须加高半区偏移。
       下面的"位图自身占用"标记仍要用物理地址计算，故保留 bm_phys 变量。
       现在需要两张位图（已用 + 预留），容量按两倍预估。 */
    uint64_t bm_phys = g_memory_info.kernel_end;
    if (bm_phys > 0x3FFFFFFFULL) {
        /* 位图物理地址本身超出 1GB 映射区 —— 收缩已无意义，
           原实现 0x3FFFFFFF - page_bitmap 会下溢成天文数字，后续
           memset 直接崩溃。 */
        printk("[MEM] 致命: 页位图地址 0x%lx 超出 1GB 映射区\n",
               (unsigned long)bm_phys);
        for (;;) { __asm__ __volatile__("cli; hlt"); }
    }
    {
        uint64_t bm_space = 0x3FFFFFFFULL - bm_phys;   /* 内核映像后可用空间 */
        /* 两张位图平铺：第一张已用、第二张预留，故每张最多一半 */
        if (bitmap_size > bm_space / 2) {
            bitmap_size = bm_space / 2;
            if (bitmap_size < 256) {
                printk("[MEM] 致命: 位图可用空间仅 %lu 字节, 无法管理任何页\n",
                       (unsigned long)bitmap_size);
                for (;;) { __asm__ __volatile__("cli; hlt"); }
            }
            total_pages = bitmap_size * 8;
            bitmap_size = (total_pages + 7) / 8;
        }
    }

    page_bitmap   = (uint8_t *)aura_phys_to_virt(bm_phys);
    page_reserved = page_bitmap + bitmap_size;

    // 清空两张位图（所有页空闲、无预留）
    memset(page_bitmap, 0, bitmap_size);
    memset(page_reserved, 0, bitmap_size);

    /* 修复：保护标记按「最大 region 内偏移」计算，不再假设
       base == kernel_start（原实现从位图位 0 开始标记内核，
       仅当内核恰好在 region 开头时才保护到内核本身；
       否则 page_alloc 会把内核代码/位图自身所在的页分配出去，
       造成覆盖内核、账本损坏、双重分配）。 */
    /* 修复：保护标记按「最大 region 内偏移」计算，不再假设
       base == kernel_start；否则 page_alloc 会把内核代码/位图自身所在的页
       分配出去，造成覆盖内核、账本损坏、双重分配。
       所有"不归分配器"的页统一走 page_mark_reserved()：
       它同时置"已用"与"预留"两位，page_free 之后再也清不掉。 */
    if (g_memory_info.kernel_end > g_memory_info.kernel_start)
        page_mark_reserved(g_memory_info.kernel_start, g_memory_info.kernel_end);

    /* 位图自身占用：两张位图紧跟内核映像之后（bm_phys 起，共 2 段） */
    page_mark_reserved(bm_phys, bm_phys + 2 * bitmap_size);

    /* -修复：保留 BOOT 低半区(链接脚本 BOOT 内存 1MB-16MB)。
       该区承载 pml4_table/pdpt_table/pd_table*[0..3]/pdpt_high/pd_high*[01]
       (页表)、32位/64位临时栈、AP 每核栈(ap_stacks, 8MB) 等引导期内存，
       其物理地址落在 0x100000..0x1000000。原实现只保留内核本体(16MB+)与
       位图自身，未保留此区 → page_alloc_contig 首块恒落 0x100000(正是
       pml4_table)，mm_init 对 mem_map 的 memset 清零活动页表+内核栈 →
       返回地址被改写成垃圾 → #PF/triple fault(实测 mm_init 卡在 memset)。
       现在把整段 BOOT 区标为已用，分配器从此只在 16MB+ 处发页。 */
    page_mark_reserved(0x100000ULL, 0x1000000ULL);

    /* 【应用栈/堆窗口带预留 [120MB,256MB)】
       应用的栈/堆不是分配器发的页, 而是加载器按 base 相对偏移算出的固定地址窗
       (栈=base+103~104MB, 堆=base+168~216MB, 见 aura加载器.c PROG_STACK_TOP/
       PROG_HEAP_*), 并直接以恒等映射裸写 RAM —— 其中 elf_run_buffer 每次加载
       都会 memset 整个 1MB 栈窗。这些窗口若不从分配器预留, 内核 kmalloc 的存活
       数据(ISO 模块副本/dentry 缓存等)就可能恰好落在窗内, 被清栈一扫而空:
       实测桌面引擎(BASE=35MB, 栈窗[138,139MB))首次加载即把落在此窗的内核数据
       清零 → 终端模块崩溃(-2) → 其 VFS 模块副本损坏 → "读取失败"死循环。
       base∈[24,80MB) 的所有应用: 栈窗⊂[127,184MB), 堆窗⊂[192,251MB),
       本带 [120,256MB) 全覆盖; MMAP_AREA(内存区域.c)恰好从 256MB 起, 无缝衔接。
       (base 更高的应用堆窗会超出 256MB —— 当前无此应用, 引入时须同步扩本带。) */
    /* 应用栈/堆窗口带 [120MB,256MB) —— 见上方说明 */
    page_mark_reserved(0x07800000ULL, 0x10000000ULL);

    /* 【顶部预留】[1792MB, 2048MB) 紧邻 2GB 显存/设备区。
       实测大块离屏缓冲落在该区后，一次超大 memset 会把同区的 ISO 模块副本
       清零（引擎/终端/字库读回全 0）。该区不进入分配器，模块副本与离屏
       缓冲都落到更低地址，避开这条破坏路径。 */
    page_mark_reserved(0x70000000ULL, 0x80000000ULL);

    /* 【修复】E820 里所有【非 USABLE】段（MMIO / ACPI / 固件保留）。
       原实现只挑最大的 USABLE region 当页池，却没有把落在该 region 内
       的非 USABLE 子区间排除 —— region 中间若有 MMIO/ACPI 空洞，位图会
       把"设备寄存器区"当空闲页发出去，一次写入就能让机器失联。
       顺带覆盖 g_fb_phys_addr：帧缓冲不在 E820 里，必须单独预留。 */
    for (int i = 0; i < g_memory_info.region_count; i++) {
        if (g_memory_info.regions[i].type == E820_TYPE_USABLE) continue;
        uint64_t rb = g_memory_info.regions[i].base;
        uint64_t rs = g_memory_info.regions[i].size;
        if (rs == 0 || rb + rs < rb) continue;      /* 畸形项（溢出）：跳过 */
        page_mark_reserved(rb, rb + rs);
    }
    if (g_fb_phys_addr && g_fb_pitch && g_fb_height) {
        uint64_t fb_len = (uint64_t)g_fb_pitch * (uint64_t)g_fb_height;
        if (fb_len && g_fb_phys_addr + fb_len > g_fb_phys_addr)
            page_mark_reserved(g_fb_phys_addr, g_fb_phys_addr + fb_len);
    }

    // 精确统计已用页数
    used_pages = 0;
    for (uint64_t i = 0; i < total_pages; i++)
        if (page_bit_test(page_bitmap, i)) used_pages++;
}

/* CPU 占用优化: 原先每次分配都从位 0 线性扫到 total_pages(最多约 1M 位)，
   大 mmap 逐页分配会退化成 O(N²)。用 next-fit 游标记住上次位置，扫描仍会
   绕回完整一圈，保证不漏任何空闲页；page_free 回退游标以便复用刚释放的页。 */
static uint64_t g_page_alloc_hint = 0;

// 分配一页（位图位 i 恒对应 g_page_base + i*PAGE_SIZE）
void* page_alloc(void) {
    uint64_t n = total_pages;
    uint64_t start = g_page_alloc_hint;
    if (start >= n) start = 0;
    for (uint64_t k = 0; k < n; k++) {
        uint64_t i = start + k;
        if (i >= n) i -= n;                 /* 绕回位图开头 */
        if (page_bit_test(page_bitmap, i)) continue;
        page_bit_set(page_bitmap, i);
        used_pages++;
        g_page_alloc_hint = i + 1;
        return (void *)(g_page_base + i * PAGE_SIZE);
    }
    return NULL;  // 无可用页
}

// 释放一页
void page_free(void *page) {
    if (!page) return;
    uint64_t addr = (uint64_t)page;

    // 有效性检查——必须落在管理 region 内、页对齐、且确实已分配
    if (addr < g_page_base) return;
    uint64_t off = addr - g_page_base;
    if (off >= total_pages * PAGE_SIZE) return;
    if (off & (PAGE_SIZE - 1)) return;

    uint64_t i = off >> PAGE_SHIFT;
    /* 【修复】预留页（内核映像/BOOT/MMIO/帧缓冲/窗口带）永久不可释放。
       原实现只看"已用"位：任何一次误 free（双释放、释放恒等页、调用方
       算错地址）都会把预留页清成空闲，下一次分配直接发出去 —— 覆盖内核
       或页表，且现场早已离开故障点。这里只报一次，避免热路径日志风暴。 */
    if (page_bit_test(page_reserved, i)) {
        static bool warned = false;
        if (!warned) {
            warned = true;
            printk("[MEM] 拒绝释放预留页: 0x%lx（预留页不属于分配器）\n",
                   (unsigned long)addr);
        }
        return;
    }
    if (page_bit_test(page_bitmap, i)) {
        page_bit_clear(page_bitmap, i);
        if (used_pages > 0) used_pages--;
        if (i < g_page_alloc_hint) g_page_alloc_hint = i;   /* 下次分配可复用 */
    }
}

// 分配 2^order 个连续页（供 >4KB 大对象使用，物理连续）
void *page_alloc_order(unsigned int order) {
    if (order > MAX_ALLOC_ORDER) return NULL;
    uint64_t pages = 1ULL << order;
    if (pages > total_pages) return NULL;

    uint64_t i = 0;
    while (i + pages <= total_pages) {
        uint64_t j = i;
        while (j < i + pages) {
            if (page_bit_test(page_bitmap, j)) break; /* 占用/预留 */
            j++;
        }
        if (j == i + pages) {
            /* 找到连续 pages 个空闲位 */
            for (uint64_t k = i; k < i + pages; k++)
                page_bit_set(page_bitmap, k);
            used_pages += pages;
            return (void *)(g_page_base + i * PAGE_SIZE);
        }
        i = j + 1; /* 跳到占用位之后 */
    }
    return NULL;
}

// 释放 2^order 个连续页
void page_free_order(void *addr, unsigned int order) {
    if (!addr || order > MAX_ALLOC_ORDER) return;
    uint64_t a = (uint64_t)addr;
    if (a < g_page_base) return;
    uint64_t off = a - g_page_base;
    if (off & (PAGE_SIZE - 1)) return; /* 非页对齐 -> 非法 */

    uint64_t pages = 1ULL << order;
    uint64_t i = off >> PAGE_SHIFT;
    if (i + pages > total_pages) return;

    /* 【防御】只有"整块确实处于已分配状态"才允许释放。
       原实现无条件清位：一次双重释放就会把仍被他人使用的页标成空闲，
       下一次分配把它们发出去 —— 静默数据损坏（比崩溃更难查）。
       这里逐位确认全为 1，任何一位为 0 即拒绝释放（不打印，保持低噪；
       本路径在正常使用下不会触发）。这是位图分配器的自证，不是伙伴系统改造。 */
    for (uint64_t k = i; k < i + pages; k++) {
        /* 块内出现预留位 = 释放了不属于分配器的内存，整块拒绝 */
        if (page_bit_test(page_reserved, k)) return;
        if (!page_bit_test(page_bitmap, k)) {
            return;                            /* 块内有未分配位：非法释放，整块不动 */
        }
    }

    for (uint64_t k = i; k < i + pages; k++)
        page_bit_clear(page_bitmap, k);
    if (used_pages >= pages) used_pages -= pages;
}

// 分配 bytes 字节的连续物理内存（mem_map 专用，无 order 上限）。
// 位图扫描找连续空闲位，与 order 分配等价但支持任意大小。
/* 退役桥接函数指针: 必须在使用点(page_alloc_contig)之前定义 */
static void *(*g_buddy_alloc_bridge)(size_t bytes) = NULL;

void *page_alloc_contig(size_t bytes) {
    /* bytes 极大时 bytes + PAGE_SIZE - 1 会在 size_t 上回绕，
       使 pages 变成 0 或极小值 —— 用一页的代价"成功"分配一个天文长度。
       入口直接拒绝；0 字节维持原语义（按 1 页处理）。 */
    if (bytes > (size_t)-1 - (PAGE_SIZE - 1)) return NULL;
    /* 【第一性原理·根治】退役后转派伙伴系统 ——
       交接完成后本分配器的空闲页已整体移交伙伴, 位图空闲集为空:
       沿用旧逻辑只会恒返回 NULL, 而若位图侧仍有残留空闲位, 则会与伙伴系统
       【重复发出同一页】。桥接由内核侧在交接完成后注册(见 内存管理模块.c mm_init),
       对外返回语义(可写虚拟地址)不变, 所有调用点零改动。 */
    if (g_buddy_alloc_bridge) return g_buddy_alloc_bridge(bytes);
    uint64_t pages = (bytes + PAGE_SIZE - 1) >> PAGE_SHIFT;
    if (pages == 0) pages = 1;
    if (pages > total_pages) return NULL;

    uint64_t i = 0;
    while (i + pages <= total_pages) {
        uint64_t j = i;
        while (j < i + pages) {
            if (page_bitmap[j / 8] & (uint8_t)(1 << (j % 8))) break;
            j++;
        }
        if (j == i + pages) {
            for (uint64_t k = i; k < i + pages; k++)
                page_bitmap[k / 8] |= (uint8_t)(1 << (k % 8));
            used_pages += pages;
            return (void *)(g_page_base + i * PAGE_SIZE);
        }
        i = j + 1;
    }
    return NULL;
}

// 供伙伴系统接入查询——位图第 idx 页是否已被占用（不可转交伙伴系统）
bool mm_bitmap_used(unsigned long idx) {
    if (idx >= total_pages) return true;
    return (page_bitmap[idx / 8] >> (idx % 8)) & 1;
}

/* ==================== 【第一性原理·根治】 ====================
   交接期的所有权语义化 + 退役桥接。

   问题(双真值): 交接时页被交给伙伴系统, 但位图仍视其为【空闲】——
   同一批页被两个分配器同时持有 → 各自都可发出 → 破坏"分配区不重叠"不变式。
   这不是理论风险: page_alloc_contig 在运行期确实还有调用点
   (驱动文件/ahci.c:159、安装程序.c:229)。

   两道收敛:
     ① mm_bitmap_mark_used: 页移交伙伴时同步在位图置"占用"——位图不再认为它空闲,
        使"页归属"只剩一个真值源(伙伴系统);
     ② mm_set_buddy_bridge: 交接完成后 page_alloc_contig 转派伙伴系统实现
        (经函数指针, 避免跨模块类型依赖), 对外返回语义与调用点均不变。
   ====================================================================== */
/* 桥接函数指针: 已在 page_alloc_contig 之前定义(使用点必须先见声明)
   —— 此处只放两个导出函数 */
void mm_bitmap_mark_used(unsigned long idx) {
    if (idx < total_pages) page_bitmap[idx / 8] |= (uint8_t)(1 << (idx % 8));
}

/* 预留一段【物理】地址区间（按页在位图置"占用"）。
   ────────────────────────────────────────────────────────────────────────────
   必须在 mm_init() 之前调用：mm_init 会把位图里所有"空闲"页一次性移交给伙伴
   系统(见 mm_init 结尾的交接循环)；之后才标记，页已经在伙伴的空闲链表里，
   随时会被分配出去。

   用途：UEFI 下引导器用 EfiLoaderData 装载 ISO 模块
   (.aua/.hdf/.png…)，EFI memory map 把这类页报成"可用"，于是页池覆盖了模块区。
   实测模块物理区间 0x7D900010~0x7DEA2B94 全部落在页池(1MB..2014MB)以内：
     · 模块转存/文件复制时 kmalloc 的缓冲可能压到别的模块上 → memcpy 覆盖该
       模块内容 → 字库魔数校验 -2、应用包损坏；
     · 更严重：dentry/inode 这类内核对象被分配到模块页上，随后被模块数据覆盖，
       VFS 哈希链出现非法节点（[VFS-损坏] 哈希表[1483] 含非法节点 …），
       路径查找随机失败 —— 表现就是"偶尔正常、偶尔满屏报错"。
   把模块页从页池里挖掉，模块区与堆区才真正互不重叠。 */
void mm_reserve_phys_range(uint64_t phys, uint64_t size) {
    if (!page_bitmap || total_pages == 0 || size == 0) return;
    uint64_t end = phys + size;
    if (end < phys) end = ~0ULL;                 /* 上界回绕: 截到地址空间顶端 */
    /* 走统一的预留标记：同时置"预留"位，page_free 之后也清不掉。
       原实现只置"已用"位，一次误 free 就能把引导器模块/内核结构所在的页
       交还给分配器 —— 表现为模块内容被覆盖、VFS 哈希链损坏这类随机故障。 */
    page_mark_reserved(phys, end);
}

void mm_set_buddy_bridge(void *(*fn)(size_t bytes)) {
    g_buddy_alloc_bridge = fn;
}

// 供伙伴系统接入——位图管理的总页数
uint64_t mm_total_pages(void) {
    return total_pages;
}

/* 供伙伴系统接入——物理内存管理基址。
   位图位 i 恒对应物理页 g_page_base + i*PAGE_SIZE；
   伙伴系统内部用"相对偏移 pfn"（0..total_pages），所有物理地址出口
   （page_address/page_to_virt）必须 + 本基址，否则把物理 0 起（IVT/BDA
   等低 1MB）当可分配页写坏。 */
uint64_t mm_phys_base(void) {
    return g_page_base;
}

// 获取总内存
uint64_t get_total_memory(void) {
    return g_memory_info.total_memory;
}

// 获取可用内存
uint64_t get_available_memory(void) {
    return g_memory_info.available_memory;
}

// 获取已用内存
uint64_t get_used_memory(void) {
    return used_pages * PAGE_SIZE;
}

// 打印内存映射 (调试用)
void print_memory_map(void) {
    printk("内存映射:\n");
    for (int i = 0; i < g_memory_info.region_count; i++) {
        const char *type_str;
        switch (g_memory_info.regions[i].type) {
            case E820_TYPE_USABLE:       type_str = "可用"; break;
            case E820_TYPE_RESERVED:     type_str = "保留"; break;
            case E820_TYPE_ACPI_RECLAIM: type_str = "ACPI回收"; break;
            case E820_TYPE_ACPI_NVS:     type_str = "ACPI NVS"; break;
            case E820_TYPE_BAD:          type_str = "坏内存"; break;
            default:                     type_str = "未知"; break;
        }

        printk("  [%d] 0x%016lx - 0x%016lx (%s)\n",
               i,
               g_memory_info.regions[i].base,
               g_memory_info.regions[i].base + g_memory_info.regions[i].size,
               type_str);
    }

    printk("总内存: %lu MB\n", g_memory_info.total_memory / (1024 * 1024));
    printk("可用内存: %lu MB\n", g_memory_info.available_memory / (1024 * 1024));
}

/* ============================================================================
   高位物理内存（>4GB）支持  
   ----------------------------------------------------------------------------
   当前内核 0-4GB 恒等映射（物理地址==虚拟地址）， 刻意只管理低 4GB 可访问
   内存。真实大内存机（VirtualBox 8GB / 联想 Y9000P 16GB）大量内存落在 >4GB
   高物理地址，被白白浪费。

   本模块把这些高位 USABLE region 用 map_page_2m 映射到高半区虚拟地址
   （0xFFFFC00000000000 起，避开帧缓冲 0xFFFF8000… 与驱动 0xFFFF81~84…），
   并提供独立的高位分配器。高位页【物理地址≠虚拟地址】，故仅供非 DMA 的
   大容量数据使用（壁纸、视频缓冲、文件缓存等）；DMA 驱动仍走低位
   物理==虚拟区，不受影响。
   ========================================================================== */
#define HIGHMEM_MAX_REGIONS 16
#define HIGHMEM_VIRT_BASE   0xFFFFC00000000000ULL

static struct {
    uint64_t phys_base;      /* 高位 region 物理基址 */
    uint64_t virt_base;      /* 对应虚拟基址（已按 2MB 对齐） */
    uint64_t pages;          /* 页数 */
    uint8_t *bitmap;         /* 页占用位图（低位连续内存的高半区虚拟地址） */
    uint64_t used_pages;
    int     count;
} g_highmem[HIGHMEM_MAX_REGIONS];
static int g_highmem_region_count = 0;
static uint64_t g_highmem_total_pages = 0;

/* 高位内存映射初始化：扫描 >4GB USABLE region，映射到高半区虚拟地址。 */
void highmem_init(void) {
    g_highmem_region_count = 0;
    g_highmem_total_pages = 0;
    memset(g_highmem, 0, sizeof(g_highmem));

    extern int map_page_2m_checked(uint64_t virt, uint64_t phys);
    uint64_t virt_cursor = HIGHMEM_VIRT_BASE;
    uint64_t total_phys = 0;

    for (int i = 0; i < g_memory_info.region_count && g_highmem_region_count < HIGHMEM_MAX_REGIONS; i++) {
        uint64_t rbase = g_memory_info.regions[i].base;
        uint64_t rsize = g_memory_info.regions[i].size;
        if (g_memory_info.regions[i].type != E820_TYPE_USABLE) continue;
        if (rbase < 0x100000000ULL) continue;      /* 只处理 >4GB */
        if (rbase + rsize < rbase) continue;       /* 溢出保护 */

        /* 2MB 对齐物理起点与虚拟起点（低位偏移保留） */
        uint64_t phys_aligned = rbase & ~0x1FFFFFULL;
        uint64_t off = rbase - phys_aligned;
        uint64_t len = rsize + off;                /* 含对齐补偿 */
        uint64_t num_pages_2m = (len + 0x1FFFFFULL) >> 21;

        /* 【修复】映射失败必须被看见。
           原实现调 void map_page_2m，无论成功与否都继续往下走，把整段物理
           区间登记成"可分配、且虚拟地址已映射"——高位池于是会发出根本
           没有页表项覆盖的地址，第一次 memset/读即 #PF（在高位分配路径上
           表现成"随机崩溃"，极难定位）。
           现在任一段映射失败就整区放弃登记，并把虚拟游标照样推进（已建好的
           前几段映射继续占用该虚拟区间，不能让下一个 region 覆盖它们）。 */
        int mapped = 1;
        for (uint64_t k = 0; k < num_pages_2m; k++) {
            if (map_page_2m_checked(virt_cursor + (k << 21), phys_aligned + (k << 21)) != 0) {
                mapped = 0;
                break;
            }
        }
        if (!mapped) {
            printk("高位内存: region %d (phys=0x%lx, %lu MB) 映射失败，跳过\n",
                   i, (unsigned long)rbase, (unsigned long)(rsize / (1024 * 1024)));
            virt_cursor += num_pages_2m << 21;
            continue;
        }

        int ridx = g_highmem_region_count;
        g_highmem[ridx].phys_base = rbase;
        g_highmem[ridx].virt_base = virt_cursor + off;  /* 保留未对齐偏移，使 virt 指向同一物理页 */
        g_highmem[ridx].pages = rsize / PAGE_SIZE;
        g_highmem_total_pages += g_highmem[ridx].pages;
        total_phys += rsize;

        /* 位图（4K 页粒度）分配到低位连续内存（此时 slab 未初始化，用页分配器） */
        uint64_t bm_bytes = (g_highmem[ridx].pages + 7) / 8;
        /* 【修复】此处早于 mm_init 的伙伴桥接，page_alloc_contig 走位图路径、
           返回物理地址；直接当指针 memset 会写坏物理低地址（恒等映射窄化后即
           #PF，仍存在时则静默覆盖别人的页）。位图统一存高半区虚拟地址。 */
        void *bm_phys = page_alloc_contig(bm_bytes);
        uint8_t *bm = bm_phys ? (uint8_t *)aura_phys_to_virt((uint64_t)bm_phys) : NULL;
        if (bm) {
            memset(bm, 0, bm_bytes);
            g_highmem[ridx].bitmap = bm;
        }
        /* 无论位图是否分配成功都计入区域（无位图则不可分配） */
        g_highmem_region_count++;
        virt_cursor += num_pages_2m << 21;
    }

    printk("高位内存: 共 %d region, 总 %lu MB (%lu 页)\n",
           g_highmem_region_count,
           (unsigned long)(total_phys / (1024 * 1024)),
           (unsigned long)g_highmem_total_pages);
}

/* 高位分配：返回高半区虚拟地址；失败返回 NULL。order 单位=页（2^order）。 */
void *highmem_alloc_pages(unsigned int order) {
    /* 1ULL << order 在 order>=64 时是未定义行为（x86 上实际
       只取低 6 位 → 变成 1<<0，只锁一页却返回一个"按 order 大小"的块）。
       这里显式拒绝越界 order。 */
    if (order >= 64) return NULL;
    uint64_t need = 1ULL << order;
    for (int r = 0; r < g_highmem_region_count; r++) {
        uint8_t *bm = g_highmem[r].bitmap;
        uint64_t n = g_highmem[r].pages;
        if (!bm || n == 0) continue;
        uint64_t run = 0;
        /* 【修复】原循环写到 i<=n：i==n 恒被记为"空闲"，尾部连续空闲数
           多算 1 —— 尾部恰有 need-1 个空闲页时 run==need 成立，块尾越过
           region 末尾 1 页。只统计 i<n；块尾 start+need<=n 由循环上界保证。 */
        for (uint64_t i = 0; i < n; i++) {
            bool busy = (bm[i / 8] & (1 << (i % 8)));
            if (!busy) { run++; }
            else { run = 0; }
            if (run == need) {
                uint64_t start = i + 1 - run;
                for (uint64_t k = start; k < start + need; k++)
                    bm[k / 8] |= (uint8_t)(1 << (k % 8));
                g_highmem[r].used_pages += need;
                return (void *)(g_highmem[r].virt_base + start * PAGE_SIZE);
            }
        }
    }
    return NULL;
}

/* 高位分配：任意字节数（向上取整到页），返回高半区虚拟地址。 */
void *highmem_alloc(size_t bytes) {
    unsigned int order = 0;
    /* bytes + PAGE_SIZE - 1 回绕 → pages 极小；以及
       order 推到 64 时 1ULL<<order 变成 UB。两处都显式拦住。 */
    if (bytes > (size_t)-1 - (PAGE_SIZE - 1)) return NULL;
    size_t pages = (bytes + PAGE_SIZE - 1) / PAGE_SIZE;
    if (pages == 0) pages = 1;
    /* 找满足 pages 的最小 2^order（保守用恰好覆盖的 2 的幂） */
    while (order < 64 && (1ULL << order) < pages) order++;
    if (order >= 64) return NULL;
    return highmem_alloc_pages(order);
}

/* 高位释放：ptr 必须是 highmem_alloc 返回的地址。 */
/* ============================================================================
 * highmem_free_pages —— 【修复 order>0 分配永久泄漏】
 * ----------------------------------------------------------------------------
 * 【缺陷】highmem_alloc_pages(order) 会置位 1<<order 个页位、
 *   used_pages += need；而 highmem_free(ptr) 只清【1 个】页位、
 *   used_pages--。而 highmem_alloc(bytes) 又把字节数向上取整到 2 的幂 ——
 *   于是 highmem_alloc(5MB) → order 11（2048 页 = 8MB）→ free 只归还 1 页
 *   ⇒【每次调用泄漏 2047 页】。
 *   反复 alloc/free 的高位内存用途（壁纸/视频缓冲/文件缓存，见上方注释）
 *   几十次后就把高位池耗尽。
 *   分配与释放必须【同粒度成对】，这是所有分配器的基本契约。
 *
 * 修法：新增 highmem_free_pages(ptr, order)，按 2^order 清位；
 *   highmem_free(ptr) 保留为 order=0 的便捷入口（向后兼容既有调用点）。
 *   注意：调用方若要释放 order>0 的分配，必须回传当初的 order ——
 *   这是本内核当前 API 的局限（没有把 order 记在分配头里）。
 *   已在函数注释中写明；后续应改为在分配块头部记录 order。
 * ==========================================================================*/
void highmem_free_pages(void *ptr, unsigned int order) {
    if (!ptr) return;
    if (order >= 32) return;                       /* 防御：移位越界 */
    uint64_t v = (uint64_t)ptr;
    uint64_t need = 1ULL << order;
    for (int r = 0; r < g_highmem_region_count; r++) {
        uint64_t vb = g_highmem[r].virt_base;
        if (v >= vb && v < vb + g_highmem[r].pages * PAGE_SIZE) {
            uint64_t idx = (v - vb) / PAGE_SIZE;
            uint8_t *bm = g_highmem[r].bitmap;
            if (!bm) return;
            /* 清 need 位（并夹到本 region 末尾，防越界写位图） */
            for (uint64_t k = 0; k < need && (idx + k) < g_highmem[r].pages; k++) {
                uint64_t i2 = idx + k;
                if (bm[i2 / 8] & (1u << (i2 % 8))) {
                    bm[i2 / 8] &= (uint8_t)~(1u << (i2 % 8));
                    if (g_highmem[r].used_pages) g_highmem[r].used_pages--;
                }
            }
            return;
        }
    }
}

/* order=0 的便捷入口（等价于 highmem_free_pages(ptr, 0)） */
void highmem_free(void *ptr) {
    highmem_free_pages(ptr, 0);
}

/* 高位内存统计（供终端显示） */
uint64_t highmem_total_bytes(void) {
    return g_highmem_total_pages * PAGE_SIZE;
}
uint64_t highmem_free_bytes(void) {
    uint64_t used = 0;
    for (int r = 0; r < g_highmem_region_count; r++)
        used += g_highmem[r].used_pages;
    return (g_highmem_total_pages - used) * PAGE_SIZE;
}
int highmem_region_count(void) {
    return g_highmem_region_count;
}
