/* ============================================================================
 * Aura内核接口.h — 用户态 <-> 内核的【唯一接口契约】
 * ============================================================================
 *
 * 【为什么有这个文件】
 *   清理装载探针时删掉了导出符号 g_aura_verbose，而已编译好的
 *   cm/Aura终端tty.aua 在链接期引用该符号，于是启动即失败：
 *       [ELF] 未解析符号: g_aura_verbose (类型 1) @1e005ac
 *       [ELF] 重定位不完整 -> 拒绝加载
 *       [应用层] 终端模块异常(码 -1), 已重载 70 次, 继续尝试...
 *   编译期零提示，只有运行时才炸。根因是接口定义【散在 6 个头文件里】：
 *       用户态源码/libc/ulib.h            65 个导出符号的声明
 *       内核源码/Aura内核唯一总契约头.h           54 个
 *       用户态源码/app_framework.h         27 个
 *       用户态源码/uextra.h                18 个
 *       内核源码/驱动文件/fbcon.h          15 个
 *       内核源码/驱动文件/time_rt.h         3 个
 *   每一处都是手工维护的副本，没有任何机制保证它们一致。
 *
 * 【本文件的作用】
 *   把"内核给用户态的接口"收成一处，按类型分区。内核与用户态都只认这份，
 *   用户态源码/ 下的副本由 scripts/sync_uapi.py 生成并带指纹校验。
 *
 * 【与 AuraABI.h 的分工】
 *   AuraABI.h      系统调用号(0x5000 起的 AURA_SYS_*)。走 syscall 指令。
 *   Aura内核接口.h  导出函数与数据符号的原型。走链接期重定位后直接 call。
 *   两者是【并行的两套通道】，当前项目绝大部分走后者。
 *
 * 【维护规则】
 *   1. 任何新增导出符号，必须先在这里加原型，再去 内核导出符号.c 登记。
 *   2. 禁止在其它头文件里手写导出接口的原型（会被 scripts/check_abi_sign.py
 *      报为"声明位置分散"）。
 *   3. 改签名必须同时改 .aua 的重编，否则已编译的包会静默错位调用。
 *
 * 【当前状态：238/238 全部有声明，零缺失】
 *   此前 56 个导出符号处于"有地址无契约"状态。核查发现其中 55 个的原型
 *   其实就写在 内核导出符号.c 里（162 个 extern 声明，与导出表同处一文件，
 *   属于隐藏的真值源），只是没进任何头文件；真正从未声明的只有
 *   dns_query_sync 一个，已按其薄壳强转签名补齐：
 *       int (*h)(const char *, uint32_t *) =
 *           (int (*)(const char *, uint32_t *))svc_lookup("dns_query_sync");
 *
 *   scripts/check_abi_sign.py 会持续守这条线（声明级 + 重名登记），
 *   scripts/check_aura_syms.py 守名字级（.aua 引用 ⊆ 导出表）。
 *   scripts/gen_uapi.py 可从现有 .h/.c 重新生成本文件的声明块。
 * ==========================================================================*/
#ifndef AURA_UAPI_H
#define AURA_UAPI_H

#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>

/* ---------------------------------------------------------------------------
 * 契约所需的类型
 * ---------------------------------------------------------------------------
 * 这些类型原先分散在 用户态源码/app_framework.h（Rect、GraphicsContext）与
 * 内核源码/Aura内核唯一总契约头.h（Window、WindowFlags、disk_enum_cb_t）。既然本文件
 * 要成为"用户态与内核的唯一契约"，类型定义也必须收在这里 —— 否则任何一方
 * 单独 include 本文件都会撞上 unknown type name。
 *
 * 不重复定义：若归属头文件也 typedef 了同名类型，两边都会是重复定义。已核对：
 *   Rect            仅 Aura内核接口.h:24 定义（匿名结构体 typedef）
 *   Window          仅 Aura内核唯一总契约头.h:438 与 Aura内核接口.h:37 各声明一次，
 *                   两者一致（typedef struct Window Window），重复 typedef 合法
 *   WindowFlags     仅 Aura内核唯一总契约头.h:421 定义 = uint32_t
 *   disk_enum_cb_t  仅 Aura内核唯一总契约头.h:327 定义，签名如下（已按真实签名对齐，
 *                   早期版本误写成 (int index, void *arg) 导致 conflicting types）
 * ------------------------------------------------------------------------- */
