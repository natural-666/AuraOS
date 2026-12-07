//! # Aura 运行时 2.0
//!
//! 桌面 2.0 与各应用 2.0 **共用**的平台层。这里只放"和内核打交道"的东西，
//! 不含任何界面逻辑：
//!
//! ```text
//!   Aura图形引擎2.0     ← 纯逻辑：场景树/布局/光栅化（no_std，不碰内核）
//!   Aura运行时2.0       ← 内核 FFI + 全屏画布 + 输入 + 帧钟（本 crate）
//!   Aura桌面2.0         ← 桌面界面
//!   Aura任务管理器2.0   ← 三个应用各自一个 crate
//!   Aura文件管理器2.0
//!   Aura设置2.0
//! ```
//!
//! 每个可执行组件（桌面 / 各应用）**各自链成独立的 .aua**：引擎作为静态库被
//! 各自的包内联进去（本系统没有动态库/共享库装载器），但产物、包名、加载时机
//! 都是分开的 —— 桌面不会把三个应用一起装进自己的二进制。
//!
//! ## 输入位置直接用内核绝对值
//!
//! 与第 1 代 dt 转发器一致：位置只取 `mouse_get_position()`，本层不累计增量、
//! 不做跳变门限。坐标唯一副本是引擎的 `鼠标状态.指针`，钳位也在那里做。

#![no_std]
#![allow(non_snake_case)]

use core::ffi::c_void;

use aura_graphics_engine_2::图形结构::{点, 矩形};
use aura_graphics_engine_2::图形渲染::{变体选择符, 画布};
use aura_graphics_engine_2::图形样式::颜色;

/// 纯 Rust 窗口共享区（槽表/事件队列/离屏缓冲），内核不再有窗口服务。
#[path = "共享窗口.rs"]
mod 共享窗口;

// ============================================================================
// 内核导出接口（g_kernel_exports）
// ============================================================================

extern "C" {
    fn fbcon_get_fb_info(w: *mut u32, h: *mut u32, p: *mut u32, v: *mut *mut u32) -> i32;
    fn fbcon_suspend();
    fn fbcon_char_width(cp: u32) -> i32;
    /// 字模【只读数据】查询：返回 32 字节 16x16 点阵，wide=1/2 列。
    /// fbcon 只提供字库数据；栅格化（写像素）全部由 Rust 画布完成。
    fn fbcon_lookup_glyph(cp: u32, 列宽: *mut i32) -> *const u8;
    /// 彩色字库位图查询（返回 B,G,R,A 顺序的字节，未命中返回空指针）。
    fn fbcon_color_lookup(cp: u32, 宽: *mut i32, 高: *mut i32) -> *const u8;

    fn mouse_get_position(x: *mut i16, y: *mut i16);
    fn mouse_get_buttons() -> u8;
    /// 内核已 mask IRQ1/IRQ12，8042 输出缓冲的唯一消费者。
    fn ps2_input_poll_ex() -> i32;
    fn usb_xhci_poll();
    fn kbd_read_char() -> i32;

    fn time_get_now(时: *mut i32, 分: *mut i32, 秒: *mut i32) -> i32;
    fn time_get_date(年: *mut i32, 月: *mut i32, 日: *mut i32) -> i32;
    fn platform_get_time_us() -> u64;
    fn platform_spin_wait(us: u32);
    fn sched_yield();
    /// 内部 `while (now < end) sched_run();` —— 不依赖时钟中断/AP 核，
    /// 是 BSP 主线上唯一能把应用任务泵起来的入口（见参考/桌面第一代.c 注释）。
    fn kapi_msleep(ms: u32);

    fn sys_listdir(
        path: *const u8,
        cb: extern "C" fn(*const u8, bool, *mut c_void),
        arg: *mut c_void,
    ) -> i32;
    fn sys_open(path: *const u8, flags: i32, mode: i32) -> i32;
    fn sys_read(fd: i32, buf: *mut u8, n: usize) -> isize;
    fn sys_lseek(fd: i32, 偏移: i64, 基准: i32) -> i64;
    fn sys_write(fd: i32, buf: *const u8, n: usize) -> isize;
    fn sys_mkdir(path: *const u8) -> i32;
    fn sys_close(fd: i32) -> i32;
    fn sys_unlink(path: *const u8) -> i32;
    fn sys_get_home_dir() -> *const u8;
    fn run_user_app(path: *const u8, argc: i32, argv: *mut *const u8) -> i32;
    fn run_app_as_task(path: *const u8, argc: i32, argv: *const *const u8, pri: i32) -> u32;
    fn app_task_alive(tid: u32) -> i32;
    /* ---- 窗口机制已全部 Rust 化（共享窗口.rs），内核不再导出 aura_win_* ---- */
    /* ---- 滚轮累计 ----
       系统设置下发 / 壁纸通知已下沉用户态，不再有 aura_*_setting
       与 aura_wallpaper_* 内核符号；见本文件"系统设置"一节。 */
    fn mouse_get_wheel_delta() -> i32;
    fn mouse_wheel_push(dz: i8);
    fn kapi_exit(code: i32) -> !;
    fn acpi_poweroff();
    fn acpi_reboot();

    /// 串口/内核日志（可变参 C 函数）。
    fn printk_impl(fmt: *const u8, ...) -> i32;
}

// ============================================================================
// 裸机缺省内存原语（每个独立 .aua 都要自带一份）
// ============================================================================

#[no_mangle]
pub unsafe extern "C" fn memcpy(d: *mut u8, s: *const u8, n: usize) -> *mut u8 {
    let mut i = 0;
    while i < n {
        *d.add(i) = *s.add(i);
        i += 1;
    }
    d
}

#[no_mangle]
pub unsafe extern "C" fn memmove(d: *mut u8, s: *const u8, n: usize) -> *mut u8 {
    if (d as usize) < (s as usize) {
        memcpy(d, s, n)
    } else {
        let mut i = n;
        while i > 0 {
            i -= 1;
            *d.add(i) = *s.add(i);
        }
        d
    }
}

#[no_mangle]
pub unsafe extern "C" fn memset(p: *mut u8, v: i32, n: usize) -> *mut u8 {
    let mut i = 0;
    while i < n {
        *p.add(i) = v as u8;
        i += 1;
    }
    p
}

#[no_mangle]
pub unsafe extern "C" fn memcmp(a: *const u8, b: *const u8, n: usize) -> i32 {
    let mut i = 0;
    while i < n {
        let x = *a.add(i);
        let y = *b.add(i);
        if x != y {
            return x as i32 - y as i32;
        }
        i += 1;
    }
    0
}

#[no_mangle]
pub unsafe extern "C" fn bcmp(a: *const u8, b: *const u8, n: usize) -> i32 {
    memcmp(a, b, n)
}

/// `panic = "abort"` 下 core 仍会引用它。
#[no_mangle]
pub extern "C" fn rust_eh_personality() {}

// ============================================================================
// 时间 / 日志
// ============================================================================

pub fn 微秒() -> u64 {
    unsafe { platform_get_time_us() }
}

pub fn 自旋等待(us: u32) {
    unsafe { platform_spin_wait(us) };
}

/// 让出 CPU（仅 panic / 无主循环场景使用；主循环不要用它做帧节奏）。
pub fn 让出() {
    unsafe { sched_yield() };
}

/// 泵调度器：`kapi_msleep` 内部是 `while (now < end) sched_run();`。
///
/// 从终端 `gui` 单核进桌面时，桌面跑在 BSP 主线上（`cpu->current == NULL`），
/// `sched_task_yield()` 会直接 return，应用任务永远得不到 CPU；时钟中断也
/// 不驱动这条主线。只有主动调 `sched_run()` 才能把窗口应用任务派发起来
/// （第一代 `桌面第一代.c` 的 launcher 用的正是这个办法）。
pub fn 泵调度(毫秒: u32) {
    unsafe { kapi_msleep(毫秒) };
}

pub fn 日志(fmt: *const u8, 参数: &[u64]) {
    // 可变参在 Rust 里只能逐个调用，按最常见的 0~2 个参数分档。
    unsafe {
        match 参数.len() {
            0 => {
                printk_impl(fmt);
            }
            1 => {
                printk_impl(fmt, 参数[0]);
            }
            2 => {
                printk_impl(fmt, 参数[0], 参数[1]);
            }
            _ => {
                printk_impl(fmt, 参数[0], 参数[1]);
            }
        }
    }
}

// ============================================================================
// 全屏画布
// ============================================================================

static mut FB宽: u32 = 0;
static mut FB高: u32 = 0;
static mut FB跨距: u32 = 0;
static mut FB基址: *mut u32 = core::ptr::null_mut();

pub fn 屏宽() -> u32 {
    unsafe { FB宽 }
}

pub fn 屏高() -> u32 {
    unsafe { FB高 }
}

/// 绘制热路径里每这么多像素排空一次 8042。
///
/// 8042 输出缓冲只有 1 字节深：一帧光栅化十几毫秒，这期间不取就会丢字节，
/// 3 字节鼠标包错位 → 指针乱飘。取太密又会让 `inb` 拖慢渲染，4096 是折中。
const 排空间隔: u32 = 4096;

