/*
 * 帧缓冲控制台头文件
 */

#ifndef FBCON_H
#define FBCON_H

#include <stdint.h>

/* 初始化帧缓冲控制台 */
int fbcon_init(uint64_t fb_phys, uint32_t width, uint32_t height, uint32_t pitch, uint32_t bpp);

/* 清屏 */
void fbcon_clear(void);

/* 设置前景色 (0-15) */
void fbcon_set_fg(int color_idx);

/* 设置背景色 (0-15) */
void fbcon_set_bg(int color_idx);

/* 设置光标位置 */
void fbcon_set_cursor(int x, int y);

/* 获取光标位置 */
int fbcon_get_cursor_x(void);
int fbcon_get_cursor_y(void);

/* 输出字符/字符串 */
void fbcon_putchar(char c);
void fbcon_puts(const char *s);
void fbcon_printf(const char *fmt, ...);

/* 光标闪烁 tick（时钟中断调用，仅 BSP 核） */
void fbcon_cursor_tick(void);

/* 强制在当前光标位置显示光标并重置闪烁相位（按键回显后调用，
   让输入末尾光标始终可见且闪烁节奏从按键重新开始）。 */
void fbcon_force_cursor_show(void);

/* 若光标不在行首，输出回车换行——用于命令提示符前确保新行开始，
   避免命令输出末尾缺少换行时提示符粘附在前一行。 */
void fbcon_newline_if_needed(void);

/* 检查是否已初始化 */
int fbcon_is_initialized(void);

/* 获取屏幕尺寸 */
int fbcon_get_cols(void);
int fbcon_get_rows(void);

/* 获取屏幕帧缓冲信息（桌面渲染用） */
int fbcon_get_fb_info(uint32_t *width, uint32_t *height, uint32_t *pitch, uint32_t **virt);

/* 运行期调整显示分辨率（Bochs VBE DISPI 通道）。
   返回 0 = 成功；-1 = 帧缓冲未就绪；-2 = 参数越界；
        -3 = 无 DISPI；-4 = 显存不足；-5 = 硬件拒绝该模式。
   注：切模式后 LFB 基址应保持不变；若目标硬件真的换了基址，画面会错位，
       再敲一次 `res` 切回原分辨率即可恢复。 */
int  fbcon_set_resolution(int w, int h);

/* 注册分辨率变更回调（桌面引擎注册后按新尺寸重建窗口几何/强制重绘） */
void fbcon_register_resize_hook(void (*fn)(int w, int h));

/* 可选分辨率档位表（内核是单一真值源，用户态按序号取）。
   序号从 1 起，已按宽度升序（同宽按高度升序）排好，即"从低到高"。
   fbcon_res_count() 取总数；fbcon_res_get(i,&w,&h) 取第 i 档（越界返回 0）。 */
int  fbcon_res_count(void);
int  fbcon_res_get(int index, int *w, int *h);

/* ============================================================================
 * 显示缩放（UI Scale）—— 与 macOS"显示缩放"同一语义
 * ----------------------------------------------------------------------------
 * 分辨率(res)改"画面有多少像素"；缩放(zoom)改"一个字符占多少像素"：
 * 字符格 8x16 按 pct/100 放大（字形最近邻重采样），UI 等比变大、可见行列变少。
 * 档位表放内核（单一真值源）：fbcon_zoom_count() 取总数，
 * fbcon_zoom_get(i,&pct) 取第 i 档（序号从 1 起，越界返回 0）。
 * 100% 与未缩放时逐像素一致（零回归）。
 * ==========================================================================*/

/* 布局度量：用户态外壳(顶栏/边框/滚动条/光标)按此对齐像素，
   避免外壳与内核各存一份 8/16 硬编码而漂移。 */
struct fbcon_metrics {
    int cell_w, cell_h;      /* 字符格宽/高(px) */
    int edge_x, edge_y;      /* 外框格宽/格高 */
    int text_pad_x;          /* 正文左内边距 */
    int top_bar_h;           /* 顶栏高 */
    int top_pad;             /* 顶栏与正文间隙 */
    int margin_y;            /* 正文上边界 */
};

/* 缩放档位总数 / 按序号取档位 */
int  fbcon_zoom_count(void);
int  fbcon_zoom_get(int index, int *pct);
/* 当前缩放百分比 / 当前字符格尺寸 */
int  fbcon_get_zoom(int *pct);
int  fbcon_get_cell_size(int *w, int *h);
/* 取全部布局度量 */
void fbcon_get_metrics(struct fbcon_metrics *m);
/* 设置缩放：0=成功；-1=帧缓冲未就绪；-2=参数越界(允许 50..400) */
int  fbcon_set_zoom(int pct);

/* 桌面模式下挂起 fbcon（避免 cursor tick 覆盖桌面像素） */
void fbcon_suspend(void);
void fbcon_resume(void);

/* 局部刷新顶栏右栏状态(时间/CPU/内存)：仅重绘变化段，不整栏重绘。
   供时钟中断与 shell 空闲等待键盘时(自旋轮询)调用。 */
void fbcon_refresh_status(void);

