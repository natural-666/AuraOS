/* ============================================================================
 * 注释规则：二字词语，四字成语，五字短语，极简明了，只述所为，不作解释。
 * 内核导出符号.c — 用户态应用(独立 ELF) 内核符号导出表
 * ----------------------------------------------------------------------------
 * 方案 B(用户态应用) 的运行时桥梁: as/ 应用独立编译(不链内核 .o), 但运行时
 * 仍以 ring0 恒等映射执行。aura加载器 在加载时对未定义符号(对内核函数的调用)
 * 用本表解析地址——用户态源码无需逐个改造成 syscall, 直接 call 内核函数即可。
 *
 * 仅登记"应用软件实际调用"的内核接口(窗口/图形/终端/fbcon/键盘/网络轮询等)。
 * 后续迁移其它应用时, 在此表追加对应符号即可。
 * ==========================================================================*/

#include "Aura内核唯一总契约头.h"

/* 用户态服务协议（服务进程经蹦床直调） */
extern void *服务_映射(int 号);
extern int   服务_等待(int 号);
extern int   服务_回复(int 号, int 结果);
#include "驱动接口.h"
#include "Aura内核接口.h"          /* Window/gc_/wm_ 契约原型(原 Aura内核接口.h) */
#include "../驱动文件(x86-64)/fbcon.h"         /* fbcon_*（目录已改名，同步） */

/* 桌面钩子签名(wm_set_desktop_draw)所需的前向声明 */
typedef struct GraphicsContext GraphicsContext;

/* fbcon 绘制原语(Aura终端tty外壳.c 自绘顶栏/边框/滚动条/光标 经内核内链使用;
   登记进导出表供 .aua 用户态应用(如终端模块自绘外壳)链接调用) */
extern void fbcon_putpixel(int x, int y, uint32_t color);
extern void fbcon_fill_rect(int x, int y, int w, int h, uint32_t color);
extern void fbcon_draw_char(int x, int y, char c, uint32_t fg, uint32_t bg);
/* 终端背景图: 用户态外壳把自己的面板/擦除也铺成背景, 而不是纯色块 */
extern void fbcon_fill_bg_rect(int x, int y, int w, int h);
extern void fbcon_background_redraw(void);
extern int  fbcon_background_active(void);
extern void fbcon_draw_cjk(int x, int y, const uint8_t *glyph, uint32_t fg, uint32_t bg);
extern void fbcon_draw_glyph(uint32_t cp, int x, int y, uint32_t fg, uint32_t bg);
extern void fbcon_draw_glyph_scaled(uint32_t cp, int x, int y, int scale,
                                    uint32_t fg, uint32_t bg);   /* 放大绘字形(面板大图标) */
extern uint32_t fbcon_paint_epoch(void);   /* 屏幕重绘计数: 用户态据此补画面板 */
extern int  fbcon_char_width(uint32_t cp);   /* 码点显示列宽(1/2, 0=未收录) */
extern const uint8_t *fbcon_lookup_glyph(uint32_t cp, int *wide);  /* 字模指针(唯一字库) */
/* 彩色字库(emoji, HDFC1)：终端/桌面按码点直接绘制彩色字形 */
extern uint32_t fbcon_color_font_count(void);
extern const uint8_t *fbcon_color_lookup(uint32_t cp, int *w, int *h);
extern void fbcon_draw_color_scaled(const uint8_t *argb, int sw, int sh,
                                    int x, int y, int dw, int dh);
extern int  fbcon_draw_color_glyph(uint32_t cp, int x, int y, uint32_t bg, int cols);
extern void fbcon_canvas_get(struct fbcon_canvas_info *out);
extern void fbcon_text_get(uint32_t *rows, uint32_t *fg, uint32_t *bg);
extern void fbcon_view_get(long *view_top, long *total_rows);
extern void fbcon_view_scroll(int delta);   /* 终端模块 ↑/↓ 滚动视口 */
extern int  fbcon_get_cursor_x(void);       /* ring3 光标自闪: 应用取光标格坐标 */
extern int  fbcon_get_cursor_y(void);
/* 输入行折行重排(终端 shell 长命令自动换行):
   cursor_col = 行内只移动光标(不擦字符); input_reflow = 收回最后 N 行输入块。 */
extern int  fbcon_cursor_col(int col);
extern int  fbcon_input_reflow(int n_rows);
extern void fbcon_register_shell_hooks(void (*draw_decor)(void),
                                      void (*refresh_status)(void),
                                      void (*draw_cursor)(int, int, uint32_t),
                                      void (*clear_cursor)(int, int),
                                      const char *(*topbar_hit)(void),
                                      void (*topbar_exec)(const char *));
/* Aura终端tty外壳(.aua 用户态) 额外依赖的内核符号(顶栏/状态栏绘制) */
extern void mouse_get_position(int16_t *x, int16_t *y);
/* Aura图形引擎2.0(桌面): 需要按键状态做点击(IRQ12 已 mask, 只能轮询取)。 */
extern uint8_t mouse_get_buttons(void);
extern int  time_get_now(int *ph, int *pm, int *ps);
extern int  time_get_date(int *py, int *pm, int *pd);   /* : 日期并入统一时间接口 */
extern void time_format_hms(char *buf, int h, int m, int s);
extern uint32_t sched_cpu_count(void);

/* 内核侧实现的符号(本文件 extern, 链接时解析到内核 .o) */
extern void term_set_output_hook(void (*cb)(const char *s, int len));
/* [修复] GUI 终端(as/终端.aua)装载期需要 terminal_execute_cmd。
 * 内核侧实现已改为经服务注册表分派(运行库桩.c), 真实命令表由命令行核心注册。
 * 此处补登记, 使 as/终端.aua 重定位可解析 —— 原先未登记导致其被加载器拒载。 */
extern int  terminal_execute_cmd(const char *line);
extern int  term_is_headless(void);
extern int  kbd_read_char(void);
extern void e1000e_poll(void);
extern int  e1000e_diag(char *out, int cap);
extern int  e1000e_tx_selftest(char *out, int cap);
/* T1: printk 静默开关 - 终端模块运行后置 1, 让 [INFO] 前缀消失 */
extern int  g_printk_silent;
/* ABI 兼容桩: 已发布的 cm/Aura终端tty.aua 在链接期引用此符号, 删除会使其
   重定位失败而拒绝加载。探针已清理, 保留仅为维持导出表契约(只增不减)。
   详见 aura加载器.c 中 g_aura_verbose 定义处的说明。 */
extern int  g_aura_verbose;
extern const char *wm_get_version(void);
extern int  wm_get_window_count(void);
extern int  wm_get_display_size(int *w, int *h);
extern void wm_framebuffer_stats(uint32_t *nz, uint32_t *total);
extern void wm_render_frame(void);
extern void wm_render_to_screen(void);
/* 调度/文件系统(内核实现) */
extern int   sys_mkdir(const char *path);
/* 修正第四处漂移: 此处原写 int is_dir, 而真正的实现 文件系统模块.c:1177
   是 bool is_dir。契约头(Aura内核接口.h)与实现一致, 是本行写错了。
   回调函数指针类型不匹配即 UB, 编译器在两个声明同时可见时直接报错 ——
   这处漂移是被契约头接入内核侧时抓出来的。 */
extern int   sys_listdir(const char *path, void (*cb)(const char *name, bool is_dir, void *arg), void *arg);
extern int   sys_rmdir(const char *path);      /* 删目录(递归) */
extern int   sys_unlink(const char *path);     /* 删文件 */
/* 路由版 stdio —— 应用可见的 sys_read/sys_write 必须走管道/重定向路由
   (见 aura加载器.c 内 sys_read_rt 的说明), 故导出表映射到这两个包装。 */
extern long  sys_read_rt(int fd, void *buf, size_t count);
extern int   net_socket_state(int fd);          /* 套接字精确状态查询 */
extern int   net_connect_state(int fd);         /* 【修复】补回导出项 —— 定义在
   网络协议栈模块.c(编入内核), 终端模块/浏览器/播放器/tls12 都按旧名引用它;
   上次加 deb 导出时漏了这一项 ⇒ 终端模块 "未解析符号 net_connect_state" 拒绝加载。 */
extern long  sys_write_rt(int fd, const void *buf, size_t count);
extern int   sys_chmod(const char *path, unsigned int mode);   /* 改权限 */
extern int   sys_symlink(const char *target, const char *linkpath);   /* 符号链接 */
extern int   sys_readlink(const char *path, char *buf, int cap);    /* 读链接目标(不跟随) */
extern int   sys_chdir(const char *path);      /* 独立命令包 cwd */
extern int   sys_getcwd(char *buf, int size);
extern int   sys_set_user(const char *name);   /* 当前用户名(su 切换) */
extern int   sys_get_user(char *buf, int cap);
extern int   app_enum(int index, char *name, int cap, int *depth);   /* 运行应用枚举 */
extern unsigned int app_uptime(int index);   /* 本层应用运行秒数 */
extern int   sys_mount_fat(const char *dpath, const char *vpath);   /* 磁盘挂载 */
extern int   sys_umount_fat(const char *vpath);                     /* 卸载 */
extern int   sys_mount_enum(int index, char *vpath_out, int vcap,
                            char *dpath_out, int dcap);             /* 挂载表枚举 */
extern int   sys_set_user_io(const char *in_path, const char *out_path, int out_append); /* */
extern int   sys_set_user_io2(const char *in_path, const char *out_path, int out_append,
                              const char *err_path, int err_append, int err_to_out);      /* 三路 IO */