/// 像素中心是否落在圆角矩形内（四角按四分之一圆裁）。
#[inline]
fn 圆角内(x: i32, y: i32, 盒: 矩形, r: i32) -> bool {
    if r <= 0 {
        return true;
    }
    let 左 = x < 盒.x + r;
    let 右 = x >= 盒.x + 盒.宽 as i32 - r;
    let 上 = y < 盒.y + r;
    let 下 = y >= 盒.y + 盒.高 as i32 - r;
    if !((左 || 右) && (上 || 下)) {
        return true;
    }
    let cx = if 左 { 盒.x + r } else { 盒.x + 盒.宽 as i32 - r - 1 };
    let cy = if 上 { 盒.y + r } else { 盒.y + 盒.高 as i32 - r - 1 };
    let dx = x - cx;
    let dy = y - cy;
    dx * dx + dy * dy <= r * r
}

pub struct 屏幕画布 {
    宽: u32,
    高: u32,
    跨距像素: u32,
    基址: *mut u32,
    /// 裁剪矩形拆成 4 个 int：热路径每像素少一次跨 crate 的 `矩形::包含` 调用。
    裁剪x0: i32,
    裁剪y0: i32,
    裁剪x1: i32,
    裁剪y1: i32,
    绘制计数: u32,
    /// 窗口离屏画布：输入 8042 由桌面任务独占，应用绘制时不能排空。
    不排空: bool,
    /// 「盒子」模式：true = 窗口离屏缓冲，所有绘制（含文字/图标）必须写
    /// `self.基址` 并受 `裁剪` 约束，绝不能调 fbcon 的 LFB 直写接口。
    容器: bool,
}

/// ASCII 码点在内核字库里恒为 1 列（`fbcon_char_width` 对 cp<0x80 直接返回 1），
/// 免掉每个字符一次导出符号调用；中文/emoji 仍走内核查询。
#[inline]
fn 字形列宽(码: u32) -> i32 {
    if 码 < 0x80 {
        1
    } else {
        unsafe { fbcon_char_width(码) }
    }
}

/// 取得帧缓冲并挂起内核控制台输出。返回 `None` = 没有可用帧缓冲。
pub fn 打开屏幕() -> Option<屏幕画布> {
    let mut 宽 = 0u32;
    let mut 高 = 0u32;
    let mut 跨距 = 0u32;
    let mut 基址: *mut u32 = core::ptr::null_mut();
    unsafe {
        if fbcon_get_fb_info(&mut 宽, &mut 高, &mut 跨距, &mut 基址) != 0
            || 基址.is_null()
            || 宽 == 0
            || 高 == 0
        {
            return None;
        }
        FB宽 = 宽;
        FB高 = 高;
        FB跨距 = 跨距;
        FB基址 = 基址;
        // 接管屏幕：先拿到 LFB，再挂起控制台，避免日志与界面抢像素。
        fbcon_suspend();
    }
    Some(屏幕画布 {
        宽,
        高,
        跨距像素: 跨距 / 4,
        基址,
        裁剪x0: 0,
        裁剪y0: 0,
        裁剪x1: 宽 as i32,
        裁剪y1: 高 as i32,
        绘制计数: 0,
        不排空: false,
        容器: false,
    })
}

/// 应用窗口的离屏画布：像素来自 Rust 共享区用 kmalloc 分配的缓冲，不是 LFB。
///
/// 参考第一代 `window_create` 的 `back_buffer`：应用只管往这块内存画，
/// 桌面任务按 Z 序合成到 LFB。这样窗口之间不会互相覆盖，桌面也不必停摆。
pub fn 打开窗口画布() -> Option<(u32, 屏幕画布)> {
    let 号 = 共享窗口::认领();
    if 号 == 无窗口号 {
        return None;
    }
    let mut w = 0u32;
    let mut h = 0u32;
    unsafe {
        let mut x0 = 0i32;
        let mut y0 = 0i32;
        if 共享窗口::几何(号, &mut x0, &mut y0, &mut w, &mut h) == 0 {
            return None;
        }
        let p = 共享窗口::像素(号);
        if p.is_null() || w == 0 || h == 0 {
            return None;
        }
        // 应用里的 `屏宽/屏高` 语义变成"客户区尺寸"，布局自动跟着窗口走。
        FB宽 = w;
        FB高 = h;
        FB跨距 = w * 4;
        FB基址 = p;
        Some((
            号,
            屏幕画布 {
                宽: w,
                高: h,
                跨距像素: w,
                基址: p,
                裁剪x0: 0,
                裁剪y0: 0,
                裁剪x1: w as i32,
                裁剪y1: h as i32,
                绘制计数: 0,
                不排空: true,
                容器: true,
            },
        ))
    }
}

/// 内核窗口槽的无效号。
pub const 无窗口号: u32 = u32::MAX;
/// 窗口状态（与 Rust 共享区 共享窗口.rs 一致）。
pub const 窗口正常: u32 = 0;
pub const 窗口最小化: u32 = 1;
pub const 窗口请求关闭: u32 = 2;

/// 窗口事件类型（桌面向槽投递、应用从槽取出）。
pub const 事件移动: u32 = 1;
pub const 事件按下: u32 = 2;
pub const 事件抬起: u32 = 3;
pub const 事件滚轮: u32 = 4;
pub const 事件键盘: u32 = 5;
pub const 事件离开: u32 = 6;

/// 读窗口当前几何。
pub fn 窗口几何(号: u32) -> (i32, i32, u32, u32) {
    let mut x = 0i32;
    let mut y = 0i32;
    let mut w = 0u32;
    let mut h = 0u32;
    共享窗口::几何(号, &mut x, &mut y, &mut w, &mut h);
    (x, y, w, h)
}

pub fn 窗口状态(号: u32) -> u32 {
    共享窗口::状态(号)
}

pub fn 窗口标脏(号: u32) {
    共享窗口::标脏(号)
}

/* ---- 桌面侧：窗口槽的创建/几何/状态/事件/像素读取（纯 Rust 共享区） ---- */

pub fn 窗口创建(号: u32, x: i32, y: i32, 宽: u32, 高: u32, 标题: &[u8]) -> bool {
    共享窗口::创建(号, x, y, 宽, 高, 标题) != 0
}

pub fn 窗口销毁(号: u32) {
    共享窗口::销毁(号);
}

pub fn 窗口设几何(号: u32, x: i32, y: i32, 宽: u32, 高: u32) {
    共享窗口::设几何(号, x, y, 宽, 高);
}

pub fn 窗口设状态(号: u32, 状态: u32) {
    共享窗口::设状态(号, 状态);
}

pub fn 窗口设焦点(号: u32) {
    共享窗口::设焦点(号);
}

pub fn 窗口投递(号: u32, 类型: u32, x: i32, y: i32, 数据: u32) {
    共享窗口::投递(号, 类型, x, y, 数据);
}

pub fn 窗口列表(出: &mut [u32; 8]) -> usize {
    let mut n = 0;
    while n < 出.len() {
        let 号 = 共享窗口::枚举(n as u32);
        if 号 == 无窗口号 {
            break;
        }
        出[n] = 号;
        n += 1;
    }
    n
}

pub fn 窗口标题(号: u32, 出: &mut [u8]) -> usize {
    共享窗口::标题(号, 出) as usize
}

/// 窗口绑定的应用任务 tid（注意：某些应用任务上下文里它可能是 0）。
pub fn 窗口任务(号: u32) -> u32 {
    共享窗口::tid(号)
}

/// 应用是否已经认领该窗口槽。判断"应用有没有跑起来"必须用它，
/// 不能用 tid 是否为 0 —— 实测应用任务里 sched_current_tid() 会返回 0，
/// 导致桌面误判"未启动"并每帧拿提示覆盖掉应用的正常内容。
pub fn 窗口已认领(号: u32) -> bool {
    共享窗口::已认领(号) != 0
}

pub fn 任务存活(tid: u32) -> bool {
    unsafe { app_task_alive(tid) != 0 }
}

pub fn 窗口脏(号: u32) -> bool {
    共享窗口::脏(号) != 0
}

pub fn 窗口清脏(号: u32) {
    共享窗口::清脏(号);
}

/// 请求关闭一个窗口（任务管理器的"结束窗口"用）。
/// 只置共享区状态，应用主循环看到后自行退出，桌面随后回收槽。
pub fn 请求关闭窗口(号: u32) -> bool {
    共享窗口::请求关闭(号) != 0
}

/// 窗口是否持有焦点。
pub fn 窗口聚焦(号: u32) -> bool {
    共享窗口::聚焦(号) != 0
}

/// 该窗口绑定的任务是否还在（0 = 尚未认领）。
pub fn 窗口任务号(号: u32) -> u32 {
    窗口任务(号)
}

/* ---- 系统设置：纯用户态 ----
 * 原来由内核 `Aura内核/系统设置.c` 提供 g_sys[16] 全局区，本质是
 * "两个独立任务没有 IPC 时的补丁"。现已全部搬到应用层：
 *   · 唯一持久化载体 = `<家目录>/settings.json`（设置应用写，桌面/图形引擎读）；
 *   · 进程内保留一份缓存，让"设键 → 取键"在本进程立即闭环（如滚轮调音量）；
 *   · 跨进程更新靠按需重读该文件（SET_REFRESH_US 节流），设置应用一改即可见；
 *   · 壁纸版本改为对 `<家目录>/wallpaper.cfg` 内容做哈希（同样节流），
 *     内核不再有壁纸计数器，也就不存在"键号越界导致版本号永远 0"的隐患。
 */

pub const 键主题: u32 = 0;
pub const 键音量: u32 = 1;
pub const 键静音: u32 = 2;
pub const 键亮度: u32 = 3;
pub const 键鼠标速度: u32 = 4;
pub const 键键盘速度: u32 = 5;
pub const 键触控板: u32 = 6;
pub const 键强调色: u32 = 7;
pub const 键壁纸: u32 = 8;

