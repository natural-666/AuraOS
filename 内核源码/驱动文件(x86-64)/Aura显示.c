/*
 * 注释规则：二字词语，四字成语，五字短语，极简明了，只述所为，不作解释。
 * Aura显示.c - 显示子系统（全系统唯一入口）
 *
 * 【合并】由三份互相重复的实现收敛而来：
 *   驱动文件/gpu.c           → 显卡驱动入口 + 像素/矩形绘制（fb_info 副本）
 *   驱动文件/VGA初始化.c      → VBE DISPI 切模式（已加固）
 *   驱动文件/fbcon.c         → 帧缓冲控制台（本文件主体，1765 行）
 *
 * 合并后只有一份 fb_info（virt_addr/phys_addr/width/height/pitch/bpp/
 * initialized）与一套 VBE 实现。分工：
 *   一、帧缓冲状态（本文件的 fb_info）
 *   二、VBE DISPI 切模式（vbe_set_resolution）
 *   三、字库（HDF 主库 + Aura 覆盖层 + 彩色 emoji）
 *   四、文本引擎（UTF-8/CJK/滚动/光标/视口/装饰钩子）
 *   五、gpu_* 兼容层（用户态 .hdun 的导出符号，直接画到 virt_addr）
 *
 * 对外符号名全部保持不变（fbcon_* / vbe_set_resolution / gpu_*）。
 * 适配Aura调度引擎
*/

#include <stdint.h>
#include <stddef.h>
#include <stdarg.h>         /* fbcon_printf 的 va_list */
#include <stdbool.h>       /* fbcon_set_resolution 用到 vbe_set_resolution 的 bool 返回值 */
#include <string.h>
#include <stdatomic.h>
#include "time_rt.h"
/* [接口对齐] 本文件不 include 契约头(避免 printk 等宏干扰), 但用到的
   sched_* 统计接口已随引擎中文化 —— 单独包含别名头, 把英文旧名映射到中文实现。 */
#include "调度接口.h"

// ============================================================================
// 一、Bochs VBE DISPI（全系统唯一实现）
// ----------------------------------------------------------------------------
// 端口对 0x01CE(索引) / 0x01CF(数据)。QEMU stdvga/qxl、VirtualBox VGA、Bochs
// 实现；UEFI/真实硬件不实现 → vbe_set_resolution 返回 false，调用方保留
// multiboot2/GOP 帧缓冲几何。先禁用 → 改几何 → 使能 → 回读校验 → 失败回滚。
// ============================================================================
extern int printk_impl(const char *fmt, ...);

#define VBE_DISPI_IOPORT_INDEX  0x01CE
#define VBE_DISPI_IOPORT_DATA   0x01CF

#define VBE_DISPI_INDEX_ID          0x00
#define VBE_DISPI_INDEX_XRES        0x01
#define VBE_DISPI_INDEX_YRES        0x02
#define VBE_DISPI_INDEX_BPP         0x03
#define VBE_DISPI_INDEX_ENABLE      0x04
#define VBE_DISPI_INDEX_BANK        0x05
#define VBE_DISPI_INDEX_VIRT_WIDTH  0x06
#define VBE_DISPI_INDEX_X_OFFSET    0x07
#define VBE_DISPI_INDEX_Y_OFFSET    0x08
#define VBE_DISPI_INDEX_VIDEO_MEM   0x0A   /* 单位: 64KB */

#define VBE_DISPI_DISABLED      0x00
#define VBE_DISPI_ENABLED       0x01
#define VBE_DISPI_LFB_ENABLED   0x40

static inline void vbe_write(uint16_t index, uint16_t value) {
    __asm__ __volatile__ ("outw %w0, %w1" : : "a"(index), "d"((uint16_t)VBE_DISPI_IOPORT_INDEX));
    __asm__ __volatile__ ("outw %w0, %w1" : : "a"(value), "d"((uint16_t)VBE_DISPI_IOPORT_DATA));
}

static inline uint16_t vbe_read(uint16_t index) {
    uint16_t val;
    __asm__ __volatile__ ("outw %w0, %w1" : : "a"(index), "d"((uint16_t)VBE_DISPI_IOPORT_INDEX));
    __asm__ __volatile__ ("inw %w1, %w0" : "=a"(val) : "d"((uint16_t)VBE_DISPI_IOPORT_DATA));
    return val;
}

/* 最近一次切模式失败原因：1=无 DISPI 2=显存不足 3=回读拒绝 4=参数越界 */
static int g_vbe_fail = 0;

static bool vbe_available(void) {
    uint16_t id = vbe_read(VBE_DISPI_INDEX_ID);
    return (id >= 0xB0C0 && id <= 0xB0C5);
}

/* 切换分辨率。返回 true 表示硬件真的接受了新几何。
   UEFI/真实硬件探测不到 DISPI ID → 返回 false，调用方继续用引导器给的
   GOP/multiboot2 帧缓冲（几何不变）。 */
bool vbe_set_resolution(uint16_t x, uint16_t y, uint16_t bpp) {
    if (!vbe_available()) { g_vbe_fail = 1; return false; }

    /* DISPI 要求 XRES/YRES 为偶数。奇数请求被硬件拒绝时若仍报成功，
       调用方会按 w*bpp/8 的 pitch 往错误布局里渲染。统一向上取偶。 */
    x = (uint16_t)((x + 1) & ~(uint16_t)1);
    y = (uint16_t)((y + 1) & ~(uint16_t)1);
    if (x < 640 || y < 480 || x > 3840 || y > 2160) { g_vbe_fail = 4; return false; }
    if (bpp != 8 && bpp != 15 && bpp != 16 && bpp != 24 && bpp != 32) { g_vbe_fail = 4; return false; }

    /* 显存容量校验：不校验就会出现"寄存器写了、硬件拒绝"，
       调用方拿到 true 后按新几何渲染 = 画面斜切/全黑。 */
    uint32_t mem64k = vbe_read(VBE_DISPI_INDEX_VIDEO_MEM);
    {
        uint64_t need = (uint64_t)x * y * (bpp / 8);
        uint64_t have = (uint64_t)mem64k * 65536ULL;
        /* 部分实现(VBox)把 VIDEO_MEM 报成 1(64KB)，低于 8MB 视为不可信，
           按常见最小显存 16MB 估，避免误拒 1440x1080 这类档位。 */
        if (have < 0x800000ULL) have = 0x1000000ULL;
        if (need > have) {
            printk_impl("[显示] 显存不足: 请求 %ux%ux%u 需 %lu 字节, 可用约 %lu 字节\n",
                   (unsigned)x, (unsigned)y, (unsigned)bpp,
                   (unsigned long)need, (unsigned long)have);
            g_vbe_fail = 2;
            return false;
        }
    }

    /* 保存当前模式：回读失败时恢复，否则一次失败的切模式会把屏幕关掉。 */
    uint16_t old_x = vbe_read(VBE_DISPI_INDEX_XRES);
    uint16_t old_y = vbe_read(VBE_DISPI_INDEX_YRES);
    uint16_t old_b = vbe_read(VBE_DISPI_INDEX_BPP);

    /* 规范要求【先禁用再改几何】。直接在 enabled 状态改 XRES/YRES：
       QEMU 的 vbe_update_vgaregs() 会无条件重算所以能容忍，
       Bochs/VBox 老版本可能忽略。 */
    vbe_write(VBE_DISPI_INDEX_ENABLE, VBE_DISPI_DISABLED);

    vbe_write(VBE_DISPI_INDEX_XRES,       x);
    vbe_write(VBE_DISPI_INDEX_YRES,       y);
    vbe_write(VBE_DISPI_INDEX_BPP,        bpp);
    vbe_write(VBE_DISPI_INDEX_BANK,       0);
    /* VIRT_WIDTH = XRES：让硬件 pitch 等于调用方假设的 width*bpp/8。
       不设时部分实现会把 pitch 对齐到更大值 ⇒ 每行错位（1366 宽最典型）。 */
    vbe_write(VBE_DISPI_INDEX_VIRT_WIDTH, x);
    vbe_write(VBE_DISPI_INDEX_X_OFFSET,   0);
    vbe_write(VBE_DISPI_INDEX_Y_OFFSET,   0);
    vbe_write(VBE_DISPI_INDEX_ENABLE, VBE_DISPI_ENABLED | VBE_DISPI_LFB_ENABLED);

    /* 写寄存器不等于硬件接受：回读逐项比对，失败则回滚并如实返回。 */
    uint16_t got_x = vbe_read(VBE_DISPI_INDEX_XRES);
    uint16_t got_y = vbe_read(VBE_DISPI_INDEX_YRES);
    uint16_t got_b = vbe_read(VBE_DISPI_INDEX_BPP);
    uint16_t got_e = vbe_read(VBE_DISPI_INDEX_ENABLE);
    if (got_x != x || got_y != y || got_b != bpp ||
        !(got_e & VBE_DISPI_ENABLED) || !(got_e & VBE_DISPI_LFB_ENABLED)) {
        printk_impl("[显示] VBE 切模式被拒绝: 请求 %ux%ux%u, 回读 %ux%ux%u enable=%x\n",
               (unsigned)x, (unsigned)y, (unsigned)bpp,
               (unsigned)got_x, (unsigned)got_y, (unsigned)got_b, (unsigned)got_e);
        if (old_x >= 640 && old_y >= 480 &&
            (old_b == 8 || old_b == 15 || old_b == 16 || old_b == 24 || old_b == 32)) {
            vbe_write(VBE_DISPI_INDEX_ENABLE, VBE_DISPI_DISABLED);
            vbe_write(VBE_DISPI_INDEX_XRES, old_x);
            vbe_write(VBE_DISPI_INDEX_YRES, old_y);
            vbe_write(VBE_DISPI_INDEX_BPP,  old_b);
            vbe_write(VBE_DISPI_INDEX_ENABLE, VBE_DISPI_ENABLED | VBE_DISPI_LFB_ENABLED);
        }
        g_vbe_fail = 3;
        return false;
    }
    g_vbe_fail = 0;
    return true;
}

// ----------------------------------------------------------------------------
// 一-B、VMware SVGA II（VMware 虚拟机的模式设置通道）
// ----------------------------------------------------------------------------
// VMware 不实现 Bochs DISPI（ID 读不到），只有 SVGA II 寄存器组：
//   寄存器 BAR0，帧缓冲 BAR2，切模式后 FB_OFFSET/BYTES_PER_LINE 可能变化。
// 仅 supported 在 BAR0 < 4GB（启动页表恒等映射）时启用。
#define VMWARE_PCI_VENDOR   0x15AD
#define VMWARE_PCI_DEV_SVGA2 0x0405
#define VMWARE_PCI_DEV_SVGA3 0x0710

#define SVGA_REG_ID             0
#define SVGA_REG_ENABLE         1
#define SVGA_REG_WIDTH          2
#define SVGA_REG_HEIGHT         3
#define SVGA_REG_MAX_WIDTH      4
#define SVGA_REG_MAX_HEIGHT     5
#define SVGA_REG_BITS_PER_PIXEL 7
#define SVGA_REG_BYTES_PER_LINE 12
#define SVGA_REG_FB_OFFSET      14
#define SVGA_REG_VRAM_SIZE      15
#define SVGA_REG_SYNC           21
#define SVGA_REG_BUSY           22

/* 与 设备枚举.c / 总契约头 同布局（此处不引头，避免污染） */
struct pci_device {
    uint16_t vendor_id, device_id, command, status;
    uint8_t  revision, prog_if, subclass, class_code;
    uint8_t  cache_line_size, latency_timer, header_type, bist;
    uint32_t bar[6];
    uint8_t  bus, slot, func;
};
extern int pci_get_device_count(void);
extern struct pci_device *pci_get_device(int index);
extern uint32_t pci_read_config(uint8_t bus, uint8_t slot, uint8_t func, uint8_t offset);
extern void pci_write_config(uint8_t bus, uint8_t slot, uint8_t func, uint8_t offset, uint32_t value);

static volatile uint32_t *g_vmw_regs = NULL;
static uint64_t g_vmw_fb_bar = 0;
static uint64_t g_vmw_new_phys = 0;      /* 切模式后的帧缓冲物理地址 */
static uint32_t g_vmw_new_pitch = 0;     /* 切模式后的硬件行宽 */
static int      g_vmw_state = -1;        /* -1 未探测 0 无 1 可用 */

uint64_t vmware_fb_phys(void)  { return g_vmw_new_phys; }
uint32_t vmware_fb_pitch(void) { return g_vmw_new_pitch; }

static inline uint32_t vmw_read(uint32_t reg) { return g_vmw_regs[reg]; }
static inline void vmw_write(uint32_t reg, uint32_t val) { g_vmw_regs[reg] = val; }

static int vmware_svga_probe(void)
{
    if (g_vmw_state >= 0) return g_vmw_state;
    g_vmw_state = 0;

    struct pci_device *dev = NULL;
    int n = pci_get_device_count();
    for (int i = 0; i < n; i++) {
        struct pci_device *d = pci_get_device(i);
        if (!d || d->vendor_id != VMWARE_PCI_VENDOR) continue;
        /* 已知 SVGA II/III 型号，另以 class 0x03(显示) 兜底 */
        if (d->device_id == VMWARE_PCI_DEV_SVGA2 ||
            d->device_id == VMWARE_PCI_DEV_SVGA3 ||
            d->class_code == 0x03) { dev = d; break; }
    }
    if (!dev) {
        printk_impl("[显示] VMware SVGA: 未枚举到 15AD 显示设备\n");
        return 0;
    }

    /* 打开 Memory Space，否则 BAR 写入可能被固件关掉 */
    uint32_t cmd = pci_read_config(dev->bus, dev->slot, dev->func, 0x04);
    if (!(cmd & 0x2))
        pci_write_config(dev->bus, dev->slot, dev->func, 0x04, cmd | 0x2);

    uint64_t bar0 = dev->bar[0] & ~0xFULL;
    uint64_t bar2 = dev->bar[2] & ~0xFULL;
    if ((dev->bar[0] & 0x4) && dev->bar[1])
        bar0 |= (uint64_t)(dev->bar[1] & ~0xF) << 32;
    if ((dev->bar[2] & 0x4) && dev->bar[3])
        bar2 |= (uint64_t)(dev->bar[3] & ~0xF) << 32;
    if (!bar0 || !bar2) {
        printk_impl("[显示] VMware SVGA: BAR 未分配 (BAR0=0x%lx BAR2=0x%lx)\n",
                    (unsigned long)bar0, (unsigned long)bar2);
        return 0;
    }

    /* UEFI 下 MMIO 可能落在 4GB 以上：映射到高半区再访问 */
    uint64_t regs = bar0;
    if (bar0 >= 0x100000000ULL) {
        extern void map_page_2m(uint64_t virt, uint64_t phys);
        uint64_t base = 0xFFFF800040000000ULL;      /* 与帧缓冲高半区错开 1GB */
        uint64_t aligned = bar0 & ~0x1FFFFFULL;
        uint64_t off = bar0 - aligned;
        for (uint64_t i = 0; i < 8; i++)
            map_page_2m(base + (i << 21), aligned + (i << 21));
        regs = base + off;
    }

    g_vmw_regs = (volatile uint32_t *)(uintptr_t)regs;
    uint32_t id = vmw_read(SVGA_REG_ID);
    if ((id & 0xFFFFFF00u) != 0x90000000u) {
        printk_impl("[显示] VMware SVGA: ID=0x%x 不可用\n", (unsigned)id);
        g_vmw_regs = NULL;
        return 0;
    }

    g_vmw_fb_bar = bar2;
    g_vmw_state = 1;
    printk_impl("[显示] VMware SVGA II: 最大 %ux%u, 显存 %u MB\n",
                (unsigned)vmw_read(SVGA_REG_MAX_WIDTH),
                (unsigned)vmw_read(SVGA_REG_MAX_HEIGHT),
                (unsigned)(vmw_read(SVGA_REG_VRAM_SIZE) / (1024 * 1024)));
    return 1;
}

int vmware_svga_present(void) { return vmware_svga_probe(); }

/* 切模式成功后同步 fb_info 的物理地址与硬件 pitch（FB_OFFSET 可能变） */
bool vmware_set_resolution(uint16_t w, uint16_t h, uint16_t bpp)
{
    if (!vmware_svga_probe()) return false;

    uint32_t maxw = vmw_read(SVGA_REG_MAX_WIDTH);
    uint32_t maxh = vmw_read(SVGA_REG_MAX_HEIGHT);
    uint32_t vram = vmw_read(SVGA_REG_VRAM_SIZE);
    if (w > maxw || h > maxh) return false;
    if ((uint64_t)w * h * (bpp / 8) > (uint64_t)vram) return false;

    vmw_write(SVGA_REG_ENABLE, 0);
    vmw_write(SVGA_REG_WIDTH, w);
    vmw_write(SVGA_REG_HEIGHT, h);
    vmw_write(SVGA_REG_BITS_PER_PIXEL, bpp);
    vmw_write(SVGA_REG_ENABLE, 1);
    vmw_write(SVGA_REG_SYNC, 1);
    for (int i = 0; i < 2000000; i++)
        if (vmw_read(SVGA_REG_BUSY) == 0) break;

    if (vmw_read(SVGA_REG_WIDTH) != w || vmw_read(SVGA_REG_HEIGHT) != h)
        return false;

    g_vmw_new_phys  = g_vmw_fb_bar + vmw_read(SVGA_REG_FB_OFFSET);
    uint32_t bpl = vmw_read(SVGA_REG_BYTES_PER_LINE);
    g_vmw_new_pitch = bpl ? bpl : (uint32_t)w * (bpp / 8);
    return true;
}

         /* 独立时间模块: 读 CMOS RTC，提供墙上时间 */