typedef struct { int32_t x, y, width, height; } Rect;
typedef uint32_t Color;
typedef struct Window Window;
typedef uint32_t WindowFlags;
/* ---------------------------------------------------------------------------
 * 与内核头文件的类型去重
 * ---------------------------------------------------------------------------
 * 下面这几个类型【内核 Aura内核唯一总契约头.h 已经定义】（gfp_t / 任务快照 /
 * 调度结果）。契约头也要有它们，否则用户态单独 include 契约头时找不到类型。
 * 但内核侧两个头文件会同时被 include（内核导出符号.c 就是），重复 typedef
 * 与重复 enum 枚举项都是编译错误。
 *
 * 解决办法：用内核头的 include guard 判定 —— 内核已定义过的，契约头跳过；
 * 用户态（不包含内核头）由契约头定义。这是 C 里处理"可选依赖"的常规做法。
 * ------------------------------------------------------------------------- */
#ifndef _AURA_KERNEL_H
typedef uint64_t gfp_t;           /* 分配标志。权威源 Aura内核唯一总契约头.h:245 是 uint64_t,
                                     原 用户态源码/libc/ulib.h 写的是 int —— 又一处漂移,
                                     契约头以内核为准。 */
#define GFP_KERNEL 0

/* 位图。像素为 0xAARRGGBB，每行 pitch 字节。
   来自 app_framework.h，与窗口管理模块的 Bitmap 布局一致。 */
typedef struct Bitmap {
    uint32_t width;
    uint32_t height;
    int32_t  pitch;
    uint8_t  bpp;
    uint32_t *data;
} Bitmap;

/* 任务枚举信息(任务管理器)。跨边界结构体，布局必须两侧一致。
   来自 用户态源码/uextra.h，但【以内核为准】—— 见下方字段说明。 */
typedef struct {
    uint32_t tid;
    int      state;       /* TASK_* 状态值 */
    int      pri;         /* 静态优先级 */
    int      dyn_pri;     /* 动态优先级 */
    uint32_t running_on;  /* 运行所在 CPU(0xFFFFFFFF=未运行) */
    uint32_t home_cpu;    /* 哈希表所在 CPU */
    uint8_t  policy;      /* FAIR/SOFT/HARD */
    uint64_t cpu_time;    /* 累计运行 tick 数 */
    uint32_t cpu_affinity;
    char     name[24];
    int      kind;        /* 0=系统 1=后台 2=应用 */
    /* 【修正第三处漂移】以下 3 个字段内核有(Aura内核唯一总契约头.h:187-189,
        新增的调度统计), 用户态 uextra.h 原先漏掉。内核按大结构体写、
       用户态按小结构体读 ⇒ 从 name[24] 之后偏移全部错位。现与内核对齐。 */
    uint64_t run_delay_us;   /* 入队 -> 被选运行的累计延迟(us) */
    uint32_t preempt_cnt;    /* 被抢占次数 */
    uint64_t wait_us;        /* 阻塞等待累计(us) */
} 任务快照;
#endif /* _AURA_KERNEL_H */

/* 磁盘枚举回调。** 参数 5 曾是漂移点**：
     内核 Aura内核唯一总契约头.h:327 写 bool is_system，
     用户态 Aura内核接口.h:57 写 int  is_system，
   两者在 x86-64 SysV 下传参寄存器相同(都走整数寄存器)，实际不崩，但类型
   不一致即 UB(回调指针类型不匹配)。现统一为 bool，与内核一致。 */
typedef void (*disk_enum_cb_t)(const char *name, const char *label,
                               uint64_t total_size, uint64_t free_size,
                               bool is_system, void *arg);

/* 套接字地址结构。来自 用户态源码/uextra.h，浏览器/播放器/DNS 客户端使用。 */
struct in_addr { uint32_t s_addr; };
struct sockaddr { uint16_t sa_family; char sa_data[14]; };
struct __attribute__((packed)) sockaddr_in {
    uint16_t      sin_family;
    uint16_t      sin_port;
    struct in_addr sin_addr;
    char          sin_zero[8];
};

struct GraphicsContext;          /* 不透明句柄 */
typedef struct GraphicsContext GraphicsContext;   /* 原型用的是无 struct 的名字 */
struct fbcon_canvas_info;

