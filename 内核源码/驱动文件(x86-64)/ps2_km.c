// ============================================================================
/* 注释规则：二字词语，四字成语，五字短语，极简明了，只述所为，不作解释。 */
// 键盘鼠标输入核心 (独立文件)
//
// 现代机器(笔记本/台式)的键盘鼠标均为 USB 接口, 真机(Y9000P 2023)与虚拟机
// 统一走 usb_xhci.c 的 xHCI + HID 路径:
//   - USB 键盘:  usb_xhci.c 枚举 HID boot 键盘 → 解析 8 字节报告 → 转 PS/2
//                Set1 扫描码 → 喂本文件的 keyboard_process_scancode。
//   - USB 鼠标:  usb_xhci.c 枚举 HID boot 鼠标 → 解析 3 字节相对包 → 填
//                mouse_state(位移/按钮)。
//
// 本文件(k46 重构): 核心【键盘扫描码→ASCII→上层回调】逻辑 + 鼠标状态机,
// 供 usb_xhci.c(USB 路径) 与 PS/2 直接路径共用。
//
// 双路径支持:
//   - USB 键盘/鼠标:   usb_xhci.c 枚举 HID boot 设备 → 解析报告 → 喂本文件状态机。
//   - PS/2 键盘/鼠标:  VirtualBox/Oracle 等虚拟机模拟 PS/2 控制器(usb=off 时
//                      无 xHCI, PS/2 是确定可用路径)。keyboard_mouse_init 启用
//                      8042 键盘(IRQ1)+鼠标(IRQ12)数据流; IRQ1 handler 与每帧
//                      ps2_input_poll 均读 0x60 键盘字节喂 keyboard_process_scancode。
// ============================================================================

#include <stdint.h>
#include <stdbool.h>
#include <string.h>
#include "Aura内核唯一总契约头.h"

// 本驱动依赖的外部接口声明
/* 【删除死声明】原在此 extern 声明 irq_unmask(uint8_t)，但全仓
   无任何调用（IRQ1/IRQ12 的解除屏蔽在 中断初始化.c 的 mask 逻辑里统一处理，
   且 中断初始化.c 自己的 irq_unmask 也零调用）。声明留着只会让人误以为
   本驱动会解屏蔽 —— 删除。 */
/* [解耦] 鼠标钳位只需"屏幕真实尺寸", 它来自 fbcon(帧缓冲驱动), 与窗口管理
   无实质关系——原直连 wm_get_screen_size, 为窗口管理迁用户态服务清除此误耦合。 */
extern int fbcon_get_fb_info(uint32_t *width, uint32_t *height, uint32_t *pitch, uint32_t **virt);
/* 单调时间(µs), 用于鼠标半包超时重同步(与 time_rt.c / aura加载器.c 同一接口) */
extern uint64_t 平台_取微秒(void);

/* ---------- 8042 (PS/2 控制器) I/O 原语 ---------- */
static inline uint8_t ps2_inb(uint16_t port) {
    uint8_t v;
    __asm__ __volatile__("inb %%dx, %%al" : "=a"(v) : "d"(port));
    return v;
}
static inline void ps2_outb(uint16_t port, uint8_t v) {
    __asm__ __volatile__("outb %%al, %%dx" : : "a"(v), "d"(port));
}
/* 加超时——EFI 固件接管 8042 后状态位可能长期不变(实测 VBox 偶发),
   原死等让 BSP 在启动期永久卡死(与串口死等同类的"偶然卡住"根因)。
   上限与 VGA初始化.c  的键盘/鼠标等待一致(100 万次 pause)。 */
static void ps2_wait_input(void)  {
    uint32_t t = 0;
    while (ps2_inb(0x64) & 0x02) { if (++t > 1000000u) break; }
}
static void ps2_wait_output(void) {
    uint32_t t = 0;
    while (!(ps2_inb(0x64) & 0x01)) { if (++t > 1000000u) break; }
}

/* 向 AUX(鼠标)端口发命令字节 */
static void ps2_aux_write(uint8_t b) {
    ps2_wait_input();
    ps2_outb(0x64, 0xD4);
    ps2_wait_input();
    ps2_outb(0x60, b);
}
static uint8_t ps2_aux_read_resp(void) {
    ps2_wait_output();
    return ps2_inb(0x60);
}

/* 滚轮累计值由用户态 `mouse_get_wheel_delta()` 取走并清零。 */
void mouse_wheel_push(int8_t dz);

/* ---------- 鼠标包状态机 ---------- */
static uint8_t m_pkt[3];
static int m_stage = 0;
static uint64_t m_last_us = 0;                 /* 上一字节到达时刻(µs) */
#define MOUSE_BYTE_GAP_US     5000ULL          /* 包内字节是连续发出的(µs 级), 超过 5ms 视为新包边界 */

/* 喂一个 AUX 数据字节, 凑齐 3 字节后上报鼠标状态
   byte0: bit3=标志(必为1), bit4/5=X/Y 符号(9 位位移的第 9 位), bit6/7=溢出,
          bit0/1/2=左/右/中键
   byte1: dx 低 8 位   byte2: dy 低 8 位(正=向上, 见下)
   修复"鼠标向下移指针反而向上/偶尔乱走/经常不走":
     ①【Y 轴方向】PS/2 规范里 Y 字节的正方向是【向上】(与数学坐标一致),
        而屏幕坐标 Y 向下增大 —— 原样累加会整体垂直反相(实测: 向下推指针向上)。
        这里取反后再交给 mouse_update_state(它内部 += , 对 USB HID 的
        "正=向下"报文才是正确的, 故只在 PS/2 这一侧取反)。
     ②【半包超时】8042 输出缓冲只有 1 字节, 排空不及时就丢字节 → 3 字节包错位,
        此后 m_stage 永远卡在半包上(凑不出包 → 指针不动)或错位配对出垃圾 dx/dy
        (→ 指针乱跳)。原实现只在"首字节 bit3=1"时重同步, 卡在 stage 1/2 时
        无法自愈。现按包内字节间隔(5ms)判包边界并重同步。 */