extern int   sys_pipe_ctl(int mode);           /* 命令管道 */
extern long  sys_pipe_captured(void);          /* 管道捕获总量(超限告警) */
extern int   sys_pipe_take(char *buf, int cap);/* 取走捕获内容(命令替换) */
extern int   sys_pipe_state(void);             /* 管道状态(命令替换嵌套保护) */
extern const char *sys_get_home_dir(void);
extern const char *sys_get_path_dir(int which);
/* : 内核零目录知识 —— 家目录/标准路径由用户态解析 rootfs 后写入 */
extern int   sys_set_home_dir(const char *path);
extern int   sys_set_path_dir(int which, const char *path);
/* 磁盘枚举 disk_enum / 调度统计 sched_ready_count / sched_task_count 已在 Aura内核唯一总契约头.h 声明, 此处复用 */
/* 自检与安全权限 同步原语: futex 等待者计数(诊断) —— 导出后该函数不会被 --gc-sections 回收 */
extern int      fx_waiter_count(void);
/* 自检与安全权限 内核自检/健康快照：供诊断入口随时查询锁/指针/表/能力计数 */
extern int      sec_futex_selfcheck(void);
extern void     sec_stability_report(void);
/* 调度: 任务枚举/统计(任务管理器) */
extern int      sched_enum_tasks(任务快照 *info, int max);
extern 调度结果 sched_del_task(uint32_t tid);   /* K: 与 Aura内核唯一总契约头.h 声明一致(调度结果) */
/* 任务挂起/恢复 —— Ctrl+Z 与终端 bg/fg 的调度基础 */
extern int      sched_task_suspend(void);
extern int      sched_task_resume(uint32_t tid);
extern int      sched_task_can_suspend(void);
extern uint32_t sched_susp_tid(void);
extern int      sched_task_is_suspended(uint32_t tid);
extern int      sys_susp_request_clear(void);   /* 丢弃过期挂起请求 */
extern uint64_t sys_uptime_ms(void);
extern uint64_t sys_cpu_idle_us(void);
extern uint64_t mem_get_total_bytes(void);
extern uint64_t mem_get_free_bytes(void);
extern uint64_t mem_phys_usable_bytes(void);   /* 引导器报告的全部可用物理内存 */
extern unsigned long nr_total_pages(void);
extern unsigned long nr_free_pages(void);
extern uint32_t get_irq_count(unsigned int irq);
extern uint64_t sched_ctx_switches(void);
/* 窗口: 按 id 销毁(任务管理器/设置) */
extern int   sys_destroy_window(uint32_t window_id);
/* dns_query_sync: 唯一【有地址无契约】的导出符号, 补齐。
   原型此前只存在于 svc_shell_dns_query_sync 的强转表达式里, 任何头文件都没有,
   用户态只能自行手写 extern —— 签名一旦不符即调用约定 UB 且编译期无警告。
   这里的签名与下方薄壳的强转目标严格一致:
       int (*h)(const char *, uint32_t *) = (int (*)(const char *, uint32_t *))svc_lookup(...)
   已由 scripts/check_abi_sign.py 校验(声明级) 与 scripts/check_aura_syms.py(名字级) 覆盖。 */
extern int   dns_query_sync(const char *host, uint32_t *ip_out);
/* [瘦身] 网络栈(浏览器/播放器)的 net_status_query/sys_socket/sys_bind/sys_connect/
   sys_send/sys_recv/sys_close_socket/dns_query_sync/net_connect_state/net_ping_*
   已移出内核(实现源码: 用户态源码/服务/网络协议栈模块.c + DNS客户端.c),
   相关导出符号随之移除。 */
/* [事实更正] 上一段注释与当前源码树不符: 网络协议栈模块.c 【仍在编译进内核】
 *   (Makefile 的 C_SOURCES 第 64 行), 内核入口.c 亦照常调用 net_stack_init();
 *   其 sys_socket/sys_connect/sys_send/sys_recv/sys_close_socket 由下方 svc_shell_*
 *   薄壳"先查服务、未注册则回退内建协议栈"调用。仅 sys_bind 此前【漏登记】,
 *   导致 DNS 客户端所在链接(浏览器)报未解析符号 —— 本次补上, 与同族一致。 */
extern int   sys_bind(int fd, const struct sockaddr *addr, int addrlen);
/* 网络/平台 */
extern int      klog_read(char *out, int cap, int offset);            /* 内核日志环 */
extern int      sched_set_priority(uint32_t tid, int pri);            /* 改任务优先级 */
extern int      fd_enum(int index, char *path_out, int path_cap,
                        unsigned long *pos_out, int *flags_out);      /* 打开文件枚举 */
extern int      iostat_enum(int index, uint32_t *tid_out,
                            unsigned long long *rd_out, unsigned long long *wr_out); /* */
extern int      sys_trace_ctl(int mode);       /* 跟踪开关(strace) */
extern long     sys_getrandom(void *buf, unsigned long len, unsigned int flags); /* 随机数(终端 shuf) */
extern uint64_t 平台_取微秒(void);
/* [瘦身] 软件包管理(deb_install/pkg_*)已移出内核(实现源码: 用户态源码/服务/
   软件包管理.c + 服务/deb_payload.c), 相关导出符号随之移除。 */
extern int run_aura_app(const char *path, int argc, char **argv);   /* 终端 cmd_run 直接运行 .aua */
/* 桌面主程序 */
extern int desktop_start(void);
/* ----  桌面 GUI 已迁用户态 .aua, 以下是桌面包依赖的内核接口 ---- */
extern void desktop_set_theme(int theme);
extern int desktop_get_theme(void);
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
extern int  wm_render_cursor_only(void);
extern bool wm_any_window_dirty(void);
extern void wm_minimize_all(void);
extern void wm_set_desktop_draw(void (*cb)(GraphicsContext *gc));
extern void wm_set_wallpaper_dirty_cb(void (*cb)(void));
extern void fbcon_suspend(void);
extern int  fbcon_get_fb_info(uint32_t *w, uint32_t *h, uint32_t *p, uint32_t **v);
/* 真实文本网格(列/行)。函数早已存在(Aura显示.c, 输入法.c 在用)但未登记导出,
   导致终端只能硬编码 80x24 假数据 —— 登记后终端/tput/分页器的几何读数同源。 */
extern int  fbcon_get_cols(void);
extern int  fbcon_get_rows(void);
/* 运行期改分辨率(Bochs VBE DISPI) + 分辨率变更通知钩子。
   终端命令 `res 1280 720` 经此改分辨率；桌面引擎注册钩子以跟随新尺寸。 */
extern int  fbcon_set_resolution(int w, int h);
extern void fbcon_register_resize_hook(void (*fn)(int w, int h));
extern int  fbcon_res_count(void);
extern int  fbcon_res_get(int index, int *w, int *h);
/* 显示缩放(zoom)：macOS 语义, 字符格按 pct/100 放大。
   终端命令 `zoom 150` 经此生效; 布局度量供用户态外壳对齐像素。 */
extern int  fbcon_zoom_count(void);
extern int  fbcon_zoom_get(int index, int *pct);
extern int  fbcon_get_zoom(int *pct);
extern int  fbcon_get_cell_size(int *w, int *h);
extern void fbcon_get_metrics(struct fbcon_metrics *m);
extern int  fbcon_set_zoom(int pct);
extern void ps2_input_poll(void);
extern int  ps2_input_poll_ex(void);   /* : 取字节返回 1/无数据返回 0, 供应用循环排空 8042 */
extern void usb_xhci_poll(void);
extern bool gpu_fill_rect(uint32_t x, uint32_t y, uint32_t ww, uint32_t hh, uint32_t color);
extern void halt(void);
extern int  aura_read_meta(const char *path, char *out_display, int *out_icon, uint32_t *out_color);
/* [瘦身] 壁纸引擎/壁纸素材已迁用户态(壁纸服务.aua)——wall_boot 等符号经下方
   薄壳转发口(svc_shell_wall_*)登记, 此处不再有内核 extern。 */
extern int  sys_open(const char *path, int flags, int mode);
extern int  sys_close(int fd);
extern int  sys_create_file(const char *path);
extern long sys_read(int fd, void *buf, unsigned long count);
extern void sched_yield(void);
extern int  player_open_url(const char *src);
extern int  run_user_app(const char *path, int argc, char **argv);
extern void window_restore(Window *win);
extern void wm_enum_windows(wm_win_enum_cb_t cb, void *arg);
extern void 平台_自旋等(uint32_t us);
extern void wm_register_desktop_refresh(void (*fn)(void));
extern void wm_notify_apps_changed(void);
/* 文件系统: 磁盘计数(文件管理器) */
extern int disk_get_count(void);
/* 窗口管理辅助(各应用) */
extern void window_repaint(Window *win);
extern void window_minimize(Window *win);
extern void window_maximize(Window *win);
extern void window_close(Window *win);
/* [瘦身] 壁纸引擎/壁纸素材(原 系统配置/壁纸引擎.c、壁纸素材.c)已迁用户态
   as/服务/壁纸服务.c 为常驻服务; 以下 10 个 wall_* 符号的"薄壳转发口"定义见
   svc_shell_wall_*(下方服务转发区块)。应用侧(Aura内核接口.h)仍按原签名 extern 链接。 */
/* 桌面主程序: 主题/图形辅助/磁盘文件(设置/应用通用) */
extern void     gc_blit_argb(void *gc, const uint32_t *argb, int w, int h, int dx, int dy);
extern void     desktop_set_theme(int theme);
extern int      desktop_get_theme(void);
extern int      disk_is_mounted(void);
extern int      disk_read_file(const char *path, void *buf, uint32_t max, uint32_t *out_size);
extern int      disk_mkdir(const char *path);
extern int      disk_write_file(const char *path, const void *data, uint32_t size);
/* ---- [修复] 软件包服务装载期缺失的内核原语 ----
 * 现象: as/软件包服务.aua 虽把 pkg/deb 两组 handler 注册进服务注册表, 但其 ELF
 *   未解析符号含下列 7 个内核函数 → 加载器填 0 兜底后【拒绝加载】(见 aura加载器.c
 *   的重定位检查), 于是软件包服务根本起不来, pkg 系薄壳恒返 -38, deb_payload.c
 *   内嵌的 1.1MB busybox 包成为不可达重量。
 * 归因: 这些符号并非"被移出内核"(实现一直在内核里), 只是【漏登记进导出表】——
 *   同族的 disk_read_file/disk_mkdir/disk_write_file 早已导出(L752-754), 属遗漏。
 * 故此处按真实签名补登记, 不改任何实现。 */
extern int      disk_init(void);
extern int      disk_listdir(const char *path,
                             void (*cb)(const char *name, bool is_dir, uint32_t size, void *arg),
                             void *arg);
extern int      disk_remove(const char *path);
extern int      elf_run_file(const char *path);
extern long     sys_lseek(int fd, long offset, int whence);  /* off_t = long (x86-64) */
/* 窗口机制已全部搬进 Rust（Aura渲染引擎2.0 + 运行时共享区），内核不再有窗口服务。 */
extern int      printk_impl(const char *fmt, ...);
extern void     sched_task_yield(void);
/* ---- 电源管理(终端模块 reboot/off 命令) ---- */
extern void     acpi_poweroff(void);
extern void     acpi_reboot(void);

/* ---- [2026-09 统一通信接口] 原生 libc 直调的 kapi_* 包装(aura加载器.c 定义) ----
   原生 .aua 用户→内核统一走导出表; 替代原 AURA_SYS_* syscall 号。 */
