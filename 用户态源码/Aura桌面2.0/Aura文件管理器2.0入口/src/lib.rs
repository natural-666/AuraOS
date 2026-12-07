//! # Aura 文件管理器 2.0 —— 可执行入口
//!
//! 壳只做三件事：把 VFS 列目录接成 [`宿主`] trait、按帧驱动 UI、Esc 结束任务回桌面。
//! 界面在 `Aura文件管理器2.0`，平台在 `Aura运行时2.0`，加载器把本包作为独立任务拉起。

#![no_std]
#![allow(non_snake_case)]

use core::panic::PanicInfo;

use core::ffi::c_void;

use aura_files_2::宿主::{名称容量, 磁盘信息, 路径容量};
use aura_files_2::{动作, 文件管理器, 宿主接口 as 宿主};
use aura_graphics_engine_2::图形行为::事件;
use aura_graphics_engine_2::图形渲染::画布;
use aura_runtime_2 as 运行时;
use aura_runtime_2::应用 as 应用接口;

#[panic_handler]
fn 恐慌(_: &PanicInfo) -> ! {
    // 应用崩溃不该拖垮内核：结束本任务，桌面立刻恢复。
    运行时::退出(101)
}

/// crt0 在 `main` 返回后调用。应用退出 = 任务结束，控制权回桌面。
#[no_mangle]
pub extern "C" fn exit_app(code: i32) {
    运行时::退出(code)
}

// ============================================================================
// 宿主
// ============================================================================

/// 列目录用的 NUL 结尾缓冲（sys_listdir 只认 C 串）。
static mut 路径缓冲: [u8; 路径容量] = [0; 路径容量];
/// 打开文件用的 NUL 结尾缓冲，和列目录的分开，避免启动途中被覆盖。
static mut 启动缓冲: [u8; 路径容量] = [0; 路径容量];
/* ---- 磁盘池：内核 disk_enum 的真实回调 ---- */
const 磁盘上限: usize = 8;
static mut 磁盘表: [磁盘信息; 磁盘上限] = [磁盘信息::空(); 磁盘上限];
static mut 磁盘量: usize = 0;

extern "C" {
    fn disk_enum(
        回调: extern "C" fn(*const u8, *const u8, u64, u64, bool, *mut c_void),
        参: *mut c_void,
    );
    fn disk_get_count() -> i32;
}

unsafe fn 取C串(指针: *const u8) -> &'static str {
    if 指针.is_null() {
        return "";
    }
    let mut 长 = 0usize;
    while 长 < 名称容量 && *指针.add(长) != 0 {
        长 += 1;
    }
    core::str::from_utf8(core::slice::from_raw_parts(指针, 长)).unwrap_or("")
}

extern "C" fn 盘回调(
    名: *const u8,
    标号: *const u8,
    总: u64,
    空: u64,
    _系统: bool,
    _参: *mut c_void,
) {
    unsafe {
        if 磁盘量 >= 磁盘上限 || 名.is_null() {
            return;
        }
        let mut 信 = 磁盘信息::空();
        信.编号 = (磁盘量 + 1) as u32;
        信.总字节 = 总;
        信.空闲字节 = 空;
        信.卷名.设(取C串(名));
        信.标号.设(取C串(标号));
        磁盘表[磁盘量] = 信;
        磁盘量 += 1;
    }
}

/// 重新枚举磁盘池（"此电脑"视图的容量/剩余量会跟着内存实时变化）。
fn 采样磁盘() {
    unsafe {
        磁盘量 = 0;
        let _ = disk_get_count();
        disk_enum(盘回调, core::ptr::null_mut());
    }
}

/// 把 `路径` 写进 `缓冲` 并补 NUL，返回串长（不含 NUL）。
fn 写Nul(缓冲: &mut [u8], 路径: &str) -> usize {
    let 字节 = 路径.as_bytes();
    let 长 = 字节.len().min(缓冲.len() - 1);
    缓冲[..长].copy_from_slice(&字节[..长]);
    缓冲[长] = 0;
    长
}

struct 文件宿主;

impl 宿主 for 文件宿主 {
    fn 磁盘数(&self) -> usize {
        unsafe { 磁盘量 }
    }

    fn 磁盘(&self, 序: usize) -> Option<磁盘信息> {
        unsafe {
            if 序 >= 磁盘量 {
                None
            } else {
                Some(磁盘表[序])
            }
        }
    }

    fn 列举(&self, 路径: &str, 回调: &mut dyn FnMut(&str, bool)) {
        let 串 = unsafe { &mut *core::ptr::addr_of_mut!(路径缓冲) };
        let 长 = 写Nul(串, 路径);
        运行时::列目录(&串[..=长], 回调);
    }
}

// ============================================================================
// 应用壳
// ============================================================================

struct 壳 {
    应: 文件管理器,
    宿: 文件宿主,
}

impl 应用接口 for 壳 {
    fn 调整(&mut self, 宽: u32, 高: u32) {
        // 窗口客户区尺寸由桌面窗口层同步进来。
        self.应.调整(宽, 高);
    }

    fn 事件(&mut self, 输入: &事件) {
        if let 事件::键盘 { 码: 27, 按下: true, .. } = *输入 {
            运行时::退出(0);
        }
        match self.应.事件(&self.宿, 输入) {
            动作::无 => {}
            动作::打开(路径) => {
                let 名 = 路径.取();
                // 只拉起 Aura 包；别的文件类型没有默认应用，忽略。
                if !名.ends_with(".aua") {
                    return;
                }
                let 串 = unsafe { &mut *core::ptr::addr_of_mut!(启动缓冲) };
                let 长 = 写Nul(串, 名);
                // argv[0] 带自身路径。启动即返回：同步等待会冻结本窗口任务，
                // 桌面虽还在跑但本应用整个界面不动，正是上一轮"双击卡死"的同类坑。
                运行时::启动程序(&串[..=长], Some(&串[..=长]));
                self.应.刷新(&self.宿);
            }
        }
    }

    fn 更新(&mut self) {
        采样磁盘();
    }

    fn 需要重绘(&self) -> bool {
        self.应.需要重绘()
    }

    fn 绘制(&mut self, 画布: &mut dyn 画布) {
        self.应.绘制(画布);
    }

    fn 光标增量(&mut self, 画布: &mut dyn 画布) -> bool {
        self.应.光标增量(画布)
    }
}

#[no_mangle]
pub extern "C" fn main(_argc: i32, _argv: *const *const u8) -> i32 {
    采样磁盘();
    let 宿 = 文件宿主;
    let 应 = 文件管理器::新建(&宿);
    let mut 应用 = 壳 { 应, 宿 };
    运行时::跑应用(&mut 应用)
}