const 设置键数: usize = 9;
/// 重读 settings.json / wallpaper.cfg 的最小间隔（微秒）：300ms。
const 设置刷新微秒: u64 = 300_000;
/// 本进程设过的键在这么久内不被文件值覆盖（避免滚轮调音量被旧文件顶回去）。
const 设置本地保护微秒: u64 = 2_000_000;

const 设置默认: [u32; 设置键数] = [1, 60, 0, 80, 50, 50, 1, 0, 0];
const 设置字段名: [&[u8]; 设置键数] = [
    b"theme",
    b"volume",
    b"mute",
    b"brightness",
    b"mouse_speed",
    b"kb_speed",
    b"touchpad",
    b"accent",
    b"wallpaper",
];

static mut 设置值: [u32; 设置键数] = 设置默认;
static mut 设置有效: [bool; 设置键数] = [false; 设置键数];
static mut 设置本地时刻: [u64; 设置键数] = [0; 设置键数];
static mut 设置时刻: u64 = 0;
static mut 壁纸哈希: u32 = 0;
static mut 壁纸时刻: u64 = 0;

/// 拼 `<家目录>/<名>` 到缓冲（含结尾 0），返回字节长度。
fn 家路径(缓冲: &mut [u8], 名: &[u8]) -> usize {
    let mut n = 0usize;
    unsafe {
        let 家 = 家目录();
        if !家.is_null() {
            let mut i = 0isize;
            while *家.offset(i) != 0 && n + 1 < 缓冲.len() {
                缓冲[n] = *家.offset(i);
                n += 1;
                i += 1;
            }
        }
    }
    for &b in 名 {
        if n + 1 >= 缓冲.len() {
            break;
        }
        缓冲[n] = b;
        n += 1;
    }
    缓冲[n] = 0;
    n
}

/// 在扁平 JSON 里找 `"名": 值`，返回值片段（到 , } 换行 为止）。
fn 找字段<'a>(源: &'a [u8], 名: &[u8]) -> Option<&'a [u8]> {
    let mut i = 0usize;
    while i + 名.len() + 1 < 源.len() {
        if 源[i] != b'"' {
            i += 1;
            continue;
        }
        let mut j = i + 1;
        while j < 源.len() && 源[j] != b'"' {
            j += 1;
        }
        if j >= 源.len() {
            break;
        }
        if &源[i + 1..j] == 名 {
            let mut k = j + 1;
            while k < 源.len()
                && (源[k] == b' '
                    || 源[k] == b'\t'
                    || 源[k] == b'\r'
                    || 源[k] == b'\n'
                    || 源[k] == b':')
            {
                k += 1;
            }
            let mut e = k;
            while e < 源.len()
                && 源[e] != b','
                && 源[e] != b'}'
                && 源[e] != b'\n'
                && 源[e] != b'\r'
            {
                e += 1;
            }
            return Some(&源[k..e]);
        }
        i = j + 1;
    }
    None
}

/// `true/false` 或十进制整数 → u32。
fn 字段值(片: &[u8]) -> u32 {
    if 片.len() >= 4 && &片[..4] == b"true" {
        return 1;
    }
    if 片.len() >= 5 && &片[..5] == b"false" {
        return 0;
    }
    let mut v: u32 = 0;
    let mut 有 = false;
    for &c in 片 {
        if c.is_ascii_digit() {
            v = v.saturating_mul(10).saturating_add((c - b'0') as u32);
            有 = true;
        } else if 有 {
            break;
        }
    }
    v
}

fn 设置重载(现在: u64) {
    unsafe {
        设置时刻 = 现在;
        let mut 路径 = [0u8; 256];
        let n = 家路径(&mut 路径, b"/settings.json");
        let mut 缓冲 = [0u8; 1024];
        let 读 = 读文件(&路径[..n], &mut 缓冲);
        if 读 == 0 {
            return; /* 没有设置文件：保留默认值 */
        }
        let 长 = 读.min(缓冲.len());
        let 源 = &缓冲[..长];
        let mut i = 0usize;
        while i < 设置键数 {
            if 现在.wrapping_sub(设置本地时刻[i]) > 设置本地保护微秒 {
                if let Some(片) = 找字段(源, 设置字段名[i]) {
                    设置值[i] = 字段值(片);
                    设置有效[i] = true;
                }
            }
            i += 1;
        }
    }
}

/// 本进程内即时生效；跨进程由设置应用改写 settings.json 后自然同步。
pub fn 设键(键: u32, 值: u32) {
    let i = 键 as usize;
    if i >= 设置键数 {
        return;
    }
    unsafe {
        设置值[i] = 值;
        设置有效[i] = true;
        设置本地时刻[i] = 微秒();
    }
}

pub fn 取键(键: u32) -> u32 {
    let i = 键 as usize;
    if i >= 设置键数 {
        return 0;
    }
    unsafe {
        let 现在 = 微秒();
        if !设置有效[i] || 现在.wrapping_sub(设置时刻) > 设置刷新微秒 {
            设置重载(现在);
        }
        if 设置有效[i] {
            设置值[i]
        } else {
            设置默认[i]
        }
    }
}

fn 哈希32(数据: &[u8]) -> u32 {
    let mut h: u32 = 2_166_136_261; /* FNV-1a */
    for &b in 数据 {
        h ^= b as u32;
        h = h.wrapping_mul(16_777_619);
    }
    h
}

/// 设置应用写完 `<家目录>/wallpaper.cfg` 后调用；对其它进程无副作用，
/// 它们靠 300ms 的内容哈希轮询发现变化。
pub fn 壁纸已变更() {
    unsafe { 壁纸时刻 = 0 };
}

/// 壁纸版本 = wallpaper.cfg 内容哈希（无文件时为 0，桌面据此跳过重载）。
pub fn 壁纸版本() -> u32 {
    unsafe {
        let 现在 = 微秒();
        if 壁纸时刻 == 0 || 现在.wrapping_sub(壁纸时刻) > 设置刷新微秒 {
            壁纸时刻 = 现在;
            let mut 路径 = [0u8; 256];
            let n = 家路径(&mut 路径, b"/wallpaper.cfg");
            let mut 缓冲 = [0u8; 256];
            let 读 = 读文件(&路径[..n], &mut 缓冲);
            壁纸哈希 = if 读 > 0 {
                哈希32(&缓冲[..读.min(缓冲.len())])
            } else {
                0
            };
        }
        壁纸哈希
    }
}

/// 手动注入滚轮档数（供 USB HID 等外部输入源；PS/2 中键拖动在内核侧注入）。
pub fn 推滚轮(档: i8) {
    unsafe { mouse_wheel_push(档) };
}

pub fn 取滚轮() -> i32 {
    unsafe { mouse_get_wheel_delta() }
}

/// 取窗口离屏像素（B,G,R,A 字节序，即小端 ARGB u32）供桌面合成。
/// 缓冲由 Rust 共享区用 kmalloc 持有，直到窗口销毁。
pub fn 窗口像素(号: u32) -> Option<(&'static [u8], u32, u32)> {
    let (_, _, w, h) = 窗口几何(号);
    let n = (w as usize).checked_mul(h as usize)?.checked_mul(4)?;
    let p = 共享窗口::像素(号) as *const u8;
    if p.is_null() || n == 0 {
        return None;
    }
    Some((unsafe { core::slice::from_raw_parts(p, n) }, w, h))
}

/// 从窗口事件队列取一条，转成引擎的 `事件`（坐标已是客户区相对坐标）。
pub fn 窗口取事件(号: u32) -> Option<事件> {
    let mut 类型 = 0u32;
    let mut x = 0i32;
    let mut y = 0i32;
    let mut 数据 = 0u32;
    if 共享窗口::取事件(号, &mut 类型, &mut x, &mut y, &mut 数据) == 0 {
        return None;
    }
    let 位置 = 点::新(x, y);
    match 类型 {
        事件移动 => Some(事件::移动(位置)),
        事件按下 => Some(事件::按下 {
            位置,
            键: 按键::从码((数据 & 0xFF) as u8),
            双击: 数据 & 0x100 != 0,
            修饰: 修饰键::无,
        }),
        事件抬起 => Some(事件::抬起 {
            位置,
            键: 按键::从码((数据 & 0xFF) as u8),
            修饰: 修饰键::无,
        }),
        事件滚轮 => Some(事件::滚轮 {
            位置,
            增量: (数据 as i32) as i16,
            修饰: 修饰键::无,
        }),
        事件键盘 => Some(事件::键盘 {
            码: 数据 & 0xFFFF,
            按下: 数据 & 0x10000 != 0,
            修饰: 修饰键::无,
            重复: false,
        }),
        事件离开 => Some(事件::离开),
        _ => None,
    }
}

impl 屏幕画布 {
    #[inline]
    fn 排空累计(&mut self, 像素: u32) {
        if self.不排空 {
            return;
        }
        self.绘制计数 += 像素;
        if self.绘制计数 >= 排空间隔 {
            self.绘制计数 = 0;
            unsafe { ps2_input_poll_ex() };
        }
    }

    fn 取像素(&self, x: i32, y: i32) -> u32 {
        if x < 0 || y < 0 || x as u32 >= self.宽 || y as u32 >= self.高 {
            return 0;
        }
        unsafe { *self.基址.add(y as usize * self.跨距像素 as usize + x as usize) }
    }

