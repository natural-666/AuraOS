// ============================================================================
/* 注释规则：二字词语，四字成语，五字短语，极简明了，只述所为，不作解释。 */
// Aura终端tty 终端实现

#include <stdint.h>
#include <stdbool.h>
#include <stdatomic.h>
#include <string.h>
// 用户态应用，使用 ulib 接口
#include "libc/ulib.h"
#include "Aura内核接口.h"

// 终端版本号
#define TERM_VERSION "12.2"

/* 【构建修复】``platform_get_time_us`` 原先只在两个函数体内各写了一次
   ``extern``（290/317 行），而 125/3597/7930/10704/12338 等处都在没有声明的
   情况下直接调用 —— 老版本 GCC 按隐式声明(返回 int)放行，GCC 14 起隐式函数
   声明是硬错误，整个 .aua 编不出来（实测 build.sh 第一步就失败）。
   这类"靠编译器宽容活着"的代码必须在文件顶部给出唯一声明。 */
extern uint64_t platform_get_time_us(void);

/* CPU 占用率改由内核真实空闲量(sys_cpu_idle_us)反推, 见 shell_cpu_usage_pct10。
   不再在每轮循环里自报"工作段"忙碌时间: 那样命令执行期间主循环卡在 run_line,
   既不累加也不结算窗口, 会使"执行命令时 CPU 偏低、空闲时反而偏高"(与直觉相反)。 */

/* 键盘字符读取（由键盘驱动实现, 运行时经内核导出符号 bind） */

// 行编辑与提示符（前向声明）
static void tab_complete(char *buf, int *pi, int *pcur, int max_len);
static void print_prompt(void);
static int  prompt_cols(void);          /* 提示符显示列宽(不含 ANSI) */
// UTF-8 宽度函数（前向声明）
static int utf8_char_len(const char *s);
static int utf8_disp_width(const char *s);
static int utf8_char_width(const char *s);
// 码点显示列宽（内核字库）
extern int fbcon_char_width(unsigned cp);

// 历史浏览（前向声明）
static void history_navigate(char *buf, int *i, int max_len, int dir);
// Ctrl+R 反向搜索（前向声明）
static void hist_reverse_search(char *buf, int max_len, int *pi, int *pcur);
// run_line 前向声明
static int  run_line(char *line);

/* 内核输出刷新（替代fflush(stdout)） */
static inline void kprint_flush(void) { }

// 分块输出原语
#define TTY_OUT_CHUNK 256
static void tty_outn(const char *s, int n) {
    if (!s || n <= 0) return;
    /* AURA_SYS_PUTN: 内核按 len 写控制台，不查 '\0'。
       旧实现 copy 到 tmp 后走 kapi_puts(kapi_puts 内核侧是 strlen)，
       每个 256 字节块内一遇 0x00 就把该块剩余字节丢掉 —— base64 -d /
       cat 二进制 / gunzip -c 因此静默缺字节。现在整段长度语义直通。 */
    kapi_putn(s, n);
}
static void tty_out(const char *s) {
    if (!s) return;
    int n = 0;
    while (s[n]) n++;
    tty_outn(s, n);
}
// 连续输出同一字符
static void out_repeat(char ch, int n) {
    if (n <= 0) return;
    char blk[128];
    for (int i = 0; i < (int)sizeof(blk); i++) blk[i] = ch;
    while (n > 0) {
        int k = n > (int)sizeof(blk) ? (int)sizeof(blk) : n;
        tty_outn(blk, k);
        n -= k;
    }
}

// 从键盘缓冲区读取一行
// 行内光标：按字节索引，按显示列退格
static int disp_cols_n(const char *s, int n) {           /* 前 n 字节的显示列数 */
    int w = 0, i = 0;
    while (i < n) {
        int cl = utf8_char_len(s + i);
        if (cl <= 0 || i + cl > n) { w += 1; break; }
        w += utf8_char_width(s + i);       /* 上面的判断已保证 i+cl <= n */
        i += cl;
    }
    return w;
}
static int prev_char_idx(const char *s, int cur) {       /* cur 前一字符的起始字节 */
    if (cur <= 0) return 0;
    int k = cur - 1;
    while (k > 0 && ((unsigned char)s[k] & 0xC0) == 0x80) k--;
    return k;
}
static int next_char_idx(const char *s, int cur, int len) {
    if (cur >= len) return len;
    int cl = utf8_char_len(s + cur);
    if (cl <= 0) cl = 1;
    return (cur + cl > len) ? len : (cur + cl);
}
/* 【空回车延迟根因修复】
   现象: 不输命令直接回车, 换行后新提示符出现明显滞后; 输了命令再回车却流畅。
   根因: print_prompt 每次都无条件 shell_draw_decor() 全量重画装饰 —— 外框 4 条
   边线 + 顶栏分隔线全是逐像素 fbcon_putpixel(shell_line_h/line_v), ring3 下每个
   像素一次 syscall, 1024 宽下约上万次; 空回车时"换行回显→新提示符"之间只有这
   一段重绘, 成本裸露成肉眼延迟; 命令回车时同样的重绘被命令输出吸收, 感觉不到。
   修复: 装饰改按需重绘(脏标记) —— 只有视口真实变动(滚动/回底夹取)/清屏/改
   分辨率/缩放/GUI 返回后, 下一次 print_prompt 才重画; 平时空回车直接跳过。
   正常文本输出只动文本区(FB_TEXT_TOP..BOT), 不会吃掉装饰, 无需重画。 */
void shell_refresh_status(void);                     /* 定义在文件尾 */
static int  g_decor_dirty = 1;                       /* 初始为脏: 首个提示符必须画 */
static int  g_scrollbar_dirty = 0;                   /* 仅滚动条脏: 滚动不动外框 */
static void shell_decor_mark_dirty(void) { g_decor_dirty = 1; }
static void shell_scrollbar_mark_dirty(void) { g_scrollbar_dirty = 1; }
static void shell_draw_scrollbar(void);              /* 滚动条增量重画 */
/* 右侧下格"文件预览": force=1 忽略节流与内容比对, 强制重画(命令执行后调用) */
static void shell_preview_tick(int force);
static void shell_draw_perf(void);        /* 右侧性能预览面板 */
static int  shell_cpu_usage_pct10(void);  /* CPU 占用率(千分比) */
static void shell_draw_cmd_help(void);    /* 右侧常用命令面板 */
/* 上格"性能预览": 500ms 采样 CPU/内存并重画波动图 */
static void shell_perf_tick(void);
/* 右面板(中格/下格)滚轮与滚动条点击 */
static void shell_panel_wheel(int dz);
static int  shell_panel_click(void);
/* 右侧面板整体补画(内核动过屏幕后自愈白线与面板内容) */
static void shell_draw_panes(void);

/* 【框线/白字颜色】
   背景图较亮时纯白外框、分隔线、顶栏白字几乎看不见, 因此框线颜色改为可配置:
     · 默认深色(亮背景可读); 无背景图时仍用白色(深底可读);
     · theme 命令切前景色时, 框线同步变成同一个颜色;
     · frame 命令可单独指定 0-15 或 auto(跟随背景自动深浅)。 */
static uint32_t g_frame_rgb  = 0x00FFFFFFu;  /* 当前框线/白字颜色(默认白, 用户可用 frame 命令自调) */
static int      g_frame_auto = 0;            /* 0=固定用 g_frame_rgb(默认白)；用户 frame auto 可开 */

/* 16 色调色板, 与内核 color_palette 逐项一致 */
static const uint32_t g_pal16[16] = {
    0x000000u, 0x0000AAu, 0x00AA00u, 0x00AAAAu,
    0xAA0000u, 0xAA00AAu, 0xAA5500u, 0xAAAAAAu,
    0x555555u, 0x5555FFu, 0x55FF55u, 0x55FFFFu,
    0xFF5555u, 0xFF55FFu, 0xFFFF55u, 0xFFFFFFu,
};
extern int  fbcon_background_active(void);   /* 1=已挂背景图 */
/* 【主题可读性】文字区/面板的壁纸压暗接口（必须在使用点之前声明） */
extern void fbcon_set_bg_dim(uint32_t 千分比);
extern void fbcon_fill_bg_dim_rect(int x, int y, int w, int h, uint32_t 千分比);

/* 状态栏 250ms 节流刷新(供 print_prompt 与 kbd_getline 空闲轮询共用同一预算):
   time_get_now 是 CMOS 端口读(等 UIP+重试), 虚拟机里单次可达几十毫秒,
   空回车路径上省掉它, 提示符即刻出现。 */
static uint64_t s_status_last_us = 0;
static void shell_status_refresh_throttled(void) {
    uint64_t now = platform_get_time_us();
    /* 250ms → 1s。顶栏时间只需秒级精度, 而 time_get_now 走 CMOS 端口
       (单次可达数毫秒~数十毫秒), 250ms 一次在虚拟机里足以吃掉可观 CPU。 */
    if (s_status_last_us != 0 && now - s_status_last_us < 1000000ULL) return;
    s_status_last_us = now;
    shell_refresh_status();
}

// 将视口夹回底部，保证输入行可见
static void input_snap_bottom(void) {
    long vt = 0, tt = 0;
    fbcon_view_get(&vt, &tt);
    fbcon_view_scroll(1 << 20);      /* 下拉到底部 */
    long vt2 = 0, tt2 = 0;
    fbcon_view_get(&vt2, &tt2);
    /* 视口真的移动了: 只标滚动条, 外框/顶栏不受影响 */
    if (vt2 != vt) shell_scrollbar_mark_dirty();
}

/* 【输入行自动折行】
   旧实现遇到超过一屏宽的输入会切"单行窗口渲染"：只显示尾部一段，整行像被吞掉，
   长命令既看不全也难编辑。现在改为真正的折行：
     · 光标在行尾(最常见)时直接补字，写满一行由内核 fbcon 自动提交换行；
     · 任何需要重画且已经折行的场合，用内核 fbcon_input_reflow() 收回整个输入块
       (块首行..当前行)，再重打提示符 + 整行内容，内核按 con.cols 自然折行；
     · 光标定位用 fbcon_cursor_col()(只移动不擦字符)，内核的 '\b' 会擦掉左侧字符，
       不能拿来当纯光标左移用。
   输入块几何在 input_line_begin() 里锁存(块首逻辑行 + 提示符列宽)，重排时据此
   精确回收行数，不靠列宽公式反推(宽字符提前折行会算错行数)。 */
extern int fbcon_input_reflow(int n_rows);
extern int fbcon_cursor_col(int col);

static int  g_input_prompt = 0;      /* 0=无提示符(脚本/here-doc) 1=主提示符 2=续行 "> " */
static int  g_prompt_cols  = 0;      /* 提示符占用的显示列数 */
static long g_in_start_row = 0;      /* 本次输入块起始逻辑行 */

/* 重排时重打提示符(按 input_line_begin 记录的种类) */
static void input_prompt_print(void) {
    if (g_input_prompt == 1) {
        print_prompt();
    } else if (g_input_prompt == 2) {
        printf("> ");
        kprint_flush();
    }
}

/* 每开始读一行时调用(提示符已打印完)：锁存输入块起点与提示符列宽 */
static void input_line_begin(int kind) {
    long vt = 0, tt = 0;
    g_input_prompt = kind;
    fbcon_view_get(&vt, &tt);
    g_in_start_row = tt;
    g_prompt_cols = fbcon_get_cursor_x();
    if (g_prompt_cols < 0) g_prompt_cols = 0;
}

// 整行重画：装得下一行时退格重画；折行时整块回收重排(内核自动换行)
static void line_refresh(const char *buf, int len, int cur, int old_total_w, int old_cur_w) {
    input_snap_bottom();             /* 确保输入行可见 */
    int cols = fbcon_get_cols();
    if (cols <= 0) cols = 80;
    int pcols = g_prompt_cols;
    int new_w = disp_cols_n(buf, len);
    int cur_w = disp_cols_n(buf, cur);

    /* 常见路径: 提示符 + 新旧整行都在一行内 → 退格重画
       退格数必须用"光标到行首的列数"(old_cur_w), 用整行宽会退回提示符上。 */
    if (pcols + new_w < cols && pcols + old_total_w < cols) {
        if (old_cur_w > 0) out_repeat('\b', old_cur_w);
        tty_outn(buf, len);
        int extra = old_total_w - new_w;      /* 擦掉旧行尾部 */
        if (extra > 0) { out_repeat(' ', extra); out_repeat('\b', extra); }
        if (new_w > cur_w) fbcon_cursor_col(pcols + cur_w);   /* 只移动, 不擦右侧字符 */
        return;
    }

    /* 折行路径: 收回整个输入块 → 重打提示符 + 整行 → 内核自动换行 */
    long vt = 0, tt = 0;
    fbcon_view_get(&vt, &tt);
    int old_rows = (tt >= g_in_start_row) ? (int)(tt - g_in_start_row) + 1 : 1;
    if (old_rows < 1) old_rows = 1;
    int base = fbcon_input_reflow(old_rows);
    if (base >= 0) g_in_start_row = base;

    input_prompt_print();
    g_prompt_cols = fbcon_get_cursor_x();
    if (g_prompt_cols < 0) g_prompt_cols = 0;
    if (len > 0) tty_outn(buf, len);

    /* 光标回编辑位置：只有当它和行尾在同一屏行内时才能精确回退(不能跨行) */
    int tail_w = disp_cols_n(buf + cur, len - cur);
    int end_col = fbcon_get_cursor_x();
    if (tail_w > 0 && end_col - tail_w >= 0)
        fbcon_cursor_col(end_col - tail_w);
}
// 在光标处插入一个字节
static void line_putc(char *buf, int *pi, int *pcur, int max_len, char c) {
    int i = *pi, cur = *pcur;
    if (cur == i) {
        if (i < max_len - 1) {
            input_snap_bottom();     /* 保持输入行可见 */
            buf[i] = c; *pi = i + 1; *pcur = cur + 1;
            printf("%c", c);         /* 光标在行尾: 直接补字, 写满一行内核自动折行 */
        }
        return;
    }
    if (i >= max_len - 1) return;
    int ow = disp_cols_n(buf, i);      /* 旧行总宽 */
    int oc = disp_cols_n(buf, cur);    /* 旧光标列 */
    for (int k = i; k > cur; k--) buf[k] = buf[k - 1];
    buf[cur] = c;
    *pi = i + 1;
    *pcur = cur + 1;
    line_refresh(buf, i + 1, cur + 1, ow, oc);
}
// 删除 [from, to) 区间
static void line_delete(char *buf, int *pi, int *pcur, int from, int to) {
    int i = *pi, cur = *pcur;
    if (from < 0) from = 0;
    if (to > i) to = i;
    if (from >= to) return;
    int ow = disp_cols_n(buf, i);
    int oc = disp_cols_n(buf, cur);
    for (int k = to; k <= i; k++) buf[k - (to - from)] = buf[k];
    *pi = i - (to - from);
    if (cur > to) *pcur = cur - (to - from);
    else if (cur > from) *pcur = from;
    line_refresh(buf, *pi, *pcur, ow, oc);
}
// 光标移动：整行重画
static void line_move(const char *buf, int len, int *pcur, int target) {
    int cur = *pcur;
    if (target < 0) target = 0;
    if (target > len) target = len;
    if (target == cur) return;
    int ow = disp_cols_n(buf, len);
    int oc = disp_cols_n(buf, cur);
    *pcur = target;
    line_refresh(buf, len, target, ow, oc);
}

static int kbd_getline(char *buf, int max_len) {
    int i = 0;
    int cur = 0;      /* 行内光标（字节下标） */
    int expect = 0;   /* UTF-8 续字节数 */
    int seq_start = 0;/* 当前 UTF-8 序列在行内的起始下标 */
    int seq_used = 0; /* 当前 UTF-8 序列已实际写入的字节数 */
    /* 【ring3 光标自闪门控】ring0 下内核钩子已在闪, 应用不重复驱动。
       mov cs 非特权指令, CPL3 可执行。 */
    unsigned short cs;
    __asm__ __volatile__("mov %%cs, %0" : "=r"(cs));
    int ring3 = (cs & 3) == 3;
    extern void shell_blink_tick(void);
    extern void shell_blink_reset(void);
    input_snap_bottom();          /* 输入行回到可见区 */
    while (i < max_len - 1) {
        /* 【ring3】内核的 fbcon_cursor_tick 状态钩子跨环不可用（注册钩子被蹦床
           明确空实现），顶栏刷新与点击必须应用自持。放在分支之前是关键：
           c==-1 的休眠分支占绝大多数时间，若只在 c==0 分支刷新，时间要等按键
           才跳一格（实测"时间走得慢"）。 */
        {
            extern void shell_refresh_status(void);
            extern void shell_post_cmd(const char *cmd);
            extern const char *shell_topbar_hit(void);
            extern unsigned char mouse_get_buttons(void);
            extern uint64_t platform_get_time_us(void);
            /* 【刷新节流】状态栏内容(时间/CPU/内存)每秒才变一次，
               但 shell_refresh_status 每轮都做全套重量级工作 —— 其中
               time_get_now() 是"等 UIP + 两遍一致 + 最多 5 次重试"的 CMOS
               端口读，虚拟机里每次 inb 都是一次 VM exit，单次可达几十毫秒。
               空闲循环每轮都被它拖住 84% 的时间，hlt 只占 16% ⇒ 顶栏 CPU
               占用率长期显示 80%+ 的"假忙"。节流到 250ms：时间仍按秒跳，
               键盘/鼠标轮询不受影响，hlt 占比回到 99%+。 */
            /* 【轮询门控】上面那次节流只管住了「状态栏重绘」，
               但"取值"本身仍在每轮发生：mouse_get_buttons / mouse_get_wheel_delta
               / fbcon_paint_epoch / platform_get_time_us 各是一次跨环 syscall。
               空闲态 yield 会 hlt 到下一拍(1ms) ⇒ 约 1000 轮/秒 × 6 次 ≈
               6000 次 syscall/秒，纯为空转买单。
               这里把「跟人手速度有关」的几项按 4ms 合并一次：
                 · 鼠标按键：一次点击持续 ≥50ms，4ms 采样不可能漏；
                 · 滚轮：内核按"取走并清零"累计，慢点取不会丢；
                 · 重绘计数：补画本身就有 400ms 节流，4ms 检查绰绰有余。
               键盘 kbd_read_char 仍每轮调用 —— 丢一个按键比多一次调用糟得多。 */
            static uint64_t s_poll_us = 0;
            static unsigned char s_prev_btn = 0;
            uint64_t poll_now = platform_get_time_us();
            if (s_poll_us == 0 || poll_now - s_poll_us >= 4000ULL) {
                s_poll_us = poll_now;
                unsigned char btn = mouse_get_buttons();
                if ((btn & 1) && !(s_prev_btn & 1)) {
                    const char *tcmd = shell_topbar_hit();
                    if (tcmd && tcmd[0]) shell_post_cmd(tcmd);
                    else if (shell_panel_click()) { /* 面板滚动条跳转(无输出, 不打断输入) */ }
                }
                s_prev_btn = btn;
                /* 面板滚轮: 中格/下格各自独立滚动(光标在哪个面板滚哪个) */
                {
                    extern int mouse_get_wheel_delta(void);
                    int wd = mouse_get_wheel_delta();
                    if (wd) shell_panel_wheel(wd);
                }
                /* 【面板自愈】内核整屏重绘/清屏会抹掉用户态画在右侧面板里的
                   白线与内容, 而 ring3 收不到内核钩子 —— 用内核的重绘计数
                   (fbcon_paint_epoch)感知"画面被内核动过", 400ms 节流补画一次。 */
                {
                    extern uint32_t fbcon_paint_epoch(void);
                    static uint32_t s_epoch = 0;
                    static uint64_t s_repair_us = 0;
                    uint32_t ep = fbcon_paint_epoch();
                    if (ep != s_epoch) {
                        s_epoch = ep;
                        uint64_t now = platform_get_time_us();
                        if (s_repair_us == 0 || now - s_repair_us > 400000ULL) {
                            s_repair_us = now;
                            shell_draw_panes();     /* 补画: 竖线 + 两条白线 + 两格内容 */
                        }
                    }
                }
                shell_status_refresh_throttled();   /* 与 print_prompt 共用 250ms 预算 */
            }
        }
        int c = kbd_read_char();
        if (c == -1) {
            /* 无输入：让出 CPU（ring0 应用由内核降级为 hlt，见 AURA_SYS_TASK_YIELD 注释） */
            aura_syscall(AURA_SYS_TASK_YIELD, 0, 0, 0);
            if (ring3) shell_blink_tick();   /* 应用自驱光标闪烁 */
            /* 取出并执行顶栏投递的命令 */
            {
                extern int shell_take_posted(char *buf, int cap);
                char posted[64];
                if (shell_take_posted(posted, (int)sizeof(posted))) {
                    if (ring3) shell_blink_reset();   /* 命令输出前先擦光标 */
                    run_line(posted);
                    shell_preview_tick(1);           /* 顶栏命令可能改了路径/文件 */
                }
            }
            /* 文件预览实时跟随(400ms 节流 + 内容签名比对, 不变则不重画) */
            shell_preview_tick(0);
            /* 性能预览: 500ms 采样 CPU/内存并重画波动图 */
            shell_perf_tick();
            continue;
        }
        /* 按键回显/编辑会移动光标: 先擦已画的光标(此刻旧格尚未被覆盖),
           下一空闲轮在新位置立即重画(last_us=0 ⇒ 首轮即翻转)。 */
        if (ring3) shell_blink_reset();
        if (c == '\n' || c == '\r') {
            buf[i] = '\0';
            printf("\n");  /* 换行回显 */
            return i;
        }
        if ((c == '\b' || c == 0x7F) && cur > 0) {   /* 退格删除前一字符 */
            if (expect > 0) {                        /* 未完成序列: 整段撤销 */
                expect = 0;
                line_delete(buf, &i, &cur, seq_start, seq_start + seq_used);
                continue;
            }
            line_delete(buf, &i, &cur, prev_char_idx(buf, cur), cur);
            continue;
        }
        /* 行内编辑 */
        if (c == 0x01) { expect = 0; line_move(buf, i, &cur, 0); continue; }   /* Ctrl+A 行首 */
        if (c == 0x05) { expect = 0; line_move(buf, i, &cur, i); continue; }   /* Ctrl+E 行尾 */
        if (c == 0x0B) {                                                    /* Ctrl+K 删到行尾 */
            expect = 0;
            if (cur < i) line_delete(buf, &i, &cur, cur, i);
            continue;
        }
        if (c == 0x15) {                             /* Ctrl+U: 删除光标前全部 */
            expect = 0;
            if (cur > 0) line_delete(buf, &i, &cur, 0, cur);
            continue;
        }
        if (c == 0x17) {                             /* Ctrl+W: 删除光标前一个词 */
            expect = 0;
            int st = cur;
            while (st > 0 && (buf[st - 1] == ' ' || buf[st - 1] == '\t')) st--;
            while (st > 0 && buf[st - 1] != ' ' && buf[st - 1] != '\t') st = prev_char_idx(buf, st);
            if (st < cur) line_delete(buf, &i, &cur, st, cur);
            continue;
        }
        if (c == 0x12) {                             /* Ctrl+R 反向搜索历史 */
            expect = 0;
            hist_reverse_search(buf, max_len, &i, &cur);
            continue;
        }
        if (c == '\t') {                             /* Tab: 补全(按光标位置) */
            if (expect > 0) {                        /* 先撤掉未完成的 UTF-8 残序列 */
                expect = 0;
                line_delete(buf, &i, &cur, seq_start, seq_start + seq_used);
            }
            tab_complete(buf, &i, &cur, max_len);
            continue;
        }
        /* VT100 方向键 ↑/↓ 浏览历史 */
        if (c == 0x1B) {
            int c1 = kbd_read_char();
            int c2 = kbd_read_char();
            /* ↑/↓ 浏览历史；Alt+↑↓/PgUp/PgDn 滚动 */
            if (c1 == '[' && c2 >= '0' && c2 <= '9') {
                char seq[12];
                int sn = 0, fin = 0;
                seq[sn++] = (char)c2;
                for (int g = 0; g < 10; g++) {
                    int ck = kbd_read_char();
                    if (ck < 0) break;
                    if ((ck >= '0' && ck <= '9') || ck == ';') {
                        if (sn < 11) seq[sn++] = (char)ck;
                        continue;
                    }
                    fin = ck;                  /* 终结符: 'A'..'Z' 或 '~' */
                    break;
                }
                seq[sn] = '\0';
                {
                    int has_alt = 0;
                    for (int q = 0; q + 1 < sn; q++)
                        if (seq[q] == ';' && seq[q + 1] == '3') { has_alt = 1; break; }
                    if (has_alt && (fin == 'A' || fin == 'B')) {
                        fbcon_view_scroll(fin == 'A' ? -3 : 3);   /* Alt+↑ 看更早 */
                        shell_draw_scrollbar();                   /* 只画滑块, 不碰外框 */
                    } else if (fin == '~' && sn == 1 && seq[0] == '5') {
                        fbcon_view_scroll(-15);                   /* PgUp 上翻 */
                        shell_draw_scrollbar();
                    } else if (fin == '~' && sn == 1 && seq[0] == '6') {
                        fbcon_view_scroll(15);                    /* PgDn 下翻 */
                        shell_draw_scrollbar();
                    }
                }
                continue;
            }
            if (c1 == '[' && c2 == 'D') {                                  /* ← 左移 */
                expect = 0;
                line_move(buf, i, &cur, prev_char_idx(buf, cur));
                continue;
            }
            if (c1 == '[' && c2 == 'C') {                                  /* → 右移 */
                expect = 0;
                line_move(buf, i, &cur, next_char_idx(buf, cur, i));
                continue;
            }
            if (c1 == '[' && c2 == 'H') {                                  /* Home 行首 */
                expect = 0;
                line_move(buf, i, &cur, 0);
                continue;
            }
            if (c1 == '[' && c2 == 'F') {                                  /* End 行尾 */
                expect = 0;
                line_move(buf, i, &cur, i);
                continue;
            }
            if (c1 == '[' && (c2 == 'A' || c2 == 'B')) {                   /* ↑/↓ 历史 */
                expect = 0;
                history_navigate(buf, &i, max_len, c2);
                cur = i;                       /* 光标归位行尾 */
                continue;
            }
            /* 跳过非方向键序列 */
            continue;
        }
        /* UTF-8 合法性校验 */
        if (expect > 0) {
            if ((c & 0xC0) == 0x80) {
                int b4 = i;
                line_putc(buf, &i, &cur, max_len, (char)c);      /* 合法续字节 */
                seq_used += i - b4;
                expect--;
            } else if (c >= 32 && c < 0x80) {
                /* 序列中断: 先撤销残序列, 再收下该 ASCII 字符 */
                line_delete(buf, &i, &cur, seq_start, seq_start + seq_used);
                expect = 0;
                line_putc(buf, &i, &cur, max_len, (char)c);
            } else {
                /* 丢弃整个残序列(按实际插入范围, 避免误删/残留) */
                line_delete(buf, &i, &cur, seq_start, seq_start + seq_used);
                expect = 0;
            }
            sched_yield();
            continue;
        }
        if (c >= 32 && c < 0x80) {
            line_putc(buf, &i, &cur, max_len, (char)c);      /* ASCII 可打印 */
        } else if (c >= 0xC2 && c <= 0xDF) {
            int b4 = i;
            seq_start = cur;
            line_putc(buf, &i, &cur, max_len, (char)c); seq_used = i - b4; expect = 1;   /* 2 字节 UTF-8 */
        } else if (c >= 0xE0 && c <= 0xEF) {
            int b4 = i;
            seq_start = cur;
            line_putc(buf, &i, &cur, max_len, (char)c); seq_used = i - b4; expect = 2;   /* 3 字节(中文) */
        } else if (c >= 0xF0 && c <= 0xF4) {
            int b4 = i;
            seq_start = cur;
            line_putc(buf, &i, &cur, max_len, (char)c); seq_used = i - b4; expect = 3;   /* 4 字节 UTF-8 */
        } else if (c == 0x03) {
            /* Ctrl+C 放弃当前输入行 */
            return -2;
        } else if (c == 0x04) {
            return -1;                     /* Ctrl+D = EOF */
        } else {
            /* 让出 CPU，轮询网卡收包。顶栏泵已提到循环顶部，两条空闲路径共用，
               这里不再重复刷新（重复只会成倍增加 ring3 下的 syscall 次数）。 */
            e1000e_poll();
            sched_yield();
        }
    }
    buf[i] = '\0';
    return i;
}

unsigned long nr_total_pages(void);
unsigned long nr_free_pages(void);
/* 中断统计接口 */
/* fbcon 前景色切换 */
/* 软件包管理接口 */
/* 安装 .aua 包 */
/* 安装 .deb 包 */

// ==================== 与☰的集成 ====================

// ==================== 常量定义 ====================
#define MAX_CMD_LEN         4096        // 最大命令长度
#define MAX_ARGS            256         // 最大参数数
#define MAX_CMD_NAME        64          // 命令名最大长度
#define MAX_HISTORY         1000        // 历史记录数
#define MAX_ALIASES         128         // 别名数
#define MAX_VARS            256         // 环境变量数
#define MAX_PIPES           16          // 最大管道数
#define MAX_REDIRECTS       8           // 最大重定向数

// 命令执行模式
#define EXEC_FOREGROUND     0           // 前台执行
#define EXEC_BACKGROUND     1           // 后台执行
#define EXEC_PIPE           2           // 管道执行

// 重定向类型
#define REDIR_INPUT         0           // <  输入重定向
#define REDIR_OUTPUT        1           // >  输出重定向
#define REDIR_APPEND        2           // >> 追加输出
#define REDIR_ERR           3           // 2> 错误重定向
#define REDIR_ERR_APPEND    4           // 2>> 错误追加
#define REDIR_HERE          5           // << here文档

// ==================== 中文命令映射表 ====================

// 文件系统命令
#define CMD_LIST            "列举"          // ls
#define CMD_CHANGE_DIR      "切换目录"      // cd
#define CMD_PRINT_DIR       "显示路径"      // pwd
#define CMD_MAKE_DIR        "创建目录"      // mkdir
#define CMD_REMOVE_DIR      "删除目录"      // rmdir
#define CMD_REMOVE          "删除"          // rm
#define CMD_COPY            "复制"          // cp
#define CMD_MOVE            "移动"          // mv
#define CMD_RENAME          "重命名"        // rename
#define CMD_CAT             "查看"          // cat
#define CMD_VIEW            "浏览"          // less/more
#define CMD_HEAD            "头部"          // head
#define CMD_TAIL            "尾部"          // tail
#define CMD_FIND            "查找"          // find
#define CMD_GREP            "搜索"          // grep
#define CMD_TOUCH           "创建文件"      // touch
#define CMD_LINK            "链接"          // ln
#define CMD_STAT            "属性"          // stat
#define CMD_CHMOD           "改权限"        // chmod
#define CMD_CHOWN           "改属主"        // chown
#define CMD_DU              "用量"          // du
#define CMD_DF              "空间"          // df

// 系统信息命令
#define CMD_ECHO            "输出"          // echo
#define CMD_CLEAR           "清屏"          // clear
#define CMD_DATE            "日期"          // date
#define CMD_UPTIME          "运行时间"      // uptime
#define CMD_WHOAMI          "我是谁"        // whoami
#define CMD_HOSTNAME        "主机名"        // hostname
#define CMD_UNAME           "系统信息"      // uname
#define CMD_VERSION         "版本"          // version

// 进程管理命令
#define CMD_PS              "进程"          // ps
#define CMD_TOP             "监控"          // top
#define CMD_KILL            "终止"          // kill
#define CMD_KILLALL         "全终止"        // killall
#define CMD_NICE            "优先级"        // nice
#define CMD_RENICE          "改优先级"      // renice
#define CMD_BG              "后台"          // bg
#define CMD_FG              "前台"          // fg
#define CMD_JOBS            "任务"          // jobs
#define CMD_WAIT            "等待"          // wait

// 系统管理命令
#define CMD_SHUTDOWN        "关机"          // shutdown
#define CMD_REBOOT          "重启"          // reboot
#define CMD_MOUNT           "挂载"          // mount
#define CMD_UMOUNT          "卸载"          // umount
#define CMD_IFCONFIG        "网卡"          // ifconfig
#define CMD_PING            "连通"          // ping
#define CMD_NETSTAT         "网络状态"      // netstat
#define CMD_WM              "窗口"          // wm 窗口管理器
#define CMD_DESKTOP         "桌面"          // desktop 进入桌面模式（Win11 风格）
#define CMD_CONSOLE         "终端"          // 返回终端模式
#define CMD_ROUTE           "路由"          // route
#define CMD_FREE            "内存"          // free
#define CMD_SYNC            "同步"          // sync

// AuraOS专属命令
#define CMD_ENTER_SYSTEM    "进系统"        // 进入系统文件目录
#define CMD_ENTER_HARDWARE  "进硬件"        // 进入硬件文件目录
#define CMD_ENTER_COMMAND   "进命令"        // 进入命令文件目录
#define CMD_ENTER_SOFTWARE  "进软件"        // 进入软件文件目录
#define CMD_ENTER_USER      "进用户"        // 进入用户文件目录
#define CMD_ENTER_DESKTOP   "进桌面"        // 进入桌面目录
#define CMD_ENTER_DOCS      "进文档"        // 进入文档目录
#define CMD_ENTER_DOWNLOADS "进下载"        // 进入下载目录
#define CMD_LIST_SYSTEM     "看系统"        // 列出系统文件
#define CMD_LIST_HARDWARE   "看硬件"        // 列出硬件
#define CMD_LIST_USERS      "看用户"        // 列出用户
#define CMD_TASK_LIST       "看任务"        // 查看任务调度
#define CMD_TASK_ADD        "加任务"        // 添加任务
#define CMD_TASK_DEL        "删任务"        // 删除任务
#define CMD_MEM_INFO        "看内存"        // 查看内存信息
#define CMD_IRQ_INFO        "看中断"        // 查看中断信息

// 控制命令
#define CMD_EXIT            "退出"          // exit
#define CMD_QUIT            "离开"          // quit
#define CMD_HELP            "help"          // help (兼容中文别名见 init_aliases)
#define CMD_HISTORY         "历史"          // history
#define CMD_ALIAS           "别名"          // alias
#define CMD_SOURCE          "执行"          // source/.
#define CMD_EXPORT          "导出"          // export
#define CMD_UNSET           "取消"          // unset
#define CMD_SET             "设置"          // set
#define CMD_CD              "返回"          // cd - (返回上级)

// ==================== 新增中文命令映射 ====================

// 文本处理命令
#define CMD_WC              "统计"          // wc - 统计行/词/字节
#define CMD_SORT            "排序"          // sort - 排序
#define CMD_UNIQ            "去重"          // uniq - 去重
#define CMD_TR              "替换"          // tr - 字符替换
#define CMD_CUT             "截取"          // cut - 截取列
#define CMD_PASTE           "粘贴"          // paste - 合并行
#define CMD_DIFF            "比较"          // diff - 比较文件
#define CMD_TEE             "分流"          // tee - 分流输出
#define CMD_XARGS           "参数"          // xargs - 构建参数
#define CMD_BASENAME        "文件名"        // basename
#define CMD_DIRNAME         "目录名"        // dirname
#define CMD_REALPATH        "真实路径"      // realpath
#define CMD_READLINK        "读链接"        // readlink
#define CMD_MD5SUM          "校验"          // md5sum
#define CMD_SHA1SUM         "安全校验"      // sha1sum
#define CMD_FILE            "文件类型"      // file - 文件类型
#define CMD_TREE            "树形"          // tree - 树形目录
#define CMD_AWK             "文本处理"      // awk
#define CMD_SED             "流编辑"        // sed
#define CMD_STRING          "查找字符串"    // strings
#define CMD_HEXDUMP         "十六进制"      // xxd/hexdump
#define CMD_OD              "八进制"        // od
#define CMD_BASE64          "编码"          // base64
#define CMD_SEQ             "序列"          // seq
#define CMD_SHUF            "随机"          // shuf
#define CMD_YES             "循环输出"      // yes

// 压缩/归档命令
#define CMD_TAR             "打包"          // tar
#define CMD_GZIP            "压缩"          // gzip
#define CMD_GUNZIP          "解压"          // gunzip
#define CMD_ZCAT            "查看压缩"      // zcat
#define CMD_BZIP2           "压缩2"         // bzip2
#define CMD_ZIP             "压缩包"        // zip
#define CMD_UNZIP           "解压包"        // unzip

// 硬件信息命令
#define CMD_LSBLK           "列块设备"      // lsblk
#define CMD_LSPCI           "列PCI"         // lspci
#define CMD_LSUSB           "列USB"         // lsusb
#define CMD_DMESG           "内核日志"      // dmesg
#define CMD_LSCPU           "CPU信息"       // lscpu
#define CMD_DMIDECODE       "硬件信息"      // dmidecode
#define CMD_HD              "硬盘"          // hdparm

// 磁盘/分区命令
#define CMD_DD              "复制块"        // dd
#define CMD_FDISK           "分区"          // fdisk
#define CMD_MKFS            "格式化"        // mkfs
#define CMD_FSTYPE          "文件系统类型"  // fstype
#define CMD_BLKID           "块设备ID"      // blkid

// 网络命令
#define CMD_IP              "网络地址"      // ip
#define CMD_SS              "套接字"        // ss
#define CMD_WGET            "下载"          // wget
#define CMD_CURL            "抓取"          // curl

// 软件包管理命令
#define CMD_APT             "软件包"        // apt
#define CMD_DPKG            "安装包"
#define CMD_INSTALL         "安装"          // install .aua app
#define CMD_RUN             "运行"          // T5: 直接执行 .aua 文件
#define CMD_GUI             "图形"          // 串行启动图形界面: 图形管理程序 → 桌面

// 服务管理命令
#define CMD_SYSTEMCTL       "服务"          // systemctl
#define CMD_JOURNALCTL      "日志"          // journalctl
#define CMD_CRONTAB         "定时任务"      // crontab

// 用户/权限命令
#define CMD_MAN             "手册"          // man
#define CMD_WHICH           "位置"          // which
#define CMD_TYPE            "命令类型"      // type
#define CMD_ENV             "环境"          // env
#define CMD_PRINTENV        "打印环境"      // printenv
#define CMD_ID              "身份"          // id
#define CMD_GROUPS          "用户组"        // groups
#define CMD_SU              "切换用户"      // su
#define CMD_SUDO            "管理员"        // sudo
#define CMD_CHROOT2         "切换根"        // chroot
#define CMD_GETFACL         "获取ACL"       // getfacl
#define CMD_SETFACL         "设置ACL"       // setfacl
#define CMD_REVOKE          "撤销"          // revoke

// 进程/系统监控命令
#define CMD_LSOF            "打开文件"      // lsof
#define CMD_IOTOP           "IO监控"        // iotop
#define CMD_STRACE          "跟踪"          // strace
#define CMD_LDD             "依赖"          // ldd
#define CMD_NPROC           "处理器数"      // nproc
#define CMD_ARCH            "架构"          // arch
#define CMD_TIMEOUT         "超时"          // timeout
#define CMD_SLEEP           "休眠"          // sleep
#define CMD_WATCH           "监视"          // watch

// 终端/显示命令
#define CMD_TPUT            "终端设置"      // tput
#define CMD_RESET           "重置终端"      // reset
#define CMD_LESS            "分页"          // less
#define CMD_MORE            "更多"          // more
#define CMD_TTY             "终端名"          // tty
#define CMD_STTY            "终端配置"      // stty

// 系统配置命令
#define CMD_ULIMIT          "资源限制"      // ulimit
#define CMD_GETCONF         "系统配置"      // getconf
#define CMD_LOCALE          "区域"          // locale
#define CMD_LANG            "语言"          // lang

// 实用工具命令
#define CMD_CAL             "日历"          // cal
#define CMD_BC              "计算器"        // bc

// 界面样式命令
#define CMD_THEME           "theme"         // 切换显示颜色 (16色, fbcon)
#define CMD_STATUS          "status"        // 系统运行状态面板

// ==================== 前向声明 ====================
struct cmd_entry;
struct shell_context;
struct command;
struct redirect;
struct pipeline;
static struct cmd_entry *find_cmd(const char *name);
/* 递归调用用的前向声明 */
static int  run_line(char *line);
/* 算术求值前向声明 */
static long long ari_expr(const char **pp);
/* 变量取值前向声明 */
static const char *shell_getvar(const char *name);
/* 反斜杠转义前向声明 */
static int esc_one(const char *p, char *out);
static int  run_pipeline(char *line);
static void err_puts(const char *s);
static int  parse_command(char *input, struct command *cmd);
static int  term_spare_core(void);
/* 续行判定词法函数 */
static char *seg_take(char **pp, int *op, int allow_pipe);
static int  seg_is_blank(const char *s);
static int  kw_is(const char *seg, const char *kw);
static void acc_cat(char *buf, int cap, const char *s);
static int  func_index(const char *name);
static int  call_func(int fi, int argc, char **argv);
/* EXIT 陷阱钩子 */
static void trap_run_exit(void);
/* 作业槽位前向声明 */
static int job_slot(int n);
/* 变量属性前向声明 */
static void var_attr_add(const char *name, int add, int clr);
static int  var_is_ro(const char *name);
static int  term_wait_task(unsigned int tid, int quiet);   /* 等待任务结束 */
static const char *cmd_category_of(const struct cmd_entry *e);  /* 命令类别 */
/* 段运算符 */
enum { SEG_END = 0, SEG_SEQ, SEG_AND, SEG_OR, SEG_PIPE, SEG_BG };

/* g_shell 前向声明 */
static struct shell_context g_shell;
struct cmd_entry {
    const char *name;                   // 命令名(英文)
    const char *alias;                  // 中文别名
    const char *desc;                   // 描述
    int (*func)(int argc, char **argv); // 执行函数
    int min_args;                       // 最小参数数
    int max_args;                       // 最大参数数
    uint32_t flags;                     // 标志
    /* 类别标记，仅该类首项标注 */
    const char *cat;
};
/* 命令表前向声明 */
static struct cmd_entry cmd_table[];

// 重定向结构
struct redirect {
    int type;                           // 重定向类型
    char *filename;                     // 文件名
    char filename_buf[512];             // 文件名存储
    int fd;                             // 作用源 fd
    int dup_to;                         // 目标 fd
};

// 命令结构
struct command {
    char *name;                         // 命令名
    char **argv;                        // 参数数组
    int argc;                           // 参数计数
    /* 重定向数组，随命令自带 */
    struct redirect redirs_buf[MAX_REDIRECTS];
    struct redirect *redirs;            // 指向 redirs_buf
    int redir_count;                    // 重定向数
    int exec_mode;                      // 执行模式
    uint32_t task_id;                   // 任务ID（后台执行）
};

// 管道结构
struct pipeline {
    struct command *cmds;               // 命令数组
    int cmd_count;                      // 命令数
    int *pipes;                         // 管道fd数组
};

/* 位置参数上限 */
#define MAX_POS_ARGS 32
#define MAX_FUNCS    32                /* 函数数量上限 */

/* 变量属性 */
enum { VAR_EXPORT = 1, VAR_READONLY = 2, VAR_INTEGER = 4 };

/* bash 扩展状态 */
#define MAX_SCOPE_SAVE  256            /* 局部变量保存栈 */
#define MAX_DIR_STACK    32            /* pushd 目录栈 */
#define MAX_DISABLED     16            /* enable -n 禁用表 */
#define MAX_BIND_LINES   16            /* bind 记录 */
#define MAX_COMP_LINES   16            /* complete 记录 */
#define MAX_HASH_NAMES   32            /* hash 记录 */
#define MAX_CALL_STACK   20            /* 函数调用栈 */
#define MAX_TRAP_SIG      8            /* trap 信号槽 */

struct scope_slot {
    char *name;
    char *value;
    int   attr;
    int   existed;
};
static struct scope_slot g_scope[MAX_SCOPE_SAVE];
static int   g_scope_top;
static int   g_scope_mark[MAX_CALL_STACK];
static int   g_scope_mark_top;
static int   g_func_depth;
static int   g_func_return;
static int   g_source_depth;
static char *g_call_name[MAX_CALL_STACK];
static int   g_call_name_top;
static int   g_loop_depth;

static char *g_dir_stack[MAX_DIR_STACK];
static int   g_dir_count;
static int   g_hist_expand = 1;
static char *g_trap_exit;
static char *g_trap_sigs[MAX_TRAP_SIG];
static int   g_trap_known[MAX_TRAP_SIG];
static char *g_disabled[MAX_DISABLED];
static int   g_disabled_count;
static char *g_bind_lines[MAX_BIND_LINES];
static int   g_bind_count;
static char *g_comp_lines[MAX_COMP_LINES];
static int   g_comp_count;
static int   g_comp_flags;
static char *g_hash_names[MAX_HASH_NAMES];
static int   g_hash_count;

// Shell上下文
struct shell_context {
    char *current_dir;                  // 当前目录
    char *home_dir;                     // 家目录
    char *user;                         // 当前用户
    int exit_code;                      // 上次退出码
    int interactive;                    // 是否交互式

    /* 位置参数与 shell 选项 */
    char *pos_args[MAX_POS_ARGS];       // $1..$N
    int   pos_count;
    char *script_name;                  // $0(脚本文件名)
    int   opt_errexit;                  // set -e    : 出错即终止
    int   opt_nounset;                  // set -u    : 未定义变量报错
    int   opt_xtrace;                   // set -x    : 执行前回显
    int   opt_pipefail;                 // set -o pipefail : 管道任一环失败即失败
    int   alias_expand;                 // 别名展开开关(默认 1)
    int   loop_depth;                   // 递归保护

    /* 控制流状态 */
    int   loop_break;                   // break 置位
    int   loop_continue;                // continue 置位
    struct {
        char *name;
        char *body;
    } funcs[MAX_FUNCS];
    int   func_count;
    
    // 历史记录
    char *history[MAX_HISTORY];
    int history_count;
    int history_pos;
    
    // 别名
    struct {
        char *name;
        char *value;
    } aliases[MAX_ALIASES];
    int alias_count;
    
    // 环境变量
    struct {
        char *name;
        char *value;
        int   attr;                     // VAR_EXPORT / VAR_READONLY / VAR_INTEGER
    } vars[MAX_VARS];
    int var_count;
    
    // 作业控制
    struct {
        uint32_t job_id;
        uint32_t task_id;
        char *cmd;
        int status;
    } jobs[MAX_ARGS];
    int job_count;
};

// 全局shell上下文

/* 会话路径由本地解析 rootfs */

// ==================== 工具函数 ====================

static inline int is_space(int c) {
    return c == ' ' || c == '\t' || c == '\n' || c == '\r' || c == '\f' || c == '\v';
}

static inline int is_digit(int c) {
    return c >= '0' && c <= '9';
}

static int simple_atoi(const char *s) {
    /* 【健壮性】原实现 `n = n*10 + digit` 没有任何上限。
       用户态输入是不可信数据：`sleep 99999999999999999999` 这类参数会让
       有符号 int 溢出 —— 那是未定义行为，编译器可以任意优化（实测 -O1 下
       会得到"负数"或"看起来随机"的值），随后被当成长度/循环次数/超时用。
       这里改成饱和处理：超过 INT_MAX 直接夹到边界，语义"很大"而不是"随机"。 */
    int n = 0, sign = 1;
    while (*s == ' ' || *s == '\t' || *s == '\n' || *s == '\r') s++;
    if (*s == '-') { sign = -1; s++; }
    else if (*s == '+') s++;
    while (*s >= '0' && *s <= '9') {
        int d = *s++ - '0';
        if (n > (2147483647 - d) / 10) { n = 2147483647; break; }   /* 饱和 */
        n = n * 10 + d;
    }
    return sign < 0 ? -n : n;
}

static char *cmd_strdup(const char *s) {
    if (!s) return NULL;
    size_t len = strlen(s) + 1;
    char *d = kmalloc(len, GFP_KERNEL);
    if (d) memcpy(d, s, len);
    return d;
}

static int starts_with(const char *str, const char *prefix) {
    return strncmp(str, prefix, strlen(prefix)) == 0;
}

static void trim_whitespace(char *str) {
    if (!str) return;
    char *s = str;
    while (is_space((unsigned char)*s)) s++;
    if (s != str) {                 /* 前导空白: 就地左移, 否则调用方看到的前导空格仍在 */
        char *d = str;
        while (*s) *d++ = *s++;
        *d = '\0';
    }
    int n = (int)strlen(str);       /* 全空白串左移后已为空, 此处 n == 0 */
    while (n > 0 && is_space((unsigned char)str[n - 1])) str[--n] = '\0';
}

// ==================== 环境变量管理 ====================

static const char *get_env(const char *name) {
    if (!name) return NULL;
    for (int i = 0; i < g_shell.var_count; i++) {
        /* 跳过空项 */
        if (g_shell.vars[i].name && strcmp(g_shell.vars[i].name, name) == 0) {
            return g_shell.vars[i].value;
        }
    }
    return NULL;
}

static void set_env(const char *name, const char *value) {
    if (!name) return;
    // 检查是否已存在
    for (int i = 0; i < g_shell.var_count; i++) {
        if (g_shell.vars[i].name && strcmp(g_shell.vars[i].name, name) == 0) {
            if (g_shell.vars[i].attr & VAR_READONLY) return;   /* 只读变量不覆盖 */
            /* 复制成功后替换旧值 */
            char *nv = cmd_strdup(value);
            if (!nv) return;
            kfree(g_shell.vars[i].value);
            g_shell.vars[i].value = nv;
            return;
        }
    }

    // 添加新变量
    if (g_shell.var_count < MAX_VARS) {
        char *nname = cmd_strdup(name);
        if (!nname) return;
        char *nval = cmd_strdup(value);
        if (!nval) { kfree(nname); return; }
        g_shell.vars[g_shell.var_count].name  = nname;
        g_shell.vars[g_shell.var_count].value = nval;
        g_shell.vars[g_shell.var_count].attr  = 0;
        g_shell.var_count++;
    } else {
        /* 表满时原先直接静默落到函数末尾 —— 典型"假成功"。
           后果具体：cd 会先 kfree(current_dir) 再 set_env("当前目录", ...)，
           这里失败则目录已改、变量没改，$当前目录 / cd - / 提示符全与真实
           状态不符，而且没有任何提示。只告警一次，避免刷屏。 */
        static int warned;
        if (!warned) {
            warned = 1;
            printf("警告: 环境变量表已满(%d 项)，新增的变量被忽略\n", MAX_VARS);
        }
    }
}

static void unset_env(const char *name) {
    if (!name || !*name) return;                 /* 防 unset_env(NULL) 直接 strcmp 崩 */
    for (int i = 0; i < g_shell.var_count; i++) {
        if (g_shell.vars[i].name && strcmp(g_shell.vars[i].name, name) == 0) {
            kfree(g_shell.vars[i].name);
            kfree(g_shell.vars[i].value);
            // 移动后面的变量
            for (int j = i; j < g_shell.var_count - 1; j++) {
                g_shell.vars[j] = g_shell.vars[j + 1];
            }
            g_shell.var_count--;
            /* 清掉移位后残留的重复槽(否则是一个悬空的别名指针) */
            g_shell.vars[g_shell.var_count].name = NULL;
            g_shell.vars[g_shell.var_count].value = NULL;
            return;
        }
    }
}

// ==================== 别名管理 ====================

static const char *get_alias(const char *name) {
    if (!name) return NULL;
    for (int i = 0; i < g_shell.alias_count; i++) {
        if (g_shell.aliases[i].name && strcmp(g_shell.aliases[i].name, name) == 0) {
            return g_shell.aliases[i].value;
        }
    }
    return NULL;
}

static void set_alias(const char *name, const char *value) {
    if (!name) return;
    for (int i = 0; i < g_shell.alias_count; i++) {
        if (g_shell.aliases[i].name && strcmp(g_shell.aliases[i].name, name) == 0) {
            char *nv = cmd_strdup(value);      /* 复制成功后替换 */
            if (!nv) return;
            kfree(g_shell.aliases[i].value);
            g_shell.aliases[i].value = nv;
            return;
        }
    }

    if (g_shell.alias_count < MAX_ALIASES) {
        char *nname = cmd_strdup(name);
        if (!nname) return;
        char *nval = cmd_strdup(value);
        if (!nval) { kfree(nname); return; }
        g_shell.aliases[g_shell.alias_count].name  = nname;
        g_shell.aliases[g_shell.alias_count].value = nval;
        g_shell.alias_count++;
    } else {
        /* 同 set_env：别名表满时静默丢弃会让 `alias x=y` 报成功却无效 */
        static int warned;
        if (!warned) {
            warned = 1;
            printf("警告: 别名表已满(%d 项)，新增的别名被忽略\n", MAX_ALIASES);
        }
    }
}

/* 历史浏览：方向键 ↑/↓ 回填 */
static void history_navigate(char *buf, int *i, int max_len, int dir) {
    /* dir: 'A' 上一条, 'B' 下一条（Home/End 已由调用方单独处理） */
    input_snap_bottom();     /* 保证输入行可见 */
    int ow = disp_cols_n(buf, *i);   /* 当前已回显的列宽(替换前取) */
    if (dir == 'A') {   /* ↑ 上一条 */
        if (g_shell.history_count == 0) return;
        if (g_shell.history_pos == 0) g_shell.history_pos = g_shell.history_count;
        if (g_shell.history_pos > 0) g_shell.history_pos--;
    } else {            /* ↓ 下一条 */
        if (g_shell.history_pos < g_shell.history_count) g_shell.history_pos++;
    }

    const char *h;
    if (g_shell.history_pos >= g_shell.history_count) {
        h = "";   /* 末尾：清空输入行 */
    } else {
        h = g_shell.history[g_shell.history_pos];
    }
    /* 跳过空槽 */
    if (!h) h = "";
    int hlen = (int)strlen(h);
    if (hlen >= max_len - 1) hlen = max_len - 2;
    memcpy(buf, h, hlen);
    buf[hlen] = '\0';
    *i = hlen;
    line_refresh(buf, hlen, hlen, ow, ow);    /* 整行重画(超宽自动窗口) */
}

// ==================== 历史记录管理 ====================

static void add_history(const char *cmd) {
    if (!cmd || !*cmd) return;

    /* 跳过空槽 */
    if (g_shell.history_count > 0) {
        const char *last = g_shell.history[g_shell.history_count - 1];
        if (last && strcmp(last, cmd) == 0) return;
    }

    /* 复制后入表 */
    char *dup = cmd_strdup(cmd);
    if (!dup) return;

    if (g_shell.history_count < MAX_HISTORY) {
        g_shell.history[g_shell.history_count++] = dup;
    } else {
        // 循环覆盖
        kfree(g_shell.history[0]);
        for (int i = 0; i < MAX_HISTORY - 1; i++) {
            g_shell.history[i] = g_shell.history[i + 1];
        }
        g_shell.history[MAX_HISTORY - 1] = dup;
        /* 同步历史下标 */
        if (g_shell.history_pos > 0) g_shell.history_pos--;
    }
}

// ==================== 路径处理 ====================

/* 读取 rootfs 数据 */
extern long sys_read(int fd, void *buf, unsigned long count);

// 会话数据（rootfs 驱动）
static char tf_home[128] = "/";
static char tf_user[32];
static char tf_system[128], tf_commands[128], tf_software[128], tf_users[128];
static char tf_desktop[64], tf_documents[64], tf_downloads[64];

static int tf_read_file(const char *path, char *buf, int cap) {
    int fd = sys_open(path, 0, 0);
    int n;
    if (fd < 0) return -1;
    n = (int)sys_read(fd, buf, (unsigned long)(cap - 1));
    sys_close(fd);
    if (n <= 0) return -1;
    buf[n] = '\0';
    return n;
}

/* 读取 /etc/paths 配置项。0 成功 / -1 缺失。 */
static int tf_cfg_get(const char *key, char *out, int cap) {
    static char cov[512];
    char *p;
    int kl = (int)strlen(key);
    if (!out || cap <= 0 || tf_read_file("/etc/paths", cov, (int)sizeof(cov)) <= 0)
        return -1;
    p = cov;
    while (*p) {
        char *e = p;
        while (*e && *e != '\n' && *e != '\r') e++;
        if (strncmp(p, key, (size_t)kl) == 0 && p[kl] == '=') {
            char *v = p + kl + 1, *ve = e;
            int n;
            while (ve > v && (ve[-1] == ' ' || ve[-1] == '\t')) ve--;
            n = (int)(ve - v);
            if (n >= cap) n = cap - 1;
            if (n < 0) n = 0;
            memcpy(out, v, (size_t)n);
            out[n] = '\0';
            return 0;
        }
        p = e;
        while (*p == '\n' || *p == '\r') p++;
    }
    return -1;
}

/* 解析 /etc/passwd 第一行 */
static void tf_load_session(void) {
    static char buf[512];
    char *p, *u, *u_end;
    if (tf_read_file("/etc/passwd", buf, (int)sizeof(buf)) > 0) {
        p = buf;
        while (*p == '\n' || *p == '\r' || *p == ' ' || *p == '\t') p++;
        u = p;
        while (*p && *p != '|' && *p != ':' && *p != '\n' && *p != '\r') p++;
        u_end = p;
        if (u_end > u && (u_end - u) < (int)sizeof(tf_user)) {
            memcpy(tf_user, u, (size_t)(u_end - u));
            tf_user[u_end - u] = '\0';
        }
        if ((*p == '|' || *p == ':') && tf_user[0]) {
            char *h = ++p;
            int n;
            while (*p && *p != '|' && *p != '\n' && *p != '\r') p++;
            n = (int)(p - h);
            if (n > 0 && n < (int)sizeof(tf_home)) {
                memcpy(tf_home, h, (size_t)n);
                tf_home[n] = '\0';
            }
        }
    }
    tf_cfg_get("system", tf_system, sizeof(tf_system));
    tf_cfg_get("commands", tf_commands, sizeof(tf_commands));
    tf_cfg_get("software", tf_software, sizeof(tf_software));
    tf_cfg_get("users", tf_users, sizeof(tf_users));
    tf_cfg_get("desktop", tf_desktop, sizeof(tf_desktop));
    tf_cfg_get("documents", tf_documents, sizeof(tf_documents));
    tf_cfg_get("downloads", tf_downloads, sizeof(tf_downloads));

    /* 写回内核 */
    sys_set_home_dir(tf_home);
    sys_set_path_dir(1, tf_system);
    sys_set_path_dir(2, tf_commands);
    sys_set_path_dir(3, tf_software);
    sys_set_path_dir(4, tf_users);
    sys_set_path_dir(6, tf_desktop);
    sys_set_path_dir(7, tf_documents);
    sys_set_path_dir(8, tf_downloads);
}

static const char *tf_home_dir(void) {
    return tf_home[0] ? tf_home : "/";
}

static const char *tf_path_dir(int which) {
    static char joined[192];
    if (which == 0) return "/";
    if (which == 5) return tf_home_dir();
    if (which >= 6 && which <= 8) {
        const char *sub = (which == 6) ? tf_desktop : (which == 7 ? tf_documents : tf_downloads);
        if (!sub[0]) return "";
        snprintf(joined, sizeof(joined), "%s/%s", tf_home_dir(), sub);
        return joined;
    }
    switch (which) {
        case 1: return tf_system;
        case 2: return tf_commands;
        case 3: return tf_software;
        case 4: return tf_users;
        default: return "";
    }
}

static void init_shell_paths(void) {
    /* 解析 rootfs 会话数据 */
    tf_load_session();
    g_shell.home_dir = cmd_strdup(tf_home_dir());
    g_shell.current_dir = cmd_strdup(g_shell.home_dir);
    g_shell.user = cmd_strdup(tf_user[0] ? tf_user : "root");
    /* 同步初始目录给内核 */
    sys_chdir(g_shell.current_dir);
    
    // 设置默认环境变量
    set_env("家目录", g_shell.home_dir);
    set_env("当前目录", g_shell.current_dir);
    set_env("用户", g_shell.user);
    set_env("路径分隔符", "/");
    
    /* 补命令表缺省的中英别名 */
    set_alias("帮助", "help");    // 中文入口
    set_alias("主题", "theme");   // 同上
    set_alias("状态", "status");  // 同上
    /* shutdown 兼容入口 */
    set_alias("shutdown", "off");
}

static char *resolve_path(const char *path) {
    static char resolved[MAX_CMD_LEN];

    if (!path || !*path) {
        return g_shell.current_dir;
    }

    /* 拼成绝对路径后规范化 */
    char raw[MAX_CMD_LEN];
    if (path[0] == '/') {
        strncpy(raw, path, MAX_CMD_LEN - 1); raw[MAX_CMD_LEN - 1] = '\0';
    } else if (strcmp(path, "~") == 0 || starts_with(path, "~/")) {
        snprintf(raw, MAX_CMD_LEN, "%s%s", g_shell.home_dir, path + 1);
    } else if (strcmp(path, ".") == 0) {
        return g_shell.current_dir;
    } else {
        snprintf(raw, MAX_CMD_LEN, "%s/%s", g_shell.current_dir, path);
    }

    /* 单遍归一化：边切分边写入 resolved，不再需要段数组。
       【稳定性·重写】原实现是 `char *seg[MAX_CMD_LEN/2]`——
       2048 个指针 = 16KB，加上 raw[4096] 共约 20KB，一次路径解析吃掉应用栈
       (64KB)的 31%；而 cd/cp/ls/find/重定向每条命令都要调它，调用链一深就是
       随机爆栈（现象：文件命令偶发 #PF 且与输入无关）。
       单遍做法顺带解决三件事：
         · 栈上只剩 raw[4096]，无段数组；
         · 不再用 strtok_r 就地写 '\0'（原始路径保持完整，溢出时可如实回退）；
         · 段数不再有上限——超出 MAX_CMD_LEN 的部分自然被长度检查挡住。 */
    int len = 0;
    const char *p = raw;
    while (*p) {
        while (*p == '/') p++;
        if (!*p) break;
        const char *s = p;
        while (*p && *p != '/') p++;
        size_t n = (size_t)(p - s);
        if (n == 1 && s[0] == '.') continue;                  /* "."  */
        if (n == 2 && s[0] == '.' && s[1] == '.') {           /* ".." 回退一段 */
            while (len > 0 && resolved[len - 1] != '/') len--;
            if (len > 0) len--;
            continue;
        }
        if (len + 1 + (int)n >= MAX_CMD_LEN) {                /* 过长：按已归一化前缀截断 */
            printf("路径过长(>%d 字节)，已截断\n", MAX_CMD_LEN - 1);
            break;
        }
        resolved[len++] = '/';                                /* 补前导 / */
        memcpy(resolved + len, s, n);
        len += (int)n;
    }
    if (len == 0) resolved[len++] = '/';          /* 规范化为根 */
    resolved[len] = '\0';

    return resolved;
}

/* 拷贝 resolve_path 结果 */
static void resolve_copy(const char *path, char *out, size_t cap) {
    snprintf(out, cap, "%s", resolve_path(path));
}

// ==================== 文件系统命令实现 ====================

/* 目录接口 */

/* 列举回调 */
static void listdir_cb(const char *name, bool is_dir, void *arg) {
    (void)arg;
    printf("  %s%s\n", name, is_dir ? "/" : "");
}

/* 空探测回调 */
static void noop_dir_cb(const char *name, bool is_dir, void *arg) {
    (void)name; (void)is_dir; (void)arg;
}

/* 目录收集 */
struct dir_items { char name[64]; int is_dir; };
struct collect_ctx { struct dir_items *items; int count; int max; int seen; };
static void collect_cb(const char *name, bool is_dir, void *arg) {
    struct collect_ctx *c = (struct collect_ctx *)arg;
    if (!name || !*name) return;
    if (strcmp(name, ".") == 0 || strcmp(name, "..") == 0) return;
    c->seen++;                              /* 统计真实条目数, 用于发现截断 */
    if (c->count >= c->max) return;
    snprintf(c->items[c->count].name, sizeof(c->items[0].name), "%s", name);
    c->items[c->count].is_dir = is_dir;
    c->count++;
}
static int dir_collect(const char *path, struct dir_items *items, int max) {
    struct collect_ctx c = { items, 0, max, 0 };
    if (sys_listdir(path, collect_cb, &c) != 0) return -1;
    if (c.seen > c.max) {                   /* 不再静默丢条目 */
        static int warned = 0;
        if (!warned) {
            warned = 1;
            printf("提示: 目录条目超过单次上限(%d), 部分条目未显示\n", max);
        }
    }
    return c.count;
}

// 列举 - ls
/* 列举目录，失败则报告 */
static int cmd_list(int argc, char **argv) {
    const char *path = (argc > 1) ? argv[1] : g_shell.current_dir;
    char *resolved = resolve_path(path);
    
    printf("目录: %s\n", resolved);
    printf("\n");
    
    if (sys_listdir(resolved, listdir_cb, NULL) == 0) {
        return 0;
    }
    
    /* 路径不存在 */
    printf("目录不存在: %s\n", resolved);
    return -1;
}

// 切换目录 - cd
static int cmd_change_dir(int argc, char **argv) {
    const char *target;
    char *dup;
    char *last;

    if (argc < 2) {
        /* 回家目录 */
        kfree(g_shell.current_dir);
        g_shell.current_dir = cmd_strdup(g_shell.home_dir);
        set_env("当前目录", g_shell.current_dir);
        return 0;
    }

    target = argv[1];
    if (strcmp(target, "-") == 0) {
        /* 回到上次目录 */
        const char *old = get_env("上次目录");
        if (!old || !*old) old = g_shell.home_dir;
        kfree(g_shell.current_dir);
        g_shell.current_dir = cmd_strdup(old);
        set_env("当前目录", g_shell.current_dir);
        printf("%s\n", g_shell.current_dir);
        return 0;
    }
    if (strcmp(target, "~") == 0) {
        /* 回家目录 */
        kfree(g_shell.current_dir);
        g_shell.current_dir = cmd_strdup(g_shell.home_dir);
        set_env("当前目录", g_shell.current_dir);
        return 0;
    }
    if (strcmp(target, "..") == 0) {
        /* 返回上级目录 */
        dup = cmd_strdup(g_shell.current_dir);
        if (!dup) return 1;
        last = strrchr(dup, '/');
        if (last && last != dup) {
            *last = '\0';
            set_env("上次目录", g_shell.current_dir);
            kfree(g_shell.current_dir);
            g_shell.current_dir = dup;
            set_env("当前目录", g_shell.current_dir);
            return 0;
        }
        /* 已在根: 退到 / */
        kfree(dup);
        kfree(g_shell.current_dir);
        g_shell.current_dir = cmd_strdup("/");
        set_env("当前目录", g_shell.current_dir);
        return 0;
    }
    if (strcmp(target, ".") == 0) {
        /* 当前目录 */
        return 0;
    }

    /* 解析并验证目标目录。
       注意: resolve_path("") 直接返回 g_shell.current_dir 本体,
       若先 kfree 再 cmd_strdup(resolved) 就是 use-after-free —— 必须先快照。 */
    char *resolved = resolve_path(target);
    char keep[512];
    snprintf(keep, sizeof(keep), "%s", resolved);
    int exists = (sys_listdir(keep, noop_dir_cb, NULL) == 0);
    if (!exists) {
        printf("cd: 目录不存在: %s\n", keep);
        return 1;
    }
    set_env("上次目录", g_shell.current_dir);
    kfree(g_shell.current_dir);
    g_shell.current_dir = cmd_strdup(keep);
    set_env("当前目录", g_shell.current_dir);

    return 0;
}

// 显示路径 - pwd
static int cmd_print_dir(int argc, char **argv) {
    (void)argc;
    (void)argv;
    printf("%s\n", g_shell.current_dir);
    return 0;
}

/* "返回" 独立实现 */
static int cmd_back_dir(int argc, char **argv) {
    (void)argc; (void)argv;
    char *dup = cmd_strdup(g_shell.current_dir);
    if (!dup) return 1;
    char *last_slash = strrchr(dup, '/');
    set_env("上次目录", g_shell.current_dir);   /* 供 cd - 返回上一层原来的位置 */
    if (last_slash && last_slash != dup) {
        *last_slash = '\0';
        kfree(g_shell.current_dir);
        g_shell.current_dir = dup;
        set_env("当前目录", g_shell.current_dir);
    } else {
        /* 回到根目录 */
        kfree(dup);
        char *root = cmd_strdup("/");
        if (!root) return 1;
        kfree(g_shell.current_dir);
        g_shell.current_dir = root;
        set_env("当前目录", g_shell.current_dir);
    }
    return 0;
}

// 创建目录 - mkdir
/* 创建目录 */
static int cmd_make_dir(int argc, char **argv) {
    if (argc < 2) {
        printf("错误: 缺少目录名\n");
        return 1;
    }
    
    for (int i = 1; i < argc; i++) {
        char *resolved = resolve_path(argv[i]);
        int rc = sys_mkdir(resolved);
        if (rc == 0) {
            printf("已创建目录: %s\n", resolved);
        } else if (rc == -2) {
            printf("错误: 目录已存在: %s\n", resolved);
        } else {
            printf("错误: 创建目录失败: %s\n", resolved);
        }
    }
    
    return 0;
}

// 删除 - rm
/* 删除文件或目录 */
static int cmd_remove(int argc, char **argv) {
    if (argc < 2) {
        printf("错误: 缺少文件名\n");
        return 1;
    }
    
    int recursive = 0;
    int force = 0;
    int start = 1;
    
    // 解析选项
    while (start < argc && argv[start][0] == '-') {
        if (strchr(argv[start], 'r')) recursive = 1;
        if (strchr(argv[start], 'f')) force = 1;
        start++;
    }
    
    int rc = 0;
    for (int i = start; i < argc; i++) {
        char pbuf[512];
        resolve_copy(argv[i], pbuf, sizeof(pbuf));
        if (sys_unlink(pbuf) == 0) {
            printf("已删除: %s\n", pbuf);
            continue;
        }
        if (recursive) {
            if (sys_rmdir(pbuf) == 0) {
                printf("已删除目录(递归): %s\n", pbuf);
                continue;
            }
        }
        if (!force) {
            printf("rm: 无法删除: %s (目录需 -r)\n", pbuf);
            rc = 1;
        }
    }
    
    return rc;
}

/* 全量写: 处理部分写入, 失败返回 -1 */
static ssize_t write_all(int fd, const void *buf, size_t n) {
    size_t off = 0;
    while (off < n) {
        ssize_t w = sys_write(fd, (const char *)buf + off, n - off);
        if (w <= 0) return -1;
        off += (size_t)w;
    }
    return (ssize_t)off;
}

/* 目标是否是已存在目录；是则按"复制到目录里"补上源文件名 */
static int path_is_dir(const char *p) {
    return sys_listdir(p, noop_dir_cb, NULL) == 0;
}
static void dst_into_dir(char *dst, int cap, const char *src) {
    const char *b = strrchr(src, '/');
    b = b ? b + 1 : src;
    char tmp[512];
    snprintf(tmp, sizeof(tmp), "%s/%s", dst, b);
    snprintf(dst, (size_t)cap, "%s", tmp);
}

// 复制 - cp
/* 复制文件 */
static int cmd_copy(int argc, char **argv) {
    if (argc < 3) {
        printf("错误: 用法: 复制 <源> <目标>\n");
        return 1;
    }
    
    char src_buf[512], dst_buf[512];
    resolve_copy(argv[1], src_buf, sizeof(src_buf));
    resolve_copy(argv[2], dst_buf, sizeof(dst_buf));
    if (path_is_dir(dst_buf)) dst_into_dir(dst_buf, (int)sizeof(dst_buf), src_buf);
    if (path_is_dir(src_buf)) { printf("cp: 暂不支持复制目录: %s\n", src_buf); return 1; }
    /* 自复制: 目标先以 O_TRUNC 打开会把源清空, 再读就得到 0 字节 → 文件被毁 */
    if (strcmp(src_buf, dst_buf) == 0) {
        printf("cp: 源与目标相同: %s\n", src_buf);
        return 1;
    }

    int in = sys_open(src_buf, 0, 0);
    if (in < 0) { printf("cp: 无法打开源: %s\n", src_buf); return 1; }
    int out = sys_open(dst_buf, 0x41 | 0x200, 0644);   /* O_WRONLY|O_CREAT|O_TRUNC */
    if (out < 0) {
        sys_create_file(dst_buf);
        out = sys_open(dst_buf, 0x241, 0644);
    }
    if (out < 0) { printf("cp: 无法创建目标: %s\n", dst_buf); sys_close(in); return 1; }
    static char cpbuf[1024];
    long n, total = 0;
    int werr = 0;
    while ((n = sys_read(in, cpbuf, sizeof(cpbuf))) > 0) {
        if (write_all(out, cpbuf, (size_t)n) != n) { werr = 1; break; }   /* 部分写/磁盘满 */
        total += n;
    }
    sys_close(in);
    sys_close(out);
    if (werr) { printf("cp: 写入失败(磁盘已满?): %s\n", dst_buf); return 1; }
    printf("复制完成: %s -> %s (%ld 字节)\n", src_buf, dst_buf, total);
    return 0;
}

// 移动 - mv
/* 移动文件 */
static int cmd_move(int argc, char **argv) {
    if (argc < 3) {
        printf("错误: 用法: 移动 <源> <目标>\n");
        return 1;
    }
    
    char src_buf[512], dst_buf[512];
    resolve_copy(argv[1], src_buf, sizeof(src_buf));
    resolve_copy(argv[2], dst_buf, sizeof(dst_buf));
    if (path_is_dir(dst_buf)) dst_into_dir(dst_buf, (int)sizeof(dst_buf), src_buf);
    if (path_is_dir(src_buf)) { printf("mv: 暂不支持移动目录: %s\n", src_buf); return 1; }
    /* 自移动: 先按 O_TRUNC 复写同文件(内容清空) 再 unlink 源 → 文件彻底消失 */
    if (strcmp(src_buf, dst_buf) == 0) {
        printf("mv: 源与目标相同: %s\n", src_buf);
        return 1;
    }

    int in = sys_open(src_buf, 0, 0);
    if (in < 0) { printf("mv: 无法打开源: %s\n", src_buf); return 1; }
    int out = sys_open(dst_buf, 0x41 | 0x200, 0644);   /* O_TRUNC 覆盖 */
    if (out < 0) {
        sys_create_file(dst_buf);
        out = sys_open(dst_buf, 0x41 | 0x200, 0644);
    }
    if (out < 0) { printf("mv: 无法创建目标: %s\n", dst_buf); sys_close(in); return 1; }
    static char mvbuf[1024];
    long n;
    int werr = 0;
    while ((n = sys_read(in, mvbuf, sizeof(mvbuf))) > 0) {
        if (write_all(out, mvbuf, (size_t)n) != n) { werr = 1; break; }
    }
    sys_close(in);
    sys_close(out);
    if (werr) { printf("mv: 写入失败(磁盘已满?), 源文件保留: %s\n", src_buf); return 1; }
    if (sys_unlink(src_buf) == 0) {
        printf("移动完成: %s -> %s\n", src_buf, dst_buf);
    } else {
        printf("已复制到 %s, 但删除源失败: %s\n", dst_buf, src_buf);
    }
    return 0;
}

/* 重命名 */
static int cmd_rename(int argc, char **argv) {

    if (argc < 3) {

        printf("错误: 用法: 重命名 <旧名> <新名>\n");

        return 1;

    }

    return cmd_move(argc, argv);

}


// 查看 - cat
/* 查看文件内容 */
extern long sys_read(int fd, void *buf, unsigned long count);
static int cmd_cat(int argc, char **argv) {
    /* 分块读取并输出 */
    static char buf[2048];
    if (argc < 2) {
        long n;
        while ((n = sys_read(0, buf, sizeof(buf))) > 0) tty_outn(buf, (int)n);
        return 0;
    }
    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "-") == 0) {
            long n;
            while ((n = sys_read(0, buf, sizeof(buf))) > 0) tty_outn(buf, (int)n);
            continue;
        }
        char *resolved = resolve_path(argv[i]);
        int fd = sys_open(resolved, 0, 0);
        if (fd < 0) {
            printf("cat: 无法打开: %s\n", resolved);
            continue;
        }
        long n;
        while ((n = sys_read(fd, buf, sizeof(buf))) > 0) tty_outn(buf, (int)n);
        sys_close(fd);
    }
    return 0;
}

// head / tail 流式读取
static int head_stream(int fd, long n) {
    char buf[1024];
    char line[1024];
    int li = 0, done = 0, over = 0, cut = 0;
    long lines = 0, r;
    while (!done && (r = sys_read(fd, buf, sizeof(buf))) > 0) {
        for (long i = 0; i < r; i++) {
            char c = buf[i];
            if (c == '\n') {
                if (over) { cut = 1; over = 0; }
                line[li] = '\0';
                printf("%s\n", line);
                li = 0;
                if (++lines >= n) { done = 1; break; }
            } else if (li < 1023) {
                line[li++] = c;
            } else {
                over = 1;                        /* 余部丢弃, 不拆成新行 */
            }
        }
    }
    if (!done && li > 0) {
        if (over) cut = 1;
        line[li] = '\0'; printf("%s\n", line);
    }
    if (cut) err_puts("提示: 有超长行, head 仅取前 1023 字节\n");
    return 0;
}
static int tail_stream(int fd, long n) {
    static char ring[32][1024];
    if (n < 1) n = 1;
    if (n > 32) n = 32;
    int cnt = 0, idx = 0, li = 0, over = 0, cut = 0;
    char line[1024];
    char buf[1024];
    long r;
    while ((r = sys_read(fd, buf, sizeof(buf))) > 0) {
        for (long i = 0; i < r; i++) {
            char c = buf[i];
            if (c == '\n') {
                if (over) { cut = 1; over = 0; }
                line[li] = '\0';
                snprintf(ring[idx], 1024, "%s", line);
                idx = (int)((idx + 1) % n);
                if (cnt < n) cnt++;
                li = 0;
            } else if (li < 1023) {
                line[li++] = c;
            } else {
                over = 1;                        /* 余部丢弃, 不拆成新行 */
            }
        }
    }
    if (li > 0) {
        if (over) cut = 1;
        line[li] = '\0';
        snprintf(ring[idx], 1024, "%s", line);
        idx = (int)((idx + 1) % n);
        if (cnt < n) cnt++;
    }
    if (cut) err_puts("提示: 有超长行, tail 仅取前 1023 字节\n");
    int start = (cnt < n) ? 0 : idx;
    for (int i = 0; i < cnt; i++) {
        printf("%s\n", ring[(start + i) % (int)n]);
    }
    return 0;
}
/* 解析行数参数，返回首个文件参数下标 */
static int ht_parse_args(int argc, char **argv, long *pn) {
    long n = 10;
    int start = 1;
    if (start < argc && argv[start][0] == '-' && argv[start][1]) {
        if (strcmp(argv[start], "-n") == 0 && start + 1 < argc) {
            n = 0;
            for (const char *pc = argv[start + 1]; *pc >= '0' && *pc <= '9'; pc++)
                n = n * 10 + (*pc - '0');
            start += 2;
        } else if (argv[start][1] >= '0' && argv[start][1] <= '9') {
            n = 0;
            for (const char *pc = argv[start] + 1; *pc >= '0' && *pc <= '9'; pc++)
                n = n * 10 + (*pc - '0');
            start++;
        }
    }
    if (n < 1) n = 1;
    *pn = n;
    return start;
}
// 头部 - head
static int cmd_head(int argc, char **argv) {
    long n;
    int start = ht_parse_args(argc, argv, &n);
    if (start >= argc) { head_stream(0, n); return 0; }   /* 无文件 → stdin */
    for (int i = start; i < argc; i++) {
        char pbuf[512];
        resolve_copy(argv[i], pbuf, sizeof(pbuf));
        int fd = sys_open(pbuf, 0, 0);
        if (fd < 0) { printf("head: 无法打开: %s\n", pbuf); continue; }
        head_stream(fd, n);
        sys_close(fd);
    }
    return 0;
}
// 尾部 - tail
static int cmd_tail(int argc, char **argv) {
    long n;
    int start = ht_parse_args(argc, argv, &n);
    if (start >= argc) { tail_stream(0, n); return 0; }
    for (int i = start; i < argc; i++) {
        char pbuf[512];
        resolve_copy(argv[i], pbuf, sizeof(pbuf));
        int fd = sys_open(pbuf, 0, 0);
        if (fd < 0) { printf("tail: 无法打开: %s\n", pbuf); continue; }
        tail_stream(fd, n);
        sys_close(fd);
    }
    return 0;
}

// 查找 - find
/* 递归查找 */
static int find_walk(const char *path, const char *name, int depth, int *found) {
    struct dir_items items[64];
    int n = dir_collect(path, items, 64);
    if (n < 0) return 0;
    for (int i = 0; i < n; i++) {
        if (!name || strstr(items[i].name, name)) {
            printf("%s/%s%s\n", path, items[i].name, items[i].is_dir ? "/" : "");
            (*found)++;
        }
        if (items[i].is_dir && depth < 8) {
            char sub[512];
            snprintf(sub, sizeof(sub), "%s/%s", path, items[i].name);
            find_walk(sub, name, depth + 1, found);
        }
    }
    return 0;
}
static int cmd_find(int argc, char **argv) {
    const char *path = (argc > 1) ? argv[1] : g_shell.current_dir;
    const char *name = NULL;
    
    // 解析选项
    for (int i = 2; i < argc; i++) {
        if (strcmp(argv[i], "-name") == 0 && i + 1 < argc) {
            name = argv[++i];
        }
    }
    
    char root[512];
    resolve_copy(path, root, sizeof(root));
    printf("在 %s 中查找", root);
    if (name) printf(" (名称: %s)", name);
    printf(":\n");
    int found = 0;
    find_walk(root, name, 0, &found);
    printf("共 %d 项\n", found);
    
    return 0;
}

// 搜索 - grep
/* 逐行匹配子串 */
extern long sys_read(int fd, void *buf, unsigned long count);
/* grep 流匹配：-i -v -n */
static void grep_lower(const char *in, char *out, int out_max) {
    int i = 0;
    for (; in[i] && i < out_max - 1; i++) {
        char c = in[i];
        out[i] = (c >= 'A' && c <= 'Z') ? (char)(c - 'A' + 'a') : c;
    }
    out[i] = '\0';
}
static void grep_stream(const char *pattern, int fd, int icase, int invert, int show_no) {
    static char buf[1024];
    static char line[1024];
    static char lp[1024];
    static char ll[1024];
    int li = 0;
    long lineno = 0;
    long n;
    if (icase) grep_lower(pattern, lp, sizeof(lp));
    while ((n = sys_read(fd, buf, sizeof(buf))) > 0) {
        for (long i = 0; i < n; i++) {
            char c = buf[i];
            if (c == '\n') {
                line[li] = '\0';
                li = 0;
                lineno++;
                int match;
                if (icase) {
                    grep_lower(line, ll, sizeof(ll));
                    match = strstr(ll, lp) != NULL;
                } else {
                    match = strstr(line, pattern) != NULL;
                }
                if (invert) match = !match;
                if (match) {
                    if (show_no) printf("%ld:%s\n", lineno, line);
                    else printf("%s\n", line);
                }
            } else if (li < (int)sizeof(line) - 1) {
                line[li++] = c;
            }
        }
    }
    if (li > 0) {
        line[li] = '\0';
        lineno++;
        int match;
        if (icase) {
            grep_lower(line, ll, sizeof(ll));
            match = strstr(ll, lp) != NULL;
        } else {
            match = strstr(line, pattern) != NULL;
        }
        if (invert) match = !match;
        if (match) {
            if (show_no) printf("%ld:%s\n", lineno, line);
            else printf("%s\n", line);
        }
    }
}
static int cmd_grep(int argc, char **argv) {
    if (argc < 2) {
        printf("grep: 缺少搜索模式\n");
        return 1;
    }
    int icase = 0, invert = 0, show_no = 0;
    int start = 1;
    while (start < argc && argv[start][0] == '-' && argv[start][1]) {
        if (strchr(argv[start], 'i')) icase = 1;
        if (strchr(argv[start], 'v')) invert = 1;
        if (strchr(argv[start], 'n')) show_no = 1;
        start++;
    }
    if (start >= argc) {
        printf("grep: 缺少搜索模式\n");
        return 1;
    }
    const char *pattern = argv[start++];
    if (start >= argc) {             /* 读取标准输入 */
        grep_stream(pattern, 0, icase, invert, show_no);
        return 0;
    }
    for (int i = start; i < argc; i++) {
        char pbuf[512];
        resolve_copy(argv[i], pbuf, sizeof(pbuf));
        int fd = sys_open(pbuf, 0, 0);
        if (fd < 0) {
            printf("grep: 无法打开: %s\n", pbuf);
            continue;
        }
        grep_stream(pattern, fd, icase, invert, show_no);
        sys_close(fd);
    }
    return 0;
}

// 创建文件 - touch
/* 创建文件 */
static int cmd_touch(int argc, char **argv) {
    if (argc < 2) {
        printf("错误: 缺少文件名\n");
        return 1;
    }
    
    int rc = 0;
    for (int i = 1; i < argc; i++) {
        char pbuf[512];
        resolve_copy(argv[i], pbuf, sizeof(pbuf));
        int r = sys_create_file(pbuf);
        if (r == 0) {
            printf("已创建: %s\n", pbuf);
        } else if (r == -2) {
            printf("已存在: %s\n", pbuf);
        } else {
            printf("touch: 无法创建: %s\n", pbuf);
            rc = 1;
        }
    }
    
    return rc;
}

// ==================== 系统信息命令实现 ====================

// 输出 - echo
static int cmd_echo(int argc, char **argv) {
    int no_nl = 0, esc = 0;
    int i = 1;
    while (i < argc && argv[i][0] == '-' && argv[i][1]) {
        const char *a = argv[i];
        int ok = 1;
        for (int k = 1; a[k]; k++)
            if (a[k] != 'n' && a[k] != 'e' && a[k] != 'E') { ok = 0; break; }
        if (!ok) break;
        for (int k = 1; a[k]; k++) {
            if (a[k] == 'n') no_nl = 1;
            else if (a[k] == 'e') esc = 1;
            else if (a[k] == 'E') esc = 0;
        }
        i++;
    }
    char out[TTY_OUT_CHUNK + 1];
    int on = 0, stop = 0;
    for (; i < argc && !stop; i++) {
        const char *s = argv[i];
        int k = 0;
        while (s[k] && !stop) {
            char ch = s[k];
            if (esc && ch == '\\') {
                char e;
                int used = esc_one(s + k + 1, &e);
                if (used < 0) { stop = 1; break; }
                if (used == 0) { ch = '\\'; k++; }
                else { ch = e; k += 1 + used; }
            } else {
                k++;
            }
            if (ch) {
                out[on++] = ch;
                if (on >= TTY_OUT_CHUNK) { tty_outn(out, on); on = 0; }
            }
        }
        if (i + 1 < argc && !stop && on < TTY_OUT_CHUNK) out[on++] = ' ';
        if (on >= TTY_OUT_CHUNK) { tty_outn(out, on); on = 0; }
    }
    if (on) tty_outn(out, on);
    if (!no_nl && !stop) tty_out("\n");
    return 0;
}

// 清屏 - clear
static int cmd_clear(int argc, char **argv) {
    (void)argc;
    (void)argv;
    /* 调用内核清屏 */
    fbcon_clear();
    shell_decor_mark_dirty();        /* 清屏连装饰一起清掉, 下个提示符必须重画 */
    return 0;
}

// 分辨率 - res
/* 调整显示分辨率：res [序号 | 宽 高 | 宽x高] */
static int cmd_res(int argc, char **argv) {
    uint32_t cw = 0, ch = 0, pitch = 0;
    uint32_t *virt = NULL;
    int total = fbcon_res_count();

    if (argc == 1) {
        if (fbcon_get_fb_info(&cw, &ch, &pitch, &virt) != 0 || cw == 0 || ch == 0) {
            printf("无法获取当前帧缓冲信息\n");
            return 1;
        }
        printf("可选分辨率(序号从低到高, 共 %d 项):\n", total);
        int found_cur = 0;
        for (int i = 1; i <= total; i++) {
            int w = 0, h = 0;
            if (!fbcon_res_get(i, &w, &h)) continue;
            if (w == (int)cw && h == (int)ch) found_cur = 1;
            printf("  %2d. %d x %d%s\n", i, w, h,
                   (w == (int)cw && h == (int)ch) ? "   <= 当前" : "");
        }
        printf("当前: %ux%u  文本区 %dx%d\n", cw, ch, fbcon_get_cols(), fbcon_get_rows());
        if (!found_cur)
            printf("当前 %ux%u 不在档位表内, res next 进入循环, 或 res %u %u 原样保留\n",
                   cw, ch, cw, ch);
        printf("用法: res <序号> | res next   例: res 8 / res 1280 720\n");
        return 0;
    }

    int nw = 0, nh = 0;

    /* res next：按档位表循环切到下一档（顶栏"分辨率"入口） */
    if (argc == 2 && argv[1][0] == 'n' && argv[1][1] == 'e' &&
        argv[1][2] == 'x' && argv[1][3] == 't' && argv[1][4] == '\0') {
        uint32_t cw2 = 0, ch2 = 0;
        if (fbcon_get_fb_info(&cw2, &ch2, NULL, NULL) != 0) {
            printf("无法获取当前分辨率\n");
            return 1;
        }
        int idx = 0;
        for (int i = 1; i <= total; i++) {
            int w = 0, h = 0;
            if (!fbcon_res_get(i, &w, &h)) continue;
            /* 取第一个严格大于当前的档；都不大于则回到第 1 档 */
            if (w > (int)cw2 || (w == (int)cw2 && h > (int)ch2)) { idx = i; break; }
        }
        if (idx == 0) idx = 1;
        if (!fbcon_res_get(idx, &nw, &nh)) {
            printf("取第 %d 档失败\n", idx);
            return 1;
        }
        goto apply_res;
    }

    if (argc == 2) {
        /* 判断是否为序号 */
        int only_digits = 1;
        for (const char *p = argv[1]; *p; p++)
            if (*p < '0' || *p > '9') { only_digits = 0; break; }

        if (only_digits) {
            int idx = simple_atoi(argv[1]);
            if (idx < 1 || idx > total) {
                printf("序号超出范围: %d (可用 1..%d, 用 res 查看清单)\n", idx, total);
                return 1;
            }
            if (!fbcon_res_get(idx, &nw, &nh)) {
                printf("取第 %d 档失败\n", idx);
                return 1;
            }
        } else {
            /* 紧凑写法 1280x720 */
            char tmp[32];
            strncpy(tmp, argv[1], sizeof(tmp) - 1);
            tmp[sizeof(tmp) - 1] = '\0';
            char *sep = strchr(tmp, 'x');
            if (!sep) sep = strchr(tmp, 'X');
            if (!sep) {
                printf("格式错误: %s (应如 res 8 / res 1280 720 / res 1280x720)\n", tmp);
                return 1;
            }
            *sep = '\0';
            nw = simple_atoi(tmp);
            nh = simple_atoi(sep + 1);
        }
    } else {
        nw = simple_atoi(argv[1]);
        nh = simple_atoi(argv[2]);
    }

apply_res:
    if (nw <= 0 || nh <= 0) {
        printf("参数无效: %dx%d\n", nw, nh);
        return 1;
    }

    int rc = fbcon_set_resolution(nw, nh);
    if (rc != 0) {
        const char *why = "未知原因";
        if (rc == -1)      why = "帧缓冲未就绪";
        else if (rc == -2) why = "参数越界(允许 640..3840 x 480..2160)";
        else if (rc == -3) why = "本机显卡无 DISPI/SVGA 通道, 不支持运行期改模式";
        else if (rc == -4) why = "显存不足，该档位超出可用显存";
        else if (rc == -5) why = "硬件拒绝了该模式(分辨率/时序不支持)";
        if (rc == -3 || rc == -4 || rc == -5 || rc == -1 || rc == -2)
            printf("切换失败: %s\n", why);
        else
            printf("切换失败: %s (rc=%d)\n", why, rc);
        return 1;
    }
    if (fbcon_get_fb_info(&cw, &ch, &pitch, &virt) == 0)
        printf("分辨率已切换为 %ux%u  文本区 %dx%d\n", cw, ch, fbcon_get_cols(), fbcon_get_rows());
    else
        printf("分辨率已切换为 %dx%d\n", nw, nh);
    shell_decor_mark_dirty();        /* 分辨率变了, 装饰几何全部失效 */
    return 0;
}

// 显示缩放 - zoom
// 显示缩放：zoom [序号 | 百分比]
static int cmd_zoom(int argc, char **argv) {
    int total = fbcon_zoom_count();
    int cur = 0;
    fbcon_get_zoom(&cur);

    if (argc == 1) {
        int cw = 0, ch = 0;
        fbcon_get_cell_size(&cw, &ch);
        printf("可选缩放档位(共 %d 项):\n", total);
        for (int i = 1; i <= total; i++) {
            int pct = 0;
            if (!fbcon_zoom_get(i, &pct)) continue;
            printf("  %2d. %d%%%s\n", i, pct, (pct == cur) ? "   <= 当前" : "");
        }
        printf("当前: %d%%  字符格 %dx%d  文本区 %dx%d\n",
               cur, cw, ch, fbcon_get_cols(), fbcon_get_rows());
        printf("用法: zoom <序号>   例: zoom 3 (=150%%)\n");
        return 0;
    }

    /* zoom next：按档位表循环切到下一档（顶栏"缩放"入口） */
    if (argc >= 2 && argv[1][0] == 'n' && argv[1][1] == 'e' &&
        argv[1][2] == 'x' && argv[1][3] == 't' && argv[1][4] == '\0') {
        int idx = 0;
        for (int i = 1; i <= total; i++) {
            int p = 0;
            if (fbcon_zoom_get(i, &p) && p == cur) { idx = i; break; }
        }
        int next = (idx >= total) ? 1 : idx + 1;
        int pct = 0;
        if (!fbcon_zoom_get(next, &pct)) {
            printf("取第 %d 档失败\n", next);
            return 1;
        }
        int rc = fbcon_set_zoom(pct);
        if (rc != 0) {
            const char *why = "未知原因";
            if (rc == -1)      why = "帧缓冲未就绪";
            else if (rc == -2) why = "参数越界(允许 50..400)";
            printf("缩放失败: %s\n", why);
            return 1;
        }
        int cw = 0, ch = 0;
        fbcon_get_zoom(&cur);
        fbcon_get_cell_size(&cw, &ch);
        printf("缩放已设为 %d%%  字符格 %dx%d  文本区 %dx%d\n",
               cur, cw, ch, fbcon_get_cols(), fbcon_get_rows());
        shell_decor_mark_dirty();
        return 0;
    }

    /* 去掉百分号 */
    char buf[32];
    strncpy(buf, argv[1], sizeof(buf) - 1);
    buf[sizeof(buf) - 1] = '\0';
    int len = 0;
    while (buf[len]) len++;
    if (len > 0 && buf[len - 1] == '%') buf[len - 1] = '\0';

    int only_digits = (buf[0] != '\0');
    for (const char *p = buf; *p; p++)
        if (*p < '0' || *p > '9') { only_digits = 0; break; }
    if (!only_digits) {
        printf("格式错误: %s (应如 zoom 3 / zoom 150 / zoom 150%%)\n", argv[1]);
        return 1;
    }

    int v = simple_atoi(buf);
    int pct = 0;
    if (v >= 1 && v <= total) {
        if (!fbcon_zoom_get(v, &pct)) {
            printf("取第 %d 档失败\n", v);
            return 1;
        }
    } else {
        pct = v;   /* 按百分比处理 */
    }

    int rc = fbcon_set_zoom(pct);
    if (rc != 0) {
        const char *why = "未知原因";
        if (rc == -1)      why = "帧缓冲未就绪";
        else if (rc == -2) why = "参数越界(允许 50..400)";
        printf("缩放失败: %s\n", why);
        return 1;
    }

    int cw = 0, ch = 0;
    fbcon_get_zoom(&cur);
    fbcon_get_cell_size(&cw, &ch);
    printf("缩放已设为 %d%%  字符格 %dx%d  文本区 %dx%d\n",
           cur, cw, ch, fbcon_get_cols(), fbcon_get_rows());
    shell_decor_mark_dirty();        /* 字符格尺寸变了, 装饰几何全部失效 */
    return 0;
}

// 日期 - date
/* 读取内核时间 */
static int cmd_date(int argc, char **argv) {
    (void)argc;
    (void)argv;
    int y = 0, mo = 0, d = 0, h = 0, mi = 0, s = 0;
    time_get_date(&y, &mo, &d);
    time_get_now(&h, &mi, &s);
    printf("%04d-%02d-%02d %02d:%02d:%02d\n", y, mo, d, h, mi, s);
    return 0;
}

// 我是谁 - whoami
static int cmd_whoami(int argc, char **argv) {
    (void)argc;
    (void)argv;
    printf("%s\n", g_shell.user);
    return 0;
}

// 主机名 - hostname
static int cmd_hostname(int argc, char **argv) {
    (void)argc;
    (void)argv;
    printf("AuraOS主机\n");
    return 0;
}

// 系统信息 - uname
/* 系统信息 */
static int cmd_uname(int argc, char **argv) {
    (void)argc;
    (void)argv;
    printf("系统: AuraOS (AuraOS)\n");
    printf("架构: x86_64\n");
    printf("终端: v%s\n", TERM_VERSION);
    printf("内核版本: (内核未导出版本标识)\n");
    return 0;
}

// 版本 - version
/* 版本号 */
static int cmd_version(int argc, char **argv) {
    (void)argc;
    (void)argv;
    printf("Aura终端tty(命令解释器) v%s\n", TERM_VERSION);
    printf("编译时间: %s %s\n", __DATE__, __TIME__);
    printf("内核版本: 不由终端声明(内核未导出版本符号)\n");
    return 0;
}

/* 主题命令：切换前景色 */
static const char *theme_names[16] = {
    "黑", "蓝", "绿", "青", "红", "紫", "棕", "灰",
    "深灰", "亮蓝", "亮绿", "亮青", "亮红", "亮紫", "黄", "白"
};

static int cmd_theme(int argc, char **argv) {
    if (argc < 2) {
        printf("用法: 主题 <颜色编号>\n");
        printf("颜色表 (0-15):\n");
        for (int i = 0; i < 16; i += 4) {
            printf("  %2d=%s    %2d=%s    %2d=%s    %2d=%s\n",
                   i,     theme_names[i],
                   i + 1, theme_names[i + 1],
                   i + 2, theme_names[i + 2],
                   i + 3, theme_names[i + 3]);
        }
        printf("示例: 主题 10  (亮绿 Matrix) / 主题 15  (白) / 主题 12  (红)\n");
        return 0;
    }
    int idx = simple_atoi(argv[1]);
    if (idx >= 0 && idx < 16) {
        extern void shell_draw_decor(void);
        fbcon_set_fg(idx);                 /* 正文/输入文字颜色 */
        /* 框线、分隔线、顶栏白字同步改成同一颜色(不再固定白) */
        g_frame_auto = 0;
        g_frame_rgb  = g_pal16[idx];
        shell_draw_decor();                /* 立即重画装饰, 不用等下次提示符 */
        printf("主题已切换: %s (%d), 外框/白字同步\n", theme_names[idx], idx);
    } else {
        printf("错误: 无效颜色 %s (0-15)\n", argv[1]);
    }
    return 0;
}

/* ============ 壁纸开关 (wp [1|2|off]) ============
   作用于终端 tty 的背景壁纸。开机默认关闭；内核对每张壁纸只做"登记"，
   切换只是换指针，不重新加载数据。无参数 = 循环切换，给顶栏"背景:wp"用。 */
static void wp_redraw_all(void) {
    extern void shell_draw_decor(void);
    /* 整屏重铺会盖掉应用自己画的面板，按顺序全部重画 */
    shell_draw_decor();
    shell_draw_perf();
    shell_draw_cmd_help();
    shell_preview_tick(1);
}
static int cmd_wp(int argc, char **argv) {
    extern int  fbcon_wallpaper_select(int 槽);
    extern int  fbcon_wallpaper_current(void);
    extern int  fbcon_wallpaper_count(void);

    int 总数 = fbcon_wallpaper_count();
    int 当前 = fbcon_wallpaper_current();

    if (argc < 2) {
        /* 循环: 0 → 1 → ... → 总数 → 0 */
        int 下一个 = 当前 + 1;
        if (下一个 > 总数) 下一个 = 0;
        fbcon_wallpaper_select(下一个);
        wp_redraw_all();
        printf("壁纸: %s (共 %d 张)\n", 下一个 ? "已切换" : "已关闭", 总数);
        return 0;
    }
    const char *a = argv[1];
    if ((a[0] == 'o' && (a[1] == 'f' || a[1] == 'F')) || (a[0] == '0' && a[1] == '\0')) {
        fbcon_wallpaper_select(0);
    } else if (a[0] >= '1' && a[0] <= '9' && a[1] == '\0') {
        int 槽 = a[0] - '0';
        if (槽 > 总数) {
            printf("壁纸 %d 不存在（当前共 %d 张）\n", 槽, 总数);
            return 0;
        }
        fbcon_wallpaper_select(槽);
    } else {
        printf("用法: wp [1|2|off]   共 %d 张，当前 %d\n", 总数, 当前);
        return 0;
    }
    wp_redraw_all();
    printf("壁纸已%s（当前 %d / 共 %d）\n",
           fbcon_wallpaper_current() ? "打开" : "关闭",
           fbcon_wallpaper_current(), 总数);
    return 0;
}

/* 框线命令: 单独调屏幕外框/分隔线/白字颜色(不影响正文) */
static int cmd_frame(int argc, char **argv) {
    extern void shell_draw_decor(void);
    if (argc < 2) {
        printf("用法: frame <0-15|auto>   当前颜色 %06X\n", (unsigned)g_frame_rgb);
        printf("      例: frame 0 (黑) / frame 8 (深灰) / frame 15 (白) / frame auto\n");
        return 0;
    }
    if (strcmp(argv[1], "auto") == 0) {
        g_frame_auto = 1;
        g_frame_rgb  = 0x00FFFFFFu;   /* 默认白：开壁纸也不自动变深 */
    } else {
        int idx = simple_atoi(argv[1]);
        if (idx < 0 || idx > 15) {
            printf("错误: 无效颜色 %s (0-15 / auto)\n", argv[1]);
            return 0;
        }
        g_frame_auto = 0;
        g_frame_rgb  = g_pal16[idx];
    }
    shell_draw_decor();
    printf("框线颜色: %06X%s\n", (unsigned)g_frame_rgb, g_frame_auto ? " (auto)" : "");
    return 0;
}

/* 状态命令：状态面板 */
static int cmd_status(int argc, char **argv) {
    (void)argc; (void)argv;
    printf("=== 系统运行状态 ===\n");
    printf("系统状态: 运行中 (☰驱动)\n");
    {
        /* 读取真实核数 */
        printf("☰ v%s (%u核 相空间调度)\n", TERM_VERSION, (unsigned)sched_cpu_count());
    }
    printf("任务数: %u   就绪: %u\n", sched_task_count(), sched_ready_count());
    printf("上下文切换: %u\n", (unsigned)sched_ctx_switches());
    printf("内存: 总 %u 页, 空闲 %u 页\n", (unsigned)nr_total_pages(), (unsigned)nr_free_pages());
    printf("中断: irq32 handled=%u (☳接管)\n", get_irq_count(32));
    {
        /* 诊断用：内核累计空闲微秒与当前 CPU 千分比。用来区分
           "内核没累计" 和 "应用读不到"，两个数字放在一起看最直接。 */
        extern uint64_t sys_cpu_idle_us(void);
        unsigned long long idle = (unsigned long long)sys_cpu_idle_us();
        printf("CPU: 空闲累计 %llu us, 占用率 %d.%d%%\n",
               idle, shell_cpu_usage_pct10() / 10, shell_cpu_usage_pct10() % 10);
    }
    printf("当前用户: %s (uid=0 单一权限等级)\n", g_shell.user);
    printf("当前路径: %s\n", g_shell.current_dir);
    return 0;
}

// ==================== 进程管理命令实现 ====================

// 进程 - ps
/* 列出运行应用与调度统计 */
static void ps_field(const char *s, int width) {
    printf("%s", s);
    int w = utf8_disp_width(s);
    while (w++ < width) printf(" ");
    printf(" ");                          /* 保证列间距 ≥1 */
}

static int cmd_ps(int argc, char **argv) {
    (void)argc;
    (void)argv;
    /* 表格行 = 加载器的应用链(app_enum)，汇总行 = 调度器 TCB 计数；
       同步宿主模式下应用不创建 TCB，两者不是同一套对象，需显式区分，
       否则会出现"任务ID 1 运行中"与"调度任务 0"并列的矛盾输出。 */
    unsigned ntask = (unsigned)sched_task_count();

    printf("层级    优先级  状态      运行时间  模块名            位置\n");
    printf("------  ------  --------  --------  ----------------  -----\n");
    
    char nm[128];
    int dep = 0;
    int apps = 0;
    for (int i = 0; i < 8; i++) {
        if (app_enum(i, nm, sizeof(nm), &dep) != 1) break;
        char tb[16];
        unsigned up = app_uptime(i);
        if (up < 60)       snprintf(tb, sizeof(tb), "%us", up);
        else if (up < 3600) snprintf(tb, sizeof(tb), "%um%02ds", up / 60, up % 60);
        else                snprintf(tb, sizeof(tb), "%uh%02dm", up / 3600, (up % 3600) / 60);
        char idb[16];
        snprintf(idb, sizeof(idb), "%u", (unsigned)(dep + 1));
        /* 拆分模块名与位置 */
        const char *base = nm;
        for (const char *p = nm; *p; p++) if (*p == '/') base = p + 1;
        int dlen = (int)(base - nm);      /* 含末尾 '/' */
        char loc[128];
        if (dlen > 0) {
            int cp = dlen < (int)sizeof(loc) - 1 ? dlen : (int)sizeof(loc) - 1;
            for (int k = 0; k < cp; k++) loc[k] = nm[k];
            loc[cp] = '\0';
        } else {
            loc[0] = '-'; loc[1] = '\0';  /* 无位置 */
        }
        ps_field(idb, 7);
        ps_field("-", 7);              /* 内核未导出优先级查询, 不编造数值 */
        ps_field(ntask ? "运行中" : "宿主运行", 9);   /* 无 TCB 时如实标明同步宿主 */
        ps_field(tb, 9);
        ps_field(base, 17);
        printf("%s\n", loc);
        apps++;
    }
    if (apps == 0) {
        ps_field("0", 7);
        ps_field("0", 7);
        ps_field("空闲", 9);
        ps_field("-", 9);
        ps_field("(无应用)", 17);
        printf("-\n");
    }
    printf("------  ------  --------  --------  ----------------  -----\n");
    printf("运行应用: %u 个   调度任务: %u (就绪 %u)   上下文切换: %u 次   CPU: %u 核\n",
           (unsigned)apps,
           ntask,
           (unsigned)sched_ready_count(),
           (unsigned)sched_ctx_switches(),
           (unsigned)sched_cpu_count());
    if (ntask == 0)
        printf("说明: 同步宿主模式(init 在 BSP 主线执行), 应用未入调度队列, 故调度任务/切换为 0\n");

    return 0;
}

// 监控 - top
static int cmd_top(int argc, char **argv) {
    int rounds = 10, delay = 1;               /* 默认刷 10 次, 每次 1 秒 */
    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "-n") == 0 && i + 1 < argc) rounds = simple_atoi(argv[++i]);
        else if (strcmp(argv[i], "-d") == 0 && i + 1 < argc) delay = simple_atoi(argv[++i]);
    }
    if (rounds <= 0) rounds = 1;
    if (delay <= 0) delay = 1;
    for (int r = 0; r < rounds; r++) {
        fbcon_clear();
        shell_decor_mark_dirty();    /* watch 每轮清屏, 退出后补画装饰 */
        printf("AuraOS任务监控  第 %d/%d 次刷新\n", r + 1, rounds);
        printf("==============\n");
        printf("任务总数: %d\n", sched_task_count());
        printf("就绪任务: %d\n", sched_ready_count());
        printf("上下文切换: %u\n", (unsigned)sched_ctx_switches());
        printf("\n按 q 退出\n");
        /* 等待期间轮询按键, 真正可中断 */
        for (int t = 0; t < delay * 20; t++) {
            int k = kbd_read_char();
            if (k == 'q' || k == 'Q' || k == 0x03) return 0;
            kapi_msleep(50);
        }
    }
    return 0;
}

// 终止 - kill
/* 信号名/号解析 */
static int kill_parse_sig(const char *s) {
    static const char *names[] = {
        "HUP", "INT", "QUIT", "ILL", "TRAP", "ABRT", "BUS", "FPE",
        "KILL", "USR1", "SEGV", "USR2", "PIPE", "ALRM", "TERM",
        "CHLD", "CONT", "STOP", "TSTP", "TTIN", "TTOU"
    };
    static const int nums[] = {
        1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15,
        17, 18, 19, 20, 21, 22
    };
    if (s[0] >= '0' && s[0] <= '9') return simple_atoi(s);   /* 允许 0 = 探测存活 */
    for (int i = 0; i < (int)(sizeof(nums) / sizeof(nums[0])); i++)
        if (strcmp(s, names[i]) == 0) return nums[i];
    return -1;
}
static void kill_list_sigs(void) {
    printf(" 1) SIGHUP    2) SIGINT    3) SIGQUIT   4) SIGILL    5) SIGTRAP\n");
    printf(" 6) SIGABRT   7) SIGBUS    8) SIGFPE    9) SIGKILL  10) SIGUSR1\n");
    printf("11) SIGSEGV  12) SIGUSR2  13) SIGPIPE  14) SIGALRM  15) SIGTERM\n");
    printf("17) SIGCHLD  18) SIGCONT  19) SIGSTOP  20) SIGTSTP  21) SIGTTIN\n");
    printf("22) SIGTTOU\n");
}
static int cmd_kill(int argc, char **argv) {
    if (argc < 2) {
        printf("用法: 终止 [-信号] <%作业号|tid>...\n");
        return 1;
    }
    if (strcmp(argv[1], "-l") == 0 || strcmp(argv[1], "-L") == 0) {
        kill_list_sigs();
        return 0;
    }
    int sig = 15;
    int i = 1;
    if (strcmp(argv[1], "-s") == 0 && argc > 2) {
        sig = kill_parse_sig(argv[2]);
        i = 3;
    } else if (strcmp(argv[1], "-n") == 0 && argc > 2) {
        sig = simple_atoi(argv[2]);
        i = 3;
    } else if (argv[1][0] == '-' && argv[1][1]) {
        sig = kill_parse_sig(argv[1] + 1);
        i = 2;
    }
    if (sig < 0) { err_puts("终止: 信号无效\n"); return 1; }
    if (i >= argc) { err_puts("终止: 缺少目标\n"); return 1; }
    int rc = 0;
    for (; i < argc; i++) {
        uint32_t tid = 0;
        int is_job = (argv[i][0] == '%');
        if (is_job) {
            int slot = job_slot(simple_atoi(argv[i] + 1));
            if (slot < 0) { printf("终止: 作业 %s 不存在\n", argv[i]); rc = 1; continue; }
            tid = g_shell.jobs[slot].task_id;
        } else {
            tid = (uint32_t)simple_atoi(argv[i]);
        }
        if (!tid) { printf("终止: 目标 %s 无效\n", argv[i]); rc = 1; continue; }
        if (sig == 0) {
            printf("%u: %s\n", tid, app_task_alive(tid) ? "存活" : "不存在");
            continue;
        }
        if (sig == 9 || sig == 15) {
            /* 原用 SchedResult/SCHED_OK —— 那是契约头改中文命名前的
               旧名，早已不存在（ulib.h 注释里说"已迁入契约头"其实没迁）。现用
               契约头的权威名字，避免"靠隐式声明/旧宏活着"。 */
            调度结果 err = sched_del_task(tid);
            if (err == 调度成功) printf("已终止任务 %u\n", tid);
            else { printf("终止: 无法终止任务 %u (错误码 %d)\n", tid, err); rc = 1; }
        } else {
            printf("终止: 无信号投递机制, 仅支持 9/15 删除任务; 未处理信号 %d\n", sig);
            rc = 1;
        }
    }
    return rc;
}

/* 作业控制：bg/fg/jobs/wait */
#define MAX_JOBS 64
static void job_reap(int quiet) {
    for (int i = 0; i < g_shell.job_count; i++) {
        if (g_shell.jobs[i].status != 1 || !g_shell.jobs[i].task_id) continue;
        if (app_task_alive((unsigned int)g_shell.jobs[i].task_id)) continue;
        g_shell.jobs[i].status = 0;
        int rc = app_task_result((unsigned int)g_shell.jobs[i].task_id);
        if (!quiet)
            printf("[%d] 完成 退出码=%d  %s\n", (int)g_shell.jobs[i].job_id, rc,
                   g_shell.jobs[i].cmd ? g_shell.jobs[i].cmd : "");
    }
}
/* 作业号选取 */
static int job_slot(int n) {
    int found = -1;
    for (int i = 0; i < g_shell.job_count; i++) {
        if (n > 0) { if (g_shell.jobs[i].job_id == (uint32_t)n) return i; }
        else if (g_shell.jobs[i].status == 1 || g_shell.jobs[i].status == 2) found = i;
    }
    return n > 0 ? -1 : found;
}
/* 下一个作业号: 取现有最大号+1, 避免表压缩后与老作业重号 */
static uint32_t job_next_id(void) {
    uint32_t m = 0;
    for (int i = 0; i < g_shell.job_count; i++)
        if (g_shell.jobs[i].job_id > m) m = g_shell.jobs[i].job_id;
    return m + 1;
}
static int job_add(uint32_t tid, const char *cmd) {
    if (g_shell.job_count >= MAX_JOBS) {          /* 先回收已结束的再判满 */
        job_reap(1);
        int w = 0;
        for (int i = 0; i < g_shell.job_count; i++) {
            if (g_shell.jobs[i].status == 1) g_shell.jobs[w++] = g_shell.jobs[i];
            else if (g_shell.jobs[i].cmd) { kfree(g_shell.jobs[i].cmd); g_shell.jobs[i].cmd = NULL; }
        }
        g_shell.job_count = w;
    }
    if (g_shell.job_count >= MAX_JOBS) { err_puts("作业表已满\n"); return -1; }
    int i = g_shell.job_count++;
    g_shell.jobs[i].job_id = job_next_id();
    g_shell.jobs[i].task_id = tid;
    g_shell.jobs[i].cmd = cmd_strdup(cmd);
    g_shell.jobs[i].status = 1;
    printf("[%u] 后台运行 tid=%u\n", (unsigned)g_shell.jobs[i].job_id, (unsigned)tid);
    return i;
}
/* 登记已停止作业 */
static void job_add_stopped(unsigned int tid, const char *cmd) {
    for (int i = 0; i < g_shell.job_count; i++) {
        if (g_shell.jobs[i].task_id == (uint32_t)tid) { g_shell.jobs[i].status = 2; return; }
    }
    if (g_shell.job_count >= MAX_JOBS) return;
    int i = g_shell.job_count++;
    g_shell.jobs[i].job_id = job_next_id();
    g_shell.jobs[i].task_id = (uint32_t)tid;
    g_shell.jobs[i].cmd = cmd_strdup(cmd ? cmd : "");
    g_shell.jobs[i].status = 2;
}
/* 后台启动外部应用 */
static int launch_background(char *seg) {
    struct command cmd;
    memset(&cmd, 0, sizeof(cmd));
    int argc = parse_command(seg, &cmd);
    if (argc <= 0) { if (cmd.argv) kfree(cmd.argv); return 0; }
    int ok = 0;
    if (cmd.name && strchr(cmd.name, '/') && term_spare_core()) {
        unsigned int tid = run_app_as_task(cmd.name, cmd.argc, (const char **)cmd.argv, 1);
        if (tid) { job_add(tid, seg); ok = 1; }
    }
    for (int k = 0; k < cmd.argc; k++) if (cmd.argv[k]) kfree(cmd.argv[k]);
    if (cmd.argv) kfree(cmd.argv);
    if (ok) return 0;
    printf("提示: 该命令无法后台化(仅外部应用可后台), 改为前台执行\n");
    return run_pipeline(seg);
}

// 任务 - jobs
static int cmd_jobs(int argc, char **argv) {
    (void)argc;
    (void)argv;
    job_reap(0);                                   /* 先回收再展示 */
    int alive = 0, stopped = 0;
    for (int i = 0; i < g_shell.job_count; i++) {
        const char *st = (g_shell.jobs[i].status == 1) ? "运行中" :
                         (g_shell.jobs[i].status == 2) ? "已停止" : "已完成";
        if (g_shell.jobs[i].status == 1) alive++;
        if (g_shell.jobs[i].status == 2) stopped++;
        printf("[%d] %s  tid=%u  %s\n", (int)g_shell.jobs[i].job_id, st,
               (unsigned)g_shell.jobs[i].task_id,
               g_shell.jobs[i].cmd ? g_shell.jobs[i].cmd : "");
    }
    printf("后台作业: %d 个运行中 / %d 个已停止 / 共 %d 个\n",
           alive, stopped, g_shell.job_count);
    return 0;
}

// ==================== AuraOS专属命令实现 ====================

// 进系统
static int cmd_enter_system(int argc, char **argv) {
    (void)argc;
    (void)argv;
    kfree(g_shell.current_dir);
    g_shell.current_dir = cmd_strdup(tf_path_dir(1));   /* 系统目录 */
    printf("进入系统文件目录\n");
    return 0;
}

// 进硬件
static int cmd_enter_hardware(int argc, char **argv) {
    (void)argc;
    (void)argv;
    kfree(g_shell.current_dir);
    g_shell.current_dir = cmd_strdup(tf_path_dir(1));   /* 归入系统目录 */
    printf("进入系统文件目录\n");
    return 0;
}

// 进用户
static int cmd_enter_user(int argc, char **argv) {
    (void)argc;
    (void)argv;
    kfree(g_shell.current_dir);
    g_shell.current_dir = cmd_strdup(tf_path_dir(4));   /* 用户目录 */
    printf("进入用户文件目录\n");
    return 0;
}

// 进桌面
static int cmd_enter_desktop(int argc, char **argv) {
    (void)argc;
    (void)argv;
    kfree(g_shell.current_dir);
    g_shell.current_dir = cmd_strdup(tf_path_dir(6));   /* 桌面目录 */
    printf("进入桌面目录\n");
    return 0;
}

// 看任务
static int cmd_task_list(int argc, char **argv) {
    (void)argc;
    (void)argv;
    
    printf("=== 任务调度信息 ===\n");
    printf("总任务数: %u\n", sched_task_count());
    printf("就绪任务: %u\n", sched_ready_count());
    printf("上下文切换次数: %lu\n", (unsigned long)sched_ctx_switches());
    printf("当前任务ID: %u\n", sched_current_tid());
    
    return 0;
}

// 加任务
static int cmd_task_add(int argc, char **argv) {
    if (argc < 3) {
        printf("错误: 用法: 加任务 <任务ID> <优先级>\n");
        return 1;
    }
    
    (void)argv;   /* 参数不参与 */
    
    /* 拒绝无入口的任务创建 */
    printf("错误: 加任务需要内核提供入口函数，无法从终端指定\n");
    printf("提示: 使用 '看任务' 查看现有任务，'删任务 <ID>' 删除任务\n");
    return 1;
}

// 删任务
static int cmd_task_del(int argc, char **argv) {
    if (argc < 2) {
        printf("错误: 用法: 删任务 <任务ID>\n");
        return 1;
    }
    
    uint32_t tid = simple_atoi(argv[1]);
    调度结果 err = sched_del_task(tid);
    if (err != 调度成功) {
        printf("错误: 无法删除任务 (错误码: %d)\n", err);
        return 1;
    }
    
    printf("任务 %u 已删除\n", tid);
    return 0;
}

// 看内存
static int cmd_mem_info(int argc, char **argv) {
    (void)argc;
    (void)argv;
    
    printf("=== 内存信息 ===\n");
    printf("总页面数: %lu\n", (unsigned long)nr_total_pages());
    printf("空闲页面数: %lu\n", (unsigned long)nr_free_pages());
    printf("页面大小: %d KB\n", PAGE_SIZE / 1024);
    
    return 0;
}

// ==================== 控制命令实现 ====================

// 帮助

// 帮助：遍历命令表输出

static void help_print_entry(const struct cmd_entry *e) {

    char use[192];

    int n = 0;

    n += snprintf(use + n, sizeof(use) - (size_t)n, "%s", e->name);

    for (int i = 0; i < e->min_args && n < 170; i++)

        n += snprintf(use + n, sizeof(use) - (size_t)n, " <参数%d>", i + 1);

    if ((e->max_args == 0 || e->max_args > e->min_args) && n < 170)

        snprintf(use + n, sizeof(use) - (size_t)n, " [更多参数]");

    int w = disp_cols_n(use, (int)strlen(use));       /* 按显示列对齐 */

    printf("  %s", use);

    for (int k = w; k < 26; k++) printf(" ");

    printf("%s", e->desc ? e->desc : "");

    if (e->alias) printf("  (%s)", e->alias);

    printf("\n");

}

static int cmd_help(int argc, char **argv) {

    const char *topic = (argc > 1) ? argv[1] : NULL;

    const char *cur = NULL;

    const char *last = NULL;

    const char *sel_cat = NULL;   /* 序号选中类别 */

    int total = 0;

    int all = (topic && (strcmp(topic, "全部") == 0 || strcmp(topic, "all") == 0));

    if (topic && !all) {

        /* 按序号或子串选类别 */

        int numeric = 1;

        for (const char *p = topic; *p; p++)

            if (*p < '0' || *p > '9') { numeric = 0; break; }

        if (numeric) {

            int want = 0;

            for (const char *p = topic; *p; p++) want = want * 10 + (*p - '0');

            int n = 0;

            for (int i = 0; cmd_table[i].name; i++)

                if (cmd_table[i].cat) {

                    n++;

                    if (n == want) { sel_cat = cmd_table[i].cat; break; }

                }

            if (!sel_cat) {

                printf("未知帮助序号: %s (有效范围 1..%d, 用 help 看清单)\n", topic, n);

                return 1;

            }

        } else {

        int hit = 0;

        for (int i = 0; cmd_table[i].name; i++)

            if (cmd_table[i].cat && strstr(cmd_table[i].cat, topic)) { hit = 1; break; }

        if (!hit) {

            printf("未知帮助类别: %s\n", topic);

            printf("可用类别: ");

            for (int i = 0; cmd_table[i].name; i++)

                if (cmd_table[i].cat) printf("%s  ", cmd_table[i].cat);

            printf("\n");

            printf("  help <序号>    按序号查看该类\n");

            printf("  help all       列出全部命令\n");

            return 1;

        }

        }

    }

    if (!topic) {

        /* 默认只列类别 */

        int all_n = 0;

        int cat_no = 0;

        printf("按序号查看: help <序号>, 或 help all 列出全部:\n");

        for (int i = 0; cmd_table[i].name; i++) {

            if (!cmd_table[i].cat) continue;

            int c = 0;

            for (int j = i; cmd_table[j].name; j++) {

                if (j != i && cmd_table[j].cat) break;

                if (cmd_table[j].func) c++;

            }

            all_n += c;

            cat_no++;

            printf("  %d 【%s】 %d 条\n", cat_no, cmd_table[i].cat, c);

        }

        printf("共 %d 条命令。查看单条用法: 手册 <命令名>\n", all_n);

        return 0;

    }

    for (int i = 0; cmd_table[i].name; i++) {

        const struct cmd_entry *e = &cmd_table[i];

        if (e->cat) cur = e->cat;

        if (!e->func) continue;

        if (!all) {

            /* 序号精确匹配，文本子串匹配 */

            if (sel_cat) {

                if (!cur || strcmp(cur, sel_cat) != 0) continue;

            } else if (!cur || !strstr(cur, topic)) {

                continue;

            }

        }

        if (cur && cur != last) { printf("\n【%s】\n", cur); last = cur; }

        help_print_entry(e);

        total++;

    }

    printf("\n共 %d 条命令。\n", total);

    return 0;

}



/* Ctrl+R 反向搜索历史 */
static void hist_reverse_search(char *buf, int max_len, int *pi, int *pcur) {
    input_snap_bottom();     /* 保证状态行可见 */
    char pat[128];
    int pn = 0, found = -1, shown = 0;
    pat[0] = '\0';
    printf("\n(反向搜索)`");
    for (;;) {
        int sc = kbd_read_char();
        if (sc == -1) { sched_yield(); continue; }
        if (sc == '\n' || sc == '\r') break;                            /* 接受 */
        if (sc == 0x1B || sc == 0x03 || sc == 0x07) { found = -1; break; }  /* 取消 */
        if (sc == 0x7F || sc == '\b') {
            if (pn > 0) pat[--pn] = '\0';
        } else if (sc >= 32 && sc < 0x80) {
            if (pn < 127) { pat[pn++] = (char)sc; pat[pn] = '\0'; }
        } else {
            continue;
        }
        found = -1;
        for (int hi = g_shell.history_count - 1; hi >= 0; hi--) {
            const char *hs = g_shell.history[hi];      /* 跳过空槽 */
            if (!hs) continue;
            if (pn == 0 || strstr(hs, pat)) { found = hi; break; }
        }
        /* 按显示列擦除状态行 */
        if (shown > 0) {
            out_repeat('\b', shown);
            out_repeat(' ',  shown);
            out_repeat('\b', shown);
        }
        {
            static char sbuf[320];
            if (found >= 0 && g_shell.history[found])
                snprintf(sbuf, sizeof(sbuf), "(反向搜索)`%s' %s", pat, g_shell.history[found]);
            else
                snprintf(sbuf, sizeof(sbuf), "(反向搜索)`%s' (无匹配)", pat);
            /* 状态行按列宽裁剪, 保证擦除用的退格不跨行 */
            int cols = fbcon_get_cols();
            if (cols <= 0) cols = 80;
            int use = 0, wq = 0;
            while (sbuf[use]) {
                int cl = utf8_char_len(sbuf + use);
                if (cl <= 0) cl = 1;
                int cw = utf8_char_width(sbuf + use);
                if (wq + cw > cols - 1) break;
                wq += cw;
                use += cl;
            }
            sbuf[use] = '\0';
            shown = wq;
            tty_out(sbuf);
        }
        kprint_flush();
    }
    if (shown > 0) {
        out_repeat('\b', shown);
        out_repeat(' ',  shown);
        out_repeat('\b', shown);
    }
    tty_out("\n");
    if (found >= 0 && g_shell.history[found]) {
        snprintf(buf, (size_t)max_len, "%s", g_shell.history[found]);
        *pi = (int)strlen(buf);
        *pcur = *pi;
    }
    /* 接受: 回填搜索命中项; 取消: 重画原输入行(不再丢字) */
    line_refresh(buf, *pi, *pcur, 0, 0);
    kprint_flush();
}

// 历史
static int cmd_history(int argc, char **argv) {
    if (argc > 1 && strcmp(argv[1], "-c") == 0) {          /* 清空历史 */
        for (int i = 0; i < g_shell.history_count; i++)
            if (g_shell.history[i]) { kfree(g_shell.history[i]); g_shell.history[i] = NULL; }
        g_shell.history_count = 0;
        g_shell.history_pos = 0;
        printf("历史已清空\n");
        return 0;
    }
    int show = g_shell.history_count;
    if (argc > 1) { int n = simple_atoi(argv[1]); if (n > 0 && n < show) show = n; }
    printf("命令历史:\n");
    for (int i = g_shell.history_count - show; i < g_shell.history_count; i++) {
        /* 打印历史条目 */
        if (i >= 0 && g_shell.history[i]) {
            printf("%d  ", i + 1);
            tty_out(g_shell.history[i]);
            tty_out("\n");
        }
    }
    return 0;
}

// 别名
static int cmd_alias(int argc, char **argv) {
    if (argc == 1) {
        // 显示所有别名
        printf("当前别名:\n");
        for (int i = 0; i < g_shell.alias_count; i++) {
            printf("  %s='%s'\n", g_shell.aliases[i].name, g_shell.aliases[i].value);
        }
        return 0;
    }
    /* 支持一次设置或查询多个 */
    for (int i = 1; i < argc; i++) {
        char *eq = strchr(argv[i], '=');
        if (eq) {
            *eq = '\0';
            if (!argv[i][0]) { printf("别名: 名字不能为空\n"); continue; }
            set_alias(argv[i], eq + 1);
            printf("别名已设置: %s='%s'\n", argv[i], eq + 1);
        } else {
            const char *val = get_alias(argv[i]);
            if (val) printf("%s='%s'\n", argv[i], val);
            else     printf("别名 '%s' 未找到\n", argv[i]);
        }
    }
    return 0;
}

// 导出环境变量
static int cmd_export(int argc, char **argv) {
    int i = 1, unexport = 0, print = 0;
    for (; i < argc; i++) {
        if (strcmp(argv[i], "-p") == 0) { print = 1; continue; }
        if (strcmp(argv[i], "-n") == 0) { unexport = 1; continue; }
        break;
    }
    if (print || i >= argc) {
        for (int k = 0; k < g_shell.var_count; k++) {
            if (!(g_shell.vars[k].attr & VAR_EXPORT)) continue;
            printf("declare -x %s=\"%s\"\n", g_shell.vars[k].name, g_shell.vars[k].value);
        }
        return 0;
    }
    for (; i < argc; i++) {
        char *eq = strchr(argv[i], '=');
        if (eq) {
            *eq = '\0';
            set_env(argv[i], eq + 1);
            var_attr_add(argv[i], VAR_EXPORT, 0);
            *eq = '=';
        } else {
            if (!get_env(argv[i])) set_env(argv[i], "");
            if (unexport) var_attr_add(argv[i], 0, VAR_EXPORT);
            else          var_attr_add(argv[i], VAR_EXPORT, 0);
        }
    }
    if (!unexport)
        err_puts("export: 已标记导出, 但加载器无环境数组, 子进程拿不到\n");
    return 0;
}

// 退出
static int cmd_exit(int argc, char **argv) {
    int code = (argc > 1) ? simple_atoi(argv[1]) : g_shell.exit_code;
    trap_run_exit();                        /* EXIT 钩子 */
    printf("退出Aura终端tty (退出码: %d)\n", code);
    /* 设置退出标志 */
    g_shell.exit_code = code;
    g_shell.interactive = 0;
    return code;
}

// ==================== 文件系统类命令实现 ====================

// 删除目录 - rmdir
/* 目录条目计数(判空用) */
static void cnt_dir_cb(const char *name, bool is_dir, void *arg) {
    (void)name; (void)is_dir;
    (*(int *)arg)++;
}
/* 删除目录: 内核 sys_rmdir 是递归删除(供 rm -r 用), 这里必须先判空 */
static int cmd_remove_dir(int argc, char **argv) {
    if (argc < 2) {
        printf("错误: 用法: 删除目录 <目录名>\n");
        return 1;
    }
    int rc = 0;
    for (int i = 1; i < argc; i++) {
        char pbuf[512];
        resolve_copy(argv[i], pbuf, sizeof(pbuf));
        int cnt = 0;
        if (sys_listdir(pbuf, cnt_dir_cb, &cnt) != 0) {
            printf("rmdir: 目录不存在: %s\n", pbuf);
            rc = 1;
            continue;
        }
        if (cnt > 0) {
            printf("rmdir: 目录非空(递归删除请用 删除 -r): %s\n", pbuf);
            rc = 1;
            continue;
        }
        if (sys_rmdir(pbuf) == 0) {
            printf("已删除目录: %s\n", pbuf);
        } else {
            printf("rmdir: 无法删除: %s\n", pbuf);
            rc = 1;
        }
    }
    return rc;
}

// 创建链接 - ln
/* 创建符号链接 */
static int cmd_link(int argc, char **argv) {
    if (argc < 3) {
        printf("错误: 用法: 链接 -s <目标> <链接名>\n");
        return 1;
    }
    int symbolic = 0;
    int start = 1;
    while (start < argc && argv[start][0] == '-') {
        if (strchr(argv[start], 's')) symbolic = 1;
        start++;
    }
    if (argc - start < 2) {
        printf("错误: 缺少目标或链接名\n");
        return 1;
    }
    if (!symbolic) {
        printf("ln: 目前仅支持符号链接(-s)\n");
        return 1;
    }
    char tgt_buf[512], lnk_buf[512];
    if (argv[start][0] == '/') {
        snprintf(tgt_buf, sizeof(tgt_buf), "%s", argv[start]);
    } else {
        /* 解析为绝对路径 */
        resolve_copy(argv[start], tgt_buf, sizeof(tgt_buf));
    }
    resolve_copy(argv[start + 1], lnk_buf, sizeof(lnk_buf));
    if (sys_symlink(tgt_buf, lnk_buf) == 0) {
        printf("已创建符号链接: %s -> %s\n", lnk_buf, tgt_buf);
        return 0;
    }
    printf("ln: 创建失败: %s\n", lnk_buf);
    return 1;
}

// 属性 - stat
/* 显示属性 */
static int cmd_stat(int argc, char **argv) {
    if (argc < 2) {
        printf("错误: 用法: 属性 <文件>\n");
        return 1;
    }
    for (int i = 1; i < argc; i++) {
        char pbuf[512];
        resolve_copy(argv[i], pbuf, sizeof(pbuf));
        printf("  文件: %s\n", pbuf);
        struct dir_items items[256];
        int n = dir_collect(pbuf, items, 256);
        if (n >= 0) {                          /* 目录 */
            int nd = 0, nf = 0;
            for (int k = 0; k < n; k++) {
                if (items[k].is_dir) nd++; else nf++;
            }
            printf("  类型: 目录\n");
            printf("  子项: %d 个 (目录 %d, 文件 %d)\n", n, nd, nf);
            printf("\n");
            continue;
        }
        int fd = sys_open(pbuf, 0, 0);
        if (fd < 0) {
            printf("stat: 不存在: %s\n\n", pbuf);
            continue;
        }
        off_t sz0 = sys_lseek(fd, 0, 2);      /* SEEK_END: 不读数据即可取大小 */
        long sz = (sz0 > 0) ? (long)sz0 : 0;
        sys_close(fd);
        printf("  类型: 普通文件\n");
        printf("  大小: %ld 字节\n", sz);
        printf("\n");
    }
    return 0;
}

// 改权限 - chmod
/* 修改权限位 */
static int cmd_chmod(int argc, char **argv) {
    if (argc < 3) {
        printf("错误: 用法: 改权限 <权限> <文件...>\n");
        printf("  例: 改权限 755 文件 / 改权限 +x 文件\n");
        return 1;
    }
    const char *modestr = argv[1];
    unsigned int mode = 0;
    if (modestr[0] >= '0' && modestr[0] <= '7') {
        for (const char *p = modestr; *p >= '0' && *p <= '7'; p++)
            mode = (mode << 3) | (unsigned int)(*p - '0');
    } else {
        unsigned int base = 0644;              /* 符号模式基数 */
        int add = 1;
        for (const char *p = modestr; *p; p++) {
            if (*p == '+') { add = 1; continue; }
            if (*p == '-') { add = 0; continue; }
            unsigned int bit = (*p == 'r') ? 0444u : (*p == 'w') ? 0222u :
                               (*p == 'x') ? 0111u : 0u;
            if (add) base |= bit;
            else base &= ~bit;
        }
        mode = base;
    }
    int rc = 0;
    for (int i = 2; i < argc; i++) {
        char pbuf[512];
        resolve_copy(argv[i], pbuf, sizeof(pbuf));
        if (sys_chmod(pbuf, mode) == 0) {
            printf("已设置权限 %o: %s\n", mode, pbuf);
        } else {
            printf("chmod: 失败: %s\n", pbuf);
            rc = 1;
        }
    }
    return rc;
}

// 改属主 - chown
/* 单用户模型，属主固定 */
static int cmd_chown(int argc, char **argv) {
    (void)argv;
    if (argc < 3) {
        printf("错误: 用法: 改属主 <属主[:组]> <文件>\n");
        return 1;
    }
    printf("chown: 当前为单用户模型(root), 所有文件属主固定, 无需修改\n");
    return 0;
}

// 用量 - du
/* 递归统计字节数 */
static long du_file_size(const char *p) {
    int fd = sys_open(p, 0, 0);
    if (fd < 0) return 0;
    off_t sz = sys_lseek(fd, 0, 2);          /* SEEK_END: 直接取长度, 不再读全文 */
    sys_close(fd);
    return (sz > 0) ? (long)sz : 0;
}
static long du_walk(const char *path, int depth) {
    struct dir_items items[64];
    int n = dir_collect(path, items, 64);
    if (n < 0) return 0;
    long total = 0;
    for (int i = 0; i < n; i++) {
        char sub[512];
        snprintf(sub, sizeof(sub), "%s/%s", path, items[i].name);
        if (items[i].is_dir) {
            if (depth < 8) total += du_walk(sub, depth + 1);
        } else {
            total += du_file_size(sub);
        }
    }
    return total;
}
static int cmd_du(int argc, char **argv) {
    const char *path = (argc > 1) ? argv[1] : g_shell.current_dir;
    char root[512];
    resolve_copy(path, root, sizeof(root));
    long sz = du_walk(root, 0);
    printf("%ldK\t%s\n", (sz + 1023) / 1024, root);   /* 1K 块, 向上取整 */
    return 0;
}

// 空间 - df
/* 容量取内核页统计 */
static int cmd_df(int argc, char **argv) {
    (void)argc; (void)argv;
    unsigned long total_kb = nr_total_pages() * 4UL;
    unsigned long free_kb = nr_free_pages() * 4UL;
    unsigned long used_kb = total_kb > free_kb ? total_kb - free_kb : 0;
    unsigned long pct = total_kb ? (used_kb * 100UL / total_kb) : 0;
    printf("文件系统        大小    已用    可用    使用%%  挂载点\n");
    printf("aurafs(内存)  %luM   %luM   %luM   %lu%%   /\n",
           total_kb / 1024, used_kb / 1024, free_kb / 1024, pct);
    return 0;
}

// ==================== 进程管理类命令实现 ====================

// 全终止 - killall
static int cmd_killall(int argc, char **argv) {

    (void)argc; (void)argv;

    printf("全终止: 本系统不支持按名终止(无进程名索引, 内核按任务ID管理)。\n");

    printf("  可用: 看任务  查看任务ID;   终止 <任务ID>  终止指定任务\n");

    return 1;

}


// 优先级 - nice
/* 报告当前任务 */
static int cmd_nice(int argc, char **argv) {
    int nice_val = 10;
    if (argc > 1 && argv[1][0] == '-' && is_digit((unsigned char)argv[1][1])) {
        nice_val = simple_atoi(argv[1]);
    }
    unsigned int cur = sched_current_tid();
    printf("当前任务: %u (nice %d)\n", cur, nice_val);
    printf("提示: 本系统无 fork, 修改运行中任务优先级请用: 改优先级 <0-5> <任务ID>\n");
    return 0;
}

// 改优先级 - renice
/* 修改任务优先级 */
static int cmd_renice(int argc, char **argv) {
    if (argc < 3) {
        printf("错误: 用法: 改优先级 <优先级(0=最高)> <任务ID>\n");
        return 1;
    }
    int pri = simple_atoi(argv[1]);
    unsigned int tid = (unsigned int)simple_atoi(argv[2]);
    int r = sched_set_priority(tid, pri);
    if (r == 0) {
        printf("任务 %u 的优先级已设为 %d\n", tid, pri);
        return 0;
    }
    printf("renice: 失败(错误码 %d: 任务不存在/idle/参数非法)\n", r);
    return 1;
}

// 后台 - bg [作业号]：恢复被 Ctrl+Z 挂起的作业, 让它在后台继续跑
static int cmd_bg(int argc, char **argv) {
    int n = (argc > 1) ? simple_atoi(argv[1]) : 0;
    int i = job_slot(n);
    if (i < 0) { err_puts("bg: 无此作业(用 jobs 查看)\n"); return 1; }
    if (g_shell.jobs[i].status == 1) {
        printf("[%d] 本来就在运行中\n", (int)g_shell.jobs[i].job_id);
        return 0;
    }
    if (g_shell.jobs[i].status != 2) {
        printf("[%d] 该作业已结束\n", (int)g_shell.jobs[i].job_id);
        return 0;
    }
    if (sched_task_resume(g_shell.jobs[i].task_id) != 0) {
        /* 恢复失败 */
        err_puts("bg: 恢复失败(任务不在挂起态)\n");
        return 1;
    }
    g_shell.jobs[i].status = 1;
    printf("[%d] 已在后台继续运行: %s\n", (int)g_shell.jobs[i].job_id,
           g_shell.jobs[i].cmd ? g_shell.jobs[i].cmd : "");
    return 0;
}

// 前台 - fg [作业号]：恢复(若已停止)并等待其结束
static int cmd_fg(int argc, char **argv) {
    int n = (argc > 1) ? simple_atoi(argv[1]) : 0;
    int i = job_slot(n);
    if (i < 0) { err_puts("fg: 无此作业(用 jobs 查看)\n"); return 1; }
    unsigned int tid = g_shell.jobs[i].task_id;
    if (g_shell.jobs[i].status == 2) {
        if (sched_task_resume(tid) != 0) {
            err_puts("fg: 恢复失败(任务不在挂起态)\n");
            return 1;
        }
        g_shell.jobs[i].status = 1;
        printf("[%d] 已恢复, 转前台等待: %s\n", (int)g_shell.jobs[i].job_id,
               g_shell.jobs[i].cmd ? g_shell.jobs[i].cmd : "");
    } else if (g_shell.jobs[i].status != 1) {
        printf("[%d] 该作业已结束\n", (int)g_shell.jobs[i].job_id);
        return 0;
    }
    int rc = term_wait_task(tid, 1);
    if (rc == 130) {
        g_shell.jobs[i].status = 2;                  /* 又被 Ctrl+Z 挂起 */
        printf("[%d] 已停止(输入 bg 恢复)\n", (int)g_shell.jobs[i].job_id);
    } else {
        g_shell.jobs[i].status = 0;
        printf("[%d] 完成 退出码=%d\n", (int)g_shell.jobs[i].job_id, rc);
    }
    g_shell.exit_code = rc;
    return rc;
}

// 等待 - wait [作业号]：等全部(或指定)运行中的作业结束
static int cmd_wait(int argc, char **argv) {
    int want = (argc > 1) ? simple_atoi(argv[1]) : 0;
    int rc = 0, waited = 0;
    for (int i = 0; i < g_shell.job_count; i++) {
        if (g_shell.jobs[i].status == 2) {
            /* 跳过已停止作业 */
            if (want > 0 && g_shell.jobs[i].job_id == (uint32_t)want)
                printf("[%d] 该作业已停止, 不会自行结束(用 bg/fg 恢复)\n",
                       (int)g_shell.jobs[i].job_id);
            continue;
        }
        if (g_shell.jobs[i].status != 1) continue;
        if (want > 0 && g_shell.jobs[i].job_id != (uint32_t)want) continue;
        waited = 1;
        unsigned int tid = g_shell.jobs[i].task_id;
        int r2 = term_wait_task(tid, 1);
        if (r2 == 130) {
            g_shell.jobs[i].status = 2;
            printf("[%d] 已被挂起\n", (int)g_shell.jobs[i].job_id);
            continue;
        }
        rc = r2;
        g_shell.jobs[i].status = 0;
        printf("[%d] 完成 退出码=%d  %s\n", (int)g_shell.jobs[i].job_id, rc,
               g_shell.jobs[i].cmd ? g_shell.jobs[i].cmd : "");
    }
    if (!waited) printf("wait: 无匹配的运行中作业\n");
    g_shell.exit_code = rc;
    return rc;
}

// ==================== 系统管理类命令实现 ====================

/* 电源管理内核接口 */

// 关机 - off(旧英文名 shutdown 仍可用)
/* 关机：无参数立即关机，-r 重启 */
static int cmd_shutdown(int argc, char **argv) {
    if (argc > 1 && strcmp(argv[1], "-r") == 0) {
        printf("AuraOS 正在重启...\n");
        acpi_reboot();
        return 0;
    }
    printf("AuraOS 正在关机...\n");
    acpi_poweroff();
    return 0;
}

// 重启 - reboot
static int cmd_reboot(int argc, char **argv) {
    (void)argc; (void)argv;
    printf("AuraOS 正在重启...\n");
    acpi_reboot();
    return 0;
}

// 挂载 - mount
/* 挂载磁盘目录到 VFS */
static int cmd_mount(int argc, char **argv) {
    if (argc == 1) {
        printf("当前挂载:\n");
        printf("  /            Aura根文件系统(内存)\n");
        char vp[128], dp[128];
        int n = 0;
        for (int i = 0; i < 32; i++) {
            if (sys_mount_enum(i, vp, sizeof(vp), dp, sizeof(dp)) != 1) break;
            printf("  %-12s 磁盘目录 %s (只读)\n", vp, dp);
            n++;
        }
        if (n == 0) printf("  (无磁盘挂载; 用法: 挂载 <磁盘路径> <挂载点>)\n");
        return 0;
    }
    if (argc < 3) {
        printf("错误: 用法: 挂载 <磁盘路径> <挂载点>   (如: 挂载 /sw /软件)\n");
        return 1;
    }
    int r = sys_mount_fat(argv[1], argv[2]);
    if (r == 0) {
        printf("已挂载: 磁盘 %s -> %s (只读)\n", argv[1], argv[2]);
        return 0;
    }
    printf("挂载失败: %s\n",
           r == -1 ? "磁盘未挂载(无磁盘或未初始化)" :
           r == -3 ? "挂载表已满" :
           r == -4 ? "该挂载点已挂载" : "参数或挂载点无效");
    return 1;
}

// 卸载 - umount
/* 卸下挂载 */
static int cmd_umount(int argc, char **argv) {
    if (argc < 2) {
        printf("错误: 用法: 卸载 <挂载点>\n");
        return 1;
    }
    int r = sys_umount_fat(argv[1]);
    if (r == 0) {
        printf("已卸载: %s\n", argv[1]);
        return 0;
    }
    printf("卸载失败: %s\n", r == -1 ? "该点未挂载" : "参数无效");
    return 1;
}

// 网卡 - ifconfig
/* 显示网卡状态 */
static int cmd_ifconfig(int argc, char **argv) {
    (void)argc; (void)argv;
    char buf[1024];
    buf[0] = '\0';
    /* 成功判据为非负且非空 */
    int nr = net_status_query(buf, (int)sizeof(buf));
    if (nr >= 0 && buf[0]) {
        printf("%s", buf);
        if (buf[strlen(buf) - 1] != '\n') printf("\n");
    } else {
        printf("网卡状态: 不可用 —— 内核☴未初始化(net_status_query 返回 %d)\n", nr);
    }
    printf("收发路径: e1000e 驱动(轮询式); 连通性请用 连通 <IP>(真实 ICMP)。\n");
    return 0;
}

// 连通 - ping：真实 ICMP echo
static int cmd_ping(int argc, char **argv) {
    if (argc < 2) {
        printf("错误: 用法: 连通 <主机地址>\n");
        return 1;
    }
    extern int net_ping_start(const char *ipstr);
    extern int net_ping_result(int *rtt_us);
    /* 按原因分别说明 */
    int pr = net_ping_start(argv[1]);
    if (pr != 0) {
        printf("连通 %s: %s\n", argv[1],
               pr == -1 ? "缺少目标地址" :
               pr == -2 ? "地址无效(应形如 10.0.2.2)" :
               pr == -3 ? "内存不足, 无法构造报文" :
                         "发送失败(网卡未就绪或链路不可用)");
        return 1;
    }
    printf("PING %s : 56 data bytes\n", argv[1]);
    int rtt = 0;
    /* 3 秒超时，每 800ms 重发 */
    uint64_t now = platform_get_time_us();
    uint64_t deadline = now + 3000000;
    uint64_t next_retry = now + 800000;
    while (now < deadline) {
        e1000e_poll();                     /* 轮询收包：ARP 应答 + ICMP 回复 */
        int r = net_ping_result(&rtt);
        if (r == 1) {
            printf("64 bytes from %s: icmp_seq=1 ttl=64 time=%d.%03d ms\n",
                   argv[1], rtt / 1000, rtt % 1000);
            printf("--- %s 统计 ---\n", argv[1]);
            printf("1 packets transmitted, 1 received, 0%% packet loss\n");
            return 0;
        }
        if (r < 0) break;                  /* 未在等待（异常） */
        if (now >= next_retry) {
            net_ping_start(argv[1]);       /* 重发 ARP/ICMP */
            next_retry = now + 800000;
        }
        sched_yield();
        now = platform_get_time_us();
    }
    printf("--- %s 统计 ---\n", argv[1]);
    printf("1 packets transmitted, 0 received, 100%% packet loss（超时）\n");
    return 1;
}

// 网络状态 - netstat
static int cmd_netstat(int argc, char **argv) {
    (void)argc; (void)argv;
    /* 读取网络状态 */
    char buf[512];
    if (net_status_query(buf, sizeof(buf)) >= 0) {
        printf("%s\n", buf);
    } else {
        printf("☴未就绪\n");
    }
    return 0;
}

// 网卡发送自检 - nettx
static int cmd_nettx(int argc, char **argv) {
    (void)argc; (void)argv;
    char buf[768];
    if (e1000e_tx_selftest(buf, sizeof(buf)) >= 0)
        printf("%s\n", buf);
    else
        printf("发送自检失败\n");
    return 0;
}

// 窗口管理器 - wm
static int cmd_wm(int argc, char **argv) {
    (void)argc; (void)argv;

    printf("窗口管理器: %s\n", wm_get_version());
    int w = 0, h = 0;
    if (wm_get_display_size(&w, &h) == 0) {
        printf("  分辨率: %dx%d (32bpp ARGB)\n", w, h);
    }
    printf("  窗口数: %d\n", wm_get_window_count());

    /* 渲染一帧并统计 */
    wm_render_frame();
    uint32_t nz = 0, total = 0;
    wm_framebuffer_stats(&nz, &total);
    if (total) {
        uint32_t pct = total ? (nz * 100) / total : 0;
        printf("  帧缓冲: 抽样 %u 点, 非零 %u (%u%% 已绘制)\n",
               (unsigned)total, (unsigned)nz, (unsigned)pct);
    } else {
        printf("  帧缓冲: 未分配（窗口管理器未初始化）\n");
    }
    return 0;
}

// 进入桌面模式 - desktop
/* 运行图形引擎桌面 */
static int cmd_desktop(int argc, char **argv) {
    (void)argc; (void)argv;
    int rc = run_aura_app("run/Aura图形引擎2.0/Aura图形引擎2.0.aua", 0, NULL);
    if (rc == 0) printf("桌面模式：桌面已退出（输入 '终端' 返回命令行）\n");
    else         printf("桌面启动失败(rc=%d)\n", rc);
    return 0;
}

/* 刷新桌面：重新加载 as/桌面.html */
static int cmd_desktop_reload(int argc, char **argv) {
    (void)argc; (void)argv;
    if (!desktop_reload_present()) {
        printf("刷新桌面: 桌面当前不在场（先用 '桌面' 或 '图形' 进入）\n");
        return 0;
    }
    printf("刷新桌面: 正在重新加载 as/桌面.html ...\n");
    desktop_reload();
    printf("刷新桌面: 完成\n");
    return 0;
}

// 返回终端模式 - 终端
static void print_prompt(void);   /* 前向声明 */
static int cmd_console(int argc, char **argv) {
    (void)argc; (void)argv;
    fbcon_resume();                              /* 恢复 fbcon 渲染 */
    if (fbcon_is_initialized()) {
        fbcon_clear();
        shell_decor_mark_dirty();    /* GUI 折叠过控制台, 装饰必须重画 */
    }
    print_prompt();
    return 0;
}

// 路由 - route
/* 读取路由信息 */
static int cmd_route(int argc, char **argv) {
    (void)argc; (void)argv;
    char buf[1024];
    if (net_status_query(buf, sizeof(buf)) >= 0) {
        printf("%s\n", buf);
        return 0;
    }
    printf("(网络栈未就绪)\n");
    return 1;
}

// 内存 - free
extern uint64_t mem_phys_usable_bytes(void);   /* 内核导出: 引导器报告的可用物理内存 */
static int cmd_free(int argc, char **argv) {
    (void)argc; (void)argv;
    /* 读取真实内存统计 */
    uint64_t total = mem_get_total_bytes();
    uint64_t freeb = mem_get_free_bytes();
    uint64_t used  = (total > freeb) ? (total - freeb) : 0;
    printf("           总计K      已用K      空闲K   已用%%\n");
    printf("内存:  %9lu  %9lu  %9lu   %3lu%%\n",
           (unsigned long)(total / 1024), (unsigned long)(used / 1024),
           (unsigned long)(freeb / 1024),
           (unsigned long)(total ? (used * 100 / total) : 0));
    printf("(无交换分区; 数据源: 内核内存管理)\n");
    /* 如实说明"为什么 4GB 机器只显示 2.x GB": 页池只覆盖高半区直接映射窗口能到的那部分。
       ulib 的 printf 不支持 l/ll 长度修饰符, 一律按 MB 用 %u 输出。 */
    {
        uint64_t phys = mem_phys_usable_bytes();
        unsigned pphys = (unsigned)(phys / 1048576ULL);
        unsigned ptotal = (unsigned)(total / 1048576ULL);
        if (pphys > ptotal) {
            printf("物理可用 %u MB, 其中 %u MB 未纳入内核页池\n",
                   pphys, pphys - ptotal);
            printf("原因: 高半区直接映射窗口只覆盖物理 0~2GB(窗口长 2GB, 与内核链接基址绑定);\n");
            printf("      物理 >4GB 的部分由高半区 2MB 大页补充。\n");
        }
    }
    return 0;
}

// 同步 - sync
static int cmd_sync(int argc, char **argv) {
    (void)argc; (void)argv;
    /* 无写回队列，无需同步 */
    printf("本系统无块缓冲/写回队列: 文件系统在内存, 磁盘写入直接落盘,\n");
    printf("不存在待同步数据 —— 未执行操作, 也无需执行。\n");
    return 0;
}

// ==================== AuraOS专属命令补充实现 ====================

/* 看系统/看硬件/看用户：列出对应目录 */
static int cmd_list_system(int argc, char **argv) {
    (void)argc; (void)argv;
    char *args[2];
    args[0] = (char *)"列举";
    args[1] = (char *)tf_path_dir(1);   /* 系统目录 */
    return cmd_list(2, args);
}

static int cmd_list_hardware(int argc, char **argv) {
    (void)argc; (void)argv;
    char *args[2];
    args[0] = (char *)"列举";
    args[1] = (char *)tf_path_dir(1);   /* 归入系统目录 */
    return cmd_list(2, args);
}

static int cmd_list_users(int argc, char **argv) {
    (void)argc; (void)argv;
    char *args[2];
    args[0] = (char *)"列举";
    args[1] = (char *)tf_path_dir(4);   /* 用户目录 */
    return cmd_list(2, args);
}

/* 运行时间 */
static int cmd_uptime(int argc, char **argv) {
    (void)argc; (void)argv;
    uint64_t sec = sys_uptime_ms() / 1000;
    printf("AuraOS 运行中\n");
    printf("运行时间: %02lu:%02lu:%02lu\n",
           (unsigned long)(sec / 3600), (unsigned long)((sec % 3600) / 60),
           (unsigned long)(sec % 60));
    printf("任务总数: %u\n", sched_task_count());
    printf("上下文切换: %u 次\n", (unsigned)sched_ctx_switches());
    return 0;
}

// 进命令 - 进入命令文件目录
static int cmd_enter_command(int argc, char **argv) {
    (void)argc; (void)argv;
    kfree(g_shell.current_dir);
    g_shell.current_dir = cmd_strdup(tf_path_dir(2));   /* 命令目录 */
    printf("进入命令文件目录\n");
    return 0;
}

// 进软件 - 进入软件文件目录
static int cmd_enter_software(int argc, char **argv) {
    (void)argc; (void)argv;
    kfree(g_shell.current_dir);
    g_shell.current_dir = cmd_strdup(tf_path_dir(3));   /* 软件目录 */
    printf("进入软件文件目录\n");
    return 0;
}

// 进文档 - 进入文档目录
static int cmd_enter_docs(int argc, char **argv) {
    (void)argc; (void)argv;
    kfree(g_shell.current_dir);
    g_shell.current_dir = cmd_strdup(tf_path_dir(7));   /* 文档目录 */
    printf("进入文档目录\n");
    return 0;
}

// 进下载 - 进入下载目录
static int cmd_enter_downloads(int argc, char **argv) {
    (void)argc; (void)argv;
    kfree(g_shell.current_dir);
    g_shell.current_dir = cmd_strdup(tf_path_dir(8));   /* 下载目录 */
    printf("进入下载目录\n");
    return 0;
}

// 看中断 - 查看中断信息
static int cmd_irq_info(int argc, char **argv) {
    (void)argc; (void)argv;
    printf("=== 中断信息 ===\n");
    printf("中断号  中断次数  设备\n");
    printf("------  --------  ----\n");
    /* 真实中断计数 */
    printf(" 32    %-9u  定时器(APIC, handle_irq 接管)\n", get_irq_count(32));
    return 0;
}

// ==================== 控制命令补充实现 ====================

/* 判定是否还需要续行 */
static int needs_more_input(const char *line) {
    static char buf[MAX_CMD_LEN];
    snprintf(buf, sizeof(buf), "%s", line);
    int depth = 0;
    char *p = buf;
    for (;;) {
        int op = SEG_END;
        char *s = seg_take(&p, &op, 0);
        if (!seg_is_blank(s)) {
            if (kw_is(s, "if") || kw_is(s, "for") || kw_is(s, "while") ||
                kw_is(s, "until") || kw_is(s, "case")) depth++;
            else if (kw_is(s, "fi") || kw_is(s, "done") || kw_is(s, "esac")) depth--;
            else if (s[0] == '{') depth++;
            else if (kw_is(s, "}")) depth--;
        }
        if (op == SEG_END) break;
    }
    if (depth > 0) return 1;
    int n = (int)strlen(line);
    while (n > 0 && (line[n - 1] == ' ' || line[n - 1] == '\t')) n--;
    if (n >= 2 && ((line[n - 1] == '&' && line[n - 2] == '&') ||
                   (line[n - 1] == '|' && line[n - 2] == '|'))) return 1;
    if (n >= 1 && line[n - 1] == '|') return 1;
    return 0;
}
/* 拼接续行 */
static void join_line(char *dst, const char *more, int cap) {
    int n = (int)strlen(dst);
    while (n > 0 && (dst[n - 1] == ' ' || dst[n - 1] == '\t')) n--;
    int tail_op = (n >= 1 && (dst[n - 1] == '&' || dst[n - 1] == '|'));
    acc_cat(dst, cap, tail_op ? " " : "; ");
    acc_cat(dst, cap, more);
}
/* 从 fd 读一行。0 = EOF */
static int read_phys_line(int fd, char *out, int cap) {
    int used = 0;
    out[0] = '\0';
    for (;;) {
        char ch;
        long n = sys_read(fd, &ch, 1);
        if (n <= 0) { out[used] = '\0'; return used > 0 ? 1 : 0; }
        if (ch == '\r') continue;
        if (ch == '\n') break;
        if (used < cap - 1) out[used++] = ch;
    }
    out[used] = '\0';
    return 1;
}

/* here-doc 预处理（<<DELIM … DELIM） */
static char g_hd_tmp[520];                 /* here-doc 临时文件 */
static int  g_hd_used = 0;
#define HD_MAX_LINES 1000

static int hd_next_line(int src, int fd, char *out, int cap) {
    if (src == 1) {                        /* 交互式: 走键盘(带行编辑) */
        input_line_begin(0);               /* here-doc 无提示符 */
        if (kbd_getline(out, cap) < 0) return 0;
        out[strcspn(out, "\n")] = '\0';
        return 1;
    }
    return read_phys_line(fd, out, cap);   /* 脚本: 走 fd */
}
/* 登记待清理临时文件 */
static void hd_register_tmp(const char *path) {
    snprintf(g_hd_tmp, sizeof(g_hd_tmp), "%s", path);
    g_hd_used = 1;
}
static void hd_cleanup(void) {
    if (g_hd_used) { sys_unlink(g_hd_tmp); g_hd_used = 0; }
}
/* 0=无 here-doc, 1=已替换, -1=语法错 */
static int splice_heredoc(char *line, int cap, int src, int fd) {
    int in_s = 0, in_d = 0;
    char *p = line, *hit = NULL;
    while (*p) {
        if (in_s) { if (*p == '\'') in_s = 0; p++; continue; }
        if (in_d) { if (*p == '"') in_d = 0; p++; continue; }
        if (*p == '\'') { in_s = 1; p++; continue; }
        if (*p == '"') { in_d = 1; p++; continue; }
        if (p[0] == '<' && p[1] == '<' && p[2] == '<') { p += 3; continue; }   /* <<< 不是 here-doc */
        if (p[0] == '<' && p[1] == '<') { hit = p; break; }
        p++;
    }
    if (!hit) return 0;
    char *q = hit + 2;
    while (*q == ' ' || *q == '\t') q++;
    char delim[128];
    int dn = 0;
    char qc = 0;
    if (*q == '\'' || *q == '"') { qc = *q; q++; }
    while (*q) {
        if (qc) { if (*q == qc) break; }
        else if (*q == ' ' || *q == '\t' || *q == ';' || *q == '|' || *q == '&') break;
        if (dn < 127) delim[dn++] = *q;
        q++;
    }
    delim[dn] = '\0';
    if (qc && *q == qc) q++;
    if (!delim[0]) { err_puts("here-doc: 缺少结束分隔符\n"); return -1; }

    const char *home = tf_home_dir();
    char tmp[520];
    snprintf(tmp, sizeof(tmp), "%s/.hd_heredoc", home ? home : "");
    sys_unlink(tmp);
    sys_create_file(tmp);
    int tfd = sys_open(tmp, 0x241, 0644);
    if (tfd < 0) { err_puts("here-doc: 无法创建临时文件\n"); return -1; }
    char ln[MAX_CMD_LEN];
    int lines = 0;
    while (hd_next_line(src, fd, ln, MAX_CMD_LEN)) {
        char t[128];
        snprintf(t, sizeof(t), "%s", ln);
        trim_whitespace(t);
        if (strcmp(t, delim) == 0) break;                 /* 结束分隔符 */
        sys_write(tfd, ln, (size_t)strlen(ln));
        sys_write(tfd, "\n", 1);
        if (++lines >= HD_MAX_LINES) {
            err_puts("here-doc: 内容超过 1000 行, 已中止收集\n");
            break;
        }
    }
    sys_close(tfd);
    hd_register_tmp(tmp);
    /* 就地替换 `<<DELIM` → `<tmp` */
    char tail[MAX_CMD_LEN];
    snprintf(tail, sizeof(tail), "%s", q);
    snprintf(hit, (size_t)(cap - (int)(hit - line)), "<%s%s", tmp, tail);
    return 1;
}

/* shell 脚本执行模型 */

/* 交互读一行 */
static int sh_getline(char *buf, int cap) {
    input_line_begin(0);                   /* 脚本交互读行: 无提示符 */
    return kbd_getline(buf, cap);
}

/* 去掉行内注释与首尾空白 */
static void strip_comment(char *s) {
    int in_s = 0, in_d = 0;
    for (char *t = s; *t; t++) {
        if (in_s) { if (*t == '\'') in_s = 0; continue; }
        if (in_d) { if (*t == '"') in_d = 0; continue; }
        if (*t == '\'') { in_s = 1; continue; }
        if (*t == '"')  { in_d = 1; continue; }
        if (*t == '#') { *t = '\0'; break; }
    }
    trim_whitespace(s);
}

/* 路径是否存在 */
static int p_exists(const char *p) {
    char r[520];
    resolve_copy(p, r, sizeof(r));
    int fd = sys_open(r, 0, 0);
    if (fd >= 0) { sys_close(fd); return 1; }
    struct dir_items it[2];
    return (dir_collect(r, it, 2) >= 0) ? 1 : 0;
}
static int p_isdir(const char *p) {
    char r[520];
    resolve_copy(p, r, sizeof(r));
    struct dir_items it[2];
    return (dir_collect(r, it, 2) >= 0) ? 1 : 0;
}
static int p_size(const char *p, long *out) {
    char r[520];
    resolve_copy(p, r, sizeof(r));
    int fd = sys_open(r, 0, 0);
    if (fd < 0) return 0;
    off_t sz = sys_lseek(fd, 0, 2);          /* SEEK_END: 直接取长度 */
    sys_close(fd);
    if (out) *out = (sz > 0) ? (long)sz : 0;
    return 1;
}

/* 执行脚本（当前上下文） */
static int cmd_source(int argc, char **argv) {
    if (argc < 2) { err_puts("用法: source <脚本文件> [参数...]\n"); return 2; }
    char path[520];
    resolve_copy(argv[1], path, sizeof(path));
    int fd = sys_open(path, 0, 0);
    if (fd < 0) {
        char m[560];
        snprintf(m, sizeof(m), "source: 无法打开: %s\n", path);
        err_puts(m);
        return 1;
    }
    if (g_shell.loop_depth >= 16) { err_puts("source: 递归过深(>16)\n"); sys_close(fd); return 1; }

    char *save_args[MAX_POS_ARGS];
    int   save_n = g_shell.pos_count;
    char *save0  = g_shell.script_name;
    for (int i = 0; i < MAX_POS_ARGS; i++) save_args[i] = NULL;
    for (int i = 0; i < save_n && i < MAX_POS_ARGS; i++) save_args[i] = g_shell.pos_args[i];
    for (int i = 0; i < MAX_POS_ARGS; i++) g_shell.pos_args[i] = NULL;
    g_shell.pos_count = 0;
    for (int i = 2; i < argc && g_shell.pos_count < MAX_POS_ARGS; i++)
        g_shell.pos_args[g_shell.pos_count++] = cmd_strdup(argv[i]);
    g_shell.script_name = cmd_strdup(path);
    g_shell.loop_depth++;
    g_source_depth++;

    char lbuf[MAX_CMD_LEN];                    /* 每层 source 各用一份, 支持嵌套 */
    int last = g_shell.exit_code;
    while (read_phys_line(fd, lbuf, MAX_CMD_LEN)) {
        strip_comment(lbuf);
        /* 拼接多行结构 */
        while (needs_more_input(lbuf)) {
            char more[MAX_CMD_LEN];
            if (!read_phys_line(fd, more, MAX_CMD_LEN)) break;
            strip_comment(more);
            join_line(lbuf, more, MAX_CMD_LEN);
        }
        splice_heredoc(lbuf, MAX_CMD_LEN, 0, fd);      /* 处理 here-doc */
        if (*lbuf) {
            if (g_shell.opt_xtrace) printf("+ %s\n", lbuf);
            last = run_line(lbuf);
            if (last != 0 && g_shell.opt_errexit) break;   /* 与 run_line 返回值保持一致 */
            if (g_func_return) break;                  /* return: 结束脚本 */
        }
    }
    sys_close(fd);

    g_func_return = 0;
    g_source_depth--;
    g_shell.loop_depth--;
    for (int i = 0; i < g_shell.pos_count; i++) if (g_shell.pos_args[i]) kfree(g_shell.pos_args[i]);
    for (int i = 0; i < MAX_POS_ARGS; i++) g_shell.pos_args[i] = NULL;
    for (int i = 0; i < save_n && i < MAX_POS_ARGS; i++) g_shell.pos_args[i] = save_args[i];
    g_shell.pos_count = save_n;
    if (g_shell.script_name) kfree(g_shell.script_name);
    g_shell.script_name = save0;
    g_shell.exit_code = last;
    return last;
}

/* 拼接参数后执行 */
static int cmd_eval(int argc, char **argv) {
    if (argc < 2) return 0;
    char buf[MAX_CMD_LEN];                     /* 每层 eval 各用一份, 支持嵌套 */
    int off = 0;
    buf[0] = '\0';
    for (int i = 1; i < argc; i++) {
        int n = snprintf(buf + off, (size_t)(sizeof(buf) - off), "%s%s",
                         (i > 1) ? " " : "", argv[i]);
        if (n < 0 || off + n >= (int)sizeof(buf) - 1) { off = (int)sizeof(buf) - 1; break; }
        off += n;
    }
    return run_line(buf);
}

/* 左移位置参数 */
static int cmd_shift(int argc, char **argv) {
    int n = (argc > 1) ? simple_atoi(argv[1]) : 1;
    if (n < 0) n = 0;
    if (n > g_shell.pos_count) n = g_shell.pos_count;
    for (int i = 0; i < n; i++) if (g_shell.pos_args[i]) kfree(g_shell.pos_args[i]);
    int keep = g_shell.pos_count - n;
    for (int i = 0; i < keep; i++) g_shell.pos_args[i] = g_shell.pos_args[i + n];
    for (int i = keep; i < MAX_POS_ARGS; i++) g_shell.pos_args[i] = NULL;
    g_shell.pos_count = keep;
    return 0;
}

static int cmd_true(int argc, char **argv)  { (void)argc; (void)argv; return 0; }
static int cmd_false(int argc, char **argv) { (void)argc; (void)argv; return 1; }
static int cmd_colon(int argc, char **argv) { (void)argc; (void)argv; return 0; }
/* 循环控制 */
static int cmd_break(int argc, char **argv)    {
    int n = (argc > 1) ? simple_atoi(argv[1]) : 1;
    g_shell.loop_break = (n > 0) ? n : 1;
    return 0;
}
static int cmd_continue(int argc, char **argv) {
    int n = (argc > 1) ? simple_atoi(argv[1]) : 1;
    g_shell.loop_continue = (n > 0) ? n : 1;
    return 0;
}

/* 撤销别名 */
static int cmd_unalias(int argc, char **argv) {
    if (argc < 2) { err_puts("用法: unalias <别名>... | unalias -a\n"); return 2; }
    if (strcmp(argv[1], "-a") == 0) {
        for (int i = 0; i < g_shell.alias_count; i++) {
            if (g_shell.aliases[i].name)  kfree(g_shell.aliases[i].name);
            if (g_shell.aliases[i].value) kfree(g_shell.aliases[i].value);
            g_shell.aliases[i].name = NULL;
            g_shell.aliases[i].value = NULL;
        }
        g_shell.alias_count = 0;
        return 0;
    }
    for (int i = 1; i < argc; i++) {
        for (int k = 0; k < g_shell.alias_count; k++) {
            if (strcmp(g_shell.aliases[k].name, argv[i]) == 0) {
                if (g_shell.aliases[k].name)  kfree(g_shell.aliases[k].name);
                if (g_shell.aliases[k].value) kfree(g_shell.aliases[k].value);
                for (int j = k; j < g_shell.alias_count - 1; j++)
                    g_shell.aliases[j] = g_shell.aliases[j + 1];
                g_shell.alias_count--;
                break;
            }
        }
    }
    return 0;
}

/* set: -e/-u/-x/-o pipefail; 无参列变量; 带 = 则赋值 */
static int cmd_set(int argc, char **argv) {
    if (argc < 2) return cmd_export(0, NULL);
    for (int i = 1; i < argc; i++) {
        const char *a = argv[i];
        if (strcmp(a, "-e") == 0) g_shell.opt_errexit = 1;
        else if (strcmp(a, "+e") == 0) g_shell.opt_errexit = 0;
        else if (strcmp(a, "-u") == 0) g_shell.opt_nounset = 1;
        else if (strcmp(a, "+u") == 0) g_shell.opt_nounset = 0;
        else if (strcmp(a, "-x") == 0) g_shell.opt_xtrace = 1;
        else if (strcmp(a, "+x") == 0) g_shell.opt_xtrace = 0;
        else if (strcmp(a, "-o") == 0 && i + 1 < argc) {
            if (strcmp(argv[++i], "pipefail") == 0) g_shell.opt_pipefail = 1;
        } else if (strcmp(a, "+o") == 0 && i + 1 < argc) {
            if (strcmp(argv[++i], "pipefail") == 0) g_shell.opt_pipefail = 0;
        } else if (strchr(a, '=')) {
            char kv[256];
            snprintf(kv, sizeof(kv), "%s", a);
            char *eq = strchr(kv, '=');
            *eq = '\0';
            set_env(kv, eq + 1);
        } else {
            char m[160];
            snprintf(m, sizeof(m), "set: 未知选项: %s\n", a);
            err_puts(m);
            return 2;
        }
    }
    return 0;
}

/* 文件与字符串条件判断 */
static int tst_or(char **a, int n, int *ip, int *bad);
static int tst_prim(char **a, int n, int *ip, int *bad) {
    if (*ip >= n) { *bad = 1; return 1; }
    const char *t = a[*ip];
    if (strcmp(t, "!") == 0) {
        (*ip)++;
        return tst_prim(a, n, ip, bad) ? 0 : 1;
    }
    if (strcmp(t, "(") == 0) {
        (*ip)++;
        int r = tst_or(a, n, ip, bad);
        if (*ip < n && strcmp(a[*ip], ")") == 0) (*ip)++;
        else *bad = 1;
        return r;
    }
    if (*ip + 1 < n) {
        const char *op = t, *arg = a[*ip + 1];
        int r;
        if (strcmp(op, "-n") == 0) { r = arg[0] ? 0 : 1; (*ip) += 2; return r; }
        if (strcmp(op, "-z") == 0) { r = arg[0] ? 1 : 0; (*ip) += 2; return r; }
        if (strcmp(op, "-e") == 0 || strcmp(op, "-a") == 0) { r = p_exists(arg) ? 0 : 1; (*ip) += 2; return r; }
        if (strcmp(op, "-d") == 0) { r = p_isdir(arg) ? 0 : 1; (*ip) += 2; return r; }
        if (strcmp(op, "-f") == 0) { r = (p_exists(arg) && !p_isdir(arg)) ? 0 : 1; (*ip) += 2; return r; }
        if (strcmp(op, "-s") == 0) {
            long sz = 0;
            r = (p_size(arg, &sz) && sz > 0) ? 0 : 1;
            (*ip) += 2;
            return r;
        }
        if (strcmp(op, "-r") == 0 || strcmp(op, "-w") == 0) { r = p_exists(arg) ? 0 : 1; (*ip) += 2; return r; }
    }
    if (*ip + 2 < n) {
        const char *x = a[*ip], *op = a[*ip + 1], *y = a[*ip + 2];
        int r = -1;
        if (strcmp(op, "=") == 0 || strcmp(op, "==") == 0) r = strcmp(x, y) ? 1 : 0;
        else if (strcmp(op, "!=") == 0) r = strcmp(x, y) ? 0 : 1;
        else {
            int ix = simple_atoi(x), iy = simple_atoi(y);
            if (strcmp(op, "-eq") == 0) r = (ix == iy) ? 0 : 1;
            else if (strcmp(op, "-ne") == 0) r = (ix != iy) ? 0 : 1;
            else if (strcmp(op, "-lt") == 0) r = (ix <  iy) ? 0 : 1;
            else if (strcmp(op, "-le") == 0) r = (ix <= iy) ? 0 : 1;
            else if (strcmp(op, "-gt") == 0) r = (ix >  iy) ? 0 : 1;
            else if (strcmp(op, "-ge") == 0) r = (ix >= iy) ? 0 : 1;
        }
        if (r >= 0) { (*ip) += 3; return r; }
    }
    int r = t[0] ? 0 : 1;
    (*ip)++;
    return r;
}
static int tst_and(char **a, int n, int *ip, int *bad) {
    int r = tst_prim(a, n, ip, bad);
    while (*ip < n && strcmp(a[*ip], "-a") == 0) {
        (*ip)++;
        int q = tst_prim(a, n, ip, bad);
        r = (r == 0 && q == 0) ? 0 : 1;
    }
    return r;
}
static int tst_or(char **a, int n, int *ip, int *bad) {
    int r = tst_and(a, n, ip, bad);
    while (*ip < n && strcmp(a[*ip], "-o") == 0) {
        (*ip)++;
        int q = tst_and(a, n, ip, bad);
        r = (r == 0 || q == 0) ? 0 : 1;
    }
    return r;
}
static int cmd_test(int argc, char **argv) {
    int n = argc - 1;
    char **a = argv + 1;
    if (n > 0 && strcmp(a[n - 1], "]") == 0) n--;
    if (n <= 0) return 1;
    int ip = 0, bad = 0;
    int r = tst_or(a, n, &ip, &bad);
    if (bad || ip != n) { err_puts("test: 不支持的表达式形式\n"); return 2; }
    return r;
}

/* 读一行分配到变量 */
static int cmd_read(int argc, char **argv) {
    int raw = 0, arr = 0, maxn = 0, tim = -1;
    int start = 1;
    const char *arrname = NULL;
    while (start < argc && argv[start][0] == '-' && argv[start][1]) {
        const char *a = argv[start];
        if (strcmp(a, "-r") == 0) { raw = 1; start++; }
        else if (strcmp(a, "-a") == 0 && start + 1 < argc) { arr = 1; arrname = argv[start + 1]; start += 2; }
        else if (strcmp(a, "-n") == 0 && start + 1 < argc) { maxn = simple_atoi(argv[start + 1]); start += 2; }
        else if (strcmp(a, "-t") == 0 && start + 1 < argc) { tim = simple_atoi(argv[start + 1]); start += 2; }
        else if (strcmp(a, "-p") == 0 && start + 1 < argc) { printf("%s", argv[start + 1]); start += 2; }
        else if (strcmp(a, "-d") == 0 && start + 1 < argc) { start += 2; }
        else if (strcmp(a, "-s") == 0) { start++; }
        else break;
    }
    static char line[512];
    int timed_out = 0;
    if (tim >= 0) {                          /* 超时模式: 逐字符轮询 */
        int h0 = 0, m0 = 0, s0 = 0;
        time_get_now(&h0, &m0, &s0);
        long t0 = (long)h0 * 3600 + m0 * 60 + s0;
        int n = 0;
        for (;;) {
            int c = kbd_read_char();
            if (c == -1) {
                int h = 0, m = 0, s = 0;
                time_get_now(&h, &m, &s);
                if ((long)h * 3600 + m * 60 + s - t0 >= tim) { timed_out = (n == 0); break; }
                sched_yield();
                continue;
            }
            if (c == '\n' || c == '\r') break;
            if (n < (int)sizeof(line) - 1) line[n++] = (char)c;
            if (maxn > 0 && n >= maxn) break;
        }
        line[n] = '\0';
        if (timed_out) return 1;
    } else {
        if (sh_getline(line, sizeof(line)) < 0) return 1;
        line[strcspn(line, "\n")] = '\0';
    }
    if (maxn > 0 && (int)strlen(line) > maxn) line[maxn] = '\0';
    if (!raw) {                              /* 默认去掉反斜杠 */
        char t[512];
        int tn = 0;
        for (int k = 0; line[k] && tn < 511; k++) {
            if (line[k] == '\\' && line[k + 1]) { t[tn++] = line[k + 1]; k++; }
            else if (line[k] != '\\') t[tn++] = line[k];
        }
        t[tn] = '\0';
        snprintf(line, sizeof(line), "%s", t);
    }
    if (arr) {
        char *p = line;
        int idx = 0;
        while (*p) {
            while (*p == ' ' || *p == '\t') p++;
            if (!*p) break;
            char *s = p;
            while (*p && *p != ' ' && *p != '\t') p++;
            char sv = *p;
            *p = '\0';
            char key[160];
            snprintf(key, sizeof(key), "%s[%d]", arrname, idx++);
            set_env(key, s);
            *p = sv;
            if (!sv) break;
        }
        return 0;
    }
    if (start >= argc) { set_env("REPLY", line); return 0; }
    char *p = line;
    for (int v = start; v < argc; v++) {
        while (*p == ' ' || *p == '\t') p++;
        char *s = p;
        if (v == argc - 1) {                 /* 最后一变量取剩余 */
            char *e = p + strlen(p);
            while (e > p && (e[-1] == ' ' || e[-1] == '\t')) e--;
            char sv = *e;
            *e = '\0';
            set_env(argv[v], s);
            *e = sv;
            break;
        }
        while (*p && *p != ' ' && *p != '\t') p++;
        char sv = *p;
        *p = '\0';
        set_env(argv[v], s);
        *p = sv;
        if (!sv) break;
    }
    return 0;
}

/* 绕过别名直查命令表 */
static struct cmd_entry *find_cmd_exact(const char *name) {
    for (int i = 0; cmd_table[i].name; i++) {
        if (strcmp(cmd_table[i].name, name) == 0) return &cmd_table[i];
        if (cmd_table[i].alias && strcmp(cmd_table[i].alias, name) == 0) return &cmd_table[i];
    }
    return NULL;
}
static struct cmd_entry *tbl_by_name(const char *name) {
    for (int i = 0; cmd_table[i].name; i++)
        if (strcmp(cmd_table[i].name, name) == 0) return &cmd_table[i];
    return NULL;
}
static struct cmd_entry *tbl_by_alias(const char *name) {
    for (int i = 0; cmd_table[i].name; i++)
        if (cmd_table[i].alias && strcmp(cmd_table[i].alias, name) == 0) return &cmd_table[i];
    return NULL;
}
static int cmd_file_path(const char *name, char *out, int cap) {
    if (strchr(name, '/')) {
        snprintf(out, (size_t)cap, "%s", name);
        return p_exists(out) ? 0 : 1;
    }
    snprintf(out, (size_t)cap, "run/命令/%s.ml", name);
    return p_exists(out) ? 0 : 1;
}
static int lookup_show(const char *name, int verbose) {
    const char *ua = get_alias(name);
    if (ua) {
        if (verbose) printf("%s 是别名，指向 '%s'\n", name, ua);
        else printf("%s\n", ua);
        return 0;
    }
    if (func_index(name) >= 0) {
        if (verbose) printf("%s 是函数\n", name);
        else printf("%s\n", name);
        return 0;
    }
    struct cmd_entry *e = tbl_by_name(name);
    if (e) {
        if (verbose) printf("%s 是内置命令\n", name);
        else printf("%s\n", name);
        return 0;
    }
    e = tbl_by_alias(name);
    if (e) {
        if (verbose) printf("%s 是 '%s' 的别名\n", name, e->name);
        else printf("%s\n", e->name);
        return 0;
    }
    char path[192];
    if (cmd_file_path(name, path, (int)sizeof(path)) == 0) {
        if (verbose) printf("%s 是 %s\n", name, path);
        else printf("%s\n", path);
        return 0;
    }
    if (verbose) printf("%s: 未找到\n", name);
    return 1;
}
static int cmd_command(int argc, char **argv) {
    if (argc < 2) { printf("用法: command [-v|-V] <命令> [参数...]\n"); return 0; }
    int i = 1, vflag = 0;
    while (i < argc && argv[i][0] == '-') {
        if (strcmp(argv[i], "-v") == 0) { vflag = 1; i++; break; }
        if (strcmp(argv[i], "-V") == 0) { vflag = 2; i++; break; }
        if (strcmp(argv[i], "-p") == 0) { i++; continue; }
        break;
    }
    if (vflag) {
        int rc = 0;
        for (; i < argc; i++)
            if (lookup_show(argv[i], vflag == 2)) rc = 1;
        return rc;
    }
    if (i >= argc) return 0;
    struct cmd_entry *e = find_cmd_exact(argv[i]);
    if (e && e->func) return e->func(argc - i, argv + i);
    return run_user_app(argv[i], argc - i, argv + i);
}

// 取消 - unset
static void func_remove(const char *name) {
    for (int i = 0; i < g_shell.func_count; i++) {
        if (g_shell.funcs[i].name && strcmp(g_shell.funcs[i].name, name) == 0) {
            kfree(g_shell.funcs[i].name);
            kfree(g_shell.funcs[i].body);
            for (int j = i; j < g_shell.func_count - 1; j++) g_shell.funcs[j] = g_shell.funcs[j + 1];
            g_shell.func_count--;
            return;
        }
    }
}
static int cmd_unset(int argc, char **argv) {
    int fmode = 0, vmode = 0, i = 1;
    for (; i < argc; i++) {
        if (strcmp(argv[i], "-f") == 0) fmode = 1;
        else if (strcmp(argv[i], "-v") == 0) vmode = 1;
        else break;
    }
    for (; i < argc; i++) {
        if (fmode) { func_remove(argv[i]); continue; }
        if (vmode) {
            if (var_is_ro(argv[i])) { err_puts("unset: 只读变量不可删除\n"); continue; }
            unset_env(argv[i]);
            continue;
        }
        if (get_env(argv[i])) {
            if (var_is_ro(argv[i])) { err_puts("unset: 只读变量不可删除\n"); continue; }
            unset_env(argv[i]);
        } else                 func_remove(argv[i]);
    }
    return 0;
}

// ==================== 文本处理命令实现 ====================

// 统计 - wc
/* 统计行/词/字节 */
static void wc_stream(int fd, long *plines, long *pwords, long *pbytes) {
    static char buf[1024];
    long lines = 0, words = 0, bytes = 0;
    int in_word = 0;
    long n;
    while ((n = sys_read(fd, buf, sizeof(buf))) > 0) {
        for (long i = 0; i < n; i++) {
            char c = buf[i];
            bytes++;
            if (c == '\n') lines++;
            if (c == ' ' || c == '\t' || c == '\n' || c == '\r') {
                in_word = 0;
            } else if (!in_word) {
                in_word = 1;
                words++;
            }
        }
    }
    *plines = lines; *pwords = words; *pbytes = bytes;
}
static int cmd_wc(int argc, char **argv) {
    /* 读标准输入 */
    int flag_l = 0, flag_w = 0, flag_c = 0;
    int start = 1;
    // 解析选项
    while (start < argc && argv[start][0] == '-') {
        if (strchr(argv[start], 'l')) flag_l = 1;
        if (strchr(argv[start], 'w')) flag_w = 1;
        if (strchr(argv[start], 'c')) flag_c = 1;
        start++;
    }
    if (!flag_l && !flag_w && !flag_c) flag_l = flag_w = flag_c = 1;
    if (start >= argc) {                    /* 读取标准输入 */
        long l = 0, w = 0, b = 0;
        wc_stream(0, &l, &w, &b);
        if (flag_l) printf("%8ld ", l);
        if (flag_w) printf("%8ld ", w);
        if (flag_c) printf("%8ld ", b);
        printf("-\n");
        return 0;
    }
    for (int i = start; i < argc; i++) {
        char pbuf[512];
        resolve_copy(argv[i], pbuf, sizeof(pbuf));
        int fd = sys_open(pbuf, 0, 0);
        if (fd < 0) { printf("wc: 无法打开: %s\n", pbuf); continue; }
        long l = 0, w = 0, b = 0;
        wc_stream(fd, &l, &w, &b);
        sys_close(fd);
        if (flag_l) printf("%8ld ", l);
        if (flag_w) printf("%8ld ", w);
        if (flag_c) printf("%8ld ", b);
        printf("%s\n", pbuf);
    }
    return 0;
}

// 排序 - sort
/* 行缓冲共享池（sort/shuf/paste/diff 共用） */
#define LPOOL_ROWS 512
#define LPOOL_COLS 256
static char g_lpool_a[LPOOL_ROWS][LPOOL_COLS];
static char g_lpool_b[LPOOL_ROWS][LPOOL_COLS];

/* 读全部行排序输出；-r -n -u */
static int sort_read_lines(int fd, char lines[][256], int max, int *pn) {
    static char buf[1024];
    int n = 0, li = 0, cut = 0, over = 0;
    char cur[256];
    long r;
    while ((r = sys_read(fd, buf, sizeof(buf))) > 0) {
        for (long i = 0; i < r; i++) {
            char c = buf[i];
            if (c == '\n') {
                if (over) { cut = 1; over = 0; }  /* 行超长: 只留前 255 字节 */
                cur[li] = '\0';
                if (n < max) snprintf(lines[n++], 256, "%s", cur);
                else cut = 1;                    /* 行数超上限 */
                li = 0;
            } else if (li < 255) {
                cur[li++] = c;
            } else {
                over = 1;                        /* 余部丢弃, 不拆成新行 */
            }
        }
    }
    if (li > 0) {
        if (over) cut = 1;
        if (n < max) { cur[li] = '\0'; snprintf(lines[n++], 256, "%s", cur); }
        else cut = 1;
    }
    if (cut) err_puts("提示: 有超长行或行数超过上限, 排序结果可能不完整\n");
    *pn = n;
    return 0;
}
static long sort_num(const char *s) {
    long v = 0;
    int neg = 0;
    while (*s == ' ' || *s == '\t') s++;
    if (*s == '-') { neg = 1; s++; }
    while (*s >= '0' && *s <= '9') v = v * 10 + (*s++ - '0');
    return neg ? -v : v;
}
static int cmd_sort(int argc, char **argv) {
    /* 无文件则读标准输入 */
    int reverse = 0, numeric = 0, uniq = 0;
    int start = 1;
    while (start < argc && argv[start][0] == '-') {
        if (strchr(argv[start], 'r')) reverse = 1;
        if (strchr(argv[start], 'n')) numeric = 1;
        if (strchr(argv[start], 'u')) uniq = 1;
        start++;
    }
    char (*lines)[256] = g_lpool_a;      /* 共享行缓冲 */
    int n = 0;
    if (start >= argc) {
        sort_read_lines(0, lines, 512, &n);          /* stdin(管道/重定向) */
    } else {
        char pbuf[512];
        resolve_copy(argv[start], pbuf, sizeof(pbuf));
        int fd = sys_open(pbuf, 0, 0);
        if (fd < 0) { printf("sort: 无法打开: %s\n", pbuf); return 1; }
        sort_read_lines(fd, lines, 512, &n);
        sys_close(fd);
    }
    /* 按下标排序 */
    static int idx[512];
    if (n > 512) n = 512;
    for (int i = 0; i < n; i++) idx[i] = i;

    for (int i = 0; i < n - 1; i++) {
        for (int j = 0; j < n - 1 - i; j++) {
            const char *sa = lines[idx[j]], *sb = lines[idx[j + 1]];
            int cmp;
            if (numeric) {
                long a = sort_num(sa), b = sort_num(sb);
                cmp = (a > b) - (a < b);
            } else {
                cmp = strcmp(sa, sb);
            }
            int sw = reverse ? (cmp < 0) : (cmp > 0);
            if (sw) {
                int t = idx[j]; idx[j] = idx[j + 1]; idx[j + 1] = t;
            }
        }
    }
    for (int i = 0; i < n; i++) {
        const char *ln = lines[idx[i]];
        if (uniq && i > 0 && strcmp(ln, lines[idx[i - 1]]) == 0) continue;
        /* 分块输出 */
        tty_out(ln);
        tty_out("\n");
    }
    return 0;
}

// 去重 - uniq
/* 去重相邻行；-c -d -u */
static int cmd_uniq(int argc, char **argv) {
    int show_count = 0, only_dup = 0, only_uniq = 0;
    int start = 1;
    while (start < argc && argv[start][0] == '-') {
        if (strchr(argv[start], 'c')) show_count = 1;
        if (strchr(argv[start], 'd')) only_dup = 1;
        if (strchr(argv[start], 'u')) only_uniq = 1;
        start++;
    }
    int fd = 0;
    if (start < argc) {
        char pbuf[512];
        resolve_copy(argv[start], pbuf, sizeof(pbuf));
        fd = sys_open(pbuf, 0, 0);
        if (fd < 0) { printf("uniq: 无法打开: %s\n", pbuf); return 1; }
    }
    static char prev[256];
    int have_prev = 0, count = 0, li = 0, over = 0, cut = 0;
    char cur[256];
    char buf[1024];
    long r;
    while ((r = sys_read(fd, buf, sizeof(buf))) > 0) {
        for (long i = 0; i < r; i++) {
            char c = buf[i];
            if (c == '\n') {
                if (over) { cut = 1; over = 0; }
                cur[li] = '\0';
                li = 0;
                if (!have_prev) {
                    snprintf(prev, sizeof(prev), "%s", cur);
                    have_prev = 1; count = 1;
                } else if (strcmp(cur, prev) == 0) {
                    count++;
                } else {
                    if ((!only_dup || count > 1) && (!only_uniq || count == 1)) {
                        if (show_count) printf("%7d %s\n", count, prev);
                        else printf("%s\n", prev);
                    }
                    snprintf(prev, sizeof(prev), "%s", cur);
                    count = 1;
                }
            } else if (li < 255) {
                cur[li++] = c;
            } else {
                over = 1;                        /* 余部丢弃, 不拆成新行 */
            }
        }
    }
    if (li > 0) {
        if (over) cut = 1;
        cur[li] = '\0';
        if (!have_prev) {
            snprintf(prev, sizeof(prev), "%s", cur);
            have_prev = 1; count = 1;
        } else if (strcmp(cur, prev) == 0) {
            count++;
        } else {
            if ((!only_dup || count > 1) && (!only_uniq || count == 1)) {
                if (show_count) printf("%7d %s\n", count, prev);
                else printf("%s\n", prev);
            }
            snprintf(prev, sizeof(prev), "%s", cur);
            count = 1;
        }
    }
    if (have_prev && (!only_dup || count > 1) && (!only_uniq || count == 1)) {
        if (show_count) printf("%7d %s\n", count, prev);
        else printf("%s\n", prev);
    }
    if (cut) err_puts("提示: 有超长行, uniq 仅比较前 255 字节\n");
    if (fd > 0) sys_close(fd);
    return 0;
}

// 替换 - tr
/* 字符集替换；-d 删除 */
static void tr_expand(const char *in, char *out, int out_max) {
    int oi = 0;
    for (int i = 0; in[i] && oi < out_max - 1; i++) {
        if (in[i + 1] == '-' && in[i + 2] && in[i] < in[i + 2]) {
            for (char c = in[i]; c <= in[i + 2] && oi < out_max - 1; c++) out[oi++] = c;
            i += 2;
        } else {
            out[oi++] = in[i];
        }
    }
    out[oi] = '\0';
}
static int cmd_tr(int argc, char **argv) {
    int del = 0, start = 1;
    if (start < argc && strcmp(argv[start], "-d") == 0) { del = 1; start++; }
    if (start >= argc) { printf("错误: 用法: 替换 [-d] <字符集1> [字符集2]\n"); return 1; }
    char set1[512], set2[512];
    tr_expand(argv[start], set1, sizeof(set1));
    set2[0] = '\0';
    if (!del) {
        if (start + 1 >= argc) { printf("错误: 缺少字符集2\n"); return 1; }
        tr_expand(argv[start + 1], set2, sizeof(set2));
    }
    char buf[1024], obuf[1024];
    long r;
    int on = 0;
    int l2 = (int)strlen(set2);
    while ((r = sys_read(0, buf, sizeof(buf))) > 0) {
        for (long i = 0; i < r; i++) {
            char c = buf[i];
            if (!c) continue;
            if (del) {
                if (strchr(set1, c)) continue;
                obuf[on++] = c;
            } else {
                const char *p = strchr(set1, c);
                if (p && set2[0]) {
                    int idx = (int)(p - set1);
                    obuf[on++] = set2[idx < l2 ? idx : l2 - 1];
                } else {
                    obuf[on++] = c;
                }
            }
            if (on >= (int)sizeof(obuf)) {      /* 成块输出: 避免每字符一次系统调用 */
                tty_outn(obuf, on);
                on = 0;
            }
        }
    }
    if (on > 0) tty_outn(obuf, on);
    return 0;
}

// 截取 - cut
/* 列截取；-d -f */
static int cmd_cut(int argc, char **argv) {
    const char *delim = "\t";
    const char *fields = "1";
    const char *charlist = NULL;          /* -c 模式 */
    int start = 1;
    for (int i = 1; i < argc; i++) {
        if (starts_with(argv[i], "-d") && argv[i][2]) { delim = argv[i] + 2; start = i + 1; }
        else if (starts_with(argv[i], "-f") && argv[i][2]) { fields = argv[i] + 2; start = i + 1; }
        /* -c 字符列表 */
        else if (starts_with(argv[i], "-c") && argv[i][2]) { charlist = argv[i] + 2; start = i + 1; }
    }
    if (start > argc) start = argc;
    int fd = 0;
    if (start < argc) {
        char pbuf[512];
        resolve_copy(argv[start], pbuf, sizeof(pbuf));
        fd = sys_open(pbuf, 0, 0);
        if (fd < 0) { printf("cut: 无法打开: %s\n", pbuf); return 1; }
    }
    char dch = delim[0];
    static char line[512];
    int li = 0, over = 0, cut = 0;
    char buf[1024];
    long r;
    while ((r = sys_read(fd, buf, sizeof(buf))) > 0) {
        for (long i = 0; i < r; i++) {
            char c = buf[i];
            if (c == '\n') {
                if (over) { cut = 1; over = 0; }
                line[li] = '\0';
                li = 0;
                if (charlist) {                       /* -c 字符位置 */
                    const char *cp = charlist;
                    int nlen = (int)strlen(line);
                    while (*cp) {
                        const char *cstart = cp;
                        int a = 0, b = 0;
                        while (*cp >= '0' && *cp <= '9') a = a * 10 + (*cp++ - '0');
                        b = a;
                        if (*cp == '-') {
                            cp++; b = 0;
                            while (*cp >= '0' && *cp <= '9') b = b * 10 + (*cp++ - '0');
                            if (b == 0) b = nlen;     /* `N-` = 到行尾 */
                        }
                        if (*cp == ',') cp++;
                        if (a <= 0) { if (cp == cstart) cp++; continue; }
                        {
                            char ob[512];
                            int on = 0;
                            for (int cidx = a; cidx <= b && on < (int)sizeof(ob); cidx++)
                                if (cidx >= 1 && cidx <= nlen) ob[on++] = line[cidx - 1];
                            if (on > 0) tty_outn(ob, on);
                        }
                    }
                    printf("\n");
                    continue;
                }
                int first = 1;
                const char *fp = fields;
                while (*fp) {
                    const char *fp0 = fp;
                    int want = 0;
                    while (*fp >= '0' && *fp <= '9') want = want * 10 + (*fp++ - '0');
                    if (*fp == ',') fp++;
                    if (want <= 0) { if (fp == fp0) fp++; continue; }
                    const char *p = line;
                    int fi = 1;
                    const char *fstart = p;
                    while (1) {
                        if (*p == dch || *p == '\0') {
                            if (fi == want) {
                                if (!first) printf("%c", dch);
                                first = 0;
                                tty_outn(fstart, (int)(p - fstart));   /* 整段输出 */
                                break;
                            }
                            fi++;
                            if (!*p) break;
                            fstart = p + 1;
                        }
                        p++;
                    }
                }
                printf("\n");
            } else if (li < 511) {
                line[li++] = c;
            } else {
                over = 1;                        /* 余部丢弃, 不拆成新行 */
            }
        }
    }
    if (cut) err_puts("提示: 有超长行, cut 仅取前 511 字节\n");
    if (fd > 0) sys_close(fd);
    return 0;
}

/* 整体读入行（paste/diff/shuf 共用）。who 只用于截断提示的命令名 */
static int load_lines(int fd, char lines[][256], int max, const char *who) {
    int n = 0, li = 0, over = 0, cut = 0, truncated = 0;
    char buf[1024];
    long r;
    while (n < max && (r = sys_read(fd, buf, sizeof(buf))) > 0) {
        for (long i = 0; i < r; i++) {
            char c = buf[i];
            if (c == '\n') {
                if (over) { cut = 1; over = 0; }
                lines[n][li] = '\0';
                n++; li = 0;
                if (n >= max) break;
            } else if (li < 255) {
                lines[n][li++] = c;
            } else {
                over = 1;                        /* 余部丢弃, 不拆成新行 */
            }
        }
    }
    if (n >= max) truncated = 1;
    if (n < max && li > 0) {
        if (over) cut = 1;
        lines[n][li] = '\0'; n++;
    }
    if (cut) err_puts("提示: 有超长行, 仅取前 255 字节\n");
    if (truncated) {
        /* 不做额外 sys_read 探 EOF: fd=0(键盘/管道) 上多读一次可能阻塞等输入。
           装到上限就只能说"可能不完整"，这是保守但绝不误导的措辞。 */
        char msg[160];
        snprintf(msg, sizeof(msg),
                 "提示: %s 行数达到上限 %d, 剩余内容未读取, 结果可能不完整\n",
                 who ? who : "命令", max);
        err_puts(msg);
    }
    return n;
}
// 粘贴 - paste
/* 按行并排合并；-d 分隔符 */
static int cmd_paste(int argc, char **argv) {
    const char *delim = "\t";
    int start = 1;
    if (start < argc && starts_with(argv[start], "-d") && argv[start][2]) {
        delim = argv[start] + 2;
        start++;
    }
    if (argc - start < 2) { printf("错误: 用法: 粘贴 [-d<分隔符>] <文件1> <文件2>\n"); return 1; }
    char (*l1)[256] = g_lpool_a, (*l2)[256] = g_lpool_b;   /* 共享池 A/B */
    char p1[512], p2[512];
    resolve_copy(argv[start], p1, sizeof(p1));
    resolve_copy(argv[start + 1], p2, sizeof(p2));
    int fd1 = sys_open(p1, 0, 0), fd2 = sys_open(p2, 0, 0);
    if (fd1 < 0 || fd2 < 0) {
        printf("paste: 无法打开输入文件\n");
        if (fd1 >= 0) sys_close(fd1);
        if (fd2 >= 0) sys_close(fd2);
        return 1;
    }
    int n1 = load_lines(fd1, l1, 512, "paste");
    int n2 = load_lines(fd2, l2, 512, "paste");
    sys_close(fd1);
    sys_close(fd2);
    int n = n1 > n2 ? n1 : n2;
    for (int i = 0; i < n; i++) {
        if (i < n1) printf("%s", l1[i]);
        printf("%s", delim);
        if (i < n2) printf("%s", l2[i]);
        printf("\n");
    }
    return 0;
}

// 比较 - diff
/* 逐行比较；-q 仅报告 */
static int cmd_diff(int argc, char **argv) {
    if (argc < 3) {
        printf("错误: 用法: 比较 [-q] <文件1> <文件2>\n");
        return 1;
    }
    int quiet = 0;
    int start = 1;
    if (start < argc && strcmp(argv[start], "-q") == 0) { quiet = 1; start++; }
    if (argc - start < 2) { printf("错误: 缺少文件\n"); return 1; }
    char (*d1)[256] = g_lpool_a, (*d2)[256] = g_lpool_b;   /* 共享池 A/B */
    char p1[512], p2[512];
    resolve_copy(argv[start], p1, sizeof(p1));
    resolve_copy(argv[start + 1], p2, sizeof(p2));
    int fd1 = sys_open(p1, 0, 0), fd2 = sys_open(p2, 0, 0);
    if (fd1 < 0 || fd2 < 0) {
        printf("diff: 无法打开文件\n");
        if (fd1 >= 0) sys_close(fd1);
        if (fd2 >= 0) sys_close(fd2);
        return 2;
    }
    int n1 = load_lines(fd1, d1, 512, "diff");
    int n2 = load_lines(fd2, d2, 512, "diff");
    sys_close(fd1);
    sys_close(fd2);
    int diffs = 0;
    int n = n1 > n2 ? n1 : n2;
    for (int i = 0; i < n; i++) {
        const char *a = (i < n1) ? d1[i] : NULL;
        const char *b = (i < n2) ? d2[i] : NULL;
        int same = (a && b) ? (strcmp(a, b) == 0) : (a == b);
        if (same) continue;
        diffs++;
        if (!quiet) {
            if (a && !b) printf("%d d: < %s\n", i + 1, a);
            else if (!a && b) printf("%d a: > %s\n", i + 1, b);
            else printf("%d c: < %s\n      > %s\n", i + 1, a, b);
        }
    }
    if (diffs == 0) printf("文件相同\n");
    else if (quiet) printf("文件不同 (%d 处差异)\n", diffs);
    else printf("共 %d 处差异\n", diffs);
    return diffs ? 1 : 0;
}

// 分流 - tee
/* 同时写入屏幕与文件；-a 追加 */
static int cmd_tee(int argc, char **argv) {
    int append = 0;
    int start = 1;
    while (start < argc && argv[start][0] == '-') {
        if (strchr(argv[start], 'a')) append = 1;
        start++;
    }
    if (start >= argc) {
        printf("错误: 用法: 分流 [-a] <文件>\n");
        printf("  命令 | 分流 文件  将标准输入同时输出到文件和屏幕\n");
        return 1;
    }
    char pbuf[512];
    resolve_copy(argv[start], pbuf, sizeof(pbuf));
    int ofd = sys_open(pbuf, append ? 0x441 : 0x241, 0644);   /* 0x400=O_APPEND */
    if (ofd < 0) { sys_create_file(pbuf); ofd = sys_open(pbuf, append ? 0x441 : 0x241, 0644); }
    if (ofd < 0) { printf("tee: 无法创建: %s\n", pbuf); return 1; }
    char buf[1025];
    long r;
    while ((r = sys_read(0, buf, 1024)) > 0) {
        sys_write(ofd, buf, (unsigned long)r);
        buf[r] = '\0';
        printf("%s", buf);
    }
    sys_close(ofd);
    printf("(已写入: %s)\n", pbuf);
    return 0;
}

// 参数 - xargs
/* 读标准输入分词并执行 */
static int cmd_xargs(int argc, char **argv) {
    if (argc < 2) {
        printf("错误: 用法: 参数 <命令> [初始参数...]\n");
        printf("  例: 查找 /run/命令 -名字 x | 参数 echo\n");
        return 1;
    }
    static char inbuf[4096];
    long total = 0, r;
    while (total < (long)sizeof(inbuf) - 1 &&
           (r = sys_read(0, inbuf + total, (unsigned long)(sizeof(inbuf) - 1 - total))) > 0) {
        total += r;
    }
    inbuf[total] = '\0';
    static char *xargv[64];
    int xn = 0;
    xargv[xn++] = argv[1];
    for (int i = 2; i < argc && xn < 60; i++) xargv[xn++] = argv[i];
    char *p = inbuf;
    while (*p && xn < 63) {
        while (*p == ' ' || *p == '\t' || *p == '\n' || *p == '\r') p++;
        if (!*p) break;
        xargv[xn++] = p;
        while (*p && *p != ' ' && *p != '\t' && *p != '\n' && *p != '\r') p++;
        if (*p) *p++ = '\0';
    }
    xargv[xn] = NULL;
    /* 拼成一行交给行执行器 */
    char xline[512];
    int xl = 0;
    xline[0] = '\0';
    for (int i = 0; i < xn && xl < (int)sizeof(xline) - 64; i++) {
        if (i) xline[xl++] = ' ';
        for (const char *a = xargv[i]; *a && xl < (int)sizeof(xline) - 2; a++) xline[xl++] = *a;
    }
    xline[xl] = '\0';
    if (xl > 0) return run_line(xline);
    return 1;
}

// 文件名 - basename
static int cmd_basename(int argc, char **argv) {
    if (argc < 2) {
        printf("错误: 用法: 文件名 <路径> [后缀]\n");
        return 1;
    }
    const char *path = argv[1];
    const char *last_slash = strrchr(path, '/');
    const char *base = last_slash ? last_slash + 1 : path;
    if (argc >= 3) {
        size_t base_len = strlen(base);
        size_t suffix_len = strlen(argv[2]);
        if (base_len > suffix_len && strcmp(base + base_len - suffix_len, argv[2]) == 0) {
            char *result = cmd_strdup(base);
            result[base_len - suffix_len] = '\0';
            printf("%s\n", result);
            kfree(result);
            return 0;
        }
    }
    printf("%s\n", base);
    return 0;
}

// 目录名 - dirname
static int cmd_dirname(int argc, char **argv) {
    if (argc < 2) {
        printf("错误: 用法: 目录名 <路径>\n");
        return 1;
    }
    char *path = cmd_strdup(argv[1]);
    char *last_slash = strrchr(path, '/');
    if (last_slash && last_slash != path) {
        *last_slash = '\0';
    } else if (last_slash == path) {
        path[1] = '\0';
    } else {
        strcpy(path, ".");
    }
    printf("%s\n", path);
    kfree(path);
    return 0;
}

// 真实路径 - realpath
static int cmd_realpath(int argc, char **argv) {
    if (argc < 2) {
        printf("错误: 用法: 真实路径 <路径>\n");
        return 1;
    }
    char *resolved = resolve_path(argv[1]);
    printf("%s\n", resolved);
    return 0;
}

// 读链接 - readlink
static int cmd_readlink(int argc, char **argv) {
    if (argc < 2) {
        printf("用法: 读链接 <链接>\n");
        return 1;
    }
    /* 读取符号链接目标 */
    char *resolved = resolve_path(argv[1]);
    char tgt[512];
    if (sys_readlink(resolved, tgt, (int)sizeof(tgt)) == 0) {
        printf("%s\n", tgt);
        return 0;
    }
    int fd = sys_open(resolved, 0, 0);
    if (fd < 0) { printf("读链接: 不存在: %s\n", resolved); return 1; }
    sys_close(fd);
    printf("读链接: %s 不是符号链接\n", resolved);
    return 1;
}

// 校验 - md5sum
/* MD5 算法 */
struct md5_ctx { uint32_t a, b, c, d; uint64_t len; uint8_t buf[64]; int buflen; };
static uint32_t md5_rotl(uint32_t x, int c) { return (x << c) | (x >> (32 - c)); }
static void md5_block(struct md5_ctx *ctx, const uint8_t *p) {
    /* 轮常量 */
    static const uint32_t k[64] = {
        0xd76aa478, 0xe8c7b756, 0x242070db, 0xc1bdceee,
        0xf57c0faf, 0x4787c62a, 0xa8304613, 0xfd469501,
        0x698098d8, 0x8b44f7af, 0xffff5bb1, 0x895cd7be,
        0x6b901122, 0xfd987193, 0xa679438e, 0x49b40821,
        0xf61e2562, 0xc040b340, 0x265e5a51, 0xe9b6c7aa,
        0xd62f105d, 0x02441453, 0xd8a1e681, 0xe7d3fbc8,
        0x21e1cde6, 0xc33707d6, 0xf4d50d87, 0x455a14ed,
        0xa9e3e905, 0xfcefa3f8, 0x676f02d9, 0x8d2a4c8a,
        0xfffa3942, 0x8771f681, 0x6d9d6122, 0xfde5380c,
        0xa4beea44, 0x4bdecfa9, 0xf6bb4b60, 0xbebfbc70,
        0x289b7ec6, 0xeaa127fa, 0xd4ef3085, 0x04881d05,
        0xd9d4d039, 0xe6db99e5, 0x1fa27cf8, 0xc4ac5665,
        0xf4292244, 0x432aff97, 0xab9423a7, 0xfc93a039,
        0x655b59c3, 0x8f0ccc92, 0xffeff47d, 0x85845dd1,
        0x6fa87e4f, 0xfe2ce6e0, 0xa3014314, 0x4e0811a1,
        0xf7537e82, 0xbd3af235, 0x2ad7d2bb, 0xeb86d391
    };
    static const uint8_t s[64] = {
        7,12,17,22, 7,12,17,22, 7,12,17,22, 7,12,17,22,
        5, 9,14,20, 5, 9,14,20, 5, 9,14,20, 5, 9,14,20,
        4,11,16,23, 4,11,16,23, 4,11,16,23, 4,11,16,23,
        6,10,15,21, 6,10,15,21, 6,10,15,21, 6,10,15,21
    };
    uint32_t m[16];
    for (int i = 0; i < 16; i++)
        m[i] = (uint32_t)p[i*4] | ((uint32_t)p[i*4+1] << 8) |
               ((uint32_t)p[i*4+2] << 16) | ((uint32_t)p[i*4+3] << 24);
    uint32_t a = ctx->a, b = ctx->b, c = ctx->c, d = ctx->d;
    for (int i = 0; i < 64; i++) {
        uint32_t f;
        int g;
        if (i < 16)      { f = (b & c) | (~b & d); g = i; }
        else if (i < 32) { f = (d & b) | (~d & c); g = (5 * i + 1) % 16; }
        else if (i < 48) { f = b ^ c ^ d;          g = (3 * i + 5) % 16; }
        else             { f = c ^ (b | ~d);       g = (7 * i) % 16; }
        uint32_t tmp = d;
        d = c; c = b;
        b = b + md5_rotl(a + f + k[i] + m[g], s[i]);
        a = tmp;
    }
    ctx->a += a; ctx->b += b; ctx->c += c; ctx->d += d;
}
static void md5_init(struct md5_ctx *ctx) {
    ctx->a = 0x67452301; ctx->b = 0xefcdab89;
    ctx->c = 0x98badcfe; ctx->d = 0x10325476;
    ctx->len = 0; ctx->buflen = 0;
}
static void md5_update(struct md5_ctx *ctx, const uint8_t *data, int len) {
    ctx->len += (uint64_t)len;
    while (len > 0) {
        int take = 64 - ctx->buflen;
        if (take > len) take = len;
        for (int i = 0; i < take; i++) ctx->buf[ctx->buflen + i] = data[i];
        ctx->buflen += take;
        data += take; len -= take;
        if (ctx->buflen == 64) { md5_block(ctx, ctx->buf); ctx->buflen = 0; }
    }
}
static void md5_final(struct md5_ctx *ctx, uint8_t out[16]) {
    uint64_t bits = ctx->len * 8;
    uint8_t pad[72];
    int padlen = (ctx->buflen < 56) ? (56 - ctx->buflen) : (120 - ctx->buflen);
    for (int i = 0; i < padlen; i++) pad[i] = 0;
    pad[0] = 0x80;
    uint8_t lenb[8];
    for (int i = 0; i < 8; i++) lenb[i] = (uint8_t)(bits >> (8 * i));
    md5_update(ctx, pad, padlen);
    md5_update(ctx, lenb, 8);
    for (int i = 0; i < 4; i++) {
        out[i]      = (uint8_t)(ctx->a >> (8 * i));
        out[4 + i]  = (uint8_t)(ctx->b >> (8 * i));
        out[8 + i]  = (uint8_t)(ctx->c >> (8 * i));
        out[12 + i] = (uint8_t)(ctx->d >> (8 * i));
    }
}
static int cmd_md5sum(int argc, char **argv) {
    if (argc < 2) {
        printf("错误: 用法: 校验 <文件> [文件...]\n");
        return 1;
    }
    for (int i = 1; i < argc; i++) {
        char pbuf[512];
        resolve_copy(argv[i], pbuf, sizeof(pbuf));
        int fd = sys_open(pbuf, 0, 0);
        if (fd < 0) { printf("md5sum: 无法打开: %s\n", pbuf); continue; }
        struct md5_ctx ctx;
        md5_init(&ctx);
        static uint8_t mbuf[1024];
        long r;
        while ((r = sys_read(fd, mbuf, sizeof(mbuf))) > 0) {
            md5_update(&ctx, mbuf, (int)r);
        }
        sys_close(fd);
        uint8_t digest[16];
        md5_final(&ctx, digest);
        for (int k = 0; k < 16; k++) printf("%02x", digest[k]);
        printf("  %s\n", pbuf);
    }
    return 0;
}

// 安全校验 - sha1sum
/* SHA1 算法 */
struct sha1_ctx { uint32_t h[5]; uint64_t len; uint8_t buf[64]; int buflen; };
static void sha1_block(struct sha1_ctx *ctx, const uint8_t *p) {
    uint32_t w[80];
    for (int i = 0; i < 16; i++)
        w[i] = ((uint32_t)p[i*4] << 24) | ((uint32_t)p[i*4+1] << 16) |
               ((uint32_t)p[i*4+2] << 8) | (uint32_t)p[i*4+3];
    for (int i = 16; i < 80; i++) {
        uint32_t v = w[i-3] ^ w[i-8] ^ w[i-14] ^ w[i-16];
        w[i] = (v << 1) | (v >> 31);
    }
    uint32_t a = ctx->h[0], b = ctx->h[1], c = ctx->h[2], d = ctx->h[3], e = ctx->h[4];
    for (int i = 0; i < 80; i++) {
        uint32_t f, k;
        if (i < 20)      { f = (b & c) | (~b & d);           k = 0x5A827999; }
        else if (i < 40) { f = b ^ c ^ d;                    k = 0x6ED9EBA1; }
        else if (i < 60) { f = (b & c) | (b & d) | (c & d);  k = 0x8F1BBCDC; }
        else             { f = b ^ c ^ d;                    k = 0xCA62C1D6; }
        uint32_t tmp = ((a << 5) | (a >> 27)) + f + e + k + w[i];
        e = d; d = c; c = (b << 30) | (b >> 2); b = a; a = tmp;
    }
    ctx->h[0] += a; ctx->h[1] += b; ctx->h[2] += c; ctx->h[3] += d; ctx->h[4] += e;
}
static void sha1_init(struct sha1_ctx *ctx) {
    ctx->h[0] = 0x67452301; ctx->h[1] = 0xEFCDAB89; ctx->h[2] = 0x98BADCFE;
    ctx->h[3] = 0x10325476; ctx->h[4] = 0xC3D2E1F0;
    ctx->len = 0; ctx->buflen = 0;
}
static void sha1_update(struct sha1_ctx *ctx, const uint8_t *data, int len) {
    ctx->len += (uint64_t)len;
    while (len > 0) {
        int take = 64 - ctx->buflen;
        if (take > len) take = len;
        for (int i = 0; i < take; i++) ctx->buf[ctx->buflen + i] = data[i];
        ctx->buflen += take;
        data += take; len -= take;
        if (ctx->buflen == 64) { sha1_block(ctx, ctx->buf); ctx->buflen = 0; }
    }
}
static void sha1_final(struct sha1_ctx *ctx, uint8_t out[20]) {
    uint64_t bits = ctx->len * 8;
    uint8_t pad[72];
    int padlen = (ctx->buflen < 56) ? (56 - ctx->buflen) : (120 - ctx->buflen);
    for (int i = 0; i < padlen; i++) pad[i] = 0;
    pad[0] = 0x80;
    uint8_t lenb[8];
    for (int i = 0; i < 8; i++) lenb[i] = (uint8_t)(bits >> (56 - 8 * i));
    sha1_update(ctx, pad, padlen);
    sha1_update(ctx, lenb, 8);
    for (int i = 0; i < 5; i++) {
        out[i*4]     = (uint8_t)(ctx->h[i] >> 24);
        out[i*4 + 1] = (uint8_t)(ctx->h[i] >> 16);
        out[i*4 + 2] = (uint8_t)(ctx->h[i] >> 8);
        out[i*4 + 3] = (uint8_t)(ctx->h[i]);
    }
}
static int cmd_sha1sum(int argc, char **argv) {
    if (argc < 2) {
        printf("错误: 用法: 安全校验 <文件>\n");
        return 1;
    }
    for (int i = 1; i < argc; i++) {
        char pbuf[512];
        resolve_copy(argv[i], pbuf, sizeof(pbuf));
        int fd = sys_open(pbuf, 0, 0);
        if (fd < 0) { printf("sha1sum: 无法打开: %s\n", pbuf); continue; }
        struct sha1_ctx ctx;
        sha1_init(&ctx);
        static uint8_t sbuf[1024];
        long r;
        while ((r = sys_read(fd, sbuf, sizeof(sbuf))) > 0) {
            sha1_update(&ctx, sbuf, (int)r);
        }
        sys_close(fd);
        uint8_t dg[20];
        sha1_final(&ctx, dg);
        for (int k = 0; k < 20; k++) printf("%02x", dg[k]);
        printf("  %s\n", pbuf);
    }
    return 0;
}

// 文件类型 - file
/* 判断后缀(只比较结尾, 避免 a.c.bak / 路径含 .c 的目录被误判) */
static int has_suffix(const char *s, const char *suf) {
    int ls = (int)strlen(s), lf = (int)strlen(suf);
    if (lf <= 0 || lf > ls) return 0;
    return strcmp(s + ls - lf, suf) == 0;
}
static int cmd_file(int argc, char **argv) {
    if (argc < 2) {
        printf("错误: 用法: 文件类型 <文件>\n");
        return 1;
    }
    for (int i = 1; i < argc; i++) {
        char *resolved = resolve_path(argv[i]);
        // 根据扩展名判断文件类型
        if (has_suffix(resolved, ".c")) {
            printf("%s: C source, ASCII text\n", resolved);
        } else if (has_suffix(resolved, ".h")) {
            printf("%s: C header, ASCII text\n", resolved);
        } else if (has_suffix(resolved, ".txt")) {
            printf("%s: ASCII text\n", resolved);
        } else if (has_suffix(resolved, ".so") || has_suffix(resolved, ".ko")) {
            printf("%s: ELF 64-bit shared object\n", resolved);
        } else {
            printf("%s: data\n", resolved);
        }
    }
    return 0;
}

// 树形 - tree
/* 递归遍历目录树 */
static void tree_walk(const char *path, int depth, int *nd, int *nf) {
    struct dir_items items[64];
    int n = dir_collect(path, items, 64);
    if (n < 0) return;
    for (int i = 0; i < n; i++) {
        for (int d = 0; d < depth; d++) printf("|   ");
        printf("|-- %s%s\n", items[i].name, items[i].is_dir ? "/" : "");
        if (items[i].is_dir) {
            (*nd)++;
            if (depth < 8) {
                char sub[512];
                snprintf(sub, sizeof(sub), "%s/%s", path, items[i].name);
                tree_walk(sub, depth + 1, nd, nf);
            }
        } else {
            (*nf)++;
        }
    }
}
static int cmd_tree(int argc, char **argv) {
    const char *path = (argc > 1) ? argv[1] : g_shell.current_dir;
    char root[512];
    resolve_copy(path, root, sizeof(root));
    int show_hidden = 0;
    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "-a") == 0) show_hidden = 1;
    }
    (void)show_hidden;
    printf("%s\n", root);
    int nd = 0, nf = 0;
    tree_walk(root, 0, &nd, &nf);
    printf("\n%d directories, %d files\n", nd, nf);
    return 0;
}

// 文本处理 - awk
/* 输出字段；-F 指定分隔符 */
static void awk_field(const char *line, int want, char delim, const char **ps, const char **pe) {
    int blank = (delim == ' ');
    const char *p = line;
    int fi = 1;
    while (*p) {
        while (*p && (blank ? (*p == ' ' || *p == '\t') : (*p == delim))) p++;
        if (!*p) break;
        const char *s = p;
        while (*p && !(blank ? (*p == ' ' || *p == '\t') : (*p == delim))) p++;
        if (fi == want) { *ps = s; *pe = p; return; }
        fi++;
    }
    *ps = *pe = 0;
}
static int cmd_awk(int argc, char **argv) {
    const char *fs = " \t";
    int start = 1;
    if (start < argc && argv[start][0] == '-' && argv[start][1] == 'F') {
        if (argv[start][2]) { fs = argv[start] + 2; start++; }
        else if (start + 1 < argc) { fs = argv[start + 1]; start += 2; }
        else start++;
    }
    if (start >= argc) {
        printf("错误: 用法: 文本处理 [-F<分隔符>] '{print $1,$2}' [文件]\n");
        return 1;
    }
    const char *prog = argv[start++];
    const char *pp = prog;
    while (*pp == ' ' || *pp == '\t') pp++;
    if (*pp == '{') pp++;
    while (*pp == ' ' || *pp == '\t') pp++;
    if (strncmp(pp, "print", 5) != 0) {
        printf("awk: 目前仅支持 {print $列...} 形式\n");
        return 1;
    }
    pp += 5;
    int fd = 0;
    if (start < argc) {
        char pbuf[512];
        resolve_copy(argv[start], pbuf, sizeof(pbuf));
        fd = sys_open(pbuf, 0, 0);
        if (fd < 0) { printf("awk: 无法打开: %s\n", pbuf); return 1; }
    }
    char delim = fs[0];
    static char line[512];
    int li = 0, over = 0, cut = 0;
    char buf[1024];
    long r;
    while ((r = sys_read(fd, buf, sizeof(buf))) > 0) {
        for (long i = 0; i < r; i++) {
            char c = buf[i];
            if (c == '\n') {
                if (over) { cut = 1; over = 0; }
                line[li] = '\0';
                li = 0;
                const char *q = pp;
                int first = 1;
                while (*q && *q != '}') {
                    if (*q == '$') {
                        q++;
                        int want = 0;
                        while (*q >= '0' && *q <= '9') want = want * 10 + (*q++ - '0');
                        if (!first) printf(" ");
                        first = 0;
                        if (want == 0) {
                            printf("%s", line);
                        } else {
                            const char *s = 0, *e = 0;
                            awk_field(line, want, delim, &s, &e);
                            if (s && e) tty_outn(s, (int)(e - s));   /* 整段输出 */
                        }
                    } else {
                        q++;
                    }
                }
                printf("\n");
            } else if (li < 511) {
                line[li++] = c;
            } else {
                over = 1;                        /* 余部丢弃, 不拆成新行 */
            }
        }
    }
    if (cut) err_puts("提示: 有超长行, awk 仅处理前 511 字节\n");
    if (fd > 0) sys_close(fd);
    return 0;
}

// 流编辑 - sed
/* 行内替换 s/旧/新/[g] */
static void sed_do_replace(const char *line, const char *pat, const char *rep, int global,
                           char *out, int out_max) {
    int oi = 0, i = 0, done = 0;
    int plen = (int)strlen(pat);
    if (plen == 0) { snprintf(out, out_max, "%s", line); return; }
    while (line[i] && oi < out_max - 1) {
        if (!done || global) {
            if (strncmp(line + i, pat, plen) == 0) {
                for (const char *r = rep; *r && oi < out_max - 1; r++) out[oi++] = *r;
                i += plen;
                done = 1;
                continue;
            }
        }
        out[oi++] = line[i++];
    }
    out[oi] = '\0';
}
static int cmd_sed(int argc, char **argv) {
    if (argc < 2) {
        printf("错误: 用法: 流编辑 's/旧/新/[g]' [文件]\n");
        return 1;
    }
    const char *script = argv[1];
    if (script[0] != 's' || script[1] != '/') {
        printf("sed: 目前仅支持 s/旧/新/[g] 替换形式\n");
        return 1;
    }
    /* 拆 s/pat/rep/flags */
    const char *p1 = script + 2;
    const char *slash1 = strchr(p1, '/');
    if (!slash1) { printf("sed: 命令缺少分隔符\n"); return 1; }
    char pat[128], rep[128];
    int n = (int)(slash1 - p1);
    if (n > 127) n = 127;
    for (int i = 0; i < n; i++) pat[i] = p1[i];
    pat[n] = '\0';
    const char *p2 = slash1 + 1;
    const char *slash2 = strchr(p2, '/');
    int global = 0;
    if (slash2) {
        n = (int)(slash2 - p2);
        if (n > 127) n = 127;
        for (int i = 0; i < n; i++) rep[i] = p2[i];
        rep[n] = '\0';
        if (strchr(slash2 + 1, 'g')) global = 1;
    } else {
        snprintf(rep, sizeof(rep), "%s", p2);
    }
    int fd = 0;
    if (argc > 2) {
        char pbuf[512];
        resolve_copy(argv[2], pbuf, sizeof(pbuf));
        fd = sys_open(pbuf, 0, 0);
        if (fd < 0) { printf("sed: 无法打开: %s\n", pbuf); return 1; }
    }
    char buf[1024], line[512], out[512];
    int li = 0, over = 0, cut = 0;
    long r;
    while ((r = sys_read(fd, buf, sizeof(buf))) > 0) {
        for (long i = 0; i < r; i++) {
            char c = buf[i];
            if (c == '\n') {
                if (over) { cut = 1; over = 0; }
                line[li] = '\0';
                sed_do_replace(line, pat, rep, global, out, sizeof(out));
                printf("%s\n", out);
                li = 0;
            } else if (li < 511) {
                line[li++] = c;
            } else {
                over = 1;                        /* 余部丢弃, 不拆成新行 */
            }
        }
    }
    if (li > 0) {
        if (over) cut = 1;
        line[li] = '\0';
        sed_do_replace(line, pat, rep, global, out, sizeof(out));
        printf("%s\n", out);
    }
    if (cut) err_puts("提示: 有超长行, sed 仅处理前 511 字节\n");
    if (fd > 0) sys_close(fd);
    return 0;
}

// 查找字符串 - strings
/* 提取可打印字符序列 */
static int cmd_strings(int argc, char **argv) {
    if (argc < 2) {
        printf("错误: 用法: 查找字符串 <文件> [最小长度]\n");
        return 1;
    }
    int min_len = 4;
    if (argc >= 3) min_len = simple_atoi(argv[2]);
    if (min_len < 1) min_len = 1;
    char pbuf[512];
    resolve_copy(argv[1], pbuf, sizeof(pbuf));
    int fd = sys_open(pbuf, 0, 0);
    if (fd < 0) { printf("strings: 无法打开: %s\n", pbuf); return 1; }
    static char cur[256];
    int ci = 0;
    char buf[1024];
    long r;
    while ((r = sys_read(fd, buf, sizeof(buf))) > 0) {
        for (long i = 0; i < r; i++) {
            unsigned char c = (unsigned char)buf[i];
            if ((c >= 0x20 && c < 0x7F) || c == '\t') {
                if (ci < 255) cur[ci++] = (char)c;
            } else {
                if (ci >= min_len) { cur[ci] = '\0'; printf("%s\n", cur); }
                ci = 0;
            }
        }
    }
    if (ci >= min_len) { cur[ci] = '\0'; printf("%s\n", cur); }
    sys_close(fd);
    return 0;
}

// 十六进制 - hexdump
/* 十六进制转储 */
static int cmd_hexdump(int argc, char **argv) {
    if (argc < 2) {
        printf("错误: 用法: 十六进制 <文件>\n");
        return 1;
    }
    char pbuf[512];
    resolve_copy(argv[1], pbuf, sizeof(pbuf));
    int fd = sys_open(pbuf, 0, 0);
    if (fd < 0) { printf("xxd: 无法打开: %s\n", pbuf); return 1; }
    static unsigned char row[16];
    unsigned long off = 0;
    long r;
    while ((r = sys_read(fd, row, 16)) > 0) {
        printf("%08lx  ", off);
        for (int i = 0; i < 16; i++) {
            if (i < r) printf("%02x ", row[i]);
            else printf("   ");
            if (i == 7) printf(" ");
        }
        printf(" |");
        for (int i = 0; i < r; i++) {
            unsigned char c = row[i];
            printf("%c", (c >= 0x20 && c < 0x7F) ? (char)c : '.');
        }
        printf("|\n");
        off += (unsigned long)r;
    }
    sys_close(fd);
    return 0;
}

// 八进制 - od
/* 八进制转储 */
static int cmd_od(int argc, char **argv) {
    if (argc < 2) {
        printf("错误: 用法: 八进制 <文件>\n");
        return 1;
    }
    char pbuf[512];
    resolve_copy(argv[1], pbuf, sizeof(pbuf));
    int fd = sys_open(pbuf, 0, 0);
    if (fd < 0) { printf("od: 无法打开: %s\n", pbuf); return 1; }
    static unsigned char row[16];
    unsigned long off = 0;
    long r;
    while ((r = sys_read(fd, row, 16)) > 0) {
        printf("%06lo ", off);
        for (int i = 0; i < 16; i += 2) {
            if (i >= r) { printf("       "); continue; }
            unsigned v = row[i];
            if (i + 1 < r) v |= ((unsigned)row[i + 1] << 8);
            printf("%06o ", v);
        }
        printf("\n");
        off += (unsigned long)r;
    }
    printf("%06lo\n", off);
    sys_close(fd);
    return 0;
}

// 编码 - base64
/* base64 编解码 */
static int b64_val(char c) {
    if (c >= 'A' && c <= 'Z') return c - 'A';
    if (c >= 'a' && c <= 'z') return c - 'a' + 26;
    if (c >= '0' && c <= '9') return c - '0' + 52;
    if (c == '+') return 62;
    if (c == '/') return 63;
    return -1;
}
static int cmd_base64(int argc, char **argv) {
    int decode = 0, start = 1;
    while (start < argc && argv[start][0] == '-') {
        if (strchr(argv[start], 'd')) decode = 1;
        start++;
    }
    int fd = 0;
    if (start < argc) {
        char pbuf[512];
        resolve_copy(argv[start], pbuf, sizeof(pbuf));
        fd = sys_open(pbuf, 0, 0);
        if (fd < 0) { printf("base64: 无法打开: %s\n", pbuf); return 1; }
    }
    static const char b64_tab[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    static unsigned char buf[3072];
    long r;
    if (!decode) {
        int out_col = 0;
        while ((r = sys_read(fd, buf, sizeof(buf))) > 0) {
            for (long i = 0; i < r; i += 3) {
                int n = (int)(r - i);
                unsigned v = (unsigned)buf[i] << 16;
                if (n > 1) v |= (unsigned)buf[i + 1] << 8;
                if (n > 2) v |= (unsigned)buf[i + 2];
                char o[4];
                o[0] = b64_tab[(v >> 18) & 63];
                o[1] = b64_tab[(v >> 12) & 63];
                o[2] = (n > 1) ? b64_tab[(v >> 6) & 63] : '=';
                o[3] = (n > 2) ? b64_tab[v & 63] : '=';
                for (int k = 0; k < 4; k++) printf("%c", o[k]);
                out_col += 4;
                if (out_col >= 76) { printf("\n"); out_col = 0; }
            }
        }
        if (out_col) printf("\n");
    } else {
        unsigned acc = 0;
        int nb = 0;
        while ((r = sys_read(fd, buf, sizeof(buf))) > 0) {
            for (long i = 0; i < r; i++) {
                char c = (char)buf[i];
                if (c == '\n' || c == '\r' || c == ' ' || c == '\t') continue;
                if (c == '=') {                       /* 填充: 按剩余位输出 */
                    if (nb == 3) printf("%c%c", (char)(acc >> 10), (char)(acc >> 2));
                    else if (nb == 2) printf("%c", (char)(acc >> 4));
                    acc = 0; nb = 0;
                    continue;
                }
                int v = b64_val(c);
                if (v < 0) continue;
                acc = (acc << 6) | (unsigned)v;
                nb++;
                if (nb == 4) {
                    printf("%c%c%c", (char)(acc >> 16), (char)(acc >> 8), (char)acc);
                    acc = 0; nb = 0;
                }
            }
        }
        if (nb == 3) printf("%c%c", (char)(acc >> 10), (char)(acc >> 2));
        else if (nb == 2) printf("%c", (char)(acc >> 4));
    }
    if (fd > 0) sys_close(fd);
    return 0;
}

// 随机 - shuf
/* 随机排列；-n 输出前 N 行 */
static int cmd_shuf(int argc, char **argv) {
    int want = 0;
    int start = 1;
    if (start < argc - 1 && strcmp(argv[start], "-n") == 0) {
        want = simple_atoi(argv[start + 1]);
        start += 2;
    }
    int fd = 0;
    if (start < argc) {
        char pbuf[512];
        resolve_copy(argv[start], pbuf, sizeof(pbuf));
        fd = sys_open(pbuf, 0, 0);
        if (fd < 0) { printf("shuf: 无法打开: %s\n", pbuf); return 1; }
    }
    char (*lines)[256] = g_lpool_a;      /* 共享行缓冲 */
    int n = load_lines(fd, lines, 512, "shuf");
    if (fd > 0) sys_close(fd);
    if (n <= 0) return 0;
    /* 洗下标 */
    static int idx[512];
    if (n > 512) n = 512;
    for (int i = 0; i < n; i++) idx[i] = i;
    for (int i = n - 1; i > 0; i--) {
        unsigned int rv = 0;
        if (sys_getrandom(&rv, sizeof(rv), 0) < 0) rv = (unsigned int)(i * 2654435761u);
        int j = (int)(rv % (unsigned int)(i + 1));
        int t = idx[i]; idx[i] = idx[j]; idx[j] = t;
    }
    int outn = (want > 0 && want < n) ? want : n;
    for (int i = 0; i < outn; i++) {
        tty_out(lines[idx[i]]);
        tty_out("\n");
    }
    return 0;
}

// 序列 - seq
static int cmd_seq(int argc, char **argv) {
    int start = 1, end = 1, step = 1;
    if (argc == 2) {
        end = simple_atoi(argv[1]);
    } else if (argc == 3) {
        start = simple_atoi(argv[1]);
        end = simple_atoi(argv[2]);
    } else if (argc >= 4) {
        start = simple_atoi(argv[1]);
        step = simple_atoi(argv[2]);
        end = simple_atoi(argv[3]);
    }
    if (step == 0) {
        printf("错误: 步长不能为0\n");
        return 1;
    }
    if ((step > 0 && start > end) || (step < 0 && start < end)) {
        return 0;
    }
    for (int i = start; (step > 0) ? (i <= end) : (i >= end); i += step) {
        printf("%d\n", i);
    }
    return 0;
}

// 循环输出 - yes
static int cmd_yes(int argc, char **argv) {
    char text[256];
    int n = 0;
    for (int i = 1; i < argc && n < (int)sizeof(text) - 2; i++) {
        if (i > 1 && n < (int)sizeof(text) - 2) text[n++] = ' ';
        for (int k = 0; argv[i][k] && n < (int)sizeof(text) - 2; k++) text[n++] = argv[i][k];
    }
    if (n == 0) { text[0] = 'y'; n = 1; }
    text[n] = '\0';
    /* 管道捕获时必须有限: 本系统没有 SIGPIPE, 无限写会把流水线挂住 */
    int piped = (sys_pipe_state() & 1) != 0;
    long limit = piped ? 512 : 0;              /* 0 = 不限(靠 Ctrl+C 中断) */
    for (long k = 0; limit == 0 || k < limit; k++) {
        tty_outn(text, n);
        tty_out("\n");
        if ((k & 31) == 31) sched_yield();     /* 定期让出 CPU, 保证 Ctrl+C 可投递 */
    }
    if (piped) err_puts("(管道模式: 只输出 512 行, 避免无 SIGPIPE 时挂住)\n");
    return 0;
}

// ==================== 压缩/归档命令实现 ====================

// 打包 - tar
/* USTAR 归档；-c 创建 / -x 解包 / -t 列表 */
static void tar_octal(char *dst, int width, unsigned long long v) {
    dst[width - 1] = '\0';
    for (int i = width - 2; i >= 0; i--) {
        dst[i] = (char)('0' + (v & 7));
        v >>= 3;
    }
}
static unsigned long long tar_parse_octal(const char *s, int width) {
    unsigned long long v = 0;
    for (int i = 0; i < width && s[i]; i++) {
        if (s[i] < '0' || s[i] > '7') break;
        v = (v << 3) | (unsigned)(s[i] - '0');
    }
    return v;
}
static void tar_write_header(int fd, const char *name, unsigned long long size, char typeflag) {
    char h[512];
    for (int i = 0; i < 512; i++) h[i] = 0;
    int nl = 0;
    while (name[nl] && nl < 99) { h[nl] = name[nl]; nl++; }   /* name 0-99 */
    tar_octal(h + 100, 8, typeflag == '5' ? 0755 : 0644);
    tar_octal(h + 108, 8, 0);
    tar_octal(h + 116, 8, 0);
    tar_octal(h + 124, 12, size);
    tar_octal(h + 136, 12, 0);
    for (int i = 148; i < 156; i++) h[i] = ' ';               /* chksum 先按空格计 */
    h[156] = typeflag;
    h[257] = 'u'; h[258] = 's'; h[259] = 't'; h[260] = 'a'; h[261] = 'r'; h[262] = 0;
    h[263] = '0'; h[264] = '0';
    unsigned sum = 0;
    for (int i = 0; i < 512; i++) sum += (unsigned char)h[i];
    tar_octal(h + 148, 7, sum);
    h[155] = ' ';
    sys_write(fd, h, 512);
}
static long tar_add_path(int afd, const char *fspath, const char *arname, int depth) {
    if (depth > 8 || !arname[0]) return 0;
    struct dir_items items[128];
    int n = dir_collect(fspath, items, 128);
    if (n >= 0) {                              /* 目录: 头(带尾斜杠) + 递归 */
        char hname[256];
        snprintf(hname, sizeof(hname), "%s/", arname);
        tar_write_header(afd, hname, 0, '5');
        long total = 512;
        for (int i = 0; i < n; i++) {
            char fs[512], ar[256];
            snprintf(fs, sizeof(fs), "%s/%s", fspath, items[i].name);
            snprintf(ar, sizeof(ar), "%s/%s", arname, items[i].name);
            total += tar_add_path(afd, fs, ar, depth + 1);
        }
        return total;
    }
    static char tbuf[1024];
    int fd = sys_open(fspath, 0, 0);
    if (fd < 0) return 0;
    off_t sz0 = sys_lseek(fd, 0, 2);           /* O(1) 取长度, 不再空读一遍 */
    long sz = (sz0 > 0) ? (long)sz0 : 0;
    sys_lseek(fd, 0, 0);
    tar_write_header(afd, arname, (unsigned long long)sz, '0');
    long written = 0, r;
    while (written < sz && (r = sys_read(fd, tbuf, sizeof(tbuf))) > 0) {
        long want = sz - written;
        if (r > want) r = want;                 /* 读期间文件变长: 只取头部 sz 字节 */
        if (write_all(afd, tbuf, (size_t)r) != r) break;
        written += r;
    }
    sys_close(fd);
    if (written < sz) {
        /* 头里已写死 sz: 数据不足会让后续条目整体错位, 补零保持结构可解析 */
        char z[512];
        for (int i = 0; i < 512; i++) z[i] = 0;
        long miss = sz - written;
        while (miss > 0) {
            long k = miss > (long)sizeof(z) ? (long)sizeof(z) : miss;
            if (write_all(afd, z, (size_t)k) != k) break;
            miss -= k;
        }
        printf("tar: 读取不完整, 已补零: %s (%ld/%ld 字节)\n", arname, written, sz);
        written = sz;
    }
    int pad = (int)((512 - (written % 512)) % 512);
    if (pad > 0) {
        char z[512];
        for (int i = 0; i < 512; i++) z[i] = 0;
        sys_write(afd, z, pad);
    }
    return 512 + ((written + 511) / 512) * 512;
}
static int cmd_tar(int argc, char **argv) {
    if (argc < 3) {
        printf("错误: 用法: 打包 <选项> <归档文件> [文件/目录...]\n");
        printf("  打包 -cf 归档.tar <目录>    创建归档\n");
        printf("  打包 -xf 归档.tar            解包到当前目录\n");
        printf("  打包 -tf 归档.tar            列出归档内容\n");
        return 1;
    }
    const char *opts = argv[1];
    char arbuf[512];
    resolve_copy(argv[2], arbuf, sizeof(arbuf));
    int create = strchr(opts, 'c') != NULL;
    int extract = strchr(opts, 'x') != NULL;
    int list = strchr(opts, 't') != NULL;
    if (create) {
        if (argc < 4) { printf("tar: 缺少要打包的文件\n"); return 1; }
        int afd = sys_open(arbuf, 0x241, 0644);
        if (afd < 0) { sys_create_file(arbuf); afd = sys_open(arbuf, 0x241, 0644); }
        if (afd < 0) { printf("tar: 无法创建: %s\n", arbuf); return 1; }
        long total = 0;
        for (int i = 3; i < argc; i++) {
            char fs[512], ar[256];
            resolve_copy(argv[i], fs, sizeof(fs));
            const char *a = argv[i];
            while (*a == '/') a++;
            snprintf(ar, sizeof(ar), "%s", a);
            total += tar_add_path(afd, fs, ar, 0);
        }
        char z[512];
        for (int i = 0; i < 512; i++) z[i] = 0;
        sys_write(afd, z, 512);
        sys_write(afd, z, 512);
        sys_close(afd);
        printf("已创建归档: %s (%ld 字节)\n", arbuf, total + 1024);
        return 0;
    }
    if (extract || list) {
        int afd = sys_open(arbuf, 0, 0);
        if (afd < 0) { printf("tar: 无法打开: %s\n", arbuf); return 1; }
        static char h[512];
        static char dbuf[1024];
        int count = 0;
        while (sys_read(afd, h, 512) == 512) {
            int allzero = 1;
            for (int i = 0; i < 512; i++) if (h[i]) { allzero = 0; break; }
            if (allzero) break;
            char name[101];
            for (int i = 0; i < 100; i++) name[i] = h[i];
            name[100] = '\0';
            unsigned long long size = tar_parse_octal(h + 124, 12);
            char tf = h[156];
            int skip_pad = (int)((512 - (size % 512)) % 512);
            if (list) {
                printf("%c %10llu  %s\n", tf == '5' ? 'd' : '-', size, name);
            }
            if (extract && name[0]) {
                char full[512];
                resolve_copy(name, full, sizeof(full));
                if (tf == '5') {
                    sys_mkdir(full);
                    if (!list) printf("目录: %s\n", full);
                } else {
                    int ofd = sys_open(full, 0x241, 0644);
                    if (ofd < 0) { sys_create_file(full); ofd = sys_open(full, 0x241, 0644); }
                    if (ofd < 0) { printf("tar: 无法创建: %s\n", full); }
                    unsigned long long left = size;
                    while (left > 0) {
                        long chunk = (left > sizeof(dbuf)) ? (long)sizeof(dbuf) : (long)left;
                        long rr = sys_read(afd, dbuf, (unsigned long)chunk);
                        if (rr <= 0) break;
                        if (ofd >= 0) sys_write(ofd, dbuf, (unsigned long)rr);
                        left -= (unsigned long long)rr;
                    }
                    if (ofd >= 0) sys_close(ofd);
                    if (!list) printf("解出: %s (%u 字节)\n", full, (unsigned)size);
                    if (skip_pad) sys_read(afd, dbuf, (unsigned long)skip_pad);
                    count++;
                    continue;
                }
            }
            if (tf != '5') {                       /* 列表/目录项: 跳过文件数据 */
                long left = (long)size + skip_pad;
                while (left > 0) {
                    long chunk = (left > (long)sizeof(dbuf)) ? (long)sizeof(dbuf) : left;
                    long rr = sys_read(afd, dbuf, (unsigned long)chunk);
                    if (rr <= 0) break;
                    left -= rr;
                }
            }
            count++;
        }
        sys_close(afd);
        if (list) printf("共 %d 项\n", count);
        return 0;
    }
    printf("tar: 需要 -c / -x / -t 之一\n");
    return 1;
}

/* gzip 封装：存储模式 + CRC32 */
static uint32_t gz_crc32_raw(uint32_t crc, const uint8_t *buf, long len) {
    for (long i = 0; i < len; i++) {
        crc ^= buf[i];
        for (int k = 0; k < 8; k++)
            crc = (crc >> 1) ^ (0xEDB88320u & (0u - (crc & 1u)));
    }
    return crc;
}
static int gz_put32(int fd, uint32_t v) {
    uint8_t b[4];
    b[0] = (uint8_t)v;
    b[1] = (uint8_t)(v >> 8);
    b[2] = (uint8_t)(v >> 16);
    b[3] = (uint8_t)(v >> 24);
    return (write_all(fd, b, 4) == 4) ? 0 : -1;
}
static int gz_compress(int ofd, int ifd) {
    uint8_t hdr[10] = { 0x1f, 0x8b, 0x08, 0x00, 0, 0, 0, 0, 0x00, 0x03 };
    if (write_all(ofd, hdr, 10) != 10) return -1;
    static uint8_t buf[32768];
    uint32_t crc = 0xFFFFFFFFu;
    unsigned long long isize = 0;
    long r;
    while ((r = sys_read(ifd, buf, sizeof(buf))) > 0) {
        long off = 0;
        while (off < r) {
            long chunk = r - off;
            if (chunk > 65535) chunk = 65535;
            uint8_t bh[5];
            bh[0] = 0x00;                          /* BFINAL=0, BTYPE=00(存储) */
            bh[1] = (uint8_t)chunk;
            bh[2] = (uint8_t)(chunk >> 8);
            uint16_t nlen = (uint16_t)~((uint16_t)chunk);
            bh[3] = (uint8_t)nlen;
            bh[4] = (uint8_t)(nlen >> 8);
            if (write_all(ofd, bh, 5) != 5) return -1;
            if (write_all(ofd, buf + off, (size_t)chunk) != chunk) return -1;
            crc = gz_crc32_raw(crc, buf + off, chunk);
            isize += (unsigned long long)chunk;
            off += chunk;
        }
    }
    uint8_t fin[5] = { 0x01, 0x00, 0x00, 0xff, 0xff };   /* 空 final 块 */
    if (write_all(ofd, fin, 5) != 5) return -1;
    if (gz_put32(ofd, ~crc) != 0) return -1;
    if (gz_put32(ofd, (uint32_t)isize) != 0) return -1;
    return 0;
}
static int gz_decompress(int ofd, int ifd, int to_stdout) {
    uint8_t hdr[10];
    if (sys_read(ifd, hdr, 10) != 10) { printf("gunzip: 文件太短\n"); return 1; }
    if (hdr[0] != 0x1f || hdr[1] != 0x8b) { printf("gunzip: 不是 gzip 文件\n"); return 1; }
    if (hdr[3] != 0) { printf("gunzip: 不支持带扩展标志的 gzip\n"); return 1; }
    static uint8_t buf[8192];
    int got_final = 0;
    for (;;) {
        uint8_t bh[5];
        if (sys_read(ifd, bh, 1) != 1) break;
        int final = bh[0] & 1;
        int btype = (bh[0] >> 1) & 3;
        if (btype != 0) {
            printf("gunzip: 仅支持存储模式块(BTYPE=%d)\n", btype);
            return 1;
        }
        if (sys_read(ifd, bh, 4) != 4) break;
        int len = bh[0] | (bh[1] << 8);
        int nlen = bh[2] | (bh[3] << 8);
        if ((len ^ 0xFFFF) != nlen) { printf("gunzip: 块长度校验失败\n"); return 1; }
        int left = len;
        while (left > 0) {
            int chunk = left > (int)sizeof(buf) ? (int)sizeof(buf) : left;
            long rr = sys_read(ifd, buf, (unsigned long)chunk);
            if (rr <= 0) {                         /* 块内数据不足 = 文件被截断 */
                printf("gunzip: 数据块不完整(文件被截断)\n");
                return 1;
            }
            if (to_stdout) {
                /* 原实现把每块拷进栈上 tmp[8193] 再 printf("%s")：
                   ① 8KB 栈帧，对一个命令来说过重（应用栈共 64KB）；
                   ② "%s" 遇 0x00 就截断 —— 解压含 NUL 的内容会静默少字节，
                      而同文件别处的 tty_outn 早已按长度输出（PUTN 不查 '\0'）。
                   直接按长度输出，既去掉整块拷贝，也去掉这个截断陷阱。 */
                tty_outn((const char *)buf, (int)rr);
            } else {
                if (write_all(ofd, buf, (size_t)rr) != rr) {
                    printf("gunzip: 写入失败(磁盘已满?)\n");
                    return 1;
                }
            }
            left -= (int)rr;
        }
        if (final) { got_final = 1; break; }
    }
    if (!got_final) {                              /* 没有结束块: 不能当作解压成功 */
        printf("gunzip: 缺少结束块(文件被截断)\n");
        return 1;
    }
    return 0;
}
// 压缩 - gzip
static int cmd_gzip(int argc, char **argv) {
    int keep = 0;
    int start = 1;
    while (start < argc && argv[start][0] == '-') {
        if (strchr(argv[start], 'k')) keep = 1;
        start++;
    }
    if (start >= argc) {
        printf("错误: 用法: 压缩 <文件> [-k 保留原文件]\n");
        return 1;
    }
    int rc = 0;
    for (int i = start; i < argc; i++) {
        char src[512], dst[512];
        resolve_copy(argv[i], src, sizeof(src));
        snprintf(dst, sizeof(dst), "%s.gz", src);
        int ifd = sys_open(src, 0, 0);
        if (ifd < 0) { printf("gzip: 无法打开: %s\n", src); rc = 1; continue; }
        int ofd = sys_open(dst, 0x241, 0644);
        if (ofd < 0) { sys_create_file(dst); ofd = sys_open(dst, 0x241, 0644); }
        if (ofd < 0) { printf("gzip: 无法创建: %s\n", dst); sys_close(ifd); rc = 1; continue; }
        int cr = gz_compress(ofd, ifd);
        sys_close(ifd);
        sys_close(ofd);
        if (cr != 0) {
            /* 写入失败(磁盘满/部分写): 归档不可用, 绝不能删源文件, 并清掉半截产物 */
            printf("gzip: 写入失败, 已保留源文件: %s\n", src);
            sys_unlink(dst);
            rc = 1;
            continue;
        }
        if (!keep) sys_unlink(src);
        printf("压缩完成: %s -> %s\n", src, dst);
    }
    return rc;
}
// 解压 - gunzip
static int cmd_gunzip(int argc, char **argv) {
    int to_stdout = 0;
    int start = 1;
    while (start < argc && argv[start][0] == '-') {
        if (strchr(argv[start], 'c')) to_stdout = 1;
        start++;
    }
    if (start >= argc) {
        printf("错误: 用法: 解压 <文件.gz> [-c 输出到屏幕]\n");
        return 1;
    }
    int rc = 0;
    for (int i = start; i < argc; i++) {
        char src[512], dst[512];
        resolve_copy(argv[i], src, sizeof(src));
        int ifd = sys_open(src, 0, 0);
        if (ifd < 0) { printf("gunzip: 无法打开: %s\n", src); rc = 1; continue; }
        if (to_stdout) {
            gz_decompress(0, ifd, 1);
            sys_close(ifd);
            continue;
        }
        snprintf(dst, sizeof(dst), "%s", src);
        int dl = (int)strlen(dst);
        if (dl > 3 && strcmp(dst + dl - 3, ".gz") == 0) dst[dl - 3] = '\0';
        else snprintf(dst, sizeof(dst), "%s.out", src);
        int ofd = sys_open(dst, 0x241, 0644);
        if (ofd < 0) { sys_create_file(dst); ofd = sys_open(dst, 0x241, 0644); }
        if (ofd < 0) { printf("gunzip: 无法创建: %s\n", dst); sys_close(ifd); rc = 1; continue; }
        int r = gz_decompress(ofd, ifd, 0);
        sys_close(ifd);
        sys_close(ofd);
        if (r == 0) {
            sys_unlink(src);
            printf("解压完成: %s -> %s\n", src, dst);
        } else {
            /* 失败时保留 .gz(唯一完整数据), 清掉解了一半的目标文件 */
            sys_unlink(dst);
            printf("gunzip: 已保留源文件: %s\n", src);
            rc = 1;
        }
    }
    return rc;
}
// 查看压缩 - zcat
static int cmd_zcat(int argc, char **argv) {
    if (argc < 2) {
        printf("错误: 用法: 查看压缩 <文件.gz>\n");
        return 1;
    }
    int rc = 0;
    for (int i = 1; i < argc; i++) {
        char src[512];
        resolve_copy(argv[i], src, sizeof(src));
        int ifd = sys_open(src, 0, 0);
        if (ifd < 0) { printf("zcat: 无法打开: %s\n", src); rc = 1; continue; }
        if (gz_decompress(0, ifd, 1) != 0) rc = 1;
        sys_close(ifd);
    }
    return rc;
}

// 压缩2 - bzip2
/* 未实现，提示改用 gzip */
static int cmd_bzip2(int argc, char **argv) {
    (void)argc; (void)argv;
    printf("bzip2: 压缩算法未实现(需 BWT+Huffman, 工程量大)\n");
    printf("  可改用: 压缩 <文件>   (gzip 格式, 标准工具可解压)\n");
    return 1;
}

// 压缩包 - zip
/* ZIP 存储模式归档 */
static void zip_put16(int fd, unsigned v) {
    uint8_t b[2];
    b[0] = (uint8_t)v;
    b[1] = (uint8_t)(v >> 8);
    sys_write(fd, b, 2);
}
static void zip_put32(int fd, unsigned long v) {
    uint8_t b[4];
    b[0] = (uint8_t)v;
    b[1] = (uint8_t)(v >> 8);
    b[2] = (uint8_t)(v >> 16);
    b[3] = (uint8_t)(v >> 24);
    sys_write(fd, b, 4);
}
static int cmd_zip(int argc, char **argv) {
    int start = 1;
    if (start < argc && strcmp(argv[start], "-r") == 0) {
        printf("zip: 目录递归暂不支持, 请用: 打包 -cf 归档.tar <目录>\n");
        return 1;
    }
    if (argc - start < 2) {
        printf("错误: 用法: 压缩包 <归档名.zip> <文件...>\n");
        return 1;
    }
    char zpath[512];
    resolve_copy(argv[start], zpath, sizeof(zpath));
    int zfd = sys_open(zpath, 0x241, 0644);
    if (zfd < 0) { sys_create_file(zpath); zfd = sys_open(zpath, 0x241, 0644); }
    if (zfd < 0) { printf("zip: 无法创建: %s\n", zpath); return 1; }
    static struct { char name[180]; unsigned long crc, size, off; } ents[64];
    int ne = 0;
    unsigned long pos = 0;
    static unsigned char zbuf[4096];
    for (int i = start + 1; i < argc && ne < 64; i++) {
        char fp[512];
        resolve_copy(argv[i], fp, sizeof(fp));
        int ifd = sys_open(fp, 0, 0);
        if (ifd < 0) { printf("zip: 无法打开: %s\n", fp); continue; }
        long sz = 0, r;
        unsigned long crc = 0xFFFFFFFFu;
        while ((r = sys_read(ifd, zbuf, sizeof(zbuf))) > 0) {
            sz += r;
            crc = gz_crc32_raw(crc, zbuf, r);
        }
        crc = ~crc;
        /* 回绕同一个 fd 再读一遍，不再 close + 二次 open。
           旧实现若二次 open 失败，头/中央目录仍按首轮 sz 登记，但实际 0 字节数据
           → 条目声明长度与文件布局不符，归档整体错位。 */
        if (sys_lseek(ifd, 0, 0) < 0) {
            printf("zip: 无法回绕输入, 跳过: %s\n", fp);
            sys_close(ifd);
            continue;
        }
        const char *nm = argv[i];
        while (*nm == '/') nm++;
        unsigned nl = (unsigned)strlen(nm);
        if (nl > 170) nl = 170;
        unsigned long off = pos;
        zip_put32(zfd, 0x04034b50); pos += 4;
        zip_put16(zfd, 20); pos += 2;
        zip_put16(zfd, 0);  pos += 2;
        zip_put16(zfd, 0);  pos += 2;
        zip_put16(zfd, 0);  pos += 2;
        zip_put16(zfd, 0);  pos += 2;
        zip_put32(zfd, crc); pos += 4;
        zip_put32(zfd, (unsigned long)sz); pos += 4;
        zip_put32(zfd, (unsigned long)sz); pos += 4;
        zip_put16(zfd, nl); pos += 2;
        zip_put16(zfd, 0);  pos += 2;
        long copied = 0;
        unsigned long crc2 = 0xFFFFFFFFu;
        int bad = 0;
        if (write_all(zfd, nm, nl) != (ssize_t)nl) bad = 1;
        else pos += nl;
        while (!bad && copied < sz && (r = sys_read(ifd, zbuf, sizeof(zbuf))) > 0) {
            long k = r;
            if (k > sz - copied) k = sz - copied;    /* 文件在两轮间变长: 只取首轮长度 */
            crc2 = gz_crc32_raw(crc2, zbuf, (unsigned long)k);
            if (write_all(zfd, zbuf, (size_t)k) != k) { bad = 1; break; }
            copied += k; pos += k;
        }
        sys_close(ifd);
        if (bad || copied != sz || ~crc2 != crc) {
            /* 头里已写死首轮 sz/crc，数据轮对不上就只能丢弃归档，不能登记假条目 */
            sys_close(zfd);
            sys_unlink(zpath);
            printf("zip: %s 二次读取或写入不一致, 已删除不完整归档\n", nm);
            return 1;
        }
        /* 头部那些 zip_put16/32 没有逐一判返回值。sys_lseek(fd,0,1) 相当于 ftell，
           而 aura_write 只在成功时推进 f_pos —— 手工 pos 与真实位置不符即说明
           某次写入失败，中央目录偏移会算错，必须丢弃归档。 */
        if (sys_lseek(zfd, 0, 1) != (off_t)pos) {
            sys_close(zfd);
            sys_unlink(zpath);
            printf("zip: 写入位置不一致, 已删除不完整归档: %s\n", nm);
            return 1;
        }
        snprintf(ents[ne].name, sizeof(ents[0].name), "%s", nm);
        ents[ne].crc = crc;
        ents[ne].size = (unsigned long)sz;
        ents[ne].off = off;
        ne++;
        printf("  添加: %s (%ld 字节)\n", nm, sz);
    }
    unsigned long cd_off = pos;
    for (int i = 0; i < ne; i++) {
        unsigned nl = (unsigned)strlen(ents[i].name);
        zip_put32(zfd, 0x02014b50); pos += 4;
        zip_put16(zfd, 20); pos += 2;
        zip_put16(zfd, 20); pos += 2;
        zip_put16(zfd, 0);  pos += 2;
        zip_put16(zfd, 0);  pos += 2;
        zip_put16(zfd, 0);  pos += 2;
        zip_put16(zfd, 0);  pos += 2;
        zip_put32(zfd, ents[i].crc); pos += 4;
        zip_put32(zfd, ents[i].size); pos += 4;
        zip_put32(zfd, ents[i].size); pos += 4;
        zip_put16(zfd, nl); pos += 2;
        zip_put16(zfd, 0);  pos += 2;
        zip_put16(zfd, 0);  pos += 2;
        zip_put16(zfd, 0);  pos += 2;
        zip_put16(zfd, 0);  pos += 2;
        zip_put32(zfd, 0);  pos += 4;
        zip_put32(zfd, ents[i].off); pos += 4;
        sys_write(zfd, ents[i].name, nl); pos += nl;
    }
    zip_put32(zfd, 0x06054b50); pos += 4;
    zip_put16(zfd, 0); pos += 2;
    zip_put16(zfd, 0); pos += 2;
    zip_put16(zfd, ne); pos += 2;
    zip_put16(zfd, ne); pos += 2;
    zip_put32(zfd, pos - cd_off); pos += 4;
    zip_put32(zfd, cd_off); pos += 4;
    zip_put16(zfd, 0); pos += 2;
    if (sys_lseek(zfd, 0, 1) != (off_t)pos) {
        sys_close(zfd);
        sys_unlink(zpath);
        printf("zip: 中央目录写入不完整, 已删除归档\n");
        return 1;
    }
    sys_close(zfd);
    printf("已创建 zip: %s (%d 个条目, %lu 字节)\n", zpath, ne, pos);
    return 0;
}

// 解压包 - unzip
/* 解压 ZIP 条目；-l 仅列表 */
static int cmd_unzip(int argc, char **argv) {
    int list_only = 0, start = 1;
    if (start < argc && strcmp(argv[start], "-l") == 0) { list_only = 1; start++; }
    if (start >= argc) {
        printf("错误: 用法: 解压包 <归档.zip> [-l]\n");
        return 1;
    }
    char zpath[512];
    resolve_copy(argv[start], zpath, sizeof(zpath));
    int zfd = sys_open(zpath, 0, 0);
    if (zfd < 0) { printf("unzip: 无法打开: %s\n", zpath); return 1; }
    static unsigned char zbuf[4096];
    int count = 0;
    for (;;) {
        unsigned char h[30];
        if (sys_read(zfd, h, 4) != 4) break;
        unsigned long sig = (unsigned long)h[0] | ((unsigned long)h[1] << 8) |
                            ((unsigned long)h[2] << 16) | ((unsigned long)h[3] << 24);
        if (sig != 0x04034b50) break;
        if (sys_read(zfd, h, 26) != 26) break;
        unsigned method = h[2] | (h[3] << 8);
        unsigned long comp_size = (unsigned long)h[14] | ((unsigned long)h[15] << 8) |
                                  ((unsigned long)h[16] << 16) | ((unsigned long)h[17] << 24);
        unsigned long size = (unsigned long)h[18] | ((unsigned long)h[19] << 8) |
                             ((unsigned long)h[20] << 16) | ((unsigned long)h[21] << 24);
        unsigned nlen = h[22] | (h[23] << 8);
        unsigned elen = h[24] | (h[25] << 8);
        char name[180];
        if (nlen >= sizeof(name)) nlen = sizeof(name) - 1;
        if (nlen && sys_read(zfd, name, nlen) != (long)nlen) break;
        name[nlen] = '\0';
        while (elen > 0) {
            unsigned chunk = elen > sizeof(zbuf) ? (unsigned)sizeof(zbuf) : elen;
            long rr = sys_read(zfd, zbuf, chunk);
            if (rr <= 0) break;
            elen -= (unsigned)rr;
        }
        if (list_only && method == 0) {
            printf("%10lu  %s\n", size, name);
        } else if (method != 0) {
            printf("unzip: %s 使用了压缩方法 %u(仅支持存储模式), 跳过\n", name, method);
        } else {
            char full[512];
            resolve_copy(name, full, sizeof(full));
            int ofd = sys_open(full, 0x241, 0644);
            if (ofd < 0) { sys_create_file(full); ofd = sys_open(full, 0x241, 0644); }
            unsigned long left = comp_size;
            while (left > 0) {
                unsigned chunk = left > sizeof(zbuf) ? (unsigned)sizeof(zbuf) : (unsigned)left;
                long rr = sys_read(zfd, zbuf, chunk);
                if (rr <= 0) break;
                if (ofd >= 0) sys_write(ofd, zbuf, (unsigned long)rr);
                left -= (unsigned long)rr;
            }
            if (ofd >= 0) sys_close(ofd);
            printf("解出: %s (%lu 字节)\n", full, size);
        }
        count++;
    }
    sys_close(zfd);
    if (list_only) printf("共 %d 个条目\n", count);
    return 0;
}

// ==================== 硬件信息命令实现 ====================

// 列块设备 - lsblk
/* 读取内核磁盘枚举 */
static void term_disk_cb(const char *name, const char *label, uint64_t total_size,
                         uint64_t free_size, bool is_system, void *arg) {
    int *n = (int *)arg;
    (void)free_size;
    printf("  %-12s %6luM  %-10s %s\n", name,
           (unsigned long)(total_size / (1024UL * 1024UL)),
           label ? label : "", is_system ? "[系统盘]" : "");
    (*n)++;
}
static int cmd_lsblk(int argc, char **argv) {
    (void)argc; (void)argv;
    extern void disk_enum(void (*cb)(const char *, const char *, uint64_t,
                                     uint64_t, bool, void *), void *arg);
    int n = 0;
    printf("设备          容量  卷标        说明\n");
    disk_enum(term_disk_cb, &n);
    if (n == 0) printf("  (内核未报告任何磁盘)\n");
    printf("共 %d 个磁盘(数据源: 内核 disk_enum)\n", n);
    return 0;
}

// 列PCI - lspci
static int cmd_lspci(int argc, char **argv) {

    (void)argc; (void)argv;

    /* 内核未导出 PCI 枚举接口 */

    printf("PCI 设备枚举: 内核未导出该接口(驱动内部使用配置空间)。\n");

    printf("本机已装载的设备驱动: 帧缓冲、PS/2 键鼠、AHCI 磁盘、e1000 网卡。\n");

    return 0;

}


// 列USB - lsusb
static int cmd_lsusb(int argc, char **argv) {

    (void)argc; (void)argv;

    /* 内核未导出 USB 枚举接口 */

    printf("USB 设备枚举: 内核未导出该接口(仅 xHCI 轮询 usb_xhci_poll)。\n");

    printf("说明: 本系统键鼠走 PS/2 控制器, 不占 USB 通道。\n");

    return 0;

}


// 内核日志 - dmesg
/* 显示最近 4KB 内核日志 */
static int cmd_dmesg(int argc, char **argv) {
    (void)argc; (void)argv;
    static char lbuf[4097];
    int total = klog_read(0, 0, 0);              /* 探测日志总长度 */
    if (total <= 0) {
        printf("dmesg: 内核日志为空\n");
        return 0;
    }
    int off = (total > 4096) ? (total - 4096) : 0;
    int n = klog_read(lbuf, sizeof(lbuf), off);
    if (n > 0) tty_outn(lbuf, n);      /* printf 单次上限 2047 字节, 日志必须分块 */
    if (off > 0) printf("\n(日志共 %d 字节, 已显示最近 %d 字节)\n", total, n);
    return 0;
}

// CPU信息 - lscpu
/* 读取真实核数 */
static int cmd_lscpu(int argc, char **argv) {
    (void)argc; (void)argv;
    unsigned nc = (unsigned)sched_cpu_count();
    printf("Architecture:        x86_64\n");
    printf("CPU(s):              %u\n", nc);
    printf("Thread(s) per core:  1\n");
    printf("Core(s) per socket:  %u\n", nc);
    printf("Socket(s):           1\n");
    printf("调度器:              ☰(%u 核可用)\n", nc);
    unsigned nt = (unsigned)sched_task_count();
    printf("终端外壳:            %s\n", nt ? "调度任务(TCB)" : "BSP 主线同步执行");
    printf("应用承接核:          %u 个\n", nt ? nc : ((nc > 1) ? (nc - 1) : 0));
    return 0;
}

// 硬件信息 - dmidecode
static int cmd_dmidecode(int argc, char **argv) {

    (void)argc; (void)argv;

    /* 内核未解析 SMBIOS 表 */

    printf("DMI/SMBIOS 信息: 本系统不提供 —— 内核未解析 SMBIOS 表。\n");

    printf("可用的真实硬件信息: 看内存(内存占用) / 列块设备(磁盘) / 看中断。\n");

    return 0;

}


// 硬盘 - hdparm
static int cmd_hd(int argc, char **argv) {
    (void)argc; (void)argv;
    /* 仅报告真实磁盘容量 */
    extern void disk_enum(void (*cb)(const char *, const char *, uint64_t,
                                     uint64_t, bool, void *), void *arg);
    printf("=== 磁盘信息(仅内核可提供项) ===\n");
    int n = 0;
    disk_enum(term_disk_cb, &n);
    if (n == 0) printf("  (内核未报告任何磁盘)\n");
    printf("说明: 型号/固件/序列号/SMART 需 ATA IDENTIFY 接口, 内核未导出。\n");
    return 0;
}

// ==================== 磁盘/分区命令实现 ====================

// 复制块 - dd
static int cmd_dd(int argc, char **argv) {
    if (argc < 3) {
        printf("错误: 用法: 复制块 if=<输入> of=<输出> [bs=大小] [count=数量]\n");
        printf("  复制块 if=/dev/zero of=/dev/sdb bs=1M count=100\n");
        return 1;
    }
    const char *input = NULL, *output = NULL;
    int bs = 512, count = 1;
    for (int i = 1; i < argc; i++) {
        if (starts_with(argv[i], "if=")) input = argv[i] + 3;
        if (starts_with(argv[i], "of=")) output = argv[i] + 3;
        if (starts_with(argv[i], "bs=")) bs = simple_atoi(argv[i] + 3);
        if (starts_with(argv[i], "count=")) count = simple_atoi(argv[i] + 6);
    }
    if (!input || !output) {
        printf("错误: 需要指定 if= 和 of=\n");
        return 1;
    }
    if (bs <= 0) bs = 512;
    if (bs > 4096) bs = 4096;             /* 内部缓冲上限 */
    if (count <= 0) count = 1;

    int zero_src = (strcmp(input, "/dev/zero") == 0);
    char inbuf[520], outbuf[520];
    int in = -1;
    if (!zero_src) {
        resolve_copy(input, inbuf, sizeof(inbuf));
        in = sys_open(inbuf, 0, 0);
        if (in < 0) { printf("dd: 无法打开输入: %s\n", inbuf); return 1; }
    }
    resolve_copy(output, outbuf, sizeof(outbuf));
    int out = sys_open(outbuf, 0x241, 0644);      /* O_WRONLY|O_CREAT|O_TRUNC */
    if (out < 0) { sys_create_file(outbuf); out = sys_open(outbuf, 0x241, 0644); }
    if (out < 0) {
        printf("dd: 无法创建输出: %s\n", outbuf);
        if (in >= 0) sys_close(in);
        return 1;
    }
    static char dbuf[4096];
    long done = 0;
    int err = 0;
    for (int i = 0; i < count; i++) {
        long got = 0;
        if (zero_src) {
            for (int k = 0; k < bs; k++) dbuf[k] = 0;
            got = bs;
        } else {
            while (got < bs) {
                long r = sys_read(in, dbuf + got, (size_t)(bs - got));
                if (r <= 0) break;
                got += r;
            }
        }
        if (got <= 0) break;
        if (write_all(out, dbuf, (size_t)got) != got) { err = 1; break; }
        done += got;
        if (got < bs) break;                  /* 输入已到末尾 */
    }
    if (in >= 0) sys_close(in);
    sys_close(out);
    if (err) { printf("dd: 写入失败\n"); return 1; }
    printf("已复制: %ld 字节\n", done);
    return 0;
}

// 分区 - fdisk
static int cmd_fdisk(int argc, char **argv) {
    (void)argc; (void)argv;
    /* 无分区表接口，列出磁盘 */
    extern void disk_enum(void (*cb)(const char *, const char *, uint64_t,
                                     uint64_t, bool, void *), void *arg);
    int n = 0;
    printf("本系统无分区表编辑接口(内核未导出); 现有磁盘:\n");
    disk_enum(term_disk_cb, &n);
    if (n == 0) printf("  (内核未报告任何磁盘)\n");
    printf("说明: 磁盘按整卷挂载使用(挂载 <磁盘路径> <挂载点>), 无分区概念。\n");
    return 0;
}

// 格式化 - mkfs
static int cmd_mkfs(int argc, char **argv) {
    (void)argc; (void)argv;
    /* 无格式化接口，拒绝执行 */
    printf("格式化: 本系统不支持 —— 内核未提供格式化/建文件系统接口。\n");
    printf("        (磁盘卷出厂/镜像内已是 FAT, 直接 挂载 即可使用)\n");
    return 1;
}

// 文件系统类型 - fstype
static int cmd_fstype(int argc, char **argv) {
    (void)argc; (void)argv;
    /* 报告实际文件系统类型 */
    printf("本系统使用的文件系统类型:\n");
    printf("  /        Aura内存文件系统(内核 ☷.c)\n");
    printf("  磁盘卷   FAT(经 sys_mount_fat 挂载, 参见 挂载/卸载)\n");
    printf("说明: 本系统无 ext4/ext3 等☷磁盘, 无按设备查询类型接口。\n");
    return 0;
}

// 块设备ID - blkid
static int cmd_blkid(int argc, char **argv) {
    (void)argc; (void)argv;
    /* 报告磁盘名与卷标 */
    extern void disk_enum(void (*cb)(const char *, const char *, uint64_t,
                                     uint64_t, bool, void *), void *arg);
    int n = 0;
    disk_enum(term_disk_cb, &n);
    if (n == 0) printf("(内核未报告任何磁盘; 本系统无 UUID/PARTUUID 接口)\n");
    return 0;
}

// ==================== 网络命令实现 ====================

// 网络地址 - ip
/* 读取网络状态 */
static int cmd_ip(int argc, char **argv) {
    char buf[1024];
    if (argc < 2 || strcmp(argv[1], "addr") == 0 || strcmp(argv[1], "a") == 0 ||
        strcmp(argv[1], "link") == 0 || strcmp(argv[1], "l") == 0 ||
        strcmp(argv[1], "route") == 0 || strcmp(argv[1], "r") == 0) {
        if (net_status_query(buf, sizeof(buf)) >= 0) {
            printf("%s\n", buf);
            return 0;
        }
        printf("(网络栈未就绪)\n");
        return 1;
    }
    printf("用法: 网络地址 [addr|link|route]\n");
    return 1;
}

// 套接字 - ss
/* 读取套接字统计 */
static int cmd_ss(int argc, char **argv) {
    (void)argc; (void)argv;
    char buf[1024];
    if (net_status_query(buf, sizeof(buf)) >= 0) {
        printf("%s\n", buf);
        return 0;
    }
    printf("(网络栈未就绪)\n");
    return 1;
}

// ==================== HTTP 客户端（wget/curl 共用） ====================
/* socket API 声明 */

/* 解析 URL。0 成功 */
static int http_parse_url(const char *url, char *host, int host_max,
                          int *port, char *path, int path_max) {
    const char *p = url;
    if (strncmp(p, "http://", 7) == 0) p += 7;
    else if (strncmp(p, "https://", 8) == 0) {
        printf("(注意: HTTPS 未实现加密, 按 HTTP 明文尝试)\n");
        p += 8;
    }
    const char *slash = strchr(p, '/');
    const char *colon = strchr(p, ':');
    int hl;
    if (colon && (!slash || colon < slash)) {
        hl = (int)(colon - p);
        *port = 0;
        for (const char *q = colon + 1; *q >= '0' && *q <= '9'; q++)
            *port = *port * 10 + (*q - '0');
        if (*port <= 0) *port = 80;
    } else {
        hl = slash ? (int)(slash - p) : (int)strlen(p);
        *port = 80;
    }
    if (hl <= 0 || hl >= host_max) return -1;
    for (int i = 0; i < hl; i++) host[i] = p[i];
    host[hl] = '\0';
    if (slash) snprintf(path, path_max, "%s", slash);
    else snprintf(path, path_max, "/");
    return 0;
}

/* 解析点分十进制 IP。0 成功 */
static int ip_parse(const char *s, uint32_t *out) {
    uint32_t parts[4];
    int n = 0;
    const char *p = s;
    while (n < 4) {
        uint32_t v = 0;
        int digits = 0;
        while (*p >= '0' && *p <= '9') { v = v * 10 + (uint32_t)(*p++ - '0'); digits++; }
        if (!digits) break;
        parts[n++] = v;
        if (*p == '.') p++;
        else break;
    }
    if (n != 4) return -1;
    *out = (parts[0] << 24) | (parts[1] << 16) | (parts[2] << 8) | parts[3];
    return 0;
}

/* HTTP GET 请求 */
static int http_get(const char *host, int port, const char *path, int ofd, int head_only) {
    uint32_t ip = 0;
    if (ip_parse(host, &ip) != 0) {
        int r = dns_query_sync(host, &ip);
        if (r != 1) { printf("http: 无法解析域名: %s\n", host); return -1; }
    }
    struct { uint16_t family; uint16_t port_be; uint32_t ip_be; uint8_t pad[8]; } sa;
    for (int i = 0; i < (int)sizeof(sa); i++) ((uint8_t *)&sa)[i] = 0;
    sa.family = 2;                        /* AF_INET */
    sa.port_be = (uint16_t)(((port & 0xFF) << 8) | ((port >> 8) & 0xFF));
    sa.ip_be = ip;
    int fd = sys_socket(2, 1, 0);         /* AF_INET, SOCK_STREAM */
    if (fd < 0) { printf("http: 创建套接字失败\n"); return -1; }
    /* 轮询连接状态 */
    sys_connect(fd, (const struct sockaddr *)&sa, 16);
    {
        int st = 0, w = 0;
        for (; w < 3000; w++) {
            st = net_connect_state(fd);
            if (st == 1) break;
            if (st < 0) break;
            sched_yield();
        }
        if (st != 1) { printf("http: 连接失败: %s:%d (状态 %d)\n", host, port, st); sys_close_socket(fd); return -1; }
    }
    char req[600];
    snprintf(req, sizeof(req),
             "GET %s HTTP/1.0\r\nHost: %s\r\nUser-Agent: aura-http/1.0\r\nConnection: close\r\n\r\n",
             path, host);
    sys_send(fd, req, (int)strlen(req), 0);
    static char rbuf[2048];
    long total = 0, body_bytes = 0;
    int header_done = 0;
    int dm = 0;                          /* "\r\n\r\n" 已匹配的前缀长度(跨包保持) */
    /* 收包循环；0 = 暂无数据，对端关闭才是 EOF */
    for (int iter = 0; iter < 200000; iter++) {
        int n = sys_recv(fd, rbuf, (int)sizeof(rbuf) - 1, 0);
        if (n < 0) { sched_yield(); continue; }
        if (n == 0) {
            if (net_socket_state(fd) == 2) break;   /* 对端关闭 = EOF */
            if (net_connect_state(fd) < 0) break;   /* 连接失败 */
            sched_yield(); continue;                 /* 连接中/暂无数据 */
        }
        rbuf[n] = '\0';
        int start = 0;
        if (!header_done) {
            /* 跨包状态机: 头尾分隔符可能被 TCP 分成两段, 不能只看单包 */
            for (int i = 0; i < n; i++) {
                if (rbuf[i] == "\r\n\r\n"[dm]) {
                    if (++dm == 4) { header_done = 1; start = i + 1; break; }
                } else {
                    dm = (rbuf[i] == '\r') ? 1 : 0;
                }
            }
            if (!header_done) {           /* 头未完整: 存文件时不打印 */
                if (ofd < 0) tty_outn(rbuf, n);
                total += n;
                if (total > 65536) break;
                continue;
            }
            if (ofd < 0 && start > 0) tty_outn(rbuf, start);   /* 头 + 空行 */
            if (head_only) { sys_close_socket(fd); return 0; }
        }
        if (header_done && n > start) {
            long blen = n - start;
            if (ofd >= 0) {
                if (write_all(ofd, rbuf + start, (size_t)blen) != blen) break;   /* 写入失败即停 */
            } else {
                tty_outn(rbuf + start, (int)blen);                 /* 二进制安全: 按长度输出 */
            }
            body_bytes += blen;
        }
        total += n;
        if (total > 32 * 1024 * 1024) break;   /* 上限 32MB */
    }
    sys_close_socket(fd);
    if (!header_done) { printf("http: 未收到完整响应\n"); return -1; }
    if (ofd >= 0) printf("已保存 %ld 字节\n", body_bytes);
    return 0;
}

// 下载 - wget
/* HTTP 下载；-O 指定文件名 */
static int cmd_wget(int argc, char **argv) {
    const char *url = NULL;
    const char *output = NULL;
    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "-O") == 0 && i + 1 < argc) output = argv[++i];
        else if (argv[i][0] != '-') url = argv[i];
    }
    if (!url) {
        printf("错误: 用法: 下载 <http://主机/路径> [-O 文件名]\n");
        return 1;
    }
    char host[128], path[256];
    int port;
    if (http_parse_url(url, host, sizeof(host), &port, path, sizeof(path)) != 0) {
        printf("wget: URL 解析失败\n");
        return 1;
    }
    char fname[80];
    if (output) {
        snprintf(fname, sizeof(fname), "%s", output);
    } else {
        const char *slash = strrchr(path, '/');
        const char *nm = (slash && slash[1]) ? slash + 1 : "index.html";
        int k = 0;
        while (nm[k] && nm[k] != '?' && k < 60) { fname[k] = nm[k]; k++; }
        fname[k] = '\0';
        if (k == 0) snprintf(fname, sizeof(fname), "index.html");
    }
    char fp[512];
    resolve_copy(fname, fp, sizeof(fp));
    printf("正在下载: %s -> %s\n", url, fp);
    int ofd = sys_open(fp, 0x241, 0644);
    if (ofd < 0) { sys_create_file(fp); ofd = sys_open(fp, 0x241, 0644); }
    if (ofd < 0) { printf("wget: 无法创建: %s\n", fp); return 1; }
    int r = http_get(host, port, path, ofd, 0);
    sys_close(ofd);
    return r == 0 ? 0 : 1;
}

// 抓取 - curl
/* HTTP GET；-o 存文件 -I 仅头 */
static int cmd_curl(int argc, char **argv) {
    const char *url = NULL;
    const char *output = NULL;
    int head_only = 0;
    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "-o") == 0 && i + 1 < argc) output = argv[++i];
        else if (strcmp(argv[i], "-I") == 0) head_only = 1;
        else if (argv[i][0] != '-') url = argv[i];
    }
    if (!url) {
        printf("错误: 用法: 抓取 <http://主机/路径> [-o 文件名] [-I]\n");
        return 1;
    }
    char host[128], path[256];
    int port;
    if (http_parse_url(url, host, sizeof(host), &port, path, sizeof(path)) != 0) {
        printf("curl: URL 解析失败\n");
        return 1;
    }
    int ofd = -1;
    if (output) {
        char fp[512];
        resolve_copy(output, fp, sizeof(fp));
        ofd = sys_open(fp, 0x241, 0644);
        if (ofd < 0) { sys_create_file(fp); ofd = sys_open(fp, 0x241, 0644); }
        if (ofd < 0) { printf("curl: 无法创建: %s\n", fp); return 1; }
    }
    int r = http_get(host, port, path, ofd, head_only);
    if (ofd >= 0) sys_close(ofd);
    return r == 0 ? 0 : 1;
}

// ==================== 软件包管理命令实现 ====================

// 软件包 - apt
static int cmd_apt(int argc, char **argv) {
    if (argc < 2) {
        printf("用法: 软件包 <命令>\n");
        printf("  软件包 源列表             列出可用软件\n");
        printf("  软件包 install <名称>     安装软件包\n");
        printf("  软件包 install-deb        安装内嵌真实 deb（tree 2.1.1 演示）\n");
        printf("  软件包 install-deb 强制   强制安装 deb（跳过依赖）\n");
        printf("  软件包 install-file <deb>  安装下载下来的 .deb 文件\n");
        printf("  软件包 remove <名称>      卸载软件包\n");
        printf("  软件包 search <关键词>    搜索软件源\n");
        printf("  软件包 list               列出已安装软件包\n");
        printf("  软件包 show <名称>        显示软件包信息\n");
        return 0;
    }
    const char *cmd = argv[1];
    if (strcmp(cmd, "源列表") == 0 || strcmp(cmd, "update") == 0) {
        pkg_source_list();              /* 真实软件源 */
    } else if (strcmp(cmd, "install-deb") == 0) {
        bool force = (argc >= 3 && strcmp(argv[2], "强制") == 0);
        deb_install_embedded(force);    /* 安装内嵌 deb */
    } else if (strcmp(cmd, "install-file") == 0 && argc >= 3) {
        /* 安装下载的 .deb */
        char fp[512];
        resolve_copy(argv[2], fp, sizeof(fp));
        int ifd = sys_open(fp, 0, 0);
        if (ifd < 0) { printf("软件包: 无法打开: %s\n", fp); return 1; }
        long sz = 0;
        { char b[4096]; long n; while ((n = sys_read(ifd, b, sizeof(b))) > 0) sz += n; }
        sys_close(ifd);
        if (sz <= 0) { printf("软件包: 文件为空或不可读\n"); return 1; }
        void *buf = kmalloc((unsigned long)sz, GFP_KERNEL);
        if (!buf) { printf("软件包: 内存不足(%ld 字节)\n", sz); return 1; }
        ifd = sys_open(fp, 0, 0);
        long off = 0;
        { char b[4096]; long n; while ((n = sys_read(ifd, b, sizeof(b))) > 0) { memcpy((char *)buf + off, b, (size_t)n); off += n; } }
        sys_close(ifd);
        int r = deb_install_from_mem(buf, (unsigned long)sz, 0);
        kfree(buf);
        if (r != 0) printf("软件包: 安装失败(返回 %d)\n", r);
    } else if (strcmp(cmd, "install") == 0 && argc >= 3) {
        pkg_install(argv[2]);           /* 真实安装 */
    } else if (strcmp(cmd, "remove") == 0 && argc >= 3) {
        pkg_remove(argv[2], false);     /* 真实卸载 */
    } else if (strcmp(cmd, "search") == 0 && argc >= 3) {
        pkg_search(argv[2]);            /* 真实搜索 */
    } else if (strcmp(cmd, "list") == 0) {
        pkg_list_installed();           /* 真实列表 */
    } else if (strcmp(cmd, "show") == 0 && argc >= 3) {
        pkg_show(argv[2]);              /* 真实详情 */
    } else {
        printf("未知命令: %s（'软件包' 查看用法）\n", cmd);
    }
    return 0;
}

// 安装包
static int cmd_instpkg(int argc, char **argv) {
    if (argc < 2) {
        printf("用法: 安装包 <选项>\n");
        printf("  安装包 -i <名称>   安装软件包\n");
        printf("  安装包 -r <名称>   卸载软件包\n");
        printf("  安装包 -l          列出已安装包\n");
        printf("  安装包 -s <名称>   显示包状态\n");
        return 0;
    }
    const char *opt = argv[1];
    if (strcmp(opt, "-i") == 0 && argc >= 3) {
        pkg_install(argv[2]);           /* 安装 */
    } else if (strcmp(opt, "-r") == 0 && argc >= 3) {
        pkg_remove(argv[2], false);     /* 卸载 */
    } else if (strcmp(opt, "-l") == 0) {
        pkg_list_installed();           /* 列出 */
    } else if (strcmp(opt, "-s") == 0 && argc >= 3) {
        pkg_show(argv[2]);              /* 查询 */
    } else {
        printf("未知选项: %s（'安装包' 查看用法）\n", opt);
    }
    return 0;
}

// 安装 - 安装 .aua 应用包
static int cmd_install(int argc, char **argv) {
    if (argc < 2) {
        printf("用法: 安装 <包名>.aua\n");
        printf("  安装 计算器.aua           从 as/ 当前目录安装\n");
        printf("  安装 as/源/计算器.aua     从指定路径安装\n");
        printf("  安装 /sw/src/xxx.aua      从硬盘软件源安装\n");
        printf("说明: 把任意 .aua 包装入 as/ 并刷新任务栏，立即可启动。\n");
        return 0;
    }
    int rc = pkg_install_aura(argv[1]);
    if (rc == 0)
        printf("安装成功: %s（任务栏已刷新，可启动）\n", argv[1]);
    else
        printf("安装失败: %s（确认 .aua 路径正确）\n", argv[1]);
    return rc;
}

/* 直接运行 .aua 文件 */
static int cmd_run(int argc, char **argv) {
    if (argc < 2) {
        printf("用法: 运行 <包名.aua>\n");
        printf("  运行 终端.aua                直接启动 as/终端.aua\n");
        printf("  运行 as/源/计算器.aua        直接启动指定路径的包\n");
        printf("  ./计算器.aua                 同上(当前目录 ./) \n");
        printf("说明: .aua 是AuraOS可执行文件格式, 直接运行不需安装。\n");
        return 0;
    }
    /* 补全包路径 */
    char path[256];
    const char *src = argv[1];
    if (src[0] == '.' && src[1] == '/') src += 2;
    if (strchr(src, '/') == NULL) {
        /* 新布局: run/<应用名>/<应用名>.aua；带 .aua 后缀时去掉后缀作目录名。 */
        char name[128];
        snprintf(name, sizeof(name), "%s", src);
        char *dot = strrchr(name, '.');
        if (dot && strcmp(dot, ".aua") == 0) *dot = '\0';
        snprintf(path, sizeof(path), "run/%s/%s", name, src);
    } else {
        snprintf(path, sizeof(path), "%s", src);
    }
    printf("正在启动: %s\n", path);
    /* 透传参数 */
    int rc = run_aura_app(path, argc - 2, argv + 2);
    if (rc != 0) printf("启动失败: %s (rc=%d)\n", path, rc);
    return rc;
}

/* 启动图形界面：加载桌面 */
static int term_gui_launch(void);              /* 定义在下方任务化辅助函数之后 */
static int cmd_gui(int argc, char **argv) {
    (void)argc; (void)argv;
    return term_gui_launch();
}

// ==================== 服务管理命令实现 ====================

// 服务 - systemctl
/* 服务框架：内置服务真实状态 + 用户服务文件 */
static const char *svc_file_path(void) {
    static char p[192];
    const char *h = tf_home_dir();
    snprintf(p, sizeof(p), "%s/服务", (h && *h) ? h : "");
    return p;
}

static int svc_load(char *buf, int cap) {
    buf[0] = '\0';
    int fd = sys_open(svc_file_path(), 0, 0);
    if (fd < 0) return 0;
    long n = sys_read(fd, buf, (unsigned long)(cap - 1));
    sys_close(fd);
    if (n < 0) n = 0;
    buf[n] = '\0';
    return (int)n;
}

static int svc_store(const char *buf, int len) {
    sys_create_file(svc_file_path());
    int fd = sys_open(svc_file_path(), 0x241, 0644);
    if (fd < 0) return -1;
    if (len > 0) sys_write(fd, buf, (unsigned long)len);
    sys_close(fd);
    return 0;
}

/* 内置服务表 */
static const char *svc_builtin_name(int i) {
    static const char *bl[] = { "Aura核心", "调度器", "网络管理", "文件系统", NULL };
    return (i >= 0 && bl[i]) ? bl[i] : NULL;
}
static int svc_builtin_index(const char *name) {
    for (int i = 0; svc_builtin_name(i); i++)
        if (strcmp(name, svc_builtin_name(i)) == 0) return i;
    return -1;
}

/* 内置服务状态 */
static void svc_builtin_status(int idx) {
    printf("  状态: active (running, 内核常驻)\n");
    switch (idx) {
        case 0:
            printf("  任务: %u 个 / CPU: %u 核\n",
                   (unsigned)sched_task_count(), (unsigned)sched_cpu_count());
            break;
        case 1:
            printf("  上下文切换: %lu 次\n", (unsigned long)sched_ctx_switches());
            break;
        case 2: {
            char buf[512];
            if (net_status_query(buf, sizeof(buf)) >= 0) printf("%s", buf);
            break;
        }
        case 3: {
            char vp[128], dp[128];
            int n = 0;
            for (int i = 0; i < 32; i++) {
                if (sys_mount_enum(i, vp, sizeof(vp), dp, sizeof(dp)) != 1) break;
                n++;
            }
            printf("  根: / (内存)  磁盘挂载点: %d 个\n", n);
            break;
        }
    }
}

/* 查找用户服务。找到返回 1 */
static int svc_user_find(const char *name, char *cmd_out, int cap) {
    static char buf[4096];
    int n = svc_load(buf, sizeof(buf));
    if (n <= 0) return 0;
    char *p = buf;
    while (*p) {
        char *nl = p;
        while (*nl && *nl != '\n') nl++;
        int last = (*nl == '\0');
        *nl = '\0';
        char *l = p;
        while (*l == ' ' || *l == '\t') l++;
        if (*l) {
            char *sp = l;
            while (*sp && *sp != ' ' && *sp != '\t') sp++;
            if (*sp) {
                *sp++ = '\0';
                while (*sp == ' ' || *sp == '\t') sp++;
                if (strcmp(l, name) == 0) {
                    snprintf(cmd_out, cap, "%s", sp);
                    return 1;
                }
            }
        }
        if (last) break;
        p = nl + 1;
    }
    return 0;
}

/* 执行命令串：交给 shell 解析, 内置命令与引号/重定向都能用 */
static int svc_run_cmd(const char *cmds) {
    char work[512];
    snprintf(work, sizeof(work), "%s", cmds);
    if (!work[0]) return -1;
    return run_line(work);
}

static void svc_list(void) {
    printf("单元                 加载   活动     说明\n");
    printf("------------------------------\n");
    for (int i = 0; svc_builtin_name(i); i++) {
        ps_field(svc_builtin_name(i), 16);      /* 按显示列宽对齐(中文占2列) */
        printf(" loaded  running  内核服务(常驻)\n");
    }
    static char buf[4096];
    int n = svc_load(buf, sizeof(buf));
    if (n > 0) {
        char *p = buf;
        while (*p) {
            char *nl = p;
            while (*nl && *nl != '\n') nl++;
            int last = (*nl == '\0');
            *nl = '\0';
            char *l = p;
            while (*l == ' ' || *l == '\t') l++;
            if (*l) {
                char *sp = l;
                while (*sp && *sp != ' ' && *sp != '\t') sp++;
                char saved = *sp;
                *sp = '\0';
                ps_field(l, 16);
                printf(" loaded  stopped  %s\n", saved ? sp + 1 : "");
                *sp = saved;
            }
            if (last) break;
            p = nl + 1;
        }
    }
    printf("------------------------------\n");
    printf("(用户服务: 服务 注册 <名> <命令...>; 服务 启动 <名> 立即执行)\n");
}

static int cmd_systemctl(int argc, char **argv) {
    if (argc < 2) {
        printf("用法: 服务 <命令> [单元]\n");
        printf("  服务 / 服务 列表      列出全部单元\n");
        printf("  服务 状态 <名>        查看状态(内置=真实内核状态)\n");
        printf("  服务 启动 <名>        启动(用户服务=执行注册命令)\n");
        printf("  服务 停止 <名>        停止(内核服务常驻, 不可停)\n");
        printf("  服务 注册 <名> <命令...>  注册用户服务\n");
        printf("  服务 删除 <名>        删除用户服务\n");
        return 0;
    }
    const char *cmd = argv[1];
    const char *unit = (argc >= 3) ? argv[2] : NULL;
    if (strcmp(cmd, "列表") == 0 || strcmp(cmd, "list-units") == 0) {
        svc_list();
        return 0;
    }
    if (!unit) {
        printf("错误: 缺少单元名 (用法: 服务 状态/启动/停止 <名>)\n");
        return 1;
    }
    if (strcmp(cmd, "状态") == 0 || strcmp(cmd, "status") == 0) {
        int bi = svc_builtin_index(unit);
        printf("  服务: %s\n", unit);
        if (bi >= 0) {
            svc_builtin_status(bi);
            return 0;
        }
        char cs[512];
        if (svc_user_find(unit, cs, sizeof(cs))) {
            printf("  状态: stopped (未运行, 无守护进程)\n");
            printf("  注册命令: %s\n", cs);
            return 0;
        }
        printf("  状态: not-found\n");
        return 1;
    }
    if (strcmp(cmd, "启动") == 0 || strcmp(cmd, "start") == 0 ||
        strcmp(cmd, "重启") == 0 || strcmp(cmd, "restart") == 0) {
        int bi = svc_builtin_index(unit);
        if (bi >= 0) {
            printf("已启动(内核服务常驻): %s\n", unit);
            svc_builtin_status(bi);
            return 0;
        }
        char cs[512];
        if (!svc_user_find(unit, cs, sizeof(cs))) {
            printf("启动失败: 单元不存在: %s\n", unit);
            return 1;
        }
        printf("正在启动服务: %s (命令: %s)\n", unit, cs);
        int rc = svc_run_cmd(cs);
        printf("服务 %s: %s\n", unit, (rc == 0) ? "执行完成" : "执行失败(命令包缺失)");
        return (rc == 0) ? 0 : 1;
    }
    if (strcmp(cmd, "停止") == 0 || strcmp(cmd, "stop") == 0) {
        if (svc_builtin_index(unit) >= 0) {
            printf("无法停止: %s 是内核常驻服务\n", unit);
            return 1;
        }
        printf("已停止: %s (用户服务无独立进程, 仅标记)\n", unit);
        return 0;
    }
    if (strcmp(cmd, "注册") == 0 || strcmp(cmd, "enable") == 0) {
        if (argc < 4) {
            printf("错误: 用法: 服务 注册 <名> <命令...>\n");
            printf("示例: 服务 注册 报时 日期\n");
            return 1;
        }
        if (svc_builtin_index(unit) >= 0) {
            printf("错误: %s 是内置服务名\n", unit);
            return 1;
        }
        char cs[512];
        if (svc_user_find(unit, cs, sizeof(cs))) {
            printf("错误: 服务已存在: %s (先: 服务 删除 %s)\n", unit, unit);
            return 1;
        }
        static char buf[4096];
        int n = svc_load(buf, sizeof(buf));
        int need = (int)strlen(unit) + 2;
        for (int i = 3; i < argc; i++) need += (int)strlen(argv[i]) + 1;
        if (n + need + 4 >= (int)sizeof(buf)) {
            printf("错误: 服务文件已满\n");
            return 1;
        }
        char *w = buf + n;
        if (n > 0 && buf[n - 1] != '\n') *w++ = '\n';
        int len = (int)strlen(unit);
        memcpy(w, unit, len); w += len;
        *w++ = ' ';
        for (int i = 3; i < argc; i++) {
            len = (int)strlen(argv[i]);
            memcpy(w, argv[i], len);
            w += len;
            *w++ = (i + 1 < argc) ? ' ' : '\n';
        }
        *w = '\0';
        if (svc_store(buf, (int)(w - buf)) != 0) {
            printf("错误: 无法写入服务文件(%s)\n", svc_file_path());
            return 1;
        }
        printf("已注册服务: %s -> ", unit);
        for (int i = 3; i < argc; i++) printf("%s ", argv[i]);
        printf("\n");
        return 0;
    }
    if (strcmp(cmd, "删除") == 0 || strcmp(cmd, "disable") == 0 || strcmp(cmd, "remove") == 0) {
        if (svc_builtin_index(unit) >= 0) {
            printf("错误: %s 是内置服务, 不可删除\n", unit);
            return 1;
        }
        static char buf[4096];
        int n = svc_load(buf, sizeof(buf));
        if (n <= 0) {
            printf("删除失败: 单元不存在: %s\n", unit);
            return 1;
        }
        char out[4096];
        int on = 0, found = 0;
        char *p = buf;
        while (*p) {
            char *nl = p;
            while (*nl && *nl != '\n') nl++;
            int last = (*nl == '\0');
            *nl = '\0';
            char *l = p;
            while (*l == ' ' || *l == '\t') l++;
            int match = 0;
            if (*l) {
                char *sp = l;
                while (*sp && *sp != ' ' && *sp != '\t') sp++;
                char saved = *sp;
                *sp = '\0';
                match = (strcmp(l, unit) == 0);
                *sp = saved;
            }
            if (match) {
                found = 1;
            } else if (*l) {
                int ll = (int)strlen(l);
                if (on + ll + 1 < (int)sizeof(out)) {
                    memcpy(out + on, l, ll);
                    on += ll;
                    out[on++] = '\n';
                }
            }
            if (last) break;
            p = nl + 1;
        }
        if (!found) {
            printf("删除失败: 单元不存在: %s\n", unit);
            return 1;
        }
        out[on] = '\0';
        svc_store(out, on);
        printf("已删除服务: %s\n", unit);
        return 0;
    }
    printf("未知子命令: %s (可用: 列表/状态/启动/停止/注册/删除)\n", cmd);
    return 1;
}

// 日志 - journalctl
/* 读取内核日志；-n 最近 N 条 */
static int cmd_journalctl(int argc, char **argv) {
    int want = 0;                                /* 0=全部(最多 8KB) */
    if (argc >= 3 && strcmp(argv[1], "-n") == 0) want = simple_atoi(argv[2]);
    static char lbuf[8193];
    int total = klog_read(0, 0, 0);
    if (total <= 0) {
        printf("-- 日志为空 --\n");
        return 0;
    }
    int off = (total > 8192) ? (total - 8192) : 0;
    int n = klog_read(lbuf, sizeof(lbuf), off);
    if (n <= 0) return 0;
    const char *out = lbuf;
    if (want > 0) {                              /* 截取尾部 want 行 */
        int lines = 0;
        int i = n - 1;
        if (i >= 0 && lbuf[i] == '\n') i--;
        for (; i >= 0; i--) {
            if (lbuf[i] == '\n') {
                lines++;
                if (lines >= want) { i++; break; }
            }
        }
        if (i < 0) i = 0;
        out = lbuf + i;
    }
    tty_out("-- 日志开始 --\n");
    tty_outn(out, (int)(lbuf + n - out));   /* 分块输出, 避开 printf 2047 上限 */
    tty_out("-- 日志结束 --\n");
    return 0;
}

// 定时任务 - crontab
/* 定时任务：文件每行 "分 时 命令" */

static const char *cron_file_path(void) {
    static char p[192];
    const char *h = tf_home_dir();
    snprintf(p, sizeof(p), "%s/定时任务", (h && *h) ? h : "");
    return p;
}

static int cron_load(char *buf, int cap) {
    buf[0] = '\0';
    int fd = sys_open(cron_file_path(), 0, 0);
    if (fd < 0) return 0;
    long n = sys_read(fd, buf, (unsigned long)(cap - 1));
    sys_close(fd);
    if (n < 0) n = 0;
    buf[n] = '\0';
    return (int)n;
}

static int cron_store(const char *buf, int len) {
    sys_create_file(cron_file_path());               /* 不存在则建空文件(已存在 -2 忽略) */
    int fd = sys_open(cron_file_path(), 0x241, 0644); /* O_WRONLY|O_CREAT */
    if (fd < 0) return -1;
    if (len > 0) sys_write(fd, buf, (unsigned long)len);
    sys_close(fd);
    return 0;
}

static int cmd_crontab(int argc, char **argv) {
    if (argc == 1) {
        printf("用法: 定时任务 <选项>\n");
        printf("  定时任务 -l                     列出当前定时任务\n");
        printf("  定时任务 -a <分> <时> <命令...>  追加一条任务(分/时支持 *)\n");
        printf("  定时任务 -r                     删除所有定时任务\n");
        printf("任务在终端执行命令时被检查到期并运行。\n");
        return 0;
    }
    if (strcmp(argv[1], "-l") == 0) {
        static char buf[4096];
        int n = cron_load(buf, sizeof(buf));
        printf("# 文件: %s\n", cron_file_path());
        if (n <= 0) {
            printf("# (暂无定时任务)\n");
            return 0;
        }
        printf("%s", buf);
        if (buf[n - 1] != '\n') printf("\n");
        return 0;
    }
    if (strcmp(argv[1], "-r") == 0) {
        sys_unlink(cron_file_path());
        sys_create_file(cron_file_path());
        printf("已删除所有定时任务。\n");
        return 0;
    }
    if (strcmp(argv[1], "-a") == 0) {
        if (argc < 5) {
            printf("错误: 用法: 定时任务 -a <分> <时> <命令...>\n");
            printf("示例: 定时任务 -a 0 2 备份\n");
            return 1;
        }
        static char buf[4096];
        int n = cron_load(buf, sizeof(buf));
        int need = 0;
        for (int i = 2; i < argc; i++) need += (int)strlen(argv[i]) + 1;
        if (n + need + 4 >= (int)sizeof(buf)) {
            printf("错误: 任务文件已满\n");
            return 1;
        }
        char *w = buf + n;
        if (n > 0 && buf[n - 1] != '\n') *w++ = '\n';
        for (int i = 2; i < argc; i++) {
            int len = (int)strlen(argv[i]);
            memcpy(w, argv[i], len);
            w += len;
            *w++ = (i + 1 < argc) ? ' ' : '\n';
        }
        *w = '\0';
        if (cron_store(buf, (int)(w - buf)) != 0) {
            printf("错误: 无法写入任务文件(%s)\n", cron_file_path());
            return 1;
        }
        printf("已追加定时任务: ");
        for (int i = 2; i < argc; i++) printf("%s ", argv[i]);
        printf("\n");
        return 0;
    }
    printf("未知选项: %s (可用: -l / -a / -r)\n", argv[1]);
    return 1;
}

// ==================== 用户/权限命令实现 ====================

/* 内置命令判定以命令表为准 */
static int is_builtin_name(const char *n) {
    return find_cmd(n) != NULL;
}
// 手册 - man
/* 手册：命令表视图 */
static int cmd_man(int argc, char **argv) {
    if (argc < 2) {
        printf("用法: 手册 <命令名>\n");
        return 1;
    }
    struct cmd_entry *e = find_cmd(argv[1]);
    if (!e) {
        printf("手册: 没有 %s 这个命令(用 帮助 查看全部)\n", argv[1]);
        return 1;
    }
    printf("=== %s 手册页 ===\n", e->name);
    printf("\n名称\n  %s\n", e->name);
    if (e->alias) printf("\n别名\n  %s\n", e->alias);
    printf("\n类别\n  %s\n", cmd_category_of(e));
    printf("\n用法\n  %s", e->name);
    for (int i = 0; i < e->min_args; i++) printf(" <参数%d>", i + 1);
    if (e->max_args == 0 || e->max_args > e->min_args) printf(" [更多参数]");
    printf("\n");
    printf("\n说明\n  %s\n", e->desc ? e->desc : "");
    printf("\n相关\n  帮助 %s   位置 %s   命令类型 %s\n", cmd_category_of(e), e->name, e->name);
    return 0;
}

// 位置 - which
/* 位置：以命令表为准 */
static int cmd_which(int argc, char **argv) {
    if (argc < 2) {
        printf("用法: 位置 <命令名>\n");
        return 1;
    }
    int rc = 0;
    for (int i = 1; i < argc; i++) {
        struct cmd_entry *e = find_cmd(argv[i]);
        if (e) {
            if (strcmp(e->name, argv[i]) == 0)
                printf("%s: 终端内置命令\n", argv[i]);
            else
                printf("%s: %s 的别名(终端内置)\n", argv[i], e->name);
            continue;
        }
        printf("位置: 未找到 %s(用 帮助 查看全部命令)\n", argv[i]);
        rc = 1;
    }
    return rc;
}

// 命令类型 - type
static int cmd_type(int argc, char **argv) {
    int tflag = 0, aflag = 0, pflag = 0, i = 1;
    while (i < argc && argv[i][0] == '-' && argv[i][1]) {
        if (strcmp(argv[i], "-t") == 0) tflag = 1;
        else if (strcmp(argv[i], "-a") == 0) aflag = 1;
        else if (strcmp(argv[i], "-p") == 0) pflag = 1;
        else break;
        i++;
    }
    if (i >= argc) { printf("用法: 命令类型 [-t|-a|-p] <名称>...\n"); return 1; }
    int rc = 0;
    for (; i < argc; i++) {
        const char *n = argv[i];
        char path[192];
        if (pflag) {
            if (cmd_file_path(n, path, (int)sizeof(path)) == 0) printf("%s\n", path);
            else rc = 1;
            continue;
        }
        if (tflag) {
            if (get_alias(n))           { printf("alias\n"); continue; }
            if (func_index(n) >= 0)     { printf("function\n"); continue; }
            if (tbl_by_name(n))         { printf("builtin\n"); continue; }
            if (tbl_by_alias(n))        { printf("alias\n"); continue; }
            if (cmd_file_path(n, path, (int)sizeof(path)) == 0) { printf("file\n"); continue; }
            rc = 1;
            continue;
        }
        int found = 0;
        const char *ua = get_alias(n);
        if (ua) { printf("%s 是别名，指向 '%s'\n", n, ua); found = 1; if (!aflag) continue; }
        if (func_index(n) >= 0) { printf("%s 是函数\n", n); found = 1; if (!aflag) continue; }
        struct cmd_entry *e = tbl_by_name(n);
        if (e) { printf("%s 是内置命令\n", n); found = 1; if (!aflag) continue; }
        e = tbl_by_alias(n);
        if (e) { printf("%s 是 '%s' 的别名\n", n, e->name); found = 1; if (!aflag) continue; }
        if (cmd_file_path(n, path, (int)sizeof(path)) == 0) {
            printf("%s 是 %s\n", n, path);
            found = 1;
        }
        if (!found) { printf("%s 未找到\n", n); rc = 1; }
    }
    return rc;
}

// 环境 - env
static int cmd_env(int argc, char **argv) {
    (void)argc; (void)argv;
    printf("当前环境变量:\n");
    for (int i = 0; i < g_shell.var_count; i++) {
        printf("  %s=%s\n", g_shell.vars[i].name, g_shell.vars[i].value);
    }
    return 0;
}

// 打印环境 - printenv
static int cmd_printenv(int argc, char **argv) {
    if (argc == 1) {
        for (int i = 0; i < g_shell.var_count; i++) {
            printf("%s=%s\n", g_shell.vars[i].name, g_shell.vars[i].value);
        }
    } else {
        for (int i = 1; i < argc; i++) {
            const char *val = get_env(argv[i]);
            if (val) printf("%s\n", val);
        }
    }
    return 0;
}

// 身份 - id
/* 身份：与 whoami 同源 */
static int cmd_id(int argc, char **argv) {
    (void)argc; (void)argv;
    printf("uid=0 gid=0 (单一权限等级: 管理员)\n");
    printf("用户=%s   组=管理员,Aura用户\n", g_shell.user);
    return 0;
}

// 用户组 - groups
static int cmd_groups(int argc, char **argv) {
    (void)argc; (void)argv;
    printf("管理员 Aura用户\n");
    return 0;
}

// 切换用户 - su
/* 切换当前用户 */
static int cmd_su(int argc, char **argv) {
    const char *user = (argc > 1) ? argv[1] : "root";
    sys_set_user(user);
    /* 同步 shell 侧身份: 提示符读内核, whoami/id/status 读 g_shell.user,
       不同步会出现"提示符是 bob、whoami 还是 root"的不一致 */
    {
        char *nu = cmd_strdup(user);
        if (nu) {
            if (g_shell.user) kfree(g_shell.user);
            g_shell.user = nu;
            set_env("用户", g_shell.user);
        }
    }
    printf("已切换到用户: %s\n", user);
    return 0;
}

/* 把 argv 拼回一行命令：特殊字符反斜杠转义, 避免含空格的参数被 shell 拆开 */
static void join_argv_escaped(char *out, int cap, char **argv, int from, int to) {
    int n = 0;
    if (cap <= 0) return;
    for (int i = from; i < to; i++) {
        if (i > from) {
            if (n >= cap - 1) break;
            out[n++] = ' ';
        }
        const char *a = argv[i] ? argv[i] : "";
        for (const char *p = a; *p; p++) {
            char c = *p;
            int esc = (c == ' ' || c == '\t' || c == '\'' || c == '"' || c == '\\' ||
                       c == '$' || c == '*' || c == '?' || c == '~' || c == '#' ||
                       c == '(' || c == ')' || c == ';' || c == '|' || c == '&' ||
                       c == '<' || c == '>');
            if (esc) {
                if (n >= cap - 2) goto done;
                out[n++] = '\\';
            }
            if (n >= cap - 1) goto done;
            out[n++] = c;
        }
    }
done:
    out[n] = '\0';
}

// 管理员 - sudo
/* 管理员：直接执行命令行 */
static int cmd_sudo(int argc, char **argv) {
    if (argc < 2) {
        printf("用法: 管理员 <命令> [参数...]\n");
        return 1;
    }
    if (!find_cmd(argv[1]) && !get_alias(argv[1]) && !strchr(argv[1], '/')) {
        printf("管理员: 未找到命令 %s(用 帮助 查看全部)\n", argv[1]);
        return 127;
    }
    char seg[512];
    join_argv_escaped(seg, (int)sizeof(seg), argv, 1, argc);
    return run_pipeline(seg);
}

// 切换根 - chroot
/* 无 chroot 机制，拒绝执行 */
static int cmd_chroot2(int argc, char **argv) {
    if (argc < 2) {
        printf("用法: 切换根 <新根目录> [命令]\n");
        return 1;
    }
    printf("切换根: 本系统不支持 —— chroot 需要内核提供根目录重定向/命名空间,\n");
    printf("        内核未实现该机制, 故【未做任何切换】。\n");
    printf("        若只想在别处执行命令: 切换目录 %s\n", argv[1]);
    return 1;
}

// 获取ACL - getfacl
static int cmd_getfacl(int argc, char **argv) {

    (void)argc; (void)argv;

    /* 无 ACL 机制 */

    printf("ACL: 本系统不支持访问控制列表。\n");

    printf("  权限模型: 单用户(管理员) + 文件权限位; 无 user/group ACL。\n");

    return 1;

}


// 设置ACL - setfacl
static int cmd_setfacl(int argc, char **argv) {

    (void)argc; (void)argv;

    /* 无 ACL 机制，拒绝执行 */

    printf("设置ACL: 本系统不支持 ACL, 未做任何修改。\n");

    return 1;

}


// 撤销 - revoke
static int cmd_revoke(int argc, char **argv) {

    (void)argc; (void)argv;

    /* 无 ACL 机制 */

    printf("撤销: 本系统不支持按文件撤销权限(无 ACL); 未做任何修改。\n");

    printf("  如需改权限位: 改权限 <模式> <文件>\n");

    return 1;

}


// ==================== 进程/系统监控命令实现 ====================

// 打开文件 - lsof
/* 枚举打开的文件描述符 */
static int cmd_lsof(int argc, char **argv) {
    (void)argc; (void)argv;
    printf("   文件描述符        位置     标志     路径\n");
    printf("-----------  ----------  -------  ---------------------------\n");
    int count = 0;
    for (int i = 0; i < 512; i++) {
        char path[512];
        unsigned long pos = 0;
        int flags = 0;
        if (fd_enum(i, path, sizeof(path), &pos, &flags) != 1) continue;
        printf("%11d  %10lu  0x%04x  %s\n", i, pos, (unsigned)flags, path);
        count++;
    }
    printf("共 %d 个打开的文件描述符\n", count);
    return 0;
}

// IO监控 - iotop
/* 读取任务 IO 计数 */
static int cmd_iotop(int argc, char **argv) {
    (void)argc; (void)argv;
    printf("  任务ID          读字节          写字节\n");
    printf("--------  --------------  --------------\n");
    unsigned int tid = 0;
    unsigned long long rd = 0, wr = 0;
    unsigned long long trd = 0, twr = 0;
    int count = 0;
    for (int i = 0; i < 256; i++) {
        if (iostat_enum(i, &tid, &rd, &wr) != 1) break;
        printf("%8u  %14lu  %14lu\n", tid, (unsigned long)rd, (unsigned long)wr);
        trd += rd;
        twr += wr;
        count++;
    }
    printf("--------  --------------  --------------\n");
    printf("共 %d 个任务有文件IO, 合计 读 %lu 字节 / 写 %lu 字节\n",
           count, (unsigned long)trd, (unsigned long)twr);
    if (count == 0) printf("(当前无文件读写记录, 先执行 cat/ls 等命令再重看)\n");
    return 0;
}

// 跟踪 - strace
/* 跟踪：运行命令并显示内核服务绑定 */
static int cmd_strace(int argc, char **argv) {
    if (argc < 2) {
        printf("错误: 用法: 跟踪 <命令> [参数...]\n");
        printf("  跟踪 列举 /usr    运行列举并列出它绑定的内核服务\n");
        return 1;
    }
    /* 拼成一行交给行执行器 */
    char tline[512];
    int tn = 0;
    tline[0] = '\0';
    for (int i = 1; i < argc && tn < (int)sizeof(tline) - 64; i++) {
        if (i > 1) tline[tn++] = ' ';
        for (const char *a = argv[i]; *a && tn < (int)sizeof(tline) - 2; a++) tline[tn++] = *a;
    }
    tline[tn] = '\0';

    int base = klog_read(0, 0, 0);      /* 日志起点 */
    sys_trace_ctl(1);                    /* 开跟踪 */
    int rc = run_line(tline);
    sys_trace_ctl(0);                    /* 关跟踪 */

    int total = klog_read(0, 0, 0);
    if (total > base) {
        static char tbuf[6144];
        int off = (total - base > 6000) ? (total - 6000) : base;
        int n = klog_read(tbuf, sizeof(tbuf), off);
        if (n > 0) tty_outn(tbuf, n);   /* 分块输出, 避开 printf 2047 上限 */
    }
    printf("跟踪: %s 执行完成(退出码 %d)\n", argv[1], rc);
    return 0;
}

// 依赖 - ldd
static int cmd_ldd(int argc, char **argv) {

    (void)argc; (void)argv;

    /* 无共享库与动态链接器 */

    printf("本系统无共享库、无动态链接器(ld.so)。\n");

    printf("  .aua 应用静态链接; 未解析符号由内核导出表在加载期绑定。\n");

    return 0;

}


// 处理器数 - nproc
/* 读取真实核数 */
static int cmd_nproc(int argc, char **argv) {
    (void)argc; (void)argv;
    printf("%u\n", (unsigned)sched_cpu_count());
    return 0;
}

// 架构 - arch
static int cmd_arch(int argc, char **argv) {
    (void)argc; (void)argv;
    printf("x86_64\n");
    return 0;
}

// 核心数 - nproc别名

// 超时 - timeout
static int cmd_timeout(int argc, char **argv) {
    if (argc < 3) {
        printf("错误: 用法: 超时 <秒数> <命令> [参数...]\n");
        return 1;
    }
    int seconds = simple_atoi(argv[1]);
    if (seconds <= 0) { printf("超时: 秒数必须为正\n"); return 1; }
    /* 本系统无进程组/信号抢占, 做不到到点强杀; 这里保证命令真正执行,
       并如实说明超时未生效(原实现只打印, 命令根本没跑) */
    char line[512];
    join_argv_escaped(line, (int)sizeof(line), argv, 2, argc);
    int rc = run_line(line);
    printf("(提示: 本系统暂无强制超时机制, 命令已按原样执行)\n");
    return rc;
}

// 休眠 - sleep
static int cmd_sleep(int argc, char **argv) {
    if (argc < 2) {
        printf("错误: 用法: 休眠 <秒数>\n");
        return 1;
    }
    /* 支持 3 与 1.5 两种写法 */
    const char *s = argv[1];
    if (*s == '-') { printf("休眠: 秒数不能为负\n"); return 1; }
    long sec = 0, frac = 0, scale = 1;
    int digits = 0;
    while (*s >= '0' && *s <= '9') { sec = sec * 10 + (*s++ - '0'); digits = 1; }
    if (*s == '.') {
        s++;
        while (*s >= '0' && *s <= '9' && scale < 1000) {
            frac = frac * 10 + (*s++ - '0'); scale *= 10; digits = 1;
        }
    }
    if (!digits) { printf("休眠: 无效的秒数: %s\n", argv[1]); return 1; }
    long ms = sec * 1000 + frac * (1000 / scale);
    if (ms > 3600L * 1000) { printf("休眠: 上限 3600 秒\n"); ms = 3600L * 1000; }
    kapi_msleep((uint32_t)ms);          /* 真正睡眠(内部让出 CPU) */
    return 0;
}

// 监视 - watch
/* 重复执行命令；-n 间隔秒 */
static int cmd_watch(int argc, char **argv) {
    int interval = 2, start = 1;
    if (start < argc - 1 && strcmp(argv[start], "-n") == 0) {
        interval = simple_atoi(argv[start + 1]);
        if (interval < 1) interval = 1;
        start += 2;
    }
    if (start >= argc) {
        printf("错误: 用法: 监视 [-n 间隔秒] <命令...>\n");
        return 1;
    }
    for (int round = 0; round < 5; round++) {
        printf("\n=== 第 %d 次(间隔 %d 秒) ===\n", round + 1, interval);
        /* 走行执行器 */
        char wline[512];
        join_argv_escaped(wline, (int)sizeof(wline), argv, start, argc);
        run_line(wline);
        uint64_t end = platform_get_time_us() + (uint64_t)interval * 1000000ULL;
        while (platform_get_time_us() < end) sched_yield();
    }
    printf("(监视结束: 共 5 次)\n");
    return 0;
}

// ==================== 终端/显示命令实现 ====================

// 终端设置 - tput
/* 几何读数与清屏 */
static int cmd_tput(int argc, char **argv) {
    if (argc < 2) {
        printf("用法: 终端设置 <功能>\n");
        printf("  终端设置 cols     显示列数(内核真实文本网格)\n");
        printf("  终端设置 lines    显示行数(内核真实文本网格)\n");
        printf("  终端设置 clear    清屏\n");
        return 1;
    }
    if (strcmp(argv[1], "cols") == 0) {
        printf("%d\n", fbcon_get_cols());
    } else if (strcmp(argv[1], "lines") == 0) {
        printf("%d\n", fbcon_get_rows());
    } else if (strcmp(argv[1], "clear") == 0) {
        fbcon_clear();
        shell_decor_mark_dirty();
    } else if (strcmp(argv[1], "bold") == 0) {
        printf("终端设置: 本终端无粗体支持(fbcon 仅前景/背景色; 换色请用 theme)\n");
        return 1;
    } else {
        printf("终端设置: 未知功能 %s\n", argv[1]);
        return 1;
    }
    return 0;
}

// 重置终端 - reset
/* 调用内核清屏 */
static int cmd_reset(int argc, char **argv) {
    (void)argc; (void)argv;
    fbcon_clear();
    shell_decor_mark_dirty();        /* 清屏连装饰一起清掉 */
    printf("终端已重置(屏幕已清空)。\n");
    return 0;
}

/* 分页器（浏览/分页/更多 同一实现） */
static int pager_wait_key(void) {
    for (;;) {
        int k = kbd_read_char();
        if (k >= 0) return k;
        e1000e_poll();      /* 轮询网卡 */
        sched_yield();      /* 让出 CPU */
    }
}
static int cmd_pager(int argc, char **argv) {
    if (argc < 2) {
        printf("用法: 分页 <文件>   (浏览 / 更多 同)\n");
        printf("  空格/回车 = 下一页    q = 退出\n");
        return 1;
    }
    char *resolved = resolve_path(argv[1]);
    int fd = sys_open(resolved, 0, 0);
    if (fd < 0) {
        printf("分页: 无法打开: %s\n", resolved);
        return 1;
    }
    int rows = fbcon_get_rows();
    if (rows < 4) rows = 5;                 /* 最小页行数 */
    int per = (rows > 3) ? rows - 2 : 3;    /* 末两行留给进度与按键提示 */
    char buf[512];
    char line[1024];
    int ln = 0, printed = 0, quit = 0;
    long n;
    while (!quit && (n = sys_read(fd, buf, sizeof(buf) - 1)) > 0) {
        for (long i = 0; i < n && !quit; i++) {
            char ch = buf[i];
            if (ch != '\n') {
                if (ch == '\r') continue;                  /* 丢弃 CR */
                if (ln < (int)sizeof(line) - 1) line[ln++] = ch;
                else {                                     /* 超长行折行 */
                    line[ln] = '\0';
                    printf("%s\n", line);
                    ln = 0;
                    printed++;
                    if (printed % per == 0) {
                        printf("── 已显示 %d 行 ── 空格/回车=下一页  q=退出 ", printed);
                        int k = pager_wait_key();
                        printf("\n");
                        if (k == 'q' || k == 'Q' || k == 0x03 || k == 0x1B) { quit = 1; break; }
                    }
                }
                continue;
            }
            line[ln] = '\0';
            printf("%s\n", line);
            ln = 0;
            printed++;
            if (printed % per == 0) {
                printf("── 已显示 %d 行 ── 空格/回车=下一页  q=退出 ", printed);
                int k = pager_wait_key();
                printf("\n");
                if (k == 'q' || k == 'Q' || k == 0x03 || k == 0x1B) { quit = 1; break; }
            }
        }
    }
    if (!quit && ln > 0) {                      /* 末尾无换行的残行 */
        line[ln] = '\0';
        printf("%s\n", line);
        printed++;
    }
    sys_close(fd);
    printf("── 共 %d 行 %s\n", printed, quit ? "(已退出)" : "(文件结束)");
    return 0;
}

// 终端 - tty
/* 报真实终端设备 */
static int cmd_tty(int argc, char **argv) {
    (void)argc; (void)argv;
    printf("内核控制台 (fbcon 文本模式)\n");
    printf("  输入: PS/2 键盘(内核 kbd_read_char) / 串口 COM1\n");
    printf("  输出: 内核 fbcon(帧缓冲文本网格)\n");
    printf("  注: 本系统无 /dev/pts 伪终端设备\n");
    return 0;
}

// 终端配置 - stty
/* 报告按键绑定 */
static int cmd_stty(int argc, char **argv) {
    (void)argv;
    if (argc > 1) {
        printf("终端配置: 本终端无 POSIX 行规程, 无可修改项 —— 未做任何修改\n");
        return 1;
    }
    printf("本终端无 POSIX 行规程(无 termios); 真实生效的按键绑定:\n");
    printf("  Ctrl+C         中断当前应用\n");
    printf("  Ctrl+Z         挂起当前应用(成为后台作业, 用 bg/fg 恢复)\n");
    printf("  Ctrl+Alt+Q     紧急终止当前应用(终端随之重载)\n");
    printf("  Backspace      删除光标前一字符\n");
    printf("  Ctrl+A / Ctrl+E   行首 / 行尾\n");
    printf("  Ctrl+K / Ctrl+U   删到行尾 / 删到行首\n");
    printf("  Ctrl+W         删除前一个词\n");
    printf("  Ctrl+R         反向搜索历史\n");
    printf("  Tab            补全(行首补命令名, 其余补路径)\n");
    printf("  上 / 下        历史命令\n");
    return 0;
}

// ==================== 系统配置命令实现 ====================

// 资源限制 - ulimit
/* shell 内记录，内核不按此执行 */
static int cmd_ulimit(int argc, char **argv) {
    struct lim {
        char opt;
        const char *name;
        const char *unit;
        long long val;
    };
    static struct lim L[] = {
        { 'c', "core file size",        "blocks",          0 },
        { 'd', "data seg size",         "kbytes",         -1 },
        { 'e', "scheduling priority",   "",                0 },
        { 'f', "file size",             "blocks",         -1 },
        { 'i', "pending signals",       "",                0 },
        { 'l', "max locked memory",     "kbytes",         64 },
        { 'm', "max memory size",       "kbytes",         -1 },
        { 'n', "open files",            "",              256 },
        { 'p', "pipe size",             "512-byte blocks", 8 },
        { 'q', "POSIX message queues",  "bytes",           0 },
        { 'r', "real-time priority",    "",                0 },
        { 's', "stack size",            "kbytes",       8192 },
        { 't', "CPU time",              "seconds",        -1 },
        { 'u', "max user processes",    "",               16 },
        { 'v', "virtual memory",        "kbytes",         -1 },
        { 'x', "file locks",            "",               -1 },
        { 0, NULL, NULL, 0 }
    };
    int i = 1, showall = 0;
    char which = 0;
    while (i < argc && argv[i][0] == '-' && argv[i][1]) {
        const char *a = argv[i];
        for (int k = 1; a[k]; k++) {
            if (a[k] == 'a') showall = 1;
            else if (a[k] == 'H' || a[k] == 'S') continue;
            else if (strchr("cdefilmnpqrstuvx", a[k])) which = a[k];
            else { err_puts("ulimit: 未知选项\n"); return 1; }
        }
        i++;
    }
    if (showall) {
        for (int k = 0; L[k].opt; k++) {
            printf("%-25s (%s, -%c) ", L[k].name, L[k].unit, L[k].opt);
            if (L[k].val < 0) printf("unlimited\n");
            else              printf("%lld\n", L[k].val);
        }
        return 0;
    }
    if (!which) which = 'f';
    int k = 0;
    for (; L[k].opt && L[k].opt != which; k++) { }
    if (!L[k].opt) { err_puts("ulimit: 未知资源\n"); return 1; }
    if (i < argc) {
        long long v;
        if (strcmp(argv[i], "unlimited") == 0) v = -1;
        else v = (long long)simple_atoi(argv[i]);
        L[k].val = v;
        err_puts("ulimit: 值仅在 shell 内记录, 内核不按限制执行\n");
        return 0;
    }
    if (L[k].val < 0) printf("unlimited\n");
    else              printf("%lld\n", L[k].val);
    return 0;
}

// 系统配置 - getconf
/* 读取配置值 */
static int cmd_getconf(int argc, char **argv) {
    if (argc < 2) {
        printf("用法: 系统配置 <变量名>\n");
        printf("  系统配置 PAGE_SIZE          页大小(字节)\n");
        printf("  系统配置 _NPROCESSORS_ONLN  可调度核数\n");
        printf("  系统配置 OPEN_MAX           每进程打开文件上限\n");
        return 1;
    }
    if (strcmp(argv[1], "PAGE_SIZE") == 0) {
        printf("%d\n", PAGE_SIZE);
    } else if (strcmp(argv[1], "_NPROCESSORS_ONLN") == 0) {
        printf("%u\n", (unsigned)sched_cpu_count());
    } else if (strcmp(argv[1], "OPEN_MAX") == 0) {
        printf("256\n");      /* MAX_FDS */
    } else {
        printf("未定义: %s(本系统仅支持 PAGE_SIZE / _NPROCESSORS_ONLN / OPEN_MAX)\n", argv[1]);
        return 1;
    }
    return 0;
}

// 区域 - locale
/* 读取环境变量 */
static int cmd_locale(int argc, char **argv) {
    (void)argc; (void)argv;
    static const char *keys[5] = { "LANG", "LANGUAGE", "LC_ALL", "LC_CTYPE", "LC_TIME" };
    for (int i = 0; i < 5; i++) {
        const char *v = get_env(keys[i]);
        printf("%s=%s\n", keys[i], v ? v : "(未设置)");
    }
    return 0;
}

// 语言 - lang
static int cmd_lang(int argc, char **argv) {
    if (argc < 2) {
        /* 未设置则如实显示 */
        const char *lang = get_env("LANG");
        printf("当前语言: %s\n", lang ? lang : "(未设置)");
        return 0;
    }
    set_env("LANG", argv[1]);
    printf("语言已设置为: %s\n", argv[1]);
    return 0;
}

// ==================== 实用工具命令实现 ====================

// 日历 - cal
static int cmd_cal(int argc, char **argv) {
    (void)argc; (void)argv;
    /* 按内核日期生成日历 */
    int y = 2026, m = 1, d = 1;
    time_get_date(&y, &m, &d);
    if (m < 1 || m > 12) m = 1;
    int yy = y, mm = m;
    if (mm < 3) { mm += 12; yy -= 1; }           /* 1/2 月按上一年 13/14 月算 */
    int K = yy % 100, J = yy / 100;
    int h = (1 + (13 * (mm + 1)) / 5 + K + K / 4 + J / 4 + 5 * J) % 7;   /* 0=周六 */
    int first_wd = (h + 6) % 7;                  /* 转成 0=周日 */
    static const int mdays[12] = { 31,28,31,30,31,30,31,31,30,31,30,31 };
    int dim = mdays[m - 1];
    if (m == 2 && ((y % 4 == 0 && y % 100 != 0) || y % 400 == 0)) dim = 29;
    printf("      %d 年 %d 月\n", y, m);
    printf("日 一 二 三 四 五 六\n");
    int col = 0;
    for (int i = 0; i < first_wd; i++) { printf("   "); col++; }
    for (int day = 1; day <= dim; day++) {
        if (day < 10) printf(" %d ", day); else printf("%d ", day);
        col++;
        if (col == 7) { printf("\n"); col = 0; }
    }
    if (col) printf("\n");
    printf("(今日 %d 日; 数据源: 内核实时时钟)\n", d);
    return 0;
}

// 计算器 - bc
static int cmd_bc(int argc, char **argv) {
    /* 复用 shell 的整数表达式求值器($() 同一套): + - * / % 比较 括号 变量 */
    if (argc >= 2) {
        char e[512];
        int n = 0;
        for (int i = 1; i < argc && n < (int)sizeof(e) - 2; i++) {
            if (i > 1) e[n++] = ' ';
            for (int k = 0; argv[i][k] && n < (int)sizeof(e) - 2; k++) e[n++] = argv[i][k];
        }
        e[n] = '\0';
        const char *p = e;
        long long v = ari_expr(&p);
        printf("%lld\n", v);
        return 0;
    }
    /* 无参数: 逐行读表达式(纯整数, 无浮点) */
    printf("AuraOS 计算器(整数表达式, 支持 + - * / %% 括号 变量; Ctrl+C 退出)\n");
    char line[256], buf[512];
    int li = 0, over = 0, cut = 0;
    long r;
    while ((r = sys_read(0, buf, sizeof(buf))) > 0) {
        for (long i = 0; i < r; i++) {
            char c = buf[i];
            if (c == '\n') {
                if (over) { cut = 1; over = 0; }
                line[li] = '\0';
                li = 0;
                const char *p = line;
                while (*p == ' ' || *p == '\t') p++;      /* 本函数在 ari_skip 之前定义 */
                if (*p && !(*p == 'q' && p[1] == 'u')) printf("%lld\n", ari_expr(&p));
            } else if (li < 255) {
                line[li++] = c;
            } else {
                over = 1;                        /* 余部丢弃, 不拆成新行 */
            }
        }
    }
    if (li > 0) {
        if (over) cut = 1;
        line[li] = '\0';
        const char *p = line;
        while (*p == ' ' || *p == '\t') p++;
        if (*p) printf("%lld\n", ari_expr(&p));
    }
    if (cut) err_puts("提示: 表达式过长, 仅取前 255 字节\n");
    return 0;
}

// ==================== bash 内置补齐 ====================

/* 变量表项下标（未找到 -1） */
static int var_slot(const char *name) {
    if (!name) return -1;
    for (int i = 0; i < g_shell.var_count; i++)
        if (g_shell.vars[i].name && strcmp(g_shell.vars[i].name, name) == 0) return i;
    return -1;
}
static int var_attr_get(const char *name) {
    int i = var_slot(name);
    return i < 0 ? 0 : g_shell.vars[i].attr;
}
static int var_is_ro(const char *name) { return (var_attr_get(name) & VAR_READONLY) != 0; }

/* 直接改值，忽略只读（用于作用域回滚） */
static void var_assign_force(const char *name, const char *value) {
    int i = var_slot(name);
    if (i < 0) { set_env(name, value); return; }
    char *nv = cmd_strdup(value ? value : "");
    if (!nv) return;
    kfree(g_shell.vars[i].value);
    g_shell.vars[i].value = nv;
}
static void var_attr_add(const char *name, int add, int clr) {
    int i = var_slot(name);
    if (i < 0) { set_env(name, ""); i = var_slot(name); }
    if (i < 0) return;
    g_shell.vars[i].attr = (g_shell.vars[i].attr | add) & ~clr;
}

/* 作用域：进入函数记位点，退出回滚局部变量 */
static void scope_declare(const char *name) {
    if (g_scope_top >= MAX_SCOPE_SAVE) return;
    struct scope_slot *s = &g_scope[g_scope_top];
    int i = var_slot(name);
    s->name = cmd_strdup(name);
    s->existed = (i >= 0);
    s->value = (i >= 0) ? cmd_strdup(g_shell.vars[i].value ? g_shell.vars[i].value : "") : NULL;
    s->attr = (i >= 0) ? g_shell.vars[i].attr : 0;
    g_scope_top++;
}
static void scope_enter(void) {
    if (g_scope_mark_top < MAX_CALL_STACK)
        g_scope_mark[g_scope_mark_top++] = g_scope_top;
    g_func_depth++;
}
static void scope_leave(void) {
    int mark = 0;
    if (g_scope_mark_top > 0) mark = g_scope_mark[--g_scope_mark_top];
    while (g_scope_top > mark) {
        g_scope_top--;
        struct scope_slot *s = &g_scope[g_scope_top];
        if (s->existed) {
            var_assign_force(s->name, s->value);
            int i = var_slot(s->name);
            if (i >= 0) g_shell.vars[i].attr = s->attr;
        } else {
            unset_env(s->name);
        }
        kfree(s->name);
        kfree(s->value);
        s->name = NULL;
        s->value = NULL;
    }
    if (g_func_depth > 0) g_func_depth--;
}

/* enable -n 禁用表 */
static int cmd_disabled_name(const char *name) {
    for (int i = 0; i < g_disabled_count; i++)
        if (g_disabled[i] && strcmp(g_disabled[i], name) == 0) return 1;
    return 0;
}
static void disable_add(const char *name) {
    if (cmd_disabled_name(name) || g_disabled_count >= MAX_DISABLED) return;
    g_disabled[g_disabled_count++] = cmd_strdup(name);
}
static void disable_del(const char *name) {
    for (int i = 0; i < g_disabled_count; i++) {
        if (g_disabled[i] && strcmp(g_disabled[i], name) == 0) {
            kfree(g_disabled[i]);
            for (int j = i; j < g_disabled_count - 1; j++) g_disabled[j] = g_disabled[j + 1];
            g_disabled_count--;
            return;
        }
    }
}

/* EXIT 钩子 */
static void trap_run_exit(void) {
    static int running = 0;
    if (running || !g_trap_exit || !*g_trap_exit) return;
    running = 1;
    static char t[MAX_CMD_LEN];
    snprintf(t, sizeof(t), "%s", g_trap_exit);
    run_line(t);
    running = 0;
}

/* 数字转字符串 */
static void num_to_str(long long v, char *out) {
    char t[32];
    int n = 0, k = 0;
    int neg = (v < 0);
    unsigned long long u = neg ? (unsigned long long)(-(v + 1)) + 1ULL : (unsigned long long)v;
    if (u == 0) t[n++] = '0';
    while (u) { t[n++] = (char)('0' + (u % 10)); u /= 10; }
    if (neg) out[k++] = '-';
    while (n > 0) out[k++] = t[--n];
    out[k] = '\0';
}

/* 单字符输出 */
static void pchr(char c) {
    if (!c) return;
    char b[2];
    b[0] = c;
    b[1] = '\0';
    tty_outn(b, 1);
}

/* 反斜杠转义：p 指向 '\' 之后；-1 表示 \c 终止 */
static int esc_one(const char *p, char *out) {
    switch (*p) {
    case '\0': out[0] = '\\'; return 0;
    case 'a': out[0] = '\a'; return 1;
    case 'b': out[0] = '\b'; return 1;
    case 'e': out[0] = 27;   return 1;
    case 'f': out[0] = '\f'; return 1;
    case 'n': out[0] = '\n'; return 1;
    case 'r': out[0] = '\r'; return 1;
    case 't': out[0] = '\t'; return 1;
    case 'v': out[0] = '\v'; return 1;
    case '\\': out[0] = '\\'; return 1;
    case '"': out[0] = '"';  return 1;
    case '\'': out[0] = '\''; return 1;
    case 'c': return -1;
    case 'x': {
        int k = 1, v = 0;
        while (k <= 2) {
            int c = p[k];
            int d;
            if (c >= '0' && c <= '9') d = c - '0';
            else if (((c | 32) >= 'a') && ((c | 32) <= 'f')) d = (c | 32) - 'a' + 10;
            else break;
            v = v * 16 + d;
            k++;
        }
        if (k == 1) { out[0] = 'x'; return 1; }
        out[0] = (char)v; return k;
    }
    default:
        if (*p >= '0' && *p <= '7') {
            int k = 0, v = 0;
            while (k < 3 && p[k] >= '0' && p[k] <= '7') { v = v * 8 + (p[k] - '0'); k++; }
            out[0] = (char)v; return k;
        }
        out[0] = *p; return 1;
    }
}

/* 无符号整数转指定进制 */
static int pf_utoa(unsigned long long v, int base, int up, char *out) {
    const char *digs = up ? "0123456789ABCDEF" : "0123456789abcdef";
    char t[32];
    int n = 0, k = 0;
    if (v == 0) t[n++] = '0';
    while (v) { t[n++] = digs[v % (unsigned)base]; v /= (unsigned)base; }
    while (n > 0) out[k++] = t[--n];
    out[k] = '\0';
    return k;
}

/* 参数按十进制解析 */
static long long pf_argnum(const char *s) {
    int neg = 0;
    long long v = 0;
    if (!s) return 0;
    while (*s == ' ' || *s == '\t') s++;
    if (*s == '-') { neg = 1; s++; }
    else if (*s == '+') s++;
    if (s[0] == '0' && (s[1] == 'x' || s[1] == 'X')) {
        s += 2;
        while ((*s >= '0' && *s <= '9') || ((*s | 32) >= 'a' && (*s | 32) <= 'f')) {
            int d = (*s <= '9') ? (*s - '0') : ((*s | 32) - 'a' + 10);
            v = v * 16 + d;
            s++;
        }
    } else {
        while (*s >= '0' && *s <= '9') { v = v * 10 + (*s - '0'); s++; }
    }
    return neg ? -v : v;
}

/* 补齐宽度 */
static void pf_pad(const char *body, int len, int width, int left, char pad) {
    if (!left) for (int i = len; i < width; i++) pchr(pad);
    for (int i = 0; i < len; i++) pchr(body[i]);
    if (left) for (int i = len; i < width; i++) pchr(' ');
}

/* ---------- printf 浮点转换(纯整数实现: 本系统无 FPU/软浮点) ----------
   把实参当十进制字面量解析, 用整数位串完成补零/舍入/排版。 */
static int pf_dec_parts(const char *s, int *sign, char *digits, int *ndig, int *intlen) {
    while (*s == ' ' || *s == '\t') s++;
    int neg = 0;
    if (*s == '+' || *s == '-') { neg = (*s == '-'); s++; }
    int n = 0, il = 0, seen = 0;
    while (*s >= '0' && *s <= '9') { if (n < 188) digits[n++] = *s; il++; s++; seen = 1; }
    if (*s == '.') {
        s++;
        while (*s >= '0' && *s <= '9') { if (n < 188) digits[n++] = *s; s++; seen = 1; }
    }
    digits[n] = '\0';
    if (il > n) il = n;                      /* 超长截断时整数位数随之收敛 */
    if (il == 0) {                           /* ".5" → "0.5" */
        for (int m = n; m > 0; m--) digits[m] = digits[m - 1];
        digits[0] = '0'; n++; il = 1;
    }
    *sign = neg; *ndig = n; *intlen = il;
    return seen;
}
/* 位串从末位加 1; 返回 1 表示整体进位(需要前面补 '1') */
static int pf_dec_inc(char *d, int n) {
    int k = n - 1;
    while (k >= 0) {
        if (d[k] == '9') { d[k] = '0'; k--; }
        else { d[k]++; return 0; }
    }
    return 1;
}
static void pf_float_f(const char *arg, int prec, char *out, int cap) {
    int sign = 0, nd = 0, il = 0, pos = 0;
    char d[200];
    if (prec < 0) prec = 0;
    if (prec > 300) prec = 300;
    if (!pf_dec_parts(arg, &sign, d, &nd, &il)) { d[0] = '0'; d[1] = '\0'; nd = 1; il = 1; sign = 0; }
    int need = il + prec;
    if (need > 186) need = 186;
    while (nd < need + 1 && nd < 190) d[nd++] = '0';      /* 补到 prec+1 位用于舍入 */
    /* 舍入: 十进制"四舍五入"(半值远离零)。注意这与 libc 的二进制银行家舍入
       在少数半值上有差异(如 %.0f 2.5: 这里 3, glibc 2), 但符合十进制直觉。 */
    int up = (nd > need) ? (d[need] >= '5') : 0;
    int total = need;
    if (up && pf_dec_inc(d, total)) {                     /* 9.99→10.0 之类 */
        if (total < 190) { for (int m = total; m > 0; m--) d[m] = d[m - 1]; d[0] = '1'; total++; il++; }
    }
    if (sign && pos < cap - 1) out[pos++] = '-';
    for (int i = 0; i < il && pos < cap - 1; i++) out[pos++] = d[i];
    if (prec > 0 && pos < cap - 1) {
        out[pos++] = '.';
        for (int i = 0; i < prec && pos < cap - 1; i++) out[pos++] = d[il + i];
    }
    out[pos] = '\0';
}
static void pf_float_e(const char *arg, int prec, int upper, char *out, int cap) {
    int sign = 0, nd = 0, il = 0, pos = 0;
    char d[200], m[80];
    (void)cap;                               /* prec<=60 ⇒ 输出最长约 70, 小于调用方缓冲 */
    if (prec < 0) prec = 0;
    if (prec > 60) prec = 60;                /* m[80] 上限 */
    if (!pf_dec_parts(arg, &sign, d, &nd, &il)) { d[0] = '0'; d[1] = '\0'; nd = 1; il = 1; sign = 0; }
    int fz = 0;
    while (fz < nd && d[fz] == '0') fz++;
    int exp = (fz >= nd) ? 0 : (il - fz - 1);
    int mn = 0;
    for (int i = fz; i < nd && mn < prec + 2; i++) m[mn++] = d[i];
    while (mn < prec + 2) m[mn++] = '0';
    if (m[prec + 1] >= '5' && pf_dec_inc(m, prec + 1)) { exp++; m[0] = '1'; }
    m[prec + 1] = '\0';
    if (sign) out[pos++] = '-';
    out[pos++] = m[0];
    if (prec > 0) {
        out[pos++] = '.';
        for (int i = 0; i < prec; i++) out[pos++] = m[i + 1];
    }
    out[pos++] = upper ? 'E' : 'e';
    out[pos++] = (exp < 0) ? '-' : '+';
    int ae = (exp < 0) ? -exp : exp;
    out[pos++] = (char)('0' + (ae / 10) % 10);
    out[pos++] = (char)('0' + ae % 10);
    out[pos] = '\0';
}
static void pf_float_g(const char *arg, int prec, char *out, int cap) {
    pf_float_f(arg, (prec > 0) ? prec : 6, out, cap);
    char *dot = strchr(out, '.');
    if (dot) {
        int L = (int)strlen(out);
        while (L > 0 && out[L - 1] == '0') out[--L] = '\0';
        if (L > 0 && out[L - 1] == '.') out[--L] = '\0';
    }
}

/* 格式化输出 - printf */
static int cmd_printf(int argc, char **argv) {
    if (argc < 2) { err_puts("用法: printf 格式 [参数...]\n"); return 2; }
    const char *fmt = argv[1];
    int ai = 2;
    int reuse = 1;
    while (reuse) {
        int pass_used = 0;
        const char *p = fmt;
        while (*p) {
            if (*p == '\\') {
                char e;
                int used = esc_one(p + 1, &e);
                if (used < 0) return 0;                  /* \c 结束 */
                if (used == 0) { pchr('\\'); p++; continue; }
                if (e) pchr(e);
                p += 1 + used;
                continue;
            }
            if (*p != '%') { pchr(*p++); continue; }
            p++;
            if (*p == '%') { pchr('%'); p++; continue; }
            int left = 0, plus = 0, space = 0, alt = 0, zero = 0;
            while (*p) {
                if (*p == '-') left = 1;
                else if (*p == '+') plus = 1;
                else if (*p == ' ') space = 1;
                else if (*p == '#') alt = 1;
                else if (*p == '0') zero = 1;
                else break;
                p++;
            }
            int width = 0;
            if (*p == '*') {
                p++;
                width = (ai < argc) ? (int)pf_argnum(argv[ai++]) : 0;
                if (width < 0) { left = 1; width = -width; }
            } else {
                while (*p >= '0' && *p <= '9') { width = width * 10 + (*p - '0'); p++; }
            }
            int prec = -1;
            if (*p == '.') {
                p++;
                if (*p == '*') {
                    p++;
                    prec = (ai < argc) ? (int)pf_argnum(argv[ai++]) : 0;
                    if (prec < 0) prec = 0;
                } else {
                    prec = 0;
                    while (*p >= '0' && *p <= '9') { prec = prec * 10 + (*p - '0'); p++; }
                }
            }
            while (*p == 'l' || *p == 'h' || *p == 'z' || *p == 'j' || *p == 't' || *p == 'L') p++;
            char conv = *p;
            if (!conv) break;
            p++;
            char body[640];
            int blen = 0;
            if (conv == '%') {
                body[blen++] = '%';
            } else if (conv == 'c') {
                char c = (ai < argc && argv[ai] && argv[ai][0]) ? argv[ai][0] : ' ';
                if (ai < argc) { ai++; pass_used = 1; }
                body[blen++] = c;
            } else if (conv == 's' || conv == 'b') {
                const char *s = (ai < argc) ? argv[ai] : "";
                if (ai < argc) { ai++; pass_used = 1; }
                if (conv == 'b') {
                    char tmp[640];
                    int tn = 0;
                    const char *q = s;
                    while (*q && tn < 639) {
                        if (*q == '\\') {
                            char e;
                            int used = esc_one(q + 1, &e);
                            if (used < 0) break;
                            if (used == 0) { tmp[tn++] = '\\'; q++; continue; }
                            if (e) tmp[tn++] = e;
                            q += 1 + used;
                        } else {
                            tmp[tn++] = *q++;
                        }
                    }
                    tmp[tn] = '\0';
                    s = tmp;
                }
                int slen = (int)strlen(s);
                if (prec >= 0 && slen > prec) slen = prec;
                for (int k = 0; k < slen && blen < 639; k++) body[blen++] = s[k];
            } else if (conv == 'd' || conv == 'i' || conv == 'u' || conv == 'o' ||
                       conv == 'x' || conv == 'X') {
                long long sv = (ai < argc) ? pf_argnum(argv[ai]) : 0;
                if (ai < argc) { ai++; pass_used = 1; }
                char digits[32];
                int dlen;
                char sign = 0;
                const char *prefix = "";
                if (conv == 'd' || conv == 'i') {
                    unsigned long long mag;
                    if (sv < 0) { sign = '-'; mag = (unsigned long long)(-(sv + 1)) + 1ULL; }
                    else { mag = (unsigned long long)sv; if (plus) sign = '+'; else if (space) sign = ' '; }
                    dlen = pf_utoa(mag, 10, 0, digits);
                } else if (conv == 'u') {
                    dlen = pf_utoa((unsigned long long)sv, 10, 0, digits);
                } else if (conv == 'o') {
                    dlen = pf_utoa((unsigned long long)sv, 8, 0, digits);
                    if (alt && digits[0] != '0') prefix = "0";
                } else {
                    dlen = pf_utoa((unsigned long long)sv, 16, conv == 'X', digits);
                    if (alt) prefix = (conv == 'X') ? "0X" : "0x";
                }
                if (prec == 0 && sv == 0) dlen = 0;
                int zmin = (prec > 0) ? prec : 0;
                int pos = 0;
                if (sign) body[pos++] = sign;
                for (int k = 0; prefix[k]; k++) body[pos++] = prefix[k];
                int zpad = (zmin > dlen) ? (zmin - dlen) : 0;
                if (zero && !left && prec < 0 && width > pos + zpad + dlen)
                    zpad = width - pos - dlen;
                while (zpad-- > 0 && pos < 639) body[pos++] = '0';
                for (int k = 0; k < dlen && pos < 639; k++) body[pos++] = digits[k];
                blen = pos;
            } else if (conv == 'f' || conv == 'F' || conv == 'e' || conv == 'E' ||
                       conv == 'g' || conv == 'G') {
                const char *fa = (ai < argc) ? argv[ai] : "0";
                if (ai < argc) { ai++; pass_used = 1; }
                int decimals = (prec >= 0) ? prec : 6;
                if (conv == 'f' || conv == 'F')      pf_float_f(fa, decimals, body, 640);
                else if (conv == 'e' || conv == 'E') pf_float_e(fa, decimals, conv == 'E', body, 640);
                else                                 pf_float_g(fa, decimals, body, 640);
                blen = (int)strlen(body);
            } else {
                continue;
            }
            pf_pad(body, blen, width, left, ' ');
        }
        if (ai >= argc || !pass_used) reuse = 0;
    }
    return 0;
}

/* 绑定 - bind：记录，不接 readline */
static int cmd_bind(int argc, char **argv) {
    if (argc < 2 || strcmp(argv[1], "-l") == 0) {
        printf("可绑定的行编辑功能(只读清单):\n");
        printf("beginning-of-line end-of-line backward-char forward-char\n");
        printf("backward-delete-char kill-line unix-line-discard unix-word-rubout\n");
        printf("reverse-search-history complete\n");
        return 0;
    }
    if (argv[1][0] == '-') {
        printf("已登记的按键序列(%d 条):\n", g_bind_count);
        for (int i = 0; i < g_bind_count; i++) printf("  \"%s\"\n", g_bind_lines[i]);
        err_puts("bind: 本终端无 readline, 登记不影响实际按键\n");
        return 0;
    }
    for (int i = 1; i < argc && g_bind_count < MAX_BIND_LINES; i++)
        g_bind_lines[g_bind_count++] = cmd_strdup(argv[i]);
    err_puts("bind: 已登记, 但不接 readline, Tab/方向键行为不变\n");
    return 0;
}

/* 内置调用 - builtin */
static int cmd_builtin(int argc, char **argv) {
    if (argc < 2) return 0;
    if (cmd_disabled_name(argv[1])) { err_puts("builtin: 该内置已被 enable -n 禁用\n"); return 1; }
    struct cmd_entry *e = find_cmd_exact(argv[1]);
    if (!e || !e->func) {
        char m[160];
        snprintf(m, sizeof(m), "builtin: %s 不是内置命令\n", argv[1]);
        err_puts(m);
        return 1;
    }
    return e->func(argc - 1, argv + 1);
}

/* 调用者 - caller */
static int cmd_caller(int argc, char **argv) {
    if (g_func_depth <= 0 || g_call_name_top <= 0) return 1;
    int want = (argc > 1) ? simple_atoi(argv[1]) : 0;
    int idx = g_call_name_top - 1 - want;
    if (idx < 0) return 1;
    printf("1 %s %s\n", g_call_name[idx] ? g_call_name[idx] : "",
           g_shell.script_name ? g_shell.script_name : g_shell.user);
    return 0;
}

/* 补全生成 - compgen */
static int cmd_compgen(int argc, char **argv) {
    int mode = 0;                       /* 1=内置 2=别名 3=变量 4=函数 5=命令 6=关键字 */
    int i = 1;
    const char *prefix = "";
    for (; i < argc; i++) {
        const char *a = argv[i];
        if (strcmp(a, "-b") == 0) mode = 1;
        else if (strcmp(a, "-a") == 0) mode = 2;
        else if (strcmp(a, "-v") == 0) mode = 3;
        else if (strcmp(a, "-c") == 0) mode = 5;
        else if (strcmp(a, "-k") == 0) mode = 6;
        else if (strcmp(a, "-A") == 0 && i + 1 < argc) {
            i++;
            if (strcmp(argv[i], "function") == 0) mode = 4;
        } else { prefix = a; break; }
    }
    int pl = (int)strlen(prefix);
    if (mode == 1) {
        for (int k = 0; cmd_table[k].name; k++)
            if (strncmp(cmd_table[k].name, prefix, (size_t)pl) == 0)
                printf("%s\n", cmd_table[k].name);
    } else if (mode == 2) {
        for (int k = 0; k < g_shell.alias_count; k++)
            if (strncmp(g_shell.aliases[k].name, prefix, (size_t)pl) == 0)
                printf("%s\n", g_shell.aliases[k].name);
    } else if (mode == 3) {
        for (int k = 0; k < g_shell.var_count; k++)
            if (strncmp(g_shell.vars[k].name, prefix, (size_t)pl) == 0)
                printf("%s\n", g_shell.vars[k].name);
    } else if (mode == 4) {
        for (int k = 0; k < g_shell.func_count; k++)
            if (g_shell.funcs[k].name && strncmp(g_shell.funcs[k].name, prefix, (size_t)pl) == 0)
                printf("%s\n", g_shell.funcs[k].name);
    } else if (mode == 5) {
        for (int k = 0; cmd_table[k].name; k++)
            if (strncmp(cmd_table[k].name, prefix, (size_t)pl) == 0)
                printf("%s\n", cmd_table[k].name);
        for (int k = 0; k < g_shell.alias_count; k++)
            if (strncmp(g_shell.aliases[k].name, prefix, (size_t)pl) == 0)
                printf("%s\n", g_shell.aliases[k].name);
    } else if (mode == 6) {
        static const char *kw[] = {"if","then","else","elif","fi","for","while",
                                   "until","do","done","case","esac","function","in","select", NULL};
        for (int k = 0; kw[k]; k++)
            if (strncmp(kw[k], prefix, (size_t)pl) == 0) printf("%s\n", kw[k]);
    } else {
        err_puts("compgen: 需要 -b/-a/-v/-c/-k/-A function 之一\n");
        return 1;
    }
    return 0;
}

/* 补全设置 - complete：登记，不接 Tab */
static int cmd_complete(int argc, char **argv) {
    if (argc < 2 || strcmp(argv[1], "-p") == 0) {
        for (int i = 0; i < g_comp_count; i++) printf("complete %s\n", g_comp_lines[i]);
        if (!g_comp_count) err_puts("complete: 无已登记规格\n");
        return 0;
    }
    if (strcmp(argv[1], "-r") == 0) {
        for (int i = 0; i < g_comp_count; i++) kfree(g_comp_lines[i]);
        g_comp_count = 0;
        return 0;
    }
    char line[512];
    int off = 0;
    line[0] = '\0';
    for (int i = 1; i < argc; i++) {
        int n = snprintf(line + off, (size_t)(sizeof(line) - off), "%s%s",
                         (i > 1) ? " " : "", argv[i]);
        if (n < 0 || off + n >= (int)sizeof(line) - 1) break;
        off += n;
    }
    if (g_comp_count < MAX_COMP_LINES) g_comp_lines[g_comp_count++] = cmd_strdup(line);
    err_puts("complete: 规格已登记, 未接入 Tab 补全框架\n");
    return 0;
}

/* 补全选项 - compopt */
static int cmd_compopt(int argc, char **argv) {
    for (int i = 1; i < argc; i++) {
        const char *a = argv[i];
        if (strcmp(a, "-p") == 0) {
            printf("compopt:");
            if (g_comp_flags & 1) printf(" filenames");
            if (g_comp_flags & 2) printf(" dirnames");
            if (g_comp_flags & 4) printf(" nospace");
            if (g_comp_flags & 8) printf(" plusdirs");
            printf("\n");
            continue;
        }
        int on = (a[0] == '-');
        if ((a[0] == '-' || a[0] == '+') && a[1] == 'o' && i + 1 < argc) {
            const char *opt = argv[++i];
            int bit = 0;
            if (strcmp(opt, "filenames") == 0) bit = 1;
            else if (strcmp(opt, "dirnames") == 0) bit = 2;
            else if (strcmp(opt, "nospace") == 0) bit = 4;
            else if (strcmp(opt, "plusdirs") == 0) bit = 8;
            if (on) g_comp_flags |= bit;
            else    g_comp_flags &= ~bit;
        }
    }
    return 0;
}

/* 变量声明实现：mode 0=declare/typeset 1=local 2=readonly */
static void decl_print_one(const char *name) {
    int i = var_slot(name);
    if (i < 0) return;
    char fl[8];
    int fn = 0;
    int attr = g_shell.vars[i].attr;
    if (attr & VAR_EXPORT)   fl[fn++] = 'x';
    if (attr & VAR_READONLY) fl[fn++] = 'r';
    if (attr & VAR_INTEGER)  fl[fn++] = 'i';
    fl[fn] = '\0';
    if (fn) printf("declare -%s %s=\"%s\"\n", fl, name, g_shell.vars[i].value ? g_shell.vars[i].value : "");
    else    printf("declare -- %s=\"%s\"\n", name, g_shell.vars[i].value ? g_shell.vars[i].value : "");
}
static int decl_common(int argc, char **argv, int mode) {
    int f_export = 0, f_ro = (mode == 2), f_int = 0;
    int f_print = 0, f_global = 0, f_func = 0;
    int i = 1;
    for (; i < argc; i++) {
        const char *a = argv[i];
        if ((a[0] != '-' && a[0] != '+') || !a[1]) break;
        int on = (a[0] == '-');
        for (int k = 1; a[k]; k++) {
            switch (a[k]) {
            case 'x': f_export = on; break;
            case 'r': f_ro = on; break;
            case 'i': f_int = on; break;
            case 'a': case 'A': break;
            case 'p': if (on) f_print = 1; break;
            case 'g': if (on) f_global = 1; break;
            case 'f': case 'F': if (on) f_func = 1; break;
            default: break;
            }
        }
    }
    if (mode == 1 && g_func_depth <= 0) { err_puts("local: 只能在函数内使用\n"); return 1; }
    if (f_func) {
        for (int k = 0; k < g_shell.func_count; k++)
            if (g_shell.funcs[k].name) printf("%s\n", g_shell.funcs[k].name);
        return 0;
    }
    if (i >= argc) {
        for (int k = 0; k < g_shell.var_count; k++) {
            if (mode == 2 && !(g_shell.vars[k].attr & VAR_READONLY)) continue;
            decl_print_one(g_shell.vars[k].name);
        }
        return 0;
    }
    for (; i < argc; i++) {
        char nm[160];
        const char *val = NULL;
        int has = 0;
        const char *eq = strchr(argv[i], '=');
        int nl = eq ? (int)(eq - argv[i]) : (int)strlen(argv[i]);
        if (nl <= 0 || nl > 159) { err_puts("declare: 变量名无效\n"); continue; }
        memcpy(nm, argv[i], (size_t)nl);
        nm[nl] = '\0';
        if (eq) { val = eq + 1; has = 1; }
        if (f_print) { decl_print_one(nm); continue; }
        if (mode == 1 || (mode == 0 && g_func_depth > 0 && !f_global))
            scope_declare(nm);
        if (has) {
            if (var_is_ro(nm)) { err_puts("declare: 只读变量不可修改\n"); continue; }
            set_env(nm, val);
        } else if (var_slot(nm) < 0) {
            set_env(nm, "");
        }
        int add = 0, clr = 0;
        if (f_export) add |= VAR_EXPORT;
        if (f_ro)     add |= VAR_READONLY;
        if (f_int)    add |= VAR_INTEGER;
        var_attr_add(nm, add, clr);
    }
    return 0;
}
static int cmd_declare(int argc, char **argv)  { return decl_common(argc, argv, 0); }
static int cmd_local(int argc, char **argv)    { return decl_common(argc, argv, 1); }
static int cmd_readonly(int argc, char **argv) { return decl_common(argc, argv, 2); }

/* 目录栈辅助 */
static int shell_chdir(const char *target) {
    char *resolved = resolve_path(target);
    if (sys_listdir(resolved, noop_dir_cb, NULL) != 0) return 1;
    char *nd = cmd_strdup(resolved);
    if (!nd) return 1;
    set_env("上次目录", g_shell.current_dir);
    kfree(g_shell.current_dir);
    g_shell.current_dir = nd;
    set_env("当前目录", g_shell.current_dir);
    return 0;
}
static void dirs_show_one(const char *d, int idx, int verbose) {
    char buf[520];
    const char *home = g_shell.home_dir ? g_shell.home_dir : "";
    int hl = (int)strlen(home);
    if (hl > 1 && strncmp(d, home, (size_t)hl) == 0 && (d[hl] == '/' || d[hl] == '\0'))
        snprintf(buf, sizeof(buf), "~%s", d + hl);
    else
        snprintf(buf, sizeof(buf), "%s", d);
    if (verbose) printf("%d  %s\n", idx, buf);
    else         printf("%s", buf);
}

/* 压入目录 - pushd */
static int cmd_pushd(int argc, char **argv) {
    if (argc < 2) {
        if (g_dir_count <= 0) { err_puts("pushd: 目录栈为空\n"); return 1; }
        char *top = g_dir_stack[g_dir_count - 1];
        char *cur = cmd_strdup(g_shell.current_dir);
        if (!cur) return 1;
        g_dir_stack[g_dir_count - 1] = cur;
        if (shell_chdir(top)) { g_dir_stack[g_dir_count - 1] = top; kfree(cur); return 1; }
        kfree(top);
    } else if (shell_chdir(argv[1])) {
        return 1;
    } else {
        if (g_dir_count >= MAX_DIR_STACK) { err_puts("pushd: 目录栈已满\n"); return 1; }
        g_dir_stack[g_dir_count++] = cmd_strdup(get_env("上次目录") ? get_env("上次目录") : "");
    }
    for (int i = g_dir_count - 1; i >= 0; i--) { dirs_show_one(g_dir_stack[i], g_dir_count - i, 0); printf(" "); }
    dirs_show_one(g_shell.current_dir, 0, 0);
    printf("\n");
    return 0;
}

/* 弹出目录 - popd */
static int cmd_popd(int argc, char **argv) {
    (void)argc; (void)argv;
    if (g_dir_count <= 0) { err_puts("popd: 目录栈为空\n"); return 1; }
    char *top = g_dir_stack[g_dir_count - 1];
    if (shell_chdir(top)) { err_puts("popd: 目标目录不可用\n"); return 1; }
    g_dir_count--;
    kfree(top);
    dirs_show_one(g_shell.current_dir, 0, 0);
    printf("\n");
    return 0;
}

/* 目录栈 - dirs */
static int cmd_dirs(int argc, char **argv) {
    if (argc > 1 && strcmp(argv[1], "-c") == 0) {
        for (int i = 0; i < g_dir_count; i++) kfree(g_dir_stack[i]);
        g_dir_count = 0;
        return 0;
    }
    int verbose = (argc > 1 && strcmp(argv[1], "-v") == 0);
    if (!verbose) {
        for (int i = g_dir_count - 1; i >= 0; i--) { dirs_show_one(g_dir_stack[i], 0, 0); printf(" "); }
        dirs_show_one(g_shell.current_dir, 0, 0);
        printf("\n");
    } else {
        int idx = 0;
        dirs_show_one(g_shell.current_dir, idx++, 1);
        for (int i = g_dir_count - 1; i >= 0; i--) dirs_show_one(g_dir_stack[i], idx++, 1);
    }
    return 0;
}

/* 脱离作业 - disown */
static void job_drop(int idx) {
    if (idx < 0 || idx >= g_shell.job_count) return;
    if (g_shell.jobs[idx].cmd) kfree(g_shell.jobs[idx].cmd);
    for (int j = idx; j < g_shell.job_count - 1; j++) g_shell.jobs[j] = g_shell.jobs[j + 1];
    g_shell.job_count--;
    for (int j = 0; j < g_shell.job_count; j++) g_shell.jobs[j].job_id = (uint32_t)(j + 1);
}
static int cmd_disown(int argc, char **argv) {
    int all = 0, hup = 0, i = 1;
    for (; i < argc; i++) {
        if (strcmp(argv[i], "-a") == 0) all = 1;
        else if (strcmp(argv[i], "-h") == 0) hup = 1;
        else break;
    }
    if (all) { while (g_shell.job_count > 0) job_drop(g_shell.job_count - 1); }
    else if (i >= argc) { if (g_shell.job_count > 0) job_drop(g_shell.job_count - 1); }
    else {
        for (; i < argc; i++) {
            int n = (argv[i][0] == '%') ? simple_atoi(argv[i] + 1) : simple_atoi(argv[i]);
            int idx = job_slot(n);
            if (idx >= 0) job_drop(idx);
        }
    }
    if (hup) err_puts("disown: 无 SIGHUP 投递机制, 仅从作业表移除\n");
    return 0;
}

/* 启用内置 - enable */
static int cmd_enable(int argc, char **argv) {
    int nflag = 0, aflag = 0, i = 1;
    for (; i < argc; i++) {
        if (strcmp(argv[i], "-n") == 0) nflag = 1;
        else if (strcmp(argv[i], "-a") == 0) aflag = 1;
        else break;
    }
    if (aflag || i >= argc) {
        for (int k = 0; cmd_table[k].name; k++) {
            if (cmd_disabled_name(cmd_table[k].name))
                printf("enable -n %s\n", cmd_table[k].name);
            else
                printf("enable %s\n", cmd_table[k].name);
        }
        return 0;
    }
    for (; i < argc; i++) {
        if (nflag) disable_add(argv[i]);
        else       disable_del(argv[i]);
    }
    return 0;
}

/* 替换执行 - exec */
static int cmd_exec(int argc, char **argv) {
    int start = 1;
    while (start < argc && argv[start][0] == '-' && argv[start][1]) {
        if (argv[start][1] == 'a' && start + 1 < argc) start += 2;
        else if (argv[start][1] == 'c') start += 1;
        else break;
    }
    if (start >= argc) {
        err_puts("exec: 无命令可执行(仅重定向未实现)\n");
        return 0;
    }
    int rc;
    struct cmd_entry *e = find_cmd_exact(argv[start]);
    if (e && e->func) rc = e->func(argc - start, argv + start);
    else rc = run_user_app(argv[start], argc - start, argv + start);
    err_puts("exec: 无进程映像替换能力, 命令结束后退出当前 shell\n");
    g_shell.exit_code = rc;
    g_shell.interactive = 0;
    return rc;
}

/* 历史索引 */
static int hist_num(const char *s, int def) {
    int n = simple_atoi(s);
    if (n < 0) n = g_shell.history_count + n + 1;
    if (n <= 0) n = def;
    if (n > g_shell.history_count) n = g_shell.history_count;
    return n;
}

/* 历史编辑 - fc */
static int cmd_fc(int argc, char **argv) {
    int list = 0, sub = 0, rev = 0, nflag = 0;
    int i = 1;
    for (; i < argc; i++) {
        const char *a = argv[i];
        if (a[0] == '-' && a[1] && !(a[1] >= '0' && a[1] <= '9')) {
            for (int k = 1; a[k]; k++) {
                if (a[k] == 'l') list = 1;
                else if (a[k] == 's') sub = 1;
                else if (a[k] == 'r') rev = 1;
                else if (a[k] == 'n') nflag = 1;
            }
        } else break;
    }
    if (sub) {
        const char *repl = NULL, *pick = NULL;
        for (; i < argc; i++) {
            if (!pick && strchr(argv[i], '=')) repl = argv[i];
            else if (!pick) pick = argv[i];
            else break;
        }
        if (g_shell.history_count <= 0) { err_puts("fc: 历史为空\n"); return 1; }
        char cmd[MAX_CMD_LEN];
        cmd[0] = '\0';
        if (pick) {
            int n = simple_atoi(pick);
            if (n > 0 && n <= g_shell.history_count)
                snprintf(cmd, sizeof(cmd), "%s", g_shell.history[n - 1]);
            else {
                int pl = (int)strlen(pick);
                for (int k = g_shell.history_count - 1; k >= 0; k--)
                    if (g_shell.history[k] && strncmp(g_shell.history[k], pick, (size_t)pl) == 0) {
                        snprintf(cmd, sizeof(cmd), "%s", g_shell.history[k]);
                        break;
                    }
            }
            if (!cmd[0]) { err_puts("fc: 找不到该历史命令\n"); return 1; }
        } else {
            snprintf(cmd, sizeof(cmd), "%s", g_shell.history[g_shell.history_count - 1]);
        }
        if (repl) {
            const char *eq = strchr(repl, '=');
            char old[128], out[MAX_CMD_LEN];
            int ol = (int)(eq - repl);
            if (ol > 127) ol = 127;
            memcpy(old, repl, (size_t)ol);
            old[ol] = '\0';
            const char *hit = strstr(cmd, old);
            if (hit && *old) {
                /* 注意: ulib 的 vsnprintf 不支持 %.*s(精度) —— 手工截取前缀 */
                int pre = (int)(hit - cmd);
                if (pre > (int)sizeof(out) - 1) pre = (int)sizeof(out) - 1;
                memcpy(out, cmd, (size_t)pre);
                out[pre] = '\0';
                snprintf(out + pre, sizeof(out) - (size_t)pre, "%s%s", eq + 1, hit + ol);
                snprintf(cmd, sizeof(cmd), "%s", out);
            }
        }
        printf("%s\n", cmd);
        return run_line(cmd);
    }
    if (!list) { err_puts("fc: 无编辑器, 仅支持 -l 与 -s\n"); return 1; }
    int lo = 1, hi = g_shell.history_count;
    if (i < argc) lo = hist_num(argv[i++], 1);
    if (i < argc) hi = hist_num(argv[i], hi);
    if (rev) { int t = lo; lo = hi; hi = t; }
    int step = (lo <= hi) ? 1 : -1;
    for (int k = lo; ; k += step) {
        if (k < 1 || k > g_shell.history_count) break;
        if (nflag) printf("%s\n", g_shell.history[k - 1]);
        else       printf("%d  %s\n", k, g_shell.history[k - 1]);
        if (k == hi) break;
    }
    return 0;
}

/* 选项解析 - getopts */
static int g_go_off;
static int g_go_last = -1;
static void go_setind(int v) {
    char b[16];
    snprintf(b, sizeof(b), "%d", v);
    set_env("OPTIND", b);
}
static int cmd_getopts(int argc, char **argv) {
    if (argc < 3) { err_puts("用法: getopts 选项串 变量名 [参数...]\n"); return 2; }
    const char *optstr = argv[1];
    int silent = 0;
    if (*optstr == ':') { silent = 1; optstr++; }
    char **args;
    int an;
    if (argc > 3) { args = argv + 3; an = argc - 3; }
    else          { args = g_shell.pos_args; an = g_shell.pos_count; }
    const char *oi = get_env("OPTIND");
    int optind = oi ? simple_atoi(oi) : 1;
    if (optind < 1) optind = 1;
    if (optind != g_go_last) { g_go_off = 0; g_go_last = optind; }
    if (optind - 1 >= an) { go_setind(optind); return 1; }
    const char *arg = args[optind - 1];
    if (g_go_off == 0) {
        if (arg[0] != '-' || !arg[1]) { go_setind(optind); return 1; }
        if (arg[1] == '-' && !arg[2]) { go_setind(optind + 1); return 1; }
        g_go_off = 1;
    }
    char opt = arg[g_go_off++];
    const char *spec = strchr(optstr, opt);
    if (spec && spec[1] == ':') {
        char va[512];
        va[0] = '\0';
        if (arg[g_go_off]) {
            snprintf(va, sizeof(va), "%s", arg + g_go_off);
            g_go_off = 0;
            optind++;
        } else if (optind < an) {
            snprintf(va, sizeof(va), "%s", args[optind]);
            optind += 2;
            g_go_off = 0;
        } else {
            if (silent) { set_env(argv[2], ":"); set_env("OPTARG", (char[]){opt, 0}); }
            else { err_puts("getopts: 选项缺少参数\n"); set_env(argv[2], "?"); }
            g_go_off = 0;                  /* 清除残留在本轮选项内的偏移 */
            optind++;                      /* 与 bash 一致: 越过该选项 */
            g_go_last = optind;
            go_setind(optind);
            return 0;
        }
        set_env("OPTARG", va);
        set_env(argv[2], (char[]){opt, 0});
        g_go_last = optind;
        go_setind(optind);
        return 0;
    }
    if (!spec) {
        if (silent) { set_env(argv[2], "?"); set_env("OPTARG", (char[]){opt, 0}); }
        else { err_puts("getopts: 非法选项\n"); set_env(argv[2], "?"); }
        if (!arg[g_go_off]) { g_go_off = 0; optind++; }
        g_go_last = optind;
        go_setind(optind);
        return 0;
    }
    set_env(argv[2], (char[]){opt, 0});
    if (!arg[g_go_off]) { g_go_off = 0; optind++; }
    g_go_last = optind;
    go_setind(optind);
    return 0;
}

/* 命令缓存 - hash */
static int cmd_hash(int argc, char **argv) {
    int i = 1;
    for (; i < argc; i++) {
        if (strcmp(argv[i], "-r") == 0) {
            for (int k = 0; k < g_hash_count; k++) kfree(g_hash_names[k]);
            g_hash_count = 0;
        } else if (strcmp(argv[i], "-l") == 0) {
            for (int k = 0; k < g_hash_count; k++) printf("%s\n", g_hash_names[k]);
        } else break;
    }
    if (i < argc) {
        for (; i < argc; i++) {
            if (g_hash_count < MAX_HASH_NAMES) g_hash_names[g_hash_count++] = cmd_strdup(argv[i]);
        }
    }
    if (g_hash_count == 0) err_puts("hash: 空(本系统无 PATH 解析, 不缓存路径)\n");
    return 0;
}

/* 算术赋值 - let */
static int let_eval(const char *expr, long long *out) {
    const char *eq = NULL;
    for (const char *p = expr; *p; p++) {
        if (*p == '=' && p > expr && p[1] != '=' && p[-1] != '=' && p[-1] != '!' &&
            p[-1] != '<' && p[-1] != '>' && p[-1] != '&' && p[-1] != '|') { eq = p; break; }
    }
    if (eq) {
        int nl = (int)(eq - expr);
        int op = 0;
        if (nl > 0 && strchr("+-*/%&|^", eq[-1])) { op = eq[-1]; nl--; }
        char nm[128];
        if (nl <= 0 || nl > 127) return -1;
        memcpy(nm, expr, (size_t)nl);
        nm[nl] = '\0';
        const char *ep = eq + 1;
        long long v = ari_expr(&ep);
        if (op) {
            const char *oldp = shell_getvar(nm);
            long long base = 0;
            const char *bp = oldp;
            if (*oldp) base = ari_expr(&bp);
            switch (op) {
            case '+': v = base + v; break;
            case '-': v = base - v; break;
            case '*': v = base * v; break;
            case '/': v = (v != 0) ? base / v : 0; break;
            case '%': v = (v != 0) ? base % v : 0; break;
            case '&': v = base & v; break;
            case '|': v = base | v; break;
            case '^': v = base ^ v; break;
            default: break;
            }
        }
        if (var_is_ro(nm)) { err_puts("let: 只读变量不可修改\n"); return -1; }
        char b[32];
        num_to_str(v, b);
        set_env(nm, b);
        *out = v;
        return 0;
    }
    const char *p = expr;
    *out = ari_expr(&p);
    return 0;
}
static int cmd_let(int argc, char **argv) {
    long long last = 0;
    int any = 0;
    for (int i = 1; i < argc; i++) {
        if (let_eval(argv[i], &last) < 0) return 1;
        any = 1;
    }
    return (any && last != 0) ? 0 : 1;
}

/* 登出 - logout */
static int cmd_logout(int argc, char **argv) {
    return cmd_exit(argc, argv);
}

/* 数组读入 - mapfile / readarray */
static int cmd_mapfile(int argc, char **argv) {
    int start = 1, skipn = 0, count = -1, origin = 0;
    while (start < argc && argv[start][0] == '-' && argv[start][1]) {
        const char *a = argv[start];
        if (strcmp(a, "-t") == 0) { start++; }
        else if (strcmp(a, "-n") == 0 && start + 1 < argc) { count = simple_atoi(argv[start + 1]); start += 2; }
        else if (strcmp(a, "-s") == 0 && start + 1 < argc) { skipn = simple_atoi(argv[start + 1]); start += 2; }
        else if (strcmp(a, "-O") == 0 && start + 1 < argc) { origin = simple_atoi(argv[start + 1]); start += 2; }
        else if (strcmp(a, "-d") == 0 && start + 1 < argc) { start += 2; }
        else break;
    }
    const char *name = (start < argc) ? argv[start] : "MAPFILE";
    static char buf[4096];
    int total = 0;
    int r;
    while (total < 4094) {
        r = (int)sys_read(0, buf + total, (unsigned long)(4094 - total));
        if (r <= 0) break;
        total += r;
    }
    buf[total] = '\0';
    int idx = origin, loaded = 0, skipped = 0;
    char *p = buf;
    while (*p && (count < 0 || loaded < count)) {
        char *e = strchr(p, '\n');
        if (e) *e = '\0';
        if (skipped < skipn) skipped++;
        else {
            char key[160];
            snprintf(key, sizeof(key), "%s[%d]", name, idx);
            set_env(key, p);
            idx++;
            loaded++;
        }
        if (!e) break;
        p = e + 1;
    }
    return 0;
}

/* 挂起 - suspend */
static int cmd_suspend(int argc, char **argv) {
    (void)argc; (void)argv;
    err_puts("suspend: 无 SIGSTOP 与作业控制, 无法挂起当前终端\n");
    return 1;
}

/* CPU 计时 - times */
static int cmd_times(int argc, char **argv) {
    (void)argc; (void)argv;
    printf("0m0.000s 0m0.000s\n");
    printf("0m0.000s 0m0.000s\n");
    err_puts("times: 无进程 CPU 时间统计, 以上为占位值\n");
    return 0;
}

/* 信号陷阱 - trap */
static const char *g_trap_sig_names[MAX_TRAP_SIG] = {
    "HUP", "INT", "QUIT", "TERM", "USR1", "USR2", "PIPE", "ALRM"
};
static const int g_trap_sig_nums[MAX_TRAP_SIG] = { 1, 2, 3, 15, 10, 12, 13, 14 };
static int trap_slot(const char *s) {
    int n = simple_atoi(s);
    for (int i = 0; i < MAX_TRAP_SIG; i++) {
        if (strcmp(s, g_trap_sig_names[i]) == 0) return i;
        if (n > 0 && n == g_trap_sig_nums[i]) return i;
    }
    return -1;
}
static int cmd_trap(int argc, char **argv) {
    if (argc == 1) {
        if (g_trap_exit) printf("trap -- '%s' EXIT\n", g_trap_exit);
        for (int i = 0; i < MAX_TRAP_SIG; i++)
            if (g_trap_known[i] && g_trap_sigs[i]) printf("trap -- '%s' %s\n", g_trap_sigs[i], g_trap_sig_names[i]);
        return 0;
    }
    int i = 1;
    if (strcmp(argv[1], "-p") == 0) {
        if (argc == 2) {                       /* 打印全部 */
            if (g_trap_exit) printf("trap -- '%s' EXIT\n", g_trap_exit);
            for (int k = 0; k < MAX_TRAP_SIG; k++)
                if (g_trap_known[k] && g_trap_sigs[k]) printf("trap -- '%s' %s\n", g_trap_sigs[k], g_trap_sig_names[k]);
            return 0;
        }
        for (int k = 2; k < argc; k++) {       /* -p 后只按信号名打印 */
            if (strcmp(argv[k], "EXIT") == 0 || strcmp(argv[k], "0") == 0) {
                if (g_trap_exit) printf("trap -- '%s' EXIT\n", g_trap_exit);
                continue;
            }
            int s = trap_slot(argv[k]);
            if (s >= 0 && g_trap_known[s] && g_trap_sigs[s])
                printf("trap -- '%s' %s\n", g_trap_sigs[s], g_trap_sig_names[s]);
        }
        return 0;
    }
    if (i >= argc) {
        err_puts("用法: trap [动作] 信号...\n");
        return 2;
    }
    const char *act = argv[i++];
    if (i >= argc) {                        /* trap 单参数: 打印该信号动作 */
        int s = trap_slot(act);
        if (s >= 0 && g_trap_known[s] && g_trap_sigs[s])
            printf("trap -- '%s' %s\n", g_trap_sigs[s], g_trap_sig_names[s]);
        return 0;
    }
    int clear = (strcmp(act, "-") == 0);
    for (; i < argc; i++) {
        if (strcmp(argv[i], "EXIT") == 0 || strcmp(argv[i], "0") == 0) {
            if (g_trap_exit) { kfree(g_trap_exit); g_trap_exit = NULL; }
            if (!clear) g_trap_exit = cmd_strdup(act);
            continue;
        }
        int s = trap_slot(argv[i]);
        if (s < 0) { err_puts("trap: 不支持的信号\n"); continue; }
        if (g_trap_sigs[s]) { kfree(g_trap_sigs[s]); g_trap_sigs[s] = NULL; }
        g_trap_known[s] = !clear;
        if (!clear) g_trap_sigs[s] = cmd_strdup(act);
    }
    err_puts("trap: 本系统无信号投递, 仅 EXIT 钩子会在 exit 时执行\n");
    return 0;
}

/* 返回 - return */
static int cmd_return(int argc, char **argv) {
    int code = (argc > 1) ? simple_atoi(argv[1]) : g_shell.exit_code;
    if (g_func_depth <= 0 && g_source_depth <= 0) {
        err_puts("return: 只能在函数或脚本内使用\n");
        return 1;
    }
    g_shell.exit_code = code;
    g_func_return = 1;
    return code;
}

/* 外壳选项 - shopt */
static int g_shopt_nullglob, g_shopt_dotglob, g_shopt_globstar, g_shopt_extglob;
static int g_shopt_checkwinsize, g_shopt_cmdhist, g_shopt_sourcepath;
#define SHOPT_N 9
static const char *g_shopt_names[SHOPT_N] = {
    "histexpand", "expand_aliases", "nullglob", "dotglob", "globstar",
    "extglob", "checkwinsize", "cmdhist", "sourcepath"
};
static int *g_shopt_ptrs[SHOPT_N] = {
    &g_hist_expand, &g_shell.alias_expand, &g_shopt_nullglob, &g_shopt_dotglob,
    &g_shopt_globstar, &g_shopt_extglob, &g_shopt_checkwinsize, &g_shopt_cmdhist,
    &g_shopt_sourcepath
};
static int shopt_find(const char *name) {
    for (int i = 0; i < SHOPT_N; i++)
        if (strcmp(name, g_shopt_names[i]) == 0) return i;
    return -1;
}
static int cmd_shopt(int argc, char **argv) {
    int set = 0, unset = 0, quiet = 0, i = 1;
    for (; i < argc; i++) {
        if (strcmp(argv[i], "-s") == 0) set = 1;
        else if (strcmp(argv[i], "-u") == 0) unset = 1;
        else if (strcmp(argv[i], "-q") == 0) quiet = 1;
        else break;
    }
    if (i >= argc) {
        for (int k = 0; k < SHOPT_N; k++)
            printf("%-16s %s\n", g_shopt_names[k], *g_shopt_ptrs[k] ? "on" : "off");
        return 0;
    }
    int rc = 0;
    for (; i < argc; i++) {
        int k = shopt_find(argv[i]);
        if (k < 0) { if (!quiet) err_puts("shopt: 未知选项\n"); rc = 1; continue; }
        if (set) *g_shopt_ptrs[k] = 1;
        else if (unset) *g_shopt_ptrs[k] = 0;
        else if (!quiet) printf("%-16s %s\n", g_shopt_names[k], *g_shopt_ptrs[k] ? "on" : "off");
    }
    return rc;
}

/* 权限掩码 - umask */
static int g_umask_val = 022;
static int parse_octal(const char *s) {
    int v = 0;
    if (!*s) return -1;
    while (*s) {
        if (*s < '0' || *s > '7') return -1;
        v = v * 8 + (*s - '0');
        s++;
    }
    return v;
}
static int umask_symbolic(const char *s, int cur) {
    int mask = cur;
    while (*s) {
        int who = 0;
        char op;
        int val = 0;
        while (*s == ',') s++;
        for (;; s++) {
            if (*s == 'u') who |= 1;
            else if (*s == 'g') who |= 2;
            else if (*s == 'o') who |= 4;
            else if (*s == 'a') who |= 7;
            else break;
        }
        if (!who) who = 7;
        op = *s;
        if (op != '=' && op != '+' && op != '-') return -1;
        s++;
        for (;; s++) {
            if (*s == 'r') val |= 4;
            else if (*s == 'w') val |= 2;
            else if (*s == 'x') val |= 1;
            else break;
        }
        for (int t = 0; t < 3; t++) {
            if (!(who & (1 << t))) continue;
            int sh = (2 - t) * 3;
            if (op == '=') mask = (mask & ~(7 << sh)) | (((~val) & 7) << sh);
            else if (op == '+') mask &= ~(val << sh);
            else mask |= (val << sh);
        }
        if (*s && *s != ',') return -1;
    }
    return mask & 0777;
}
static int cmd_umask(int argc, char **argv) {
    if (argc < 2) {
        printf("%04o\n", g_umask_val);
        return 0;
    }
    if (strcmp(argv[1], "-S") == 0) {
        char out[32];
        int n = 0;
        const char *wn = "ugo", *pn = "rwx";
        for (int t = 0; t < 3; t++) {
            out[n++] = wn[t];
            out[n++] = '=';
            for (int b = 0; b < 3; b++)
                if (!(g_umask_val & (1 << ((2 - t) * 3 + (2 - b))))) out[n++] = pn[b];
            if (t < 2) out[n++] = ',';
        }
        out[n] = '\0';
        printf("%s\n", out);
        return 0;
    }
    int v = parse_octal(argv[1]);
    if (v < 0) v = umask_symbolic(argv[1], g_umask_val);
    if (v < 0) { err_puts("umask: 模式无效\n"); return 1; }
    g_umask_val = v & 0777;
    err_puts("umask: 仅在 shell 内记录, 内核不支持按进程权限掩码\n");
    return 0;
}

// ==================== 命令表 ====================

static struct cmd_entry cmd_table[] = {
    // ========== 文件系统命令 ==========
    { "wp", "壁纸", "开关终端背景壁纸",  cmd_wp,          0, 2,   0, .cat="外观" },
    { "ls", "列举", "列出目录内容",        cmd_list,        0, 256, 0, .cat="文件系统" },
    { "cd", "切换目录", "切换目录",            cmd_change_dir,  0, 1,   0 },
    { "pwd", "显示路径", "显示当前路径",        cmd_print_dir,   0, 0,   0 },
    { "mkdir", "创建目录", "创建目录",            cmd_make_dir,    1, 256, 0 },
    { "rmdir", "删除目录", "删除空目录",          cmd_remove_dir,  1, 1,   0 },
    { "rm", "删除", "删除文件或目录",      cmd_remove,      1, 256, 0 },
    { "cp", "复制", "复制文件",            cmd_copy,        2, 2,   0 },
    { "mv", "移动", "移动文件",            cmd_move,        2, 2,   0 },
    { "rename", "重命名", "重命名文件",          cmd_rename,      2, 2,   0 },
    { "cat", "查看", "查看文件内容",        cmd_cat,         0, 256, 0 },
    { "less", "浏览", "分页浏览文件",        cmd_pager,       1, 1,   0 },
    { "head", "头部", "查看文件头部",        cmd_head,        0, 256, 0 },
    { "tail", "尾部", "查看文件尾部",        cmd_tail,        0, 256, 0 },
    { "find", "查找", "查找文件",            cmd_find,        0, 256, 0 },
    { "grep", "搜索", "搜索文本",            cmd_grep,        1, 256, 0 },
    { "touch", "创建文件", "创建空文件",          cmd_touch,       1, 256, 0 },
    { "ln", "链接", "创建符号链接(ln -s 目标 链接)", cmd_link, 2, 3, 0 },
    { "stat", "属性", "显示文件属性",        cmd_stat,        1, 1,   0 },
    { "chmod", "改权限", "修改权限",            cmd_chmod,       2, 256, 0 },
    { "chown", "改属主", "修改属主",            cmd_chown,       2, 256, 0 },
    { "du", "用量", "显示目录用量",        cmd_du,          0, 1,   0 },
    { "df", "空间", "显示磁盘空间",        cmd_df,          0, 0,   0 },
    { "tree", "树形", "树形显示目录",        cmd_tree,        0, 1,   0 },
    { "file", "文件类型", "显示文件类型",        cmd_file,        1, 256, 0 },
    { "basename", "文件名", "提取文件名",          cmd_basename,    1, 2,   0 },
    { "dirname", "目录名", "提取目录名",          cmd_dirname,     1, 1,   0 },
    { "realpath", "真实路径", "显示真实路径",        cmd_realpath,    1, 1,   0 },
    { "readlink", "读链接", "读取链接目标",        cmd_readlink,    1, 1,   0 },

    // ========== 系统信息命令 ==========
    { "echo", "输出", "输出文本",            cmd_echo,        0, 256, 0, .cat="系统信息" },
    /* 内置注册 clear/reboot/shutdown */
    { "clear", "清屏", "清屏",                cmd_clear,       0, 0,   0 },
    /* 分辨率调整 */
    { "res", "分辨率", "调整显示分辨率(res 1280 720)", cmd_res,  0, 3,   0 },
    /* 显示缩放 */
    { "zoom", "缩放", "调整显示缩放(zoom 150)", cmd_zoom, 0, 2,   0 },
    { "date", "日期", "显示日期时间",        cmd_date,        0, 0,   0 },
    { "uptime", "运行时间", "显示运行时间",        cmd_uptime,      0, 0,   0 },
    { "whoami", "我是谁", "显示当前用户",        cmd_whoami,      0, 0,   0 },
    { "hostname", "主机名", "显示主机名",          cmd_hostname,    0, 0,   0 },
    { "uname", "系统信息", "显示系统信息",        cmd_uname,       0, 1,   0 },
    { "version", "版本", "显示版本",            cmd_version,     0, 0,   0 },
    { "arch", "架构", "显示系统架构",        cmd_arch,        0, 0,   0 },
    { "nproc", "处理器数", "显示处理器数",        cmd_nproc,       0, 0,   0 },
    { "cal", "日历", "显示日历",            cmd_cal,         0, 0,   0 },
    { "bc", "计算器", "计算器",              cmd_bc,          0, 0,   0 },
    { "sleep", "休眠", "休眠指定秒数",        cmd_sleep,       1, 1,   0 },
    { "yes", "循环输出", "循环输出文本",        cmd_yes,         0, 1,   0 },
    { "seq", "序列", "生成数字序列",        cmd_seq,         1, 3,   0 },
    { "timeout", "超时", "带超时执行命令",      cmd_timeout,     2, 256, 0 },
    { "watch", "监视", "定时监视命令输出",    cmd_watch,       1, 256, 0 },
    /* 界面样式命令 */
    { "theme", NULL, "切换显示颜色(16色, 外框/白字同步)",  cmd_theme, 0, 1, 0 },
    { "frame", "边框", "改屏幕外框/分隔线/白字颜色(0-15/auto)", cmd_frame, 0, 1, 0 },
    { "status", NULL, "系统运行状态面板",    cmd_status,      0, 0,   0 },

    // ========== 文本处理命令 ==========
    { "wc", "统计", "统计行/词/字节(无文件则读标准输入)", cmd_wc, 0, 256, 0, .cat="文本处理" },
    { "sort", "排序", "排序文本行(无文件则读标准输入)", cmd_sort, 0, 256, 0 },
    { "uniq", "去重", "去除重复行(无文件则读标准输入)", cmd_uniq, 0, 1, 0 },
    { "tr", "替换", "字符替换/删除",       cmd_tr,          2, 2,   0 },
    { "cut", "截取", "截取列(无文件则读标准输入)", cmd_cut, 0, 256, 0 },
    { "paste", "粘贴", "合并行",              cmd_paste,       2, 256, 0 },
    { "diff", "比较", "比较文件差异",        cmd_diff,        2, 2,   0 },
    { "tee", "分流", "分流输出",            cmd_tee,         1, 256, 0 },
    { "xargs", "参数", "构建执行参数",        cmd_xargs,       0, 256, 0 },
    { "md5sum", "校验", "MD5校验和",           cmd_md5sum,      1, 256, 0 },
    { "sha1sum", "安全校验", "SHA1校验和",          cmd_sha1sum,     1, 256, 0 },
    { "awk", "文本处理", "文本处理语言",        cmd_awk,         1, 256, 0 },
    { "sed", "流编辑", "流编辑器",            cmd_sed,         1, 256, 0 },
    { "strings", "查找字符串", "查找可打印字符串",    cmd_strings,     1, 2,   0 },
    { "xxd", "十六进制", "十六进制转储",        cmd_hexdump,     1, 1,   0 },
    { "od", "八进制", "八进制转储",          cmd_od,          1, 1,   0 },
    { "base64", "编码", "Base64编解码",        cmd_base64,      1, 2,   0 },
    { "shuf", "随机", "随机排列行",          cmd_shuf,        1, 1,   0 },

    // ========== 压缩/归档命令 ==========
    { "tar", "打包", "打包/解包归档",       cmd_tar,         2, 256, 0, .cat="压缩归档" },
    { "gzip", "压缩", "gzip压缩",            cmd_gzip,        1, 256, 0 },
    { "gunzip", "解压", "gzip解压",            cmd_gunzip,      1, 256, 0 },
    { "zcat", "查看压缩", "查看gzip压缩文件",    cmd_zcat,        1, 1,   0 },
    { "bzip2", "压缩2", "bzip2压缩",           cmd_bzip2,       1, 256, 0 },
    { "zip", "压缩包", "创建zip压缩包",       cmd_zip,         2, 256, 0 },
    { "unzip", "解压包", "解压zip压缩包",       cmd_unzip,       1, 256, 0 },

    // ========== 进程管理命令 ==========
    { "ps", "进程", "显示进程列表",        cmd_ps,          0, 1, 0, .cat="进程管理" },
    { "top", "监控", "实时监控系统",        cmd_top,         0, 0,   0 },
    { "kill", "终止", "终止进程",            cmd_kill,        1, 2,   0 },
    { "killall", "全终止", "按名终止进程",        cmd_killall,     1, 1,   0 },
    { "nice", "优先级", "设置优先级",          cmd_nice,        0, 256, 0 },
    { "renice", "改优先级", "修改优先级",          cmd_renice,      2, 256, 0 },
    { "bg", "后台", "后台执行",            cmd_bg,          0, 1,   0 },
    { "fg", "前台", "前台执行",            cmd_fg,          0, 1,   0 },
    { "jobs", "任务", "显示后台任务",        cmd_jobs,        0, 0,   0 },
    { "wait", "等待", "等待任务完成",        cmd_wait,        0, 1,   0 },
    { "lsof", "打开文件", "列出打开的文件",      cmd_lsof,        0, 1,   0 },
    { "iotop", "IO监控", "IO监控",              cmd_iotop,       0, 0,   0 },
    { "strace", "跟踪", "跟踪系统调用",        cmd_strace,      1, 256, 0 },
    { "ldd", "依赖", "显示共享库依赖",      cmd_ldd,         1, 256, 0 },

    // ========== 系统管理命令 ==========
    /* 关机/重启内置注册 */
    { "off", "关机", "关机(off; -r 重启)",         cmd_shutdown,    0, 1, 0, .cat="系统管理" },
    { "reboot", "重启", "重启系统",            cmd_reboot,      0, 0,   0 },
    { "mount", "挂载", "挂载文件系统",        cmd_mount,       0, 2,   0 },
    { "umount", "卸载", "卸载文件系统",        cmd_umount,      1, 1,   0 },
    { "ifconfig", "网卡", "显示网卡信息",        cmd_ifconfig,    0, 0,   0 },
    { "ping", "连通", "网络连通测试",        cmd_ping,        1, 1,   0 },
    { "netstat", "网络状态", "网络状态",            cmd_netstat,     0, 0,   0 },
    { "nettx", "网卡自检", "网卡发送自检",        cmd_nettx,       0, 0,   0 },
    { "wm", "窗口", "窗口管理器",          cmd_wm,          0, 0,   0 },
    { "desktop", "桌面", "进入桌面模式",        cmd_desktop,     0, 0,   0 },
    { "console", "终端", "返回终端模式",        cmd_console,     0, 0,   0 },
    { "route", "路由", "显示路由表",          cmd_route,       0, 0,   0 },
    { "free", "内存", "显示内存使用",        cmd_free,        0, 0,   0 },
    { "sync", "同步", "同步磁盘缓冲",        cmd_sync,        0, 0,   0 },
    { "ip", "网络地址", "网络地址管理",        cmd_ip,          1, 256, 0 },
    { "ss", "套接字", "套接字状态",          cmd_ss,          0, 0,   0 },
    { "wget", "下载", "下载文件",            cmd_wget,        1, 256, 0 },
    { "curl", "抓取", "抓取URL内容",         cmd_curl,        1, 256, 0 },

    // ========== 硬件信息命令 ==========
    { "lsblk", "列块设备", "列出块设备",          cmd_lsblk,       0, 0, 0, .cat="硬件信息" },
    { "lspci", "列PCI", "列出PCI设备",         cmd_lspci,       0, 0,   0 },
    { "lsusb", "列USB", "列出USB设备",         cmd_lsusb,       0, 0,   0 },
    { "dmesg", "内核日志", "显示内核日志",        cmd_dmesg,       0, 0,   0 },
    { "lscpu", "CPU信息", "显示CPU信息",         cmd_lscpu,       0, 0,   0 },
    { "dmidecode", "硬件信息", "显示硬件信息",        cmd_dmidecode,   0, 0,   0 },
    { "hdparm", "硬盘", "显示硬盘参数",        cmd_hd,          1, 1,   0 },

    // ========== 磁盘/分区命令 ==========
    { "dd", "复制块", "复制数据块",          cmd_dd,          2, 256, 0, .cat="磁盘分区" },
    { "fdisk", "分区", "磁盘分区管理",        cmd_fdisk,       0, 1,   0 },
    { "mkfs", "格式化", "创建文件系统",        cmd_mkfs,        1, 256, 0 },
    { "fstype", "文件系统类型", "显示文件系统类型",    cmd_fstype,      1, 1,   0 },
    { "blkid", "块设备ID", "显示块设备ID",        cmd_blkid,       0, 0,   0 },

    // ========== 软件包管理命令 ==========
    { "apt", "软件包", "软件包管理",          cmd_apt,         0, 256, 0, .cat="软件包" },
    { "dpkg", "安装包", "安装包管理",          cmd_instpkg,     1, 256, 0 },
    { "install", "安装", "安装.aua应用",       cmd_install,     1, 256, 0 },
    { "run", "运行", "直接运行.aua",       cmd_run,         1, 256, 0 },
    { "gui", "图形", "启动图形桌面(服务→桌面)", cmd_gui,        0, 0,   0 },
    { "reload", "刷新桌面", "重新加载 as/桌面.html(等同桌面按F5)", cmd_desktop_reload, 0, 0, 0 },

    // ========== 服务管理命令 ==========
    { "systemctl", "服务", "服务管理",            cmd_systemctl,   1, 256, 0, .cat="服务管理" },
    { "journalctl", "日志", "系统日志",           cmd_journalctl,  0, 0,   0 },
    { "crontab", "定时任务", "定时任务管理",        cmd_crontab,     0, 1,   0 },

    // ========== 用户/权限命令 ==========
    { "man", "手册", "查看手册",            cmd_man,         1, 1, 0, .cat="用户权限" },
    { "which", "位置", "查找命令位置",        cmd_which,       1, 256, 0 },
    { "type", "命令类型", "显示命令类型",        cmd_type,        1, 256, 0 },
    { "env", "环境", "显示环境变量",        cmd_env,         0, 0,   0 },
    { "printenv", "打印环境", "打印环境变量",        cmd_printenv,    0, 256, 0 },
    { "id", "身份", "显示用户身份",        cmd_id,          0, 0,   0 },
    { "groups", "用户组", "显示用户组",          cmd_groups,      0, 0,   0 },
    { "su", "切换用户", "切换用户",            cmd_su,          0, 1,   0 },
    { "sudo", "管理员", "以管理员执行",        cmd_sudo,        1, 256, 0 },
    { "chroot", "切换根", "切换根目录",          cmd_chroot2,     1, 256, 0 },
    { "getfacl", "获取ACL", "获取ACL权限",        cmd_getfacl,     1, 256, 0 },
    { "setfacl", "设置ACL", "设置ACL权限",        cmd_setfacl,     2, 256, 0 },
    { "revoke", "撤销", "撤销文件权限",        cmd_revoke,      1, 1,   0 },

    // ========== 终端/显示命令 ==========
    { "more", "更多", "分页查看(同浏览)",    cmd_pager,       1, 1,   0, .cat="终端显示" },
    { "tput", "终端设置", "终端功能设置",        cmd_tput,        1, 1,   0 },
    { "reset", "重置终端", "重置终端",            cmd_reset,       0, 0,   0 },
    { "tty", "终端名", "显示终端名",          cmd_tty,         0, 0,   0 },
    { "stty", "终端配置", "终端配置",            cmd_stty,        0, 256, 0 },

    // ========== 系统配置命令 ==========
    { "ulimit", "资源限制", "资源限制",            cmd_ulimit,      0, 256, 0, .cat="系统配置" },
    { "getconf", "系统配置", "获取系统配置",        cmd_getconf,     1, 1,   0 },
    { "locale", "区域", "显示区域设置",        cmd_locale,      0, 0,   0 },
    { "lang", "语言", "显示/设置语言",       cmd_lang,        0, 1,   0 },

    // ========== AuraOS专属命令 ==========
    { "cdsys", "进系统", "进入系统文件目录",    cmd_enter_system, 0, 0, 0, .cat="Aura专属" },
    { "cdhw", "进硬件", "进入硬件文件目录",    cmd_enter_hardware, 0, 0, 0 },
    { "cdcmd", "进命令", "进入命令文件目录",    cmd_enter_command, 0, 0, 0 },
    { "cdsoft", "进软件", "进入软件文件目录",    cmd_enter_software, 0, 0, 0 },
    { "cduser", "进用户", "进入用户文件目录",    cmd_enter_user,  0, 0,   0 },
    { "cddesk", "进桌面", "进入桌面目录",        cmd_enter_desktop, 0, 0, 0 },
    { "cddocs", "进文档", "进入文档目录",        cmd_enter_docs,  0, 0,   0 },
    { "cddown", "进下载", "进入下载目录",        cmd_enter_downloads, 0, 0, 0 },
    { "lssys", "看系统", "列出系统文件",        cmd_list_system, 0, 0,   0 },
    { "lshw", "看硬件", "列出硬件",            cmd_list_hardware, 0, 0, 0 },
    { "lsusers", "看用户", "列出用户",            cmd_list_users,  0, 0,   0 },
    { "tasklist", "看任务", "查看任务调度",        cmd_task_list,   0, 0,   0 },
    { "taskadd", "加任务", "添加任务",            cmd_task_add,    2, 2,   0 },
    { "taskdel", "删任务", "删除任务",            cmd_task_del,    1, 1,   0 },
    { "meminfo", "看内存", "查看内存信息",        cmd_mem_info,    0, 0,   0 },
    { "irqinfo", "看中断", "查看中断信息",        cmd_irq_info,    0, 0,   0 },

    // ========== 控制命令 ==========
    { "help", NULL, "显示帮助",            cmd_help,        0, 1, 0, .cat="控制命令" },
    { "history", "历史", "显示历史(-c 清空)",   cmd_history,     0, 2,   0 },
    { "alias", "别名", "设置别名",            cmd_alias,       0, 256, 0 },
    { "source", "执行", "执行脚本(含位置参数)", cmd_source,     1, 256, 0 },
    { "export", "导出", "导出变量",            cmd_export,      0, 256, 0 },
    { "unset", "取消", "取消变量",            cmd_unset,       1, 256, 0 },
    { "set", "设置", "设置选项/变量(-e -u -x -o pipefail)", cmd_set, 0, 256, 0 },
    /* 脚本执行模型补齐 */
    { "true", "真", "恒真(退出码 0)",      cmd_true,        0, 256, 0 },
    { "false", "假", "恒假(退出码 1)",      cmd_false,       0, 256, 0 },
    { ":", NULL, "空操作",              cmd_colon,       0, 256, 0 },
    { "eval", "求值", "拼接参数并执行",      cmd_eval,        1, 256, 0 },
    { "shift", "移位", "左移位置参数",        cmd_shift,       0, 1,   0 },
    { "unalias", "撤销别名", "删除别名(-a 全部)",   cmd_unalias,     1, 256, 0 },
    { "test", "条件", "条件测试",            cmd_test,        1, 8,   0 },
    { "[", NULL, "条件测试(需 ] 收尾)", cmd_test,        1, 9,   0 },
    { "read", "读取", "读一行到变量",        cmd_read,        1, 256, 0 },
    { "command", "直查", "绕过别名执行命令",    cmd_command,     0, 256, 0 },
    /* 控制流关键字 */
    { "break", "跳出", "跳出循环",            cmd_break,       0, 0,   0 },
    { "continue", "继续", "跳过本次循环",        cmd_continue,    0, 0,   0 },
    { "exit", "退出", "退出",                cmd_exit,        0, 1,   0 },
    { "quit", "离开", "离开",                cmd_exit,        0, 1,   0 },
    { "cdup", "返回", "返回上级目录",        cmd_back_dir,    0, 0,   0 },

    // ========== bash 内置命令 ==========
    { "bind", "按键绑定", "登记按键序列(不接readline)", cmd_bind, 0, 256, 0, .cat="bash内置" },
    { "builtin", "内置调用", "直接调用内置命令", cmd_builtin, 1, 256, 0 },
    { "caller", "调用者", "显示函数调用者",   cmd_caller,      0, 1,   0 },
    { "compgen", "补全生成", "生成补全候选",   cmd_compgen,     0, 256, 0 },
    { "complete", "补全设置", "登记补全规格",   cmd_complete,    0, 256, 0 },
    { "compopt", "补全选项", "补全选项开关",   cmd_compopt,     0, 256, 0 },
    { "declare", "变量声明", "声明变量属性",   cmd_declare,     0, 256, 0 },
    { "typeset", "变量类型", "同 declare",    cmd_declare,     0, 256, 0 },
    { "dirs", "目录栈", "显示目录栈",       cmd_dirs,        0, 2,   0 },
    { "disown", "脱离作业", "从作业表移除",   cmd_disown,      0, 256, 0 },
    { "enable", "启用内置", "启用/禁用内置(-n)", cmd_enable,   0, 256, 0 },
    { "exec", "替换执行", "执行并退出当前 shell", cmd_exec,    0, 256, 0 },
    { "fc", "历史编辑", "历史列表(-l)/重执行(-s)", cmd_fc,     0, 256, 0 },
    { "getopts", "选项解析", "解析选项到变量",  cmd_getopts,     2, 256, 0 },
    { "hash", "命令缓存", "命令名记录(-r/-l)", cmd_hash,        0, 256, 0 },
    { "let", "算术命令", "算术求值与赋值",   cmd_let,         1, 256, 0 },
    { "local", "局部变量", "声明函数局部变量",  cmd_local,       1, 256, 0 },
    { "logout", "登出", "退出 shell",      cmd_logout,      0, 0,   0 },
    { "mapfile", "数组读入", "按行读入数组",   cmd_mapfile,     0, 256, 0 },
    { "readarray", "数组读取", "同 mapfile",  cmd_mapfile,     0, 256, 0 },
    { "popd", "弹出目录", "弹出目录栈",       cmd_popd,        0, 2,   0 },
    { "pushd", "压入目录", "压入目录栈并切换",  cmd_pushd,       0, 2,   0 },
    { "printf", "格式化输出", "格式化输出",   cmd_printf,      1, 256, 0 },
    { "readonly", "只读声明", "声明只读变量",   cmd_readonly,    0, 256, 0 },
    { "return", "函数返回", "从函数/脚本返回",  cmd_return,      0, 1,   0 },
    { "shopt", "外壳选项", "外壳选项(-s/-u/-q)", cmd_shopt,     0, 256, 0 },
    { "suspend", "挂起终端", "挂起当前终端(不支持)", cmd_suspend, 0, 0,  0 },
    { "times", "CPU计时", "显示 CPU 时间(占位)", cmd_times,     0, 0,   0 },
    { "trap", "信号陷阱", "设置 EXIT/信号动作", cmd_trap,       0, 256, 0 },
    { "umask", "权限掩码", "显示/设置 umask",  cmd_umask,       0, 1,   0 },
    { ".", "点执行", "同 source",          cmd_source,      1, 256, 0 },

    {NULL, NULL, NULL, NULL, 0, 0, 0}
};

/* Tab 补全 */
static void tab_complete(char *buf, int *pi, int *pcur, int max_len) {
    int i = *pi;
    int cur = *pcur;
    int st = cur;
    while (st > 0 && buf[st - 1] != ' ' && buf[st - 1] != '\t') st--;
    int first = 1;
    for (int k = 0; k < st; k++)
        if (buf[k] != ' ' && buf[k] != '\t') { first = 0; break; }

    char word[256];
    int wn = cur - st;
    if (wn > 255) wn = 255;
    if (wn > 0) memcpy(word, buf + st, (size_t)wn);
    word[wn] = '\0';

    char suffix[32][96];                  /* 需追加到词尾的后缀 */
    int nm = 0;
    if (first) {
        for (int k = 0; cmd_table[k].name && nm < 32; k++) {
            if (strncmp(cmd_table[k].name, word, (size_t)wn) == 0) {
                int L = (int)strlen(cmd_table[k].name);
                snprintf(suffix[nm++], sizeof(suffix[0]), "%s", cmd_table[k].name + (wn <= L ? wn : L));
            }
            if (nm < 32 && cmd_table[k].alias &&
                strncmp(cmd_table[k].alias, word, (size_t)wn) == 0) {
                int L = (int)strlen(cmd_table[k].alias);
                snprintf(suffix[nm++], sizeof(suffix[0]), "%s", cmd_table[k].alias + (wn <= L ? wn : L));
            }
        }
    } else {
        char dir[512], pre[256];
        const char *slash = strrchr(word, '/');
        if (slash) {
            int dl = (int)(slash - word);
            if (dl > 511) dl = 511;
            memcpy(dir, word, (size_t)dl);
            dir[dl] = '\0';
            if (dl == 0) { dir[0] = '/'; dir[1] = '\0'; }
            snprintf(pre, sizeof(pre), "%s", slash + 1);
        } else {
            dir[0] = '.'; dir[1] = '\0';
            snprintf(pre, sizeof(pre), "%s", word);
        }
        char rd[520];
        resolve_copy(dir, rd, sizeof(rd));
        struct dir_items items[128];
        int n = dir_collect(rd, items, 128);
        int pl = (int)strlen(pre);
        for (int k = 0; k < n && nm < 32; k++) {
            if (pl > 0 && strncmp(items[k].name, pre, (size_t)pl) != 0) continue;
            snprintf(suffix[nm++], sizeof(suffix[0]), "%s%s",
                     items[k].name + pl, items[k].is_dir ? "/" : "");
        }
    }
    if (nm == 0) return;
    if (nm == 1) {
        int L = (int)strlen(suffix[0]);
        int ow = disp_cols_n(buf, i);
        int oc = disp_cols_n(buf, cur);
        for (int k = 0; k < L && i < max_len - 1; k++) {
            for (int j = i; j > cur; j--) buf[j] = buf[j - 1];   /* 光标处插入 */
            buf[cur] = suffix[0][k];
            cur++;
            i++;
        }
        buf[i] = '\0';
        *pi = i;
        *pcur = cur;
        line_refresh(buf, i, cur, ow, oc);
        return;
    }
    printf("\n");
    for (int k = 0; k < nm; k++) printf("%s%s  ", word, suffix[k]);
    printf("\n");
    line_refresh(buf, i, cur, 0, 0);   /* 整行重画(超宽自动窗口) */
    kprint_flush();
}

// ==================== 命令查找 ====================

/* 取命令类别 */
static const char *cmd_category_of(const struct cmd_entry *e) {
    const char *c = "未分类";
    if (!e) return c;
    for (const struct cmd_entry *p = cmd_table; p <= e && p->name; p++)
        if (p->cat) c = p->cat;
    return c;
}

static struct cmd_entry *find_cmd(const char *name) {
    if (cmd_disabled_name(name)) return NULL;   /* enable -n 禁用的内置 */
    // 先检查别名
    const char *alias = get_alias(name);
    const char *lookup_name = alias ? alias : name;
    
    for (int i = 0; cmd_table[i].name; i++) {
        if (strcmp(cmd_table[i].name, lookup_name) == 0) {
            return &cmd_table[i];
        }
        if (cmd_table[i].alias && strcmp(cmd_table[i].alias, lookup_name) == 0) {
            return &cmd_table[i];
        }
    }
    
    return NULL;
}

// ==================== 命令解析 ====================

// 词法增强（引号/变量/通配）

/* 词法/展开：段切分、词生成、$ 展开、重定向识别 */

#define WORD_MAX 512

/* 段运算符枚举（前部已定义） */
/* 重定向类型 */
enum { RD_NONE = 0, RD_IN, RD_OUT, RD_APP, RD_DUP, RD_HERESTR, RD_BOTH, RD_HEREDOC };

static int glob_match(const char *pat, const char *name);        /* 下方定义 */
static int expand_glob(const char *arg, char **argv, int argc, int max);
/* 诊断输出到 stderr */
static void err_puts(const char *s);                             /* 定义见执行段 */

/* 按 ; && || | & 切段 */
static char *seg_take(char **pp, int *op, int allow_pipe) {
    char *start = *pp;
    char *q = start;
    int in_s = 0, in_d = 0;
    while (*q) {
        char c = *q;
        if (in_s) { if (c == '\'') in_s = 0; q++; continue; }
        if (in_d) {
            if (c == '\\' && q[1]) { q += 2; continue; }
            if (c == '"') in_d = 0;
            q++; continue;
        }
        if (c == '\\' && q[1]) { q += 2; continue; }
        if (c == '\'') { in_s = 1; q++; continue; }
        if (c == '"')  { in_d = 1; q++; continue; }
        if (c == ';') { *op = SEG_SEQ;  *q = '\0'; *pp = q + 1; return start; }
        if (c == '&' && q[1] == '&') { *op = SEG_AND; *q = '\0'; q[1] = '\0'; *pp = q + 2; return start; }
        if (c == '|' && q[1] == '|') { *op = SEG_OR;  *q = '\0'; q[1] = '\0'; *pp = q + 2; return start; }
        if (c == '|') {
            if (!allow_pipe) { q++; continue; }   /* 单 '|' 留给管道层 */
            *op = SEG_PIPE; *q = '\0'; *pp = q + 1; return start;
        }
        if (c == '&') { *op = SEG_BG;   *q = '\0'; *pp = q + 1; return start; }
        q++;
    }
    *op = SEG_END;
    *pp = q;
    return start;
}
static int seg_is_blank(const char *s) {
    while (*s) { if (*s != ' ' && *s != '\t') return 0; s++; }
    return 1;
}

/* 一次扫描产出多个词 */
struct wordout {
    char  **argv;
    int    *argc;
    int     max;
    char    buf[WORD_MAX];
    int     len;
    int     glob_ok;
    int     has;                       /* 本词存在(空词 "" 也算存在) */
};
static void wo_reset(struct wordout *o) { o->len = 0; o->glob_ok = 0; o->has = 0; }
static void wo_flush(struct wordout *o) {
    if (o->has && *o->argc < o->max) {
        o->buf[o->len] = '\0';
        if (o->glob_ok) *o->argc = expand_glob(o->buf, o->argv, *o->argc, o->max);
        else            o->argv[(*o->argc)++] = cmd_strdup(o->buf);
    }
    wo_reset(o);
}
static void wo_add(struct wordout *o, const char *s, int n, int split) {
    for (int i = 0; i < n; i++) {
        char c = s[i];
        if (split && (c == ' ' || c == '\t' || c == '\n')) { wo_flush(o); continue; }
        if (o->len < WORD_MAX - 1) o->buf[o->len++] = c;
        o->has = 1;
    }
}
static void wo_ch(struct wordout *o, char c, int glob) {
    if (o->len < WORD_MAX - 1) o->buf[o->len++] = c;
    if (glob) o->glob_ok = 1;
    o->has = 1;
}

/* 变量与位置参数 */
static const char *shell_getvar(const char *name) {
    if (!name || !*name) return "";
    if (strcmp(name, "PWD") == 0)   return g_shell.current_dir ? g_shell.current_dir : "";
    if (strcmp(name, "HOME") == 0)  return g_shell.home_dir ? g_shell.home_dir : "";
    if (strcmp(name, "USER") == 0)  return g_shell.user ? g_shell.user : "";
    const char *v = get_env(name);
    if (!v) {                              /* 数组名取元素 0 */
        char k[160];
        snprintf(k, sizeof(k), "%s[0]", name);
        v = get_env(k);
    }
    return v ? v : "";
}
static const char *pos_arg(int i) {
    if (i <= 0) return g_shell.script_name ? g_shell.script_name : "";
    if (i > g_shell.pos_count) return "";
    return g_shell.pos_args[i - 1] ? g_shell.pos_args[i - 1] : "";
}
static int name_len(const char *s) {
    int n = 0;
    while (s[n] && ((s[n] >= 'a' && s[n] <= 'z') || (s[n] >= 'A' && s[n] <= 'Z') ||
                    (s[n] >= '0' && s[n] <= '9') || s[n] == '_')) n++;
    return n;
}

/* ${VAR#pat} / ${VAR%pat} 剥离 */
static const char *strip_prefix(const char *v, const char *pat, int longest) {
    size_t pl = strlen(pat);
    int star = (pl > 0 && pat[pl - 1] == '*');
    if (star) {
        pl--;                                  /* 前缀 + '*' : 取最长匹配 */
        if (pl == 0) return v + strlen(v);
        if (longest) {
            size_t vl = strlen(v); size_t i;
            const char *hit = NULL;
            for (i = 0; i + pl <= vl; i++) if (memcmp(v + i, pat, pl) == 0) hit = v + i + pl;
            return hit ? hit : v;
        }
        if (strncmp(v, pat, pl) == 0) return v + pl;
        return v;
    }
    if (strncmp(v, pat, pl) == 0) return v + pl;
    return v;
}
static int strip_suffix(const char *v, const char *pat, int longest, char *out, int cap) {
    size_t vl = strlen(v), pl = strlen(pat);
    int star = (pl > 0 && pat[0] == '*');
    if (star) {
        pat++; pl--;                           /* '*' + 后缀: 找尾部匹配 */
        size_t cut = vl;
        if (pl == 0) cut = 0;
        else if (vl >= pl && memcmp(v + vl - pl, pat, pl) == 0) cut = vl - pl;
        if (longest) {
            for (size_t i = 0; i + pl <= vl; i++)
                if (memcmp(v + i, pat, pl) == 0) { cut = i; break; }
        }
        if (cut > (size_t)cap - 1) cut = (size_t)cap - 1;
        memcpy(out, v, cut); out[cut] = '\0';
        return (int)cut;
    }
    if (vl >= pl && memcmp(v + vl - pl, pat, pl) == 0) {
        size_t cut = vl - pl;
        if (cut > (size_t)cap - 1) cut = (size_t)cap - 1;
        memcpy(out, v, cut); out[cut] = '\0';
        return (int)cut;
    }
    snprintf(out, cap, "%s", v);
    return (int)strlen(out);
}

/* 算术求值 $((...)) */
static const char *ari_skip(const char *p) { while (*p == ' ' || *p == '\t') p++; return p; }
static long long ari_expr(const char **pp);
static long long ari_expr_inner(const char **pp);   /* 递归内部用: 不重置深度计数 */
/* 括号与一元运算符可无限递归打穿用户栈。扁平长表达式不会累加(每层返回即减),
   只有真正的嵌套/前缀链会累加，所以 64 层足够宽松。 */
#define ARI_MAX_DEPTH 64
static int g_ari_depth = 0;
static int g_ari_overflow = 0;

static long long ari_prim(const char **pp) {
    long long result = 0;
    if (g_ari_depth >= ARI_MAX_DEPTH) {
        if (!g_ari_overflow) {
            g_ari_overflow = 1;
            err_puts("算术: 表达式嵌套过深(>64), 已停止展开\n");
        }
        return 0;                                  /* 不推进 pp，让外层安全收敛 */
    }
    g_ari_depth++;
    const char *p = ari_skip(*pp);
    if (*p == '(') {
        p++;
        result = ari_expr_inner(&p);
        p = ari_skip(p);
        if (*p == ')') p++;
        *pp = p;
    } else if (*p == '-') { p++; *pp = p; result = -ari_prim(pp); }
    else if (*p == '+') { p++; *pp = p; result = ari_prim(pp); }
    else if (*p == '!') { p++; *pp = p; result = ari_prim(pp) ? 0 : 1; }
    else if (*p >= '0' && *p <= '9') {
        long long v = 0;
        if (p[0] == '0' && (p[1] == 'x' || p[1] == 'X')) {
            p += 2;
            while ((*p >= '0' && *p <= '9') || (*p >= 'a' && *p <= 'f') || (*p >= 'A' && *p <= 'F')) {
                int d = (*p <= '9') ? (*p - '0') : (((*p) | 32) - 'a' + 10);
                v = v * 16 + d;
                p++;
            }
        } else {
            while (*p >= '0' && *p <= '9') { v = v * 10 + (*p - '0'); p++; }
        }
        *pp = p;
        result = v;
    } else if ((*p >= 'a' && *p <= 'z') || (*p >= 'A' && *p <= 'Z') || *p == '_') {
        char nm[64]; int n = 0;
        while (((*p >= 'a' && *p <= 'z') || (*p >= 'A' && *p <= 'Z') ||
                (*p >= '0' && *p <= '9') || *p == '_') && n < 63) nm[n++] = *p++;
        nm[n] = '\0';
        *pp = p;
        const char *v = shell_getvar(nm);
        long long r = 0; int neg = 0;
        if (*v == '-') { neg = 1; v++; }
        while (*v >= '0' && *v <= '9') { r = r * 10 + (*v - '0'); v++; }
        result = neg ? -r : r;
    } else {
        *pp = p;
        result = 0;
    }
    g_ari_depth--;
    return result;
}
static long long ari_mul(const char **pp) {
    long long v = ari_prim(pp);
    for (;;) {
        const char *p = ari_skip(*pp);
        char op;
        if (*p == '*' || *p == '/' || *p == '%') op = *p++;
        else break;
        *pp = p;
        long long r = ari_prim(pp);
        if (op == '*') v *= r;
        else if (op == '/') v = r ? (v / r) : 0;
        else v = r ? (v % r) : 0;
    }
    return v;
}
static long long ari_add(const char **pp) {
    long long v = ari_mul(pp);
    for (;;) {
        const char *p = ari_skip(*pp);
        char op;
        if (*p == '+' || *p == '-') op = *p++;
        else break;
        *pp = p;
        long long r = ari_mul(pp);
        v = (op == '+') ? (v + r) : (v - r);
    }
    return v;
}
static long long ari_cmp(const char **pp) {
    long long v = ari_add(pp);
    for (;;) {
        const char *p = ari_skip(*pp);
        int op = 0;
        if (p[0] == '=' && p[1] == '=') { op = 1; p += 2; }
        else if (p[0] == '!' && p[1] == '=') { op = 2; p += 2; }
        else if (p[0] == '<' && p[1] == '=') { op = 3; p += 2; }
        else if (p[0] == '>' && p[1] == '=') { op = 4; p += 2; }
        else if (p[0] == '<') { op = 5; p++; }
        else if (p[0] == '>') { op = 6; p++; }
        else break;
        *pp = p;
        long long r = ari_add(pp);
        if      (op == 1) v = (v == r);
        else if (op == 2) v = (v != r);
        else if (op == 3) v = (v <= r);
        else if (op == 4) v = (v >= r);
        else if (op == 5) v = (v <  r);
        else              v = (v >  r);
    }
    return v;
}
static long long ari_expr_inner(const char **pp) { return ari_cmp(pp); }
/* 顶层入口: 只有这里重置深度计数；ari_prim 里的括号递归走 inner，
   否则每进一层括号就把计数清零，深度保护形同虚设。 */
static long long ari_expr(const char **pp) {
    g_ari_depth = 0;
    g_ari_overflow = 0;
    return ari_expr_inner(pp);
}

/* 64 位整数转字符串 */
static void ll_to_str(long long v, char *out, int cap) {
    char tmp[32];
    int n = 0, neg = 0, o = 0;
    unsigned long long u = (unsigned long long)v;
    if (v < 0) { neg = 1; u = (unsigned long long)(-v); }
    if (u == 0) tmp[n++] = '0';
    while (u && n < 30) { tmp[n++] = (char)('0' + (int)(u % 10)); u /= 10; }
    if (neg && o < cap - 1) out[o++] = '-';
    while (n > 0 && o < cap - 1) out[o++] = tmp[--n];
    out[o] = '\0';
}

/* 命令替换 $(...) */
static char subst_buf[WORD_MAX];
static int  subst_depth = 0;

static int cmd_subst(const char *cmd, char *out, int cap) {
    if (subst_depth > 0 || (sys_pipe_state() & 1)) {
        out[0] = '\0';
        return -1;
    }
    subst_depth++;
    static char tmp[MAX_CMD_LEN];
    snprintf(tmp, sizeof(tmp), "%s", cmd);
    sys_pipe_ctl(1);                       /* 捕获 */
    run_line(tmp);
    int n = sys_pipe_take(out, cap);
    sys_pipe_ctl(0);
    while (n > 0 && (out[n - 1] == '\n' || out[n - 1] == '\r')) out[--n] = '\0';
    subst_depth--;
    return n;
}

/* 求 $ 引用值。NULL = 非法引用 */
static const char *dollar_resolve(const char *p, int *consumed) {
    static char rbuf[WORD_MAX];
    const char *q = p + 1;                     /* 跳过 '$' */
    if (!*q) return NULL;
    if (*q == '?') { *consumed = 2; snprintf(rbuf, sizeof(rbuf), "%d", g_shell.exit_code); return rbuf; }
    if (*q == '$') { *consumed = 2; snprintf(rbuf, sizeof(rbuf), "%u", (unsigned)0); return rbuf; }
    if (*q == '#') { *consumed = 2; snprintf(rbuf, sizeof(rbuf), "%d", g_shell.pos_count); return rbuf; }
    if (*q == '*' || *q == '@') {              /* $* / $@ : 位置参数以空格连接 */
        *consumed = 2;
        rbuf[0] = '\0';
        int off = 0;
        for (int i = 1; i <= g_shell.pos_count; i++) {
            const char *a = pos_arg(i);
            int n = snprintf(rbuf + off, (size_t)(sizeof(rbuf) - off), "%s%s",
                             (i > 1) ? " " : "", a);
            if (n < 0 || off + n >= (int)sizeof(rbuf) - 1) { off = (int)sizeof(rbuf) - 1; break; }
            off += n;
        }
        rbuf[sizeof(rbuf) - 1] = '\0';
        return rbuf;
    }
    if (*q >= '0' && *q <= '9') { *consumed = 2; return pos_arg(*q - '0'); }
    /* 先判算术再判命令替换 */
    if (*q == '(') {
        const char *p2 = q + 1;
        if (*p2 == '(') {
            const char *e = p2 + 1;
            int depth = 1;
            while (*e) {
                if (*e == '(') depth++;
                else if (*e == ')') { depth--; if (depth == 0) break; }
                e++;
            }
            if (!*e) return NULL;
            char expr[256];
            int n = (int)(e - (p2 + 1));
            if (n > 255) n = 255;
            memcpy(expr, p2 + 1, (size_t)n);
            expr[n] = '\0';
            const char *ep = expr;
            long long v = ari_expr(&ep);
            *consumed = (int)(e - p) + 2;          /* 含末尾的 "))" */
            ll_to_str(v, rbuf, sizeof(rbuf));
            return rbuf;
        }
        {
            const char *e = p2;
            int depth = 0, in_s = 0, in_d = 0;
            while (*e) {
                if (in_s) { if (*e == '\'') in_s = 0; e++; continue; }
                if (in_d) { if (*e == '"') in_d = 0; e++; continue; }
                if (*e == '\'') { in_s = 1; e++; continue; }
                if (*e == '"') { in_d = 1; e++; continue; }
                if (*e == '(') depth++;
                else if (*e == ')') { if (depth == 0) break; depth--; }
                e++;
            }
            if (!*e) return NULL;
            static char cbuf[MAX_CMD_LEN];
            int n = (int)(e - p2);
            if (n > MAX_CMD_LEN - 1) n = MAX_CMD_LEN - 1;
            memcpy(cbuf, p2, (size_t)n);
            cbuf[n] = '\0';
            *consumed = (int)(e - p) + 1;
            if (cmd_subst(cbuf, subst_buf, sizeof(subst_buf)) < 0) return "";
            return subst_buf;
        }
    }
    if (*q == '{') {
        const char *e = strchr(q + 1, '}');
        if (!e) return NULL;
        char b[256];
        int n = (int)(e - (q + 1));
        if (n > 255) n = 255;
        memcpy(b, q + 1, (size_t)n); b[n] = '\0';
        *consumed = (int)(e - p) + 1;
        if (b[0] == '#') { const char *v = shell_getvar(b + 1);
                           snprintf(rbuf, sizeof(rbuf), "%d", (int)strlen(v)); return rbuf; }
        int nl = name_len(b);
        if (nl == 0) {
            if (b[0] >= '0' && b[0] <= '9') return pos_arg(b[0] - '0');
            return "";                          /* ${} → 空 */
        }
        char nm[128];
        int cn = (nl < 127) ? nl : 127;
        memcpy(nm, b, (size_t)cn); nm[cn] = '\0';
        const char *v = shell_getvar(nm);
        const char *rest = b + nl;
        if (rest[0] == '[') {                  /* ${name[i]} */
            const char *rb = strchr(rest, ']');
            if (!rb) return "";
            char key[160];
            int kn = (int)(rb - b);
            if (kn > 159) kn = 159;
            memcpy(key, b, (size_t)kn); key[kn] = '\0';
            v = get_env(key);
            if (!v) v = "";
            rest = rb + 1;
            if (!*rest) return v;
        }
        if (!*rest) return v;
        /* 参数展开操作符 */
        int colon = 0;
        char c0;
        const char *w;
        if (rest[0] == ':') { colon = 1; c0 = rest[1]; w = rest + 2; }
        else                { c0 = rest[0]; w = rest + 1; }
        switch (c0) {
            case '-':                                       /* ${V:-w} / ${V-w} */
                if (*v || colon) return v;
                snprintf(rbuf, sizeof(rbuf), "%s", w);
                return rbuf;
            case '=':                                       /* ${V:=w} / ${V=w}: 回写变量 */
                if (*v || colon) return v;
                snprintf(rbuf, sizeof(rbuf), "%s", w);
                set_env(nm, rbuf);
                return rbuf;
            case '+':                                       /* ${V:+w} / ${V+w} */
                if (!*v) return "";
                snprintf(rbuf, sizeof(rbuf), "%s", w);
                return rbuf;
            case '?':                                       /* ${V:?msg}: 未设则报错并终止 */
                if (*v || colon) return v;
                {
                    char m[340];
                    snprintf(m, sizeof(m), "%s: %s\n", nm, *w ? w : "参数未设置或为空");
                    err_puts(m);
                }
                return "";
            case '#':                                       /* ${V#pat} / ${V##pat} */
                if (rest[1] == '#') return strip_prefix(v, rest + 2, 1);
                return strip_prefix(v, rest + 1, 0);
            case '%':                                       /* ${V%pat} / ${V%%pat} */
                if (rest[1] == '%') strip_suffix(v, rest + 2, 1, rbuf, sizeof(rbuf));
                else                strip_suffix(v, rest + 1, 0, rbuf, sizeof(rbuf));
                return rbuf;
            default:
                return v;
        }
    }
    {
        int nl = name_len(q);
        if (nl == 0) return NULL;
        *consumed = 1 + nl;
        char nm[128];
        int cn = (nl < 127) ? nl : 127;
        memcpy(nm, q, (size_t)cn); nm[cn] = '\0';
        return shell_getvar(nm);
    }
}

/* 识别重定向运算符 */
static int lex_redir_op(const char *p, int *type, int *fd, int *dup_to, int *append) {
    const char *q = p;
    int f = 1, dig = 0;
    *dup_to = -1; *append = 0;
    while (q[dig] >= '0' && q[dig] <= '9') dig++;
    if (dig > 0) {
        if (q[dig] != '>' && q[dig] != '<') return 0;    /* 纯数字词, 非重定向 */
        f = 0;
        for (int i = 0; i < dig; i++) f = f * 10 + (q[i] - '0');
        if (f < 0 || f > 2) { *type = RD_NONE; return 0; }   /* 只支持 0/1/2 */
        q += dig;
    } else if (q[0] == '&' && q[1] == '>') {
        f = 1;
    } else if (q[0] != '>' && q[0] != '<') {
        return 0;
    }
    if (q[0] == '&' && q[1] == '>') {                    /* &> / &>> : stdout+stderr 同文件 */
        *type = RD_BOTH; *fd = 1;
        if (q[2] == '>') { *append = 1; return (int)(q - p) + 3; }
        return (int)(q - p) + 2;
    }
    if (q[0] == '<') {
        if (q[1] == '<' && q[2] == '<') { *type = RD_HERESTR; *fd = 0; return (int)(q - p) + 3; }
        if (q[1] == '<') { *type = RD_HEREDOC; *fd = 0;   return (int)(q - p) + 2; }
        if (q[1] == '&') { *type = RD_DUP; *fd = 0;
                           *dup_to = (q[2] >= '0' && q[2] <= '9') ? q[2] - '0' : -1;
                           return (int)(q - p) + 3; }
        *type = RD_IN; *fd = 0; return (int)(q - p) + 1;
    }
    if (q[1] == '&') { *type = RD_DUP; *fd = f;
                       *dup_to = (q[2] >= '0' && q[2] <= '9') ? q[2] - '0' : -1;
                       return (int)(q - p) + 3; }
    if (q[1] == '>') { *type = RD_APP; *fd = f; *append = 1; return (int)(q - p) + 2; }
    *type = RD_OUT; *fd = f; return (int)(q - p) + 1;
}

/* 扫描一个重定向目标。返回长度；空目标返回 -1 */
static int lex_target(char **pp, char *out, int cap) {
    char *p = *pp;
    int oi = 0;
    while (*p && *p != ' ' && *p != '\t' && *p != ';' && *p != '|' && *p != '&') {
        char c = *p;
        if (c == '\'') {
            p++;
            while (*p && *p != '\'') { if (oi < cap - 1) out[oi++] = *p; p++; }
            if (*p == '\'') p++;
        } else if (c == '"') {
            p++;
            while (*p && *p != '"') {
                if (*p == '\\' && (p[1] == '"' || p[1] == '\\')) { if (oi < cap - 1) out[oi++] = p[1]; p += 2; continue; }
                if (*p == '$') {
                    int used = 0; const char *v = dollar_resolve(p, &used);
                    if (v) { for (const char *t = v; *t; t++) if (oi < cap - 1) out[oi++] = *t;
                             p += used; continue; }
                }
                if (oi < cap - 1) out[oi++] = *p;
                p++;
            }
            if (*p == '"') p++;
        } else if (c == '\\') {
            if (p[1]) { if (oi < cap - 1) out[oi++] = p[1]; p += 2; } else p++;
        } else if (c == '$') {
            int used = 0; const char *v = dollar_resolve(p, &used);
            if (v) { for (const char *t = v; *t; t++) if (oi < cap - 1) out[oi++] = *t;
                     p += used; continue; }
            if (oi < cap - 1) out[oi++] = '$';
            p++;
        } else {
            if (oi < cap - 1) out[oi++] = c;
            p++;
        }
    }
    out[oi] = '\0';
    *pp = p;
    return oi;
}

/* 扫描一个普通词 */
static void lex_word(char **pp, struct wordout *o) {
    char *p = *pp;
    while (*p) {
        char c = *p;
        if (c == ' ' || c == '\t') break;
        if (c == ';' || c == '|' || c == '&') break;
        if (c == '<' || c == '>') break;             /* 交给重定向解析 */
        if (c == '\'') {                             /* 单引号字面量 */
            p++;
            int n = 0;
            while (p[n] && p[n] != '\'') n++;
            wo_add(o, p, n, 0);
            if (n == 0) o->has = 1;                  /* 空词存在 */
            p += n;
            if (*p == '\'') p++;
            continue;
        }
        if (c == '"') {                              /* 双引号：$ 展开 */
            p++;
            while (*p && *p != '"') {
                if (*p == '\\' && (p[1] == '"' || p[1] == '\\' || p[1] == '$')) { wo_ch(o, p[1], 0); p += 2; continue; }
                if (*p == '$') {
                    int used = 0; const char *v = dollar_resolve(p, &used);
                    if (v) { wo_add(o, v, (int)strlen(v), 0); p += used; continue; }
                }
                wo_ch(o, *p, 0);
                p++;
            }
            if (*p == '"') p++;
            o->has = 1;                              /* 空词存在 */
            continue;
        }
        if (c == '\\') {                             /* 转义字面量 */
            if (p[1]) { wo_ch(o, p[1], 0); p += 2; } else p++;
            continue;
        }
        if (c == '$') {
            int used = 0; const char *v = dollar_resolve(p, &used);
            if (v) { wo_add(o, v, (int)strlen(v), 1); p += used; continue; }   /* 未加引号 → 可分词 */
            wo_ch(o, '$', 0);
            p++;
            continue;
        }
        if (c == '~' && !o->has) {                   /* 词首 ~ → HOME */
            const char *h = g_shell.home_dir ? g_shell.home_dir : "";
            wo_add(o, h, (int)strlen(h), 0);
            p++;
            continue;
        }
        wo_ch(o, c, (c == '*' || c == '?' || c == '['));
        p++;
    }
    *pp = p;
    wo_flush(o);
}

/* 命令解析：词 + 重定向 */
static int parse_command(char *input, struct command *cmd) {
    cmd->argv = kmalloc(MAX_ARGS * sizeof(char *), GFP_KERNEL);
    if (!cmd->argv) return -1;
    memset(cmd->redirs_buf, 0, sizeof(cmd->redirs_buf));
    cmd->redirs = cmd->redirs_buf;
    cmd->redir_count = 0;
    cmd->exec_mode = 0;
    cmd->argc = 0;
    cmd->name = NULL;

    struct wordout o;
    o.argv = cmd->argv; o.argc = &cmd->argc; o.max = MAX_ARGS - 1;
    wo_reset(&o);

    char *p = input;
    while (*p) {
        while (*p == ' ' || *p == '\t') p++;
        if (!*p) break;

        int rtype = RD_NONE, rfd = 1, dup_to = -1, rapp = 0;
        int rlen = lex_redir_op(p, &rtype, &rfd, &dup_to, &rapp);
        if (rtype != RD_NONE && rlen > 0) {
            p += rlen;
            struct redirect *rd = NULL;
            if (cmd->redir_count < MAX_REDIRECTS)
                rd = &cmd->redirs_buf[cmd->redir_count++];
            if (!rd) { while (*p && *p != ' ' && *p != '\t') p++; continue; }
            rd->type = rtype; rd->fd = rfd; rd->dup_to = dup_to;
            if (rtype == RD_DUP) {
                snprintf(rd->filename_buf, sizeof(rd->filename_buf), "#dup:%d", dup_to);
                rd->filename = rd->filename_buf;
            } else if (rtype == RD_HEREDOC) {
                snprintf(rd->filename_buf, sizeof(rd->filename_buf), "未支持");
                rd->filename = rd->filename_buf;
            } else {
                if (*p == ' ' || *p == '\t') p++;         /* 目标可以是下一个词 */
                char tbuf[512];
                int tl = lex_target(&p, tbuf, sizeof(tbuf));
                if (tl <= 0) { *rd->filename_buf = '\0'; rd->filename = rd->filename_buf; }
                else { snprintf(rd->filename_buf, sizeof(rd->filename_buf), "%s", tbuf);
                       rd->filename = rd->filename_buf; }
                if (rtype == RD_APP) rd->dup_to = 1;      /* 追加标志(复用 dup_to 槽) */
                else if (rtype == RD_BOTH && rapp) rd->dup_to = 1;
            }
            continue;
        }
        lex_word(&p, &o);
    }
    cmd->argv[cmd->argc] = NULL;
    if (cmd->argc > 0) cmd->name = cmd->argv[0];
    return cmd->argc;
}

/* 通配匹配 */
static int glob_match(const char *pat, const char *name) {
    while (*pat) {
        if (*pat == '*') {
            pat++;
            if (!*pat) return 1;
            while (*name) {
                if (glob_match(pat, name)) return 1;
                name++;
            }
            return glob_match(pat, name);
        } else if (*pat == '?') {
            if (!*name) return 0;
            pat++; name++;
        } else if (*pat == '[') {
            /* 字符类 */
            const char *q = pat + 1;
            int neg = 0, hit = 0, closed = 0;
            if (*q == '!' || *q == '^') { neg = 1; q++; }
            char c = *name;
            if (!c) return 0;
            while (*q) {
                if (*q == ']') { closed = 1; break; }
                if (q[1] == '-' && q[2] && q[2] != ']') {
                    if ((unsigned char)c >= (unsigned char)q[0] &&
                        (unsigned char)c <= (unsigned char)q[2]) hit = 1;
                    q += 3;
                } else {
                    if (*q == c) hit = 1;
                    q++;
                }
            }
            if (!closed) {                       /* '[' 未闭合: 当字面量 */
                if (*pat != *name) return 0;
                pat++; name++;
                continue;
            }
            if (hit == neg) return 0;
            pat = q + 1;
            name++;
        } else {
            if (*pat != *name) return 0;
            pat++; name++;
        }
    }
    return *name == '\0';
}

/* 通配展开 */
static int expand_glob(const char *arg, char **argv, int argc, int max) {
    char dir[512], pat[256];
    const char *slash = strrchr(arg, '/');
    if (slash) {
        int dl = (int)(slash - arg);
        if (dl >= (int)sizeof(dir)) dl = (int)sizeof(dir) - 1;
        for (int i = 0; i < dl; i++) dir[i] = arg[i];
        dir[dl] = '\0';
        if (dl == 0) { dir[0] = '/'; dir[1] = '\0'; }
        snprintf(pat, sizeof(pat), "%s", slash + 1);
    } else {
        dir[0] = '.'; dir[1] = '\0';
        snprintf(pat, sizeof(pat), "%s", arg);
    }
    char rd[512];
    resolve_copy(dir, rd, sizeof(rd));
    struct dir_items items[128];
    int n = dir_collect(rd, items, 128);
    int matched = 0;
    for (int i = 0; i < n && argc < max; i++) {
        if (!glob_match(pat, items[i].name)) continue;
        char full[512];
        if (strcmp(dir, ".") == 0) snprintf(full, sizeof(full), "%s", items[i].name);
        else snprintf(full, sizeof(full), "%s/%s", dir, items[i].name);
        argv[argc++] = cmd_strdup(full);
        matched++;
    }
    if (!matched && argc < max) argv[argc++] = cmd_strdup(arg);
    return argc;
}

// ==================== 命令执行 ====================

/* 用户态应用任务化 */
#define TERM_TASK_FAILED  (-1000)

/* 按可用核数选择启动路径 */
static int term_spare_core(void) {
    return (sched_cpu_count() > 1) ? 1 : 0;
}
static int term_run_sync(const char *path, int argc, char **argv) {
    return run_aura_app(path, argc, argv);    /* 同步: 在当前执行流里跑到底 */
}
/* 等任务结束；130 = 已停止 */
static int term_wait_task(unsigned int tid, int quiet) {
    extern int app_task_alive(unsigned int tid);
    extern int app_task_result(unsigned int tid);
    uint64_t t0 = platform_get_time_us();
    int warned = 0;
    while (app_task_alive(tid)) {
        if (sched_task_is_suspended((uint32_t)tid)) {     /* 被 Ctrl+Z 挂起 */
            if (!quiet) printf("\n[%u]+ 已停止\n", tid);
            return 130;
        }
        if (!warned && (platform_get_time_us() - t0) > 3000000ULL) {
            if (!quiet)
                err_puts("提示: 应用 3 秒未完成 —— 可能无可调度核(检查 AP 是否放行)\n");
            warned = 1;
        }
        __asm__ __volatile__("pause");            /* 自旋不抢另一核的流水线 */
    }
    return app_task_result(tid);
}
static int term_run_app_as_task(const char *path, int argc, char **argv, int pri) {
    extern unsigned int run_app_as_task(const char *path, int argc, const char **argv, int pri);
    if (!term_spare_core())                   /* 单核：同步执行 */
        return term_run_sync(path, argc, argv);
    unsigned int tid = run_app_as_task(path, argc, (const char **)argv, pri);
    if (!tid) return TERM_TASK_FAILED;
    int rc = term_wait_task(tid, 0);
    if (rc == 130)                            /* 登记已停止作业 */
        job_add_stopped(tid, path);
    return rc;
}

/* 桌面接管屏幕前摘掉终端钩子(含顶栏左键命中): 不留指向终端代码的回调。 */
static void term_fbcon_hooks_off(void) {
    fbcon_register_shell_hooks(NULL, NULL, NULL, NULL, NULL, NULL);
}
/* 桌面退出后恢复 fbcon 并重注册钩子: 注册即整屏重绘, 屏幕回到命令行。 */
static void term_fbcon_hooks_on(void) {
    extern void shell_draw_decor(void);
    extern void shell_refresh_status(void);
    extern void shell_draw_cursor(int x, int y, uint32_t color);
    extern void shell_clear_cursor(int x, int y);
    extern const char *shell_topbar_hit(void);
    extern void shell_topbar_exec(const char *cmd);
    fbcon_register_shell_hooks(shell_draw_decor, shell_refresh_status,
                               shell_draw_cursor, shell_clear_cursor,
                               shell_topbar_hit, shell_topbar_exec);
}

/* `gui`: 桌面作为调度任务运行(与引导直启同路径); 退出/失败后恢复屏幕与命令行。 */
static int term_gui_launch(void) {
    /* 本进程内的诊断开关：不再直接写内核全局 g_aura_verbose
       （ring3 下那是内核数据页，CPL3 访问即 #PF）。 */
    static int s_aura_verbose = 0;

    printf("图形栈: 加载桌面(引擎2.0 + 光栅化 + 窗口管理)...\n");
    term_fbcon_hooks_off();
    int old_v = s_aura_verbose;
    s_aura_verbose = 1;
    int rc = term_run_app_as_task("run/Aura图形引擎2.0/Aura图形引擎2.0.aua", 0, NULL, 0);  /* 0=桌面档 */
    s_aura_verbose = old_v;
    kapi_gui_keep_services(0);                  /* 桌面退出后恢复常规清理 */
    fbcon_resume();                             /* 桌面挂起过控制台, 必须恢复 */
    term_fbcon_hooks_on();                      /* 重注册会整屏重绘, 回到命令行 */
    shell_decor_mark_dirty();                   /* 桌面把屏幕整个画过了, 装饰必须重画 */
    if (rc == TERM_TASK_FAILED) {
        printf("图形栈: ✗ 桌面启动失败(任务化不可用), 保持命令行\n");
        return -1;
    }
    if (rc == 130) {
        printf("图形栈: 桌面已停止, 回到命令行\n");
        return 130;
    }
    if (rc != 0) {
        printf("图形栈: ✗ 桌面异常退出(rc=%d), 回到命令行\n", rc);
        return -1;
    }
    printf("图形栈: 桌面已退出, 回到命令行\n");
    return 0;
}

static int execute_command_inner(struct command *cmd);   /* 前向声明 */

/* 执行命令（含 IO 重定向） */
/* 应用 IO 重定向 */
static char hs_path_buf[520];                 /* <<< 的临时输入文件 */
static int  hs_active = 0;

static int apply_redirs(struct command *cmd) {
    char in_buf[520], out_buf[520], err_buf[520];
    int out_app = 0, err_app = 0, err_to_out = 0;
    int has_in = 0, has_out = 0, has_err = 0;
    in_buf[0] = out_buf[0] = err_buf[0] = '\0';

    for (int i = 0; i < cmd->redir_count; i++) {
        struct redirect *rd = &cmd->redirs[i];
        if (rd->type == RD_DUP) {                        /* n>&m */
            if (rd->dup_to == 1) err_to_out = 1;         /* 2>&1 / >&1 */
            else if (rd->dup_to == 2) err_to_out = 1;    /* 1>&2 近似处理 */
            continue;
        }
        if (rd->type == RD_HEREDOC) {
            err_puts("错误: 暂不支持 << here-doc(可用 <<< 字符串 或 < 文件)\n");
            return -1;                                   /* 明确报错 */
        }
        if (!rd->filename || !rd->filename[0]) continue;

        if (rd->type == RD_HERESTR) {                    /* <<<word */
            const char *home = tf_home_dir();
            snprintf(hs_path_buf, sizeof(hs_path_buf), "%s/.hd_herestr", home ? home : "");
            sys_unlink(hs_path_buf);                     /* 先删再建 */
            sys_create_file(hs_path_buf);
            int fd = sys_open(hs_path_buf, 0x241, 0644);
            if (fd >= 0) {
                sys_write(fd, rd->filename, (size_t)strlen(rd->filename));
                sys_write(fd, "\n", 1);
                sys_close(fd);
            }
            snprintf(in_buf, sizeof(in_buf), "%s", hs_path_buf);
            has_in = 1; hs_active = 1;
            continue;
        }
        char *rp = resolve_path(rd->filename);
        char tgt[520];
        snprintf(tgt, sizeof(tgt), "%s", rp ? rp : rd->filename);
        if (rd->type == RD_IN) {
            snprintf(in_buf, sizeof(in_buf), "%s", tgt); has_in = 1;
        } else if (rd->type == RD_BOTH) {                 /* &> / &>> */
            snprintf(out_buf, sizeof(out_buf), "%s", tgt); has_out = 1;
            err_to_out = 1; out_app = (rd->dup_to == 1);
        } else {                                          /* RD_OUT / RD_APP */
            int app = (rd->type == RD_APP);
            if (rd->fd == 2) { snprintf(err_buf, sizeof(err_buf), "%s", tgt); has_err = 1; err_app = app; }
            else             { snprintf(out_buf, sizeof(out_buf), "%s", tgt); has_out = 1; out_app = app; }
        }
    }
    if (has_in || has_out || has_err || err_to_out)
        sys_set_user_io2(has_in ? in_buf : NULL, has_out ? out_buf : NULL, out_app,
                         has_err ? err_buf : NULL, err_app, err_to_out);
    return 0;
}

static int execute_command(struct command *cmd) {
    if (!cmd || !cmd->name) return 1;
    int has_redir = (cmd->redir_count > 0);
    if (has_redir && apply_redirs(cmd) != 0) return 2;
    int rc = execute_command_inner(cmd);
    if (has_redir) {
        sys_set_user_io2(NULL, NULL, 0, NULL, 0, 0);      /* 恢复默认(三路) */
        if (hs_active) { sys_unlink(hs_path_buf); hs_active = 0; }
    }
    return rc;
}

static int execute_command_inner(struct command *cmd) {
    if (!cmd || !cmd->name) return 1;

    /* 函数优先于内建与外部命令 */
    {
        int fi = func_index(cmd->name);
        if (fi >= 0) {
            int frc = call_func(fi, cmd->argc, cmd->argv);
            g_shell.exit_code = frc;
            return frc;
        }
    }
    
    /* 外部命令查找 */
    {
        /* 独立命令包已停用 */
        static const char *cmd_dirs[] = { NULL };
        char cpath[160];
        int rc = -1;
        /* 解析顺序：别名 > 函数 > 内建 > 外部 */
        const char *al = get_alias(cmd->name);
        if (al && !strchr(cmd->name, '/')) {
            /* 有别名：走内置表 */
        } else if (strchr(cmd->name, '/')) {
            /* 用户态应用 → 调度任务 */
            if (strncmp(cmd->name, "run/", strlen("run/")) == 0 &&
                strstr(cmd->name, "Aura终端tty.aua") == NULL) {
                rc = term_run_app_as_task(cmd->name, cmd->argc, cmd->argv, 1);   /* 1=应用档 */
                if (rc == TERM_TASK_FAILED)
                    rc = term_run_sync(cmd->name, cmd->argc, cmd->argv);
            } else {
                rc = run_user_app(cmd->name, cmd->argc, cmd->argv);
            }
        } else {
            for (int di = 0; cmd_dirs[di]; di++) {
                snprintf(cpath, sizeof(cpath), "%s/%s.ml", cmd_dirs[di], cmd->name);
                rc = run_user_app(cpath, cmd->argc, cmd->argv);
                if (rc != -1) break;              /* 命中(成功或被终止) */
            }
        }
        if (rc != -1) {
            g_shell.exit_code = rc;      /* 保留真实退出码, 供 $? 使用 */
            return rc;
        }
    }

    struct cmd_entry *entry = find_cmd(cmd->name);
    if (!entry) {
        printf("命令未找到: %s\n", cmd->name);
        printf("输入 'help' 查看可用命令\n");
        return 127;
    }
    
    if (!entry->func) {
        printf("命令 '%s' 尚未实现\n", entry->name);
        return 1;
    }
    
    // 检查参数数量
    if (cmd->argc - 1 < entry->min_args) {
        printf("错误: 命令 '%s' 需要至少 %d 个参数\n", entry->name, entry->min_args);
        return 1;
    }
    /* 补上限检查 */
    if (entry->max_args > 0 && cmd->argc - 1 > entry->max_args) {
        printf("错误: 命令 '%s' 最多接受 %d 个参数\n", entry->name, entry->max_args);
        return 1;
    }
    
    // 执行命令
    int ret = entry->func(cmd->argc, cmd->argv);
    sys_chdir(g_shell.current_dir);   /* 同步目录给内核 */
    g_shell.exit_code = ret;
    
    return ret;
}

// ==================== Shell主循环 ====================

/* 提示符组成(用户/路径)：打印与列宽计算共用同一份逻辑 */
static void prompt_parts(char *user, int ucap, char *dpart, int dcap) {
    /* 用户取自内核 */
    if (sys_get_user(user, ucap) <= 0 || !user[0]) {
        snprintf(user, ucap, "%s", g_shell.user ? g_shell.user : "root");
    }

    /* 提示符：用户名@AuraOS:路径> */
    const char *dir = (g_shell.current_dir && *g_shell.current_dir)
                      ? g_shell.current_dir : "/";
    const char *home = g_shell.home_dir;
    if (home && *home && strcmp(dir, home) == 0) {
        snprintf(dpart, dcap, "-");
    } else {
        /* 路径过长保留末段 */
        snprintf(dpart, dcap, "%s", dir);
        int dl = (int)strlen(dpart);
        if (dl > 48) {
            char tail[64];
            snprintf(tail, sizeof(tail), "...%s", dpart + dl - 45);
            snprintf(dpart, dcap, "%s", tail);
        }
    }
}

/* 提示符显示列宽(不含 ANSI 色彩码)：用户 + '@AuraOS' + ':' + 路径 + '> ' */
static int prompt_cols(void) {
    char user[32], dpart[64];
    prompt_parts(user, (int)sizeof(user), dpart, (int)sizeof(dpart));
    return disp_cols_n(user, (int)strlen(user)) + 1 + 6 + 1
         + disp_cols_n(dpart, (int)strlen(dpart)) + 2;
}

static void print_prompt(void) {
    extern void shell_draw_decor(void);
    extern void shell_refresh_status(void);
    /* 提示符必须从行首开始：输入行折行重排以"提示符所在行"为块首，
       若提示符粘在上一条输出的末尾，重排会把那一行前面的输出一起擦掉。 */
    if (fbcon_get_cursor_x() > 0) printf("\n");
    /* 提示符前夹回底部 */
    input_snap_bottom();
    /* 装饰按需重绘：脏了才整屏重画 */
    if (g_decor_dirty) {
        g_decor_dirty = 0;
        g_scrollbar_dirty = 0;
        shell_draw_decor();
    } else {
        /* 每次提示符前同步滑块 */
        g_scrollbar_dirty = 0;
        shell_draw_scrollbar();
        shell_status_refresh_throttled();
    }

    char uname[32], dpart[64];
    prompt_parts(uname, (int)sizeof(uname), dpart, (int)sizeof(dpart));
    /* 提示符逐字着色 */
    printf("\033[92m%s@\033[0m", uname);
    printf("\033[38;2;255;56;56mA\033[0m");
    printf("\033[38;2;255;140;0mu\033[0m");
    printf("\033[38;2;255;224;0mr\033[0m");
    printf("\033[38;2;56;216;56ma\033[0m");
    printf("\033[38;2;56;128;255mO\033[0m");
    printf("\033[38;2;180;75;255mS\033[0m");
    printf(":%s> ", dpart);
    kprint_flush();
}

/* 启动横幅（彩色，按显示列宽对齐） */
#define BANNER_INNER 60               /* 框内文本区列宽 */

/* 颜色码 */
#define BC_CYAN   "\033[96m"
#define BC_BLUE   "\033[94m"
#define BC_WHITE  "\033[97m"
#define BC_MAG    "\033[95m"
#define BC_PURP   "\033[35m"
#define BC_YELLOW "\033[93m"
#define BC_RED    "\033[91m"
#define BC_GREEN  "\033[92m"
#define BC_GRAY   "\033[90m"
#define BC_RST    "\033[0m"
#define BC_BOLD   "\033[1m"    /* 粗体 */

/* 真彩色 38;2;R;G;B */
#define BQ_QIAN  "\033[38;2;230;232;236m"   /* 乾 银白 */
#define BQ_DUI   "\033[38;2;255;200;50m"    /* 兑 金 */
#define BQ_LI    "\033[38;2;230;50;50m"     /* 离 红 */
#define BQ_ZHEN  "\033[38;2;46;200;70m"     /* 震 绿 */
#define BQ_XUN   "\033[38;2;0;190;190m"     /* 巽 青 */
#define BQ_KAN   "\033[38;2;30;60;180m"     /* 坎 深蓝 */
#define BQ_GEN   "\033[38;2;160;105;50m"    /* 艮 棕褐 */
#define BQ_KUN   "\033[38;2;235;215;50m"    /* 坤 黄 */

/* UTF-8 字符字节数 */
static int utf8_char_len(const char *s) {
    unsigned char c = (unsigned char)s[0];
    if (c < 0x80) return 1;
    if ((c & 0xE0) == 0xC0) return 2;
    if ((c & 0xF0) == 0xE0) return 3;
    if ((c & 0xF8) == 0xF0) return 4;
    return 1;
}
/* 字符显示列宽 */
static int utf8_char_width(const char *s) {
    int n = utf8_char_len(s);
    if (n == 1) return 1;
    const unsigned char *u = (const unsigned char *)s;
    unsigned cp;
    if (n == 2)      cp = ((unsigned)(u[0] & 0x1F) << 6) | (u[1] & 0x3F);
    else if (n == 3) cp = ((unsigned)(u[0] & 0x0F) << 12) |
                          ((unsigned)(u[1] & 0x3F) << 6) | (u[2] & 0x3F);
    else if (n == 4) cp = ((unsigned)(u[0] & 0x07) << 18) |
                          ((unsigned)(u[1] & 0x3F) << 12) |
                          ((unsigned)(u[2] & 0x3F) << 6) | (u[3] & 0x3F);
    else             return 1;
    return (fbcon_char_width(cp) == 2) ? 2 : 1;
}

/* 整串显示列宽 */
static int utf8_disp_width(const char *s) {
    int w = 0;
    for (int i = 0; s[i]; ) {
        w += utf8_char_width(s + i);
        i += utf8_char_len(s + i);
    }
    return w;
}

/* ANSI 转义序列字节数 */
static int banner_ansi_len(const char *s) {
    if ((unsigned char)s[0] != 0x1B) return 0;
    int i = 1;
    if (s[i] == '[') {
        i++;
        while (s[i] && !(s[i] >= '@' && s[i] <= '~')) i++;
        if (s[i]) i++;
    }
    return i;
}

/* 显示列宽（跳过 ANSI 码） */
static int banner_width(const char *s) {
    int w = 0;
    for (int i = 0; s[i]; ) {
        int a = banner_ansi_len(s + i);
        if (a) { i += a; continue; }
        w += utf8_char_width(s + i);
        i += utf8_char_len(s + i);
    }
    return w;
}

/* 输出文本，超过 limit 列停止 */
static int banner_emit(const char *s, int limit) {
    int col = 0;
    for (int i = 0; s[i]; ) {
        int a = banner_ansi_len(s + i);
        if (a) {
            for (int k = 0; k < a; k++) printf("%c", s[i + k]);
            i += a;
            continue;
        }
        int n = utf8_char_len(s + i);
        int w = utf8_char_width(s + i);
        if (col + w > limit) break;
        for (int k = 0; k < n; k++) printf("%c", s[i + k]);
        i += n; col += w;
    }
    return col;
}

static void banner_pad(int n) { while (n-- > 0) printf(" "); }

/* 八卦充当边框线 */
#define BANNER_SIDE  2                                                /* 卦象/竖线占位列宽 */
#define BANNER_WIDTH (BANNER_SIDE + 1 + BANNER_INNER + BANNER_SIDE)   /* 65 */
#define BANNER_SEG_L ((BANNER_WIDTH - BANNER_SIDE * 3 + 1) / 2)       /* 左段 '─' = 30 */
#define BANNER_SEG_R ((BANNER_WIDTH - BANNER_SIDE * 3) / 2)           /* 右段 '─' = 29 */

/* 本行是否用卦象顶替左右竖线(只有正中一行用); 0 = 普通行 */
static const char *g_bn_edge_l = 0;
static const char *g_bn_edge_r = 0;
static void banner_edges(const char *l, const char *r) { g_bn_edge_l = l; g_bn_edge_r = r; }

/* 输出一格卦象 */
static void banner_sym_cell(const char *color, const char *sym) {
    printf("%s", color);
    int w = banner_emit(sym, BANNER_SIDE);
    printf(BC_RST);
    banner_pad(BANNER_SIDE - w);
}

/* 横幅框线：实线 2px，左右取 2 列字形以对齐卦象中线。
   覆盖层 U+FF5C 满 16 行(x=7..8)，见 make_aura_font.py。 */
#define BN_HLINE  "━"       /* U+2501 2px 横线, 1 列 */
#define BN_VLINE  "｜"       /* U+FF5C 全角竖线, 2 列 */
/* 启动横幅框线颜色: 跟随当前框线色(默认深色, 亮背景可读; 无背景图时白) */
static const char *banner_frame_esc(void)
{
    static char buf[32];
    if (g_frame_auto)
        g_frame_rgb = 0x00FFFFFFu;   /* 默认白：开壁纸也不自动变深 */
    snprintf(buf, sizeof(buf), "\033[38;2;%u;%u;%um",
             (unsigned)((g_frame_rgb >> 16) & 0xFFu),
             (unsigned)((g_frame_rgb >> 8) & 0xFFu),
             (unsigned)(g_frame_rgb & 0xFFu));
    return buf;
}

static const char *banner_hline(void) {
    if (fbcon_char_width(0x2501) == 1) return BN_HLINE;
    if (fbcon_char_width(0x2505) == 1) return "┅";
    return BN_HLINE;
}
static const char *banner_vline(void) {
    if (fbcon_char_width(0xFF5C) == 2) return BN_VLINE;
    if (fbcon_char_width(0xFFE4) == 2) return "￤";
    return BN_VLINE;
}

/* 左侧竖线或卦象 */
static void banner_bar(void) {
    if (g_bn_edge_l) { banner_sym_cell(BQ_LI, g_bn_edge_l); banner_pad(1); }
    else             { printf("%s%s" BC_RST, banner_frame_esc(), banner_vline());  banner_pad(1); }
}
/* 右侧竖线或卦象 */
static void banner_bar_end(void) {
    printf(BC_RST);
    if (g_bn_edge_r) { banner_sym_cell(BQ_KAN, g_bn_edge_r); }
    else             { printf("%s%s", banner_frame_esc(), banner_vline()); }
    printf(BC_RST "\n");
}

/* 上/下边框 */
static void banner_box(int top) {
    const char *ln = banner_hline();
    banner_sym_cell(top ? BQ_DUI  : BQ_ZHEN, top ? "☱" : "☳");
    printf("%s", banner_frame_esc());
    for (int i = 0; i < BANNER_SEG_L; i++) printf("%s", ln);
    banner_sym_cell(top ? BQ_QIAN : BQ_KUN,  top ? "☰" : "☷");
    printf("%s", banner_frame_esc());
    for (int i = 0; i < BANNER_SEG_R; i++) printf("%s", ln);
    banner_sym_cell(top ? BQ_XUN  : BQ_GEN,  top ? "☴" : "☶");
    printf("\n");
}

/* 空行 */
static void banner_blank(void) {
    banner_bar();
    banner_pad(BANNER_INNER);
    banner_bar_end();
}

/* 左对齐文本 */
static void banner_text(const char *s) {
    banner_bar();
    int col = banner_emit(s, BANNER_INNER);
    banner_pad(BANNER_INNER - col);
    banner_bar_end();
}

/* 居中文本 */
static void banner_center(const char *s) {
    int total = banner_width(s);
    if (total > BANNER_INNER) total = BANNER_INNER;
    int pad = (BANNER_INNER - total) / 2;
    banner_bar();
    banner_pad(pad);
    int used = banner_emit(s, total);
    banner_pad(BANNER_INNER - pad - used);
    banner_bar_end();
}

/* 管道执行：N 段级联 */
#define MAX_PIPE_SEGS 8
#define PIPE_CAP_LIMIT 65536L          /* 与内核 PIPE_BUF_SIZE 同值 */
static int run_pipeline(char *line) {
    if (seg_is_blank(line)) return g_shell.exit_code;
    char *segs[MAX_PIPE_SEGS];
    int nseg = 0;
    char *p = line;
    while (nseg < MAX_PIPE_SEGS) {
        int op = SEG_END;
        segs[nseg++] = seg_take(&p, &op, 1);
        if (op != SEG_PIPE) break;
        if (nseg == MAX_PIPE_SEGS && !seg_is_blank(p)) {
            printf("提示: 单条管道最多 %d 段, 后面的部分被忽略\n", MAX_PIPE_SEGS);
            break;
        }
    }
    int rc = g_shell.exit_code;
    for (int i = 0; i < nseg; i++) {
        int first = (i == 0), last = (i == nseg - 1);
        if (nseg > 1) {
            if (first) sys_pipe_ctl(1);                 /* 首段: 捕获 */
            else {
                sys_pipe_ctl(4);                        /* 转交: 上段产物 → 本段输入 */
                sys_pipe_ctl(last ? 2 : 3);             /* 末段只喂入; 中间段喂入+捕获 */
            }
        }
        struct command cmd;
        memset(&cmd, 0, sizeof(cmd));
        int argc = parse_command(segs[i], &cmd);
        if (argc <= 0) {
            if (cmd.argv) kfree(cmd.argv);
            if (nseg > 1 && !last) sys_pipe_ctl(0);
            continue;
        }
        rc = execute_command(&cmd);
        for (int k = 0; k < cmd.argc; k++) if (cmd.argv[k]) kfree(cmd.argv[k]);
        kfree(cmd.argv);
        g_shell.exit_code = rc;
        if (nseg > 1 && !last) {
            long cap = sys_pipe_captured();
            if (cap >= PIPE_CAP_LIMIT)                 /* 超出缓冲提示 */
                printf("提示: 管道缓冲上限 %ld 字节, 上段输出 %ld 字节已被截断\n",
                       (long)PIPE_CAP_LIMIT, cap);
        }
        if (g_shell.opt_pipefail && rc != 0) break;    /* set -o pipefail */
    }
    if (nseg > 1) sys_pipe_ctl(0);
    return g_shell.exit_code;
}

/* 命令行执行：顺序/短路/后台 */
static void err_puts(const char *s) { kapi_eputs(s); }

/* 复合命令：if/for/while/case/函数 */

static const char *op_str(int op) {
    switch (op) {
        case SEG_SEQ:  return "; ";
        case SEG_AND:  return " && ";
        case SEG_OR:   return " || ";
        case SEG_PIPE: return " | ";
        case SEG_BG:   return " & ";
        default:       return "";
    }
}
static int kw_is(const char *seg, const char *kw) {
    const char *p = seg;
    while (*p == ' ' || *p == '\t') p++;
    size_t n = strlen(kw);
    if (strncmp(p, kw, n) != 0) return 0;
    return (p[n] == '\0' || p[n] == ' ' || p[n] == '\t');
}
static void kw_rest(const char *seg, const char *kw, char *out, int cap) {
    const char *p = seg;
    while (*p == ' ' || *p == '\t') p++;
    p += strlen(kw);
    while (*p == ' ' || *p == '\t') p++;
    snprintf(out, (size_t)cap, "%s", p);
}
static void acc_cat(char *buf, int cap, const char *s) {
    size_t L = strlen(buf);
    if (L + 1 >= (size_t)cap) return;
    snprintf(buf + L, (size_t)cap - L, "%s", s);
}
static int is_construct(const char *seg) {
    return kw_is(seg, "if") || kw_is(seg, "for") || kw_is(seg, "while") ||
           kw_is(seg, "until") || kw_is(seg, "case");
}
static int func_index(const char *name) {
    for (int i = 0; i < g_shell.func_count; i++)
        if (g_shell.funcs[i].name && strcmp(g_shell.funcs[i].name, name) == 0) return i;
    return -1;
}
/* 调用 shell 函数 */
static int call_func(int fi, int argc, char **argv) {
    if (fi < 0 || fi >= g_shell.func_count) return 1;
    if (g_shell.loop_depth >= 16) { err_puts("函数: 递归过深(>16)\n"); return 1; }
    /* 每层调用各用一份堆缓冲，避免嵌套调用覆盖外层尚未执行的语句 */
    const char *fsrc = g_shell.funcs[fi].body ? g_shell.funcs[fi].body : "";
    size_t fcap = strlen(fsrc) + 1;
    char *fbody = kmalloc(fcap, GFP_KERNEL);
    if (!fbody) { err_puts("函数: 内存不足\n"); return 1; }
    snprintf(fbody, fcap, "%s", fsrc);
    char *save_args[MAX_POS_ARGS];
    int   save_n = g_shell.pos_count;
    char *save0  = g_shell.script_name;
    for (int i = 0; i < MAX_POS_ARGS; i++) save_args[i] = NULL;
    for (int i = 0; i < save_n && i < MAX_POS_ARGS; i++) save_args[i] = g_shell.pos_args[i];
    for (int i = 0; i < MAX_POS_ARGS; i++) g_shell.pos_args[i] = NULL;
    g_shell.pos_count = 0;
    for (int i = 1; i < argc && g_shell.pos_count < MAX_POS_ARGS; i++)
        g_shell.pos_args[g_shell.pos_count++] = cmd_strdup(argv[i]);
    g_shell.script_name = cmd_strdup(g_shell.funcs[fi].name ? g_shell.funcs[fi].name : "");
    g_shell.loop_depth++;
    /* 作用域与调用栈 */
    scope_enter();
    if (g_call_name_top < MAX_CALL_STACK)
        g_call_name[g_call_name_top++] = g_shell.funcs[fi].name;
    int rc = run_line(fbody);
    g_func_return = 0;
    scope_leave();
    if (g_call_name_top > 0) g_call_name_top--;
    g_shell.loop_depth--;
    for (int i = 0; i < g_shell.pos_count; i++) if (g_shell.pos_args[i]) kfree(g_shell.pos_args[i]);
    for (int i = 0; i < MAX_POS_ARGS; i++) g_shell.pos_args[i] = NULL;
    for (int i = 0; i < save_n && i < MAX_POS_ARGS; i++) g_shell.pos_args[i] = save_args[i];
    g_shell.pos_count = save_n;
    if (g_shell.script_name) kfree(g_shell.script_name);
    g_shell.script_name = save0;
    kfree(fbody);
    return rc;
}
static int run_compound(char **segs, int *ops, int n, int *consumed, int exec);
static int run_statements(char **segs, int *ops, int n);

/* if / elif / else / fi */
static int comp_if(char **segs, int *ops, int n, int *consumed, int exec) {
    char *cond = kmalloc(MAX_CMD_LEN, GFP_KERNEL);
    char *body = kmalloc(MAX_CMD_LEN, GFP_KERNEL);
    if (!cond || !body) {
        if (cond) kfree(cond);
        if (body) kfree(body);
        err_puts("if: 内存不足\n");
        *consumed = 1;
        return 1;
    }
    cond[0] = '\0';
    body[0] = '\0';
    kw_rest(segs[0], "if", cond, MAX_CMD_LEN);
    int i = 1, got_then = 0;
    for (; i < n; i++) {
        if (kw_is(segs[i], "then")) { got_then = 1; break; }
        if (kw_is(segs[i], "fi")) break;
        acc_cat(cond, MAX_CMD_LEN, op_str(ops[i - 1]));
        acc_cat(cond, MAX_CMD_LEN, segs[i]);
    }
    if (!got_then) {
        if (exec) err_puts("if: 缺少 then\n");
        *consumed = i;
        kfree(cond); kfree(body);
        return 2;
    }
    int code = exec ? run_line(cond) : 1;
    kw_rest(segs[i], "then", body, MAX_CMD_LEN);
    i++;
    int taken = 0, rc = 0, depth = 0;
    for (; i < n; i++) {
        const char *sg = segs[i];
        if (kw_is(sg, "fi")) { if (depth == 0) break; depth--; }
        else if (is_construct(sg)) depth++;
        else if (depth == 0 && kw_is(sg, "elif")) {
            if (exec && !taken && code == 0) { rc = run_line(body); taken = 1; }
            body[0] = '\0';
            kw_rest(sg, "elif", cond, MAX_CMD_LEN);
            code = exec ? run_line(cond) : 1;
            continue;
        } else if (depth == 0 && kw_is(sg, "else")) {
            if (exec && !taken && code == 0) { rc = run_line(body); taken = 1; }
            body[0] = '\0';
            kw_rest(sg, "else", body, MAX_CMD_LEN);
            continue;
        } else if (depth == 0 && kw_is(sg, "then")) {
            /* elif 之后的 then */
            char t[MAX_CMD_LEN];
            kw_rest(sg, "then", t, (int)sizeof(t));
            if (body[0]) acc_cat(body, MAX_CMD_LEN, op_str(ops[i - 1]));
            acc_cat(body, MAX_CMD_LEN, t);
            continue;
        }
        if (body[0]) acc_cat(body, MAX_CMD_LEN, op_str(ops[i - 1]));
        acc_cat(body, MAX_CMD_LEN, sg);
    }
    if (exec && !taken) rc = run_line(body);
    *consumed = (i < n) ? (i + 1) : n;
    kfree(cond); kfree(body);
    return rc;
}

/* for ... in ... do ... done */
static int comp_for(char **segs, int *ops, int n, int *consumed, int exec) {
    char spec[MAX_CMD_LEN], words[MAX_CMD_LEN];
    char *body = kmalloc(MAX_CMD_LEN, GFP_KERNEL);
    if (!body) { err_puts("for: 内存不足\n"); *consumed = 1; return 1; }
    body[0] = '\0';
    kw_rest(segs[0], "for", spec, (int)sizeof(spec));
    char *p = spec, var[64];
    int vn = 0;
    while (*p == ' ' || *p == '\t') p++;
    while (*p && *p != ' ' && *p != '\t' && vn < 63) var[vn++] = *p++;
    var[vn] = '\0';
    while (*p == ' ' || *p == '\t') p++;
    words[0] = '\0';
    if (strncmp(p, "in", 2) == 0 && (p[2] == '\0' || p[2] == ' ' || p[2] == '\t')) {
        snprintf(words, sizeof(words), "%s", p + 2);
    } else {
        int off = 0;
        for (int k = 1; k <= g_shell.pos_count; k++) {
            int m = snprintf(words + off, sizeof(words) - (size_t)off, "%s%s",
                             (k > 1) ? " " : "", pos_arg(k));
            if (m < 0 || off + m >= (int)sizeof(words) - 1) break;
            off += m;
        }
    }
    int i = 1;
    for (; i < n; i++) {
        if (kw_is(segs[i], "do")) break;
        acc_cat(words, (int)sizeof(words), " ");
        acc_cat(words, (int)sizeof(words), segs[i]);
    }
    if (i >= n) { if (exec) err_puts("for: 缺少 do\n"); *consumed = i; kfree(body); return 2; }
    kw_rest(segs[i], "do", body, MAX_CMD_LEN);
    i++;
    int depth = 0;
    for (; i < n; i++) {
        if (kw_is(segs[i], "done")) { if (depth == 0) break; depth--; }
        else if (is_construct(segs[i])) depth++;
        if (body[0]) acc_cat(body, MAX_CMD_LEN, op_str(ops[i - 1]));
        acc_cat(body, MAX_CMD_LEN, segs[i]);
    }
    /* 词表走词法展开 */
    int rc = 0;
    if (exec) {
        struct command wc;
        memset(&wc, 0, sizeof(wc));
        int wargc = parse_command(words, &wc);
        const char *oldv = get_env(var);
        char saved[256];
        snprintf(saved, sizeof(saved), "%s", oldv ? oldv : "");
        g_loop_depth++;
        for (int k = 0; k < wargc; k++) {
            set_env(var, wc.argv[k] ? wc.argv[k] : "");
            rc = run_line(body);
            if (g_func_return) break;
            if (g_shell.loop_continue > 0) {
                g_shell.loop_continue--;
                if (g_shell.loop_continue > 0) break;   /* 剩余层数交给外层 */
                continue;
            }
            if (g_shell.loop_break > 0) {
                g_shell.loop_break--;
                break;
            }
            if (g_shell.opt_errexit && rc != 0) break;
        }
        g_loop_depth--;
        set_env(var, saved);
        for (int k = 0; k < wc.argc; k++) if (wc.argv[k]) kfree(wc.argv[k]);
        if (wc.argv) kfree(wc.argv);
        if (wargc <= 0) {                       /* 无词可遍历 */
            rc = 0;
        }
    }
    *consumed = (i < n) ? (i + 1) : n;
    g_shell.exit_code = rc;
    kfree(body);
    return rc;
}

/* while / until */
static int comp_while(char **segs, int *ops, int n, int *consumed, int exec) {
    int is_until = kw_is(segs[0], "until");
    char *cond = kmalloc(MAX_CMD_LEN, GFP_KERNEL);
    char *body = kmalloc(MAX_CMD_LEN, GFP_KERNEL);
    if (!cond || !body) {
        if (cond) kfree(cond);
        if (body) kfree(body);
        err_puts("while: 内存不足\n");
        *consumed = 1;
        return 1;
    }
    cond[0] = '\0';
    body[0] = '\0';
    kw_rest(segs[0], is_until ? "until" : "while", cond, MAX_CMD_LEN);
    int i = 1, got_do = 0;
    for (; i < n; i++) {
        if (kw_is(segs[i], "do")) { got_do = 1; break; }
        acc_cat(cond, MAX_CMD_LEN, op_str(ops[i - 1]));
        acc_cat(cond, MAX_CMD_LEN, segs[i]);
    }
    if (!got_do) {
        if (exec) err_puts("while: 缺少 do\n");
        *consumed = i;
        kfree(cond); kfree(body);
        return 2;
    }
    kw_rest(segs[i], "do", body, MAX_CMD_LEN);
    i++;
    int depth = 0;
    for (; i < n; i++) {
        if (kw_is(segs[i], "done")) { if (depth == 0) break; depth--; }
        else if (is_construct(segs[i])) depth++;
        if (body[0]) acc_cat(body, MAX_CMD_LEN, op_str(ops[i - 1]));
        acc_cat(body, MAX_CMD_LEN, segs[i]);
    }
    int rc = 0, guard = 0;
    if (exec) {
        g_loop_depth++;
        for (;;) {
            int c = run_line(cond);
            int go = is_until ? (c != 0) : (c == 0);
            if (!go) break;
            rc = run_line(body);
            if (g_func_return) break;               /* 函数体内 return: 立即退出循环 */
            if (g_shell.loop_continue > 0) {
                g_shell.loop_continue--;
                if (g_shell.loop_continue > 0) break;   /* 剩余层数交给外层 */
                continue;
            }
            if (g_shell.loop_break > 0) {
                g_shell.loop_break--;
                break;
            }
            if (g_shell.opt_errexit && rc != 0) break;
            /* 无限循环保护 */
            if (++guard == 100000) {
                err_puts("循环已执行 10 万次 —— 若无 break 请检查条件(继续中)\n");
                guard = 0;
            }
        }
        g_loop_depth--;
    }
    *consumed = (i < n) ? (i + 1) : n;
    g_shell.exit_code = rc;
    kfree(cond); kfree(body);
    return rc;
}

/* 在 case 语句里定位独立成词的关键字 in */
static const char *case_find_in(const char *s) {
    for (const char *p = s; *p; p++) {
        if (p[0] != 'i' || p[1] != 'n') continue;
        if (p != s && p[-1] != ' ' && p[-1] != '\t') continue;
        if (p[2] != '\0' && p[2] != ' ' && p[2] != '\t') continue;
        return p;
    }
    return NULL;
}

/* case ... esac */
static int comp_case(char **segs, int *ops, int n, int *consumed, int exec) {
    (void)ops;
    char *spec = kmalloc(MAX_CMD_LEN, GFP_KERNEL);
    if (!spec) { err_puts("case: 内存不足\n"); *consumed = 1; return 1; }
    kw_rest(segs[0], "case", spec, MAX_CMD_LEN);
    /* 取被测词 */
    char word[MAX_CMD_LEN];
    word[0] = '\0';
    char *inp = NULL;
    {
        /* 查找关键字 in(必须独立成词, 不能命中 index/info 里面的 in) */
        const char *p = spec;
        while (*p == ' ' || *p == '\t') p++;
        const char *q = case_find_in(p);
        if (!q) q = p + strlen(p);
        int wn = (int)(q - p);
        if (wn > (int)sizeof(word) - 1) wn = (int)sizeof(word) - 1;
        memcpy(word, p, (size_t)wn);
        word[wn] = '\0';
        /* 去尾空白 */
        int L = (int)strlen(word);
        while (L > 0 && (word[L - 1] == ' ' || word[L - 1] == '\t')) word[--L] = '\0';
        if (*q) inp = (char *)q + 2;
    }
    (void)inp;
    /* 收集分支文本 */
    char *all = kmalloc(MAX_CMD_LEN, GFP_KERNEL);
    if (!all) { err_puts("case: 内存不足\n"); *consumed = 1; kfree(spec); return 1; }
    all[0] = '\0';
    {
        int i = 1;
        /* 先取 in 之后的文本 */
        char *rest = spec;
        { /* 定位 in 之后的文本(同样要求独立成词) */
            const char *q = spec;
            while (*q == ' ' || *q == '\t') q++;
            q = case_find_in(q);
            if (q) rest = (char *)q + 2;
        }
        acc_cat(all, MAX_CMD_LEN, rest);
        for (; i < n; i++) {
            if (kw_is(segs[i], "esac")) break;
            if (all[0]) acc_cat(all, MAX_CMD_LEN, "; ");
            acc_cat(all, MAX_CMD_LEN, segs[i]);
        }
        *consumed = (i < n) ? (i + 1) : n;
    }
    /* 词展开与逐分支匹配(跳过模式只求跨度, 不执行) */
    int rc = 0;
    if (exec) {
        char exp_word[512];
        {
            struct command wc;
            memset(&wc, 0, sizeof(wc));
            int wargc = parse_command(word, &wc);
            snprintf(exp_word, sizeof(exp_word), "%s", (wargc > 0 && wc.argv[0]) ? wc.argv[0] : word);
            for (int k = 0; k < wc.argc; k++) if (wc.argv[k]) kfree(wc.argv[k]);
            if (wc.argv) kfree(wc.argv);
        }
        /* 逐分支匹配 */
        int matched = 0;
        char *p = all;
        while (*p && !matched) {
            while (*p == ' ' || *p == '\t' || *p == ';') p++;
            if (!*p) break;
            char *rp = strchr(p, ')');
            if (!rp) {
                err_puts("case: 缺少 ')' 分支符\n");
                rc = 2;
                break;
            }
            char pat[256];
            int pn = (int)(rp - p);
            if (pn > 255) pn = 255;
            memcpy(pat, p, (size_t)pn);
            pat[pn] = '\0';
            trim_whitespace(pat);
            char *bodystart = rp + 1;
            char *next = strstr(bodystart, ";;");
            char bodysave;
            if (next) { bodysave = next[0]; next[0] = '\0'; }
            else bodysave = 0;
            int hit = 0;
            if (strcmp(pat, "*") == 0) hit = 1;
            else {
                /* 多模式匹配 */
                char *t = pat;
                while (*t && !hit) {
                    char *bar = strchr(t, '|');
                    if (bar) *bar = '\0';
                    if (glob_match(t, exp_word)) hit = 1;
                    if (!bar) break;
                    t = bar + 1;
                }
            }
            if (hit) {
                matched = 1;
                rc = run_line(bodystart);
            }
            if (next) { next[0] = bodysave; p = next + 2; }
            else break;
        }
    }
    g_shell.exit_code = rc;
    kfree(spec);
    kfree(all);
    return rc;
}

/* 分派复合命令 */
static int run_compound(char **segs, int *ops, int n, int *consumed, int exec) {
    *consumed = 1;
    if (kw_is(segs[0], "if"))    return comp_if(segs, ops, n, consumed, exec);
    if (kw_is(segs[0], "for"))   return comp_for(segs, ops, n, consumed, exec);
    if (kw_is(segs[0], "while")) return comp_while(segs, ops, n, consumed, exec);
    if (kw_is(segs[0], "until")) return comp_while(segs, ops, n, consumed, exec);
    if (kw_is(segs[0], "case"))  return comp_case(segs, ops, n, consumed, exec);
    return 0;
}

/* 函数定义 name() { ... } */
static int try_func_def(char **segs, int *ops, int n, int *consumed, int exec) {
    const char *s0 = segs[0];
    const char *p = s0;
    while (*p == ' ' || *p == '\t') p++;
    if (!((*p >= 'a' && *p <= 'z') || (*p >= 'A' && *p <= 'Z') || *p == '_')) return 0;
    const char *nm = p;
    while ((*p >= 'a' && *p <= 'z') || (*p >= 'A' && *p <= 'Z') ||
           (*p >= '0' && *p <= '9') || *p == '_') p++;
    int nlen = (int)(p - nm);
    while (*p == ' ' || *p == '\t') p++;
    if (p[0] != '(' || p[1] != ')') return 0;
    p += 2;
    while (*p == ' ' || *p == '\t') p++;
    if (*p != '{') return 0;
    char name[64];
    if (nlen > 63) nlen = 63;
    memcpy(name, nm, (size_t)nlen);
    name[nlen] = '\0';
    /* 收集函数体 */
    static char body[MAX_CMD_LEN];
    body[0] = '\0';
    {
        const char *b = p + 1;
        while (*b == ' ' || *b == '\t') b++;
        acc_cat(body, (int)sizeof(body), b);
    }
    int i = 1, depth = 0, closed = 0;
    for (; i < n; i++) {
        if (kw_is(segs[i], "}")) { if (depth == 0) { closed = 1; break; } depth--; }
        else if (segs[i][0] == '{') depth++;
        else if (is_construct(segs[i])) depth++;
        if (body[0]) acc_cat(body, (int)sizeof(body), op_str(ops[i - 1]));
        acc_cat(body, (int)sizeof(body), segs[i]);
    }
    if (!closed) { if (exec) err_puts("函数定义: 缺少 }\n"); *consumed = i; return 2; }
    if (!exec) { *consumed = i + 1; return 0; }   /* 跳过模式: 只求跨度, 不注册 */
    int fi = func_index(name);
    if (fi < 0) {
        if (g_shell.func_count >= MAX_FUNCS) { err_puts("函数表已满\n"); *consumed = i + 1; return 1; }
        fi = g_shell.func_count++;
        g_shell.funcs[fi].name = cmd_strdup(name);
        g_shell.funcs[fi].body = NULL;
    } else if (g_shell.funcs[fi].body) {
        kfree(g_shell.funcs[fi].body);
    }
    g_shell.funcs[fi].body = cmd_strdup(body);
    *consumed = i + 1;
    return 0;
}

/* 逐个语句执行 */
static int run_statements(char **segs, int *ops, int n) {
    int i = 0, code = g_shell.exit_code, run_next = 1;
    while (i < n) {
        int used = 1;
        if (seg_is_blank(segs[i])) {
            /* 空段: 无事 */
        } else if (!run_next) {
            /* 短路跳过: 复合命令/函数定义必须整体跳过, 不能只跳一段 */
            int skip = 1;
            if (is_construct(segs[i]))
                run_compound(segs + i, ops + i, n - i, &skip, 0);
            else
                try_func_def(segs + i, ops + i, n - i, &skip, 0);
            used = skip;
        } else if (is_construct(segs[i])) {
            code = run_compound(segs + i, ops + i, n - i, &used, 1);
        } else if (try_func_def(segs + i, ops + i, n - i, &used, 1)) {
            code = 0;
        } else if (ops[i] == SEG_BG) {
            launch_background(segs[i]);
            code = 0;
        } else {
            if (g_shell.opt_xtrace) printf("+ %s\n", segs[i]);
            code = run_pipeline(segs[i]);
        }
        g_shell.exit_code = code;
        if (g_func_return) break;                  /* return: 停止本层语句 */
        if (g_shell.loop_break > 0 || g_shell.loop_continue > 0) break;
        if (g_shell.opt_errexit && code != 0) return code;
        if (used < 1) used = 1;
        if (i + used > n) used = n - i;
        int op = ops[i + used - 1];
        if (op == SEG_END) break;
        if (op == SEG_AND)     run_next = (code == 0);
        else if (op == SEG_OR) run_next = (code != 0);
        else                   run_next = 1;
        i += used;
    }
    return code;
}

static int run_line(char *line) {
    if (g_loop_depth == 0) {                   /* 循环外的 break/continue 不残留 */
        g_shell.loop_break = 0;
        g_shell.loop_continue = 0;
    }
    char *segs[64];
    int   ops[64];
    int   n = 0;
    char *p = line;
    while (n < 63) {
        int op = SEG_END;
        segs[n] = seg_take(&p, &op, 0);      /* 单 '|' 留给 run_pipeline */
        ops[n] = op;
        n++;
        if (op == SEG_END) break;
    }
    if (p && *p)                              /* 段数用尽还有剩余: 别静默丢掉 */
        err_puts("提示: 单行命令段数超过 63, 后面的部分被忽略\n");
    /* 检查 && / || 两侧非空 */
    for (int i = 0; i < n; i++) {
        int empty = seg_is_blank(segs[i]);
        int prev = (i > 0) ? ops[i - 1] : SEG_SEQ;
        char msg[128];
        if (empty && (prev == SEG_AND || prev == SEG_OR)) {
            snprintf(msg, sizeof(msg), "语法错误: '%s' 右侧缺少命令\n", prev == SEG_AND ? "&&" : "||");
            err_puts(msg);
            g_shell.exit_code = 2;
            return 2;
        }
        if (empty && (ops[i] == SEG_AND || ops[i] == SEG_OR)) {
            snprintf(msg, sizeof(msg), "语法错误: '%s' 左侧缺少命令\n", ops[i] == SEG_AND ? "&&" : "||");
            err_puts(msg);
            g_shell.exit_code = 2;
            return 2;
        }
    }
    /* 执行语句序列 */
    int rc = run_statements(segs, ops, n);
    hd_cleanup();                          /* 删除临时文件 */
    return rc;
}

/* 定时任务到期检查 */
/* 严格解析定时任务的时间字段。
   返回 -2 = 语法/范围错误，-1 = 通配 '*'，>=0 = 数值。
   为什么不用 simple_atoi："12abc" 会被它当成 12、"99" 也照收，
   于是写错的时间字段永远不会匹配，却没有任何提示 —— 属于假成功。 */
static int cron_field(const char *s, int lo, int hi) {
    if (!s || !*s) return -2;
    if (s[0] == '*' && s[1] == '\0') return -1;
    int v = 0;
    for (const char *p = s; *p; p++) {
        if (*p < '0' || *p > '9') return -2;     /* 只认纯数字 */
        v = v * 10 + (*p - '0');
        if (v > 9999) return -2;                  /* 防溢出 */
    }
    if (v < lo || v > hi) return -2;              /* 超范围 */
    return v;
}

static void cron_tick(void) {
    static int last_key = -1;
    int hh = 0, mm = 0, ss = 0;
    time_get_now(&hh, &mm, &ss);
    int key = hh * 60 + mm;
    if (key == last_key) return;
    last_key = key;

    const char *home = tf_home_dir();
    char path[192];
    snprintf(path, sizeof(path), "%s/定时任务", (home && *home) ? home : "");
    int fd = sys_open(path, 0, 0);
    if (fd < 0) return;
    static char cbuf[2048];
    long n = sys_read(fd, cbuf, sizeof(cbuf) - 1);
    sys_close(fd);
    if (n <= 0) return;
    cbuf[n] = '\0';

    char *p = cbuf;
    while (*p) {
        char *nl = p;
        while (*nl && *nl != '\n') nl++;
        int last = (*nl == '\0');
        *nl = '\0';
        char *l = p;
        while (*l == ' ' || *l == '\t') l++;
        if (*l && *l != '#') {
            char *f1 = l;
            while (*f1 && *f1 != ' ' && *f1 != '\t') f1++;
            if (*f1) {
                *f1++ = '\0';
                while (*f1 == ' ' || *f1 == '\t') f1++;
                char *f2 = f1;
                while (*f2 && *f2 != ' ' && *f2 != '\t') f2++;
                if (*f2) {
                    *f2++ = '\0';
                    while (*f2 == ' ' || *f2 == '\t') f2++;
                    /* 原实现用 simple_atoi 解析时间字段：
                       "12abc" 被当成 12、"99" 也被接受（永不匹配却不报错）、
                       字段为 "-3" 时会得到负数。逐字段严格校验并给出诊断，
                       避免"定时任务写了但永远不执行"这种无从排查的静默失败。 */
                    int fmin = cron_field(l,  0, 59);
                    int fhr  = cron_field(f1, 0, 23);
                    if (fmin == -2 || fhr == -2) {
                        printf("[定时任务] 时间字段非法(应为 分0-59 时0-23 或 *): %s %s\n",
                               l, f1);
                    } else if ((fmin < 0 || fmin == mm) &&
                               (fhr  < 0 || fhr  == hh) && *f2) {
                        printf("[定时任务] %d:%d 执行: %s\n", hh, mm, f2);
                        run_line(f2);
                    }
                }
            }
        }
        if (last) break;
        p = nl + 1;
    }
}

/* 历史条目解析（1 起） */
static int hist_at(const char *s) {
    int idx = -1;
    if (*s == '!') idx = g_shell.history_count;
    else if (*s == '-') { int n = simple_atoi(s + 1); if (n > 0) idx = g_shell.history_count - n + 1; }
    else if (*s >= '0' && *s <= '9') idx = simple_atoi(s);
    else {
        int pl = (int)strlen(s);
        for (int i = g_shell.history_count - 1; i >= 0; i--)
            if (g_shell.history[i] && strncmp(g_shell.history[i], s, (size_t)pl) == 0) {
                idx = i + 1;
                break;
            }
    }
    return (idx >= 1 && idx <= g_shell.history_count) ? idx : -1;
}
/* 整行历史展开；返回是否改动 */
static int history_expand_line(char *line, int cap) {
    if (!g_hist_expand) return 0;
    static char out[MAX_CMD_LEN];
    int on = 0, changed = 0;
    for (int k = 0; line[k] && on < cap - 1; ) {
        if (line[k] == '\\' && line[k + 1] == '!') { out[on++] = '!'; k += 2; continue; }
        if (line[k] == '!' && line[k + 1]) {
            const char *s = line + k + 1;
            int span = 0;
            if (s[0] == '!') span = 1;
            else if (s[0] == '-') { span = 1; while (s[span] >= '0' && s[span] <= '9') span++; }
            else if (s[0] >= '0' && s[0] <= '9') { while (s[span] >= '0' && s[span] <= '9') span++; }
            else if ((s[0] >= 'a' && s[0] <= 'z') || (s[0] >= 'A' && s[0] <= 'Z') || s[0] == '_') {
                while ((s[span] >= 'a' && s[span] <= 'z') || (s[span] >= 'A' && s[span] <= 'Z') ||
                       (s[span] >= '0' && s[span] <= '9') || s[span] == '_') span++;
            }
            if (span > 0) {
                char key[64];
                int kn = (span < 63) ? span : 63;
                memcpy(key, s, (size_t)kn);
                key[kn] = '\0';
                int idx = hist_at(key);
                if (idx >= 0) {
                    const char *h = g_shell.history[idx - 1];
                    for (int j = 0; h[j] && on < cap - 1; j++) out[on++] = h[j];
                    k += 1 + span;
                    changed = 1;
                    continue;
                }
            }
        }
        out[on++] = line[k++];
    }
    out[on] = '\0';
    if (changed) snprintf(line, (size_t)cap, "%s", out);
    return changed;
}

void shell_run(void) {
    char input[MAX_CMD_LEN];
    
    // 初始化
    init_shell_paths();
    
    /* 启动横幅：正文区只有整屏 1/3 宽，列数不足 65 时雕花框会折行散架，
       窄屏改用简洁横幅(同一份信息，保证可读)。 */
    if (fbcon_get_cols() < BANNER_WIDTH) {
        printf("\n  AuraOS 终端 v" TERM_VERSION "\n");
        printf("  输入 'help' 查看可用命令\n\n");
    } else {
    banner_box(1);
    banner_blank();
    /* 图标行 */
    banner_center(BC_WHITE "✨" BC_RST "   "
                  BC_YELLOW "✦" BC_RST "   " BC_YELLOW "⚡" BC_RST "   "
                  BC_CYAN "☀" BC_RST "   " BC_RED "◉" BC_RST "   "
                  BC_CYAN "☀" BC_RST "   " BC_YELLOW "⚡" BC_RST "   "
                  BC_YELLOW "✦" BC_RST);
    banner_blank();
    banner_center(BC_CYAN  " ███  █   █ ████   ███      ███   ████" BC_RST);
    banner_center(BC_BLUE  "█   █ █   █ █   █ █   █    █   █ █    " BC_RST);
    /* 正中行嵌入太极图 */
    banner_center(BC_WHITE "█████ █   █ ████  █████    █   █  ███ " BC_RST);
    banner_center(BC_MAG   "█   █ █   █ █  █  █   █    █   █     █" BC_RST);
    banner_edges("☲", "☵");                  /* 正中一行: 离/坎顶替左右竖线 */
    banner_center(BC_PURP  "█   █  ███  █   █ █   █     ███  ████ " BC_RST);
    banner_edges(0, 0);
    banner_blank();
    banner_center(BC_GRAY "混沌初开 · 万物有灵     Aura终端 · shell" BC_RST);
    banner_blank();
    banner_text(BC_GREEN "输入 'help'" BC_RST "      查看可用命令列表(help <序号> 看某类)");
    banner_text(BC_GREEN "输入 'theme'" BC_RST "     切换显示颜色");
    banner_text(BC_GREEN "输入 'status'" BC_RST "    查看系统运行状态");
    banner_blank();
    banner_blank();              /* 底边留一行 */
    banner_box(0);
    printf("\n");
    }
    
    while (g_shell.interactive) {
        print_prompt();
        input_line_begin(1);           /* 锁存输入块起点(折行重排用) */

        /* 历史游标归位 */
        g_shell.history_pos = g_shell.history_count;

        /* 清空输入缓冲 */
        input[0] = '\0';
        int gl_rc = kbd_getline(input, sizeof(input));
        if (gl_rc == -2) {                 /* Ctrl+C 放弃本行 */
            printf("^C\n");
            continue;
        }
        if (gl_rc < 0) {
            break;
        }
        
        // 去除换行符
        input[strcspn(input, "\n")] = '\0';
        
        // 去除首尾空格
        trim_whitespace(input);
        
        // 空命令
        if (!*input) continue;

        /* 历史展开：!! / !n / !-n / !前缀(行内任意位置) */
        if (history_expand_line(input, (int)sizeof(input))) {
            tty_out(input);
            tty_out("\n");
        }
        
        /* 多行结构续行 */
        while (needs_more_input(input) && strlen(input) < MAX_CMD_LEN - 8) {
            char more[MAX_CMD_LEN];
            printf("> ");
            kprint_flush();
            input_line_begin(2);       /* 续行提示符: 折行重排时按此重打 */
            more[0] = '\0';
            int mr = kbd_getline(more, sizeof(more));
            if (mr == -2) { input[0] = '\0'; printf("^C\n"); break; }   /* 续行中可中断 */
            if (mr < 0) break;
            more[strcspn(more, "\n")] = '\0';
            trim_whitespace(more);
            if (!*more) break;
            join_line(input, more, MAX_CMD_LEN);
        }

        // 添加到历史
        add_history(input);
        
        // 定时任务检查
        cron_tick();

        /* 丢弃过期的 Ctrl+Z 请求 */
        sys_susp_request_clear();

        /* here-doc 预处理 */
        if (splice_heredoc(input, MAX_CMD_LEN, 1, -1) < 0) continue;

        // 解析并执行命令
        run_line(input);
        shell_preview_tick(1);   /* 命令可能 cd/新建/删除: 立即刷新文件预览 */
    }
}

// ==================== 初始化 ====================

/* 打开 printk 静默开关（经导出接口，不直接改内核全局：
   ring3 下应用访问不到内核数据页，写 g_printk_silent 就是 #PF） */
extern int kapi_set_printk_silent(int on);

void shell_init(void) {
    memset(&g_shell, 0, sizeof(g_shell));
    g_shell.interactive = 1;

    /* 文字区压暗 320‰：壁纸仍可见，但文字有足够对比度。
       必须在首次整屏绘制之前设置，否则首帧仍是全亮壁纸。 */
    if (fbcon_background_active()) fbcon_set_bg_dim(320u);

    /* 注册外壳绘制钩子 */
    {
        extern void shell_draw_decor(void);
        extern void shell_refresh_status(void);
        extern void shell_draw_cursor(int x, int y, uint32_t color);
        extern void shell_clear_cursor(int x, int y);
        extern const char *shell_topbar_hit(void);
        extern void shell_topbar_exec(const char *cmd);   /* 顶栏动作 */
        extern void fbcon_register_shell_hooks(void (*draw_decor)(void),
                                              void (*refresh_status)(void),
                                              void (*draw_cursor)(int, int, uint32_t),
                                              void (*clear_cursor)(int, int),
                                              const char *(*topbar_hit)(void),
                                              void (*topbar_exec)(const char *));
        fbcon_register_shell_hooks(shell_draw_decor, shell_refresh_status,
                                   shell_draw_cursor, shell_clear_cursor,
                                   shell_topbar_hit, shell_topbar_exec);
    }

    /* 【ring3】内核无法跨环回调本应用的 shell 钩子（fbcon_register_shell_hooks
       会被蹦床层明确空实现），装饰/顶栏/状态栏改由应用自己主动绘制一次；
       之后 shell_refresh_status 在输入轮询里按秒局部刷新。
       ring0 下重复绘制一次无害（内核注册时也会整屏重绘）。 */
    {
        extern void shell_draw_decor(void);
        extern void shell_refresh_status(void);
        shell_draw_decor();
        shell_refresh_status();
    }

    /* 关闭调试前缀 */
    kapi_set_printk_silent(1);
}

// 外部入口
void aura_shell_main(void) {
    /* 注册命令分派口到内核服务注册表 */
    int r = kapi_svc_register("terminal_execute_cmd", (void *)terminal_execute_cmd);
    (void)r;   /* 注册失败不影响启动 */

    shell_init();
    shell_run();
}

/* 独立 ELF 入口 */
int main(int argc, char **argv) {
    (void)argc; (void)argv;
    aura_shell_main();
    return 0;   /* shell_run 正常不返回 */
}

// 内核入口启动函数
int shell_start(void) {
    shell_init();
    shell_run();
    return 0;  // shell_run 正常不会返回
}

// 外部接口（fbcon 顶栏、GUI 终端软件调用）

/* 解析并执行命令，返回退出码 */
int terminal_execute_cmd(const char *line) {
    if (!line || !*line) return 0;

    cron_tick();   /* 定时任务检查 */

    char input[MAX_CMD_LEN];
    strncpy(input, line, sizeof(input) - 1);
    input[sizeof(input) - 1] = '\0';
    trim_whitespace(input);
    if (!*input) return 0;

    /* 统一走 run_line */
    int rc = run_line(input);
    shell_preview_tick(1);   /* 外部调用的命令可能改了当前目录: 立即刷新预览 */
    return rc;
}

// ============================================================================
// 以下为原 终端模块/Aura终端tty外壳.c 全文。
// 顶栏/边框/滚动条/光标/状态栏绘制，及顶栏菜单命中与命令投递。
// ============================================================================
/*
 * Aura终端tty外壳 (用户态) - AuraOS 命令行模式的终端 UI 外壳
 *
 * 本文件已迁为用户态, 与 Aura终端tty.c 一同编译进 Aura终端tty.aua (.aua),
 * 由 Aura终端tty.c 的 shell_init() 经 fbcon_register_shell_hooks 注册
 * 装饰钩子。fbcon.c 的 fb_redraw_all() / fbcon_clear() 末尾调用这些钩子绘制
 * 顶栏(标题 + 菜单项 + 右栏系统状态)、像素虚线外框、右侧滚动条、
 * 文本光标、状态栏(CPU/内存/时间/哈密顿相位)。
 *
 * 桌面模式不加载命令行终端, 不会调用本文件, 故桌面天然没有命令行顶栏。
 *
 * 绘制只使用 fbcon 导出的画布原语与状态访问器(经内核导出符号表 bind),
 * 自身不持有 framebuffer 或文本渲染的内部状态。
 */
/* 本文件注释规则：极简明了，只说明做什么，不做解释。 */

#include "libc/ulib.h"

/* 画布信息, 布局与内核 fbcon.h 一致 */
struct fbcon_canvas_info {
    uint64_t phys_addr;
    const volatile uint8_t *virt_addr;
    uint32_t width;
    uint32_t height;
    uint32_t pitch;
    uint32_t bpp;
};

/* ---- fbcon 绘制原语 ---- */
extern void fbcon_putpixel(int x, int y, uint32_t color);
extern void fbcon_fill_rect(int x, int y, int w, int h, uint32_t color);
/* 终端背景图: 面板/擦除铺背景而不是纯色块; 无背景图时等价纯底色 */
extern void fbcon_fill_bg_rect(int x, int y, int w, int h);
/* 【主题可读性】壁纸铺满后文字直接压在图上看不清：
   fbcon_set_bg_dim 设置"文字区压暗千分比"（内核按值采样后压暗），
   fbcon_fill_bg_dim_rect 用于面板这类需要"更实的底"的区域。 */
extern void fbcon_set_bg_dim(uint32_t 千分比);
extern void fbcon_fill_bg_dim_rect(int x, int y, int w, int h, uint32_t 千分比);
extern void fbcon_draw_char(int x, int y, char c, uint32_t fg, uint32_t bg);
extern void fbcon_draw_glyph(uint32_t cp, int x, int y, uint32_t fg, uint32_t bg);
extern void fbcon_draw_glyph_scaled(uint32_t cp, int x, int y, int scale,
                                    uint32_t fg, uint32_t bg);   /* 放大字形(面板大图标) */
extern int  fbcon_char_width(uint32_t cp);   /* 1=半角 2=全角 0=字库未收录 */
extern void fbcon_canvas_get(struct fbcon_canvas_info *out);
extern void fbcon_text_get(uint32_t *rows, uint32_t *fg, uint32_t *bg);
extern void fbcon_view_get(long *view_top, long *total_rows);

/* ---- 内核服务 ---- */
extern int  terminal_execute_cmd(const char *line);
extern void mouse_get_position(int16_t *x, int16_t *y);
extern uint32_t sched_task_count(void);
extern uint32_t sched_ready_count(void);
extern uint32_t sched_cpu_count(void);
extern uint64_t mem_get_total_bytes(void);
extern uint64_t mem_get_free_bytes(void);
extern uint64_t mem_phys_usable_bytes(void);   /* 引导器报告的可用物理内存总量 */
extern uint64_t platform_get_time_us(void);
extern int  time_get_now(int *ph, int *pm, int *ps);
extern void time_format_hms(char *buf, int h, int m, int s);

/* ---- libc 补充声明 ---- */
extern int   strcmp(const char *a, const char *b);
extern char *strncpy(char *d, const char *s, size_t n);
extern void *memcpy(void *d, const void *s, size_t n);

/* 布局度量, 与 fbcon.c 一致 */
struct fbcon_metrics {
    int cell_w, cell_h;
    int edge_x, edge_y;      /* 外框格宽/格高 */
    int text_pad_x;
    int top_bar_h;
    int top_pad;             /* 顶栏与正文间隙 */
    int margin_y;            /* 正文上边界 */
};
extern void fbcon_get_metrics(struct fbcon_metrics *m);

/* 当前布局度量 */
static int g_cell_w = 8, g_cell_h = 16;
static int g_edge_x = 8, g_edge_y = 16;
static int g_text_pad_x = 8;
static int g_top_bar_h = 22, g_top_pad = 6;
static int g_margin_y = 44;

#define FB_EDGE_X       (g_edge_x)
#define FB_EDGE_Y       (g_edge_y)
#define FB_MARGIN_X     (g_edge_x)
#define FB_TEXT_PAD_X   (g_text_pad_x)
#define FB_SCROLL_W     3
#define FB_TOP_BAR_H    (g_top_bar_h)
#define FB_TOP_PAD      (g_top_pad)
#define PX_G(cx)        ((int)(cx) * g_cell_w + FB_EDGE_X + FB_TEXT_PAD_X)
/* 文本区上边 */
#define FB_MARGIN_Y     (g_margin_y)
#define PY_G(cy)        ((int)(cy) * g_cell_h + FB_MARGIN_Y)
#define FB_TEXT_TOP    FB_MARGIN_Y
#define FB_TEXT_BOT    ((int)g_shell_h - FB_EDGE_Y)

/* 滚动缓冲容量 */
#define SB_MAX   1024
#define SB_COLS  320

/* 每帧画布尺寸缓存 */
static uint32_t g_shell_w, g_shell_h;
static uint32_t g_shell_rows, g_shell_fg, g_shell_bg;

/* 状态段缓存与锚点 */
#define STATUS_N 3
struct status_seg_t {
    int x0, x1, y;
    char prev[32];
};
static struct status_seg_t g_status_seg[STATUS_N];
static int g_status_anchor[STATUS_N];

/* 顶栏菜单项: "标签:命令" */
struct topbar_menu_t {
    const char *text;
    int x0, x1;
};
static struct topbar_menu_t g_topbar_menu[] = {
    {"重启:reboot", 0, 0},
    {"关机:off", 0, 0},
    {"清屏:clear", 0, 0},
    /* 分辨率菜单：点击循环切档 */
    {"分辨率:res", 0, 0},
    /* 缩放菜单：点击循环切档 */
    {"缩放:zoom", 0, 0},
    /* 背景壁纸开关：点击等价于执行 wp（无参 = 切换） */
    {"背景:wp", 0, 0},
};
#define TOPBAR_MENU_N (int)(sizeof(g_topbar_menu)/sizeof(g_topbar_menu[0]))

/* ============ 绘制辅助 ============ */

/* 右对齐绘制 ASCII 字符串，返回左侧新 x */
static int shell_draw_text_right(int x, int y, const char *s, uint32_t color)
{
    int len = 0; while (s[len]) len++;
    int cx = x;
    for (int i = len - 1; i >= 0; i--) {
        cx -= g_cell_w;
        fbcon_draw_char(cx, y, s[i], color, g_shell_bg);
    }
    return cx;
}

/* 计算 UTF-8 字符串像素宽度 */
static int shell_utf8_text_width(const char *s)
{
    int w = 0, i = 0;
    while (s[i]) {
        uint8_t c = (uint8_t)s[i];
        if (c < 0x80) { w += g_cell_w; i += 1; }
        else if ((c & 0xE0) == 0xC0) { i += 2; }
        else if ((c & 0xF0) == 0xE0) { w += 2 * g_cell_w; i += 3; }
        else if ((c & 0xF8) == 0xF0) { i += 4; }
        else { i += 1; }
    }
    return w;
}

/* 绘制单段状态文本, 记录包围盒 */
static void shell_draw_status_seg(int idx, int right_x, int y, const char *s, uint32_t color)
{
    int total_w = shell_utf8_text_width(s);
    int x1 = right_x;
    int x0 = x1 - total_w;
    /* 【ring3】两处修正：
       ① 局部刷新要擦到【历史最左边界】。字符串变短时(100.0% → 0.0%)，
          旧串左侧的像素留在新包围盒之外，实测表现为 "22.7%7%" 这类残影。
       ② 按字符格画空格擦除，不再逐像素 fbcon_putpixel。ring3 下每个
          putpixel 都是一次 syscall，一段 144×16 像素 = 2300 次，三段同刷
          会把顶栏刷新拖成肉眼可见的卡顿（时间走得慢的另一半原因）。 */
    static int g_seg_min_x0[STATUS_N];
    int erase_x0 = x0;
    if (g_seg_min_x0[idx] && g_seg_min_x0[idx] < erase_x0)
        erase_x0 = g_seg_min_x0[idx];
    for (int xx = erase_x0; xx < x1; xx += g_cell_w)
        fbcon_draw_char(xx, y, ' ', g_shell_bg, g_shell_bg);
    g_seg_min_x0[idx] = erase_x0;

    int len = 0;
    uint32_t cpbuf[32];
    int      advbuf[32];
    int i = 0;
    while (s[i] && len < 32) {
        uint8_t c = (uint8_t)s[i];
        if (c < 0x80) {
            cpbuf[len] = c; advbuf[len] = g_cell_w; i += 1; len++;
        } else if ((c & 0xE0) == 0xC0) {
            uint32_t cp = c & 0x1F; int adv = 2;
            for (int j = 1; j < adv; j++) cp = (cp << 6) | (s[i+j] & 0x3F);
            cpbuf[len] = cp; advbuf[len] = 2 * g_cell_w; i += adv; len++;
        } else if ((c & 0xF0) == 0xE0) {
            uint32_t cp = c & 0x0F; int adv = 3;
            for (int j = 1; j < adv; j++) cp = (cp << 6) | (s[i+j] & 0x3F);
            cpbuf[len] = cp; advbuf[len] = 2 * g_cell_w; i += adv; len++;
        } else if ((c & 0xF8) == 0xF0) {
            uint32_t cp = c & 0x07; int adv = 4;
            for (int j = 1; j < adv; j++) cp = (cp << 6) | (s[i+j] & 0x3F);
            cpbuf[len] = cp; advbuf[len] = 2 * g_cell_w; i += adv; len++;
        } else {
            i += 1;
        }
    }

    int cx = x1;
    for (i = len - 1; i >= 0; i--) {
        cx -= advbuf[i];
        if (cpbuf[i] < 0x80)
            fbcon_draw_char(cx, y, (char)cpbuf[i], color, g_shell_bg);
        else
            fbcon_draw_glyph(cpbuf[i], cx, y, color, g_shell_bg);
    }

    g_status_seg[idx].x0 = x0;
    g_status_seg[idx].x1 = x1;
    g_status_seg[idx].y  = y;
}

/* CPU 占用率(千分比) = (总时间 - 内核空闲时间) / 总时间，1 秒窗口结算。
   用内核 g_cpu_idle_us(真 hlt 累计)反推：空闲时它跟着涨 ⇒ CPU 低；
   执行命令时终端不休眠 ⇒ 它不涨而墙钟照走 ⇒ CPU 高。口径与系统真实占用一致，
   不再出现"执行命令时偏低、空闲时反而高"的反直觉现象。 */
extern uint64_t sys_cpu_idle_us(void);
static int shell_cpu_usage_pct10(void)
{
    static uint64_t win_start, win_base_idle;
    static int      win_val;
    uint64_t now = platform_get_time_us();
    uint64_t idle = sys_cpu_idle_us();
    if (win_start == 0) {
        win_start = now;
        win_base_idle = idle;
        return 0;
    }
    uint64_t du = now - win_start;
    if (du < 1000000ULL) return win_val;      /* 窗口未满: 返回上次结算值 */
    uint64_t di = idle - win_base_idle;
    if (di > du) di = du;
    win_val = (int)((du - di) * 1000 / du);
    if (win_val < 0) win_val = 0;
    if (win_val > 1000) win_val = 1000;
    win_start = now;
    win_base_idle = idle;
    return win_val;
}

/* 内存占用率(千分比) */
static int shell_mem_usage_pct10(void)
{
    uint64_t total = mem_get_total_bytes();
    if (total == 0) return 0;
    uint64_t free = mem_get_free_bytes();
    uint64_t used = total > free ? total - free : 0;
    int v = (int)((used * 1000) / total);
    if (v > 1000) v = 1000;
    return v;
}

/* 千分比转百分比字符串 */
static void shell_pct10_str(char *buf, int v)
{
    int i = 0;
    if (v >= 1000) {
        buf[0]='1'; buf[1]='0'; buf[2]='0'; buf[3]='.'; buf[4]='0'; buf[5]='%'; buf[6]='\0';
        return;
    }
    buf[i++] = (char)('0' + v / 100);
    if (v >= 100) buf[i++] = (char)('0' + (v / 10) % 10);
    buf[i++] = '.';
    buf[i++] = (char)('0' + v % 10);
    buf[i++] = '%';
    buf[i] = '\0';
}

static void shell_signed4_str(char *buf, int v)
{
    int neg = (v < 0);
    unsigned u = neg ? (unsigned)(-(v + 1)) + 1u : (unsigned)v;
    char tmp[5]; int n = 0;
    if (u == 0) tmp[n++] = '0';
    while (u > 0 && n < 4) { tmp[n++] = (char)('0' + (u % 10)); u /= 10; }
    int pos = 0;
    if (neg) buf[pos++] = '-';
    while (n > 0) buf[pos++] = tmp[--n];
    while (pos < 4) buf[pos++] = ' ';
    buf[pos] = '\0';
}

static void shell_signed3_str(char *buf, int v)
{
    int neg = (v < 0);
    unsigned u = neg ? (unsigned)(-(v + 1)) + 1u : (unsigned)v;
    char tmp[4]; int n = 0;
    if (u == 0) tmp[n++] = '0';
    while (u > 0 && n < 3) { tmp[n++] = (char)('0' + (u % 10)); u /= 10; }
    int pos = 0;
    if (neg) buf[pos++] = '-';
    while (n > 0) buf[pos++] = tmp[--n];
    while (pos < 3) buf[pos++] = ' ';
    buf[pos] = '\0';
}

/* ============ 外壳装饰绘制 ============ */

/* 外框与分隔线线宽(px) */
#define SHELL_FRAME_TH  2       /* 外框线宽(px) */
#define SHELL_RULE_TH   2       /* 顶栏分隔线/竖条线宽(px) */
#define SHELL_FRAME_GAP (FB_EDGE_Y / 2 - SHELL_FRAME_TH / 2)   /* 外框离屏幕边缘的间距, 四边一致 */
#define SHELL_CONTENT_RIGHT ((int)(g_shell_w * 2 / 3))         /* 正文区右界: 屏幕 2/3, 与内核一致 */

/* 横向实线：x0..x1-1，从 y 向下 thick 像素 */
static void shell_line_h(int x0, int x1, int y, int thick, uint32_t color)
{
    for (int x = x0; x < x1; x++)
        for (int t = 0; t < thick; t++) fbcon_putpixel(x, y + t, color);
}

/* 纵向实线：y0..y1-1，从 x 向右 thick 像素 */
static void shell_line_v(int x, int y0, int y1, int thick, uint32_t color)
{
    for (int y = y0; y < y1; y++)
        for (int t = 0; t < thick; t++) fbcon_putpixel(x + t, y, color);
}

/* 顶栏文字纵向起点(垂直居中) */
static int shell_topbar_text_y(void)
{
    int frame_bottom = FB_EDGE_Y / 2 - SHELL_FRAME_TH / 2 + SHELL_FRAME_TH;
    int bar_y = FB_EDGE_Y + FB_TOP_BAR_H;
    return (frame_bottom + bar_y - g_cell_h) / 2;
}

/* 屏幕外框 */
static void shell_draw_border(void)
{
    uint32_t w = g_frame_rgb;          /* 框线颜色(默认深色, 亮背景可读) */
    int W = (int)g_shell_w, H = (int)g_shell_h;
    int th = SHELL_FRAME_TH;
    int xleft  = SHELL_FRAME_GAP;
    int xright = W - SHELL_FRAME_GAP - th;
    int ytop   = SHELL_FRAME_GAP;
    int ybot   = H - SHELL_FRAME_GAP - th;

    shell_line_h(xleft, xright + th, ytop, th, w);
    shell_line_h(xleft, xright + th, ybot, th, w);
    shell_line_v(xleft, ytop, ybot + th, th, w);
    shell_line_v(xright, ytop, ybot + th, th, w);
}

/* ---- 右侧面板中部: 常用命令速查 ---- */
#define PANE_TITLE_RGB 0x00FFD24Au   /* 标题: 黄 */
#define PANE_CAT_RGB   0x0040E0E0u   /* 类型标题: 青 */
#define PANE_LABEL_RGB 0x0090A0B0u   /* 中文标签: 灰蓝 */
#define PANE_CMD_RGB   0x0038D838u   /* 命令: 绿 */

/* 在 (x,y) 画一段 UTF-8 文本(ASCII 单格 / 中文双格)，返回结束后的 x */
static int pane_text(int x, int y, const char *s, uint32_t fg)
{
    int cx = x;
    while (s && *s) {
        unsigned char c = (unsigned char)*s;
        if (c < 0x80) {
            fbcon_draw_char(cx, y, (char)c, fg, g_shell_bg);
            cx += g_cell_w;
            s++;
        } else {
            uint32_t cp = 0;
            int adv = 1;
            if ((c & 0xE0) == 0xC0)      { cp = c & 0x1F; adv = 2; }
            else if ((c & 0xF0) == 0xE0) { cp = c & 0x0F; adv = 3; }
            else if ((c & 0xF8) == 0xF0) { cp = c & 0x07; adv = 4; }
            else { s++; continue; }
            for (int j = 1; j < adv; j++) {
                unsigned char d = (unsigned char)s[j];
                if (!d) break;
                cp = (cp << 6) | (d & 0x3F);
            }
            fbcon_draw_glyph(cp, cx, y, fg, g_shell_bg);
            cx += 2 * g_cell_w;
            s += adv;
        }
    }
    return cx;
}

/* ---- 右侧面板上格: 性能预览(仿任务管理器性能页) ----
   两行白框: 每行 = 【指标信息区(左, 较宽) + 该指标自己的波动图(右, 较窄)】,
   白框把 CPU 和它右边的性能条圈成一个整体, 内存同理;
   指标条目不带灰色选中标识。
   信息区: 迷你波动图缩略 + 名称 + 百分比(内存附 用量/总量)。
   数据: CPU=perf_cpu_pct10(内核空闲量反推, 窗口=采样间隔), 内存=字节占用比。
   节拍: 250ms 采样一个样本(历史更细), 500ms 重画一次(省跨环调用)。 */
#define PERF_TITLE_RGB  PANE_TITLE_RGB
#define PERF_NAME_RGB   (g_frame_rgb)    /* 指标名称: 原近白, 亮背景看不清 → 随框线色 */
#define PERF_VALUE_RGB  0x0040E0E0u
#define PERF_DIM_RGB    0x0090A0B0u
#define PERF_ROW_RGB    (g_frame_rgb)     /* 每行框线颜色(随框线色) */
#define PERF_FRAME_RGB  0x00484848u
#define PERF_GRID_RGB   0x00222828u
#define PERF_N_SAMPLES  150
#define PERF_SAMPLE_US  250000ULL
#define PERF_DRAW_US    400000ULL    /* : 折线图重画降到 400ms, 曲线连续滚动 */

static int      g_perf_hist[2][PERF_N_SAMPLES];   /* 0=CPU 1=内存(千分比) */
static int      g_perf_head;                      /* 下一个写入位置 */
static int      g_perf_count;                     /* 有效样本数 */
static uint64_t g_perf_last_us;
static uint64_t g_perf_last_draw_us;
static int pv_text_clip(int x, int y, const char *s, uint32_t fg, int xmax);

/* CPU 占用率(千分比), 窗口 = 采样间隔(250ms) —— 比状态栏的 1 秒窗更细,
   波动图才能在 250ms 采样下出现真实起伏而不是四连平台。 */
static int perf_cpu_pct10(void)
{
    static uint64_t win_start, win_base;
    static int      win_val;
    uint64_t now  = platform_get_time_us();
    uint64_t idle = sys_cpu_idle_us();
    if (win_start == 0) {
        win_start = now;
        win_base = idle;
        return 0;
    }
    {
        uint64_t du = now - win_start;
        uint64_t di;
        if (du < PERF_SAMPLE_US) return win_val;
        di = idle - win_base;
        if (di > du) di = du;
        win_val = (int)((du - di) * 1000 / du);
        if (win_val < 0) win_val = 0;
        if (win_val > 1000) win_val = 1000;
        win_start = now;
        win_base = idle;
        return win_val;
    }
}

static void perf_sample(void)
{
    g_perf_hist[0][g_perf_head] = perf_cpu_pct10();
    g_perf_hist[1][g_perf_head] = shell_mem_usage_pct10();
    g_perf_head = (g_perf_head + 1) % PERF_N_SAMPLES;
    if (g_perf_count < PERF_N_SAMPLES) g_perf_count++;
}

/* 1px 边框矩形 */
static void pane_rect(int x, int y, int w, int h, uint32_t c)
{
    if (w <= 0 || h <= 0) return;
    fbcon_fill_rect(x, y, w, 1, c);
    fbcon_fill_rect(x, y + h - 1, w, 1, c);
    fbcon_fill_rect(x, y, 1, h, c);
    fbcon_fill_rect(x + w - 1, y, 1, h, c);
}

/* 字节 → "12.3G" */
static void perf_gb_str(char *buf, int cap, uint64_t bytes)
{
    unsigned g = (unsigned)(bytes >> 30);
    int t = (int)(((bytes >> 20) & 1023u) * 10 / 1024);
    snprintf(buf, cap, "%u.%uG", g, t);
}

/* 折线绘图原语(定义见下方 perf_draw_chart_one 之前) */
static void perf_line2(int x0, int y0, int x1, int y1, uint32_t c);
static void perf_plot_line(int px0, int py0, int px1, int py1, int idx, uint32_t line_c);

/* 迷你波动图缩略: 与右侧大图一致, 用折线(不铺面积) */
static void perf_thumb(int x, int y, int w, int h, int idx)
{
    uint32_t line = idx ? 0x0060A0FFu : 0x0040E0E0u;
    if (w <= 4 || h <= 4) return;
    fbcon_fill_bg_dim_rect(x, y, w, h, 600u); /* 面板铺底: 压暗 60% 保证可读 */
    pane_rect(x, y, w, h, PERF_GRID_RGB);
    perf_plot_line(x + 1, y + 1, x + w - 2, y + h - 2, idx, line);
}

/* 指标信息区: 缩略图 + 名称 + 数值行(垂直居中, 无灰色选中标识) */
static void perf_draw_item(int x, int y, int w, int h, int idx)
{
    static const char *const names[2] = { "CPU", "内存" };
    int tw = 6 * g_cell_w, th = 2 * g_cell_h;
    int latest = (g_perf_head - 1 + PERF_N_SAMPLES) % PERF_N_SAMPLES;
    int v = g_perf_hist[idx][latest];
    char vbuf[32];
    int ty = y + (h - th) / 2;
    int tx = x + tw + 8;

    perf_thumb(x, ty, tw, th, idx);
    pane_text(tx, ty, names[idx], PERF_NAME_RGB);

    shell_pct10_str(vbuf, v);
    if (idx == 1) {                            /* 内存: 追加 用量/总量 */
        uint64_t total = mem_get_total_bytes();
        uint64_t freeb = mem_get_free_bytes();
        char a[16], b[16];
        perf_gb_str(a, (int)sizeof(a), total > freeb ? total - freeb : 0);
        perf_gb_str(b, (int)sizeof(b), total);
        snprintf(vbuf, sizeof(vbuf), "%s  %s/%s", vbuf, a, b);
    }
    pv_text_clip(tx, ty + g_cell_h, vbuf, PERF_VALUE_RGB, x + w);
}

/* 2px 折线段(Bresenham), 用于预览图连线 */
static void perf_line2(int x0, int y0, int x1, int y1, uint32_t c)
{
    int dx = x1 - x0, dy = y1 - y0;
    int sx = dx >= 0 ? 1 : -1, sy = dy >= 0 ? 1 : -1;
    if (dx < 0) dx = -dx;
    if (dy < 0) dy = -dy;
    int err = dx - dy;
    for (int guard = 0; guard < 8192; guard++) {
        fbcon_putpixel(x0, y0, c);
        fbcon_putpixel(x0, y0 + 1, c);
        if (x0 == x1 && y0 == y1) break;
        int e2 = err * 2;
        if (e2 > -dy) { err -= dy; x0 += sx; }
        if (e2 <  dx) { err += dx; y0 += sy; }
    }
}

/* 折线: 把整个历史环按绘图区宽铺满, 逐点连线(不留面积填充) */
static void perf_plot_line(int px0, int py0, int px1, int py1, int idx, uint32_t line_c)
{
    int n = g_perf_count, start, i, lx = 0, ly = 0;
    int span_w = px1 - px0, span_h = py1 - py0;

    if (span_w < 2 || span_h < 2) return;
    if (n < 2) {                                  /* 样本不足: 基线 */
        fbcon_fill_rect(px0, py1 - 1, span_w + 1, 1, line_c);
        return;
    }
    start = (g_perf_head - n + PERF_N_SAMPLES) % PERF_N_SAMPLES;
    for (i = 0; i < n; i++) {
        int cx = px0 + (int)((long)i * span_w / (n - 1));
        int v  = g_perf_hist[idx][(start + i) % PERF_N_SAMPLES];
        int cy = py1 - (int)((long)span_h * v / 1000);
        if (cy < py0) cy = py0;
        if (cy > py1) cy = py1;
        if (i == 0) { lx = cx; ly = cy; }
        else        { perf_line2(lx, ly, cx, cy, line_c); lx = cx; ly = cy; }
    }
}

/* 单指标波动图(折线), 无标题无图例; 每次重画先擦净绘图区再补网格 */
static void perf_draw_chart_one(int x, int y, int w, int h, int idx)
{
    uint32_t line_c = idx ? 0x0060A0FFu : 0x0040E0E0u;
    int px0, py0, px1, py1, i;

    if (w < 16 || h < 12) return;
    pane_rect(x, y, w, h, PERF_FRAME_RGB);

    px0 = x + 3;             px1 = x + w - 3;
    py0 = y + 3;             py1 = y + h - 3;
    if (py1 - py0 < 6 || px1 - px0 < 8) return;

    /* 绘图区先铺回背景图, 擦掉上一帧的折线(否则旧线残留成一片) */
    fbcon_fill_bg_rect(px0, py0, px1 - px0 + 1, py1 - py0 + 1);

    for (i = 1; i < 4; i++)                    /* 横网格: 25/50/75% */
        fbcon_fill_rect(px0, py1 - (py1 - py0) * i / 4, px1 - px0, 1, PERF_GRID_RGB);
    for (i = 1; i < 6; i++)                    /* 竖网格: 6 等分 */
        fbcon_fill_rect(px0 + (px1 - px0) * i / 6, py0, 1, py1 - py0, PERF_GRID_RGB);

    perf_plot_line(px0, py0, px1, py1, idx, line_c);
}

/* 上格整体绘制 */
static void shell_draw_perf(void)
{
    int W  = (int)g_shell_w, H = (int)g_shell_h;
    int x  = SHELL_CONTENT_RIGHT;
    int y0 = FB_EDGE_Y + FB_TOP_BAR_H;
    int y1 = H - SHELL_FRAME_GAP;
    int xr = W - SHELL_FRAME_GAP;
    int h  = (y1 - y0) / 3;
    int ty, cy0, bot, fx0, fx1, fw, row_h, gap, i, info_w;

    if (h <= 8 || xr <= x || g_cell_w <= 0) return;

    /* 内区铺底(右沿/下沿都停在外框与分隔线之前) —— 铺终端背景图, 不是纯黑 */
    fbcon_fill_bg_rect(x + SHELL_RULE_TH, y0 + SHELL_RULE_TH,
                       (xr - x) - SHELL_RULE_TH - SHELL_FRAME_TH,
                       h - SHELL_RULE_TH);
    /* 白线自愈: 本格底部那条分隔线 */
    fbcon_fill_rect(x, y0 + h, xr - x, SHELL_RULE_TH, g_frame_rgb);

    ty = y0 + SHELL_RULE_TH + 8;
    {
        int tw = 4 * 2 * g_cell_w;             /* "性能预览" 4 汉字 = 8 格 */
        int tx = x + ((xr - x) - tw) / 2;
        if (tx < x + 4) tx = x + 4;
        pane_text(tx, ty, "性能预览", PERF_TITLE_RGB);
    }

    cy0 = ty + g_cell_h + 4;
    bot = y0 + h - 4;
    if (bot - cy0 < 4 * g_cell_h + 16) return;

    /* 白框行: 左起停在分隔线后, 右止于外框前 */
    fx0 = x + SHELL_RULE_TH + 8;
    fx1 = xr - SHELL_FRAME_TH - 6;
    fw  = fx1 - fx0;
    if (fw < 140) return;

    /* 两行: CPU(信息区+自己的性能条) / 内存(信息区+自己的性能条) */
    gap   = 8;
    row_h = (bot - cy0 - gap) / 2;
    if (row_h < 2 * g_cell_h + 6) return;

    info_w = fw * 9 / 20;                      /* 左侧信息区较宽, 右侧图较窄 */
    if (info_w < 130) info_w = 130;
    if (info_w > fw - 90) info_w = fw - 90;

    for (i = 0; i < 2; i++) {
        int fy = cy0 + i * (row_h + gap);
        fbcon_fill_bg_dim_rect(fx0 + 1, fy + 1, fw - 2, row_h - 2, 600u); /* 面板铺底: 压暗 60% */
        pane_rect(fx0, fy, fw, row_h, PERF_ROW_RGB);       /* 白框圈住整行 */
        perf_draw_item(fx0 + 8, fy + 2, info_w, row_h - 4, i);
        perf_draw_chart_one(fx0 + info_w + 6, fy + 3,
                            fw - info_w - 10, row_h - 6, i);
    }
}

/* 采样节拍: 250ms 采样, 500ms 重画一次(采样 2 次/重画 1 次, 省跨环调用) */
static void shell_perf_tick(void)
{
    extern uint64_t platform_get_time_us(void);
    uint64_t now = platform_get_time_us();
    if (g_perf_last_us != 0 && now - g_perf_last_us < PERF_SAMPLE_US) return;
    g_perf_last_us = now;
    perf_sample();
    if (g_perf_last_draw_us != 0 && now - g_perf_last_draw_us < PERF_DRAW_US) return;
    g_perf_last_draw_us = now;
    shell_draw_perf();
}

/* ---- 右侧面板滚动条(中格/下格各一条, 内容超出才出现) ----
   样式与【正文滚动条】完全一致: │ 轨道(暗紫) + ┃ 滑块(亮紫),
   逐字符格绘制, 贴在面板内区右沿(与正文滚动条同一算法: right-2-cell_w)。 */
#define PANE_SB_CP_TRACK 0x2502u
#define PANE_SB_CP_THUMB 0x2503u
#define PANE_SB_TRACK_RGB 0x006A3FA0u
#define PANE_SB_THUMB_RGB 0x00C08CFFu

static void pane_scrollbar(int right, int top, int bot, int total, int view, int pos)
{
    int span = bot - top;
    int sx = right - 2 - g_cell_w;
    int th_h, th_y;

    if (span < g_cell_h || sx < 0 || g_cell_w <= 0) return;
    if (total <= view || view <= 0) {
        th_h = span;                       /* 内容不溢出: 滑块占满, 看上去就是一根线 */
        th_y = top;
    } else {
        th_h = (int)((long)span * view / total);
        if (th_h < g_cell_h) th_h = g_cell_h;
        if (th_h > span) th_h = span;
        th_y = top + (int)((long)(span - th_h) * pos / (total - view));
    }
    for (int y = top; y + g_cell_h <= bot; y += g_cell_h) {
        int on = (y + g_cell_h / 2 >= th_y && y + g_cell_h / 2 < th_y + th_h);
        fbcon_draw_glyph(on ? PANE_SB_CP_THUMB : PANE_SB_CP_TRACK, sx, y,
                         on ? PANE_SB_THUMB_RGB : PANE_SB_TRACK_RGB, g_shell_bg);
    }
}

/* 中格: 像素滚动(滚轮 3 行/档) 与命中区 */
static int g_cmd_scroll;        /* 内容上移像素 */
static int g_cmd_max_scroll;
static int g_cmd_x0, g_cmd_x1, g_cmd_y0, g_cmd_y1;

/* 右侧面板中格："常用命令"标题 + 6 个类型，每类两行(一行最多 6 个) */
static void shell_draw_cmd_help(void)
{
    /* 每类最多 12 条(2 行 × 6 列)；项格式 "中文标签:命令"，标签统一 2 汉字+冒号 */
    static const struct { const char *cat; const char *it[12]; } groups[] = {
        { "文件与目录", { "列出:ls", "切换:cd", "查看:cat", "路径:pwd",
                        "新建:mkdir", "创建:touch", "复制:cp", "移动:mv",
                        "删除:rm", "改名:rename", "链接:ln", "树形:tree" } },
        { "查找与文本", { "搜索:grep", "查找:find", "浏览:less", "统计:wc",
                        "排序:sort", "去重:uniq", "头部:head", "尾部:tail",
                        "替换:sed", "属性:stat", "位置:which", "手册:man" } },
        { "系统状态",   { "进程:ps", "监控:top", "内存:free", "空间:df",
                        "用量:du", "时间:date", "运行:uptime", "版本:uname",
                        "用户:whoami", "历史:history", "状态:status", "日志:dmesg" } },
        { "系统管理",   { "重启:reboot", "关机:off", "清屏:clear", "权限:chmod",
                        "定时:crontab", "挂载:mount", "卸载:umount", "分区:fdisk",
                        "格式:mkfs", "管理:sudo" } },
        { "网络与压缩", { "网络:ip", "路由:route", "连接:ss", "连通:ping",
                        "下载:wget", "抓取:curl", "压缩:zip", "解压:unzip",
                        "打包:tar", "归档:gzip", "编码:base64", "校验:md5sum" } },
        { "帮助与界面", { "帮助:help", "别名:alias", "主题:theme", "退出:exit",
                        "输出:echo", "监视:watch", "任务:jobs" } },
    };
    int W  = (int)g_shell_w, H = (int)g_shell_h;
    int x  = SHELL_CONTENT_RIGHT;
    int y0 = FB_EDGE_Y + FB_TOP_BAR_H;
    int y1 = H - SHELL_FRAME_GAP;
    int xr = W - SHELL_FRAME_GAP;
    int h  = (y1 - y0) / 3;          /* 右面板每格高度 */
    int by0, by1, ty, lx, ly, ncol, colw, panel_cells;

    if (h <= 8 || xr <= x || g_cell_w <= 0) return;
    by0 = y0 + h;                    /* 中格上横线 */
    by1 = y0 + 2 * h;                /* 中格下横线 */

    /* 先把中格内区铺底色(防重绘残影)。
       【必须在内区之内】右沿到 xr-SHELL_FRAME_TH 为止 —— 否则会把外框
       右侧白线(2px, 列 xr-2/xr-1)整条擦掉, 表现为"中/下格右边框消失,
       而上面的格子(从不铺底)没事"。底部同理停在分隔线 by1 之前。 */
    fbcon_fill_bg_rect(x + SHELL_RULE_TH, by0 + SHELL_RULE_TH,
                       (xr - x) - SHELL_RULE_TH - SHELL_FRAME_TH,
                       by1 - by0 - SHELL_RULE_TH);

    /* 白线自愈: 上下两条分隔线由本格自己补画 —— 任何原因擦掉它们
       (内核整屏重绘/清屏/桌面接管) 后, 只要本格被重画就会立刻恢复 */
    fbcon_fill_rect(x, by0, xr - x, SHELL_RULE_TH, g_frame_rgb);
    fbcon_fill_rect(x, by1, xr - x, SHELL_RULE_TH, g_frame_rgb);

    /* 标题居中 */
    ty = by0 + SHELL_RULE_TH + 8;
    {
        const char *title = "常用命令";
        int tw = 4 * 2 * g_cell_w;                      /* 4 个汉字 = 8 格 */
        int tx = x + ((xr - x) - tw) / 2;
        if (tx < x + 4) tx = x + 4;
        pane_text(tx, ty, title, PANE_TITLE_RGB);
    }

    /* 网格: 每项 12 格(5 格标签 + 最多 7 字符命令) + 1 格间隔，一行最多 6 个；
       面板窄时自动降列数。右侧留出面板滚动条宽度。 */
    panel_cells = (xr - x - 12) / g_cell_w;
    ncol = panel_cells / 13;
    if (ncol < 1) ncol = 1;
    if (ncol > 6) ncol = 6;
    colw = (panel_cells / ncol) * g_cell_w;             /* 列宽(px) */

    lx = x + g_cell_w;

    {
        int top = ty + g_cell_h + 2;                    /* 可滚动区上界(标题下) */
        int bot = by1 - 2;
        int view_h = bot - top;
        int content_h = 0;
        int ng = (int)(sizeof(groups) / sizeof(groups[0]));

        if (view_h < g_cell_h) return;

        /* 第一遍: 只算内容总高(不按可视区截断, 供滚动条算比例) */
        for (int gi = 0; gi < ng; gi++) {
            int cnt = 0;
            while (cnt < 12 && groups[gi].it[cnt]) cnt++;
            content_h += g_cell_h * (1 + (cnt + ncol - 1) / ncol) + 2;
        }

        g_cmd_x0 = x;  g_cmd_x1 = xr;
        g_cmd_y0 = top; g_cmd_y1 = bot;
        g_cmd_max_scroll = content_h > view_h ? content_h - view_h : 0;
        if (g_cmd_scroll > g_cmd_max_scroll) g_cmd_scroll = g_cmd_max_scroll;
        if (g_cmd_scroll < 0) g_cmd_scroll = 0;

        /* 第二遍: 按滚动偏移绘制, 视口外的行整行跳过 */
        ly = top - g_cmd_scroll;
        for (int gi = 0; gi < ng; gi++) {
            int cnt = 0;
            int rows;
            while (cnt < 12 && groups[gi].it[cnt]) cnt++;
            rows = (cnt + ncol - 1) / ncol;

            /* 类型标题: ◆ + 名称 */
            if (ly >= top && ly + g_cell_h <= bot) {
                pane_text(lx, ly, "◆", PANE_CAT_RGB);
                pane_text(lx + 2 * g_cell_w, ly, groups[gi].cat, PANE_CAT_RGB);
            }
            ly += g_cell_h;

            /* 条目: 中文标签(灰蓝) + 命令(绿)，命令列在每列固定第 6 格对齐 */
            for (int i = 0; i < cnt; i++) {
                int r  = i / ncol, c = i % ncol;
                int ry = ly + r * g_cell_h;
                int rx = lx + c * colw;
                char lbl[16];
                int k = 0;
                if (ry < top || ry + g_cell_h > bot) continue;   /* 视口外不画 */
                while (groups[gi].it[i][k] && groups[gi].it[i][k] != ':' && k < 15) {
                    lbl[k] = groups[gi].it[i][k];
                    k++;
                }
                if (groups[gi].it[i][k] == ':') lbl[k++] = ':';
                lbl[k] = '\0';
                pane_text(rx, ry, lbl, PANE_LABEL_RGB);
                pane_text(rx + 6 * g_cell_w, ry, groups[gi].it[i] + k, PANE_CMD_RGB);
            }

            ly += rows * g_cell_h;
            ly += 2;                                    /* 类间小间隔 */
        }

        /* 中格滚动条(内容超出才出现) */
        pane_scrollbar(xr - 2, top, bot, content_h, view_h, g_cmd_scroll);
    }
}

/* ---- 右侧面板下格: 文件预览 ----
   实时列出【当前工作目录】的条目: 目录在前、文件在后，各自按名升序。
   布局为图标网格: 每行 6 个, 图标在上(字库 U+E000 线条文件夹, 放大 2 倍)、
   名字在下居中; 文件不画图标(名字单列)。窄面板自动降列数, 保证每列至少 6 格。
   刷新模型: shell_preview_tick() 空闲轮询按 400ms 节流 + 内容签名(FNV-1a)比对,
   只有"路径变了/条目增删改名"才重画整格; 命令执行后 force=1 立即刷新。
   这样既不轮询风暴，也不会出现"cd 之后框里还是旧目录"。 */
#define PV_TITLE_RGB   PANE_TITLE_RGB
#define PV_PATH_RGB    0x0090A0B0u
#define PV_DIR_RGB     0x0040C0FFu
#define PV_FILE_RGB    0x00C8C8C8u
#define PV_ICON_RGB    0x004080FFu   /* 蓝色: 文件夹图标 */
#define PV_ICON_DIR    0xE000u       /* 线条文件夹字形(Aura字体.hdf) */
#define PV_MAX_ITEMS   192
#define PV_REFRESH_US  1500000ULL    /* : 400ms → 1.5s, 目录扫描+重画是热点 */

struct pv_item { char name[80]; int is_dir; };
static struct pv_item g_pv_items[PV_MAX_ITEMS];
static int      g_pv_count;
static int      g_pv_ok;            /* 当前路径可列举 */
static uint32_t g_pv_hash;          /* 本次收集的内容签名 */
static uint32_t g_pv_drawn_hash;    /* 屏上已画内容的签名 */
static int      g_pv_drawn_valid;
static uint64_t g_pv_last_us;
/* 下格滚动: 以"行"为单位(每行 ncol 个条目), 与滚动条比例一一对应 */
static int      g_pv_scroll;        /* 首个可见行 */
static int      g_pv_max_scroll;
static int      g_pv_x0, g_pv_x1, g_pv_y0, g_pv_y1;   /* 命中区 */
static char     g_pv_last_path[512];

static void pv_collect_cb(const char *name, bool is_dir, void *arg)
{
    (void)arg;
    if (!name || !*name) return;
    if (name[0] == '.' && (name[1] == '\0' || (name[1] == '.' && name[2] == '\0'))) return;
    if (g_pv_count >= PV_MAX_ITEMS) return;
    snprintf(g_pv_items[g_pv_count].name, sizeof(g_pv_items[0].name), "%s", name);
    g_pv_items[g_pv_count].is_dir = is_dir ? 1 : 0;
    g_pv_count++;
}

/* 不区分大小写的名字比较(纯 ASCII 折叠, 中文按字节序) */
static int pv_name_cmp(const char *a, const char *b)
{
    while (*a && *b) {
        unsigned char ca = (unsigned char)*a, cb = (unsigned char)*b;
        if (ca >= 'A' && ca <= 'Z') ca = (unsigned char)(ca + 32);
        if (cb >= 'A' && cb <= 'Z') cb = (unsigned char)(cb + 32);
        if (ca != cb) return (int)ca - (int)cb;
        a++; b++;
    }
    return (int)(unsigned char)*a - (int)(unsigned char)*b;
}

static int pv_item_less(const struct pv_item *a, const struct pv_item *b)
{
    if (a->is_dir != b->is_dir) return a->is_dir > b->is_dir;   /* 目录恒在前 */
    return pv_name_cmp(a->name, b->name) < 0;
}

static uint32_t pv_hash_text(uint32_t h, const char *s)
{
    while (s && *s) {
        h ^= (uint32_t)(unsigned char)*s++;
        h *= 16777619u;
    }
    return h;
}

/* 收集当前目录 + 排序 + 计算签名 */
static void pv_collect(void)
{
    const char *path = (g_shell.current_dir && g_shell.current_dir[0])
                       ? g_shell.current_dir : "/";
    uint32_t h = 2166136261u;

    /* 换了目录: 滚动位置回到顶部(同一个目录内增删文件则保留) */
    if (strcmp(g_pv_last_path, path) != 0) {
        snprintf(g_pv_last_path, sizeof(g_pv_last_path), "%s", path);
        g_pv_scroll = 0;
    }

    g_pv_count = 0;
    g_pv_ok = (sys_listdir(path, pv_collect_cb, NULL) == 0);

    for (int i = 1; i < g_pv_count; i++) {           /* 插入排序: 条目数小, 无需 qsort */
        struct pv_item tmp = g_pv_items[i];
        int j = i - 1;
        while (j >= 0 && pv_item_less(&tmp, &g_pv_items[j])) {
            g_pv_items[j + 1] = g_pv_items[j];
            j--;
        }
        g_pv_items[j + 1] = tmp;
    }

    h = pv_hash_text(h, path);
    for (int i = 0; i < g_pv_count; i++) {
        h = pv_hash_text(h, g_pv_items[i].name);
        h ^= g_pv_items[i].is_dir ? 0x9E3779B9u : 0u;
        h *= 16777619u;
    }
    if (!g_pv_ok) h ^= 0xFFFFFFFFu;
    g_pv_hash = h;
}

/* 在 [x, xmax) 内画一段 UTF-8 文本: 放不下就截尾, 不会画出格子外 */
static int pv_text_clip(int x, int y, const char *s, uint32_t fg, int xmax)
{
    int cx = x;
    while (s && *s) {
        unsigned char c = (unsigned char)*s;
        uint32_t cp;
        int w = 1, adv = 1;
        if (c < 0x80) {
            cp = c;
        } else {
            int cl = utf8_char_len(s);
            if (cl <= 0) cl = 1;
            cp = 0;
            if ((c & 0xE0) == 0xC0)      { cp = c & 0x1F; adv = 2; }
            else if ((c & 0xF0) == 0xE0) { cp = c & 0x0F; adv = 3; }
            else if ((c & 0xF8) == 0xF0) { cp = c & 0x07; adv = 4; }
            else { s++; continue; }
            for (int j = 1; j < adv; j++) cp = (cp << 6) | ((unsigned char)s[j] & 0x3F);
            if (adv > cl) adv = cl;
            w = 2;                                  /* 终端内非 ASCII 一律双格 */
        }
        if (cx + w * g_cell_w > xmax) break;
        if (cp < 0x80) fbcon_draw_char(cx, y, (char)cp, fg, g_shell_bg);
        else           fbcon_draw_glyph(cp, cx, y, fg, g_shell_bg);
        cx += w * g_cell_w;
        s += adv;
    }
    return cx;
}

/* 路径行: 完整放得下就整条画, 否则保留尾部并以 ".." 开头(尾部才是当前目录名) */
static void pv_text_tail(int x, int y, const char *s, uint32_t fg, int xmax)
{
    int avail = (xmax - x) / g_cell_w;
    int total = 0;
    const char *p;

    if (avail <= 0) return;
    for (p = s; *p; ) {
        int cl = utf8_char_len(p);
        if (cl <= 0) cl = 1;
        total += utf8_char_width(p);
        p += cl;
    }
    if (total <= avail) { pv_text_clip(x, y, s, fg, xmax); return; }

    {
        int skip = total - (avail - 2);
        p = s;
        while (*p && skip > 0) {
            int cl = utf8_char_len(p);
            int w  = utf8_char_width(p);
            if (cl <= 0) cl = 1;
            if (w > skip) break;
            skip -= w;
            p += cl;
        }
        pv_text_clip(x, y, "..", fg, xmax);
        pv_text_clip(x + 2 * g_cell_w, y, p, fg, xmax);
    }
}

/* 文本显示列数(终端内非 ASCII 一律按双格计) */
static int pv_text_cells(const char *s)
{
    int w = 0;
    while (s && *s) {
        int cl = utf8_char_len(s);
        if (cl <= 0) cl = 1;
        w += utf8_char_width(s);
        s += cl;
    }
    return w;
}

/* 在 [x0, x1) 内水平居中画一段文本(放不下就左右都裁) */
static void pv_text_center(int x0, int x1, int y, const char *s, uint32_t fg)
{
    int avail = (x1 - x0) / g_cell_w;
    int w = pv_text_cells(s);
    int x;
    if (avail <= 0) return;
    if (w > avail) w = avail;
    x = x0 + ((avail - w) / 2) * g_cell_w;
    pv_text_clip(x, y, s, fg, x1);
}

/* 用已收集的数据绘制整格 */
static void pv_paint(void)
{
    int W  = (int)g_shell_w, H = (int)g_shell_h;
    int x  = SHELL_CONTENT_RIGHT;
    int y0 = FB_EDGE_Y + FB_TOP_BAR_H;
    int y1 = H - SHELL_FRAME_GAP;
    int xr = W - SHELL_FRAME_GAP;
    int h  = (y1 - y0) / 3;
    int by0, ty, py, ey, rows, ncol, colw_cells, avail_cells, lx;
    int icon_w, icon_h, band, scale;
    const char *path;

    if (g_cell_w <= 0 || g_cell_h <= 0) return;
    if (h <= 8 || xr <= x) return;
    by0 = y0 + 2 * h;                                /* 下格上沿 */

    /* 内区铺底(右沿停在外框之前, 底部停在外框之前 —— 不擦右侧/底部白线; 铺背景图) */
    fbcon_fill_bg_rect(x + SHELL_RULE_TH, by0 + SHELL_RULE_TH,
                       (xr - x) - SHELL_RULE_TH - SHELL_FRAME_TH,
                       y1 - by0 - SHELL_RULE_TH - SHELL_FRAME_TH);

    /* 白线自愈: 上分隔线 + 竖分隔线由本格自己补画 */
    fbcon_fill_rect(x, by0, xr - x, SHELL_RULE_TH, g_frame_rgb);
    fbcon_fill_rect(x, by0, SHELL_RULE_TH, y1 - by0, g_frame_rgb);

    /* 标题居中 */
    ty = by0 + SHELL_RULE_TH + 8;
    {
        int tw = 4 * 2 * g_cell_w;                   /* "文件预览" 4 汉字 = 8 格 */
        int tx = x + ((xr - x) - tw) / 2;
        if (tx < x + 4) tx = x + 4;
        pane_text(tx, ty, "文件预览", PV_TITLE_RGB);
    }

    avail_cells = (xr - x - SHELL_RULE_TH - 12) / g_cell_w;
    if (avail_cells < 4) avail_cells = 4;

    /* 当前路径 */
    path = (g_shell.current_dir && g_shell.current_dir[0]) ? g_shell.current_dir : "/";
    py = ty + g_cell_h + 2;
    pane_text(x + SHELL_RULE_TH + 2, py, "路径:", PV_PATH_RGB);
    pv_text_tail(x + SHELL_RULE_TH + 2 + 5 * g_cell_w, py, path, PV_FILE_RGB,
                 xr - SHELL_RULE_TH - 2);

    /* 条目区: 每行 6 个 —— 图标在上、名字在下居中; 超出可视高度可纵向滚动 */
    ey = py + g_cell_h + 2;
    lx = x + SHELL_RULE_TH + 2;
    ncol = 6;
    if (avail_cells / ncol < 6) {                    /* 面板太窄: 按最小 6 格/列降列数 */
        ncol = avail_cells / 6;
        if (ncol < 1) ncol = 1;
    }
    colw_cells = avail_cells / ncol;
    /* 图标放大: 列越宽画得越大(2 倍 = 32x32@100%, 3 倍 = 48x48) */
    scale  = (colw_cells >= 8) ? 3 : 2;
    icon_w = g_cell_w * 2 * scale;
    icon_h = g_cell_h * scale;
    band   = icon_h + g_cell_h + 4;                  /* 图标 + 名字 + 行间距 */
    rows = (y1 - 2 - ey) / band;
    if (rows < 1) { g_pv_drawn_hash = g_pv_hash; g_pv_drawn_valid = 1; return; }

    {
        int total_rows = (g_pv_count + ncol - 1) / ncol;
        int start_row  = g_pv_scroll;
        int shown_rows;

        g_pv_x0 = x;  g_pv_x1 = xr;
        g_pv_y0 = ey; g_pv_y1 = y1 - 2;
        g_pv_max_scroll = total_rows > rows ? total_rows - rows : 0;
        if (start_row > g_pv_max_scroll) start_row = g_pv_max_scroll;
        if (start_row < 0) start_row = 0;
        g_pv_scroll = start_row;

        if (!g_pv_ok) {
            pane_text(lx, ey, "目录不可用", PV_FILE_RGB);
        } else if (g_pv_count == 0) {
            pane_text(lx, ey, "空目录", PV_PATH_RGB);
        } else {
            shown_rows = total_rows - start_row;
            if (shown_rows > rows) shown_rows = rows;
            for (int rr = 0; rr < shown_rows; rr++) {
                for (int c = 0; c < ncol; c++) {
                    int idx = (start_row + rr) * ncol + c;
                    int bx, bw, by;
                    if (idx >= g_pv_count) break;
                    bx = lx + c * colw_cells * g_cell_w;
                    bw = colw_cells * g_cell_w;
                    by = ey + rr * band;
                    if (g_pv_items[idx].is_dir) {
                        int ix = bx + (bw - icon_w) / 2;
                        if (ix < bx) ix = bx;
                        /* 大图标: 字库里手绘的线条文件夹(U+E000)放大绘制, 蓝色前景 */
                        fbcon_draw_glyph_scaled(PV_ICON_DIR, ix, by, scale,
                                                PV_ICON_RGB, g_shell_bg);
                    }
                    pv_text_center(bx + g_cell_w / 2, bx + bw - g_cell_w / 2,
                                   by + icon_h + 2, g_pv_items[idx].name,
                                   g_pv_items[idx].is_dir ? PV_DIR_RGB : PV_FILE_RGB);
                }
            }
        }

        /* 下格滚动条(内容超出才出现) */
        pane_scrollbar(xr - 2, ey, y1 - 2, total_rows, rows, start_row);
    }

    g_pv_drawn_hash  = g_pv_hash;
    g_pv_drawn_valid = 1;
}

/* ---- 面板滚动交互: 滚轮 + 点击滚动条(两张面板各自独立) ---- */
static int pane_hit_rect(int x0, int x1, int y0, int y1, int mx, int my)
{
    return mx >= x0 && mx < x1 && my >= y0 && my < y1;
}

/* 滚轮: dz>0 向下。光标落在哪一格就滚哪一格。 */
static void shell_panel_wheel(int dz)
{
    extern void mouse_get_position(int16_t *x, int16_t *y);
    int16_t mx = 0, my = 0;
    if (!dz) return;
    mouse_get_position(&mx, &my);

    if (pane_hit_rect(g_cmd_x0, g_cmd_x1, g_cmd_y0, g_cmd_y1, mx, my)) {
        if (g_cmd_max_scroll <= 0) return;
        g_cmd_scroll += dz * 3 * g_cell_h;           /* 3 行/档 */
        if (g_cmd_scroll < 0) g_cmd_scroll = 0;
        if (g_cmd_scroll > g_cmd_max_scroll) g_cmd_scroll = g_cmd_max_scroll;
        shell_draw_cmd_help();
    } else if (pane_hit_rect(g_pv_x0, g_pv_x1, g_pv_y0, g_pv_y1, mx, my)) {
        if (g_pv_max_scroll <= 0) return;
        g_pv_scroll += dz;                           /* 1 行(6 个)/档 */
        if (g_pv_scroll < 0) g_pv_scroll = 0;
        if (g_pv_scroll > g_pv_max_scroll) g_pv_scroll = g_pv_max_scroll;
        pv_paint();
    }
}

/* 左键点击: 中下格滚动条按点击位置比例跳转 */
static int shell_panel_click(void)
{
    extern void mouse_get_position(int16_t *x, int16_t *y);
    int16_t mx = 0, my = 0;
    mouse_get_position(&mx, &my);

    if (mx >= g_cmd_x1 - 8 && mx < g_cmd_x1 && g_cmd_max_scroll > 0 &&
        my >= g_cmd_y0 && my < g_cmd_y1) {
        int span = g_cmd_y1 - g_cmd_y0;
        g_cmd_scroll = (int)((long)g_cmd_max_scroll * (my - g_cmd_y0) / span);
        shell_draw_cmd_help();
        return 1;
    }
    if (mx >= g_pv_x1 - 8 && mx < g_pv_x1 && g_pv_max_scroll > 0 &&
        my >= g_pv_y0 && my < g_pv_y1) {
        int span = g_pv_y1 - g_pv_y0;
        g_pv_scroll = (int)((long)g_pv_max_scroll * (my - g_pv_y0) / span);
        pv_paint();
        return 1;
    }
    return 0;
}

/* 装饰重绘路径: 无条件收集 + 绘制(分辨率/主题变化后跟着重建) */
static void shell_draw_file_preview(void)
{
    if (g_cell_w <= 0) return;
    pv_collect();
    pv_paint();
}

/* 实时刷新: 节流 400ms, 内容签名不变则不画 */
static void shell_preview_tick(int force)
{
    extern uint64_t platform_get_time_us(void);
    uint64_t now;

    if (g_cell_w <= 0 || g_shell_w == 0) return;     /* 装饰还没画过: 等首帧 */
    now = platform_get_time_us();
    if (!force && g_pv_last_us != 0 && now - g_pv_last_us < PV_REFRESH_US) return;
    g_pv_last_us = now;

    pv_collect();
    if (!force && g_pv_drawn_valid && g_pv_hash == g_pv_drawn_hash) return;
    pv_paint();
}

/* 右侧 1/3 面板：竖线在 2/3 处切出【左 2/3 正文 | 右 1/3 面板】，
   右面板内部再【横向】均分成上/中/下三段(各占 1/3 高度)。
   线条只画顶栏以下的正文高度段——顶栏横贯整屏，不参与分栏。
   用 fbcon_fill_rect 一次跨环画完，不逐像素 syscall。 */
static void shell_draw_panes(void)
{
    int W = (int)g_shell_w, H = (int)g_shell_h;
    int x  = SHELL_CONTENT_RIGHT;           /* 2/3 竖线(正文右界) */
    int y0 = FB_EDGE_Y + FB_TOP_BAR_H;      /* 顶栏分隔线所在 y = 右面板上沿 */
    int y1 = H - SHELL_FRAME_GAP;           /* 底边框外沿 */
    int xr = W - SHELL_FRAME_GAP;           /* 右边框外沿 */
    if (y1 <= y0) return;

    /* 左 2/3 正文 | 右 1/3 面板 */
    if (x > 0 && x < W)
        fbcon_fill_rect(x, y0, SHELL_RULE_TH, y1 - y0, g_frame_rgb);

    /* 右侧面板上/中/下三等分(横线，只落在右面板内) */
    if (x < xr) {
        int h = (y1 - y0) / 3;
        if (h > 0) {
            fbcon_fill_rect(x, y0 + h,     xr - x, SHELL_RULE_TH, g_frame_rgb);
            fbcon_fill_rect(x, y0 + 2 * h, xr - x, SHELL_RULE_TH, g_frame_rgb);
        }
    }

    /* 上格：性能预览(CPU/内存 + 占用率波动图) */
    shell_draw_perf();

    /* 中格：常用命令速查 */
    shell_draw_cmd_help();

    /* 下格：文件预览(当前路径实时列表) */
    shell_draw_file_preview();
}

/* 右侧滚动条(轨道 + 滑块) */
#define SB_CP_TRACK  0x2502u      /* │ 轨道(1px 细线) */
#define SB_CP_THUMB  0x2503u      /* ┃ 滑块(2px 粗线) */
#define SB_CELL_W    (g_cell_w)   /* 半角字符格宽 */
#define SB_TRACK_RGB 0x006A3FA0u  /* 暗紫：槽 */
#define SB_THUMB_RGB 0x00C08CFFu  /* 亮紫：滑块 */

static void shell_draw_scrollbar(void)
{
    int top = FB_TEXT_TOP, bot = FB_TEXT_BOT;
    int span = bot - top;
    long max_top = 0, total = 0;
    fbcon_view_get(&max_top, &total);
    long view_top = max_top;
    if (total <= (long)g_shell_rows) {
        max_top = 0; total = g_shell_rows;
    } else {
        /* 视口上限, 末行留给输入行 */
        max_top = total - (long)g_shell_rows + 1;
    }
    int thumb_h;
    if (total <= (long)g_shell_rows)
        thumb_h = span;
    else {
        thumb_h = (int)((long)span * g_shell_rows / total);
        if (thumb_h < 4) thumb_h = 4;
    }
    int thumb_y;
    if (max_top == 0)
        thumb_y = bot - thumb_h;
    else
        /* 按视口位置映射滑块 */
        thumb_y = top + (int)((long)(bot - top - thumb_h) * view_top / max_top);

    /* 滚动条紧贴 2/3 分隔线左侧 */
    int sx = SHELL_CONTENT_RIGHT - 2 - SB_CELL_W;
    if (sx < 0) sx = 0;

    if (fbcon_char_width(SB_CP_TRACK) == 1 && fbcon_char_width(SB_CP_THUMB) == 1) {
        /* 字形路径: 逐行画字符格 */
        uint32_t track_c = SB_TRACK_RGB;
        uint32_t thumb_c = SB_THUMB_RGB;
        int th = thumb_h;
        if (th < g_cell_h) th = g_cell_h;         /* 滑块至少一行高 */
        int ty = thumb_y;
        if (ty + th > bot) ty = bot - th;
        if (ty < top) ty = top;
        for (int y = top; y + g_cell_h <= bot; y += g_cell_h) {
            int on = (y + g_cell_h / 2 >= ty && y + g_cell_h / 2 < ty + th);
            fbcon_draw_glyph(on ? SB_CP_THUMB : SB_CP_TRACK, sx, y,
                             on ? thumb_c : track_c, g_shell_bg);
        }
        return;
    }

    /* 回退路径: 1px 像素条 */
    int px = SHELL_CONTENT_RIGHT - 3;
    uint32_t track = SB_TRACK_RGB, thumb = SB_THUMB_RGB;
    for (int y = top; y < bot; y++)
        fbcon_putpixel(px, y, (y >= thumb_y && y < thumb_y + thumb_h) ? thumb : track);
}

/* 状态栏三段颜色 */
#define STATUS_TIME_RGB 0x00C08CFFu   /* 紫 */
#define STATUS_CPU_RGB  0x00FFD24Au   /* 黄 */
#define STATUS_MEM_RGB  0x0040E0E0u   /* 青 */

/* 状态栏: 三段局部刷新 */
void shell_refresh_status(void)
{
    if (g_status_anchor[0] == 0) return;  /* 整栏未绘制过 */
    int ry = shell_topbar_text_y();
    char line[40];

    int hh, mm, ss;
    time_get_now(&hh, &mm, &ss);
    time_format_hms(line, hh, mm, ss);
    if (strcmp(line, g_status_seg[0].prev) != 0) {
        shell_draw_status_seg(0, g_status_anchor[0], ry, line, STATUS_TIME_RGB);
        /* prev 是 char[32]、line 是 char[40]：strncpy(…, 31) 在被
           截断时【不补 NUL】，下一次 strcmp 就会越过 prev 读到相邻字段 —— UB，
           表现为状态栏"该变的没变/变了又变回去"，且极难定位。snprintf 必有终止。 */
        snprintf(g_status_seg[0].prev, sizeof(g_status_seg[0].prev), "%s", line);
    }

    int cpu = shell_cpu_usage_pct10();
    const char *cpu_lbl = "CPU占用率:";
    int cpu_len = 0; while (cpu_lbl[cpu_len]) cpu_len++;
    int k = 0; while (k < cpu_len) { line[k] = cpu_lbl[k]; k++; }
    shell_pct10_str(line + k, cpu);
    if (strcmp(line, g_status_seg[1].prev) != 0) {
        shell_draw_status_seg(1, g_status_anchor[1], ry, line, STATUS_CPU_RGB);
        snprintf(g_status_seg[1].prev, sizeof(g_status_seg[1].prev), "%s", line);
    }

    int mem = shell_mem_usage_pct10();
    const char *mem_lbl = "内存占用率:";
    int mem_len = 0; while (mem_lbl[mem_len]) mem_len++;
    k = 0; while (k < mem_len) { line[k] = mem_lbl[k]; k++; }
    shell_pct10_str(line + k, mem);
    if (strcmp(line, g_status_seg[2].prev) != 0) {
        shell_draw_status_seg(2, g_status_anchor[2], ry, line, STATUS_MEM_RGB);
        snprintf(g_status_seg[2].prev, sizeof(g_status_seg[2].prev), "%s", line);
    }

}

/* 顶栏: 分隔条 + 标题与菜单 + 右栏状态 */
static void shell_draw_topbar(void)
{
    uint32_t w = g_frame_rgb;          /* 菜单/顶栏文字颜色(随框线色) */
    int W = (int)g_shell_w;
    int g = FB_EDGE_Y;              /* 外框下一行 */
    int b = SHELL_RULE_TH;          /* 分隔线厚度 */
    int th = SHELL_FRAME_TH;
    int bar_y = g + FB_TOP_BAR_H;
    int xl = SHELL_FRAME_GAP;              /* 左边框外沿 */
    int xr = W - SHELL_FRAME_GAP - 1;      /* 右边框外沿 */

    shell_line_h(xl, xr + 1, bar_y, b, w);

    int tx = g + (6 * g_cell_w) / 8;
    int ty = shell_topbar_text_y();

    /* 标题六字母逐字着色 */
    static const uint32_t app_col[6] = {
        0x00FF3838u,  /* A 红 */
        0x00FF8C00u,  /* u 橙 */
        0x00FFE000u,  /* r 黄 */
        0x0038D838u,  /* a 绿 */
        0x003880FFu,  /* O 蓝 */
        0x00B44BFFu,  /* S 紫 */
    };
    const char *app = "AuraOS";
    for (int i = 0; app[i]; i++) {
        fbcon_draw_char(tx, ty, app[i], app_col[i], g_shell_bg);
        tx += g_cell_w;
    }
    tx += 2 * g_cell_w;

    for (int m = 0; m < TOPBAR_MENU_N; m++) {
        const char *s = g_topbar_menu[m].text;
        g_topbar_menu[m].x0 = tx;
        int ci = 0;
        while (s[ci]) {
            uint8_t c = (uint8_t)s[ci];
            if (c < 0x80) {
                fbcon_draw_char(tx, ty, (char)c, w, g_shell_bg);
                tx += g_cell_w; ci += 1;
            } else {
                uint32_t cp = 0; int adv = 1;
                if ((c & 0xE0) == 0xC0) { cp = c & 0x1F; adv = 2; }
                else if ((c & 0xF0) == 0xE0) { cp = c & 0x0F; adv = 3; }
                else { ci += 1; continue; }
                for (int j = 1; j < adv; j++) {
                    uint8_t d = (uint8_t)s[ci + j];
                    cp = (cp << 6) | (d & 0x3F);
                }
                fbcon_draw_glyph(cp, tx, ty, w, g_shell_bg);
                tx += 2 * g_cell_w;
                ci += adv;
            }
        }
        g_topbar_menu[m].x1 = tx;
        tx += 2 * g_cell_w;
    }

    /* 不画屏幕正中的竖分隔线：它从外框上沿贯穿到分隔线底边，
       恰好压在顶栏菜单文字（"缩放:zoom"）中间，看起来像一条穿过字的竖线。
       菜单项之间已有 2 格间距分组，无需额外中线；左右边框由 shell_draw_border 负责。 */

    char line[16];
    int ry = shell_topbar_text_y();
    int rx = W - g - (22 * g_cell_w) / 8;

    int hh, mm, ss;
    time_get_now(&hh, &mm, &ss);
    time_format_hms(line, hh, mm, ss);
    shell_draw_status_seg(0, rx, ry, line, STATUS_TIME_RGB);
    g_status_anchor[0] = rx;

    rx = g_status_seg[0].x0 - (18 * g_cell_w) / 8;
    int cpu = shell_cpu_usage_pct10();
    const char *cpu_lbl = "CPU占用率:";
    int cpu_len = 0; while (cpu_lbl[cpu_len]) cpu_len++;
    int k = 0; while (k < cpu_len) { line[k] = cpu_lbl[k]; k++; }
    shell_pct10_str(line + k, cpu);
    shell_draw_status_seg(1, rx, ry, line, STATUS_CPU_RGB);
    g_status_anchor[1] = rx;

    rx = g_status_seg[1].x0 - (30 * g_cell_w) / 8;
    int mem = shell_mem_usage_pct10();
    const char *mem_lbl = "内存占用率:";
    int mem_len = 0; while (mem_lbl[mem_len]) mem_len++;
    k = 0; while (k < mem_len) { line[k] = mem_lbl[k]; k++; }
    shell_pct10_str(line + k, mem);
    shell_draw_status_seg(2, rx, ry, line, STATUS_MEM_RGB);
    g_status_anchor[2] = rx;
}

/* 文本光标绘制/清除 */
#define CURSOR_STYLE_BAR 1   /* 1=竖线 0=下划线 */
#define CURSOR_BAR_W     1   /* 竖线宽度(px) */
void shell_draw_cursor(int x, int y, uint32_t color)
{
    int i, j;
#if CURSOR_STYLE_BAR
    for (i = 2; i < g_cell_h; i++)            /* 上下各留 2px */
        for (j = 0; j < CURSOR_BAR_W; j++)
            fbcon_putpixel(x + j, y + i, color);
#else
    for (j = 0; j < g_cell_w; j++)
        fbcon_putpixel(x + j, y + g_cell_h - 1, color);
#endif
}
void shell_clear_cursor(int x, int y)
{
    int i, j;
#if CURSOR_STYLE_BAR
    /* 一次批量铺回背景(ring3 下逐像素 putpixel 等于一次 syscall, 且纯色会盖掉背景图) */
    if (g_cell_h > 2) fbcon_fill_bg_dim_rect(x, y + 2, CURSOR_BAR_W, g_cell_h - 2, 320u);
#else
    fbcon_fill_bg_dim_rect(x, y + g_cell_h - 1, g_cell_w, 1, 320u);
#endif
    (void)i; (void)j;
}

/* 【ring3 光标自闪】内核 fbcon_cursor_tick 的绘制钩子在 ring3 注册不上
   (蹦床空实现) ⇒ 内核只翻状态不画像素, 光标静止。应用自驱 500ms 翻转,
   与状态栏自刷新同思路。ring0 下内核钩子有效, 由 shell_blink_reset 的
   调用方按 CS.RPL 门控, 不双重翻转。 */
extern int fbcon_get_cursor_x(void);
extern int fbcon_get_cursor_y(void);
static uint64_t g_blink_last_us;
static int      g_blink_on;
static int      g_blink_lx = -1, g_blink_ly = -1;

void shell_blink_tick(void)
{
    uint64_t now = platform_get_time_us();
    /* 节流在前: 光标坐标是跨环 syscall, 只在建相位/翻转时取,
       不能每轮空闲都查(同状态栏节流的"假忙"教训)。 */
    if (g_blink_last_us != 0 && now - g_blink_last_us < 500000ULL) return;
    int cx = fbcon_get_cursor_x();
    int cy = fbcon_get_cursor_y();
    if (g_blink_last_us == 0) {
        /* reset 后首轮: 立即画光标(输入期间保持可见), 以此刻为翻转基准 */
        g_blink_last_us = now;
        if (cy >= 0 && cy < (int)g_shell_rows) {
            shell_draw_cursor(PX_G(cx), PY_G(cy), g_shell_fg);
            g_blink_on = 1;
            g_blink_lx = cx;
            g_blink_ly = cy;
        }
        return;
    }
    g_blink_last_us = now;
    /* 擦旧位置, 防光标移动后留残影(lx/ly 只在视口内记录, 擦除安全) */
    if (g_blink_on && g_blink_lx >= 0 &&
        (g_blink_lx != cx || g_blink_ly != cy))
        shell_clear_cursor(PX_G(g_blink_lx), PY_G(g_blink_ly));
    g_blink_on = !g_blink_on;
    if (cy >= 0 && cy < (int)g_shell_rows) {   /* 回看历史时视口外不画 */
        if (g_blink_on)
            shell_draw_cursor(PX_G(cx), PY_G(cy), g_shell_fg);
        else
            shell_clear_cursor(PX_G(cx), PY_G(cy));
        g_blink_lx = cx;
        g_blink_ly = cy;
    } else {
        g_blink_lx = -1;
        g_blink_ly = -1;
    }
}

/* 有输出/按键后重置相位: 擦掉已画的光标(此刻旧格尚未被新输出覆盖,
   擦除安全), 下一空闲轮立即在新位置重画。 */
void shell_blink_reset(void)
{
    if (g_blink_on && g_blink_lx >= 0)
        shell_clear_cursor(PX_G(g_blink_lx), PY_G(g_blink_ly));
    g_blink_on = 0;
    g_blink_last_us = 0;
    g_blink_lx = -1;
    g_blink_ly = -1;
}

/* 外壳装饰统一绘制入口 */
void shell_draw_decor(void)
{
    struct fbcon_canvas_info info;
    struct fbcon_metrics mt;
    fbcon_canvas_get(&info);
    g_shell_w = info.width;
    g_shell_h = info.height;
    fbcon_text_get(&g_shell_rows, &g_shell_fg, &g_shell_bg);

    /* 每帧从内核取回布局度量 */
    fbcon_get_metrics(&mt);
    g_cell_w     = mt.cell_w;
    g_cell_h     = mt.cell_h;
    g_edge_x     = mt.edge_x;
    g_edge_y     = mt.edge_y;
    g_text_pad_x = mt.text_pad_x;
    g_top_bar_h  = mt.top_bar_h;
    g_top_pad    = mt.top_pad;
    g_margin_y   = mt.margin_y;

    /* auto: 有背景图用深色框线(亮底可读), 无背景图用白色(黑底可读) */
    if (g_frame_auto)
        g_frame_rgb = 0x00FFFFFFu;   /* 默认白：开壁纸也不自动变深 */

    shell_draw_border();
    shell_draw_topbar();
    shell_draw_panes();
    shell_draw_scrollbar();
}

/* 顶栏菜单点击命中检测 */
static char g_topbar_pending_cmd[64];
const char *shell_topbar_hit(void)
{
    int16_t mx, my;
    mouse_get_position(&mx, &my);
    int bar_y0 = FB_EDGE_Y;
    int bar_y1 = FB_EDGE_Y + FB_TOP_BAR_H;
    if (my < bar_y0 || my > bar_y1) return NULL;
    for (int m = 0; m < TOPBAR_MENU_N; m++) {
        if (mx >= g_topbar_menu[m].x0 && mx < g_topbar_menu[m].x1) {
            const char *t = g_topbar_menu[m].text;
            const char *colon = strchr(t, ':');
            const char *cmd = (colon && colon[1]) ? colon + 1 : t;
            strncpy(g_topbar_pending_cmd, cmd, sizeof(g_topbar_pending_cmd) - 1);
            g_topbar_pending_cmd[sizeof(g_topbar_pending_cmd) - 1] = '\0';
            return g_topbar_pending_cmd;
        }
    }
    return NULL;
}

/* 顶栏菜单动作执行, 其它命令回退终端 */
/* 只投递命令, 由终端主循环执行 */
static char g_topbar_posted[64];

void shell_post_cmd(const char *cmd)
{
    if (!cmd || !cmd[0]) return;
    strncpy(g_topbar_posted, cmd, sizeof(g_topbar_posted) - 1);
    g_topbar_posted[sizeof(g_topbar_posted) - 1] = '\0';
}

/* 终端主循环取走待执行命令 */
int shell_take_posted(char *buf, int cap)
{
    if (!g_topbar_posted[0]) return 0;
    if (buf && cap > 0) {
        strncpy(buf, g_topbar_posted, (size_t)cap - 1);
        buf[cap - 1] = '\0';
    }
    g_topbar_posted[0] = '\0';
    return 1;
}

void shell_topbar_exec(const char *cmd)
{
    /* 菜单命令统一交终端命令系统执行 */
    if (!cmd || !cmd[0]) return;
    shell_post_cmd(cmd);
}