extern void     kapi_puts(const char *s);
extern void     kapi_putn(const char *s, long len);   /* 按长度输出(二进制安全) */
extern void     kapi_eputs(const char *s);     /* stderr 版输出 */
extern int      kapi_set_printk_silent(int on); /* ring3: 改 printk 前缀开关(不能直接写全局) */
extern void     kapi_msleep(uint32_t ms);
extern uint64_t kapi_gettime_ms(void);
extern void     kapi_exit(int code);
extern int      kapi_svc_register(const char *name, void *fn);
extern int      kapi_svc_unregister(const char *name);
/* 交界层严格自检 B2 抓到：debin.aua / 软件包服务.aua 的 ELF UND 里
   有 svc_lookup 与 printk，但导出表只登记了 kapi_svc_register / printk_impl，
   导致这两个应用在 elf_relocate 阶段"未解析符号 → 拒绝加载"(run_aura_app rc=-1)。
   服务注册表原生接口本身一直存在于内核，缺的只是导出契约登记。 */
extern void    *svc_lookup(const char *name);
extern int      svc_register(const char *name, void *fn, uint32_t owner_tid);
extern int      svc_unregister(const char *name, uint32_t owner_tid);
extern uint32_t kapi_mutex_create(void);
extern int      kapi_mutex_destroy(uint32_t h);
extern int      kapi_mutex_lock(uint32_t h);
extern int      kapi_mutex_unlock(uint32_t h);
extern uint32_t kapi_cond_create(void);
extern int      kapi_cond_destroy(uint32_t h);
extern int      kapi_cond_wait(uint32_t cond_h, uint32_t mutex_h);
/* [图形栈] 终端 "gui" 命令串行启动图形界面(嵌套加载, 不依赖任务调度):
   kapi_svc_ready 查询窗口管理服务的回调是否已注册;
   kapi_gui_keep_services 在服务"注册后返回"期间保留其注册(退出不清理)。 */
extern int      kapi_svc_ready(const char *name);
extern void     kapi_gui_keep_services(int on);
extern int      kapi_cond_signal(uint32_t cond_h);
extern int      kapi_cond_broadcast(uint32_t cond_h);

typedef struct { const char *name; void *addr; } ksym_t;

/* ================= [瘦身] 用户态服务转发口 (薄壳) =================
   被移出内核的模块已迁为用户态 .aua 服务(见 服务注册表.c)。这里保留同名导出
   符号作为"薄壳转发口": 查服务注册表→按原签名强转调用 handler。未注册返回
   -38(ENOSYS), 与"未解析符号"时代的软失败语义一致。每个符号必须按真实签名
   手写薄壳, 禁止通用 void(*)(void) 转发带参符号(调用约定 UB)。 */
int svc_shell_pkg_list_installed(void) {
    int (*h)(void) = (int (*)(void))svc_lookup("pkg_list_installed");
    if (!h) { printk("[SVC] 软件包服务未注册: pkg_list_installed\n"); return -38; }
    return h();
}
/* 其余 pkg 系列/deb_ 与 net 系列/sys_/dns_ 薄壳——补齐原被移出内核模块的导出,
   使终端模块等旧 ELF 加载期符号可解析(不再刷"未解析符号")。服务未注册时静默返
   -38(ENOSYS), 命令被真正调用时才会软失败。全部原型返回 int, 强转转发安全。 */
/* ---- 软件包管理 (实现: 用户态源码/服务/软件包管理.c + deb_payload.c, 经服务转发) ---- */
static int svc_shell_pkg_install(const char *name) {
    int (*h)(const char *) = (int (*)(const char *))svc_lookup("pkg_install");
    if (!h) return -38;
    return h(name);
}
static int svc_shell_pkg_install_aura(const char *src) {
    int (*h)(const char *) = (int (*)(const char *))svc_lookup("pkg_install_aura");
    if (!h) return -38;
    return h(src);
}
static int svc_shell_pkg_remove(const char *name, bool purge) {
    int (*h)(const char *, bool) = (int (*)(const char *, bool))svc_lookup("pkg_remove");
    if (!h) return -38;
    return h(name, purge);
}
static int svc_shell_pkg_show(const char *name) {
    int (*h)(const char *) = (int (*)(const char *))svc_lookup("pkg_show");
    if (!h) return -38;
    return h(name);
}
static int svc_shell_pkg_source_list(void) {
    int (*h)(void) = (int (*)(void))svc_lookup("pkg_source_list");
    if (!h) return -38;
    return h();
}
static int svc_shell_pkg_search(const char *kw) {
    int (*h)(const char *) = (int (*)(const char *))svc_lookup("pkg_search");
    if (!h) return -38;
    return h(kw);
}
static int svc_shell_deb_install_embedded(bool force) {
    int (*h)(bool) = (int (*)(bool))svc_lookup("deb_install_embedded");
    if (h) return h(force);
    (void)force;
    return -38;   /* 【回退撤出】软件包管理已按瘦身架构撤出内核, 服务未注册时软失败(ENOSYS) */
}
/* 同上, 三个 deb 入口全部改为薄壳 —— 实现归用户态软件包服务, 内核不再内置 */
static int svc_shell_deb_install_from_mem(const uint8_t *deb, size_t size, bool force) {
    int (*h)(const uint8_t *, size_t, bool) = (int (*)(const uint8_t *, size_t, bool))svc_lookup("deb_install_from_mem");
    if (h) return h(deb, size, force);
    (void)deb; (void)size; (void)force;
    return -38;
}
/* ---- 网络协议栈模块 (实现: 用户态源码/服务/网络协议栈模块.c + DNS客户端.c, 待接入服务) ---- */
static int svc_shell_net_status_query(char *out, int cap) {
    int (*h)(char *, int) = (int (*)(char *, int))svc_lookup("net_status_query");
    if (h) return h(out, cap);
    return net_status_query(out, cap);      /* 回退内建协议栈 */
}
static int svc_shell_net_ping_start(const char *ip) {
    extern int net_ping_start(const char *);
    int (*h)(const char *) = (int (*)(const char *))svc_lookup("net_ping_start");
    if (h) return h(ip);
    return net_ping_start(ip);              /* 回退内建协议栈 */
}
static int svc_shell_net_ping_result(int *rtt_us) {
    extern int net_ping_result(int *);
    int (*h)(int *) = (int (*)(int *))svc_lookup("net_ping_result");
    if (h) return h(rtt_us);
    return net_ping_result(rtt_us);         /* 回退内建协议栈 */
}
static int svc_shell_sys_socket(int dom, int type, int proto) {
    int (*h)(int, int, int) = (int (*)(int, int, int))svc_lookup("sys_socket");
    if (h) return h(dom, type, proto);
    return sys_socket(dom, type, proto);    /* 回退内建协议栈 */
}
static int svc_shell_sys_bind(int fd, const void *addr, int alen) {
    int (*h)(int, const void *, int) = (int (*)(int, const void *, int))svc_lookup("sys_bind");
    if (h) return h(fd, addr, alen);
    return sys_bind(fd, (const struct sockaddr *)addr, alen);   /* 回退内建协议栈 */
}
static int svc_shell_sys_connect(int fd, const void *addr, int alen) {
    int (*h)(int, const void *, int) = (int (*)(int, const void *, int))svc_lookup("sys_connect");
    if (h) return h(fd, addr, alen);
    return sys_connect(fd, (const struct sockaddr *)addr, alen);   /* 回退内建 */
}
static int svc_shell_sys_send(int fd, const void *buf, int len, int fl) {
    int (*h)(int, const void *, int, int) = (int (*)(int, const void *, int, int))svc_lookup("sys_send");
    if (h) return h(fd, buf, len, fl);
    return sys_send(fd, buf, len, fl);      /* 回退内建协议栈 */
}
static int svc_shell_sys_recv(int fd, void *buf, int len, int fl) {
    int (*h)(int, void *, int, int) = (int (*)(int, void *, int, int))svc_lookup("sys_recv");
    if (h) return h(fd, buf, len, fl);
    return sys_recv(fd, buf, len, fl);      /* 回退内建协议栈 */
}
static int svc_shell_sys_close_socket(int fd) {
    int (*h)(int) = (int (*)(int))svc_lookup("sys_close_socket");
    if (h) return h(fd);
    return sys_close_socket(fd);            /* 回退内建协议栈 */
}
static int svc_shell_dns_query_sync(const char *host, uint32_t *ip_out) {
    int (*h)(const char *, uint32_t *) = (int (*)(const char *, uint32_t *))svc_lookup("dns_query_sync");
    if (!h) return -38;
    return h(host, ip_out);
}

/* ---- [瘦身] 壁纸服务转发口(逻辑在 as/服务/壁纸服务.c, 本表仅薄壳) ----
   每个符号按真实签名手写薄壳: 查服务注册表→强转 handler 直接调用。
   未注册时【静默】返回(桌面绘图按帧重试, 避免刷屏)。 */
static void svc_shell_wall_boot(void) {
    void (*h)(void) = (void (*)(void))svc_lookup("wall_boot");
    if (h) h();
}
static int svc_shell_wall_paint(void *gc, int sw, int sh) {
    int (*h)(void *, int, int) = (int (*)(void *, int, int))svc_lookup("wall_paint");
    if (!h) return -38;
    return h(gc, sw, sh);
}
static int svc_shell_wall_apply_path(const char *path) {
    int (*h)(const char *) = (int (*)(const char *))svc_lookup("wall_apply_path");
    if (!h) return -38;
    return h(path);
}
static int svc_shell_wall_import_file(const char *src) {
    int (*h)(const char *) = (int (*)(const char *))svc_lookup("wall_import_file");
    if (!h) return -38;
    return h(src);
}
static void svc_shell_wall_reset(void) {
    void (*h)(void) = (void (*)(void))svc_lookup("wall_reset");
    if (h) h();
}
static int svc_shell_wall_is_active(void) {
    int (*h)(void) = (int (*)(void))svc_lookup("wall_is_active");
    if (!h) return 0;
    return h();
}
static const char *svc_shell_wall_current_label(void) {
    const char *(*h)(void) = (const char *(*)(void))svc_lookup("wall_current_label");
    if (!h) return "default";
    return h();
}
static int svc_shell_wall_decode_bmp(const uint8_t *data, uint32_t size,
                                     uint32_t **out, int *w, int *h) {
    int (*fn)(const uint8_t *, uint32_t, uint32_t **, int *, int *) =
        (int (*)(const uint8_t *, uint32_t, uint32_t **, int *, int *))svc_lookup("wall_decode_bmp");
    if (!fn) return -38;
    return fn(data, size, out, w, h);
}
static void svc_shell_wall_scale_nearest(const uint32_t *src, int sw, int sh,
                                         uint32_t *dst, int dw, int dh) {
    void (*fn)(const uint32_t *, int, int, uint32_t *, int, int) =
        (void (*)(const uint32_t *, int, int, uint32_t *, int, int))svc_lookup("wall_scale_nearest");
    if (fn) fn(src, sw, sh, dst, dw, dh);
}
static void svc_shell_wall_preview_thumb(uint32_t *dst, int dw, int dh) {
    void (*h)(uint32_t *, int, int) = (void (*)(uint32_t *, int, int))svc_lookup("wall_preview_thumb");
    if (h) h(dst, dw, dh);
}