    /* ===== 「盒子」渲染：只写 self.基址（窗口离屏缓冲），逐像素裁剪 =====
       背景：fbcon_draw_glyph / fbcon_draw_color_scaled 是直写内核 LFB 的，
       窗口应用一调，文字就按应用坐标(0,0)跑到屏幕左上角，还会越界 #PF。 */

    #[inline]
    fn 盒内点(&mut self, x: i32, y: i32, 色: u32) {
        if x < self.裁剪x0 || y < self.裁剪y0 || x >= self.裁剪x1 || y >= self.裁剪y1 {
            return;
        }
        if x < 0 || y < 0 || x as u32 >= self.宽 || y as u32 >= self.高 {
            return;
        }
        unsafe {
            *self.基址.add(y as usize * self.跨距像素 as usize + x as usize) = 色;
        }
    }

    /// 把 B,G,R,A 位图最近邻缩放并 alpha 混合进盒子。
    fn 盒内位图(&mut self, 源: &[u8], sw: u32, sh: u32, dx: i32, dy: i32, dw: u32, dh: u32) {
        if sw == 0 || sh == 0 || dw == 0 || dh == 0 {
            return;
        }
        for oy in 0..dh {
            let sy = ((oy as u64) * sh as u64 / dh as u64) as usize;
            for ox in 0..dw {
                let sx = ((ox as u64) * sw as u64 / dw as u64) as usize;
                let i = (sy * sw as usize + sx) * 4;
                if i + 3 >= 源.len() {
                    continue;
                }
                let a = 源[i + 3] as u32;
                if a == 0 {
                    continue;
                }
                let px = dx + ox as i32;
                let py = dy + oy as i32;
                let 旧 = self.取像素(px, py);
                let ia = 255 - a;
                let r = 源[i + 2] as u32;
                let g = 源[i + 1] as u32;
                let b = 源[i] as u32;
                let nr = (r * a + ((旧 >> 16) & 0xFF) * ia) / 255;
                let ng = (g * a + ((旧 >> 8) & 0xFF) * ia) / 255;
                let nb = (b * a + (旧 & 0xFF) * ia) / 255;
                self.盒内点(px, py, 0xFF000000u32 | (nr << 16) | (ng << 8) | nb);
            }
        }
    }

    /// 在盒子内画一个字：铺格底 → 彩色字库优先 → 16x16 单色点阵。
    fn 盒内字形(&mut self, cp: u32, x: i32, y: i32, 宽: i32, fg: u32, bg: u32) {
        for dy in 0..16 {
            for dx in 0..宽 {
                self.盒内点(x + dx, y + dy, bg);
            }
        }
        // 字模只从 fbcon 取【只读数据】，栅格化（写哪个缓冲、怎么裁剪）
        // 全部由 Rust 决定；fbcon 不再参与任何像素写入。
        let mut 彩 = [0u8; 32 * 32 * 4];
        let mut 彩宽 = 0i32;
        let mut 彩高 = 0i32;
        let 彩源 = unsafe { fbcon_color_lookup(cp, &mut 彩宽, &mut 彩高) };
        if !彩源.is_null() && 彩宽 > 0 && 彩高 > 0 {
            let n = (彩宽 as usize) * (彩高 as usize) * 4;
            if n <= 彩.len() {
                unsafe { core::ptr::copy_nonoverlapping(彩源, 彩.as_mut_ptr(), n) };
                self.盒内位图(&彩[..n], 彩宽 as u32, 彩高 as u32, x, y, 宽 as u32, 16);
                return;
            }
        }
        let mut 列 = 1i32;
        let 模 = unsafe { fbcon_lookup_glyph(cp, &mut 列) };
        if 模.is_null() {
            return;
        }
        let mut 位图 = [0u8; 32];
        unsafe { core::ptr::copy_nonoverlapping(模, 位图.as_mut_ptr(), 32) };
        let 点宽 = if 列 == 2 { 16 } else { 8 };
        for row in 0..16i32 {
            let 行 = ((位图[row as usize * 2] as u16) << 8)
                | 位图[row as usize * 2 + 1] as u16;
            for col in 0..点宽 {
                if (行 >> (15 - col)) & 1 != 0 {
                    self.盒内点(x + col, y + row, fg);
                }
            }
        }
    }

    /// 盒子模式的彩色字形：字模拷进本地缓冲后等比居中贴入盒子。
    fn 盒内彩色字形(&mut self, 盒: 矩形, 码: u32, 底色: 颜色, 镜像: bool) {
        let mut 图 = [0u8; 32 * 32 * 4];
        let mut 源宽 = 0i32;
        let mut 源高 = 0i32;
        let 源 = unsafe { fbcon_color_lookup(码, &mut 源宽, &mut 源高) };
        if 源.is_null() || 源宽 <= 0 || 源高 <= 0 {
            return;
        }
        let n = (源宽 as usize) * (源高 as usize) * 4;
        if n > 图.len() {
            return;
        }
        unsafe { core::ptr::copy_nonoverlapping(源, 图.as_mut_ptr(), n) };
        self.填矩形(盒, 底色);
        let 盒宽 = 盒.宽 as i32;
        let 盒高 = 盒.高 as i32;
        let mut 宽 = 盒宽;
        let mut 高 = (源高 as i64 * 盒宽 as i64 / 源宽 as i64) as i32;
        if 高 > 盒高 {
            高 = 盒高;
            宽 = (源宽 as i64 * 盒高 as i64 / 源高 as i64) as i32;
        }
        if 宽 <= 0 || 高 <= 0 {
            return;
        }
        let px = 盒.x + (盒宽 - 宽) / 2;
        let py = 盒.y + (盒高 - 高) / 2;
        if 镜像 {
            let 行 = 源宽 as usize * 4;
            let mut 翻 = [0u8; 32 * 32 * 4];
            for y in 0..源高 as usize {
                for x in 0..源宽 as usize {
                    let a = y * 行 + x * 4;
                    let b = y * 行 + (源宽 as usize - 1 - x) * 4;
                    翻[b..b + 4].copy_from_slice(&图[a..a + 4]);
                }
            }
            self.盒内位图(&翻[..n], 源宽 as u32, 源高 as u32, px, py, 宽 as u32, 高 as u32);
        } else {
            self.盒内位图(&图[..n], 源宽 as u32, 源高 as u32, px, py, 宽 as u32, 高 as u32);
        }
    }

    /// 彩色字形贴图；`镜像` 为真时用户态左右翻转一份再贴，字库不动。
    /// 全屏与窗口统一走 Rust 盒内渲染（写 self.基址 + 逐像素裁剪）。
    fn 彩色字形绘制(&mut self, 盒: 矩形, 码: u32, 底色: 颜色, 镜像: bool) {
        if 盒.空() {
            return;
        }
        self.盒内彩色字形(盒, 码, 底色, 镜像);
    }
}

// ============================================================================
// 彩色字形圆盘（U+262F 的绘制层重建 + 旋转）
// ============================================================================

/// 源图尺寸上限：字库里 U+262F 是 32×32。
const 圆盘格: usize = 32;
const 圆盘字节: usize = 圆盘格 * 圆盘格 * 4;

/// 重建后的源图（B,G,R,A），只随 (码, 镜像) 变一次。
static mut 圆盘源: [u8; 圆盘字节] = [0; 圆盘字节];
/// 当前角度的旋转结果；`帧角度 = 0xFFFF` 表示未生成。
static mut 圆盘帧: [u8; 圆盘字节] = [0; 圆盘字节];
static mut 圆盘宽: u32 = 0;
static mut 圆盘高: u32 = 0;
static mut 圆盘码: u32 = 0;
static mut 圆盘镜像: bool = false;
static mut 帧角度: u16 = 0xFFFF;

/// 15° 一档的 (sin, cos)，定点 1<<16。
const 三角表: [(i32, i32); 24] = [
    (0, 65536),
    (16962, 63303),
    (32768, 56756),
    (46341, 46341),
    (56756, 32768),
    (63303, 16962),
    (65536, 0),
    (63303, -16962),
    (56756, -32768),
    (46341, -46341),
    (32768, -56756),
    (16962, -63303),
    (0, -65536),
    (-16962, -63303),
    (-32768, -56756),
    (-46341, -46341),
    (-56756, -32768),
    (-63303, -16962),
    (-65536, 0),
    (-63303, 16962),
    (-56756, 32768),
    (-46341, 46341),
    (-32768, 56756),
    (-16962, 63303),
];

/// 整数平方根（向下取整）：遮罩距离最多 32 像素，不值得为它链 libm。
fn 整数开方(v: u32) -> u32 {
    let mut 余 = v;
    let mut 根 = 0u32;
    let mut 位 = 1u32 << 30;
    while 位 > 余 {
        位 >>= 2;
    }
    while 位 != 0 {
        if 余 >= 根 + 位 {
            余 -= 根 + 位;
            根 = (根 >> 1) + 位;
        } else {
            根 >>= 1;
        }
        位 >>= 2;
    }
    根
}