static void mouse_feed_byte(uint8_t b) {
    uint64_t now = 平台_取微秒();
    /* 半包过期: 丢字节后 m_stage 可能卡在 1/2, 只有超时才自愈。原阈值 50ms 在
       "渲染卡住 → 8042 只缓存 1 字节 → 连续丢字节" 时恢复太慢, 期间错位配对出的
       垃圾 dx/dy 会让指针乱跳。这里按【包内字节连续、包间有间隔】的物理特征,
       5ms 无后继字节即判为本包结束, 把 m_stage 归零等下一个合法首字节。 */
    if (m_stage != 0 &&
        (now - m_last_us) > MOUSE_BYTE_GAP_US) m_stage = 0;
    m_last_us = now;

    if (m_stage == 0) {
        if (!(b & 0x08)) return;   /* 首字节 bit3 必为 1, 否则丢弃 */
        m_pkt[0] = b; m_stage = 1;
    } else if (m_stage == 1) {
        m_pkt[1] = b; m_stage = 2;
    } else {
        m_pkt[2] = b; m_stage = 0;
        uint8_t flags = m_pkt[0];
        /* PS/2 位移是【9 位补码】: 低 8 位在数据字节, 第 9 位(符号)在 flags 的
           bit4(X)/bit5(Y)。原实现直接 (int8_t) 截断 —— |位移| >= 128 时数据字节
           回绕(如 +200 读成 -56), 快速移动时方向反转 → 指针"原地乱晃";
           缓慢移动(|位移| < 128)恰好不出错, 所以现象只在快速大幅移动时出现。
           这里按 9 位解码: 拼上符号位后做 9 位符号扩展。 */
        int16_t dx = (int16_t)((uint16_t)m_pkt[1] | ((flags & 0x10) ? 0x100u : 0u));
        int16_t dy = (int16_t)((uint16_t)m_pkt[2] | ((flags & 0x20) ? 0x100u : 0u));
        if (dx & 0x100) dx = (int16_t)(dx - 0x200);
        if (dy & 0x100) dy = (int16_t)(dy - 0x200);
        /* 溢出位(bit6=X/bit7=Y): 真位移超出 9 位可表示范围 → 按符号钳到 ±255。
           直接丢弃会让指针在高速段"卡住不动", 钳位仍能保持移动方向。 */
        if (flags & 0x40) dx = (dx < 0) ? -255 : 255;
        if (flags & 0x80) dy = (dy < 0) ? -255 : 255;
        uint8_t buttons = flags & 0x07;      /* bit0=左 bit1=右 bit2=中 */
        mouse_update_state(dx, (int16_t)(-dy), buttons);   /* PS/2: 正=上 → 取反成屏幕坐标 */
        /* 标准 3 字节 PS/2 包没有滚轮字节（IntelliMouse 需魔数序列启用 4 字节包，
         * 在 VirtualBox 的 8042 模拟上会打乱现有状态机）。中键按住 + 上下移动
         * 作为回退输入：每 8 像素一档，走同一条滚轮事件链路。USB HID 有真滚轮时
         * 也可直接调 mouse_wheel_push()，两者累加到同一个累计值。 */
        if (buttons & 0x04) {
            static int s_wheel_rem;
            s_wheel_rem += (int)(-dy);
            if (s_wheel_rem > 64) s_wheel_rem = 64;
            if (s_wheel_rem < -64) s_wheel_rem = -64;
            while (s_wheel_rem >= 8) { mouse_wheel_push(1);  s_wheel_rem -= 8; }
            while (s_wheel_rem <= -8) { mouse_wheel_push(-1); s_wheel_rem += 8; }
        }
    }
}

// ============================================================================
// 键盘鼠标输入核心 (扫描码→ASCII / 鼠标状态)
// ============================================================================

// 扫描码表
static const char scancode_to_ascii[] = {
    0,  27, '1', '2', '3', '4', '5', '6', '7', '8', '9', '0', '-', '=', '\b',
    '\t', 'q', 'w', 'e', 'r', 't', 'y', 'u', 'i', 'o', 'p', '[', ']', '\n',
    0,  'a', 's', 'd', 'f', 'g', 'h', 'j', 'k', 'l', ';', '\'', '`',
    0,  '\\', 'z', 'x', 'c', 'v', 'b', 'n', 'm', ',', '.', '/', 0,
    '*', 0,  ' ', 0,  0,  0,  0,  0,  0,  0,  0,  0,  0,  0,  0,  0,
};

static const char scancode_to_ascii_shift[] = {
    0,  27, '!', '@', '#', '$', '%', '^', '&', '*', '(', ')', '_', '+', '\b',
    '\t', 'Q', 'W', 'E', 'R', 'T', 'Y', 'U', 'I', 'O', 'P', '{', '}', '\n',
    0,  'A', 'S', 'D', 'F', 'G', 'H', 'J', 'K', 'L', ':', '"', '~',
    0,  '|', 'Z', 'X', 'C', 'V', 'B', 'N', 'M', '<', '>', '?', 0,
    /* 补齐到与 ascii 表相同的安全范围（0x39）：
       0x37 小键盘 '*'、0x38 无输出、0x39 空格。原表只有 55 项（到 0x36），
       而调用点用 ascii 表长度(71)做判据 → 按住 Shift 敲 Space 会越界读。 */
    '*', 0, ' ',
};