/* ---- [瘦身] 窗口管理转发口: 逻辑(实现体)现随 as/桌面.aua 常驻 ——
   源码在 用户态源码/Aura图形渲染引擎/窗口管理模块.c, 由 Aura图形渲染引擎/服务导出.c 注册;
   本表仅薄壳, 未注册时返回 -38。 ----
   桌面/终端/设置等应用对 window_/wm_/gc_/desktop_/sys_destroy_window 的调用经
   此处转发到窗口管理服务注册的 handler。签名与 Aura内核接口.h/原窗口管理模块
   一致; 未注册时静默软失败(window_create→NULL, 查询→-38/0, const char*→"unknown"),
   不给无头调用刷屏。 */
static void *svc_h(const char *k) { return svc_lookup(k); }
/* ---- window_ ---- */
static Window *svc_shell_window_create(const char *t, int x, int y, int w, int h, unsigned fl) {
    Window *(*fn)(const char *, int, int, int, int, unsigned) = (Window *(*)(const char *, int, int, int, int, unsigned))svc_h("window_create");
    return fn ? fn(t, x, y, w, h, fl) : NULL;
}
static void svc_shell_window_destroy(Window *wn)   { void (*h)(Window *) = (void(*)(Window *))svc_h("window_destroy"); if (h) h(wn); }
static void svc_shell_window_set_paint(Window *wn, void (*p)(Window *, void *)) { void (*h)(Window *, void (*)(Window *, void *)) = (void(*)(Window *, void (*)(Window *, void *)))svc_h("window_set_paint"); if (h) h(wn, p); }
static void svc_shell_window_set_event(Window *wn, bool (*ev)(Window *, void *)) { void (*h)(Window *, bool (*)(Window *, void *)) = (void(*)(Window *, bool (*)(Window *, void *)))svc_h("window_set_event"); if (h) h(wn, ev); }
static void svc_shell_window_set_userdata(Window *wn, void *ud) { void (*h)(Window *, void *) = (void(*)(Window *, void *))svc_h("window_set_userdata"); if (h) h(wn, ud); }
static void svc_shell_window_set_close(Window *wn, void (*cb)(Window *)) { void (*h)(Window *, void (*)(Window *)) = (void(*)(Window *, void (*)(Window *)))svc_h("window_set_close"); if (h) h(wn, cb); }
static void svc_shell_window_set_focus(Window *wn)  { void (*h)(Window *) = (void(*)(Window *))svc_h("window_set_focus"); if (h) h(wn); }
static void svc_shell_window_show(Window *wn)       { void (*h)(Window *) = (void(*)(Window *))svc_h("window_show"); if (h) h(wn); }
static void svc_shell_window_hide(Window *wn)       { void (*h)(Window *) = (void(*)(Window *))svc_h("window_hide"); if (h) h(wn); }
static void svc_shell_window_minimize(Window *wn)   { void (*h)(Window *) = (void(*)(Window *))svc_h("window_minimize"); if (h) h(wn); }
static void svc_shell_window_maximize(Window *wn)   { void (*h)(Window *) = (void(*)(Window *))svc_h("window_maximize"); if (h) h(wn); }
static void svc_shell_window_close(Window *wn)      { void (*h)(Window *) = (void(*)(Window *))svc_h("window_close"); if (h) h(wn); }
static void svc_shell_window_repaint(Window *wn)    { void (*h)(Window *) = (void(*)(Window *))svc_h("window_repaint"); if (h) h(wn); }
static void svc_shell_window_restore(Window *wn)    { void (*h)(Window *) = (void(*)(Window *))svc_h("window_restore"); if (h) h(wn); }
/* ---- wm_ helpers ---- */
static int  svc_shell_wm_get_window_size(Window *wn, int *w, int *h) { int (*fn)(Window *, int *, int *) = (int(*)(Window *, int *, int *))svc_h("wm_get_window_size"); return fn ? fn(wn, w, h) : -38; }
static int  svc_shell_wm_get_screen_size(int *w, int *h) { int (*fn)(int *, int *) = (int(*)(int *, int *))svc_h("wm_get_screen_size"); return fn ? fn(w, h) : -38; }
static int  svc_shell_wm_event_type(const void *e) { int (*fn)(const void *) = (int(*)(const void *))svc_h("wm_event_type"); return fn ? fn(e) : 0; }
static void svc_shell_wm_event_mouse_xy(const void *e, int *x, int *y) { void (*h)(const void *, int *, int *) = (void(*)(const void *, int *, int *))svc_h("wm_event_mouse_xy"); if (h) h(e, x, y); }
static int  svc_shell_wm_event_wheel_delta(const void *e) { int (*fn)(const void *) = (int(*)(const void *))svc_h("wm_event_wheel_delta"); return fn ? fn(e) : 0; }
static uint32_t svc_shell_wm_event_key_unicode(const void *e) { uint32_t (*fn)(const void *) = (uint32_t(*)(const void *))svc_h("wm_event_key_unicode"); return fn ? fn(e) : 0; }
static int  svc_shell_wm_snap_windows(void *buf, int cap) { int (*fn)(void *, int) = (int(*)(void *, int))svc_h("wm_snap_windows"); return fn ? fn(buf, cap) : -38; }
static void svc_shell_wm_toggle_visible_window(int index) { void (*h)(int) = (void(*)(int))svc_h("wm_toggle_visible_window"); if (h) h(index); }
/* ---- gc_ ---- */
static void svc_shell_gc_set_pixel(void *gc, int x, int y, uint32_t c) { void (*h)(void *, int, int, uint32_t) = (void(*)(void *, int, int, uint32_t))svc_h("gc_set_pixel"); if (h) h(gc, x, y, c); }
static void svc_shell_gc_draw_line(void *gc, int x1, int y1, int x2, int y2, uint32_t c) { void (*h)(void *, int, int, int, int, uint32_t) = (void(*)(void *, int, int, int, int, uint32_t))svc_h("gc_draw_line"); if (h) h(gc, x1, y1, x2, y2, c); }
static void svc_shell_gc_draw_rect(void *gc, const Rect *r, uint32_t c) { void (*h)(void *, const Rect *, uint32_t) = (void(*)(void *, const Rect *, uint32_t))svc_h("gc_draw_rect"); if (h) h(gc, r, c); }
static void svc_shell_gc_fill_rect(void *gc, const Rect *r, uint32_t c) { void (*h)(void *, const Rect *, uint32_t) = (void(*)(void *, const Rect *, uint32_t))svc_h("gc_fill_rect"); if (h) h(gc, r, c); }
static void svc_shell_gc_draw_round_rect(void *gc, const Rect *r, int rad, uint32_t c) { void (*h)(void *, const Rect *, int, uint32_t) = (void(*)(void *, const Rect *, int, uint32_t))svc_h("gc_draw_round_rect"); if (h) h(gc, r, rad, c); }
static void svc_shell_gc_fill_round_rect(void *gc, const Rect *r, int rad, uint32_t c) { void (*h)(void *, const Rect *, int, uint32_t) = (void(*)(void *, const Rect *, int, uint32_t))svc_h("gc_fill_round_rect"); if (h) h(gc, r, rad, c); }
static void svc_shell_gc_draw_circle(void *gc, int cx, int cy, int r, uint32_t c) { void (*h)(void *, int, int, int, uint32_t) = (void(*)(void *, int, int, int, uint32_t))svc_h("gc_draw_circle"); if (h) h(gc, cx, cy, r, c); }
static void svc_shell_gc_fill_circle(void *gc, int cx, int cy, int r, uint32_t c) { void (*h)(void *, int, int, int, uint32_t) = (void(*)(void *, int, int, int, uint32_t))svc_h("gc_fill_circle"); if (h) h(gc, cx, cy, r, c); }
static void svc_shell_gc_draw_string(void *gc, int x, int y, const char *s, uint32_t c) { void (*h)(void *, int, int, const char *, uint32_t) = (void(*)(void *, int, int, const char *, uint32_t))svc_h("gc_draw_string"); if (h) h(gc, x, y, s, c); }
static void svc_shell_gc_draw_hline(void *gc, int x1, int x2, int y, uint32_t c) { void (*h)(void *, int, int, int, uint32_t) = (void(*)(void *, int, int, int, uint32_t))svc_h("gc_draw_hline"); if (h) h(gc, x1, x2, y, c); }
static void svc_shell_gc_draw_vline(void *gc, int x, int y1, int y2, uint32_t c) { void (*h)(void *, int, int, int, uint32_t) = (void(*)(void *, int, int, int, uint32_t))svc_h("gc_draw_vline"); if (h) h(gc, x, y1, y2, c); }
static void svc_shell_gc_draw_arc(void *gc, int cx, int cy, int r, int sd, int ed, uint32_t c) { void (*h)(void *, int, int, int, int, int, uint32_t) = (void(*)(void *, int, int, int, int, int, uint32_t))svc_h("gc_draw_arc"); if (h) h(gc, cx, cy, r, sd, ed, c); }
static int  svc_shell_gc_text_width(void *gc, const char *s) { int (*fn)(void *, const char *) = (int(*)(void *, const char *))svc_h("gc_text_width"); return fn ? fn(gc, s) : 0; }
static int  svc_shell_gc_text_height(void *gc, const char *s) { int (*fn)(void *, const char *) = (int(*)(void *, const char *))svc_h("gc_text_height"); return fn ? fn(gc, s) : 0; }
static void svc_shell_gc_blit_argb(void *gc, const uint32_t *a, int w, int h, int dx, int dy) { void (*fp)(void *, const uint32_t *, int, int, int, int) = (void(*)(void *, const uint32_t *, int, int, int, int))svc_h("gc_blit_argb"); if (fp) fp(gc, a, w, h, dx, dy); }
static void svc_shell_gc_blit_rgb_scaled(void *gc, const uint8_t *rgb, int w, int h, int sc) { void (*fp)(void *, const uint8_t *, int, int, int) = (void(*)(void *, const uint8_t *, int, int, int))svc_h("gc_blit_rgb_scaled"); if (fp) fp(gc, rgb, w, h, sc); }
static void svc_shell_gc_draw_bitmap(void *gc, int x, int y, void *bmp, uint32_t c) { void (*h)(void *, int, int, void *, uint32_t) = (void(*)(void *, int, int, void *, uint32_t))svc_h("gc_draw_bitmap"); if (h) h(gc, x, y, bmp, c); }
static void svc_shell_gc_draw_bitmap_scaled(void *gc, const Rect *dest, void *bmp) { void (*h)(void *, const Rect *, void *) = (void(*)(void *, const Rect *, void *))svc_h("gc_draw_bitmap_scaled"); if (h) h(gc, dest, bmp); }
static void svc_shell_gc_draw_ellipse(void *gc, int cx, int cy, int rx, int ry, uint32_t c) { void (*h)(void *, int, int, int, int, uint32_t) = (void(*)(void *, int, int, int, int, uint32_t))svc_h("gc_draw_ellipse"); if (h) h(gc, cx, cy, rx, ry, c); }
/* ---- wm_ 其它/桌面 hooks ---- */
static const char *svc_shell_wm_get_version(void) { const char *(*fn)(void) = (const char *(*)(void))svc_h("wm_get_version"); return fn ? fn() : "unknown"; }
static int  svc_shell_wm_get_window_count(void) { int (*fn)(void) = (int(*)(void))svc_h("wm_get_window_count"); return fn ? fn() : 0; }
static int  svc_shell_wm_get_display_size(int *w, int *h) { int (*fn)(int *, int *) = (int(*)(int *, int *))svc_h("wm_get_display_size"); return fn ? fn(w, h) : -38; }
static void svc_shell_wm_framebuffer_stats(uint32_t *nz, uint32_t *total) { void (*h)(uint32_t *, uint32_t *) = (void(*)(uint32_t *, uint32_t *))svc_h("wm_framebuffer_stats"); if (h) h(nz, total); }
static void svc_shell_wm_render_frame(void) { void (*h)(void) = (void(*)(void))svc_h("wm_render_frame"); if (h) h(); }
static void svc_shell_wm_render_to_screen(void) { void (*h)(void) = (void(*)(void))svc_h("wm_render_to_screen"); if (h) h(); }
static void svc_shell_wm_register_desktop_hooks(void (*k)(char), void (*mc)(int,int,int,int), int(*cio)(void), void(*cch)(int,int,int,int), void(*cmm)(int,int), int(*smo)(void), void(*tm)(int,int,int,int), void(*tw)(int,int,int,int,int), void(*st)(int)) { void (*h)(void (*)(char), void(*)(int,int,int,int), int(*)(void), void(*)(int,int,int,int), void(*)(int,int), int(*)(void), void(*)(int,int,int,int), void(*)(int,int,int,int,int), void(*)(int)) = (void(*)(void (*)(char), void(*)(int,int,int,int), int(*)(void), void(*)(int,int,int,int), void(*)(int,int), int(*)(void), void(*)(int,int,int,int), void(*)(int,int,int,int,int), void(*)(int)))svc_h("wm_register_desktop_hooks"); if (h) h(k, mc, cio, cch, cmm, smo, tm, tw, st); }
static void svc_shell_wm_poll_input(void) { void (*h)(void) = (void(*)(void))svc_h("wm_poll_input"); if (h) h(); }
static int  svc_shell_wm_render_cursor_only(void) { int (*fn)(void) = (int(*)(void))svc_h("wm_render_cursor_only"); return fn ? fn() : 0; }
/* : 脏矩形局部重绘(窗口管理服务实现)。用于时钟等小范围变化——
   避免整帧重绘(整张壁纸重刷 + 8MB 全屏 present, 实测 ~650ms)导致指针冻结。
   第 5 参是调用方(桌面)提供的绘制回调。内核侧不感知 GraphicsContext 类型,
   按 void* 透传(ABI 一致)。 */