/* 窗口枚举回调。权威源 Aura内核唯一总契约头.h:465-467（内核 include 本头时跳过）。 */
#ifndef _AURA_KERNEL_H
typedef void (*wm_win_enum_cb_t)(const char *title, int x, int y, int w, int h,
                                  uint8_t state, uint32_t flags, bool visible,
                                  bool is_active, void *win, void *arg);
#endif

/* ssize_t / off_t：用户态 freestanding 没有 <sys/types.h>。
   内核侧用内核自己的定义（内核 include 本头时跳过）。 */
#ifndef _AURA_KERNEL_H
typedef long          ssize_t;
typedef long          off_t;
#endif

/* ---------------------------------------------------------------------------
 * 常量
 * ------------------------------------------------------------------------- */
/* 启动信息。** 跨边界结构体，布局必须与内核逐字段一致 **。
   权威源: 内核入口.c:315-345 的 KernelBootInfo。
   【修正第五处漂移】内核入口.c:348 定义的是
       volatile KernelBootInfo g_boot_info = {0};
   而 内核导出符号.c:533 写的是 extern volatile char g_boot_info;  <- 错。
   契约头此前照抄了那行错的(char), 于是"设置"应用(它自定义了同字段的
   StBootInfo)编译时报 conflicting types。
   注意: 用户态那份曾叫 StBootInfo、字段少得多, 两侧命名不同但【必须字段 一致】——设置应用读的是内核写的数据。

   本定义【不加 _AURA_KERNEL_H guard】, 因为它是【数据】而非仅类型:
   内核入口.c 要用它定义全局变量, 内核导出符号.c 要用它 extern 该变量,
   而 内核入口.c 并不 include Aura内核唯一总契约头.h。加了 guard 会出现
   "内核侧看不到该类型"。 */
typedef struct {
    uint64_t total_memory;
    uint64_t available_memory;

    char     cpu_vendor[16];
    char     cpu_brand[64];
    uint32_t cpu_family;
    uint32_t cpu_model;
    uint32_t cpu_stepping;
    uint32_t cpu_cores;

    bool     has_framebuffer;
    uint32_t fb_width;
    uint32_t fb_height;
    uint32_t fb_bpp;
    uint64_t fb_phys_addr;

    uint64_t boot_time_us;

    bool     graphical_mode;
} KernelBootInfo;
/* 注意: g_boot_info 本身【不】在这里 extern 声明。
   它是内核的全局变量, 定义在 内核入口.c:348。若契约头再 extern 一次,
   内核侧(include Aura内核唯一总契约头.h 后 guard 跳过本段)会因缺声明而在
   内核导出符号.c:823 报 undeclared; 用户态则需要自己 extern。
   两侧的可见性由各自的定义/声明负责, 契约头只保证【类型】一致。 */

/* 窗口标志位。数值必须与内核 Aura内核唯一总契约头.h 的 CLOSE=(1<<5) 等一致 ——
   跨边界传的是位掩码，值不一致就是行为错乱。原定义在
   用户态源码/app_framework.h:82-94，收口时遗漏(文件管理器.c:345-347
   编译报错才暴露)。 */
#ifndef WINDOW_FLAG_TITLEBAR
#define WINDOW_FLAG_NONE      0
#define WINDOW_FLAG_TITLEBAR  0x0001
#define WINDOW_FLAG_BORDER    0x0002
#define WINDOW_FLAG_RESIZE    0x0004   /* 内核 RESIZE=(1<<2)=4 */
#define WINDOW_FLAG_MINIMIZE  0x0008
#define WINDOW_FLAG_MAXIMIZE  0x0010
#define WINDOW_FLAG_CLOSE     0x0020   /* 内核 CLOSE=(1<<5)=32 */
#define WINDOW_FLAG_DRAG      0x0040   /* 内核 DRAG=(1<<6)=64 */
#define WINDOW_FLAG_NOFOCUS   0x0080
#endif

/* 窗口事件类型(与窗口管理模块 EventType 枚举一致)。来自 用户态源码/app_framework.h。 */
#define EV_NONE                 0
#define EV_MOUSE_MOVE           1
#define EV_MOUSE_DOWN           2
#define EV_MOUSE_UP             3
#define EV_MOUSE_CLICK          4
#define EV_MOUSE_DOUBLE_CLICK   5
#define EV_MOUSE_WHEEL          6
#define EV_MOUSE_ENTER          7
#define EV_MOUSE_LEAVE          8
#define EV_KEY_DOWN             9
#define EV_KEY_UP               10
#define EV_KEY_CHAR             11
#define EV_WINDOW_CREATE        12
#define EV_WINDOW_DESTROY       13
#define EV_WINDOW_MOVE          14
#define EV_WINDOW_RESIZE        15
#define EV_WINDOW_FOCUS         16
#define EV_WINDOW_BLUR          17
#define EV_WINDOW_MINIMIZE      18
#define EV_WINDOW_MAXIMIZE      19
#define EV_WINDOW_RESTORE       20