/* 键盘状态( 上移到 e0_map 之前, 让 kbd_emit_independent_nav 能判 Alt 修饰键) */
static struct {
    bool shift_pressed;
    bool ctrl_pressed;
    bool alt_pressed;
    bool capslock_on;
    bool numlock_on;       /* 数字键盘锁存状态, 默认开→小键盘出数字 */
    bool extended_scancode;
} keyboard_state = { .numlock_on = 1 };

/* E0 扩展扫描码 (Set1) → VT100 转义序列。数字键盘方向键/导航键/编辑键
   都带 0xE0 前缀, 原生未处理导致这些键完全无响应。映射到标准 VT100
   转义串, 终端模块可识别。返回序列长度, 0 表示无映射。 */
static const struct { uint8_t sc; const char *seq; } e0_map[] = {
    {0x47, "\x1b[H"},   /* Home */
    {0x48, "\x1b[A"},   /* 上箭头 */
    {0x49, "\x1b[5~"},  /* PgUp */
    {0x4B, "\x1b[D"},   /* 左箭头 */
    {0x4D, "\x1b[C"},   /* 右箭头 */
    {0x4F, "\x1b[F"},   /* End */
    {0x50, "\x1b[B"},   /* 下箭头 */
    {0x51, "\x1b[6~"},  /* PgDn */
    {0x52, "\x1b[2~"},  /* Insert */
    {0x53, "\x1b[3~"},  /* Delete (数字键盘 Backspace) */
};

/* 独立方向键簇(数字键盘左侧倒 T 形那一组: Home/↑/PgUp/←/→/End/↓/PgDn/Ins/Del)。
   这些键在 PS/2 中带 0xE0 前缀, 与同名扫描码但不带 E0 的小键盘键是两套完全不同的
   物理键。本函数只服务这一组独立方向键: 永远输出 VT100 序列, 不受 NumLock 影响,
   与小键盘逻辑完全独立(不调用 kbd_emit_numpad)。命中返回 1, 未命中返回 0。 */
static void kbd_ring_puts(const char *s);   /* 前向声明, 定义见下方 */
static void kbd_ring_put(char c);            /* 前向声明, 定义见下方 */
static int kbd_emit_independent_nav(uint8_t scancode)
{
    /* Alt+↑/↓ → xterm 修饰序列 \e[1;3A / \e[1;3B(滚动视口)。 */
    if (keyboard_state.alt_pressed && (scancode == 0x48 || scancode == 0x50)) {
        kbd_ring_puts(scancode == 0x48 ? "\x1b[1;3A" : "\x1b[1;3B");
        return 1;
    }
    for (unsigned i = 0; i < sizeof(e0_map)/sizeof(e0_map[0]); i++) {
        if (e0_map[i].sc == scancode) {
            kbd_ring_puts(e0_map[i].seq);
            return 1;
        }
    }
    return 0;
}

/* 数字键盘(NumLock 感知)。这里只处理小键盘自身那一组键, 与小键盘左侧的独立
   方向键簇是两套完全不同的物理键, 逻辑完全独立:
   - 数字/小数点(扫描码 0x47..0x53 不带 E0 前缀时): NumLock 开启→数字, 关闭→
     本键盘自身的方向/导航序列(用本函数自带的映射表, 不依赖 kbd_emit_independent_nav)
   - 运算符/回车(0x35/0x37/0x4A/0x4E/0x1C): 不受 NumLock 影响, 直接发字符
   命中返回 1, 未命中返回 0。 */
static int kbd_emit_numpad(uint8_t sc, bool pressed)
{
    /* 小键盘数字/小数点: NumLock 开→数字; 关→本键盘自带的方向/导航序列 */
    static const struct { uint8_t sc; char ch; const char *seq; } digits[] = {
        {0x47,'7',"\x1b[H"},   /* Home */
        {0x48,'8',"\x1b[A"},   /* 上 */
        {0x49,'9',"\x1b[5~"},  /* PgUp */
        {0x4B,'4',"\x1b[D"},   /* 左 */
        {0x4D,'6',"\x1b[C"},   /* 右 */
        {0x4F,'1',"\x1b[F"},   /* End */
        {0x50,'2',"\x1b[B"},   /* 下 */
        {0x51,'3',"\x1b[6~"},  /* PgDn */
        {0x52,'0',"\x1b[2~"},  /* Ins */
        {0x53,'.',"\x1b[3~"},  /* Del */
    };
    for (unsigned k = 0; k < sizeof(digits)/sizeof(digits[0]); k++) {
        if (digits[k].sc == sc) {
            if (pressed) {
                if (keyboard_state.numlock_on) kbd_ring_put(digits[k].ch);
                else kbd_ring_puts(digits[k].seq);
            }
            return 1;
        }
    }
    /* 数字键盘运算符 + 回车(仅小键盘有, NumLock 不影响) */
    static const struct { uint8_t sc; char ch; } ops[] = {
        {0x35,'/'},{0x37,'*'},{0x4A,'-'},{0x4E,'+'},{0x1C,'\n'},
    };
    for (unsigned k = 0; k < sizeof(ops)/sizeof(ops[0]); k++) {
        if (ops[k].sc == sc) {
            /* 主键盘 '/' 与小键盘共用 0x35: Shift+/ 应输出 '?'(ASCII 表已是 '?'),
               交回调用方走 ASCII 路径, 不能在这里短路成 '/'(S3 修复) */
            if (sc == 0x35 && keyboard_state.shift_pressed) return 0;
            if (pressed) kbd_ring_put(ops[k].ch);
            return 1;
        }
    }
    return 0;
}

/* E0 扩展前缀挂起标志: 收到 0xE0 后置位, 下一字节按 E0 扩展集处理。
   挂起超过 10ms 仍未等到后继字节(8042 只有 1 字节缓冲, 会丢字节)即解除,
   否则后续普通键全走 E0 分支被静默吞掉。 */