/// 把字库位图重建成黑底白纹圆盘并缓存。
///
/// 字库里底色是紫(146,102,204)、纹样是白(255,255,255)，抗锯齿像素是两者的线性混合。
/// 逐像素投影到这条紫→白连线上取灰度：等价于"容差覆盖全段"，不会在容差外留下紫边。
/// 圆外 alpha 置 0，边沿按 1/4 像素距离淡出。返回 false = 位图缺失或超尺寸。
fn 重建圆盘(码: u32, 镜像: bool) -> bool {
    unsafe {
        if 圆盘宽 != 0 && 圆盘码 == 码 && 圆盘镜像 == 镜像 {
            return true;
        }
        let mut 宽 = 0i32;
        let mut 高 = 0i32;
        let 图 = fbcon_color_lookup(码, &mut 宽, &mut 高);
        if 图.is_null() || 宽 <= 0 || 高 <= 0 || 宽 as usize > 圆盘格 || 高 as usize > 圆盘格 {
            return false;
        }
        let (w, h) = (宽 as usize, 高 as usize);
        let 目 = core::ptr::addr_of_mut!(圆盘源[0]);
        let mut y = 0usize;
        while y < h {
            let mut x = 0usize;
            while x < w {
                let sx = if 镜像 { w - 1 - x } else { x };
                let o = (y * w + sx) * 4;
                let b = *图.add(o) as i64;
                let g = *图.add(o + 1) as i64;
                let r = *图.add(o + 2) as i64;
                let a = *图.add(o + 3) as i64;
                // 分母 3×109×153×51 = 2551581，白点正好落在 255。
                let 投 = (r - 146) * 7803 + (g - 102) * 5559 + (b - 204) * 16677;
                let 灰 = (投 * 255 / 2551581).clamp(0, 255) as u8;
                // 内切圆：半径 = 宽/2；按 1/4 像素单位算距离，边沿 5 档淡出。
                let qx = (4 * x + 2) as i32 - 2 * w as i32;
                let qy = (4 * y + 2) as i32 - 2 * h as i32;
                let 距 = 整数开方((qx * qx + qy * qy) as u32) as i32;
                let 覆 = (2 * w as i32 + 2 - 距).clamp(0, 4);
                let 新a = (a * 覆 as i64 / 4) as u8;
                let q = (y * 圆盘格 + x) * 4;
                *目.add(q) = 灰;
                *目.add(q + 1) = 灰;
                *目.add(q + 2) = 灰;
                *目.add(q + 3) = 新a;
                x += 1;
            }
            y += 1;
        }
        圆盘宽 = w as u32;
        圆盘高 = h as u32;
        圆盘码 = 码;
        圆盘镜像 = 镜像;
        帧角度 = 0xFFFF;
        true
    }
}

/// 按角度把源图双线性旋转进帧缓存（顺时针，`角度` 取 0..360）。
///
/// 采样用预乘 alpha 插值，透明边缘不会渗出黑边；圆盘内切于源图，旋转后不出界。
fn 旋转圆盘(角度: u16) {
    unsafe {
        if 帧角度 == 角度 {
            return;
        }
        let (sin, cos) = 三角表[(角度 / 15) as usize % 24];
        let w = 圆盘宽 as usize;
        let h = 圆盘高 as usize;
        let 源 = core::ptr::addr_of!(圆盘源[0]);
        let 帧 = core::ptr::addr_of_mut!(圆盘帧[0]);
        let mut y = 0usize;
        while y < h {
            let mut x = 0usize;
            while x < w {
                // 目的像素中心（半像素单位）反向旋转到源坐标。
                let dx = (2 * x + 1) as i64 - w as i64;
                let dy = (2 * y + 1) as i64 - h as i64;
                let sx = cos as i64 * dx + sin as i64 * dy;
                let sy = cos as i64 * dy - sin as i64 * dx;
                // 半像素坐标 -> 像素坐标（1/65536 精度），像素中心在 i+0.5。
                let u = ((sx + (w as i64 - 1) * 65536) / 2) as i32;
                let v = ((sy + (h as i64 - 1) * 65536) / 2) as i32;
                let (ux, vx) = (u >> 16, v >> 16);
                let fu = ((u >> 8) & 0xFF) as u64;
                let fv = ((v >> 8) & 0xFF) as u64;
                let 权 = [
                    (ux, vx, (256 - fu) * (256 - fv)),
                    (ux + 1, vx, fu * (256 - fv)),
                    (ux, vx + 1, (256 - fu) * fv),
                    (ux + 1, vx + 1, fu * fv),
                ];
                let (mut 累计a, mut 累计b, mut 累计g, mut 累计r) = (0u64, 0u64, 0u64, 0u64);
                let mut i = 0;
                while i < 4 {
                    let (ix, iy, wt) = 权[i];
                    if wt != 0 && ix >= 0 && iy >= 0 && (ix as usize) < w && (iy as usize) < h {
                        let p = (iy as usize * 圆盘格 + ix as usize) * 4;
                        let a = *源.add(p + 3) as u64;
                        累计a += a * wt;
                        累计b += *源.add(p) as u64 * a * wt;
                        累计g += *源.add(p + 1) as u64 * a * wt;
                        累计r += *源.add(p + 2) as u64 * a * wt;
                    }
                    i += 1;
                }
                let q = (y * 圆盘格 + x) * 4;
                if 累计a == 0 {
                    *帧.add(q) = 0;
                    *帧.add(q + 1) = 0;
                    *帧.add(q + 2) = 0;
                    *帧.add(q + 3) = 0;
                } else {
                    *帧.add(q) = (累计b / 累计a) as u8;
                    *帧.add(q + 1) = (累计g / 累计a) as u8;
                    *帧.add(q + 2) = (累计r / 累计a) as u8;
                    *帧.add(q + 3) = (累计a / 65536) as u8;
                }
                x += 1;
            }
            y += 1;
        }
        帧角度 = 角度;
    }
}

impl 画布 for 屏幕画布 {
    fn 宽(&self) -> u32 {
        self.宽
    }

    fn 高(&self) -> u32 {
        self.高
    }

    fn 填像素(&mut self, x: i32, y: i32, 色: 颜色) {
        if 色.a == 0 {
            return;                              // 透明不写屏：0x00000000 直写就是黑
        }
        self.排空累计(1);
        // 裁剪已与屏幕求过交，这里只比 4 个 int。
        if x < self.裁剪x0 || y < self.裁剪y0 || x >= self.裁剪x1 || y >= self.裁剪y1 {
            return;
        }
        unsafe {
            *self
                .基址
                .add(y as usize * self.跨距像素 as usize + x as usize) = 色.到ARGB();
        }
    }

    /// 光标还原用：透明像素也照写，帧缓冲保留原来的 ARGB（硬件只看 RGB）。
    fn 填像素原样(&mut self, x: i32, y: i32, 色: 颜色) {
        if x < self.裁剪x0 || y < self.裁剪y0 || x >= self.裁剪x1 || y >= self.裁剪y1 {
            return;
        }
        unsafe {
            *self
                .基址
                .add(y as usize * self.跨距像素 as usize + x as usize) = 色.到ARGB();
        }
    }

    /// 实色矩形按行直写，行内按 8 字节（2 像素）批量落。
    ///
    /// 背景铺底、任务栏、光栅器的"满覆盖段"全部走这里：默认实现是逐像素虚调用，
    /// 一帧 80 万次；按行写只剩 768 次循环，是整屏重绘最大的单点收益。
    fn 填矩形(&mut self, 盒: 矩形, 色: 颜色) {
        if 盒.空() || 色.a == 0 {
            return;
        }
        let x0 = 盒.x.max(self.裁剪x0);
        let y0 = 盒.y.max(self.裁剪y0);
        let x1 = 盒.右().min(self.裁剪x1 as i64) as i32;
        let y1 = 盒.下().min(self.裁剪y1 as i64) as i32;
        if x1 <= x0 || y1 <= y0 {
            return;
        }
        // 半透明必须回读底像素自己做 source-over：帧缓冲的 A 通道硬件不参与
        // 显示，直写 ARGB 的结果就是"半透明其实不透明"（面板/描边看着实心）。
        if 色.a < 255 {
            let 宽 = (x1 - x0) as usize;
            let mut y = y0;
            while y < y1 {
                unsafe {
                    let 起 = self
                        .基址
                        .add(y as usize * self.跨距像素 as usize + x0 as usize);
                    let mut i = 0;
                    while i < 宽 {
                        let p = 起.add(i);
                        *p = 色.混合(颜色::从ARGB(*p)).到ARGB();
                        i += 1;
                    }
                }
                self.排空累计(宽 as u32);
                y += 1;
            }
            return;
        }
        let 值 = 色.到ARGB();
        // 两个像素拼成一个 u64，行内一次写 2 像素；尾部单像素仍按 u32 写。
        let 双值 = 值 as u64 | ((值 as u64) << 32);
        let 宽 = (x1 - x0) as usize;
        let mut y = y0;
        while y < y1 {
            unsafe {
                let 起 = self
                    .基址
                    .add(y as usize * self.跨距像素 as usize + x0 as usize);
                let mut i = 0;
                while i + 2 <= 宽 {
                    core::ptr::write_unaligned(起.add(i) as *mut u64, 双值);
                    i += 2;
                }
                if i < 宽 {
                    *起.add(i) = 值;
                }
            }
            // 一行最多屏宽像素，按行排空即可保证 8042 不丢包。
            self.排空累计(宽 as u32);
            y += 1;
        }
    }

    fn 读像素(&self, x: i32, y: i32) -> Option<颜色> {
        Some(颜色::从ARGB(self.取像素(x, y)))
    }