/* 文件操作标志(与 Aura内核唯一总契约头.h 一致)。来自 用户态源码/uextra.h。 */
#ifndef O_RDONLY
#define O_RDONLY  00000000
#define O_WRONLY  00000001
#define O_RDWR    00000002
#define O_CREAT   00000100
#define O_TRUNC   00001000
#define O_APPEND  00002000
#endif

/* 套接字常量。来自 用户态源码/uextra.h。 */
#define AF_INET      2
#define SOCK_STREAM  1
#define SOCK_DGRAM   2

/* 内核兼容常量(终端模块源码需要)。来自 libc/ulib.h。
   契约头已定义时以契约头为准（内核 TU 两者都包含，重定义会产生告警）。 */
#ifndef PAGE_SIZE
#define PAGE_SIZE   4096
#endif
#ifndef KERN_INFO
#define KERN_INFO   ""
#endif
/* 调度返回码。权威源 Aura内核唯一总契约头.h:123-130 是 enum，用户态 libc/ulib.h
   原先写的是 typedef int —— 契约头以内核为准(enum 的底层类型是 int,
   跨边界传参与比较都兼容, 但类型名重定义会编译失败)。 */
#ifndef _AURA_KERNEL_H
typedef enum {
    调度成功 = 0,
    调度错_无内存    = -1,
    调度错_参数  = -2,
    调度错_未找到 = -3,
    调度错_已存在    = -4,
    调度错_准入    = -5   /* 硬实时准入拒绝(单核利用率超限) */
} 调度结果;
#endif /* _AURA_KERNEL_H */
/* ================= 内存 ================= */
extern void * kmalloc(size_t size, gfp_t flags);
extern void kfree(void *addr);
extern int snprintf(char *buf, size_t size, const char *fmt, ...);

/* ================= 帧缓冲与显示 (fbcon) ================= */
extern void fbcon_clear(void);
extern void fbcon_set_fg(int color_idx);
extern void fbcon_resume(void);
extern int fbcon_is_initialized(void);
extern void fbcon_putpixel(int x, int y, uint32_t color);
extern void fbcon_fill_rect(int x, int y, int w, int h, uint32_t color);
extern void fbcon_draw_char(int x, int y, char c, uint32_t fg, uint32_t bg);
extern void fbcon_draw_cjk(int x, int y, const uint8_t *glyph, uint32_t fg, uint32_t bg);
extern void fbcon_draw_glyph(uint32_t cp, int x, int y, uint32_t fg, uint32_t bg);
/* 彩色字库(emoji, HDFC1)：与单色点阵并存，按码点直接绘制彩色字形 */
extern uint32_t fbcon_color_font_count(void);
extern const uint8_t *fbcon_color_lookup(uint32_t cp, int *w, int *h);
extern void fbcon_draw_color_scaled(const uint8_t *argb, int sw, int sh,
                                    int x, int y, int dw, int dh);
extern int  fbcon_draw_color_glyph(uint32_t cp, int x, int y, uint32_t bg, int cols);
extern void fbcon_canvas_get(struct fbcon_canvas_info *out);
extern void fbcon_text_get(uint32_t *rows, uint32_t *fg, uint32_t *bg);
extern int fbcon_get_cols(void);
extern int fbcon_get_rows(void);
extern void fbcon_view_get(long *view_top, long *total_rows);
extern void fbcon_view_scroll(int delta);
extern void fbcon_register_shell_hooks(void (*draw_decor)(void),
                                      void (*refresh_status)(void),
                                      void (*draw_cursor)(int, int, uint32_t),
                                      void (*clear_cursor)(int, int),
                                      const char *(*topbar_hit)(void),
                                      void (*topbar_exec)(const char *));
extern void fbcon_suspend(void);
extern int fbcon_get_fb_info(uint32_t *w, uint32_t *h, uint32_t *p, uint32_t **v);
/* 运行期改显示分辨率（Bochs VBE DISPI）。
   返回 0=成功；-1=帧缓冲未就绪；-2=参数越界；
        -3=无 DISPI；-4=显存不足；-5=硬件拒绝该模式。 */