/* 前向声明 */
/* 全量字库查找（定义在文件后部，供上面的 fbcon_draw_char 使用） */
static const uint8_t *fbcon_ext_lookup(uint32_t cp, int *wide);
/* 彩色字库(emoji)查找, 定义在文件后部; fbcon_char_width 需要提前知道码点列宽 */
const uint8_t *fbcon_color_lookup(uint32_t cp, int *w, int *h);
void fbcon_clear(void);
static void fb_redraw_all(void);   /* 注册装饰钩子后立即补一次整屏重绘 */
static void fbcon_update_metrics(void);   /* 缩放 → 字符格/边框几何重算 */
static void fbcon_force_cursor_show_unlocked(void);  /* 整屏重绘后补光标 */
int fbcon_is_initialized(void);
extern uint64_t 平台_取微秒(void);   /* 真实时间源，用于光标闪烁 */
extern int terminal_execute_cmd(const char *line);  /* 顶栏菜单点击执行命令 */
extern void mouse_set_callback(void (*callback)(int16_t dx, int16_t dy, uint8_t buttons));
extern void mouse_get_position(int16_t *x, int16_t *y);
extern uint32_t sched_task_count(void);   /* 顶栏右栏 CPU 占用率 */
extern uint32_t sched_ready_count(void);
extern uint32_t sched_cpu_count(void);
extern uint64_t mem_get_total_bytes(void); /* 顶栏右栏 内存占用率 */
extern uint64_t mem_get_free_bytes(void);
extern int snprintf(char *buf, uint64_t sz, const char *fmt, ...);

/* Aura终端tty外壳装饰解耦——不再硬编码链接 终端模块/Aura终端tty外壳.c(已迁用户态 .aua)。
   改为可空函数指针钩子, 由用户态终端模块在加载时经 fbcon_register_shell_hooks 注册。
   默认全 NULL = 无命令行装饰(顶栏/边框/滚动条/光标)。 */
typedef void (*fbcon_shell_decor_fn)(void);
typedef void (*fbcon_shell_cursor_fn)(int x, int y, uint32_t color);
typedef void (*fbcon_shell_clear_fn)(int x, int y);
typedef const char *(*fbcon_shell_hit_fn)(void);
typedef void (*fbcon_shell_exec_fn)(const char *cmd);
static fbcon_shell_decor_fn  g_hook_shell_decor = NULL;
static fbcon_shell_decor_fn  g_hook_shell_status = NULL;
static fbcon_shell_cursor_fn g_hook_shell_draw_cur = NULL;
static fbcon_shell_clear_fn  g_hook_shell_clear_cur = NULL;
static fbcon_shell_hit_fn    g_hook_shell_hit = NULL;
static fbcon_shell_exec_fn   g_hook_shell_exec = NULL;   /* 顶栏自带动作执行 */

/* 【重入闸门】装饰钩子是用户态函数(ring0 任务化时与内核同一栈)。
   钩子内部若再走到内核绘制路径(打印触发换行/滚屏 → fb_redraw_all)就会无限重入。
   实测症状: Console [task] 启动项卡在 shell_init, CPU 单核满载、无任何输出。 */
static volatile int g_in_shell_decor = 0;

/* 【分辨率变更通知】运行期改分辨率后通知桌面引擎。
   引擎的 primary_display 尺寸是初始化时缓存的（窗口 clamp / 最大化都按它算），
   不通知它就会在改完分辨率后继续用旧尺寸 → 窗口越界/错位。
   用户态引擎(.aua)经内核导出符号表绑定后注册即可。 */
typedef void (*fbcon_resize_fn)(int w, int h);
static fbcon_resize_fn g_hook_resize = NULL;

void fbcon_register_resize_hook(void (*fn)(int, int))
{
    g_hook_resize = fn;
}

void fbcon_register_shell_hooks(void (*draw_decor)(void),
                                void (*refresh_status)(void),
                                void (*draw_cursor)(int, int, uint32_t),
                                void (*clear_cursor)(int, int),
                                const char *(*topbar_hit)(void),
                                void (*topbar_exec)(const char *))
{
    g_hook_shell_decor = draw_decor;
    g_hook_shell_status = refresh_status;
    g_hook_shell_draw_cur = draw_cursor;
    g_hook_shell_clear_cur = clear_cursor;
    g_hook_shell_hit = topbar_hit;
    g_hook_shell_exec = topbar_exec;   /* */

    /* 原实现: 注册完成后内核主动 fb_redraw_all() 补一次整屏重绘。
       【变更】不再由内核代劳 —— 那条路径是 内核→应用→内核 的重入链:
         fb_redraw_all() → g_hook_shell_decor()(用户态函数) → 应用里再调 fbcon_*,
       在任务化上下文(引导菜单 Console [task] 项)实测让 shell_init 卡死:
       注册返回后一行都执行不到, CPU 单核满载、无任何输出。
       注册方(终端)在注册后立刻自己绘制一次装饰(见 shell_init 的显式调用),
       故内核侧无需重绘; 若将来出现只注册不绘制的调用方, 由调用方自己补画。 */
}

/* 显示锁——printf 可能从多核多任务调用，光标/UTF-8 状态机须串行。
   用 irqsave 模式：中断上下文若有打印也不会死锁。 */
static atomic_flag g_fb_lock = ATOMIC_FLAG_INIT;

/* 【启动提速】批量输出深度。
   fbcon_puts 输出整串期间把深度 +1, fbcon_putchar 看到非 0 就不做逐字符
   的光标"擦除+重绘"; 整串结束再统一画一次光标。
   原实现每输出一个字符都重绘光标(256 个像素写 + 一次 fb 锁),
   启动期几千字符 = 几十万次像素写 + 几千次锁竞争, 是跑码卡顿的主因之一。 */
static int g_fb_batch_depth = 0;


static inline void fb_lock_irqsave(uint64_t *flags) {
    __asm__ __volatile__("pushfq; popq %0" : "=r"(*flags) :: "memory");
    __asm__ __volatile__("cli");
    /* 自旋加超时——原实现无预算死等: 若持锁者(另一核/中断上下文)卡住,
       整个系统永久卡死在 fbcon 输出(症状: 偶发卡死在某行启动日志中途,
       重启才可能好)。预算(~2^26 次 pause ≈ 0.2s)耗尽后强制接管锁:
       最坏情形两核同写帧缓冲一帧(瞬间花屏), 但系统继续运行不再死机。
       注意: 处于 cli 临界区, 警告只能用 dbg_putchar(串口轮询, 不碰 fbcon)。 */
    /* : 预算从 ~0.2s 缩到 ~30ms。超时后只是可能同屏一帧花屏，
       但换来的是"不会因为等锁而肉眼可见地卡一下"——启动日志量大的时候
       原值 1<<26 一旦命中就是 0.2 秒起步的停顿。 */
    unsigned long budget = 1UL << 22;
    while (atomic_flag_test_and_set_explicit(&g_fb_lock, memory_order_acquire)) {
        __asm__ __volatile__("pause");
        if (--budget == 0) {
            extern int dbg_putchar(int c);
            const char *m = "\n[FB] fbcon 锁超时, 强制接管(可能瞬间花屏)\n";
            for (const char *p = m; *p; p++) dbg_putchar(*p);
            atomic_flag_clear_explicit(&g_fb_lock, memory_order_release);
            break;
        }
    }
}
static inline void fb_unlock_irqrestore(uint64_t flags) {
    atomic_flag_clear_explicit(&g_fb_lock, memory_order_release);
    __asm__ __volatile__("pushq %0; popfq" :: "r"(flags) : "memory");
}

/* UTF-8 解码状态机（多字节序列跨 fbcon_putchar 调用累积） */
static int      g_utf8_remain = 0;
static uint32_t g_utf8_cp = 0;

/* fbcon 挂起标志（桌面模式下禁用 fbcon 渲染——cursor tick 持续
   恢复终端文字会覆盖桌面像素；fbcon_putchar 也跳过——避免终端输出
   覆盖桌面。cmd_console 恢复。 */
static int g_fbcon_suspended = 0;

/* ANSI 转义序列状态机（终端模块提示符含 \033[32m 等颜色码）。
   : 从"整体跳过"升级为"解析 SGR 颜色"—— 终端要用 \033[3xm 画彩色
   banner/logo。只处理 ...m 这一个最终字节, 其它 CSI(清屏/移动光标等)照旧跳过。 */
static int g_ansi_skip = 0;   /* 0=正常 1=已见 ESC 2=CSI 序列中 */
static int g_ansi_params[8];  /* CSI 数字参数(最多 8 个) */
static int g_ansi_nparam;
static int g_ansi_cur;
static int g_ansi_cur_valid;
/* 主题底色：SGR 0/39 恢复到这个值，由 fbcon_set_fg() 同步更新 */
static uint32_t g_base_fg = 0x00FF41;

/* SGR 1/22：粗体开关。绘制时把字模横向膨胀 1px，终端用 \033[1m 就能让
   细线字符(如全角断线竖线 ￤)变粗，不需要改字库字形。 */
static int g_bold = 0;

/* 喂入一个字节；返回 0=序列未完，否则返回码点（<0x80 为 ASCII，0xFFFD 非法） */
static uint32_t utf8_feed(uint8_t c) {
    if (g_utf8_remain == 0) {
        if (c < 0x80) return c;
        if ((c & 0xE0) == 0xC0) { g_utf8_remain = 1; g_utf8_cp = c & 0x1F; return 0; }
        if ((c & 0xF0) == 0xE0) { g_utf8_remain = 2; g_utf8_cp = c & 0x0F; return 0; }
        if ((c & 0xF8) == 0xF0) { g_utf8_remain = 3; g_utf8_cp = c & 0x07; return 0; }
        return 0xFFFD;
    }
    if ((c & 0xC0) != 0x80) { g_utf8_remain = 0; return 0xFFFD; }  /* 续字节非法，丢弃残序列 */
    g_utf8_cp = (g_utf8_cp << 6) | (c & 0x3F);
    if (--g_utf8_remain == 0) return g_utf8_cp;
    return 0;
}

/* ========== 显示缩放（UI Scale）状态 ==========
   分辨率(res)决定"画面有多少像素"，缩放(zoom)决定"一个字符占多少像素"。
   macOS 的"显示缩放"就是这个语义：档位 100/125/150/175/200/225/250%。
   本内核的文本单元 = 8x16 像素的半角字符格；缩放 = 把这个格子放大 pct/100 倍
   （字形位图按最近邻重采样），于是 UI 整体变大、可见行列变少 —— 与 macOS 一致。
   ★ 100% 时 cell 仍是 8x16，几何量与缩放前逐像素一致（零回归）。
   ★ 档位表放在内核（单一真值源），用户态 `zoom` 命令按序号取，不另存一份。 */
static int g_zoom_pct   = 100;   /* 当前缩放百分比 */
static int g_cell_w     = 8;      /* 半角字符格宽(px) */
static int g_cell_h     = 16;     /* 字符格高(px) */
static int g_edge_x     = 8;      /* 左右边框占用的格宽 */
static int g_edge_y     = 16;     /* 上下边框占用的格高 */
static int g_text_pad_x = 8;      /* 左边框与正文之间的内边距 */
static int g_top_bar_h  = 22;     /* 顶栏高度 */
static int g_top_pad    = 6;      /* 顶栏与正文之间的空隙 */

/* 绘制 16x16 汉字（双宽，占 2 个 ASCII 格）——按当前缩放重采样 */
void fbcon_putpixel(int x, int y, uint32_t color);  /* 前向声明（定义为 fbcon_putpixel） */
/* 【背景图】字形底色要能从背景图取样, 而背景层实现在本函数之后
   (它依赖 fb_info/con 的定义), 故此处前向声明。 */
void fbcon_fill_bg_rect(int x, int y, int w, int h);
int  fb_bg_is_background(uint32_t bg);
void fbcon_draw_cjk(int x, int y, const uint8_t *glyph, uint32_t fg, uint32_t bg)
{
    int cw = g_cell_w, ch = g_cell_h;
    int tw = cw * 2;                       /* 双宽格目标宽度 */
    /* 有背景图且底色就是背景色: 底色区改为批量铺背景(免逐像素采样), 只写前景点 */
    int 用背景 = fb_bg_is_background(bg);
    if (用背景) fbcon_fill_bg_rect(x, y, tw, ch);
    for (int ty = 0; ty < ch; ty++) {
        int sy = (int)((int64_t)ty * 16 / ch);   /* 源行(最近邻) */
        uint16_t row = (uint16_t)((glyph[sy * 2] << 8) | glyph[sy * 2 + 1]);
        if (g_bold) row |= (uint16_t)(row >> 1);   /* SGR 1: 每个像素向右膨胀 1px */
        for (int tx = 0; tx < tw; tx++) {
            int sx = (int)((int64_t)tx * 16 / tw);  /* 源列(最近邻) */
            if (row & (0x8000 >> sx))
                fbcon_putpixel(x + tx, y + ty, fg);
            else if (!用背景)
                fbcon_putpixel(x + tx, y + ty, bg);
        }
    }
}

/* 绘制半宽字形（8x16，占 1 个 ASCII 格）——全量字库里的单列字符
   (拉丁扩展/希腊/西里尔等)在 .hdf 中以左对齐 16x16 存放，此处只取左半列。
   目标尺寸 = 当前字符格(cell_w x cell_h)，缩放时按最近邻重采样。 */
void fbcon_draw_half(int x, int y, const uint8_t *glyph, uint32_t fg, uint32_t bg)
{
    int cw = g_cell_w, ch = g_cell_h;
    int 用背景 = fb_bg_is_background(bg);
    if (用背景) fbcon_fill_bg_rect(x, y, cw, ch);
    for (int ty = 0; ty < ch; ty++) {
        int sy = (int)((int64_t)ty * 16 / ch);
        uint8_t row = glyph[sy * 2];          /* 高字节 = 左 8 像素 */
        if (g_bold) row |= (uint8_t)(row >> 1);   /* SGR 1: 每个像素向右膨胀 1px */
        for (int tx = 0; tx < cw; tx++) {
            int sx = (int)((int64_t)tx * 8 / cw);
            if (row & (0x80 >> sx))
                fbcon_putpixel(x + tx, y + ty, fg);
            else if (!用背景)
                fbcon_putpixel(x + tx, y + ty, bg);
        }
    }
}

/* 帧缓冲信息 */
static struct {
    uint64_t phys_addr;     /* 物理地址 */
    volatile uint8_t *virt_addr;  /* 虚拟地址（恒等映射，使用uint8_t*支持字节级操作）*/
    uint32_t width;         /* 像素宽度 */
    uint32_t height;        /* 像素高度 */
    uint32_t pitch;         /* 每行字节数 */
    uint32_t bpp;           /* 每像素位数 */
    uint32_t initialized;   /* 是否已初始化 */
    uint64_t map_size;      /* 已映射字节数（高半区补映射依据） */
} fb_info = {0};

/* 文本控制台状态 */
static struct {
    uint32_t x;             /* 光标X位置（字符） */
    uint32_t y;             /* 光标Y位置（字符） */
    uint32_t cols;          /* 列数 */
    uint32_t rows;          /* 行数 */
    uint32_t fg_color;      /* 前景色 */
    uint32_t bg_color;      /* 背景色 */
    uint32_t cursor_visible;/* 光标是否可见 */
} con = {0};

/* 内置点阵字库已全部移除：字形统一来自全量 UTF-8 字库
   (/run/utf-8字库/unicode.hdf, Unicode 18.0 全码点空间)。ASCII 也走字库,
   码点即 U+0020..U+007F, 不再有独立的 ASCII/GB2312 点阵表与编码映射。 */

/* ========== 16色调色板 ========== */
static const uint32_t color_palette[16] = {
    0x000000,   /* 0: 黑 */
    0x0000AA,   /* 1: 蓝 */
    0x00AA00,   /* 2: 绿 */
    0x00AAAA,   /* 3: 青 */
    0xAA0000,   /* 4: 红 */
    0xAA00AA,   /* 5: 紫 */
    0xAA5500,   /* 6: 棕 */
    0xAAAAAA,   /* 7: 灰 */
    0x555555,   /* 8: 深灰 */
    0x5555FF,   /* 9: 亮蓝 */
    0x55FF55,   /* 10: 亮绿 */
    0x55FFFF,   /* 11: 亮青 */
    0xFF5555,   /* 12: 亮红 */
    0xFF55FF,   /* 13: 亮紫 */
    0xFFFF55,   /* 14: 黄 */
    0xFFFFFF    /* 15: 白 */
};

/* ANSI 颜色号(30-37 的顺序: 黑红绿黄蓝紫青白) → 调色板下标 */
static const int g_ansi_idx[8] = { 0, 4, 2, 6, 1, 5, 3, 7 };

/* 应用 SGR 参数：0/39 复位到主题色, 30-37 常规色, 90-97 亮色, 1/22/其它忽略。
   : 补 38;2;R;G;B 真彩色 —— 16 色调色板表达不了银白/棕褐/金这类
   细色(终端横幅的八卦配色需要), 而 con.fg_color 本身就是 32 位 RGB, 直接落值。
   供 fbcon_putchar 的 CSI 状态机在最终字节 'm' 时调用。 */
static void fbcon_sgr_apply(void)
{
    if (g_ansi_nparam == 0) { con.fg_color = g_base_fg; return; }
    for (int i = 0; i < g_ansi_nparam; i++) {
        int p = g_ansi_params[i];
        if (p == 38 && i + 4 < g_ansi_nparam && g_ansi_params[i + 1] == 2) {
            uint32_t r = (uint32_t)(g_ansi_params[i + 2] & 0xFF);
            uint32_t g = (uint32_t)(g_ansi_params[i + 3] & 0xFF);
            uint32_t b = (uint32_t)(g_ansi_params[i + 4] & 0xFF);
            con.fg_color = (r << 16) | (g << 8) | b;
            i += 4;
            continue;
        }
        if (p == 0)                  { con.fg_color = g_base_fg; g_bold = 0; }
        else if (p == 1)             g_bold = 1;          /* 粗体开 */
        else if (p == 22)            g_bold = 0;          /* 粗体关 */
        else if (p == 39)            con.fg_color = g_base_fg;
        else if (p >= 30 && p <= 37) con.fg_color = color_palette[g_ansi_idx[p - 30]];
        else if (p >= 90 && p <= 97) con.fg_color = color_palette[8 + g_ansi_idx[p - 90]];
    }
}

/* ========== 内部函数 ========== */

/* ========== 布局契约：字符外框 + 顶栏 + 正文 ==========
   : 外框改为【字符虚线框】—— 四边用 Unifont 的
   ┄(U+2504) / ┆(U+2506)，四角用 ┌┐└┘。外框占用屏幕最外圈一个字符格
   (8x16)，正文从第 1 行、第 2 列开始(左边框后留 1 格内边距)。
   本节常量是 fbcon 与 Aura终端tty外壳(.aua) 的共同契约，改一处必须同步另一处。
   【显示缩放】这些"格"不再是固定像素，而是随 zoom 变化的变量
   (g_edge_x/g_edge_y/g_text_pad_x/g_top_bar_h/g_top_pad/g_cell_w/g_cell_h)。
   缩放 = 把字符格放大 pct/100 倍 ⇒ 整屏 UI 等比变大、可见行列变少(macOS 语义)。
   100% 时全部取值与缩放前完全一致(8/16/8/22/6)，故无回归。
   用户态外壳经 fbcon_get_metrics() 取同一份数值(单一真值源, 不各自硬编码)。 */