static bool    kbd_e0_pending = false;
static uint64_t kbd_e0_us = 0;
/* E1 序列剩余待吞字节: Pause/Break 固定发 E1 1D 45 E1 9D C5,
   只吞 E1 本身会让 0x45 翻转 NumLock、0x1D 虚假按下 Ctrl(S2 修复) */
static int kbd_e1_skip = 0;

/* 键盘 ASCII 字符环形缓冲区 (供终端模式 kbd_read_char 读取)。
   keyboard_process_scancode 按下键时写入, kbd_read_char 消费。
   大小 256 字节 (ring[255] 为满标志位, 实际容量 255)。 */
#define KBD_RING_SIZE 256
static char kbd_ring[KBD_RING_SIZE];
static volatile int kbd_ring_head = 0;  /* 写入位置 (producer: keyboard_process_scancode) */
static volatile int kbd_ring_tail = 0;  /* 读取位置 (consumer: kbd_read_char_ps2) */

static void kbd_ring_put(char c) {
    int next = (kbd_ring_head + 1) % KBD_RING_SIZE;
    if (next != kbd_ring_tail) {        /* 未满才写, 满则丢弃 */
        kbd_ring[kbd_ring_head] = c;
        kbd_ring_head = next;
    }
}

static void kbd_ring_puts(const char *s) {
    /* all-or-nothing: ring 剩余空间不足时整条丢弃(G3)。
       半截 VT100 序列(\x1b[1;3)会被终端解析器当转义参数,
       吞掉下一个按键的普通字符。 */
    int len = 0;
    while (s[len]) len++;
    int used = (kbd_ring_head - kbd_ring_tail + KBD_RING_SIZE) % KBD_RING_SIZE;
    if (KBD_RING_SIZE - used - 1 < len) return;
    for (int i = 0; i < len; i++) kbd_ring_put(s[i]);
}

/* 从 PS/2 键盘环形缓冲区读一个字符。无数据返回 -1。
   供 运行库桩.c 的 kbd_read_char 在 COM1 不可用时回退使用。
   每次读取前自动 poll 一次 8042 控制器，确保最新按键进入缓冲区。 */
int kbd_read_char_ps2(void) {
    extern void ps2_input_poll(void);
    /* 每次 kbd_read_char 之前先主动 poll 一次 8042, 把硬件缓冲区的扫描码
       喂入 keyboard_process_scancode → ring buffer。

       之前的"纯依赖 IRQ1 中断"在 VirtualBox 下不可靠: VM GUI 窗口虽获焦,
       宿主键盘事件经 PS/2 注入 VM 后, IRQ1 触发但 keyboard_handle_interrupt
       读 status 时 8042 OBF 偶发未置 1(IRQ 信号和数据到达竞态) → 数据被丢弃,
       ring 永远空, GUI 模式按什么键都没反应。

       主动 poll 解决了竞态——poll 读到 OBF 就读 0x60, 不依赖 IRQ1 时机。
        担心的"垃圾字节刷屏"实测并不发生 (ps2_input_poll 内部 status&0x01
       检查后再读 0x60, 无数据时直接 return), 故不再有任何调试打印污染
       终端命令行（[KBDDBG] 调试行已移除, 它曾污染提示符行导致光标错位）。 */
    /* 主动 poll 一次 — 把 IRQ1 漏掉的字节也收进来。频率=终端模块 kbd_read_char
       调用频率(GUI 终端无键盘时约 100-200 万次/秒), 但 ps2_input_poll 内 status
       检查后若无 OBF 直接返回, 不耗 CPU, 不刷屏。 */
    ps2_input_poll();
    if (kbd_ring_tail == kbd_ring_head) return -1;
    char c = kbd_ring[kbd_ring_tail];
    kbd_ring_tail = (kbd_ring_tail + 1) % KBD_RING_SIZE;
    return (int)(unsigned char)c;
}

// 鼠标状态 (由 usb_xhci.c 的 USB 鼠标枚举填充)
// 【补全】原实现把 x/y 声明为两个 int16_t，再用 __atomic_* 强转 x 的地址
//   做 32 位读写。两个问题：
//   ① 结构体的最大成员对齐只有 2，"x 排首位保证 4 字节对齐"不成立 ——
//      __atomic 对 uint32_t* 假定 4 对齐，落在 4n+2 且跨 cache line 时
//      原子性没有保证。现在直接用 uint32_t 字段 + aligned(4)。
//   ② 只把"写"和"用户态读"改成原子，mouse_update_state 里的
//      "读 x/y → 累加 → 写回"仍是普通读 + 非原子 RMW。PS/2 路径与 USB
//      路径是两个真实生产者，普通读会撕裂，且 32 位原子写防不了丢失更新。
//      下面用 CAS 循环完成整个读-改-写。
static struct {
    uint32_t xy;        /* 低 16 位 = x, 高 16 位 = y */
    bool present;
    uint8_t buttons;
} __attribute__((aligned(4))) mouse_state = {0};

static void mouse_pos_store(int16_t x, int16_t y) {
    uint32_t packed = (uint32_t)(uint16_t)x | ((uint32_t)(uint16_t)y << 16);
    __atomic_store_n(&mouse_state.xy, packed, __ATOMIC_RELAXED);
}
static void mouse_pos_load(int16_t *x, int16_t *y) {
    uint32_t packed = __atomic_load_n(&mouse_state.xy, __ATOMIC_RELAXED);
    *x = (int16_t)(packed & 0xFFFF);
    *y = (int16_t)(packed >> 16);
}