extern int  fbcon_set_resolution(int w, int h);
/* 分辨率变更回调（桌面引擎注册后按新尺寸重建窗口几何/强制重绘） */
extern void fbcon_register_resize_hook(void (*fn)(int w, int h));
/* 可选分辨率档位表（内核单一真值源）：序号从 1 起，已按宽度升序排好 */
extern int  fbcon_res_count(void);
extern int  fbcon_res_get(int index, int *w, int *h);
/* 显示缩放(macOS 语义)：字符格按 pct/100 放大，UI 变大、视野变小。
   档位表在内核：fbcon_zoom_count()/fbcon_zoom_get(i,&pct)（序号从 1 起）。
   布局度量 struct fbcon_metrics 的完整定义在 驱动文件(x86-64)/fbcon.h，
   此处只前置声明（与 fbcon_canvas_info 同策略，避免重复定义）。 */
struct fbcon_metrics;
extern int  fbcon_zoom_count(void);
extern int  fbcon_zoom_get(int index, int *pct);
extern int  fbcon_get_zoom(int *pct);
extern int  fbcon_get_cell_size(int *w, int *h);
extern void fbcon_get_metrics(struct fbcon_metrics *m);
extern int  fbcon_set_zoom(int pct);
extern uint32_t g_fb_width;
extern uint32_t g_fb_height;
extern uint32_t g_fb_pitch;
extern uint64_t g_fb_virt_addr;

/* ================= 磁盘与文件系统 ================= */
extern void disk_enum(disk_enum_cb_t cb, void *arg);
extern int fd_enum(int index, char *path_out, int path_cap,
                        unsigned long *pos_out, int *flags_out);
extern int disk_get_count(void);
extern int disk_is_mounted(void);
extern int disk_read_file(const char *path, void *buf, uint32_t max, uint32_t *out_size);
extern int disk_mkdir(const char *path);
extern int disk_write_file(const char *path, const void *data, uint32_t size);
extern int disk_init(void);
extern int disk_listdir(const char *path,
                        void (*cb)(const char *name, bool is_dir, uint32_t size, void *arg),
                        void *arg);
extern int disk_remove(const char *path);

/* ================= 桌面 GUI ================= */
extern void gc_set_pixel(void *gc, int x, int y, uint32_t color);
extern void gc_draw_line(void *gc, int x1, int y1, int x2, int y2, uint32_t color);
extern void gc_draw_rect(void *gc, const Rect *r, uint32_t color);
extern void gc_fill_rect(void *gc, const Rect *r, uint32_t color);
extern void gc_draw_round_rect(void *gc, const Rect *r, int radius, uint32_t color);
extern void gc_fill_round_rect(void *gc, const Rect *r, int radius, uint32_t color);
extern void gc_draw_circle(void *gc, int cx, int cy, int radius, uint32_t color);
extern void gc_fill_circle(void *gc, int cx, int cy, int radius, uint32_t color);
extern void gc_draw_string(void *gc, int x, int y, const char *str, uint32_t color);
extern void gc_draw_hline(void *gc, int x1, int x2, int y, uint32_t color);
extern void gc_draw_vline(void *gc, int x, int y1, int y2, uint32_t color);
extern void gc_draw_arc(void *gc, int cx, int cy, int r, int start_deg, int end_deg, uint32_t color);
extern int gc_text_width(void *gc, const char *str);
extern int gc_text_height(void *gc, const char *str);
/* 文本字号(px): 点阵字库只有一档, 小于该档时由绘制端按比例缩放。
   px=0 恢复字库原始尺寸。调用方(paint)在每行文本前设置, 宽度测量与绘制都跟随它。 */
extern void gc_set_font_px(void *gc, int px);
extern void gc_blit_argb(void *gc, const uint32_t *argb, int w, int h, int dx, int dy);
extern void gc_blit_rgb_scaled(void *gc, const uint8_t *rgb, int w, int h, int scale);
extern void gc_draw_bitmap(void *gc, int x, int y, void *bmp, uint32_t color);
extern void gc_draw_bitmap_scaled(void *gc, const Rect *dest, void *bmp);
extern void gc_draw_ellipse(void *gc, int cx, int cy, int rx, int ry, uint32_t color);
extern int desktop_start(void);
extern void desktop_set_theme(int theme);
extern int desktop_get_theme(void);
/* 重新加载 dt/Aura桌面/Aura桌面.html —— 与桌面上按 F5 同一个动作。
   桌面不在场时是空操作(不报错)：命令行/终端随时可敲。 */