#define FB_EDGE_X       (g_edge_x)         /* 左右边框字符格宽(1 列) */
#define FB_EDGE_Y       (g_edge_y)         /* 上下边框字符格高(1 行) */
#define FB_TEXT_PAD_X   (g_text_pad_x)     /* 左边框与正文之间留 1 格 */
#define FB_SCROLL_W     3                  /* 右侧滚动条宽 */
#define FB_TOP_BAR_H    (g_top_bar_h)      /* 顶栏高度(外框内) */
#define FB_TOP_PAD      (g_top_pad)        /* 顶栏与正文之间的空隙 */
#define FB_MARGIN_X     (g_edge_x)         /* 兼容旧引用: 左边框宽 */
#define PX_G(cx)        ((int)(cx) * g_cell_w + FB_EDGE_X + FB_TEXT_PAD_X)
#define FB_MARGIN_Y     (FB_EDGE_Y + FB_TOP_BAR_H + FB_TOP_PAD)   /* 正文上边 = 边框+顶栏+空隙 */
#define PY_G(cy)        ((int)(cy) * g_cell_h + FB_MARGIN_Y)
#define FB_TEXT_TOP    FB_MARGIN_Y   /* 正文上边界(避开外框与顶栏) */
#define FB_TEXT_BOT    ((int)fb_info.height - FB_EDGE_Y)   /* 正文下边界(避开底边框) */

/* 滚动回溯缓冲(scrollback) */
#define SB_MAX   1024           /* 历史行容量(环形) */
#define SB_COLS  320            /* 单行最大字节(含多字节 UTF-8) */
static char g_sb[SB_MAX][SB_COLS * 4];
static int  g_sb_len[SB_MAX];
static long g_total_rows = 0;   /* 单调递增的逻辑行计数 */
static long g_view_top   = 0;   /* 当前视口顶部的逻辑行号 */
/* : 每逻辑行的前景色 —— 记录该行【首个字符写入时】的 con.fg_color。
   原实现 scrollback 只存文本不存颜色, 而换行(屏幕满上滚)/上下键回溯/清屏都会调
   fb_redraw_all() 用【当前】con.fg_color 重绘全部历史行 → 执行 theme 后屏幕一旦
   满行上滚, 旧行全部被刷成新主题色(实测: "变之后的行, 一满屏全变")。
   修复: 逐行锁存颜色, 重绘按行取色 —— 主题变更只影响其后新输出的行。 */
static uint32_t g_sb_fg[SB_MAX];
/* : 逐【显示列】锁存前景色。
   行级锁存(g_sb_fg)只能保证"每行一个颜色", 而提示符行本身是两种颜色:
   root@AuraOS 是 \033[92m 亮绿, "\033[0m:-> " 回到默认色。整屏上滚触发
   fb_redraw_all 时整行按行首色重绘 → 原本默认色的 ":-> " 与已输入内容
   全被刷成亮绿(实测"翻页后字都变绿了")。
   这里按列记录每个字符写入时的 con.fg_color, 重绘逐格还原, 颜色恒定。
   【为什么不放 .bss】linker.ld 把 __mb2_stage(应用基址区) 起点紧贴在
   __bss 尾部 —— 距 24MB 只有约 20KB。1.3MB 的静态数组会把 24MB/25MB
   的任务管理器/文件管理器镜像压进内核数据区。故在 mm_init 之后由
   fbcon_scrollback_color_init() 从堆分配；分配失败则回退行级颜色。 */
static uint32_t *g_sb_color;            /* [SB_MAX][SB_COLS] 堆上 */
static int      *g_sb_cols;             /* [SB_MAX] 已记录显示列数 */
static int       g_sb_color_ok;

/* 绘制一个像素（导出供Aura终端tty外壳模块 cm/ 使用） */
void fbcon_putpixel(int x, int y, uint32_t color)
{
    if (x < 0 || x >= (int)fb_info.width || y < 0 || y >= (int)fb_info.height)
        return;
    
    uint32_t *pixel = (uint32_t *)((uint8_t *)fb_info.virt_addr + y * fb_info.pitch + x * 4);
    *pixel = color;
}

/* 批量填矩形：边框/分隔线一次画完，免逐像素跨环 */
void fbcon_fill_rect(int x, int y, int w, int h, uint32_t color)
{
    if (!fb_info.initialized || w <= 0 || h <= 0) return;
    int x1 = x + w, y1 = y + h;
    if (x < 0) x = 0;
    if (y < 0) y = 0;
    if (x1 > (int)fb_info.width)  x1 = (int)fb_info.width;
    if (y1 > (int)fb_info.height) y1 = (int)fb_info.height;
    for (int yy = y; yy < y1; yy++) {
        uint32_t *dst = (uint32_t *)((uint8_t *)fb_info.virt_addr + (uint64_t)yy * fb_info.pitch);
        for (int xx = x; xx < x1; xx++) dst[xx] = color;
    }
}

/* ==================== 背景位图 (AUBG1 / RGB565) ====================
   【终端背景图】数据由引导器模块传入(魔数 AUBG1), 内核入口解析后
   调 fbcon_set_background 挂上。此后所有"填文字底色"的地方都改为按目标像素
   【最近邻采样】背景图 —— 于是:
     · 分辨率 / 缩放变化时自动适配(采样按 fb_info 当前几何算, 不缓存缩放结果);
     · 空格擦除、换行滚动、整屏重绘都会重新铺回背景, 不会留纯色块或残影;
     · 未设置背景时(path 为 NULL)完全走原来的纯色路径, 零开销零回归。 */
static const uint16_t *g_bg_pix = NULL;
static int g_bg_w = 0, g_bg_h = 0;
/* 【文字区压暗】千分比。壁纸铺满全屏后文字直接压在图上看不清，
   这里给"文字底色"一个可调的压暗量：0 = 原样显示壁纸，350 = 压暗 35%。
   由用户态外壳决定（终端在启动时设定），内核只负责按值采样。 */
static uint32_t g_bg_dim = 0;

/* 按千分比压暗一个 ARGB 颜色（对 RGB 三通道等比缩） */
static inline uint32_t fb_dim_rgb(uint32_t c, uint32_t 千分比)
{
    if (千分比 >= 1000) return 0;
    uint32_t 保留 = 1000 - 千分比;
    uint32_t r = ((c >> 16) & 0xFF) * 保留 / 1000;
    uint32_t g = ((c >> 8)  & 0xFF) * 保留 / 1000;
    uint32_t b = ( c        & 0xFF) * 保留 / 1000;
    return (r << 16) | (g << 8) | b;
}

static inline uint32_t fb_bg_argb(int x, int y)
{
    if (!g_bg_pix) return con.bg_color;
    int w = (int)fb_info.width  > 0 ? (int)fb_info.width  : 1;
    int h = (int)fb_info.height > 0 ? (int)fb_info.height : 1;
    int sx = x * g_bg_w / w, sy = y * g_bg_h / h;
    if (sx < 0) sx = 0; else if (sx >= g_bg_w) sx = g_bg_w - 1;
    if (sy < 0) sy = 0; else if (sy >= g_bg_h) sy = g_bg_h - 1;
    uint16_t v = g_bg_pix[(uint32_t)sy * (uint32_t)g_bg_w + (uint32_t)sx];
    uint32_t r = (v >> 11) & 0x1Fu, g = (v >> 5) & 0x3Fu, b = v & 0x1Fu;
    r = (r << 3) | (r >> 2);          /* 5→8 位, 补高位保亮度 */
    g = (g << 2) | (g >> 4);          /* 6→8 位 */
    b = (b << 3) | (b >> 2);
    return (r << 16) | (g << 8) | b;
}

/* 填"背景矩形"：有背景图按图采样, 无背景图等价纯色底。
   导出给用户态外壳, 让它自己的面板/擦除也回到背景而不是纯色。 */
void fbcon_fill_bg_rect(int x, int y, int w, int h)
{
    if (!fb_info.initialized || w <= 0 || h <= 0) return;
    if (!g_bg_pix) { fbcon_fill_rect(x, y, w, h, con.bg_color); return; }
    int x1 = x + w, y1 = y + h;
    if (x < 0) x = 0;
    if (y < 0) y = 0;
    if (x1 > (int)fb_info.width)  x1 = (int)fb_info.width;
    if (y1 > (int)fb_info.height) y1 = (int)fb_info.height;
    for (int yy = y; yy < y1; yy++) {
        uint32_t *dst = (uint32_t *)((uint8_t *)fb_info.virt_addr + (uint64_t)yy * fb_info.pitch);
        for (int xx = x; xx < x1; xx++) dst[xx] = fb_bg_argb(xx, yy);
    }
}

/* 【压暗铺底】采样壁纸后按千分比压暗再写回。
   用途：文字区/面板需要"有底但不遮死壁纸"。0 = 等价 fbcon_fill_bg_rect，
   1000 = 全黑。无壁纸时退化为"压暗的主题底色"。 */
void fbcon_fill_bg_dim_rect(int x, int y, int w, int h, uint32_t 千分比)
{
    if (!fb_info.initialized || w <= 0 || h <= 0) return;
    if (千分比 > 1000) 千分比 = 1000;
    if (千分比 == 0) { fbcon_fill_bg_rect(x, y, w, h); return; }
    if (!g_bg_pix) {
        fbcon_fill_rect(x, y, w, h, fb_dim_rgb(con.bg_color, 千分比));
        return;
    }
    int x1 = x + w, y1 = y + h;
    if (x < 0) x = 0;
    if (y < 0) y = 0;
    if (x1 > (int)fb_info.width)  x1 = (int)fb_info.width;
    if (y1 > (int)fb_info.height) y1 = (int)fb_info.height;
    for (int yy = y; yy < y1; yy++) {
        uint32_t *dst = (uint32_t *)((uint8_t *)fb_info.virt_addr + (uint64_t)yy * fb_info.pitch);
        for (int xx = x; xx < x1; xx++)
            dst[xx] = fb_dim_rgb(fb_bg_argb(xx, yy), 千分比);
    }
}

void fbcon_background_redraw(void);   /* 前置声明: 下面 set_bg_dim 要用 */

/* 设置文字区压暗量（千分比），变化时整屏重铺一次 */
void fbcon_set_bg_dim(uint32_t 千分比)
{
    if (千分比 > 1000) 千分比 = 1000;
    if (千分比 == g_bg_dim) return;
    g_bg_dim = 千分比;
    fbcon_background_redraw();
}

uint32_t fbcon_get_bg_dim(void) { return g_bg_dim; }

/* 全屏重铺背景(分辨率/缩放切换后由外壳或内核调用) */
void fbcon_background_redraw(void)
{
    if (!fb_info.initialized || !g_bg_pix) return;
    fbcon_fill_bg_rect(0, 0, (int)fb_info.width, (int)fb_info.height);
}

/* 挂载背景位图。data 指向 AUBG1 资源(必须常驻: 内核按指针直接采样, 不拷贝)。
   返回 0 成功; <0 格式/长度不符(调用方打印后忽略即可)。 */
int fbcon_set_background(const void *data, uint32_t len)
{
    if (!data || len < 13) return -1;
    const uint8_t *p = (const uint8_t *)data;
    if (p[0] != 'A' || p[1] != 'U' || p[2] != 'B' || p[3] != 'G' || p[4] != '1') return -2;
    int w = 0, h = 0;
    memcpy(&w, p + 5, 4);
    memcpy(&h, p + 9, 4);
    if (w <= 0 || h <= 0 || w > 8192 || h > 8192) return -3;
    if ((uint64_t)13 + (uint64_t)w * (uint64_t)h * 2u > (uint64_t)len) return -4;
    g_bg_pix = (const uint16_t *)(p + 13);
    g_bg_w = w;
    g_bg_h = h;
    fbcon_background_redraw();
    return 0;
}

int fbcon_background_active(void) { return g_bg_pix ? 1 : 0; }

/* 【壁纸开关】wp on/off 的内核侧实现。
   关闭时只把"正在使用的位图指针"摘下来并留一份存档，位图数据本身仍在
   ISO 预置模块区常驻 —— 重新打开不需要再传数据，也不会因多次切换泄漏。
   切换后只重铺"底 + 既有文本"，不清历史、不动光标语义。 */
static const uint16_t *g_bg_pix_hold = NULL;
static int g_bg_w_hold = 0, g_bg_h_hold = 0;

int fbcon_wallpaper_set(int 开)
{
    if (开) {
        if (!g_bg_pix && g_bg_pix_hold) {
            g_bg_pix = g_bg_pix_hold;
            g_bg_w   = g_bg_w_hold;
            g_bg_h   = g_bg_h_hold;
        }
    } else {
        if (g_bg_pix) {
            g_bg_pix_hold = g_bg_pix;
            g_bg_w_hold   = g_bg_w;
            g_bg_h_hold   = g_bg_h;
            g_bg_pix = NULL;
            g_bg_w = g_bg_h = 0;
        }
    }
    /* 全屏重铺：开 = 采样壁纸；关 = 纯主题底色（fb_bg_argb 在无图时返回底色）。
       随后 fb_redraw_all 把已有文本按新底重画，屏幕内容不丢。 */
    fbcon_fill_bg_rect(0, 0, (int)fb_info.width, (int)fb_info.height);
    fb_redraw_all();
    return g_bg_pix ? 1 : 0;
}

int fbcon_wallpaper_state(void) { return g_bg_pix ? 1 : 0; }

/* ==================== 壁纸槽位 (wp 1 / wp 2) ====================
   【多壁纸】开机默认【不启用】壁纸；引导阶段只按 AUBG1 魔数把
   模块登记进槽位（数据常驻，不拷贝）。用户用 `wp 1` / `wp 2` 选择，`wp off`
   关闭。槽位上限 4，够用且不占内存。 */
#define 壁纸槽上限 4
static const uint16_t *g_wp_pix[壁纸槽上限];
static int g_wp_w[壁纸槽上限], g_wp_h[壁纸槽上限];
static int g_wp_数 = 0;
static int g_wp_当前 = 0;      /* 0=关, 1..N=槽号 */

/* 登记一张壁纸（只校验格式，不切换）。返回槽号(>=1)，失败返回 0。 */
int fbcon_wallpaper_register(const void *data, uint32_t len)
{
    if (!data || len < 13 || g_wp_数 >= 壁纸槽上限) return 0;
    const uint8_t *p = (const uint8_t *)data;
    if (p[0] != 'A' || p[1] != 'U' || p[2] != 'B' || p[3] != 'G' || p[4] != '1') return 0;
    int w = 0, h = 0;
    memcpy(&w, p + 5, 4);
    memcpy(&h, p + 9, 4);
    if (w <= 0 || h <= 0 || w > 8192 || h > 8192) return 0;
    if ((uint64_t)13 + (uint64_t)w * (uint64_t)h * 2u > (uint64_t)len) return 0;
    int 槽 = g_wp_数;
    g_wp_pix[槽] = (const uint16_t *)(p + 13);
    g_wp_w[槽] = w;
    g_wp_h[槽] = h;
    g_wp_数++;
    return 槽 + 1;
}

int fbcon_wallpaper_count(void) { return g_wp_数; }
int fbcon_wallpaper_current(void) { return g_wp_当前; }

/* 选择壁纸：0=关，1..N=对应槽。返回切换后的槽号（越界按关处理）。 */
int fbcon_wallpaper_select(int 槽)
{
    if (槽 < 0 || 槽 > g_wp_数) 槽 = 0;
    g_wp_当前 = 槽;
    if (槽 >= 1) {
        g_bg_pix = g_wp_pix[槽 - 1];
        g_bg_w   = g_wp_w[槽 - 1];
        g_bg_h   = g_wp_h[槽 - 1];
    } else {
        /* 关：把当前指针存档，方便 开 时不用重新登记 */
        if (g_bg_pix) { g_bg_pix_hold = g_bg_pix; g_bg_w_hold = g_bg_w; g_bg_h_hold = g_bg_h; }
        g_bg_pix = NULL;
        g_bg_w = g_bg_h = 0;
    }
    fbcon_fill_bg_rect(0, 0, (int)fb_info.width, (int)fb_info.height);
    fb_redraw_all();
    return g_wp_当前;
}

/* 该底色是否应铺背景图: 有背景 且 底色就是当前背景色(反显等特殊底色仍走纯色) */
int fb_bg_is_background(uint32_t bg)
{
    return (g_bg_pix != NULL) && (bg == con.bg_color);
}

/* 文字底色填充: 背景色调用方一律传 con.bg_color, 此时铺背景图; 其它色(反显等)保持纯色 */
static inline void fb_fill_cell_bg(int x, int y, int w, int h, uint32_t bg)
{
    if (g_bg_pix && bg == con.bg_color) {
        /* 文字区按 g_bg_dim 压暗，避免文字直接压在花纹上看不清 */
        if (g_bg_dim) fbcon_fill_bg_dim_rect(x, y, w, h, g_bg_dim);
        else          fbcon_fill_bg_rect(x, y, w, h);
    } else {
        fbcon_fill_rect(x, y, w, h, bg);
    }
}

/* 绘制一个字符（导出供Aura终端tty外壳模块 cm/ 使用） */
void fbcon_draw_char(int x, int y, char c, uint32_t fg, uint32_t bg)
{
    /* : 不再使用内置 ASCII 点阵 —— 字符直接从全量字库取字形。
       ASCII 在 Unicode 里就是 U+0020..U+007E，没有第二套编码。 */
    uint32_t cp = (uint8_t)c;
    int w = 1;
    const uint8_t *g;

    if (cp < 0x20 || cp > 0x7E) cp = (uint32_t)'?';
    g = fbcon_ext_lookup(cp, &w);
    if (g) {
        if (w == 1) fbcon_draw_half(x, y, g, fg, bg);
        else        fbcon_draw_cjk(x, y, g, fg, bg);
        return;
    }
    /* 字库尚未装载(启动极早期)或该码点缺失：只涂底色，避免残影 */
    for (int i = 0; i < g_cell_h; i++)
        for (int j = 0; j < g_cell_w; j++)
            fbcon_putpixel(x + j, y + i, bg);
}