/* 累加位移并钳位：整个读-改-写用 CAS 保证双生产者下不丢更新。
   __atomic_compare_exchange_n 在失败时把 *expected 更新为内存中的最新值，
   直接用它重算即可，无需重新 load。 */
static void mouse_pos_add_delta(int16_t dx, int16_t dy, int max_w, int max_h) {
    if (max_w < 1) max_w = 1;
    if (max_h < 1) max_h = 1;
    uint32_t old = __atomic_load_n(&mouse_state.xy, __ATOMIC_RELAXED);
    for (;;) {
        int32_t nx = (int32_t)(int16_t)(old & 0xFFFFu) + dx;
        int32_t ny = (int32_t)(int16_t)(old >> 16) + dy;
        if (nx < 0) nx = 0;
        if (ny < 0) ny = 0;
        if (nx > max_w - 1) nx = max_w - 1;
        if (ny > max_h - 1) ny = max_h - 1;
        uint32_t next = (uint32_t)(uint16_t)nx | ((uint32_t)(uint16_t)ny << 16);
        uint32_t expected = old;
        if (__atomic_compare_exchange_n(&mouse_state.xy, &expected, next, 0,
                                        __ATOMIC_RELAXED, __ATOMIC_RELAXED))
            return;
        old = expected;
    }
}

// 回调函数
static void (*keyboard_callback)(uint8_t scancode, char ascii, bool pressed) = NULL;
static void (*mouse_callback)(int16_t dx, int16_t dy, uint8_t buttons) = NULL;
static void (*mouse_wheel_callback)(int8_t dz) = NULL;

/* S1 修复: poll 的关中断窗口标志与回调延迟队列。
   关中断区内跑渲染级回调会把 cli 窗口拉到毫秒级(时钟中断丢失/键盘饿死),
   窗口内只记录事件, popfq 后统一回调。 */
static int      g_ps2_in_poll = 0;
static int16_t  g_cb_dx, g_cb_dy;
static uint8_t  g_cb_btn;
static int      g_cb_pending;
static int8_t   g_cb_dz;
static int      g_cb_dz_pending;

// 处理扫描码 (USB 键盘与历史 PS/2 键盘共用此核心)
// 输入: 标准 PS/2 Set1 扫描码(最高位 0x80 表示断码/释放)
void keyboard_process_scancode(uint8_t scancode) {
    /* E0/E1 扩展前缀: 注意 0xE0/0xE1 的 bit7 为 1, 若先做断码掩码(scancode & 0x80)
       会把 0xE0 误当断码清成 0x60, 前缀永远识别不到 → 独立方向键被当成小键盘数字。
       故前缀检查必须放在断码掩码【之前】。 */
    if (scancode == 0xE0) {
        kbd_e0_pending = true;
        kbd_e0_us = 平台_取微秒();
        return;
    }
    if (scancode == 0xE1) {   /* Pause/Break: 吞掉 E1 及后 6 字节(1D 45 E1 9D C5) */
        kbd_e1_skip = 6;
        return;
    }
    if (kbd_e1_skip > 0) {    /* E1 序列剩余字节一律丢弃 */
        kbd_e1_skip--;
        return;
    }
    /* E0 挂起超时解除(G2): 丢字节后悬挂会让后续无关键被误判成扩展键 */
    if (kbd_e0_pending && (平台_取微秒() - kbd_e0_us) > 10000)
        kbd_e0_pending = false;

    bool pressed = true;
    if (scancode & 0x80) {
        pressed = false;
        scancode &= 0x7F;
    }

    if (kbd_e0_pending) {
        kbd_e0_pending = false;
        /* 右 Ctrl/右 Alt 作为修饰键状态 */
        if (scancode == 0x1D) {
            keyboard_state.ctrl_pressed = pressed;
            return;
        }
        if (scancode == 0x38) {
            keyboard_state.alt_pressed = pressed;
            return;
        }
        /* E0 扩展键先判导航(独立方向/导航键簇 0x47..0x53 始终发 VT100,
           不受 NumLock 影响), 再判数字键盘(运算符/回车)。原顺序反了: 先走
           kbd_emit_numpad 会把独立方向键当成小键盘数字(NumLock 开时输出数字字符),
           导致独立方向键被 NumLock 控制。 */
        /* E0 分支先判独立方向键簇(0x47..0x53, 带 E0 前缀, 永远发 VT100,
           不受 NumLock 影响), 再判数字键盘运算符/回车(E0 前缀, 如 KP / + Enter)。
           独立方向键与小键盘键是两套不同的物理键, 用各自专属函数, 互不关联。 */
        if (pressed && kbd_emit_independent_nav(scancode)) return;
        if (pressed && kbd_emit_numpad(scancode, true)) return;
        return;
    }

    // 处理修饰键
    if (scancode == 0x2A || scancode == 0x36) {
        keyboard_state.shift_pressed = pressed;
    } else if (scancode == 0x1D) {
        keyboard_state.ctrl_pressed = pressed;
    } else if (scancode == 0x38) {
        keyboard_state.alt_pressed = pressed;
    } else if (scancode == 0x3A && pressed) {
        keyboard_state.capslock_on = !keyboard_state.capslock_on;
    } else if (scancode == 0x45 && pressed) {
        keyboard_state.numlock_on = !keyboard_state.numlock_on;
        return;   /* NumLock 切换不产出字符 */
    }

    /* Ctrl+Alt+Q —— 紧急终止当前前台 .aua 应用(含终端模块本身,
       终止后由内核循环重载终端, 相当于"重启终端")。
       必须在 ASCII 转换/ring 写入之前拦截, 否则 'q' 会被喂给终端输入。
       EOI 已在 pic_irq_ack 提前发送(handle_irq 进入时), 故此处理直接长跳安全。 */
    if (pressed && scancode == 0x10 &&
        keyboard_state.ctrl_pressed && keyboard_state.alt_pressed) {
        extern void aura_app_request_abort(void);
        aura_app_request_abort();
        return;
    }

    /* Ctrl+C —— 请求中断当前命令(内核在下一 syscall 入口终止该应用,
       相当于 Ctrl+C 的正常语义); 不产生 'c' 字符输入。 */
    if (pressed && scancode == 0x2E && keyboard_state.ctrl_pressed) {
        extern volatile int g_user_int_request;
        g_user_int_request = 1;
        return;
    }

    /* Ctrl+Z —— 请求挂起当前应用(内核在下一 syscall 入口让该任务进入
       无限期阻塞, 由终端 bg/fg 恢复)。同样不产生 'z' 字符输入。 */
    if (pressed && scancode == 0x2C && keyboard_state.ctrl_pressed) {
        extern volatile int g_user_susp_request;
        g_user_susp_request = 1;
        return;
    }

    // 转换为ASCII
    /* 按【实际要用的那张表】的长度做判据。
       原实现用 `scancode < sizeof(scancode_to_ascii)` 通过后同时索引 shift 表，
       而 shift 表比 ascii 表短 → 按住 Shift 敲 Space/Alt/Caps/F1–F10 时越界读。
       现在：Shift 走 shift 表并按 shift 表长度判；否则按 ascii 表长度判。
       两张表都覆盖到 0x39；0x3B–0x46（F1–F10 等）在表内是 0 ⇒ 明确无输出。 */
    char ascii = 0;
    if (keyboard_state.shift_pressed) {
        if (scancode < sizeof(scancode_to_ascii_shift))
            ascii = scancode_to_ascii_shift[scancode];
    } else {
        if (scancode < sizeof(scancode_to_ascii))
            ascii = scancode_to_ascii[scancode];
    }
    if (keyboard_state.capslock_on && ascii >= 'a' && ascii <= 'z') {
        ascii = ascii - 'a' + 'A';
    }

    if (keyboard_callback) {
        keyboard_callback(scancode, ascii, pressed);
    }

    /* 普通路径(无 E0 前缀): 只可能是数字键盘键(0x47..0x53)或普通 ASCII 键。
       数字键盘键由 kbd_emit_numpad 处理(NumLock 感知); 独立方向键簇永远带 E0
       前缀, 不会走到这里。 */
    if (pressed && kbd_emit_numpad(scancode, true)) return;

    /* 按下键且有可打印/控制 ASCII 时写入环形缓冲区，供终端 kbd_read_char 读取 */
    if (pressed && ascii != 0) {
        kbd_ring_put(ascii);
    }
}