extern void desktop_reload(void);
extern bool desktop_reload_present(void);

/* ================= 窗口管理 (window_/wm_) ================= */
/* 补: 以下 6 条曾只存在于 用户态源码/Aura内核接口.h, 契约头未收录
   (由 scripts/cmp_hdr.py 差集查出)。签名逐字照抄自 Aura内核接口.h:105-127。 */
extern void window_set_title(Window *win, const char *title);
extern void window_set_rect(Window *win, int x, int y, int w, int h);
extern void window_get_rect(Window *win, int *x, int *y, int *w, int *h);
extern void window_request_repaint(Window *win);
extern int  wm_get_focused_window_index(void);
extern void *window_get_userdata(Window *w);
extern Window* window_create(const char *title, int x, int y, int w, int h, WindowFlags flags);
extern void window_destroy(Window *win);
extern void window_set_paint(Window *win, void (*paint)(Window *w, void *gc));
extern void window_set_event(Window *win, bool (*ev)(Window *w, void *e));
extern void window_set_userdata(Window *win, void *ud);
extern void window_set_close(Window *win, void (*close_cb)(Window *w));
extern void window_set_focus(Window *win);
extern void window_show(Window *win);
extern void window_hide(Window *win);
extern void window_minimize(Window *win);
extern void window_maximize(Window *win);
extern void window_close(Window *win);
extern void window_repaint(Window *win);
extern int wm_get_window_size(Window *win, int *w, int *h);
extern int wm_get_screen_size(int *w, int *h);
extern int wm_event_type(const void *e);
extern void wm_event_mouse_xy(const void *e, int *x, int *y);
extern int wm_event_wheel_delta(const void *e);
extern uint32_t wm_event_key_unicode(const void *e);
extern int wm_snap_windows(void *buf, int cap);
extern void wm_toggle_visible_window(int index);
extern const char * wm_get_version(void);
extern int wm_get_window_count(void);
extern int wm_get_display_size(int *w, int *h);
extern void wm_framebuffer_stats(uint32_t *nz, uint32_t *total);
extern void wm_render_frame(void);
extern void wm_render_to_screen(void);
extern void wm_register_desktop_hooks(void (*handle_global_key)(char),
                                      void (*handle_mouse_click)(int, int, int, int),
                                      int  (*ctxmenu_is_open)(void),
                                      void (*ctxmenu_handle_click)(int, int, int, int),
                                      void (*ctxmenu_handle_move)(int, int),
                                      int  (*start_menu_open)(void),
                                      void (*taskbar_handle_mouse_move)(int, int, int, int),
                                      void (*taskbar_handle_wheel)(int, int, int, int, int),
                                      void (*set_theme)(int));
extern void wm_poll_input(void);
extern int wm_render_cursor_only(void);
extern int wm_render_region(int x, int y, int w, int h,
                                    void (*draw)(GraphicsContext *, int, int, int, int));
extern bool wm_any_window_dirty(void);
extern void wm_minimize_all(void);
extern void wm_set_desktop_draw(void (*cb)(GraphicsContext *gc));
extern void wm_set_wallpaper_dirty_cb(void (*cb)(void));
extern void window_restore(Window *win);
extern void wm_enum_windows(wm_win_enum_cb_t cb, void *arg);
extern void wm_register_desktop_refresh(void (*fn)(void));
extern void wm_notify_apps_changed(void);

/* ================= 网络与DNS ================= */
extern int net_status_query(char *out, int cap);
extern int net_ping_start(const char *);
extern int net_ping_result(int *);
extern int net_connect_state(int fd);
extern int net_socket_state(int fd);
extern int sys_socket(int domain, int type, int protocol);
extern int sys_bind(int fd, const struct sockaddr *addr, int addrlen);
extern int sys_connect(int fd, const struct sockaddr *addr, int addrlen);
extern int sys_send(int fd, const void *buf, int len, int flags);
extern int sys_recv(int fd, void *buf, int len, int flags);
extern int sys_close_socket(int fd);
extern int dns_query_sync(const char *host, uint32_t *ip_out);
extern void e1000e_poll(void);
extern int e1000e_diag(char *out, int cap);
extern int e1000e_tx_selftest(char *out, int cap);
extern int sys_mkdir(const char *path);
extern int sys_listdir(const char *path, void (*cb)(const char *name, bool is_dir, void *arg), void *arg);
extern int sys_rmdir(const char *path);
extern int sys_unlink(const char *path);
extern int sys_chmod(const char *path, unsigned int mode);
extern int sys_symlink(const char *target, const char *linkpath);
extern int sys_readlink(const char *path, char *buf, int cap);
extern int sys_chdir(const char *path);
extern int sys_getcwd(char *buf, int size);
extern int sys_set_user(const char *name);
extern int sys_get_user(char *buf, int cap);
extern int sys_mount_fat(const char *dpath, const char *vpath);
extern int sys_umount_fat(const char *vpath);
extern int sys_mount_enum(int index, char *vpath_out, int vcap,
                            char *dpath_out, int dcap);