/* ---- 以下为 终端模块/Aura终端tty外壳模块导出的画布与状态访问接口 ---- */

/* 画布信息(与 终端模块/Aura终端tty外壳.c 内的 struct fbcon_canvas_info 定义保持一致) */
struct fbcon_canvas_info {
    uint64_t phys_addr;
    const volatile uint8_t *virt_addr;
    uint32_t width;
    uint32_t height;
    uint32_t pitch;
    uint32_t bpp;
    uint32_t initialized;
};

/* K-TRI: 八卦卦象符号(U+2630..U+2637) 内置 16x16 位图后备。
   GB2312 字库不含这些符号(原渲染成 '?'), 在此做后备, 全 OS 凡是打印
   ☰☱☲☳☴☵☶☷ 的地方(横幅/版本/注释回显)都能正确显示。位图: 实线=阳爻,
   断线=阴爻, 自顶向下三爻; 断爻居中留 2px 间隙, 与实爻同宽对齐。 */

/* ===== 全量 UTF-8 字库（运行时从 VFS 加载，不编进内核）=====
   来源：GNU Unifont 16.0.01（BMP 全量 57086 字形，16x16 点阵），
   由 scripts/make_utf8_font.py 转成 .hdf；系统内存放于 /run/utf-8字库/unicode.hdf。
   格式：28 字节头 + count×8 索引（码点升序，低1位=双列标志）+ count×32 位图。
   加载后只保存指针（字库来自 ISO 模块内存，常驻不释放），零拷贝。 */
#define HDFONT_VERSION  1u
struct hdfont_header {
    char     magic[8];      /* "HDFNT1\0\0" */
    uint32_t version;
    uint32_t count;
    uint32_t index_off;
    uint32_t data_off;
    uint32_t reserved;
};

static const struct hdfont_header *g_ext_hdr;
static const uint8_t *g_ext_idx;    /* count × 8 字节 */
static const uint8_t *g_ext_data;   /* count × 32 字节 */
static uint32_t       g_ext_count;
static void          *g_ext_ref;    /* 主库来源引用 */
static const void     *g_ext_src;   /* 已装载来源(去重用) */
static uint32_t        g_ext_src_size;

/* 文件系统模块.c 提供的外部缓冲引用: 装载时取得, 替换/卸载时归还。 */
void *vfs_data_acquire(const void *base, uint32_t size);
void vfs_data_release(void *tok);

/* ===== Aura 覆盖层（可选，多份叠加）=====
   官方 unicode.hdf 是外部数据，只读不改；Aura 自有字形（例如 U+262F 太极图）
   放在独立的 Aura字体.hdf 里。两者格式完全一致，装载后按【覆盖层优先、主库 兜底】查找，因此覆盖层只需列出想改的码点，未列出的照常走官方字库。
   后装载的覆盖层优先（便于运行时热替换个别字形）。 */
#define FBCON_OVERLAY_MAX 4
struct hdfont_layer {
    const uint8_t *idx;
    const uint8_t *data;
    uint32_t       count;
    void          *ref;             /* 本层来源引用 */
};
static struct hdfont_layer g_ext_overlay[FBCON_OVERLAY_MAX];
static uint32_t g_ext_overlay_count;

/* 校验并解析一份 HDFNT1 字库；成功返回 0，失败返回负值。 */
static int hdfont_parse(const uint8_t *buf, uint32_t size,
                        const uint8_t **idx, const uint8_t **data, uint32_t *count)
{
    if (!buf || size < sizeof(struct hdfont_header)) return -1;
    const struct hdfont_header *h = (const struct hdfont_header *)buf;
    if (h->magic[0] != 'H' || h->magic[1] != 'D' || h->magic[2] != 'F' ||
        h->magic[3] != 'N' || h->magic[4] != 'T' || h->magic[5] != '1')
        return -2;
    if (h->version != HDFONT_VERSION) return -3;
    if (h->count == 0 || h->count > 200000u) return -4;
    if ((uint64_t)h->index_off + (uint64_t)h->count * 8u > size) return -5;
    if ((uint64_t)h->data_off + (uint64_t)h->count * 32u > size) return -6;

    *idx   = buf + h->index_off;
    *data  = buf + h->data_off;
    *count = h->count;
    return 0;
}

/* 在单份字库里二分查字形；*wide 返回列宽(1=8px / 2=16px)，未命中返回 NULL */
static const uint8_t *hdfont_lookup(const uint8_t *idx, const uint8_t *data,
                                    uint32_t count, uint32_t cp, int *wide)
{
    if (count == 0) return NULL;
    uint32_t lo = 0, hi = count;
    while (lo < hi) {
        uint32_t mid = (lo + hi) >> 1;
        const uint32_t *e = (const uint32_t *)(idx + mid * 8u);
        uint32_t c = e[0];
        if (c == cp) {
            uint32_t v = e[1];
            if (wide) *wide = (v & 1u) ? 2 : 1;
            return data + (v & ~1u);
        }
        if (c < cp) lo = mid + 1; else hi = mid;
    }
    return NULL;
}

/* 字库识别：只认内容魔数，不看文件名/路径/扩展名。
   装载器据此决定"这份缓冲是什么"，调用方无需知道字库叫什么、放在哪个目录。
   返回 1=HDFNT1(单色点阵，字形数写 *count_out)、2=HDFC1(彩色字形)、
   0=不是字库（长度不足或魔数不符）。两种头部 count 字段都在偏移 12。 */
int fbcon_font_probe(const uint8_t *buf, uint32_t size, uint32_t *count_out)
{
    if (count_out) *count_out = 0;
    if (!buf || size < 16u) return 0;
    if (buf[0] == 'H' && buf[1] == 'D' && buf[2] == 'F' && buf[3] == 'N' &&
        buf[4] == 'T' && buf[5] == '1') {
        uint32_t c;
        __builtin_memcpy(&c, buf + 12, 4);
        if (count_out) *count_out = c;
        return 1;
    }
    if (buf[0] == 'H' && buf[1] == 'D' && buf[2] == 'F' && buf[3] == 'C' &&
        buf[4] == '1') {
        uint32_t c;
        __builtin_memcpy(&c, buf + 12, 4);
        if (count_out) *count_out = c;
        return 2;
    }
    return 0;
}

/* 装载主字库；成功返回字形数，失败返回负值。同一缓冲重复装载直接返回已有字形数。 */
int fbcon_load_font(const uint8_t *buf, uint32_t size)
{
    /* 引用登记必须在取 fb 锁【之前】做。
       vfs_data_acquire 失败时会 printk，而 printk 最终走 fbcon → 又要拿
       g_fb_lock：在持锁状态下调用就是同核自锁。启动日志里两次
       "[FB] fbcon 锁超时, 强制接管" 正是这条路径 —— 阶段2 堆还没就绪，
       acquire 必失败 → 打印 → 自锁 → 空转满 1<<22 次 pause 后强行接管，
       而"强制接管"会清掉一个仍被外层持有的锁，锁语义当场破掉。
       撕裂修复(F2) 的意图不变：idx/data/count 仍在锁内一次性换装。 */
    void *tok = vfs_data_acquire(buf, size);
    if (!tok) return -8;                    /* 引用登记失败: 不装载 */

    uint64_t flags;
    fb_lock_irqsave(&flags);

    if ((const void *)buf == g_ext_src && size == g_ext_src_size) {
        fb_unlock_irqrestore(flags);
        vfs_data_release(tok);              /* 重复装载: 归还刚多拿的那一份 */
        return (int)g_ext_count;
    }

    const uint8_t *idx, *data;
    uint32_t count;
    int rc = hdfont_parse(buf, size, &idx, &data, &count);
    if (rc < 0) { fb_unlock_irqrestore(flags); vfs_data_release(tok); return rc; }

    if (g_ext_ref) vfs_data_release(g_ext_ref);
    g_ext_ref = tok;

    g_ext_hdr   = (const struct hdfont_header *)buf;
    g_ext_idx   = idx;
    g_ext_data  = data;
    g_ext_count = count;
    g_ext_src = (const void *)buf;
    g_ext_src_size = size;
    /* 不在此打印：fbcon.c 不链接 printk。 */
    fb_unlock_irqrestore(flags);
    return (int)g_ext_count;
}

/* 装载 Aura 覆盖层字库：只覆盖其中列出的码点，其余码点仍走主字库。
   可多次调用叠加，后装载的优先；重复装载同一块内存直接返回已有层字形数。
   成功返回该层字形数(>0)，失败返回负值（不影响主库与已有覆盖层）。 */
int fbcon_load_font_overlay(const uint8_t *buf, uint32_t size)
{
    /* 同 fbcon_load_font：acquire 可能 printk，必须在 fb 锁之外完成。 */
    void *tok = vfs_data_acquire(buf, size);
    if (!tok) return -8;

    uint64_t flags;
    fb_lock_irqsave(&flags);   /* F2: 覆盖层表写入与渲染读取互斥 */

    const uint8_t *idx, *data;
    uint32_t count;
    int rc = hdfont_parse(buf, size, &idx, &data, &count);
    if (rc < 0) { fb_unlock_irqrestore(flags); vfs_data_release(tok); return rc; }

    for (uint32_t i = 0; i < g_ext_overlay_count; i++)
        if (g_ext_overlay[i].idx == idx) {
            fb_unlock_irqrestore(flags);
            vfs_data_release(tok);
            return (int)g_ext_overlay[i].count;
        }
    if (g_ext_overlay_count >= FBCON_OVERLAY_MAX) {
        fb_unlock_irqrestore(flags);
        vfs_data_release(tok);
        return -7;
    }
    g_ext_overlay[g_ext_overlay_count].idx   = idx;
    g_ext_overlay[g_ext_overlay_count].data  = data;
    g_ext_overlay[g_ext_overlay_count].count = count;
    g_ext_overlay[g_ext_overlay_count].ref   = tok;
    g_ext_overlay_count++;
    fb_unlock_irqrestore(flags);
    return (int)count;
}

/* 清空全部覆盖层并归还引用。用途：字库二次装载（暂存区 → 稳定内核内存）前
   重置，否则第一轮装载的层仍指向随后会被复用的暂存缓冲，且层数会翻倍。 */
void fbcon_reset_font_overlays(void)
{
    uint64_t flags;
    fb_lock_irqsave(&flags);
    for (uint32_t i = 0; i < g_ext_overlay_count; i++) {
        if (g_ext_overlay[i].ref) vfs_data_release(g_ext_overlay[i].ref);
        g_ext_overlay[i].ref   = NULL;
        g_ext_overlay[i].idx   = NULL;
        g_ext_overlay[i].data  = NULL;
        g_ext_overlay[i].count = 0;
    }
    g_ext_overlay_count = 0;
    fb_unlock_irqrestore(flags);
}

uint32_t fbcon_font_count(void) { return g_ext_count; }
uint32_t fbcon_font_overlay_count(void) { return g_ext_overlay_count; }

/* 查字形：覆盖层(后装载优先) → 主库 */
static const uint8_t *fbcon_ext_lookup(uint32_t cp, int *wide)
{
    for (uint32_t i = g_ext_overlay_count; i > 0; i--) {
        const uint8_t *g = hdfont_lookup(g_ext_overlay[i - 1].idx,
                                         g_ext_overlay[i - 1].data,
                                         g_ext_overlay[i - 1].count, cp, wide);
        if (g) return g;
    }
    return hdfont_lookup(g_ext_idx, g_ext_data, g_ext_count, cp, wide);
}

/* Unicode 码点 → 字模指针 + 列宽。查找顺序：卦象表 → 内置 GB2312（字形更贴近
   系统中文字体）→ 全量字库（补 GB2312 之外的字符）。未命中返回 NULL。 */
static const uint8_t *fbcon_resolve_glyph_ex(uint32_t cp, int *wide)
{
    /* 唯一字形来源：全量 UTF-8 字库（Unicode 18.0）。
       八卦符号 ☰..☷(U+2630-2637) 在 Unifont 中本来就有，不再需要专用后备表。 */
    int w = 2;
    const uint8_t *g = fbcon_ext_lookup(cp, &w);
    if (g) { if (wide) *wide = w; return g; }
    if (wide) *wide = 2;
    return NULL;
}

/* 导出给渲染模块（桌面/窗口管理）：返回字模指针。
   数据来自 .fontcache 常驻副本；*wide 返回列宽(1/2)，未收录返回 NULL。 */
const uint8_t *fbcon_lookup_glyph(uint32_t cp, int *wide)
{
    return fbcon_ext_lookup(cp, wide);
}

/* 返回码点的显示列宽：1=半角(8px)、2=全角(16px)、0=字库未收录。
   终端模块用它对齐输入光标与滚动条列宽（不能简单假设"非 ASCII 都是 2 列"）。 */
int fbcon_char_width(uint32_t cp)
{
    if (cp < 0x80) return 1;
    /* 彩色字形(emoji)固定占 2 列——必须与下面实际绘制的推进量一致,
       否则终端光标/换行位置会与画面错位。 */
    if (fbcon_color_lookup(cp, NULL, NULL)) return 2;
    int w = 2;
    if (fbcon_resolve_glyph_ex(cp, &w)) return w;
    return 0;
}

/* ===== 彩色字形（emoji）—— HDFC1 =====
   HDFNT1 是 1bpp 单色点阵，无法表现彩色表情。HDFC1 每个字形是
   w*h*4 字节的 ARGB8888（uint32 小端 = 0xAARRGGBB），由
   scripts/make_emoji_font.py 从 Twemoji 72x72 PNG 生成。
   绘制时按目标尺寸做面积平均缩放 + alpha 混合，直接贴到 32bpp 帧缓冲。 */
#define HDFCOLOR_VERSION 1u
struct hdfcolor_header {
    char     magic[8];      /* "HDFC1\0\0\0" */
    uint32_t version;
    uint32_t count;
    uint32_t index_off;
    uint32_t data_off;
    uint32_t width;         /* 默认字形宽 */
    uint32_t height;        /* 默认字形高 */
    uint32_t reserved;
} __attribute__((packed));

struct hdfcolor_entry {
    uint32_t codepoint;
    uint32_t offset;        /* 相对 data_off */
    uint16_t width;
    uint16_t height;
    uint32_t reserved;
} __attribute__((packed));

static const struct hdfcolor_header *g_color_hdr;
static const uint8_t *g_color_idx;
static const uint8_t *g_color_data;
static uint32_t g_color_count;
static void    *g_color_ref;
static const void *g_color_src;
static uint32_t g_color_src_size;

/* 装载彩色字库；成功返回字形数，失败返回负值。同一缓冲重复装载直接返回已有字形数。 */
int fbcon_load_color_font(const uint8_t *buf, uint32_t size)
{
    if ((const void *)buf == g_color_src && size == g_color_src_size)
        return (int)g_color_count;
    if (!buf || size < sizeof(struct hdfcolor_header)) return -1;
    const struct hdfcolor_header *h = (const struct hdfcolor_header *)buf;
    if (h->magic[0] != 'H' || h->magic[1] != 'D' || h->magic[2] != 'F' ||
        h->magic[3] != 'C' || h->magic[4] != '1')
        return -2;
    if (h->version != HDFCOLOR_VERSION) return -3;
    if (h->count == 0 || h->count > 8192u) return -4;
    if ((uint64_t)h->index_off + (uint64_t)h->count * 16u > size) return -5;

    /* 逐个校验数据区边界，避免坏索引在绘制时越界读 */
    for (uint32_t i = 0; i < h->count; i++) {
        const struct hdfcolor_entry *e =
            (const struct hdfcolor_entry *)(buf + h->index_off + i * 16u);
        if (e->width == 0 || e->height == 0 ||
            e->width > 256 || e->height > 256) return -6;
        uint64_t need = (uint64_t)e->offset + (uint64_t)e->width * e->height * 4u;
        if ((uint64_t)h->data_off + need > size) return -7;
    }

    g_color_hdr  = h;
    g_color_idx  = buf + h->index_off;
    g_color_data = buf + h->data_off;
    g_color_count = h->count;

    void *tok = vfs_data_acquire(buf, size);
    if (!tok) { g_color_count = 0; return -8; }
    if (g_color_ref) vfs_data_release(g_color_ref);
    g_color_ref = tok;
    g_color_src = (const void *)buf;
    g_color_src_size = size;
    return (int)g_color_count;
}

uint32_t fbcon_color_font_count(void) { return g_color_count; }

/* 查彩色字形；w/h 输出原始像素尺寸，未命中返回 NULL。
   返回指针指向 ARGB8888 像素（uint32 小端 0xAARRGGBB）。 */
const uint8_t *fbcon_color_lookup(uint32_t cp, int *w, int *h)
{
    if (g_color_count == 0) return NULL;
    uint32_t lo = 0, hi = g_color_count;
    while (lo < hi) {
        uint32_t mid = (lo + hi) >> 1;
        const struct hdfcolor_entry *e =
            (const struct hdfcolor_entry *)(g_color_idx + mid * 16u);
        if (e->codepoint == cp) {
            if (w) *w = e->width;
            if (h) *h = e->height;
            return g_color_data + e->offset;
        }
        if (e->codepoint < cp) lo = mid + 1; else hi = mid;
    }
    return NULL;
}

/* 把 ARGB 位图缩放到 (dw×dh) 并 alpha 混合到帧缓冲 (x,y)。
   目标像素取对应源区域的平均色（alpha 加权），避免透明边缘发黑。 */