static int  svc_shell_wm_render_region(int x, int y, int w, int h, void *draw)
{
    int (*fn)(int, int, int, int, void *) =
        (int(*)(int, int, int, int, void *))svc_h("wm_render_region");
    return fn ? fn(x, y, w, h, draw) : -1;
}
static bool svc_shell_wm_any_window_dirty(void) { bool (*fn)(void) = (bool(*)(void))svc_h("wm_any_window_dirty"); return fn ? fn() : false; }
static void svc_shell_wm_minimize_all(void) { void (*h)(void) = (void(*)(void))svc_h("wm_minimize_all"); if (h) h(); }
static void svc_shell_wm_set_desktop_draw(void (*cb)(GraphicsContext *)) { void (*h)(void (*)(GraphicsContext *)) = (void(*)(void (*)(GraphicsContext *)))svc_h("wm_set_desktop_draw"); if (h) h(cb); }
static void svc_shell_wm_set_wallpaper_dirty_cb(void (*cb)(void)) { void (*h)(void (*)(void)) = (void(*)(void (*)(void)))svc_h("wm_set_wallpaper_dirty_cb"); if (h) h(cb); }
typedef void (*wm_enum_cb)(const char *, int, int, int, int, uint8_t, uint32_t, bool, bool, void *, void *);
static void svc_shell_wm_enum_windows(void *cb, void *arg) { void (*h)(wm_enum_cb, void *) = (void(*)(wm_enum_cb, void *))svc_h("wm_enum_windows"); if (h) h((wm_enum_cb)cb, arg); }
static void svc_shell_wm_register_desktop_refresh(void (*fn)(void)) { void (*h)(void (*)(void)) = (void(*)(void (*)(void)))svc_h("wm_register_desktop_refresh"); if (h) h(fn); }
static void svc_shell_wm_notify_apps_changed(void) { void (*h)(void) = (void(*)(void))svc_h("wm_notify_apps_changed"); if (h) h(); }
/* ---- desktop_ / sys_destroy_window ---- */
static int  svc_shell_desktop_start(void) { int (*fn)(void) = (int(*)(void))svc_h("desktop_start"); return fn ? fn() : -38; }
static int  svc_shell_desktop_set_theme(int theme) { void (*fn)(int) = (void(*)(int))svc_h("desktop_set_theme"); if (fn) { fn(theme); return 0; } return -38; }
static int  svc_shell_desktop_get_theme(void) { int (*fn)(void) = (int(*)(void))svc_h("desktop_get_theme"); return fn ? fn() : 0; }
/* 重新加载 dt/Aura桌面/Aura桌面.html（与桌面上按 F5 同一个动作，实现在 dt/转发.c）。
   桌面不在场时返回 -38(软失败)：命令行照常可用，不弹错。 */
static void svc_shell_desktop_reload(void) { void (*fn)(void) = (void(*)(void))svc_h("desktop_reload"); if (fn) fn(); }
/* 在场判定: 与 Aura内核接口.h 的 extern 声明同名(故不能 static), 且同名进导出表 ——
   终端/命令行先问一句"桌面在不在", 不在就给提示而不是静默失败。 */
bool desktop_reload_present(void) { return svc_h("desktop_reload") != NULL; }
static int  svc_shell_sys_destroy_window(uint32_t id) { int (*fn)(uint32_t) = (int(*)(uint32_t))svc_h("sys_destroy_window"); return fn ? fn(id) : -38; }
/* 应用联动桥: 浏览器调用 player_open_url → 窗管服务拉起 视频播放器.aua */
static int  svc_shell_player_open_url(const char *src) { int (*fn)(const char *) = (int(*)(const char *))svc_h("player_open_url"); return fn ? fn(src) : -38; }

/* ---- [瘦身] 窗口管理模块迁用户态后, 其引用/暴露的内核符号(新补导出) ----
   模块(窗口管理服务.aua)加载期经导出表解析以下符号:
   - g_fb_*: 物理帧缓冲全局(VGA初始化/内存探测.c 定义)——模块直接读写以落屏
   - keyboard/mouse_set_callback: PS/2 输入回调注册(ps2_km.c 定义) */
extern uint32_t g_fb_width, g_fb_height, g_fb_pitch;
extern uint64_t g_fb_virt_addr;
/* 内核入口.c 的启动信息(CPU/内存/帧缓冲); 应用侧(设置)以同布局结构解读。
   声明为 char 仅为取地址导出符号(避免跨 TU 重复定义结构), 不做任何算术。 */
/* g_boot_info 的类型 KernelBootInfo 定义在 Aura内核接口.h, 变量定义在
   内核入口.c:348。原先此处写的是 `extern volatile char g_boot_info;` —— 错的,
   真实类型是 KernelBootInfo。修正。 */
extern volatile KernelBootInfo g_boot_info;
/* 阶段②: 应用任务化接口(aura加载器.c) —— 终端/桌面可把 .aua 作为调度任务启动 */
extern uint32_t run_app_as_task(const char *path, int argc, const char **argv, int pri);
extern int      app_task_alive(uint32_t tid);
extern int      app_task_result(uint32_t tid);

/* PS/2 输入回调注册(ps2_km.c)——窗口管理服务注册键盘/鼠标回调以驱动合成 */
extern void keyboard_set_callback(void (*cb)(uint8_t, char, bool));
extern void mouse_set_callback(void (*cb)(int16_t, int16_t, uint8_t));
extern void mouse_set_wheel_callback(void (*cb)(int8_t));
extern void mouse_wheel_push(int8_t dz);
extern int  mouse_get_wheel_delta(void);

/* 2.0 真窗口：任务管理器/窗口层的关闭与焦点查询 */

/* 系统设置下发与壁纸通知已下沉用户态：
   原 aura_set_setting / aura_get_setting / aura_wallpaper_bump / aura_wallpaper_rev
   四个符号随 系统设置.c 一并删除，改由 Aura 运行时以 <家目录>/settings.json +
   wallpaper.cfg 内容哈希自行同步，内核不再持有任何设置状态。 */