extern int sys_set_user_io(const char *in_path, const char *out_path, int out_append);
extern int sys_pipe_ctl(int mode);
extern long sys_pipe_captured(void);
extern int sys_pipe_take(char *buf, int cap);
extern int sys_pipe_state(void);
extern const char * sys_get_home_dir(void);
extern const char * sys_get_path_dir(int which);
/* : 内核不读 /etc —— 账户与标准路径由用户态解析 rootfs 后写入 */
extern int sys_set_home_dir(const char * path);
extern int sys_set_path_dir(int which, const char * path);
extern int sys_susp_request_clear(void);
extern uint64_t sys_uptime_ms(void);
extern int sys_destroy_window(uint32_t window_id);
extern int sys_trace_ctl(int mode);
extern long sys_getrandom(void *buf, unsigned long len, unsigned int flags);
extern int sys_open(const char *path, int flags, int mode);
extern int sys_close(int fd);
extern ssize_t sys_write(int fd, const void *buf, size_t count);
extern int sys_create_file(const char *path);
extern ssize_t sys_read(int fd, void *buf, size_t count);
extern off_t sys_lseek(int fd, off_t offset, int whence);

/* ================= 软件包管理 ================= */
extern int pkg_list_installed(void);
extern int pkg_install(const char *name);
extern int pkg_install_aura(const char *src_path);
extern int pkg_remove(const char *name, bool purge);
extern int pkg_show(const char *name);
extern int pkg_source_list(void);
extern int pkg_search(const char *keyword);
extern int deb_install_embedded(bool force);
extern int deb_install_from_mem(const unsigned char *deb, unsigned long size, bool force);

/* ================= 应用与任务 ================= */
extern int app_enum(int index, char *name, int cap, int *depth);
extern unsigned int app_uptime(int index);
extern int aura_read_meta(const char *path, char *out_display, int *out_icon, uint32_t *out_color);
extern int elf_run_file(const char *path);
/* 补: scripts/audit_uapi.py 契约面 3 查出的真实漏收。两者都在内核
   导出表里(g 用户态 ulib.h 引用它们), 但契约头未收录 —— 用户态只能靠
   ulib.h 里手写的 extern 声明, 那正是要消除的漂移。
   签名已与内核实现逐字核对:
     aura加载器.c:3727  int run_aura_app(const char *path, int argc, char **argv)
     aura加载器.c:1096  int sys_set_user_io2(const char*, const char*, int,
                                            const char*, int, int) */
extern int run_aura_app(const char *path, int argc, char **argv);
extern int sys_set_user_io2(const char *in_path, const char *out_path,
                            int out_append, const char *err_path,
                            int err_append, int err_to_out);
extern int app_task_alive(uint32_t tid);
extern int app_task_result(uint32_t tid);

/* ================= 系统与电源 ================= */
extern void mouse_get_position(int16_t *x, int16_t *y);
extern int kbd_read_char(void);
extern uint32_t get_irq_count(unsigned int irq);
extern void halt(void);
extern void mouse_set_callback(void (*callback)(int16_t dx, int16_t dy, uint8_t buttons));
extern void mouse_set_wheel_callback(void (*callback)(int8_t dz));

/* ================= 其它 ================= */
/* 网络驱动原语。补: 此前 e1000e.c 有实现但无任何头文件声明,
   而 aura加载器.c 需要它们来兑现 AuraABI.h 的 AURA_SYS_NET_XMIT /
   AURA_SYS_NET_RXDEQ 两个契约号(那两个号被 _Static_assert 钉死不可改动)。
   签名与 AuraABI.h 里号注释约定的参数一一对应:
       NET_XMIT  (a0=buf a1=len)         -> e1000e_tx_packet(buf, len)
       NET_RXDEQ (a0=buf a1=cap -> a2=len) -> e1000e_rx_poll(buf, cap) 返回长度 */