void fbcon_draw_color_scaled(const uint8_t *argb, int sw, int sh,
                             int x, int y, int dw, int dh)
{
    if (!argb || sw <= 0 || sh <= 0 || dw <= 0 || dh <= 0) return;
    int W = (int)fb_info.width, H = (int)fb_info.height;

    for (int dy = 0; dy < dh; dy++) {
        int sy0 = dy * sh / dh;
        int sy1 = (dy + 1) * sh / dh;
        if (sy1 <= sy0) sy1 = sy0 + 1;
        int py = y + dy;
        if (py < 0 || py >= H) continue;

        for (int dx = 0; dx < dw; dx++) {
            int sx0 = dx * sw / dw;
            int sx1 = (dx + 1) * sw / dw;
            if (sx1 <= sx0) sx1 = sx0 + 1;
            int px = x + dx;
            if (px < 0 || px >= W) continue;

            uint32_t rs = 0, gs = 0, bs = 0, asum = 0, n = 0;
            for (int sy = sy0; sy < sy1 && sy < sh; sy++) {
                const uint8_t *row = argb + (sy * sw + sx0) * 4;
                for (int sx = sx0; sx < sx1 && sx < sw; sx++, row += 4) {
                    uint32_t a = row[3];      /* 字节序 B,G,R,A */
                    rs += (uint32_t)row[2] * a;
                    gs += (uint32_t)row[1] * a;
                    bs += (uint32_t)row[0] * a;
                    asum += a;
                    n++;
                }
            }
            if (!n || asum == 0) continue;    /* 全透明：保留背景 */

            uint32_t r = rs / asum, g = gs / asum, b = bs / asum;
            uint32_t a = asum / n;
            if (a == 0) continue;

            uint32_t *dstp = (uint32_t *)((uint8_t *)fb_info.virt_addr +
                                          py * fb_info.pitch + px * 4);
            uint32_t dst = *dstp;
            uint32_t dr = (dst >> 16) & 0xFF, dg = (dst >> 8) & 0xFF, db = dst & 0xFF;
            uint32_t ia = 255 - a;
            uint32_t nr = (r * a + dr * ia) / 255;
            uint32_t ng = (g * a + dg * ia) / 255;
            uint32_t nb = (b * a + db * ia) / 255;
            /* 帧缓冲是 XRGB8888：alpha 必须写 0xFF。写成 0 会让用户态"透明不写"
               的填像素路径把这格整个丢掉（光标备份还原失败 → 彩色字形处永久残影）。 */
            *dstp = 0xFF000000u | (nr << 16) | (ng << 8) | nb;
        }
    }
}

/* 在字符单元格内绘制彩色字形：先铺单元格底色（emoji 带透明区域，不铺底会
   叠在旧文字上），再等比缩放居中。cols = 占用的字符列数(通常 2)。
   命中并绘制返回 1，该码点不在彩色字库返回 0。供终端/桌面按码点直接调用。 */
int fbcon_draw_color_glyph(uint32_t cp, int x, int y, uint32_t bg, int cols)
{
    int sw = 0, sh = 0;
    const uint8_t *argb = fbcon_color_lookup(cp, &sw, &sh);
    if (!argb || sw <= 0 || sh <= 0) return 0;
    if (cols <= 0) cols = 2;

    int cw = cols * g_cell_w, ch = g_cell_h, r, c;
    if (fb_bg_is_background(bg)) {
        fbcon_fill_bg_rect(x, y, cw, ch);       /* 底色铺背景图(批量, 免逐像素) */
    } else {
        for (r = 0; r < ch; r++)
            for (c = 0; c < cw; c++)
                fbcon_putpixel(x + c, y + r, bg);
    }

    /* 等比缩放到单元格内（Twemoji 是正方形，宽格正好 16x16） */
    int dw = cw, dh = (int)((int64_t)sh * cw / sw);
    if (dh > ch) { dh = ch; dw = (int)((int64_t)sw * ch / sh); }
    if (dw <= 0) dw = 1;
    if (dh <= 0) dh = 1;
    fbcon_draw_color_scaled(argb, sw, sh,
                            x + (cw - dw) / 2, y + (ch - dh) / 2, dw, dh);
    return 1;
}

/* 按 Unicode 码点绘制一个字符(自动区分 ASCII/中文/单列扩展字符)。
   供Aura终端tty外壳模块绘制顶栏标题与状态栏中文标签。 */
void fbcon_draw_glyph(uint32_t cp, int x, int y, uint32_t fg, uint32_t bg)
{
    if (cp < 0x80) {
        if (cp > 127) cp = (uint32_t)'?';
        fbcon_draw_char(x, y, (char)cp, fg, bg);
        return;
    }
    /* 彩色字库优先：emoji 用彩色位图，其它码点仍走单色点阵 */
    if (fbcon_draw_color_glyph(cp, x, y, bg, 2)) return;
    int w = 2;
    const uint8_t *g = fbcon_resolve_glyph_ex(cp, &w);
    if (!g)
        fbcon_draw_char(x, y, '?', fg, bg);
    else if (w == 1)
        fbcon_draw_half(x, y, g, fg, bg);
    else
        fbcon_draw_cjk(x, y, g, fg, bg);
}

/* 放大绘制单色字形：scale=2 时 16x16 字模画成 2 字符格见方(32x32@100%)。
   终端面板用它把字库图标(U+E000 文件夹等)画大 —— 逐像素渲染在内核侧完成，
   用户态只需一次调用，避免"每像素一个 syscall"的开销。
   未收录码点退回 '?'；as-is 的宽/窄列由字库 wide 位决定。 */
void fbcon_draw_glyph_scaled(uint32_t cp, int x, int y, int scale,
                             uint32_t fg, uint32_t bg)
{
    int w = 2;
    const uint8_t *g;

    if (scale < 1) scale = 1;
    if (scale > 8) scale = 8;                    /* 防止误传超大值把画布刷满 */
    g = fbcon_resolve_glyph_ex(cp, &w);
    if (!g) { cp = (uint32_t)'?'; g = fbcon_resolve_glyph_ex(cp, &w); }
    if (!g) return;

    {
        int srcw = (w == 1) ? 8 : 16;
        int tw = g_cell_w * w * scale;
        int th = g_cell_h * scale;
        fb_fill_cell_bg(x, y, tw, th, bg);          /* 底色一次填完(有背景则铺图), 只补亮点 */
        for (int ty = 0; ty < th; ty++) {
            int sy = (int)((int64_t)ty * 16 / th);
            uint16_t row = (uint16_t)((g[sy * 2] << 8) | g[sy * 2 + 1]);
            for (int tx = 0; tx < tw; tx++) {
                int sx = (int)((int64_t)tx * srcw / tw);   /* 窄字形只取左 8 列 */
                if ((sx < 16) && ((row & (0x8000 >> sx)) != 0))
                    fbcon_putpixel(x + tx, y + ty, fg);
            }
        }
    }
}

/* 返回 framebuffer 画布信息(fbcon 内部状态只读副本) */
void fbcon_canvas_get(struct fbcon_canvas_info *out)
{
    if (!out) return;
    out->phys_addr   = fb_info.phys_addr;
    out->virt_addr   = fb_info.virt_addr;
    out->width       = fb_info.width;
    out->height      = fb_info.height;
    out->pitch       = fb_info.pitch;
    out->bpp         = fb_info.bpp;
    out->initialized = fb_info.initialized;
}

/* 返回文本网格状态(行数 + 当前前景/背景色) */
void fbcon_text_get(uint32_t *rows, uint32_t *fg, uint32_t *bg)
{
    if (rows) *rows = (uint32_t)con.rows;
    if (fg)   *fg   = con.fg_color;
    if (bg)   *bg   = con.bg_color;
}

/* 返回滚动视口状态(顶部逻辑行 + 总逻辑行) */
void fbcon_view_get(long *view_top, long *total_rows)
{
    if (view_top)   *view_top   = g_view_top;
    if (total_rows) *total_rows = g_total_rows;
}

/* 顶栏菜单点击产生的待执行命令(鼠标回调记录, 由 fbcon_cursor_tick 在锁外转交终端执行)。
   菜单项定义与命中检测在 终端模块/Aura终端tty外壳.c 的 shell_topbar_hit()。 */
static char g_topbar_pending_cmd[64];

/* 端口 IO(独立内联，其它模块复用) */
static inline uint8_t fbcon_inb(uint16_t port) {
    uint8_t v;
    asm volatile("inb %1, %0" : "=a"(v) : "Nd"(port));
    return v;
}
static inline void fbcon_outb(uint16_t port, uint8_t val) {
    asm volatile("outb %0, %1" :: "a"(val), "Nd"(port));
}

/* 局部刷新右栏状态：转发给 终端模块/Aura终端tty外壳模块绘制(顶栏装饰已迁出 fbcon) */
void fbcon_refresh_status(void)
{
    if (g_hook_shell_status) g_hook_shell_status();
}

/* 鼠标左键点击顶栏菜单项 -> 转发给 终端模块/Aura终端tty外壳模块做命中检测。
   命中则返回命令字符串, 由 fbcon 在锁外转交 terminal_execute_cmd 执行。 */
static void fbcon_mouse_cb(int16_t dx, int16_t dy, uint8_t buttons)
{
    (void)dx; (void)dy;
    static uint8_t s_prev_btn = 0;
    uint8_t left = buttons & 0x01;
    if (!(left && !(s_prev_btn & 0x01))) {   /* 仅在按下边沿响应 */
        s_prev_btn = buttons;
        return;
    }
    s_prev_btn = buttons;

    const char *cmd = g_hook_shell_hit ? g_hook_shell_hit() : NULL;
    if (cmd && cmd[0])
        strncpy(g_topbar_pending_cmd, cmd, sizeof(g_topbar_pending_cmd) - 1);
}

/* : 锁存当前逻辑行的前景色 —— 仅在该行【首字符】写入时记录,
   行中改主题不影响本行已写内容(重绘时整行按锁存色渲染)。 */
static inline void fb_sb_note_color(void)
{
    int idx = (int)(g_total_rows % SB_MAX);
    if (g_sb_len[idx] == 0)
        g_sb_fg[idx] = con.fg_color;
}

/* 记录一个显示格的颜色(宽字符占 2 列 → 连续调用两次)。
   与文本写入同步: g_sb_cols 是"已写显示列数", 重绘时按 col 索引取色。 */
static inline void fb_sb_note_cell(uint32_t color)
{
    int idx, c;
    if (!g_sb_color_ok) return;              /* 未初始化/分配失败 → 行级色回退 */
    idx = (int)(g_total_rows % SB_MAX);
    c = g_sb_cols[idx];
    if (c < SB_COLS) {
        g_sb_color[idx * SB_COLS + c] = color;   /* 一维存储, 便于整块堆分配 */
        g_sb_cols[idx] = c + 1;
    }
}

/* 在 mm_init 之后由内核入口调用 —— 此时 kmalloc 才可用(fbcon_init 更早)。
   一次分配"颜色表 + 列计数表"; 失败时不启用, 重绘保持行级颜色(原行为)。 */
int fbcon_scrollback_color_init(void)
{
    extern void *kmalloc(unsigned long size, unsigned int flags);
    unsigned long cells = (unsigned long)SB_MAX * SB_COLS;
    unsigned long bytes = cells * sizeof(uint32_t) + (unsigned long)SB_MAX * sizeof(int);
    uint8_t *p;
    if (g_sb_color_ok) return 1;
    p = (uint8_t *)kmalloc(bytes, 0);
    if (!p) return 0;
    g_sb_color = (uint32_t *)p;
    g_sb_cols  = (int *)(p + cells * sizeof(uint32_t));
    for (int i = 0; i < SB_MAX; i++) g_sb_cols[i] = 0;
    /* 当前行在启用前已写入若干字符: 按该行默认色补齐颜色列, 保证
       后续字符的颜色从正确的显示列开始(否则会整体左移)。 */
    {
        int cur = (int)(g_total_rows % SB_MAX);
        int n = (int)con.x;
        uint32_t lc = (g_sb_len[cur] == 0) ? con.fg_color : g_sb_fg[cur];
        if (n > SB_COLS) n = SB_COLS;
        for (int i = 0; i < n; i++)
            g_sb_color[cur * SB_COLS + i] = lc;
        g_sb_cols[cur] = n;
    }
    g_sb_color_ok = 1;
    return 1;
}

/* 把码点按 UTF-8 编码写回当前行的 scrollback（供整屏重绘按原码点恢复字形）。
   Unicode 18.0 全码点空间含增补平面(U+10000+)，必须支持 4 字节。 */
static void fb_sb_append_cp(uint32_t u)
{
    int base = g_sb_len[g_total_rows % SB_MAX];
    uint8_t tmp[4];
    int tn, r;
    if (u < 0x800) {
        tmp[0] = (uint8_t)(0xC0 | (u >> 6));
        tmp[1] = (uint8_t)(0x80 | (u & 0x3F));
        tn = 2;
    } else if (u < 0x10000) {
        tmp[0] = (uint8_t)(0xE0 | (u >> 12));
        tmp[1] = (uint8_t)(0x80 | ((u >> 6) & 0x3F));
        tmp[2] = (uint8_t)(0x80 | (u & 0x3F));
        tn = 3;
    } else {
        tmp[0] = (uint8_t)(0xF0 | (u >> 18));
        tmp[1] = (uint8_t)(0x80 | ((u >> 12) & 0x3F));
        tmp[2] = (uint8_t)(0x80 | ((u >> 6) & 0x3F));
        tmp[3] = (uint8_t)(0x80 | (u & 0x3F));
        tn = 4;
    }
    if (base + tn < SB_COLS * 4) {
        for (r = 0; r < tn; r++)
            g_sb[g_total_rows % SB_MAX][base + r] = (char)tmp[r];
        g_sb_len[g_total_rows % SB_MAX] = base + tn;
    }
}

/* 渲染一行历史文本到屏幕行 srow（局部 UTF-8 解码，不依赖全局状态机）
   fg: 该行锁存的前景色(由 fb_redraw_all 按行传入, 不再统一用 con.fg_color) */
static void fb_render_line(const char *s, int len, int srow, uint32_t fg,
                           const uint32_t *cell_fg, int color_cols)
{
    int col = 0, k;
    uint32_t cp = 0, acc = 0;
    int remain = 0;
    for (k = 0; k < len; k++) {
        uint8_t c = (uint8_t)s[k];
        if (remain == 0) {
            if (c < 0x80) { cp = c; remain = 0; }
            else if ((c & 0xE0) == 0xC0) { remain = 1; acc = c & 0x1F; continue; }
            else if ((c & 0xF0) == 0xE0) { remain = 2; acc = c & 0x0F; continue; }
            else if ((c & 0xF8) == 0xF0) { remain = 3; acc = c & 0x07; continue; }
            else continue;
        } else {
            if ((c & 0xC0) != 0x80) { remain = 0; continue; }
            acc = (acc << 6) | (c & 0x3F);
            if (--remain > 0) continue;
            cp = acc;
        }
        if (col >= (int)con.cols) break;
        /* : 逐列取色 —— 行内有多种颜色时(提示符亮绿 + 默认色)还原原样。
           只使用该行【已记录】的列(0..color_cols-1), 其余回退行默认色 ——
           这样颜色表启用之前写下的启动日志行、或环形复用后被重置的行,
           重绘时不会读到未初始化的颜色。 */
        uint32_t cf = (cell_fg && col < color_cols && col < SB_COLS) ? cell_fg[col] : fg;
        if (cp < 0x80) {
            fbcon_draw_char(PX_G(col), PY_G(srow), (char)cp, cf, con.bg_color);
            col++;
        } else {
            /* 彩色字形(emoji)：与 fbcon_putchar 一样占 2 列, 重绘时保持一致 */
            if (fbcon_color_lookup(cp, NULL, NULL)) {
                if (col + 2 > (int)con.cols) break;
                fbcon_draw_color_glyph(cp, PX_G(col), PY_G(srow), con.bg_color, 2);
                col += 2;
                continue;
            }
            int w = 2;
            const uint8_t *g = fbcon_resolve_glyph_ex(cp, &w);
            if (g) {
                if (col + w > (int)con.cols) break;
                if (w == 1)
                    fbcon_draw_half(PX_G(col), PY_G(srow), g, cf, con.bg_color);
                else
                    fbcon_draw_cjk(PX_G(col), PY_G(srow), g, cf, con.bg_color);
                col += w;
            } else {
                fbcon_draw_char(PX_G(col), PY_G(srow), '?', cf, con.bg_color);
                col++;
            }
        }
    }
}

/* ===== 屏幕重绘计数 =====
   ring3 的用户态外壳(终端模块 .aua)收不到内核钩子, 内核一旦重画/清屏,
   用户态自己画在【右侧面板】里的分隔线与内容就会被抹掉且无人补画
   (表现为"中/下两个框的白条经常自动消失")。
   这里给每次整屏重绘(+清屏)递增一个计数, 用户态轮询它即可知道
   "画面被内核动过", 自行补画面板 —— 自愈, 不依赖跨环回调。 */
static uint32_t g_paint_epoch = 0;
uint32_t fbcon_paint_epoch(void) { return g_paint_epoch; }

/* 光标"实际画过"标志(定义在光标块, 此处前置声明供 fb_redraw_all 使用) */
static int g_cursor_drawn;

/* 按当前视口整屏重绘文本区 + 边框 + 顶栏 + 滚动条 */
static void fb_redraw_all(void)
{
    int top = FB_TEXT_TOP, bot = FB_TEXT_BOT;
    int y, s, W = (int)fb_info.width;
    g_paint_epoch++;                    /* 用户态据此感知"内核重画了屏幕" */
    /* 只清正文列：整行宽会擦掉左右边框与滚动条。
       : 底色必须按像素采样背景图(fb_bg_argb)，不能直接写 con.bg_color ——
       否则整片正文区先被涂成纯黑, 之后只把"有字符的格子"补回背景图, 于是
       表现为"有内容的地方正常、空白区域全黑"。 */
    int x0 = FB_EDGE_X + FB_TEXT_PAD_X;
    int x1 = x0 + (int)con.cols * g_cell_w;
    if (x1 > W) x1 = W;
    for (y = top; y < bot; y++) {
        uint32_t *dst = (uint32_t *)((uint8_t *)fb_info.virt_addr + y * fb_info.pitch);
        for (int x = x0; x < x1; x++) dst[x] = fb_bg_argb(x, y);
    }
    /* 逐屏幕行渲染历史。
        L <= g_total_rows —— 必须包含"当前输入行"(L == g_total_rows)。
       之前用 L < g_total_rows 会漏掉当前行(提示符/已输入内容); 滚动触发的整屏
       重绘把它擦掉后无人补画, 表现为"滚回底部时最下面一行(提示符/光标)不见了,
       按回车重新打印提示符才恢复"。 */
    for (s = 0; s < (int)con.rows; s++) {
        long L = g_view_top + s;
        if (L >= 0 && L <= g_total_rows)
            fb_render_line(g_sb[L % SB_MAX], g_sb_len[L % SB_MAX], s,
                           g_sb_fg[L % SB_MAX],         /* 行默认色(空位回退) */
                           g_sb_color ? (g_sb_color + (L % SB_MAX) * SB_COLS)
                                      : NULL,           /* 逐列颜色(保持原样) */
                           g_sb_cols ? g_sb_cols[L % SB_MAX] : 0);
    }
    /* 命令行装饰由用户态 .aua 经钩子注册; 带重入闸门(见 g_in_shell_decor 注释) */
    if (g_hook_shell_decor && !g_in_shell_decor) {
        g_in_shell_decor = 1;
        g_hook_shell_decor();
        g_in_shell_decor = 0;
    }
    g_cursor_drawn = 0;                             /* 整屏重绘已抹掉旧光标像素, 别再按旧位置擦(S2) */
    fbcon_force_cursor_show_unlocked();             /* 整屏重绘后立即恢复光标 */
}