/* ============================================================================
 * 绘制原语与画布访问 API（Aura终端tty外壳 .aua / 终端模块/Aura终端tty外壳.c 自绘顶栏/
 * 边框/滚动条/光标/状态栏 所用；同时登记进内核导出符号表供用户态链接）。
 * ==========================================================================*/

/* 画布信息: Aura终端tty外壳自绘前从 fbcon 取 framebuffer 基址/宽高/pitch(与 fbcon.c 内部定义一致) */
struct fbcon_canvas_info {
    uint64_t phys_addr;             /* framebuffer 物理基址 */
    const volatile uint8_t *virt_addr; /* framebuffer 虚拟基址(像素) */
    uint32_t width;                 /* 像素宽 */
    uint32_t height;                /* 像素高 */
    uint32_t pitch;                 /* 每行字节数 */
    uint32_t bpp;                   /* 每像素位数 */
    uint32_t initialized;           /* 是否已初始化 */
};

/* 像素绘制(坐标像素) */
void fbcon_putpixel(int x, int y, uint32_t color);

/* 单字符绘制(ASCII 0x20-0x7E) */
void fbcon_draw_char(int x, int y, char c, uint32_t fg, uint32_t bg);

/* ============================================================================
 * 终端背景图 (AUBG1: 5字节魔数 + u32 宽 + u32 高 + RGB565 数据, 小端)
 * ----------------------------------------------------------------------------
 * 装载后所有"文字底色/清屏/滚动重绘"都改为按当前帧缓冲几何【最近邻采样】背景图,
 * 因此分辨率与缩放变化自动适配; 数据必须常驻(内核只保存指针, 不拷贝)。
 * ==========================================================================*/
int  fbcon_set_background(const void *data, uint32_t len);  /* 0=成功, <0=格式错 */
void fbcon_fill_bg_rect(int x, int y, int w, int h);        /* 铺背景(无背景=纯底色) */
void fbcon_fill_bg_dim_rect(int x, int y, int w, int h, uint32_t 千分比); /* 压暗铺底(0=原样,1000=黑) */
void fbcon_set_bg_dim(uint32_t 千分比);                                   /* 设置文字区压暗量 */
uint32_t fbcon_get_bg_dim(void);
int  fbcon_wallpaper_set(int 开);      /* 壁纸开关: 1=开 0=关, 返回切换后状态 */
int  fbcon_wallpaper_state(void);      /* 当前是否启用壁纸 */
int  fbcon_wallpaper_register(const void *data, uint32_t len);  /* 登记一张壁纸, 返回槽号 */
int  fbcon_wallpaper_select(int 槽);    /* 0=关, 1..N=选槽 */
int  fbcon_wallpaper_count(void);       /* 已登记张数 */
int  fbcon_wallpaper_current(void);     /* 当前槽(0=关) */
void fbcon_background_redraw(void);                         /* 全屏重铺(切换分辨率后调) */
int  fbcon_background_active(void);                         /* 1=已挂背景图 */

/* 中文 16x16 点阵绘制(glyph 指向 32 字节点阵) */
void fbcon_draw_cjk(int x, int y, const uint8_t *glyph, uint32_t fg, uint32_t bg);

/* 按 Unicode 码点自动选 ASCII/中文(ugh 中文取 GB2312 一级字模)；
   码点在彩色字库里时优先绘制彩色字形(emoji)。 */
void fbcon_draw_glyph(uint32_t cp, int x, int y, uint32_t fg, uint32_t bg);

/* ============================================================================
 * 彩色字库 (HDFC1, scripts/make_emoji_font.py 生成) —— emoji/彩色图标
 * 与单色点阵字库并存：单色库负责文字，彩色库只覆盖其中列出的码点。
 * ==========================================================================*/

/* 装载彩色字库；成功返回字形数，失败返回负值(-1..-7)，不影响单色字库。 */
int fbcon_load_color_font(const uint8_t *buf, uint32_t size);

/* 已装载的彩色字形数量(0 = 未装载) */
uint32_t fbcon_color_font_count(void);

/* 查彩色字形：w/h 输出原始像素尺寸，返回 ARGB8888 位图(未命中 NULL) */
const uint8_t *fbcon_color_lookup(uint32_t cp, int *w, int *h);

/* 把 ARGB 位图缩放到 dw*dh 并 alpha 混合到帧缓冲 (x,y) */
void fbcon_draw_color_scaled(const uint8_t *argb, int sw, int sh,
                             int x, int y, int dw, int dh);

/* 在字符单元格内绘制彩色字形(先铺 bg 底色，等比缩放居中)；
   命中并绘制返回 1，码点不在彩色库返回 0。cols = 占用的字符列数(通常 2)。 */
int fbcon_draw_color_glyph(uint32_t cp, int x, int y, uint32_t bg, int cols);

/* 画布信息(基址/宽高/pitch/字符尺寸) */
void fbcon_canvas_get(struct fbcon_canvas_info *out);

/* 文本区信息: 当前行数、前景/背景色索引 */
void fbcon_text_get(uint32_t *rows, uint32_t *fg, uint32_t *bg);

/* 视图滚动状态: 当前顶行行号、文本总行数(供滚动条计算) */
void fbcon_view_get(long *view_top, long *total_rows);

#endif /* FBCON_H */