    fn 拷贝(&mut self, 目标: 矩形, 源: &[u32], 源跨距: u32) {
        if 目标.空() || 源跨距 == 0 {
            return;
        }
        let mut 行 = 0u32;
        while 行 < 目标.高 {
            let 目y = 目标.y + 行 as i32;
            if 目y < self.裁剪y0 || 目y >= self.裁剪y1 {
                行 += 1;
                continue;
            }
            // 每行先算出屏内 ∩ 裁剪 的列区间，循环里不再逐像素判裁剪。
            let x0 = 目标.x.max(self.裁剪x0) - 目标.x;
            let x1 = (目标.右().min(self.裁剪x1 as i64) - 目标.x as i64).max(0) as i32;
            if x1 <= x0 {
                行 += 1;
                continue;
            }
            let mut 列 = x0 as u32;
            let 止 = x1 as u32;
            while 列 < 止 {
                let 源i = (行 as usize) * (源跨距 as usize) + 列 as usize;
                if let Some(色) = 源.get(源i) {
                    let 目x = 目标.x + 列 as i32;
                    unsafe {
                        *self
                            .基址
                            .add(目y as usize * self.跨距像素 as usize + 目x as usize) = *色;
                    }
                }
                列 += 1;
            }
            self.排空累计(止 - x0 as u32);
            行 += 1;
        }
    }

    fn 文本(&mut self, 位置: 点, 内容: &str, 色: 颜色, _字号: u16) {
        let fg = 色.到ARGB();
        let mut x = 位置.x;
        for ch in 内容.chars() {
            let cp = ch as u32;
            // 变体选择符零宽：不推进 x，也不交给字库（否则会画成缺字方框）。
            if 变体选择符(ch) {
                continue;
            }
            let 列 = 字形列宽(cp);
            if 列 <= 0 {
                x += 8;
                continue;
            }
            let 宽 = 列 * 8;
            if 位置.y + 16 <= self.裁剪y0 || 位置.y >= self.裁剪y1 || x >= self.裁剪x1 {
                x += 宽;
                continue;
            }
            let bg = self.取像素(x, 位置.y);
            // 全屏与窗口统一走 Rust 栅格化：写 self.基址（LFB 或窗口缓冲），
            // 逐像素裁剪。fbcon 只提供字模数据，不再画任何像素。
            self.盒内字形(cp, x, 位置.y, 宽, fg, bg);
            x += 宽;
        }
    }

    /// 彩色字形按 `盒` 等比缩放居中：字库里 32×32 的位图塞进 16px 字格会糊，
    /// 这里跳过字格直接贴原图（同尺寸时逐像素原样，无重采样）。
    fn 彩色字形(&mut self, 盒: 矩形, 码: u32, 底色: 颜色) {
        self.彩色字形绘制(盒, 码, 底色, false);
    }

    /// 同 `彩色字形`，但贴图前左右翻转（绘制层镜像，不改字库）。
    fn 彩色字形镜像(&mut self, 盒: 矩形, 码: u32, 底色: 颜色) {
        self.彩色字形绘制(盒, 码, 底色, true);
    }

    /// 应用自带图标：位图由调用方硬编码（B,G,R,A），内核负责缩放 + alpha 混合。
    /// 内核接口直写帧缓冲、不认裁剪，因此只要求盒子不出屏。
    fn 图标(&mut self, 盒: 矩形, 源: &[u8], 宽: u32, 高: u32) {
        if 盒.空() || 宽 == 0 || 高 == 0 || self.基址.is_null() {
            return;
        }
        if 源.len() < (宽 as usize) * (高 as usize) * 4 {
            return;
        }
        self.盒内位图(源, 宽, 高, 盒.x, 盒.y, 盒.宽, 盒.高);
        self.排空累计(盒.宽 * 盒.高);
    }

    /// 彩色字形圆盘：底色重建为黑、裁内切圆，再按顺时针 `角度`（度）贴放。
    /// 源图与旋转结果各缓存一份，静止角度每帧只做一次贴图。
    fn 彩色字形圆盘(&mut self, 盒: 矩形, 码: u32, 底色: 颜色, 角度: u16, 镜像: bool) {
        if 盒.空() {
            return;
        }
        if !self.容器
            && (盒.x < 0 || 盒.y < 0 || 盒.右() > self.宽 as i64 || 盒.下() > self.高 as i64)
        {
            return;
        }
        if !重建圆盘(码, 镜像) {
            // 位图缺失或超尺寸：退回原图，至少不会画出空白块。
            self.彩色字形绘制(盒, 码, 底色, 镜像);
            return;
        }
        旋转圆盘(角度 % 360);
        let 源宽 = unsafe { 圆盘宽 } as i32;
        let 源高 = unsafe { 圆盘高 } as i32;
        self.设裁剪(矩形::新(0, 0, self.宽, self.高));
        self.填矩形(盒, 底色);
        let 盒宽 = 盒.宽 as i32;
        let 盒高 = 盒.高 as i32;
        let mut 宽 = 盒宽;
        let mut 高 = (源高 as i64 * 盒宽 as i64 / 源宽 as i64) as i32;
        if 高 > 盒高 {
            高 = 盒高;
            宽 = (源宽 as i64 * 盒高 as i64 / 源高 as i64) as i32;
        }
        if 宽 <= 0 || 高 <= 0 {
            return;
        }
        let 位置x = 盒.x + (盒宽 - 宽) / 2;
        let 位置y = 盒.y + (盒高 - 高) / 2;
        let n = (源宽 as usize) * (源高 as usize) * 4;
        let 源 = unsafe {
            core::slice::from_raw_parts(core::ptr::addr_of!(圆盘帧[0]), n)
        };
        self.盒内位图(
            源,
            源宽 as u32,
            源高 as u32,
            位置x,
            位置y,
            宽 as u32,
            高 as u32,
        );
        self.排空累计((宽 * 高) as u32);
    }

    /// 字库真实列宽：ASCII 1 列 8px、CJK 2 列 16px；未知字符退回字号一半。
    fn 字符宽(&self, ch: char, 字号: u16) -> u32 {
        if 变体选择符(ch) {
            return 0;
        }
        let 列 = 字形列宽(ch as u32);
        if 列 > 0 {
            (列 as u32) * 8
        } else {
            字号 as u32 / 2
        }
    }

    fn 文本度量(&self, 内容: &str, 字号: u16) -> u32 {
        let mut 宽 = 0u32;
        for ch in 内容.chars() {
            宽 += self.字符宽(ch, 字号);
        }
        宽
    }

    fn 设裁剪(&mut self, 盒: 矩形) {
        let 交 = 盒
            .相交(&矩形::新(0, 0, self.宽, self.高))
            .unwrap_or(矩形::零());
        self.裁剪x0 = 交.x;
        self.裁剪y0 = 交.y;
        self.裁剪x1 = 交.右() as i32;
        self.裁剪y1 = 交.下() as i32;
    }

    /// 毛玻璃：盒内做 3×3 盒式模糊（按半径 1~3 遍），再以 `色调` 做 source-over 混合。
    /// 直接读写显存，不做额外缓冲；只用于面板这类小面积。
    fn 毛玻璃(&mut self, 盒: 矩形, 圆角: u16, 半径: u8, 色调: 颜色) {
        if 盒.空() || 色调.a == 0 || self.基址.is_null() {
            return;
        }
        let x0 = 盒.x.max(self.裁剪x0).max(0);
        let y0 = 盒.y.max(self.裁剪y0).max(0);
        let x1 = 盒.右()
            .min(self.裁剪x1 as i64)
            .min(self.宽 as i64) as i32;
        let y1 = 盒.下()
            .min(self.裁剪y1 as i64)
            .min(self.高 as i64) as i32;
        if x1 <= x0 || y1 <= y0 {
            return;
        }
        let 跨距 = self.跨距像素 as usize;
        let 屏宽 = self.宽 as i32;
        let 屏高 = self.高 as i32;
        let 基址 = self.基址;
        let 圆 = 圆角 as i32;
        // 3×3 迭代近似高斯：遍数越多越"液态"，面板面积上限约 5 遍。
        let 遍数 = if 半径 >= 16 {
            5
        } else if 半径 >= 12 {
            4
        } else if 半径 >= 8 {
            3
        } else if 半径 >= 4 {
            2
        } else {
            1
        };
        let mut 遍 = 0;
        while 遍 < 遍数 {
            let mut y = y0;
            while y < y1 {
                let 上 = (y - 1).clamp(0, 屏高 - 1) as usize * 跨距;
                let 中 = y as usize * 跨距;
                let 下 = (y + 1).clamp(0, 屏高 - 1) as usize * 跨距;
                let mut x = x0;
                while x < x1 {
                    if 圆 > 0 && !圆角内(x, y, 盒, 圆) {
                        x += 1;
                        continue;
                    }
                    let 左 = (x - 1).clamp(0, 屏宽 - 1) as usize;
                    let 自 = x as usize;
                    let 右 = (x + 1).clamp(0, 屏宽 - 1) as usize;
                    unsafe {
                        let a = *基址.add(上 + 左);
                        let b = *基址.add(上 + 自);
                        let c = *基址.add(上 + 右);
                        let d = *基址.add(中 + 左);
                        let e = *基址.add(中 + 自);
                        let f = *基址.add(中 + 右);
                        let g = *基址.add(下 + 左);
                        let h = *基址.add(下 + 自);
                        let i = *基址.add(下 + 右);
                        let r = (((a >> 16) & 0xFF)
                            + ((b >> 16) & 0xFF)
                            + ((c >> 16) & 0xFF)
                            + ((d >> 16) & 0xFF)
                            + ((e >> 16) & 0xFF)
                            + ((f >> 16) & 0xFF)
                            + ((g >> 16) & 0xFF)
                            + ((h >> 16) & 0xFF)
                            + ((i >> 16) & 0xFF))
                            / 9;
                        let gg = (((a >> 8) & 0xFF)
                            + ((b >> 8) & 0xFF)
                            + ((c >> 8) & 0xFF)
                            + ((d >> 8) & 0xFF)
                            + ((e >> 8) & 0xFF)
                            + ((f >> 8) & 0xFF)
                            + ((g >> 8) & 0xFF)
                            + ((h >> 8) & 0xFF)
                            + ((i >> 8) & 0xFF))
                            / 9;
                        let bb = ((a & 0xFF)
                            + (b & 0xFF)
                            + (c & 0xFF)
                            + (d & 0xFF)
                            + (e & 0xFF)
                            + (f & 0xFF)
                            + (g & 0xFF)
                            + (h & 0xFF)
                            + (i & 0xFF))
                            / 9;
                        let 底 = 颜色::rgb(r as u8, gg as u8, bb as u8);
                        *基址.add(中 + 自) = 色调.混合(底).到ARGB();
                    }
                    x += 1;
                }
                y += 1;
            }
            遍 += 1;
        }
    }