/* 小幅滚动：正文像素整体搬移，只补画新露出的行。
   整屏 fb_redraw_all 从第 0 行往下逐行重画，观感是"自上而下刷新"；
   视口只挪几行时没必要整屏重绘。 */
static void fb_scroll_blit(long shift)
{
    int rows = (int)con.rows;
    int ch   = g_cell_h;
    int top  = FB_TEXT_TOP;
    int x0   = FB_EDGE_X + FB_TEXT_PAD_X;
    int x1   = x0 + (int)con.cols * g_cell_w;
    uint64_t pitch = fb_info.pitch;
    uint8_t *base;
    int bytes;

    if (x1 > (int)fb_info.width) x1 = (int)fb_info.width;
    bytes = (x1 - x0) * 4;
    base  = (uint8_t *)fb_info.virt_addr + (uint64_t)x0 * 4;

    if (shift > 0) {
        /* 视口下移：正文上移，自顶向下搬 */
        for (int r = 0; r + (int)shift < rows; r++) {
            uint8_t *dst = base + (uint64_t)(top + r * ch) * pitch;
            uint8_t *src = base + (uint64_t)(top + (r + (int)shift) * ch) * pitch;
            for (int i = 0; i < ch; i++)
                memcpy(dst + (uint64_t)i * pitch, src + (uint64_t)i * pitch, bytes);
        }
    } else {
        /* 视口上移：正文下移，自底向上搬 */
        int s = (int)(-shift);
        for (int r = rows - 1; r >= s; r--) {
            uint8_t *dst = base + (uint64_t)(top + r * ch) * pitch;
            uint8_t *src = base + (uint64_t)(top + (r - s) * ch) * pitch;
            for (int i = 0; i < ch; i++)
                memcpy(dst + (uint64_t)i * pitch, src + (uint64_t)i * pitch, bytes);
        }
    }

    /* 露出行：清正文列后按逻辑行补画 */
    int r0 = (shift > 0) ? rows - (int)shift : 0;
    int r1 = (shift > 0) ? rows : (int)(-shift);
    for (int s = r0; s < r1; s++) {
        long L = g_view_top + s;
        uint8_t *dst = base + (uint64_t)(top + s * ch) * pitch;
        for (int i = 0; i < ch; i++) {
            uint32_t *px = (uint32_t *)(dst + (uint64_t)i * pitch);
            /* 底色改铺背景图(无背景时 fb_bg_argb 直接返回 con.bg_color) */
            for (int x = 0; x < (x1 - x0); x++) px[x] = fb_bg_argb(x0 + x, top + s * ch + i);
        }
        if (L >= 0 && L <= g_total_rows)
            fb_render_line(g_sb[L % SB_MAX], g_sb_len[L % SB_MAX], s,
                           g_sb_fg[L % SB_MAX],
                           g_sb_color ? (g_sb_color + (L % SB_MAX) * SB_COLS) : NULL,
                           g_sb_cols ? g_sb_cols[L % SB_MAX] : 0);
    }
    /* 不动装饰钩子：边框未脏，钩子会整屏重画外框；滚动条由调用方补 */
    g_cursor_drawn = 0;                             /* blit 已抹掉旧光标像素(S2) */
    fbcon_force_cursor_show_unlocked();
}

/* 键盘上下键滚动视口（delta<0 上滑看历史，delta>0 下滑回最新） */
void fbcon_view_scroll(int delta)
{
    uint64_t flags;
    if (!fb_info.initialized || g_fbcon_suspended)
        return;
    fb_lock_irqsave(&flags);
    /* 视口上限必须与 fb_commit_newline 的跟随值一致——正常输出时
       view_top = total - rows + 1(末行留给当前输入行/光标, 故光标 dy 最大为 rows-1)。
       此处原为 total - rows(少 1), 导致滚动"往返回到底部"后画面比正常状态多顶出
       一行: 内容整体上移、光标行被挤出白框(实测"内容超出白线")。 */
    long max_top = g_total_rows - (long)con.rows + 1;
    if (max_top < 0) max_top = 0;
    long new_top = g_view_top + delta;
    if (new_top < 0) new_top = 0;
    if (new_top > max_top) new_top = max_top;
    /* 只有视口真的变化才动画面：小幅搬像素，跨屏才整屏重绘 */
    if (new_top != g_view_top) {
        long shift = new_top - g_view_top;
        g_view_top = new_top;
        if (shift >= (long)con.rows || shift <= -(long)con.rows)
            fb_redraw_all();
        else
            fb_scroll_blit(shift);
    }
    fb_unlock_irqrestore(flags);
}

/* 前向声明 */
static void fb_scroll(void);
static int  fb_commit_newline(int *pdy);   /* 提交换行(维护 scrollback 视口) */

/* 光标闪烁——基于真实时间 500ms 周期翻转，不随按键重置相位。
   这样光标在输入时也会持续闪烁，与通用终端行为一致。 */
static uint64_t g_cursor_last_toggle_us = 0;
static int      g_cursor_show = 1;
static int      g_cursor_last_x = 0;
static int      g_cursor_last_y = 0;
static int      g_cursor_drawn = 0;   /* 上次是否真的画了光标(视口外画不出, 别记录成画过) */
#define CURSOR_BLINK_US 500000   /* 500ms */

/* 输出行 dy 是否落在当前可视视口内。
   回看历史(g_view_top < max_top)时 dy = g_total_rows - g_view_top 会 >= con.rows;
   若照常绘制, 字符/光标会画到白框之外(实测"内容超出白线")。 */
static inline int fb_dy_in_view(int dy) {
    return dy >= 0 && dy < (int)con.rows;
}

/* 强制更新光标位置（无锁版本——调用者已持有 fb 锁）。
   清除旧位置并在当前 con.x/con.y 绘制光标；不重置闪烁相位，
   保持光标以稳定节奏闪烁。 */
static void fbcon_force_cursor_show_unlocked(void)
{
    int dy = (int)(g_total_rows - g_view_top);
    /* 仅当上次真的画过光标才擦旧位置: 视口外记录的旧位置会把正文/边框擦出洞(S2) */
    if (g_cursor_drawn && g_cursor_show && g_hook_shell_clear_cur)
        g_hook_shell_clear_cur(PX_G(g_cursor_last_x), PY_G(g_cursor_last_y));
    g_cursor_drawn = 0;
    if (g_hook_shell_draw_cur && fb_dy_in_view(dy)) {   /* 视口外不画光标 */
        g_hook_shell_draw_cur(PX_G(con.x), PY_G(dy), con.fg_color);
        g_cursor_drawn = 1;
    }
    g_cursor_show = 1;
    g_cursor_last_x = (int)con.x;
    g_cursor_last_y = dy;
}

void fbcon_force_cursor_show(void)
{
    uint64_t flags;
    if (!fb_info.initialized || g_fbcon_suspended)
        return;
    fb_lock_irqsave(&flags);
    fbcon_force_cursor_show_unlocked();
    fb_unlock_irqrestore(flags);
}

/* 若光标不在行首，输出回车换行——命令提示符前调用，保证
   提示符从新行开始，避免输出缺少换行时粘附在前一行。 */
void fbcon_newline_if_needed(void)
{
    uint64_t flags;
    if (!fb_info.initialized || g_fbcon_suspended)
        return;
    fb_lock_irqsave(&flags);
    if (con.x != 0) {
        int dy;
        fb_commit_newline(&dy);
        fbcon_force_cursor_show_unlocked();
    }
    fb_unlock_irqrestore(flags);
}

/* 挂起/恢复 fbcon 渲染（桌面模式用——避免 cursor tick + 终端输出覆盖桌面） */
void fbcon_suspend(void) { g_fbcon_suspended = 1; }
void fbcon_resume(void)  { g_fbcon_suspended = 0; }

void fbcon_cursor_tick(void)
{
    uint64_t flags;
    uint64_t now;
    if (!fb_info.initialized || g_fbcon_suspended)
        return;
    fb_lock_irqsave(&flags);
    now = 平台_取微秒();
    /* 用真实时间周期翻转，避免依赖中断计数器频率。
       首次启动时 last_toggle_us 为 0，以第一次调用时间为基准。 */
    if (g_cursor_last_toggle_us == 0)
        g_cursor_last_toggle_us = now;
    if (now - g_cursor_last_toggle_us >= CURSOR_BLINK_US) {
        g_cursor_last_toggle_us = now;
        int dy = (int)(g_total_rows - g_view_top);
        /* 翻转前擦除旧位置(仅当上次真的画过——S2)，避免残影与擦洞。 */
        if (g_cursor_drawn && g_cursor_show && g_hook_shell_clear_cur)
            g_hook_shell_clear_cur(PX_G(g_cursor_last_x), PY_G(g_cursor_last_y));
        g_cursor_drawn = 0;
        g_cursor_show = !g_cursor_show;
        if (g_cursor_show) {
            if (g_hook_shell_draw_cur && fb_dy_in_view(dy)) {   /* 视口外不画 */
                g_hook_shell_draw_cur(PX_G(con.x), PY_G(dy), con.fg_color);
                g_cursor_drawn = 1;
            }
        } else {
            if (g_hook_shell_clear_cur && fb_dy_in_view(dy))
                g_hook_shell_clear_cur(PX_G(con.x), PY_G(dy));
        }
        g_cursor_last_x = (int)con.x;
        g_cursor_last_y = dy;
    }
    /* 顶栏右栏状态刷新：每 tick 调用，内部以 RTC 秒值/占用率变化去重，
       只有真正变化才重绘对应段(不整栏重绘)。不依赖外部计时器，
       只要时钟中断持续触发(100Hz)，秒就会随 RTC 跳动而自动刷新。 */
    fbcon_refresh_status();
    fb_unlock_irqrestore(flags);

    /* 执行顶栏菜单点击触发的命令(锁外, 避免重入死锁)。
        优先交给"顶栏自带动作"钩子(Aura终端tty外壳.c 的 shell_topbar_exec,
       内部直接实现 清屏/重启/关机——与顶栏菜单定义放在一起); 未注册时回退
       终端命令系统(内核侧为弱桩, 用户态终端接管时同样可用)。 */
    if (g_topbar_pending_cmd[0]) {
        char cmdbuf[64];
        strncpy(cmdbuf, g_topbar_pending_cmd, sizeof(cmdbuf) - 1);
        cmdbuf[sizeof(cmdbuf) - 1] = '\0';
        g_topbar_pending_cmd[0] = '\0';
        if (g_hook_shell_exec)
            g_hook_shell_exec(cmdbuf);
        else
            terminal_execute_cmd(cmdbuf);
    }
}

/* 滚动屏幕 */
static void fb_scroll(void)
{
    int line_bytes = (int)fb_info.pitch;
    int ch = g_cell_h;
    int top = FB_TEXT_TOP;
    int x0 = FB_EDGE_X + FB_TEXT_PAD_X;
    int x1 = x0 + (int)con.cols * g_cell_w;
    uint8_t *base;
    int bytes;

    if (con.rows <= 0) return;
    /* 【背景图】带背景时不能做"正文上移一行"的 memcpy —— 那会把背景图
       一起卷走, 输出几十行后背景就错位成一段重复图案。改为整屏重绘: 每行先按
       固定坐标铺背景, 再重画该行文字(fb_redraw_all 已按此实现), 背景视觉上固定。 */
    if (g_bg_pix) { fb_redraw_all(); return; }
    if (x1 > (int)fb_info.width) x1 = (int)fb_info.width;
    bytes = (x1 - x0) * 4;
    base  = (uint8_t *)fb_info.virt_addr + (uint64_t)x0 * 4;

    /* 正文上移一行，只动正文列，边框/滚动条原地不动 */
    for (int r = 0; r + 1 < (int)con.rows; r++) {
        uint8_t *dst = base + (uint64_t)(top + r * ch) * line_bytes;
        uint8_t *src = base + (uint64_t)(top + (r + 1) * ch) * line_bytes;
        for (int i = 0; i < ch; i++)
            memcpy(dst + (uint64_t)i * line_bytes, src + (uint64_t)i * line_bytes, bytes);
    }

    /* 清底行正文列 */
    {
        uint8_t *dst = base + (uint64_t)(top + ((int)con.rows - 1) * ch) * line_bytes;
        for (int i = 0; i < ch; i++) {
            uint32_t *px = (uint32_t *)(dst + (uint64_t)i * line_bytes);
            for (int x = 0; x < (x1 - x0); x++) px[x] = con.bg_color;
        }
    }
    /* 不调装饰钩子：边框未脏，滚动条由调用方补 */
}

/* ========== 外部接口 ========== */

/* GOP 帧缓冲可能位于 >4GB 高物理地址（真实硬件如联想Y9000P 的 iGPU
   GOP framebuffer 常映射到高位）。启动页表只恒等映射 0-4GB，直接把物理地址
   当虚拟地址写会 page fault → 黑屏。故 >4GB 时用 map_page_2m 映射到高半区
   虚拟地址（0xFFFF800000000000 起），避开 0-4GB 物理内存恒等映射区。
   低 4GB 的 fb 仍用恒等映射（VBox/QEMU 情形）。 */
static uint64_t fbcon_map_fb(uint64_t fb_phys, uint64_t fb_size) {
    if (fb_phys < 0x100000000ULL) {            /* <4GB: 恒等区全覆盖 */
        fb_info.virt_addr = (volatile uint8_t *)(uintptr_t)fb_phys;
        return 0x100000000ULL - fb_phys;       /* 可用到 4GB 边界 */
    }
    extern void map_page_2m(uint64_t virt, uint64_t phys);
    uint64_t phys_aligned = fb_phys & ~0x1FFFFFULL;   /* 2MB 对齐 */
    uint64_t off = fb_phys - phys_aligned;
    uint64_t fb_len = fb_size + off;
    uint64_t num_pages = (fb_len + 0x1FFFFFULL) >> 21;
    uint64_t virt_base = 0xFFFF800000000000ULL;
    if (num_pages > 512) return 0;   /* 上限 1GB: +1GB 起是驱动 MMIO 窗口, 超界宁可失败(M10) */
    for (uint64_t i = 0; i < num_pages; i++)
        map_page_2m(virt_base + (i << 21), phys_aligned + (i << 21));
    fb_info.virt_addr = (volatile uint8_t *)(virt_base + off);
    return (num_pages << 21) - off;        /* 自 virt_addr 起的可用长度 */
}

/* 计算文本网格大小 (8x16像素字符)， 向内切出边距带给白框/滚动条。
   文本区左右各留 FB_TEXT_PAD_X，避开白框内线、滚动条轨道；
   上下各留 FB_MARGIN_Y，避开白框内线与顶栏。
   【抽出为独立函数】fbcon_init 与运行期改分辨率(fbcon_set_resolution)
   共用同一份网格计算 —— 单一真值源，避免两处各算一遍改出不一致的行列数。 */
static void fbcon_setup_grid(uint32_t width, uint32_t height)
{
    (void)height;   /* 高度不参与列数计算；保留参数以维持调用点签名 */
    /* 正文区右界 = 屏幕 2/3 处（右侧 1/3 是独立面板，外壳在此画竖分隔线，
       该面板内部再横向三等分——分栏几何全在用户态外壳里，内核只认这条竖线）。
       留白内靠左给滚动条一格 + 2px 间隙：滚动条与正文都不越过 2/3 线。 */
    int content_right = (int)((int64_t)width * 2 / 3);
    int text_w = content_right
               - FB_EDGE_X - FB_TEXT_PAD_X
               - g_cell_w - 2;
    if (text_w < 8) text_w = 8;
    con.cols = text_w / g_cell_w;
    if (con.cols > SB_COLS) con.cols = SB_COLS;   /* 逐列颜色表宽 SB_COLS, 超出列无颜色记录(M9) */

    int text_h = FB_TEXT_BOT - FB_TEXT_TOP;
    if (text_h < 16) text_h = 16;
    con.rows = text_h / g_cell_h;
    con.x = 0;
    con.y = 0;
    con.fg_color = 0x00FF41;   /* 网页版主色 Matrix 绿（模仿 AuraOS网页版.html） */
    con.bg_color = color_palette[0];   /* 黑色 */
    con.cursor_visible = 1;
}