// 外部API (供 usb_xhci.c / PS/2 填充鼠标状态)
// dx/dy 用 int16: PS/2 位移是 9 位(-255..255), int8 装不下。
void mouse_update_state(int16_t dx, int16_t dy, uint8_t buttons) {
    /* 屏幕分辨率(clamp 用真实分辨率)
       不再"只取一次": 以前用 static ms_inited 缓存, 结果运行期
       改分辨率(fbcon_set_resolution)后鼠标仍按旧尺寸钳位 —— 指针会跑到新屏幕
       之外(看不见指针)。fbcon_get_fb_info 只是读 4 个结构体字段, 每次读代价
       可忽略, 换来"尺寸永远是当前值"。 */
    int ms_w = 1920, ms_h = 1080;
    {
        uint32_t sw = 0, sh = 0;
        if (fbcon_get_fb_info(&sw, &sh, 0, 0) == 0) {
            if (sw > 0) ms_w = (int)sw;
            if (sh > 0) ms_h = (int)sh;
        }
    }

    /* 【补全】整段读-改-写走 CAS：原先普通读 x/y + 原子写回，
       双生产者下既会撕裂也会丢失另一次更新（鼠标指针跳回旧位置）。
       PS/2 标准: Y 正值=向下(屏幕 y 向下增大)。 */
    mouse_pos_add_delta(dx, dy, ms_w, ms_h);
    mouse_state.buttons = buttons;
    mouse_state.present = true;

    if (g_ps2_in_poll) {
        /* 关中断窗口内: 只记录, 由 ps2_input_poll_ex 恢复中断后回调(S1) */
        g_cb_dx = dx; g_cb_dy = dy; g_cb_btn = buttons; g_cb_pending = 1;
    } else if (mouse_callback) {
        mouse_callback(dx, dy, buttons);
    }
}

/* 消费 AUX 命令应答并清空残留字节。
 * 8042 对 AUX 命令会回 0xFA(ACK)，0xF4 启用数据上报也如此。原实现只发不读，
 * ACK 留在输出缓冲里，随后被 ps2_input_poll 当作"鼠标数据首字节"：
 * 0xFA 的 bit3=1 恰好符合首字节判据 ⇒ 假右键(bit1) + 位移解析错位。
 *
 * 这里用【有限次、非阻塞】读取：有 OBF 才读，读不到就 pause 几次再看，
 * 最多 64 轮（绝不无限等待，避免 VirtualBox 下卡死）；读到 0xFA 即停。
 * 最后再把仍在缓冲里的残留字节读掉（最多 32 字节），保证初始化结束时
 * 输入缓冲干净，第一个真实鼠标包不会错位。 */
static void ps2_aux_consume_ack(void) {
    for (int i = 0; i < 64; i++) {
        uint8_t st = ps2_inb(0x64);
        if (st & 0x01) {
            uint8_t b = ps2_inb(0x60);
            if (b == 0xFA) break;          /* ACK 已消费 */
            continue;                      /* 其它残留字节一并丢弃 */
        }
        for (int k = 0; k < 16; k++) __asm__ __volatile__("pause");
    }
    for (int i = 0; i < 32; i++) {
        if (!(ps2_inb(0x64) & 0x01)) break;
        (void)ps2_inb(0x60);
    }
}