/* 导出符号表: 应用 ELF 未定义符号在此查找 */
static const ksym_t g_kernel_exports[] = {
    /* ---- 内存 ---- */
    {"服务_映射",               (void *)服务_映射},
    {"服务_等待",               (void *)服务_等待},
    {"服务_回复",               (void *)服务_回复},
    {"kmalloc", (void *)kmalloc},
    {"kfree",   (void *)kfree},
    /* 用户态 usys.c 自己占用 kmalloc/kfree 名字(64KB bump 兜底), 大块分配
       需要调到内核实现, 故提供同实现的别名 —— 桌面 8MB 帧缓冲与 DOM 解析都走它。 */
    {"kapi_kmalloc", (void *)kmalloc},
    {"kapi_kfree",   (void *)kfree},
    /* ---- 打印 (printk 是宏, 应用侧经 ulib 转发, 不在此登记) ---- */
    {"snprintf",(void *)snprintf},
    /* ---- [瘦身] 用户态服务转发口(逻辑在 as/服务/ 下的 .aua, 本表仅薄壳) ---- */
    {"pkg_list_installed", (void *)svc_shell_pkg_list_installed},
    /* 补全 pkg 系/deb_ 与 net 系/sys_/dns_ 薄壳导出(加载期符号可解析, 服务未注册时命令软失败) */
    {"pkg_install",           (void *)svc_shell_pkg_install},
    {"pkg_install_aura",      (void *)svc_shell_pkg_install_aura},
    {"pkg_remove",            (void *)svc_shell_pkg_remove},
    {"pkg_show",              (void *)svc_shell_pkg_show},
    {"pkg_source_list",       (void *)svc_shell_pkg_source_list},
    {"pkg_search",            (void *)svc_shell_pkg_search},
    {"deb_install_embedded",  (void *)svc_shell_deb_install_embedded},
    /* 撤出内核内置 —— 改走用户态软件包服务(未注册时软失败 -38) */
    {"deb_install_from_mem",  (void *)svc_shell_deb_install_from_mem},
    {"net_status_query",      (void *)svc_shell_net_status_query},
    {"net_ping_start",        (void *)svc_shell_net_ping_start},
    {"net_ping_result",       (void *)svc_shell_net_ping_result},
    {"net_connect_state",     (void *)net_connect_state},   /* 【修复】补回, 见文件头声明 */
    /* 套接字精确状态(-1 无效 / 0 连接中 / 1 已连接 / 2 对端已关闭) —— 纯新增,
       不动 net_connect_state 的既有约定(浏览器/播放器/tls12 依赖它)。 */
    {"net_socket_state",      (void *)net_socket_state},
    {"sys_socket",            (void *)svc_shell_sys_socket},
    {"sys_bind",              (void *)svc_shell_sys_bind},   /* [] DNS 客户端所需, 原先漏登记 */
    {"sys_connect",           (void *)svc_shell_sys_connect},
    {"sys_send",              (void *)svc_shell_sys_send},
    {"sys_recv",              (void *)svc_shell_sys_recv},
    {"sys_close_socket",      (void *)svc_shell_sys_close_socket},
    {"dns_query_sync",        (void *)svc_shell_dns_query_sync},
    /* ---- 窗口管理 (已迁窗口管理服务, 走 svc_shell_* 薄壳转发) ---- */
    {"window_create",        (void *)svc_shell_window_create},
    {"window_destroy",       (void *)svc_shell_window_destroy},
    {"window_set_paint",      (void *)svc_shell_window_set_paint},
    {"window_set_event",      (void *)svc_shell_window_set_event},
    {"window_set_userdata",   (void *)svc_shell_window_set_userdata},
    {"window_set_close",      (void *)svc_shell_window_set_close},
    /* 注: window_get_userdata 内核侧未实现, 由 as/libc 弱桩兜底(见 ulib.c) */
    {"window_set_focus",      (void *)svc_shell_window_set_focus},
    {"window_show",           (void *)svc_shell_window_show},
    {"window_hide",           (void *)svc_shell_window_hide},
    {"window_minimize",       (void *)svc_shell_window_minimize},
    {"window_maximize",       (void *)svc_shell_window_maximize},
    {"window_close",          (void *)svc_shell_window_close},
    {"window_repaint",        (void *)svc_shell_window_repaint},
    /* ---- wm helpers (走 svc_shell_*) ---- */
    {"wm_get_window_size",        (void *)svc_shell_wm_get_window_size},
    {"wm_get_screen_size",        (void *)svc_shell_wm_get_screen_size},
    {"wm_event_type",             (void *)svc_shell_wm_event_type},
    {"wm_event_mouse_xy",         (void *)svc_shell_wm_event_mouse_xy},
    {"wm_event_wheel_delta",      (void *)svc_shell_wm_event_wheel_delta},
    {"wm_event_key_unicode",      (void *)svc_shell_wm_event_key_unicode},
    {"wm_snap_windows",           (void *)svc_shell_wm_snap_windows},
    {"wm_toggle_visible_window",  (void *)svc_shell_wm_toggle_visible_window},
    /* ---- 图形绘制 gc_* (走 svc_shell_*) ---- */
    {"gc_set_pixel",         (void *)svc_shell_gc_set_pixel},
    {"gc_draw_line",         (void *)svc_shell_gc_draw_line},
    {"gc_draw_rect",         (void *)svc_shell_gc_draw_rect},
    {"gc_fill_rect",         (void *)svc_shell_gc_fill_rect},
    {"gc_draw_round_rect",   (void *)svc_shell_gc_draw_round_rect},
    {"gc_fill_round_rect",   (void *)svc_shell_gc_fill_round_rect},
    {"gc_draw_circle",       (void *)svc_shell_gc_draw_circle},
    {"gc_fill_circle",       (void *)svc_shell_gc_fill_circle},
    {"gc_draw_string",       (void *)svc_shell_gc_draw_string},
    {"gc_draw_hline",        (void *)svc_shell_gc_draw_hline},
    {"gc_draw_vline",        (void *)svc_shell_gc_draw_vline},
    {"gc_draw_arc",          (void *)svc_shell_gc_draw_arc},
    {"gc_text_width",        (void *)svc_shell_gc_text_width},
    {"gc_text_height",       (void *)svc_shell_gc_text_height},
    {"gc_blit_argb",         (void *)svc_shell_gc_blit_argb},
    {"gc_blit_rgb_scaled",   (void *)svc_shell_gc_blit_rgb_scaled},
    {"gc_draw_bitmap",       (void *)svc_shell_gc_draw_bitmap},
    {"gc_draw_bitmap_scaled",(void *)svc_shell_gc_draw_bitmap_scaled},
    {"gc_draw_ellipse",      (void *)svc_shell_gc_draw_ellipse},
    /* ---- 终端模块接口 ---- */
    {"term_set_output_hook", (void *)term_set_output_hook},
    {"terminal_execute_cmd", (void *)terminal_execute_cmd},   /* [] GUI 终端装载所需 */
    {"term_is_headless",     (void *)term_is_headless},
    /* ---- fbcon ---- */
    {"fbcon_clear",         (void *)fbcon_clear},
    {"fbcon_set_fg",        (void *)fbcon_set_fg},
    {"fbcon_resume",        (void *)fbcon_resume},
    {"fbcon_is_initialized", (void *)fbcon_is_initialized},
    /* 绘制原语与画布访问(Aura终端tty外壳 / .aua 自绘顶栏边框滚动条光标) */
    {"fbcon_putpixel",      (void *)fbcon_putpixel},
    {"fbcon_fill_rect",     (void *)fbcon_fill_rect},
    {"fbcon_draw_char",     (void *)fbcon_draw_char},
    {"fbcon_fill_bg_rect",      (void *)fbcon_fill_bg_rect},
    {"fbcon_fill_bg_dim_rect",   (void *)fbcon_fill_bg_dim_rect},
    {"fbcon_set_bg_dim",         (void *)fbcon_set_bg_dim},
    {"fbcon_get_bg_dim",         (void *)fbcon_get_bg_dim},
    {"fbcon_wallpaper_set",      (void *)fbcon_wallpaper_set},
    {"fbcon_wallpaper_state",    (void *)fbcon_wallpaper_state},
    {"fbcon_wallpaper_register", (void *)fbcon_wallpaper_register},
    {"fbcon_wallpaper_select",   (void *)fbcon_wallpaper_select},
    {"fbcon_wallpaper_count",    (void *)fbcon_wallpaper_count},
    {"fbcon_wallpaper_current",  (void *)fbcon_wallpaper_current},
    /* ---- 用户态驱动支持（微内核化第三步） ---- */
    {"驱动_映射MMIO",            (void *)驱动_映射MMIO},
    {"驱动_解除MMIO",            (void *)驱动_解除MMIO},
    {"驱动_申请DMA",             (void *)驱动_申请DMA},
    {"驱动_释放DMA",             (void *)驱动_释放DMA},
    {"驱动_枚举设备",            (void *)驱动_枚举设备},
    {"驱动_绑定中断",            (void *)驱动_绑定中断},
    {"驱动_等待中断",            (void *)驱动_等待中断},
    {"驱动_申请端口",            (void *)驱动_申请端口},
    {"fbcon_background_redraw", (void *)fbcon_background_redraw},
    {"fbcon_background_active", (void *)fbcon_background_active},
    {"fbcon_draw_cjk",      (void *)fbcon_draw_cjk},
    {"fbcon_draw_glyph",    (void *)fbcon_draw_glyph},
    {"fbcon_draw_glyph_scaled", (void *)fbcon_draw_glyph_scaled},
    {"fbcon_paint_epoch",   (void *)fbcon_paint_epoch},   /* 屏幕重绘计数(面板自愈) */
    {"fbcon_char_width",    (void *)fbcon_char_width},
    {"fbcon_lookup_glyph",  (void *)fbcon_lookup_glyph},
    {"fbcon_color_font_count", (void *)fbcon_color_font_count},
    {"fbcon_color_lookup",  (void *)fbcon_color_lookup},
    {"fbcon_draw_color_scaled", (void *)fbcon_draw_color_scaled},
    {"fbcon_draw_color_glyph",  (void *)fbcon_draw_color_glyph},
    {"fbcon_canvas_get",    (void *)fbcon_canvas_get},
    {"fbcon_text_get",      (void *)fbcon_text_get},
    {"fbcon_get_cols",      (void *)fbcon_get_cols},
    {"fbcon_get_rows",      (void *)fbcon_get_rows},
    /* 运行期改分辨率 + 变更通知 */
    {"fbcon_set_resolution",       (void *)fbcon_set_resolution},
    {"fbcon_register_resize_hook", (void *)fbcon_register_resize_hook},
    {"fbcon_res_count",            (void *)fbcon_res_count},
    {"fbcon_res_get",              (void *)fbcon_res_get},
    {"fbcon_zoom_count",           (void *)fbcon_zoom_count},
    {"fbcon_zoom_get",             (void *)fbcon_zoom_get},
    {"fbcon_get_zoom",             (void *)fbcon_get_zoom},
    {"fbcon_get_cell_size",        (void *)fbcon_get_cell_size},
    {"fbcon_get_metrics",          (void *)fbcon_get_metrics},
    {"fbcon_set_zoom",             (void *)fbcon_set_zoom},
    {"fbcon_view_get",      (void *)fbcon_view_get},
    {"fbcon_view_scroll",   (void *)fbcon_view_scroll},
    {"fbcon_get_cursor_x",  (void *)fbcon_get_cursor_x},
    {"fbcon_get_cursor_y",  (void *)fbcon_get_cursor_y},
    {"fbcon_cursor_col",    (void *)fbcon_cursor_col},
    {"fbcon_input_reflow",  (void *)fbcon_input_reflow},
    {"fbcon_register_shell_hooks", (void *)fbcon_register_shell_hooks},
    /* Aura终端tty外壳(.aua 用户态) 额外依赖(顶栏/状态栏) */
    {"mouse_get_position",         (void *)mouse_get_position},
    {"mouse_get_buttons",          (void *)mouse_get_buttons},
    {"time_get_now",               (void *)time_get_now},
{"time_get_date",              (void *)time_get_date},   /* : 统一时间接口(日历) */
    {"time_format_hms",            (void *)time_format_hms},
    {"sched_cpu_count",            (void *)sched_cpu_count},
    /* ---- 输入/网络 ---- */
    {"kbd_read_char",  (void *)kbd_read_char},
    {"e1000e_poll",    (void *)e1000e_poll},
    /* 网卡诊断接口必须导出，否则终端模块引用它们会因
       "未解析符号"被加载器【整体拒载】（实测：漏了 tx_selftest，
       终端模块重载 265 次起不来 —— "导出一处遗漏、整包不可用"）。
       e1000e_diag       : netstat 里的网卡寄存器/描述符诊断
       e1000e_tx_selftest: nettx 命令的发送路径逐环自检 */
    {"e1000e_diag",       (void *)e1000e_diag},
    {"e1000e_tx_selftest",(void *)e1000e_tx_selftest},
    /* T1: printk 静默开关(终端模块置 1 后 [INFO] 前缀消失) */
    {"g_printk_silent",(void *)&g_printk_silent},
    /* ABI 兼容桩: 终端模块 .aua 链接期引用, 删之即破坏其加载(见 extern 处说明)。 */
    {"g_aura_verbose", (void *)&g_aura_verbose},
    /* ---- 调度/文件系统 (sched_yield 用户态侧弱桩兜底, 不在此登记) ---- */
    {"sys_mkdir",      (void *)sys_mkdir},
    {"sys_listdir",    (void *)sys_listdir},
    {"boot_cmdline_has", (void *)boot_cmdline_has},   /* 用户态按 cmdline 切换桌面特性 */
    {"sys_rmdir",      (void *)sys_rmdir},
    {"sys_unlink",     (void *)sys_unlink},
    {"sys_chmod",      (void *)sys_chmod},
    {"sys_symlink",    (void *)sys_symlink},
    {"sys_readlink",   (void *)sys_readlink},
    {"sys_chdir",      (void *)sys_chdir},
    {"sys_getcwd",     (void *)sys_getcwd},
    {"sys_set_user",   (void *)sys_set_user},
    {"sys_get_user",   (void *)sys_get_user},
    {"app_enum",       (void *)app_enum},
    {"app_uptime",     (void *)app_uptime},
    {"sys_mount_fat",  (void *)sys_mount_fat},
    {"sys_umount_fat", (void *)sys_umount_fat},
    {"sys_mount_enum", (void *)sys_mount_enum},
    {"sys_set_user_io",(void *)sys_set_user_io},
    {"sys_set_user_io2",(void *)sys_set_user_io2},
    {"sys_pipe_ctl",   (void *)sys_pipe_ctl},
    {"sys_pipe_captured", (void *)sys_pipe_captured},
    {"sys_pipe_take",  (void *)sys_pipe_take},
    {"sys_pipe_state", (void *)sys_pipe_state},
    {"sys_get_home_dir", (void *)sys_get_home_dir},
    {"sys_get_path_dir", (void *)sys_get_path_dir},
    {"sys_set_home_dir", (void *)sys_set_home_dir},
    {"sys_set_path_dir", (void *)sys_set_path_dir},
    /* ---- 其它 wm (终端 status 命令用到, 已迁窗口管理服务 → 薄壳转发) ---- */
    {"wm_get_version",        (void *)svc_shell_wm_get_version},
    {"wm_get_window_count",   (void *)svc_shell_wm_get_window_count},
    {"wm_get_display_size",   (void *)svc_shell_wm_get_display_size},
    {"wm_framebuffer_stats",  (void *)svc_shell_wm_framebuffer_stats},
    {"wm_render_frame",       (void *)svc_shell_wm_render_frame},
    {"wm_render_to_screen",   (void *)svc_shell_wm_render_to_screen},
    /* ---- 文件系统: 磁盘枚举 (文件管理器) ---- */
    {"disk_enum",             (void *)disk_enum},
    /* ---- 调度: 任务枚举/统计 (任务管理器) ---- */
    {"sched_enum_tasks",      (void *)sched_enum_tasks},
    {"sched_ready_count",     (void *)sched_ready_count},
    {"sched_del_task",        (void *)sched_del_task},
    {"sched_task_count",      (void *)sched_task_count},
    {"sched_task_suspend",    (void *)sched_task_suspend},
    {"sched_task_resume",     (void *)sched_task_resume},
    {"sched_task_can_suspend",(void *)sched_task_can_suspend},
    /* ---- 同步原语: futex 等待者计数(诊断) ---- */
    {"fx_waiter_count",       (void *)fx_waiter_count},
    {"sec_futex_selfcheck",   (void *)sec_futex_selfcheck},
    {"sec_stability_report",  (void *)sec_stability_report},
    {"sched_susp_tid",        (void *)sched_susp_tid},
    {"sched_task_is_suspended",(void *)sched_task_is_suspended},
    {"sys_susp_request_clear",(void *)sys_susp_request_clear},
    {"sched_current_tid",     (void *)sched_current_tid},
    {"sched_ctx_switches",    (void *)sched_ctx_switches},
    {"get_irq_count",         (void *)get_irq_count},
    {"sys_uptime_ms",         (void *)sys_uptime_ms},
    {"sys_cpu_idle_us",       (void *)sys_cpu_idle_us},
    {"mem_get_total_bytes",   (void *)mem_get_total_bytes},
    {"mem_get_free_bytes",    (void *)mem_get_free_bytes},
    {"mem_phys_usable_bytes", (void *)mem_phys_usable_bytes},
    {"nr_total_pages",        (void *)nr_total_pages},
    {"nr_free_pages",         (void *)nr_free_pages},
    /* ---- 窗口: 按 id 销毁 (已迁窗口管理服务 → 薄壳转发) ---- */
    {"sys_destroy_window",    (void *)svc_shell_sys_destroy_window},
    /* [瘦身] 网络栈符号(net_status_query/dns_query_sync)已随 网络协议栈模块.c 移出内核 */
    {"klog_read",             (void *)klog_read},
    {"sched_set_priority",    (void *)sched_set_priority},
    {"fd_enum",               (void *)fd_enum},
    {"iostat_enum",           (void *)iostat_enum},
    {"sys_trace_ctl",         (void *)sys_trace_ctl},
    {"sys_getrandom",         (void *)sys_getrandom},
    /* [瘦身] 网络栈符号(sys_socket/sys_bind/sys_connect/sys_send/sys_recv/
       sys_close_socket/net_status_query/dns_query_sync/net_connect_state/
       net_ping_*)已随 网络协议栈模块.c/DNS客户端.c 移出内核 */
    {"平台_取微秒",  (void *)平台_取微秒},
    /* ---- [英文别名] 用户态应用用的时间原语名 ----
     * 现象: 全部 8 个 .aua 应用包(终端tty/设置/文件管理器/任务管理器/图形引擎2.0/
     *   渲染引擎/软件包服务)都 extern 引用 platform_get_time_us, 前 6 个还引用
     *   platform_spin_wait; 而内核导出表只登记了中文名(平台_取微秒/平台_自旋等)。
     * 后果分两种, 都是致命级:
     *   ① ring0 应用(图形引擎2.0 桌面): 加载期"未解析符号: platform_get_time_us"
     *      → 重定位不完整 → 【拒绝加载整个桌面】, 启动即死循环重试。
     *   ② ring3 应用(终端tty): 重定位期不校验目标, 一律绑蹦床 → 装载"成功",
     *      但每次调用都走到蹦床分发, kernel_export_lookup 找不到目标 →
     *      打印"[RING3] 蹦床目标已消失: platform_get_time_us"并返回 -38,
     *      高频调用(光标闪烁/面板自愈/性能采样)把屏幕刷爆。
     * 处置: 在导出表登记英文别名, 指向同一内核实现(语义完全一致:
     *   platform_get_time_us ≡ 平台_取微秒 = HPET 全局单调微秒;
     *   platform_spin_wait   ≡ 平台_自旋等 = TSC 自旋延时)。 */
    {"platform_get_time_us",    (void *)平台_取微秒},
    {"platform_spin_wait",      (void *)平台_自旋等},
    /* ---- [2026-09 统一通信接口] 原生 libc 直调: kapi_* + 服务注册 ---- */
    {"kapi_puts",             (void *)kapi_puts},
    {"kapi_putn",             (void *)kapi_putn},
    {"kapi_eputs",            (void *)kapi_eputs},
    {"kapi_set_printk_silent", (void *)kapi_set_printk_silent},
    {"kapi_msleep",           (void *)kapi_msleep},
    {"kapi_gettime_ms",       (void *)kapi_gettime_ms},
    {"kapi_exit",             (void *)kapi_exit},
    {"kapi_svc_register",     (void *)kapi_svc_register},
    {"kapi_svc_unregister",   (void *)kapi_svc_unregister},
    /* [图形栈] 终端 gui 命令: 先图形管理程序(注册模式), 校验就绪后再加载桌面 */
    {"kapi_svc_ready",        (void *)kapi_svc_ready},
    {"kapi_gui_keep_services",(void *)kapi_gui_keep_services},
    /* ---- 阻塞同步原语（原生 .aua 直调，替代忙等锁） ---- */
    {"kapi_mutex_create",     (void *)kapi_mutex_create},
    {"kapi_mutex_destroy",    (void *)kapi_mutex_destroy},
    {"kapi_mutex_lock",       (void *)kapi_mutex_lock},
    {"kapi_mutex_unlock",     (void *)kapi_mutex_unlock},
    {"kapi_cond_create",      (void *)kapi_cond_create},
    {"kapi_cond_destroy",     (void *)kapi_cond_destroy},
    {"kapi_cond_wait",        (void *)kapi_cond_wait},
    {"kapi_cond_signal",      (void *)kapi_cond_signal},
    {"kapi_cond_broadcast",   (void *)kapi_cond_broadcast},
    /* [瘦身] 软件包管理符号已移出内核 */
    {"run_aura_app",          (void *)run_aura_app},                /* 终端 cmd_run */
    /* ---- 桌面 GUI (已迁用户态 .aua → 薄壳转发/内核原语保留) ---- */
    {"desktop_start",         (void *)svc_shell_desktop_start},
    {"desktop_set_theme",     (void *)svc_shell_desktop_set_theme},
    {"desktop_get_theme",     (void *)svc_shell_desktop_get_theme},
    {"desktop_reload",        (void *)svc_shell_desktop_reload},
    {"desktop_reload_present",(void *)desktop_reload_present},
    {"wm_register_desktop_hooks", (void *)svc_shell_wm_register_desktop_hooks},
    {"wm_poll_input",         (void *)svc_shell_wm_poll_input},
    {"wm_render_cursor_only", (void *)svc_shell_wm_render_cursor_only},
    {"wm_render_region",      (void *)svc_shell_wm_render_region},
    {"wm_any_window_dirty",   (void *)svc_shell_wm_any_window_dirty},
    {"wm_minimize_all",       (void *)svc_shell_wm_minimize_all},
    {"wm_set_desktop_draw",   (void *)svc_shell_wm_set_desktop_draw},
    {"wm_set_wallpaper_dirty_cb", (void *)svc_shell_wm_set_wallpaper_dirty_cb},
    {"fbcon_suspend",         (void *)fbcon_suspend},
    {"fbcon_get_fb_info",     (void *)fbcon_get_fb_info},
    {"ps2_input_poll",        (void *)ps2_input_poll},
    {"ps2_input_poll_ex",     (void *)ps2_input_poll_ex},
    {"usb_xhci_poll",         (void *)usb_xhci_poll},
    {"gpu_fill_rect",         (void *)gpu_fill_rect},
    {"halt",                  (void *)halt},
    {"aura_read_meta",        (void *)aura_read_meta},
    {"wall_boot",             (void *)svc_shell_wall_boot},
    {"sys_open",              (void *)sys_open},
    {"sys_close",             (void *)sys_close},
    {"sys_write",             (void *)sys_write_rt},   /* 走路由(管道/重定向) */
    {"sys_create_file",       (void *)sys_create_file},
    {"sys_read",              (void *)sys_read_rt},    /* 走路由(管道/重定向) */
    {"sched_yield",           (void *)sched_yield},
    {"player_open_url",       (void *)svc_shell_player_open_url},
    {"run_user_app",          (void *)run_user_app},
    {"window_restore",        (void *)svc_shell_window_restore},
    {"wm_enum_windows",       (void *)svc_shell_wm_enum_windows},
    {"平台_自旋等",    (void *)平台_自旋等},
    {"wm_register_desktop_refresh", (void *)svc_shell_wm_register_desktop_refresh},
    {"wm_notify_apps_changed",      (void *)svc_shell_wm_notify_apps_changed},
    /* ---- 文件系统: 磁盘计数 (文件管理器) ---- */
    {"disk_get_count",        (void *)disk_get_count},
    /* ---- 窗口管理辅助: 其 window_repaint/minimize/maximize/close 与
       gc_blit_argb、desktop_set/get_theme 原先在此【重复登记】过一次 ——
       已按"同名只登记一次"清理，定义统一保留在上方各自主块。 ---- */
    /* ---- 壁纸引擎 (壁纸服务.aua 薄壳转发) ---- */
    {"wall_apply_path",       (void *)svc_shell_wall_apply_path},
    {"wall_import_file",      (void *)svc_shell_wall_import_file},
    {"wall_reset",            (void *)svc_shell_wall_reset},
    {"wall_is_active",        (void *)svc_shell_wall_is_active},
    {"wall_current_label",    (void *)svc_shell_wall_current_label},
    {"wall_decode_bmp",       (void *)svc_shell_wall_decode_bmp},
    {"wall_scale_nearest",    (void *)svc_shell_wall_scale_nearest},
    {"wall_paint",            (void *)svc_shell_wall_paint},
    {"wall_preview_thumb",    (void *)svc_shell_wall_preview_thumb},
    {"disk_is_mounted",       (void *)disk_is_mounted},
    {"disk_read_file",        (void *)disk_read_file},
    {"disk_mkdir",            (void *)disk_mkdir},
    {"disk_write_file",       (void *)disk_write_file},
    /* ---- [修复] 补登记软件包服务装载期缺失的 7 个内核原语 ----
     * 这 7 个符号此前未登记 → as/软件包服务.aua 重定位失败被拒载(见上方 extern 块)。
     * 全部指向既有内核实现, 无新增逻辑; 与已导出的 disk_read_file 等同族同源。 */
    {"disk_init",             (void *)disk_init},
    {"disk_listdir",          (void *)disk_listdir},
    {"disk_remove",           (void *)disk_remove},
    {"elf_run_file",          (void *)elf_run_file},
    {"sys_lseek",             (void *)sys_lseek},
    {"printk_impl",           (void *)printk_impl},
    /* 应用按 libc 习惯引用 printk / 服务注册表按原名引用 svc_*：
       printk 别名与只读的 svc_lookup 登记；注册/注销只走 kapi_* 收口。 */
    {"printk",                (void *)printk_impl},
    {"svc_lookup",            (void *)svc_lookup},
    /* 裸 svc_register / svc_unregister 不再登记: 二者原先把能力门绕开
       (CAP_SVC_REG 只写在 0x5008 syscall 分支), ring3 可直接顶替窗口/终端/
       软件包 handler。注册注销统一走 kapi_svc_register/unregister 收口,
       且 svc_register/svc_register_cap 入口已按能力位判定。 */
    {"sched_task_yield",      (void *)sched_task_yield},
    /* ---- 窗口管理模块(窗口管理服务.aua)引用/暴露的内核符号(新补) ---- */
    {"g_fb_width",            (void *)&g_fb_width},
    {"g_fb_height",           (void *)&g_fb_height},
    {"g_fb_pitch",            (void *)&g_fb_pitch},
    {"g_fb_virt_addr",        (void *)&g_fb_virt_addr},
    {"g_boot_info",           (void *)&g_boot_info},   /* 设置应用"系统信息"页(CPU/内存) */
    /* ---- 阶段②: 应用任务化(.aua 作为独立调度任务运行) ---- */
    {"run_app_as_task",       (void *)run_app_as_task},
    {"app_task_alive",        (void *)app_task_alive},
    {"app_task_result",       (void *)app_task_result},
    {"keyboard_set_callback", (void *)keyboard_set_callback},
    {"mouse_set_callback",    (void *)mouse_set_callback},
    {"mouse_set_wheel_callback", (void *)mouse_set_wheel_callback},
    {"mouse_wheel_push",      (void *)mouse_wheel_push},
    {"mouse_get_wheel_delta", (void *)mouse_get_wheel_delta},
    /* ---- 2.0 补齐：窗口关闭/焦点（系统设置/壁纸通知已下沉用户态，见上） ---- */
    /* ---- 电源管理(终端模块 reboot/off 命令) ---- */
    {"acpi_poweroff",         (void *)acpi_poweroff},
    {"acpi_reboot",           (void *)acpi_reboot},
};