    fn 提交(&mut self) {}
}

// ============================================================================
// 输入
// ============================================================================

/// 一次轮询的结果。
pub struct 输入结果 {
    pub 位置: 点,
    pub 移动: bool,
    /// 本帧新按下的键位（bit0 左 / bit1 右 / bit2 中）。
    pub 按下位: u8,
    /// 本帧松开的键位。
    pub 抬起位: u8,
    /// 本圈取到的一个键盘字符（没有则 `None`）。
    pub 字符: Option<u8>,
    /// 本圈累计的滚轮档数（正=向下；0 = 没滚）。
    pub 滚轮: i16,
}

/// 输入状态机：8042 排空 + 指针位置（内核绝对值）+ 按键去抖 + 键盘。
pub struct 输入 {
    /// 上一圈内核报的绝对坐标，只用来判断这一圈有没有位移。
    上次报x: i16,
    上次报y: i16,
    当前键: u8,
    候选键: u8,
    候选帧: u32,
}

impl 输入 {
    pub const fn 新建() -> Self {
        Self {
            上次报x: 0,
            上次报y: 0,
            当前键: 0,
            候选键: 0,
            候选帧: 0,
        }
    }

    /// 每圈调用：排空 8042、取绝对位置、取一个键盘字符。
    ///
    /// `按键` 参数 = 是否到了帧边界（按键去抖按帧计数）。
    pub fn 每圈(&mut self, 按键: bool) -> 输入结果 {
        // 8042 一次取空（上限 128）：留着 = 丢字节 = 3 字节包错位。
        for _ in 0..128 {
            if unsafe { ps2_input_poll_ex() } == 0 {
                break;
            }
        }
        unsafe { usb_xhci_poll() };

        let mut 报x = 0i16;
        let mut 报y = 0i16;
        unsafe { mouse_get_position(&mut 报x, &mut 报y) };
        // 首圈不特殊处理：内核坐标与初值不同就算位移，光标直接落在真实位置。
        let 移动 = 报x != self.上次报x || 报y != self.上次报y;
        self.上次报x = 报x;
        self.上次报y = 报y;

        let mut 按下位 = 0;
        let mut 抬起位 = 0;
        if 按键 {
            let (下, 起) = self.采样按键();
            按下位 = 下;
            抬起位 = 起;
        }

        // 键盘：每圈最多 8 个字符。
        let mut 字符 = None;
        for _ in 0..8 {
            let c = unsafe { kbd_read_char() };
            if c < 0 {
                break;
            }
            if 字符.is_none() {
                字符 = Some(c as u8);
            }
        }

        // 滚轮累计值取一次清零：桌面的窗口层按命中窗口投递，应用从窗口队列取。
        let 轮 = 取滚轮().clamp(i16::MIN as i32, i16::MAX as i32) as i16;

        输入结果 {
            位置: 点::新(报x as i32, 报y as i32),
            移动,
            按下位,
            抬起位,
            字符,
            滚轮: 轮,
        }
    }

    /// 帧边界采一次按键，返回 (新按下位, 新松开的位)。
    fn 采样按键(&mut self) -> (u8, u8) {
        let 原始 = unsafe { mouse_get_buttons() };
        if 原始 == self.候选键 {
            self.候选帧 += 1;
        } else {
            self.候选键 = 原始;
            self.候选帧 = 1;
        }
        // 真点击持续 ≥100ms(≈6 帧)；错位包解出的假按键只活一个包(≈1 帧)。
        let 键 = if 原始 == self.当前键 {
            self.当前键
        } else if (原始 & !self.当前键) == 0 {
            原始 // 只松开了某键：立即生效
        } else if self.候选帧 >= 3 {
            原始
        } else {
            self.当前键
        };
        let 下 = 键 & !self.当前键;
        let 起 = self.当前键 & !键;
        self.当前键 = 键;
        (下, 起)
    }
}

// ============================================================================
// 帧钟
// ============================================================================

/// 固定帧率节拍器：没到点就自旋等待（不 sleep、不让出）。
///
/// 桌面上让出 CPU 在单核虚拟机里可能再也调度不回来（实测首帧后整体冻结），
/// 故与第 1 代一致：常驻任务用短自旋维持节奏，抢占交给内核时间片。
pub struct 帧钟 {
    上次: u64,
    间隔: u64,
}

impl 帧钟 {
    pub fn 新建(间隔毫秒: u32) -> Self {
        Self {
            上次: unsafe { platform_get_time_us() },
            间隔: 间隔毫秒 as u64 * 1000,
        }
    }

    /// 到点返回 `true`；没到点则自旋 1ms 后返回 `false`。
    pub fn 到点(&mut self) -> bool {
        let 现在 = unsafe { platform_get_time_us() };
        if 现在.wrapping_sub(self.上次) < self.间隔 {
            unsafe { platform_spin_wait(1000) };
            return false;
        }
        self.上次 = 现在;
        true
    }
}

// ============================================================================
// 应用主循环（桌面以外的 Aura 2.0 应用共用）
// ============================================================================

use aura_graphics_engine_2::图形行为::{按键, 事件, 修饰键};

/// 一个 Aura 2.0 应用需要实现的最小接口。
///
/// 桌面不走这条（它有自己的光标增量与诊断），其余应用只要实现这 5 个方法，
/// 由 [`跑应用`] 统一驱动输入、帧节奏与绘制。
pub trait 应用 {
    /// 客户区尺寸变化。
    fn 调整(&mut self, 宽: u32, 高: u32);
    fn 事件(&mut self, 输入: &事件);
    fn 更新(&mut self);
    fn 需要重绘(&self) -> bool;
    fn 绘制(&mut self, 画布: &mut dyn 画布);
    fn 光标增量(&mut self, _画布: &mut dyn 画布) -> bool {
        false
    }
}

/// 运行一个应用，直到退出（正常不返回）。
///
/// 桌面为它建了窗口槽时走**窗口模式**：内容画到共享离屏缓冲，事件从窗口队列取，
/// 8042 输入完全由桌面独占。没有窗口（例如终端里直接跑）时回退到整屏模式。
pub fn 跑应用<A: 应用>(应: &mut A) -> i32 {
    if let Some((号, 画布)) = 打开窗口画布() {
        return 跑应用窗口(应, 号, 画布);
    }
    /* 【盒子约束】绝不回退整屏。整屏画布的基址是 LFB，应用按自己的布局
       画出来的文字/图标会按 (0,0) 直接落到屏幕左上角、污染桌面，还会越界
       触发 #PF（实测：设置界面导航文字全跑到窗口外）。没有窗口就宁可不画。
       先重试认领，处理"应用任务比桌面建槽早被调度"的时序差。 */
    for _ in 0..64 {
        泵调度(1);
        if let Some((号, 画布)) = 打开窗口画布() {
            return 跑应用窗口(应, 号, 画布);
        }
    }
    // 仍无窗口：安静退出，桌面会在窗口里画"应用未启动"提示。
    -3
}

/// 窗口模式主循环：桌面负责合成/输入/几何，应用只负责内容与自己的事件。
fn 跑应用窗口<A: 应用>(应: &mut A, 号: u32, 初画布: 屏幕画布) -> i32 {
    let mut 画布 = 初画布;
    应.调整(画布.宽(), 画布.高());
    let mut 帧钟 = 帧钟::新建(16);
    let mut 上次宽 = 画布.宽();
    let mut 上次高 = 画布.高();

    loop {
        let 状态 = 窗口状态(号);
        if 状态 == 窗口请求关闭 {
            共享窗口::设状态(号, 窗口请求关闭);
            退出(0);
        }

        // 拖动/缩放/最大化：几何变了就换一块新缓冲并通知应用重排。
        let (_, _, w, h) = 窗口几何(号);
        if w != 上次宽 || h != 上次高 {
            if let Some(c) = 窗口画布(号) {
                画布 = c;
                上次宽 = 画布.宽();
                上次高 = 画布.高();
                应.调整(上次宽, 上次高);
            }
        }

        // 事件由桌面投递，坐标已是客户区相对坐标。
        while let Some(e) = 窗口取事件(号) {
            应.事件(&e);
        }

        let 帧 = 帧钟.到点();
        // 窗口模式是多任务：桌面要排空输入/合成，应用必须主动让出 CPU。
        // 帧钟是自旋等待，不 yield 的话单核上桌面任务会饿死。
        unsafe { sched_yield() };
        if !帧 || 状态 == 窗口最小化 {
            continue;
        }

        应.更新();
        let 需要 = 应.需要重绘();
        if 需要 || !应.光标增量(&mut 画布) {
            应.绘制(&mut 画布);
            窗口标脏(号);
        }
    }
}