extern int e1000e_tx_packet(const void *buf, uint16_t len);
extern int e1000e_rx_poll(void *data, int maxlen);
extern void term_set_output_hook(void (*cb)(const char *s, int len));
extern int terminal_execute_cmd(const char *line);
extern int term_is_headless(void);
extern int time_get_now(int *ph, int *pm, int *ps);
extern int time_get_date(int *py, int *pm, int *pd);
extern void time_format_hms(char *buf, int h, int m, int s);
extern uint32_t sched_cpu_count(void);
extern int g_printk_silent;
extern int g_aura_verbose;
extern bool boot_cmdline_has(const char *opt);
extern int sched_enum_tasks(任务快照 *info, int max);
extern uint32_t sched_ready_count(void);
extern 调度结果 sched_del_task(uint32_t tid);
extern uint32_t sched_task_count(void);
extern int sched_task_suspend(void);
extern int sched_task_resume(uint32_t tid);
extern int sched_task_can_suspend(void);
extern uint32_t sched_susp_tid(void);
extern int sched_task_is_suspended(uint32_t tid);
extern uint32_t sched_current_tid(void);
extern uint64_t sched_ctx_switches(void);
extern uint64_t mem_get_total_bytes(void);
extern uint64_t mem_get_free_bytes(void);
extern unsigned long nr_total_pages(void);
extern unsigned long nr_free_pages(void);
extern int klog_read(char *out, int cap, int offset);
extern int sched_set_priority(uint32_t tid, int pri);
extern int iostat_enum(int index, uint32_t *tid_out,
                            unsigned long long *rd_out, unsigned long long *wr_out);
extern uint64_t 平台_取微秒(void);
extern void kapi_puts(const char *s);
extern void kapi_putn(const char *s, long len);   /* 按长度输出(二进制安全) */
extern void kapi_eputs(const char *s);
extern void kapi_msleep(uint32_t ms);
extern uint64_t kapi_gettime_ms(void);
extern void kapi_exit(int code);
extern int kapi_svc_register(const char *name, void *fn);
extern int kapi_svc_unregister(const char *name);
extern int kapi_svc_ready(const char *name);
extern void kapi_gui_keep_services(int on);
extern uint32_t kapi_mutex_create(void);
extern int kapi_mutex_destroy(uint32_t h);
extern int kapi_mutex_lock(uint32_t h);
extern int kapi_mutex_unlock(uint32_t h);
extern uint32_t kapi_cond_create(void);
extern int kapi_cond_destroy(uint32_t h);
extern int kapi_cond_wait(uint32_t cond_h, uint32_t mutex_h);
extern int kapi_cond_signal(uint32_t cond_h);
extern int kapi_cond_broadcast(uint32_t cond_h);
extern void ps2_input_poll(void);
extern int ps2_input_poll_ex(void);
extern void usb_xhci_poll(void);
extern bool gpu_fill_rect(uint32_t x, uint32_t y, uint32_t w, uint32_t h, uint32_t color);
extern int wall_boot(void);
extern void sched_yield(void);
extern int player_open_url(const char *src);
extern int run_user_app(const char *path, int argc, char **argv);
extern void 平台_自旋等(uint32_t us);
extern int wall_apply_path(const char *path);
extern int wall_import_file(const char *src_path);
extern void wall_reset(void);
extern int wall_is_active(void);
extern const char * wall_current_label(void);
extern int wall_decode_bmp(const uint8_t *data, uint32_t size,
                                   uint32_t **out, int *out_w, int *out_h);
extern void wall_scale_nearest(const uint32_t *src, int sw, int sh,
                                      uint32_t *dst, int dw, int dh);
extern int wall_paint(void *gc, int sw, int sh);
extern void wall_preview_thumb(uint32_t *dst, int dw, int dh);
extern int printk_impl(const char *fmt, ...);
extern void sched_task_yield(void);
extern uint32_t run_app_as_task(const char *path, int argc, const char **argv, int pri);
extern void keyboard_set_callback(void (*callback)(uint8_t scancode, char ascii, bool pressed));
extern void acpi_poweroff(void);
extern void acpi_reboot(void);

#endif /* AURA_UAPI_H */