#define KEXPORT_N (int)(sizeof(g_kernel_exports)/sizeof(g_kernel_exports[0]))

/* CPU 占用优化: 加载期每个重定位符号、ring3 每次内核服务调用都会走这里，
   原先逐个 strcmp 线性扫全表。改为开放寻址哈希，表项存"索引+1"(0=空)。
   构建是幂等的；即便多核并发构建出现重复/丢项，未命中一律回退线性查找，
   因此返回结果与原实现完全一致。 */
#define KEXPORT_HASH_BITS  10
#define KEXPORT_HASH_SIZE  (1u << KEXPORT_HASH_BITS)
static uint16_t   g_kexport_hash[KEXPORT_HASH_SIZE];
static volatile int g_kexport_hash_built = 0;

static uint32_t kexport_hash_name(const char *s) {
    uint32_t h = 2166136261u;                 /* FNV-1a */
    while (*s) { h ^= (uint8_t)*s++; h *= 16777619u; }
    return h;
}

static void kexport_hash_build(void) {
    for (int i = 0; i < KEXPORT_N; i++) {
        uint32_t h = kexport_hash_name(g_kernel_exports[i].name) & (KEXPORT_HASH_SIZE - 1);
        while (g_kexport_hash[h]) h = (h + 1) & (KEXPORT_HASH_SIZE - 1);
        g_kexport_hash[h] = (uint16_t)(i + 1);
    }
    g_kexport_hash_built = 1;
}

/* 查符号: 返回地址, NULL=未导出 */
void *kernel_export_lookup(const char *name) {
    if (!name) return NULL;
    if (!g_kexport_hash_built) kexport_hash_build();
    uint32_t h = kexport_hash_name(name) & (KEXPORT_HASH_SIZE - 1);
    for (uint32_t probe = 0; probe < KEXPORT_HASH_SIZE; probe++) {
        uint16_t v = g_kexport_hash[h];
        if (!v) break;
        if ((uint32_t)(v - 1u) < (uint32_t)KEXPORT_N &&
            strcmp(g_kernel_exports[v - 1].name, name) == 0)
            return g_kernel_exports[v - 1].addr;
        h = (h + 1) & (KEXPORT_HASH_SIZE - 1);
    }
    /* 回退: 构建中间态或未登记符号，保持原有线性语义 */
    for (int i = 0; i < KEXPORT_N; i++) {
        if (strcmp(g_kernel_exports[i].name, name) == 0)
            return g_kernel_exports[i].addr;
    }
    return NULL;
}