/* 初始化帧缓冲控制台 */
int fbcon_init(uint64_t fb_phys, uint32_t width, uint32_t height, uint32_t pitch, uint32_t bpp)
{
    /* 全部渲染路径按 4 字节/像素寻址: 非 32bpp 帧缓冲整屏错位且末行越界写(F1)。
       内核启动路径恒以 vbe_set_resolution(…,32) 自举, 正常不会走到; 非法参数拒绝。 */
    if (bpp != 32) {
        extern int printk_impl(const char *fmt, ...);
        printk_impl("[FB] 拒绝初始化: bpp=%u 非 32(fbcon 仅支持 32bpp)\n", (unsigned)bpp);
        return -1;
    }
    /* 保存帧缓冲信息 */
    uint64_t fb_len = (uint64_t)pitch * height;
    fb_info.phys_addr = fb_phys;
    fb_info.width = width;
    fb_info.height = height;
    fb_info.pitch = pitch;
    fb_info.bpp = bpp;

    /* 映射 GOP 帧缓冲（高物理地址需 map_page_2m 到高半区虚拟地址）
       M3: 映射不足(高地址 fb 超出 1GB 窗口/失败)则拒绝初始化, 防越界写。 */
    fb_info.map_size = fbcon_map_fb(fb_phys, (uint64_t)pitch * height);
    if (fb_info.map_size < fb_len) {
        extern int printk_impl(const char *fmt, ...);
        printk_impl("[FB] 帧缓冲映射不足: map=0x%lx need=0x%lx\n",
                    (unsigned long)fb_info.map_size, (unsigned long)fb_len);
        return -1;
    }

    /* 趁此刻还没切过 CR3，把内核主页表的物理地址记下来。
       以后调度器要切回"内核完整视图"时用它 —— 不能用 pt_kernel_root() 现读，
       那是【当前】CR3，切到某个进程的私有页表后就读错了。 */
    {
        extern void pt_record_kernel_root(void);
        pt_record_kernel_root();
    }

    /* 【初始化期事实报告，非运行期探针】framebuffer 的物理地址、虚拟
       地址、映射分支此前从未被打印，导致"桌面渲染 rc=0、PERF 计数在涨、屏幕不
       显示"无法定位：物理地址对不对 / 虚拟地址算得对不对，全在黑盒里。
       只在初始化时打一次。
       注：本文件未 include Aura内核唯一总契约头.h（无 printk 宏），故用同义入口
       printk_impl，避免为一行日志把整个内核头拉进 fbcon 的编译单元。 */
    extern int printk_impl(const char *fmt, ...);
    printk_impl("[FB] 帧缓冲: 物理=%lx -> 虚拟=%lx  %ux%u pitch=%u bpp=%u 映射=%s\n",
           (unsigned long)fb_phys, (unsigned long)(uintptr_t)fb_info.virt_addr,
           (unsigned)width, (unsigned)height, (unsigned)pitch, (unsigned)bpp,
           fb_phys < 0x100000000ULL ? "恒等(<4GB)" : "map_page_2m(高半区)");

    /* 文本网格（与 fbcon_set_resolution / fbcon_set_zoom 共用同一份计算） */
    fbcon_update_metrics();
    fbcon_setup_grid(width, height);
    /* 【启动观感诊断】把网格几何摊开打出来：日志第一行落在屏幕
       哪个像素由 FB_MARGIN_Y 决定，可见行数由 con.rows 决定。"开机时文字
       只占下半屏、然后才往上滚"这类问题，靠这两个数就能判断是几何算错、
       还是初始行号(g_total_rows/g_view_top)没归零。 */
    printk_impl("[FB] 网格: 列=%d 行=%d 字格=%dx%d 上边距=%d 缩放=%d%% 首行y=%d\n",
                (int)con.cols, (int)con.rows, (int)g_cell_w, (int)g_cell_h,
                (int)FB_MARGIN_Y, (int)g_zoom_pct, (int)PY_G(0));

    fb_info.initialized = 1;

    /* 初始化软件 wall-clock(只读一次 RTC，之后用单调时钟累加) */
    time_init_clock();

    /* 注册鼠标回调, 支持点击顶栏菜单执行命令 */
    mouse_set_callback(fbcon_mouse_cb);

    /* Aura终端tty外壳装饰钩子不再由内核硬编码注册。
       Aura终端tty外壳.c 已迁用户态, 与终端模块一同编入 Aura终端tty.aua,
       由终端模块 shell_init() 经 fbcon_register_shell_hooks 注册装饰。
       此处仅保留 fbcon 侧可空钩子(g_hook_*)与调用点(默认 NULL=无装饰)。 */

    /* 清屏 */
    fbcon_clear();

    return 0;
}

/* ============================================================================
 * 可选分辨率档位表（运行期改分辨率的候选清单）
 * ----------------------------------------------------------------------------
 * 单一真值源放在内核：用户态命令只按【序号】取，不自己另存一份 —— 同一事实存
 * 两份必然漂移（命令行改了一份、终端显示的还是另一份）。
 * 排序规则：宽度升序，同宽再按高度升序 ⇒ 序号 1..N 就是"从低到高"。
 * 说明：能否真的设上去取决于硬件（Bochs VBE DISPI），设不上时内核如实报错。
 * ==========================================================================*/
typedef struct { int w, h; } fbcon_res_t;

static const fbcon_res_t g_fb_res_table[] = {
    {  800,  600},
    { 1024,  768},
    { 1280,  720},
    { 1280,  800},
    { 1280, 1024},
    { 1360,  768},
    { 1366,  768},
    { 1440, 1080},
    { 1600, 1200},
    { 1680, 1050},
    { 1920, 1080},
    { 1920, 1200},
    { 2048, 1536},
    { 2560, 1440},
    { 2560, 1600},
};
#define FB_RES_COUNT ((int)(sizeof(g_fb_res_table) / sizeof(g_fb_res_table[0])))

/* 档位总数（供用户态渲染清单） */
int fbcon_res_count(void) { return FB_RES_COUNT; }

/* 按序号取档位（序号从 1 起）。成功返回 1；序号越界返回 0。 */
int fbcon_res_get(int index, int *w, int *h)
{
    if (index < 1 || index > FB_RES_COUNT) return 0;
    if (w) *w = g_fb_res_table[index - 1].w;
    if (h) *h = g_fb_res_table[index - 1].h;
    return 1;
}

/* ============================================================================
 * 运行期调整显示分辨率（供终端命令 res 调用）
 * ----------------------------------------------------------------------------
 * 通道：Bochs VBE 扩展（DISPI 端口 0x01CE/0x01CF）—— 本内核唯一能在运行期改
 *   视频模式的通道；写 DISPI ID 不在 0xB0C0~0xB0C5 ⇒ 该硬件不支持 ⇒ 如实返回
 *   错误码，不假装成功。
 * 显存：LFB 物理基址在 DISPI 切模式下保持不变（ENABLE|LFB 语义），故这里只更新
 *   几何尺寸，不重新映射页表（避免重复 map_page_2m）。
 *   ⚠ 若目标硬件在切模式后真的换了 LFB 基址，画面会错位 —— 此时用 `res` 切回
 *     原分辨率即可恢复（键盘输入不受影响）。
 * ==========================================================================*/
int fbcon_set_resolution(int w, int h)
{
    if (!fb_info.initialized) return -1;                 /* 帧缓冲未就绪 */
    if (w < 640 || w > 3840 || h < 480 || h > 2160) return -2;   /* 参数越界 */
    w &= ~1; h &= ~1;                     /* DISPI 要求 XRES/YRES 为偶数 */

    /* 【补齐】在【切换硬件之前】先按保守值验证/建立映射。
       原实现只在 fbcon_init 检查映射长度，改分辨率路径直接 fbcon_clear()
       整屏重绘 —— 一旦显存窗口不足（高地址 fb 超出 1GB 上限、或低 4GB
       fb 靠近 4GB 边界），就会写到未映射内存触发 #PF，而且此时硬件已经
       切到新模式，连回退都难。pitch 恒 >= w*4，故 need_min 是安全下界。 */
    {
        extern int printk_impl(const char *fmt, ...);
        uint64_t need_min = (uint64_t)(uint32_t)w * 4u * (uint64_t)(uint32_t)h;
        uint64_t probe = fbcon_map_fb(fb_info.phys_addr, need_min);
        if (probe < need_min) {
            printk_impl("[FB] 改分辨率: 预估映射不足 map=0x%lx need=0x%lx\n",
                        (unsigned long)probe, (unsigned long)need_min);
            return -6;                  /* 不碰硬件，状态保持原样 */
        }
    }

    extern bool vbe_set_resolution(uint16_t x, uint16_t y, uint16_t bpp);
    extern bool vmware_set_resolution(uint16_t x, uint16_t y, uint16_t bpp);
    extern int  vmware_svga_present(void);

    if (vbe_set_resolution((uint16_t)w, (uint16_t)h, 32)) {
        fb_info.pitch = (uint32_t)w * 4;          /* DISPI: VIRT_WIDTH = XRES */
    } else if (g_vbe_fail == 1) {
        /* 无 DISPI（VMware）：走 SVGA II */
        extern uint64_t vmware_fb_phys(void);
        extern uint32_t vmware_fb_pitch(void);
        if (!vmware_set_resolution((uint16_t)w, (uint16_t)h, 32))
            return vmware_svga_present() ? -5 : -3;
        fb_info.phys_addr = vmware_fb_phys();
        fb_info.pitch     = vmware_fb_pitch();
    } else {
        if (g_vbe_fail == 2) return -4;           /* 显存不足 */
        return -5;                                 /* 硬件拒绝 */
    }

    /* 新几何可能超出原映射：按需补映射（低 4GB 恒等区无需动作）。
       用【真实 pitch】再精确校验一次：VMware 后端的 pitch 可能 > w*4，
       保守预估通过不代表实际够用。失败时不改 width/height/pitch，
       也不整屏重绘（避免写未映射内存）。 */
    uint64_t need = (uint64_t)fb_info.pitch * (uint64_t)(uint32_t)h;
    fb_info.map_size = fbcon_map_fb(fb_info.phys_addr, need);
    if (fb_info.map_size < need) {
        extern int printk_impl(const char *fmt, ...);
        printk_impl("[FB] 改分辨率: 实际映射不足 map=0x%lx need=0x%lx\n",
                    (unsigned long)fb_info.map_size, (unsigned long)need);
        return -6;
    }

    fb_info.width  = (uint32_t)w;
    fb_info.height = (uint32_t)h;
    fb_info.bpp    = 32;

    fbcon_setup_grid((uint32_t)w, (uint32_t)h);   /* 行列数按新尺寸重算 */
    fbcon_clear();                                /* 清屏 + 视口复位 + 整屏重绘 */
    if (g_hook_resize) g_hook_resize(w, h);      /* 通知桌面引擎跟随新尺寸 */
    return 0;
}

/* ============================================================================
 * 显示缩放（UI Scale）—— 与 macOS"显示缩放"同一语义
 * ----------------------------------------------------------------------------
 * 分辨率(res)改的是"画面有多少像素"；缩放(zoom)改的是"一个字符占多少像素"：
 * 字符格 8x16 按 pct/100 放大（字形位图最近邻重采样）⇒ 整屏 UI 等比变大、
 * 可见行列变少。100% 与缩放前逐像素一致；250% 时字符格 20x40。
 * 档位表放内核（单一真值源），用户态 `zoom` 命令按序号取，不另存一份。
 * ==========================================================================*/
static const int g_fb_zoom_table[] = { 100, 125, 150, 175, 200, 225, 250 };
#define FB_ZOOM_COUNT ((int)(sizeof(g_fb_zoom_table) / sizeof(g_fb_zoom_table[0])))

/* 布局度量：用户态外壳(顶栏/边框/滚动条/光标)按此对齐像素 */
struct fbcon_metrics {
    int cell_w, cell_h;      /* 字符格宽/高(px) */
    int edge_x, edge_y;      /* 外框格宽/格高 */
    int text_pad_x;          /* 正文左内边距 */
    int top_bar_h;           /* 顶栏高 */
    int top_pad;             /* 顶栏与正文间隙 */
    int margin_y;            /* 正文上边界 */
};

/* 缩放档位总数（供用户态渲染清单） */
int fbcon_zoom_count(void) { return FB_ZOOM_COUNT; }

/* 按序号取缩放档位（序号从 1 起）。成功返回 1；越界返回 0。 */
int fbcon_zoom_get(int index, int *pct)
{
    if (index < 1 || index > FB_ZOOM_COUNT) return 0;
    if (pct) *pct = g_fb_zoom_table[index - 1];
    return 1;
}

/* 当前缩放百分比 */
int fbcon_get_zoom(int *pct)
{
    if (pct) *pct = g_zoom_pct;
    return g_zoom_pct;
}

/* 当前字符格尺寸(px) */
int fbcon_get_cell_size(int *w, int *h)
{
    if (w) *w = g_cell_w;
    if (h) *h = g_cell_h;
    return 0;
}

/* 取全部布局度量（用户态外壳像素对齐的唯一依据） */
void fbcon_get_metrics(struct fbcon_metrics *m)
{
    if (!m) return;
    m->cell_w     = g_cell_w;
    m->cell_h     = g_cell_h;
    m->edge_x     = g_edge_x;
    m->edge_y     = g_edge_y;
    m->text_pad_x = g_text_pad_x;
    m->top_bar_h  = g_top_bar_h;
    m->top_pad    = g_top_pad;
    m->margin_y   = g_edge_y + g_top_bar_h + g_top_pad;
}

/* 由缩放百分比重算全部几何量（100% 时与历史常量完全一致） */
static void fbcon_update_metrics(void)
{
    g_cell_w = 8  * g_zoom_pct / 100; if (g_cell_w < 1) g_cell_w = 1;
    g_cell_h = 16 * g_zoom_pct / 100; if (g_cell_h < 1) g_cell_h = 1;
    g_edge_x     = g_cell_w;
    g_edge_y     = g_cell_h;
    g_text_pad_x = g_cell_w;
    g_top_bar_h  = 22 * g_zoom_pct / 100; if (g_top_bar_h < 8) g_top_bar_h = 8;
    g_top_pad    = 6  * g_zoom_pct / 100; if (g_top_pad   < 2) g_top_pad   = 2;
}

/* 设置显示缩放；返回 0=成功；-1=帧缓冲未就绪；-2=参数越界(允许 50..400) */
int fbcon_set_zoom(int pct)
{
    if (!fb_info.initialized) return -1;
    if (pct < 50 || pct > 400) return -2;

    g_zoom_pct = pct;
    fbcon_update_metrics();                        /* 字符格与边框/顶栏几何 */
    fbcon_setup_grid(fb_info.width, fb_info.height);/* 行列数按新格宽重算 */
    fbcon_clear();                                 /* 清屏 + 视口复位 + 整屏重绘 */
    if (g_hook_resize) g_hook_resize(fb_info.width, fb_info.height);
    return 0;
}

/* 清屏 */
void fbcon_clear(void)
{
    uint32_t *pixel;
    int y, x;
    
    if (!fb_info.initialized)
        return;

    g_bold = 0;                 /* 清屏后不继承上一屏的粗体状态 */
    
    for (y = 0; y < (int)fb_info.height; y++) {
        pixel = (uint32_t *)((uint8_t *)fb_info.virt_addr + y * fb_info.pitch);
        /* 有背景图时清屏也要铺背景, 否则 clear 之后整屏纯黑, 背景"消失" */
        for (x = 0; x < (int)fb_info.width; x++) {
            pixel[x] = fb_bg_argb(x, y);
        }
    }
    
    con.x = 0;
    con.y = 0;
    g_total_rows = 0;
    g_view_top   = 0;
    g_sb_len[0]  = 0;
    if (g_sb_cols) g_sb_cols[0] = 0;
    g_sb_fg[0]   = con.fg_color;   /* : 清屏后首行用当前色 */

    /* 清屏后整屏重绘（含白框/顶栏/滚动条/历史） */
    fb_redraw_all();
}

/* 设置前景色（同时更新"主题底色"：ANSI SGR 0/39 复位时回到这里） */
void fbcon_set_fg(int color_idx)
{
    if (color_idx >= 0 && color_idx < 16) {
        con.fg_color = color_palette[color_idx];
        g_base_fg = con.fg_color;
    }
}

/* 设置背景色 */
void fbcon_set_bg(int color_idx)
{
    if (color_idx >= 0 && color_idx < 16)
        con.bg_color = color_palette[color_idx];
}

/* 设置光标位置 */
void fbcon_set_cursor(int x, int y)
{
    if (x >= 0 && x < (int)con.cols)
        con.x = x;
    if (y >= 0 && y < (int)con.rows)
        con.y = y;
}

/* 获取光标X位置 */
int fbcon_get_cursor_x(void)
{
    return con.x;
}

/* 获取光标Y位置（返回输入屏幕行） */
int fbcon_get_cursor_y(void)
{
    return (int)(g_total_rows - g_view_top);
}

/* ============================================================================
 * 输入行折行重排（用户态 shell 专用）
 * ----------------------------------------------------------------------------
 * 终端输入行超过一屏宽时要折行显示，而内核的 '\b' 是"退格+擦除"，且不能在
 * 行间回退 —— 光靠用户态无法把整块输入重画一次。故提供两个最小原语：
 *   fbcon_cursor_col()   : 行内只移动光标(不擦字符/不动 scrollback)
 *   fbcon_input_reflow() : 收回最后 n 行(输入块)，光标回块首，局部重绘
 * 调用者收回后重打提示符+整行内容，内核按 con.cols 自动折行。
 * ==========================================================================*/

/* 把光标移到当前行内第 col 列（不擦字符、不改 scrollback）。返回实际列。 */
int fbcon_cursor_col(int col)
{
    uint64_t flags;
    if (!fb_info.initialized || g_fbcon_suspended) return -1;
    fb_lock_irqsave(&flags);
    if (col < 0) col = 0;
    if (col >= (int)con.cols) col = (int)con.cols - 1;
    con.x = col;
    fbcon_force_cursor_show_unlocked();   /* 内部会先擦旧光标再画新光标 */
    fb_unlock_irqrestore(flags);
    return (int)con.x;
}

/* 收回最后 n_rows 行(输入块)：清掉这些行的 scrollback 内容，光标回到块首
   行首，并只重绘块首及以下的行(不动外框/顶栏，避免每次按键整屏重画)。
   返回块首逻辑行号；帧缓冲未就绪返回 -1。 */