int keyboard_mouse_init(void) {
    /* 鼠标初始位置: 按实际分辨率取中心(原写死 960/540, 低分辨率下初始点在屏外) */
    {
        uint32_t sw = 1920, sh = 1080;
        if (fbcon_get_fb_info(&sw, &sh, 0, 0) == 0 && sw > 0 && sh > 0) {
            mouse_pos_store((int16_t)(sw / 2), (int16_t)(sh / 2));
        } else {
            mouse_pos_store(960, 540);
        }
    }

    /* VirtualBox/EFI 环境说明:
       - EFI 固件已接管 8042, OS 阶段读/写命令字节会无限等待卡死, 故不重初始化 8042。
       - 键盘 IRQ1 已 mask(中断初始化.c 路由 unmask→mask, 与鼠标 IRQ12 同理),
         字节统一由 ps2_input_poll 单一消费 —— IRQ1 与 poll 并存会双重消费
         8042 输出缓冲(同一扫描码被处理两次)→ 键入 'l' 变一堆 'l'。
       - 鼠标按现有设计走 poll(IRQ12 刻意 mask 防宿主蓝屏)。但必须先向 AUX 端口
         发 0xF4 启用鼠标数据流上报, 否则 8042 缓冲里没有鼠标字节、poll 读不到。
         应答用下方【有限次非阻塞】的 ps2_aux_consume_ack 消费，不调用会卡死的
         ps2_wait_output 死等。 */
    ps2_aux_write(0xF4);             /* 鼠标: Enable Data Reporting(AUX) */
    /* 必须把这条命令的 0xFA 应答消费掉，否则它会被当成鼠标包首字节 */
    ps2_aux_consume_ack();

    printk("键盘鼠标: PS/2 键盘(走poll)+鼠标(AUX 0xF4,走poll)已启用\n");
    return 0;
}

void keyboard_set_callback(void (*callback)(uint8_t scancode, char ascii, bool pressed)) {
    keyboard_callback = callback;
}

void mouse_set_callback(void (*callback)(int16_t dx, int16_t dy, uint8_t buttons)) {
    mouse_callback = callback;
}

void mouse_set_wheel_callback(void (*callback)(int8_t dz)) {
    mouse_wheel_callback = callback;
}

/* ---- 滚轮累计(G4: 原子 RMW —— PS/2 与 USB 两侧生产者 + 用户态消费者,
       原裸读改写会丢失更新, 滚轮偶尔多滚/少滚) ---- */
static int g_wheel_delta = 0;

void mouse_wheel_push(int8_t dz) {
    int v;
    for (;;) {
        v = __atomic_load_n(&g_wheel_delta, __ATOMIC_RELAXED);
        int nv = v + (int)dz;
        if (nv > 127) nv = 127;
        if (nv < -127) nv = -127;
        int expected = v;
        if (__atomic_compare_exchange_n(&g_wheel_delta, &expected, nv, 0,
                                        __ATOMIC_RELAXED, __ATOMIC_RELAXED))
            break;
    }
    if (g_ps2_in_poll) {
        g_cb_dz = (int8_t)(g_cb_dz + dz); g_cb_dz_pending = 1;   /* 窗口内延迟(S1) */
    } else if (mouse_wheel_callback) {
        mouse_wheel_callback(dz);
    }
}

/* 用户态每圈取一次：返回累计档数（正=向下滚），并把累计值清零。 */
int mouse_get_wheel_delta(void) {
    int zero = 0;
    return __atomic_exchange_n(&g_wheel_delta, zero, __ATOMIC_RELAXED);
}

void mouse_get_position(int16_t *x, int16_t *y) {
    mouse_pos_load(x, y);
}