/// 按窗口号重建离屏画布（尺寸变化后）。
fn 窗口画布(号: u32) -> Option<屏幕画布> {
    let (_, _, w, h) = 窗口几何(号);
    let p = 共享窗口::像素(号);
    if p.is_null() || w == 0 || h == 0 {
        return None;
    }
    unsafe {
        FB宽 = w;
        FB高 = h;
        FB跨距 = w * 4;
        FB基址 = p;
    }
    Some(屏幕画布 {
        宽: w,
        高: h,
        跨距像素: w,
        基址: p,
        裁剪x0: 0,
        裁剪y0: 0,
        裁剪x1: w as i32,
        裁剪y1: h as i32,
        绘制计数: 0,
        不排空: true,
        容器: true,
    })
}

/// 整屏兼容模式（保留给显式的整屏程序；常规应用不再自动回退到这里）。
#[allow(dead_code)]
fn 跑应用全屏<A: 应用>(应: &mut A) -> i32 {
    let mut 画布 = match 打开屏幕() {
        Some(c) => c,
        None => return 1,
    };
    应.调整(画布.宽(), 画布.高());

    let mut 输入 = 输入::新建();
    let mut 帧钟 = 帧钟::新建(16);

    loop {
        let 帧 = 帧钟.到点();
        let 结果 = 输入.每圈(帧);

        if 结果.移动 {
            应.事件(&事件::移动(结果.位置));
        }
        if let Some(c) = 结果.字符 {
            应.事件(&事件::键盘 {
                码: c as u32,
                按下: true,
                修饰: 修饰键::无,
                重复: false,
            });
        }
        if 结果.滚轮 != 0 {
            应.事件(&事件::滚轮 {
                位置: 结果.位置,
                增量: 结果.滚轮,
                修饰: 修饰键::无,
            });
        }
        if !帧 {
            continue;
        }
        for (位, 语义) in [(1u8, 按键::左), (2, 按键::右), (4, 按键::中)] {
            if 结果.按下位 & 位 != 0 {
                应.事件(&事件::按下 {
                    位置: 结果.位置,
                    键: 语义,
                    双击: false,
                    修饰: 修饰键::无,
                });
            }
            if 结果.抬起位 & 位 != 0 {
                应.事件(&事件::抬起 {
                    位置: 结果.位置,
                    键: 语义,
                    修饰: 修饰键::无,
                });
            }
        }

        应.更新();
        if 应.需要重绘() {
            应.绘制(&mut 画布);
        } else if !应.光标增量(&mut 画布) {
            应.绘制(&mut 画布);
        }
    }
}

// ============================================================================
// 内核文件/时钟薄封装
// ============================================================================

pub struct 时钟 {
    pub 年: u16,
    pub 月: u8,
    pub 日: u8,
    pub 时: u8,
    pub 分: u8,
    pub 秒: u8,
}

pub fn 现在时刻() -> 时钟 {
    let mut 时 = 0i32;
    let mut 分 = 0i32;
    let mut 秒 = 0i32;
    let mut 年 = 0i32;
    let mut 月 = 0i32;
    let mut 日 = 0i32;
    unsafe {
        time_get_now(&mut 时, &mut 分, &mut 秒);
        time_get_date(&mut 年, &mut 月, &mut 日);
    }
    时钟 {
        年: 年 as u16,
        月: 月 as u8,
        日: 日 as u8,
        时: 时 as u8,
        分: 分 as u8,
        秒: 秒 as u8,
    }
}

pub fn 家目录() -> *const u8 {
    unsafe { sys_get_home_dir() }
}

pub fn 列目录(路径: &[u8], 回调: &mut dyn FnMut(&str, bool)) {
    struct 上下文<'a> {
        回调: &'a mut dyn FnMut(&str, bool),
    }
    extern "C" fn 桥(name: *const u8, is_dir: bool, arg: *mut c_void) {
        if name.is_null() || arg.is_null() {
            return;
        }
        let 上 = unsafe { &mut *(arg as *mut 上下文) };
        let mut 长 = 0usize;
        unsafe {
            while 长 < 255 && *name.add(长) != 0 {
                长 += 1;
            }
            let 字节 = core::slice::from_raw_parts(name, 长);
            if let Ok(s) = core::str::from_utf8(字节) {
                (上.回调)(s, is_dir);
            }
        }
    }
    let mut 上 = 上下文 { 回调 };
    unsafe {
        sys_listdir(路径.as_ptr(), 桥, &mut 上 as *mut 上下文 as *mut c_void);
    }
}

pub fn 读文件(路径: &[u8], 缓冲: &mut [u8]) -> usize {
    unsafe {
        let fd = sys_open(路径.as_ptr(), 0, 0);
        if fd < 0 {
            return 0;
        }
        let n = sys_read(fd, 缓冲.as_mut_ptr(), 缓冲.len());
        sys_close(fd);
        if n <= 0 {
            0
        } else {
            n as usize
        }
    }
}

/// 文件长度（字节）；打不开/空文件返回 0。
pub fn 文件长度(路径: &[u8]) -> u32 {
    const SEEK_END: i32 = 2;
    unsafe {
        let fd = sys_open(路径.as_ptr(), 0, 0);
        if fd < 0 {
            return 0;
        }
        let n = sys_lseek(fd, 0, SEEK_END);
        sys_close(fd);
        if n <= 0 {
            0
        } else {
            n as u32
        }
    }
}

/// 只读文件的一段，不整包读入（应用图标只取包尾几十 KB）。
/// 返回实际读到的字节数（0 = 打不开/偏移越界）。
pub fn 读文件范围(路径: &[u8], 偏移: u32, 缓冲: &mut [u8]) -> usize {
    const SEEK_SET: i32 = 0;
    unsafe {
        let fd = sys_open(路径.as_ptr(), 0, 0);
        if fd < 0 {
            return 0;
        }
        if sys_lseek(fd, 偏移 as i64, SEEK_SET) < 0 {
            sys_close(fd);
            return 0;
        }
        let n = sys_read(fd, 缓冲.as_mut_ptr(), 缓冲.len());
        sys_close(fd);
        if n <= 0 {
            0
        } else {
            n as usize
        }
    }
}

pub fn 删文件(路径: &[u8]) -> bool {
    unsafe { sys_unlink(路径.as_ptr()) == 0 }
}

/// 覆盖写一个小文件（O_WRONLY|O_CREAT|O_TRUNC）。
pub fn 写文件(路径: &[u8], 内容: &[u8]) -> bool {
    const O_WRONLY: i32 = 0o1;
    const O_CREAT: i32 = 0o100;
    const O_TRUNC: i32 = 0o1000;
    unsafe {
        let fd = sys_open(路径.as_ptr(), O_WRONLY | O_CREAT | O_TRUNC, 0o644);
        if fd < 0 {
            return false;
        }
        let n = sys_write(fd, 内容.as_ptr(), 内容.len());
        sys_close(fd);
        n == 内容.len() as isize
    }
}

/// 新建目录；已存在按失败处理。
pub fn 建目录(路径: &[u8]) -> bool {
    unsafe { sys_mkdir(路径.as_ptr()) == 0 }
}

/// 启动应用。`路径` / `参数` 都必须以 NUL 结尾（调用方负责）。
/// `参数` 非空时按第 1 代约定：argv[0] 是目标文件路径，argv 只带它。
pub fn 启动程序(路径: &[u8], 参数: Option<&[u8]>) -> i32 {
    match 参数 {
        None => unsafe { run_user_app(路径.as_ptr(), 0, core::ptr::null_mut()) },
        Some(参) => {
            let 表 = [参.as_ptr()];
            unsafe { run_user_app(路径.as_ptr(), 1, 表.as_ptr() as *mut *const u8) }
        }
    }
}

pub fn 关机() {
    unsafe { acpi_poweroff() };
}

/// 启动应用任务后**立即返回**（真窗口模型用，返回 tid）。
///
/// 桌面主循环必须继续跑：它要排空 8042、合成各窗口、处理标题栏/任务栏。
/// 同步 `while app_task_alive { sched_yield }` 会冻住事件循环 —— 内核
/// `run_user_app` 的注释也明确写了「实测双击即卡死」。
pub fn 启动程序任务(路径: &[u8], 参数: Option<&[u8]>) -> u32 {
    let mut 表 = [core::ptr::null(); 2];
    let argc = match 参数 {
        Some(参) => {
            表[0] = 参.as_ptr();
            1
        }
        None => 0,
    };
    unsafe { run_app_as_task(路径.as_ptr(), argc, 表.as_ptr(), 1) }
}

/// 【已弃用】同步等待版，仅给不跑窗口的调用方（终端）保留。
/// 桌面请勿使用：会冻结事件循环。
pub fn 启动程序并等待(路径: &[u8], 参数: Option<&[u8]>) -> i32 {
    let mut 表 = [core::ptr::null(); 2];
    let argc = match 参数 {
        Some(参) => {
            表[0] = 参.as_ptr();
            1
        }
        None => 0,
    };
    // pri=1 是加载器约定的应用档（只落蓝），不是实时优先级。
    let tid = unsafe { run_app_as_task(路径.as_ptr(), argc, 表.as_ptr(), 1) };
    if tid == 0 {
        return -1;
    }
    unsafe {
        while app_task_alive(tid) != 0 {
            sched_yield();
        }
    }
    0
}

/// 结束当前应用任务：加载器长跳回任务体，任务被调度器回收，桌面随即恢复。
pub fn 退出(code: i32) -> ! {
    unsafe { kapi_exit(code) }
}

pub fn 重启() {
    unsafe { acpi_reboot() };
}