int fbcon_input_reflow(int n_rows)
{
    uint64_t flags;
    long start;
    int top, ch, x0, x1, s;

    if (!fb_info.initialized || g_fbcon_suspended) return -1;
    if (n_rows < 1) n_rows = 1;
    if (n_rows > SB_MAX) n_rows = SB_MAX;   /* 超出的行会撞进环形缓冲的旧行(M8) */

    fb_lock_irqsave(&flags);

    start = g_total_rows - (long)n_rows + 1;
    if (start < 0) start = 0;
    if (start > g_total_rows) start = g_total_rows;

    for (long L = start; L <= g_total_rows; L++) {
        int r = (int)(L % SB_MAX);
        g_sb_len[r] = 0;
        if (g_sb_cols) g_sb_cols[r] = 0;
        g_sb_fg[r] = con.fg_color;
    }

    g_total_rows = start;
    con.x = 0;

    /* 视口保持原位(输入块仍是屏幕原处的那几行), 只有块首被顶到视口上方时
       才把视口下移 —— 这种情况罕见, 走一次整屏重绘。 */
    {
        long old_vt = g_view_top;
        long s0 = start - g_view_top;
        if (s0 < 0 || s0 > (long)con.rows - 1) {
            g_view_top = start - (long)con.rows + 1;
            if (g_view_top < 0) g_view_top = 0;
        }
        if (g_view_top != old_vt) {
            fb_redraw_all();
        } else {
            /* 只清/重绘块首及以下的行(块首以上保持原样) */
            top = FB_TEXT_TOP;
            ch  = g_cell_h;
            x0  = FB_EDGE_X + FB_TEXT_PAD_X;
            x1  = x0 + (int)con.cols * g_cell_w;
            if (x1 > (int)fb_info.width) x1 = (int)fb_info.width;
            for (s = (int)s0; s < (int)con.rows; s++) {
                long L = g_view_top + s;
                uint8_t *dst = (uint8_t *)fb_info.virt_addr
                             + (uint64_t)(top + s * ch) * fb_info.pitch;
                for (int i = 0; i < ch; i++) {
                    uint32_t *px = (uint32_t *)(dst + (uint64_t)i * fb_info.pitch);
                    for (int x = x0; x < x1; x++) px[x] = fb_bg_argb(x, top + s * ch + i);
                }
                if (L <= g_total_rows)
                    fb_render_line(g_sb[L % SB_MAX], g_sb_len[L % SB_MAX], s,
                                   g_sb_fg[L % SB_MAX],
                                   g_sb_color ? (g_sb_color + (L % SB_MAX) * SB_COLS) : NULL,
                                   g_sb_cols ? g_sb_cols[L % SB_MAX] : 0);
            }
        }
    }

    fbcon_force_cursor_show_unlocked();
    fb_unlock_irqrestore(flags);
    return (int)start;
}

/* 提交当前逻辑行结束（换行）——维护 g_total_rows / 视口跟随 */
static int fb_commit_newline(int *pdy)
{
    int at_bottom = (g_total_rows - g_view_top) >= (long)con.rows - 1;
    g_total_rows++;
    g_sb_len[g_total_rows % SB_MAX] = 0;
    if (g_sb_cols) g_sb_cols[g_total_rows % SB_MAX] = 0;   /* 列颜色从头记录 */
    g_sb_fg[g_total_rows % SB_MAX] = con.fg_color;   /* 新行默认色(首字符写入时会再锁存) */
    con.x = 0;
    if (at_bottom) {
        g_view_top++;                 /* 跟随底部 */
        *pdy = (int)(g_total_rows - g_view_top);
        /* M1 快速路径: 像素整体上移一行 + 清底行, 取代整屏重绘
           (1024×768 整屏重绘 = ~50 万次 putpixel; fb_scroll = 42 行 memcpy)。
           先擦掉光标像素, 否则闪烁块会随文本一起被搬走留残影。 */
        if ((int)con.rows >= 2) {
            if (g_cursor_drawn && g_cursor_show && g_hook_shell_clear_cur)
                g_hook_shell_clear_cur(PX_G(g_cursor_last_x), PY_G(g_cursor_last_y));
            g_cursor_drawn = 0;
            fb_scroll();
            g_paint_epoch++;          /* 用户态自愈轮询依赖(整屏重绘路径也会加) */
        } else {
            fb_redraw_all();          /* 退化路径: 单行屏/搬运失败 */
        }
    } else {
        *pdy = (int)(g_total_rows - g_view_top);   /* 看历史时不刷新屏(新行在视口外) */
    }
    return 0;
}

/* 输出一个字符（+ 支持 UTF-8 中文；改为写 scrollback 缓冲 +
   局部绘制，换行时整屏重绘并跟随视口，以支持键盘上下滚动回溯） */
void fbcon_putchar(char c)
{
    int pixel_x, pixel_y, dy;
    uint64_t flags;
    uint8_t cc = (uint8_t)c;

    if (!fb_info.initialized || g_fbcon_suspended)
        return;
    
    fb_lock_irqsave(&flags);
    
    /* ANSI 转义序列：CSI 参数照收, 最终字节 'm' 时应用颜色, 其余序列仍只跳过 */
    if (g_utf8_remain == 0 && cc < 0x80) {
        if (g_ansi_skip == 1) {
            if (cc == '[') {
                g_ansi_skip = 2;
                g_ansi_nparam = 0;
                g_ansi_cur = 0;
                g_ansi_cur_valid = 0;
            } else {
                g_ansi_skip = 0;                 /* ESC 后不是 CSI：丢弃 */
            }
            fb_unlock_irqrestore(flags);
            return;
        }
        if (g_ansi_skip == 2) {
            if (cc >= '0' && cc <= '9') {
                if (g_ansi_cur < 10000) g_ansi_cur = g_ansi_cur * 10 + (cc - '0');
                g_ansi_cur_valid = 1;
            } else if (cc == ';') {
                if (g_ansi_nparam < 8)
                    g_ansi_params[g_ansi_nparam++] = g_ansi_cur_valid ? g_ansi_cur : 0;
                g_ansi_cur = 0;
                g_ansi_cur_valid = 0;
            } else if (cc >= 0x20 && cc <= 0x3F) {
                /* 私有参数前缀('?' '>' '=')等中间字节：继续等到最终字节，
                   不能当成非法字符丢弃 —— 否则 ESC[?25h 的 "25h" 会漏成正文。 */
            } else if (cc >= 0x40 && cc <= 0x7E) {
                if (g_ansi_cur_valid && g_ansi_nparam < 8)
                    g_ansi_params[g_ansi_nparam++] = g_ansi_cur;
                if (cc == 'm') fbcon_sgr_apply();   /* SGR：改前景色 */
                g_ansi_skip = 0;
            } else {
                g_ansi_skip = 0;                 /* 控制字符：放弃整条序列 */
            }
            fb_unlock_irqrestore(flags);
            return;
        }
        if (cc == 0x1B) {
            g_ansi_skip = 1;
            fb_unlock_irqrestore(flags);
            return;
        }
    }
    
    /* UTF-8 状态机空闲时，ASCII 控制/可打印字符直接处理 */
    if (g_utf8_remain == 0 && cc < 0x80) {
        switch (cc) {
        case '\n':  /* 换行 */
            fb_commit_newline(&dy);
            fbcon_force_cursor_show_unlocked();
            fb_unlock_irqrestore(flags);
            return;
        case '\r':  /* 回车 */
            con.x = 0;
            fbcon_force_cursor_show_unlocked();
            fb_unlock_irqrestore(flags);
            return;
        case '\t':  /* 制表符 */
            {
                int nx = (con.x + 8) & ~7;
                dy = (int)(g_total_rows - g_view_top);
                if (nx >= (int)con.cols) { fb_commit_newline(&dy); }
                else {
                    /* 用空格填充到制表位 */
                    int s;
                    fb_sb_note_color();
                    for (s = con.x; s < nx && s < (int)con.cols; s++) {
                        if (fb_dy_in_view(dy)) {                  /* 视口外不画 */
                            int xl = PX_G(s), yl = PY_G(dy);
                            fbcon_draw_char(xl, yl, ' ', con.fg_color, con.bg_color);
                        }
                        if (g_sb_len[g_total_rows % SB_MAX] < SB_COLS * 4 - 1)
                            g_sb[g_total_rows % SB_MAX][g_sb_len[g_total_rows % SB_MAX]++] = ' ';
                        fb_sb_note_cell(con.fg_color);
                    }
                    con.x = nx;
                }
            }
            fbcon_force_cursor_show_unlocked();
            fb_unlock_irqrestore(flags);
            return;
        case '\b':  /* 退格 */
            if (con.x > 0) {
                con.x--;
                dy = (int)(g_total_rows - g_view_top);
                if (fb_dy_in_view(dy)) {                      /* 视口外不画 */
                    pixel_x = PX_G(con.x);
                    pixel_y = PY_G(dy);
                    fbcon_draw_char(pixel_x, pixel_y, ' ', con.fg_color, con.bg_color);
                }
                if (g_sb_len[g_total_rows % SB_MAX] > 0)
                    g_sb_len[g_total_rows % SB_MAX]--;
                if (g_sb_cols && g_sb_cols[g_total_rows % SB_MAX] > 0)
                    g_sb_cols[g_total_rows % SB_MAX]--;    /* 颜色列同步回退 */
            }
            fbcon_force_cursor_show_unlocked();
            fb_unlock_irqrestore(flags);
            return;
        default:
            /* 普通可打印字符 */
            if (cc >= 32) {
                dy = (int)(g_total_rows - g_view_top);
                if (con.x >= con.cols) { fb_commit_newline(&dy); }
                if (fb_dy_in_view(dy)) {                      /* 视口外不画 */
                    pixel_x = PX_G(con.x);
                    pixel_y = PY_G(dy);
                    fbcon_draw_char(pixel_x, pixel_y, (char)cc, con.fg_color, con.bg_color);
                }

                fb_sb_note_color();
                fb_sb_note_cell(con.fg_color);
                if (g_sb_len[g_total_rows % SB_MAX] < SB_COLS * 4 - 1)
                    g_sb[g_total_rows % SB_MAX][g_sb_len[g_total_rows % SB_MAX]++] = (char)cc;
                con.x++;
            }
            break;
        }
        
        /* 行尾换行（ASCII 行满） */
        if (con.x >= con.cols) {
            fb_commit_newline(&dy);
        }
        
        /* 输出任何可见字符后，光标立即跟随到当前位置并可见。
           【批量输出】批量期间不逐字符重绘, 由 fbcon_puts 结束时统一画一次。 */
        if (!g_fb_batch_depth)
            fbcon_force_cursor_show_unlocked();
        fb_unlock_irqrestore(flags);
        return;
    }
    
    /* ---- UTF-8 多字节序列（中文等） ---- */
    uint32_t cp = utf8_feed(cc);
    if (cp == 0) {                 /* 序列未完整，等待续字节（已写入缓冲由逐字节分支处理） */
        fb_unlock_irqrestore(flags);
        return;
    }
    if (cp < 0x80) {               /* 理论不可达（上面已处理 ASCII），防御 */
        fb_unlock_irqrestore(flags);
        return;
    }
    
    dy = (int)(g_total_rows - g_view_top);
    if (cp == 0xFFFD) {            /* 非法序列 → '?' */
        if (con.x + 1 > con.cols) { fb_commit_newline(&dy); }
        if (fb_dy_in_view(dy))                                 /* 视口外不画 */
            fbcon_draw_char(PX_G(con.x), PY_G(dy), '?', con.fg_color, con.bg_color);
        fb_sb_note_color();
        fb_sb_note_cell(con.fg_color);
        if (g_sb_len[g_total_rows % SB_MAX] < SB_COLS * 4 - 1)
            g_sb[g_total_rows % SB_MAX][g_sb_len[g_total_rows % SB_MAX]++] = '?';
        con.x++;
    } else {
        int w = 2;
        /* 彩色字库(emoji)优先：彩色位图占 2 列，直接贴到单元格内 */
        int iscolor = (fbcon_color_lookup(cp, NULL, NULL) != NULL);
        const uint8_t *g = iscolor ? NULL : fbcon_resolve_glyph_ex(cp, &w);
        if (iscolor || g) { /* 命中字库 → 按列宽渲染(1=8px 单列 / 2=16px 双列) */
            if (con.x + w > con.cols) { fb_commit_newline(&dy); }
            if (fb_dy_in_view(dy)) {                           /* 视口外不画 */
                if (!g)
                    fbcon_draw_color_glyph(cp, PX_G(con.x), PY_G(dy),
                                           con.bg_color, 2);
                else if (w == 1)
                    fbcon_draw_half(PX_G(con.x), PY_G(dy), g,
                                con.fg_color, con.bg_color);
                else
                    fbcon_draw_cjk(PX_G(con.x), PY_G(dy), g,
                                con.fg_color, con.bg_color);
            }
            fb_sb_note_color();
            for (int t = 0; t < w; t++) fb_sb_note_cell(con.fg_color);   /* 宽字符占 w 列 */
            fb_sb_append_cp(cp);
            con.x += w;
        } else {                   /* 未收录汉字 → '?' */
            if (con.x + 1 > con.cols) { fb_commit_newline(&dy); }
            if (fb_dy_in_view(dy))                             /* 视口外不画 */
                fbcon_draw_char(PX_G(con.x), PY_G(dy), '?', con.fg_color, con.bg_color);
            fb_sb_note_color();
            fb_sb_note_cell(con.fg_color);
            if (g_sb_len[g_total_rows % SB_MAX] < SB_COLS * 4 - 1)
                g_sb[g_total_rows % SB_MAX][g_sb_len[g_total_rows % SB_MAX]++] = '?';
            con.x++;
        }
    }
    
    /* 行尾换行（CJK/非法 行满） */
    if (con.x >= con.cols) {
        fb_commit_newline(&dy);
    }
    
    /* 输出中文后光标立即跟随并可见（批量期间跳过, 见 g_fb_batch_depth）。 */
    if (!g_fb_batch_depth)
        fbcon_force_cursor_show_unlocked();
    fb_unlock_irqrestore(flags);
}

/* 输出字符串
   【启动提速】批量输出: 整串期间抑制逐字符光标重绘, 结束时统一
   画一次。原来 fbcon_puts 只是 for 循环逐字符 fbcon_putchar, 而 putchar 每个
   可见字符都要"擦旧光标 + 画新光标"(约 256 次像素写) —— 启动日志几千字符就
   是几十万次像素写, 且在多核下与光标 tick 抢 fb 锁, 命中锁超时还要空转。
   现在一条日志(一次 printk)只重绘一次光标, 与 Linux 的 console 批量刷新同量级。 */
void fbcon_puts(const char *s)
{
    if (!s || !*s)
        return;
    g_fb_batch_depth++;
    while (*s)
        fbcon_putchar(*s++);
    g_fb_batch_depth--;
    if (g_fb_batch_depth == 0) {
        uint64_t flags;
        fb_lock_irqsave(&flags);
        if (!g_fbcon_suspended)
            fbcon_force_cursor_show_unlocked();
        fb_unlock_irqrestore(flags);
    }
}

/* 格式化输出 */
void fbcon_printf(const char *fmt, ...)
{
    /* 真格式化: 经内核 vsnprintf(运行库桩.c) 再输出, 不再原样打印格式串(S3) */
    char buf[512];
    va_list ap;
    extern int vsnprintf(char *buf, size_t size, const char *fmt, va_list ap);
    va_start(ap, fmt);
    vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    fbcon_puts(buf);
}

/* 检查帧缓冲是否已初始化 */
int fbcon_is_initialized(void)
{
    return fb_info.initialized;
}

/* 获取列数 */
int fbcon_get_cols(void)
{
    return con.cols;
}

/* 获取行数 */
int fbcon_get_rows(void)
{
    return con.rows;
}

/* 获取屏幕帧缓冲信息（供桌面渲染用） */
int fbcon_get_fb_info(uint32_t *width, uint32_t *height, uint32_t *pitch, uint32_t **virt) {
    if (!fb_info.initialized) return -1;
    if (width)  *width  = fb_info.width;
    if (height) *height = fb_info.height;
    if (pitch)  *pitch  = fb_info.pitch;
    if (virt)   *virt   = (uint32_t *)fb_info.virt_addr;
    return 0;
}

// ============================================================================
// 三、绘制原语（gpu_* 兼容层，导出给用户态 .hdun）
// ----------------------------------------------------------------------------
// 与 fbcon_putpixel 共用同一份 fb_info（virt_addr/pitch/width/height/bpp）。
// 原 gpu.c 自带一份 static fb_info：fbcon 就绪后 gpu_init 直接返回，那份
// fb_info.enabled 仍是 false，用户态调 gpu_fill_rect 实际什么都没画。
// 合并后只有一份帧缓冲状态，绘制直接落到 fbcon 已映射的 virt_addr。
// fbcon 按 32bpp 渲染，故 bpp != 32 时如实返回 false。
// ============================================================================
bool gpu_set_pixel(uint32_t x, uint32_t y, uint32_t color) {
    if (!fb_info.initialized || !fb_info.pitch || fb_info.bpp != 32) return false;
    if (x >= fb_info.width || y >= fb_info.height) return false;
    uint32_t *line = (uint32_t *)((uint8_t *)fb_info.virt_addr + (uint64_t)y * fb_info.pitch);
    line[x] = color;
    return true;
}

bool gpu_fill_rect(uint32_t x, uint32_t y, uint32_t w, uint32_t h, uint32_t color) {
    if (!fb_info.initialized || fb_info.bpp != 32) return false;
    if (w == 0 || h == 0) return true;
    /* 64 位算末端，避免 x+w / y+h 在 uint32 上回绕成 0 导致"整段不画" */
    uint64_t xe = (uint64_t)x + w;
    uint64_t ye = (uint64_t)y + h;
    if (xe > fb_info.width)  xe = fb_info.width;
    if (ye > fb_info.height) ye = fb_info.height;
    for (uint32_t py = y; py < (uint32_t)ye; py++)
        for (uint32_t px = x; px < (uint32_t)xe; px++)
            (void)gpu_set_pixel(px, py, color);
    return true;
}

void gpu_clear(uint32_t color) {
    (void)gpu_fill_rect(0, 0, fb_info.width, fb_info.height, color);
}

bool gpu_is_initialized(void) {
    return fbcon_is_initialized();
}

/* 显卡驱动入口（驱动接口与管理 驱动注册表调用）：显示已由 fbcon 统一管理时不碰模式，
   未就绪时也绝不另起一套初始化 —— 两套模式设置会互相覆盖，正是原来的坑。 */
int gpu_init(void) {
    if (fbcon_is_initialized()) return 0;
    printk_impl("[显示] fbcon 未就绪，显卡驱动不接管显示（避免与显示引擎抢模式）\n");
    return -1;
}

/* 运行期改分辨率统一走 fbcon_set_resolution：它会重算字符网格、清屏、
   通知桌面引擎跟随新尺寸。原 gpu_set_mode 只改自己的 fb_info，显示引擎
   完全不知道，导致几何漂移。 */
bool gpu_set_mode(uint32_t width, uint32_t height, uint32_t bpp) {
    if (bpp != 32) return false;
    return fbcon_set_resolution((int)width, (int)height) == 0;
}

/* ==================== 驱动自注册 ====================
   不再由驱动管理器内置表点名；由本文件自己把初始化函数登记进运行时表。
   类别 6、优先级 40、延迟探测 0。 */
int 显示模块_模块注册总线(void)
{
    extern int 驱动_自注册(const char *, int (*)(void), uint32_t, uint32_t, int);
    return 驱动_自注册("显卡驱动", gpu_init, 6u, 40u, 0);
}