// 每帧排空 8042 输出缓冲: 同时处理键盘与鼠标字节, 防止队列溢出。
// 键盘走主端口(status&0x20==0); 鼠标走 AUX 端口(status&0x20!=0)。
// 返回值: 本次读到并处理了 1 字节 → 1; 输出缓冲为空 → 0。
// : 由 void 改为返回 int, 调用方(桌面主循环)可【循环调用直到返回 0】
//   把缓冲真正排空。原先桌面每帧只调一次 = 每帧最多取 1 字节, 而 8042 输出
//   缓冲只有 1 字节深: 鼠标快速移动时(每包 3 字节, VBox 按宿主事件频率上报)
//   新字节直接覆盖未读字节 → 丢字节 → 鼠标包错位 → 指针乱走/不动。
//   终端模式本来就以极高频率反复调用本函数(kbd_read_char), 故"连续调用"不是
//   新模式; 此处只是把这个能力显式暴露给应用侧。
int ps2_input_poll_ex(void) {
    /* 鼠标字节的【单一消费源】= 本函数(需同时处理键盘/鼠标两路)。
       IRQ12 已 mask 不再产生鼠标中断, IRQ1 在 keyboard_handle_interrupt 已按
       bit5 过滤不抢鼠标字节 → 不再有并发生产者撕裂 m_pkt。只读一次 status 再
       判断, 避免 while 条件+循环体双重读取在并发读 0x60 时 status 与数据错配。
       修复【字符重复】: 真因是 VirtualBox 8042 模拟在 inb(0x60) 后
       OBF 清除有延迟——若用 while 连续排空, 下一轮 inb(0x64) 读到"旧"的 OBF=1,
       重复 inb(0x60) 拿到同一扫描码 → 键入 'l' 变 'll'/'lls'。故:
         (1) 每次调用【只读 1 字节】, 靠 kbd_read_char 高频循环自然排空;
         (2) 读后 spin 等 OBF 真正清空(有上限), 确保下次 poll 不再读到旧数据。 */
    unsigned long flags;
    __asm__ __volatile__("pushfq; popq %0; cli" : "=r"(flags) :: "memory");
    uint8_t status = ps2_inb(0x64);
    if (!(status & 0x01)) {               /* 输出缓冲空 */
        __asm__ __volatile__("pushq %0; popfq" :: "r"(flags) : "memory");
        return 0;
    }
    uint8_t b = ps2_inb(0x60);
    /* 修复【输入被饿死 / 指针一跳一跳】: 删除原"等 OBF 清空"长自旋
       (原为 10000 次 inb(0x64), 实测 ≈5ms —— 一个字节 5ms!)。
       原因: 8042 读数据口后 OBF 立即清零, 但【队列里还有字节时设备会马上装载 下一字节并重新置位 OBF】, 所以"等 OBF=0"在连续字节流(鼠标每帧 3 字节、
       快速移动时几十字节)场景下永远等不到, 每次都要跑满 10000 次端口读。
       实测后果: 桌面主循环每帧排空 128 字节 ≈ 636ms → 只跑 2 帧/秒, 输入排空
       被饿死, 指针表现为"隔一段距离一闪就到"。
       该自旋本是"防重复读到同一字节"的误诊产物 —— 字节重复的真实原因是
       IRQ1 与 poll 双消费同一字节, 已由 ioapic 屏蔽 IRQ1/IRQ12(单一消费源=
       本函数)根治(见 中断初始化.c ), 与 OBF 时序无关。
       这里只留极小间隔(8 次 pause, 纳秒级), 保证读数据口与下次读状态之间
       有硬件响应时间, 不再阻塞。 */
    for (int i = 0; i < 8; i++) __asm__ __volatile__("pause");
    /* 教训: process_scancode 必须在【关中断内】执行——21:50 版曾把它
       挪到开中断后, 时钟中断并发插入踩坏状态 → 终端反复异常重载 → fbcon 刷绿屏。 */
    if (status & 0x20) {
        g_ps2_in_poll++;                  /* 关中断窗口内: 回调只记录不执行(S1) */
        mouse_feed_byte(b);               /* AUX(鼠标)字节 */
        g_ps2_in_poll--;
    } else {
        keyboard_process_scancode(b);     /* 键盘字节 */
    }
    __asm__ __volatile__("pushq %0; popfq" :: "r"(flags) : "memory");
    /* 恢复中断后统一补发窗口内攒下的回调 —— 渲染级重活不再占用 cli 窗口 */
    if (g_cb_pending) {
        g_cb_pending = 0;
        if (mouse_callback) mouse_callback(g_cb_dx, g_cb_dy, g_cb_btn);
    }
    if (g_cb_dz_pending) {
        g_cb_dz_pending = 0;
        if (mouse_wheel_callback) mouse_wheel_callback(g_cb_dz);
        g_cb_dz = 0;
    }
    return 1;                             /* 本次消费了 1 字节 */
}

/* 兼容包装: 历史调用点(终端 kbd_read_char 等)沿用 void 版本语义 */
void ps2_input_poll(void) {
    (void)ps2_input_poll_ex();
}

uint8_t mouse_get_buttons(void) {
    return mouse_state.buttons;
}

bool keyboard_is_shift_pressed(void) {
    return keyboard_state.shift_pressed;
}

bool keyboard_is_ctrl_pressed(void) {
    return keyboard_state.ctrl_pressed;
}

bool keyboard_is_alt_pressed(void) {
    return keyboard_state.alt_pressed;
}

// IRQ1 键盘中断 handler(运行库桩.c:irq_1_handler 调用)。
// 读 0x64 状态, 若键盘数据就绪则读 0x60 喂扫描码状态机。
void keyboard_handle_interrupt(void) {
    uint8_t status = ps2_inb(0x64);
    if (!(status & 0x01)) return;        /* 输出缓冲空 */
    /* 【恢复】AUX(bit5) 保护。 曾为绕过"VirtualBox 键盘数据误标 bit5"
       的误诊而删除该过滤, 导致 IRQ1 会【抢读鼠标字节当扫描码】喂键盘 → 3 字节
       鼠标包被撕碎(m_pkt 错位 → dx/dy 变垃圾 → 指针乱跳"歪扭"或包凑不齐"不动")。
       现鼠标字节统一由桌面主循环每帧 ps2_input_poll 单一消费(已按 bit5 正确路由),
       IRQ1 只处理键盘字节不再触碰鼠标。若缓冲中是鼠标字节(bit5=1), 直接返回,
       留给 poll 排空, 不丢数据、不双写鼠标状态机。 */
    if (status & 0x20) return;           /* 缓冲中字节属 AUX(鼠标), 交给 poll */
    uint8_t b = ps2_inb(0x60);
    keyboard_process_scancode(b);
}
void mouse_handle_interrupt(void) {
    /* IRQ12: 读 AUX(鼠标)数据字节并喂状态机 */
    uint8_t status = ps2_inb(0x64);
    if (!(status & 0x01)) return;       /* 输出缓冲空, 无数据 */
    if (!(status & 0x20)) return;       /* 非鼠标(是键盘)数据 */
    uint8_t b = ps2_inb(0x60);
    mouse_feed_byte(b);
}

/* ==================== 驱动自注册 ====================
   不再由驱动管理器内置表点名；由本文件自己把初始化函数登记进运行时表。
   类别 2、优先级 20、延迟探测 0。 */
int 键盘鼠标_模块注册总线(void)
{
    extern int 驱动_自注册(const char *, int (*)(void), uint32_t, uint32_t, int);
    return 驱动_自注册("键盘鼠标驱动", keyboard_mouse_init, 2u, 20u, 0);
}

