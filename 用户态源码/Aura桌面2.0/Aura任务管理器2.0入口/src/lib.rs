//! # Aura 任务管理器 2.0 —— 可执行入口
//!
//! 壳只做三件事：把内核数据接成 [`宿主`] trait、按帧驱动 UI、Esc 结束任务回桌面。
//! 界面在 `Aura任务管理器2.0`，平台在 `Aura运行时2.0`，加载器把本包作为独立任务拉起。

#![no_std]
#![allow(non_snake_case)]

use core::panic::PanicInfo;

use aura_graphics_engine_2::图形行为::事件;
use aura_graphics_engine_2::图形渲染::画布;
use aura_graphics_engine_2::文本;
use aura_runtime_2 as 运行时;
use aura_runtime_2::应用 as 应用接口;
use aura_taskman_2::宿主::{网络容量, 标题容量};
use aura_taskman_2::宿主接口 as 宿主;
use aura_taskman_2::{任务信息, 任务管理器, 动作, 窗口信息};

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
// 内核 ABI（与 SchedTaskInfo 逐字段对齐）
// ============================================================================

/// 一次最多取多少任务（与调度器台账容量一致）。
const 任务上限: usize = 64;

#[repr(C)]
#[derive(Clone, Copy)]
struct 内核任务 {
    tid: u32,
    state: i32,
    pri: i32,
    dyn_pri: i32,
    running_on: u32,
    home_cpu: u32,
    policy: u8,
    cpu_time: u64,
    cpu_affinity: u32,
    name: [u8; 24],
    kind: i32,
    run_delay_us: u64,
    preempt_cnt: u32,
    wait_us: u64,
}

const fn 空任务() -> 内核任务 {
    内核任务 {
        tid: 0,
        state: 0,
        pri: 0,
        dyn_pri: 0,
        running_on: 0,
        home_cpu: 0,
        policy: 0,
        cpu_time: 0,
        cpu_affinity: 0,
        name: [0; 24],
        kind: 0,
        run_delay_us: 0,
        preempt_cnt: 0,
        wait_us: 0,
    }
}

extern "C" {
    fn sched_enum_tasks(出: *mut 内核任务, 上限: i32) -> i32;
    fn sched_del_task(tid: u32) -> i32;
    fn sched_cpu_count() -> u32;
    fn sched_ready_count() -> u32;
    fn sched_ctx_switches() -> u64;
    fn kapi_gettime_ms() -> u64;
    fn mem_get_total_bytes() -> u64;
    fn mem_get_free_bytes() -> u64;
    fn nr_total_pages() -> u64;
    fn nr_free_pages() -> u64;
    fn net_status_query(出: *mut u8, 容量: i32) -> i32;
}

// ============================================================================
// 宿主
// ============================================================================

static mut 任务表: [内核任务; 任务上限] = [空任务(); 任务上限];
static mut 任务量: usize = 0;
const 网络缓冲容量: usize = 512;
static mut 网络缓冲: [u8; 网络缓冲容量] = [0; 网络缓冲容量];

/// Rust 窗口共享区槽表（与桌面窗口层共用），最多 8 个。
const 窗口上限: usize = 8;
static mut 窗口表: [u32; 窗口上限] = [0; 窗口上限];
static mut 窗口量: usize = 0;

/// 采样一次窗口槽；"请求关闭"的槽不计入，桌面随后会回收它。
fn 采样窗口() {
    let mut 号 = [0u32; 窗口上限];
    let 数 = 运行时::窗口列表(&mut 号);
    let mut 有效 = 0usize;
    for i in 0..数.min(窗口上限) {
        if 运行时::窗口状态(号[i]) == 运行时::窗口请求关闭 {
            continue;
        }
        unsafe {
            窗口表[有效] = 号[i];
        }
        有效 += 1;
    }
    unsafe {
        窗口量 = 有效;
    }
}

/// 采样一次任务台账；`更新` 前调用，保证 UI 读到的是一帧内的同一份快照。
fn 采样任务() {
    unsafe {
        let 量 = sched_enum_tasks(core::ptr::addr_of_mut!(任务表) as *mut 内核任务, 任务上限 as i32);
        let 量 = if 量 < 0 { 0 } else { 量 as usize };
        任务量 = 量.min(任务上限);
    }
}

struct 任务宿主;

impl 宿主 for 任务宿主 {
    fn 任务数(&self) -> usize {
        unsafe { 任务量 }
    }

    fn 任务(&self, 序: usize) -> Option<任务信息> {
        unsafe {
            if 序 >= 任务量 {
                return None;
            }
            let 源 = &任务表[序];
            let mut 信 = 任务信息::空();
            let mut 长 = 0usize;
            while 长 < 源.name.len() && 源.name[长] != 0 {
                长 += 1;
            }
            let 名 = core::str::from_utf8(&源.name[..长]).unwrap_or("?");
            信.名称.设(名);
            信.tid = 源.tid;
            // 内核 kind：0 系统 / 1 后台 / 2 应用；越界一律按应用。
            信.类型 = 源.kind.clamp(0, 2) as u8;
            // 内核 state：0 就绪 / 1 运行 / 2 睡眠 / 3 让出 / 4 空。
            信.状态 = 源.state.clamp(0, 4) as u8;
            信.cpu = 源.cpu_time;
            Some(信)
        }
    }

    fn 结束任务(&mut self, tid: u32) -> bool {
        unsafe { sched_del_task(tid) >= 0 }
    }

    // 2.0 真窗口：直接读 Rust 窗口共享区（与桌面窗口层同一份数据）。
    fn 窗口数(&self) -> usize {
        unsafe { 窗口量 }
    }

    fn 窗口(&self, 序: usize) -> Option<窗口信息> {
        let 号 = unsafe {
            if 序 >= 窗口量 {
                return None;
            }
            窗口表[序]
        };
        let mut 标题 = [0u8; 标题容量];
        运行时::窗口标题(号, &mut 标题);
        let 长 = 标题.iter().position(|&b| b == 0).unwrap_or(标题容量);
        let 名 = core::str::from_utf8(&标题[..长]).unwrap_or("应用窗口");
        let mut 信 = 窗口信息::空();
        信.标题.设(名);
        信.id = 号;
        信.可见 = 运行时::窗口状态(号) != 运行时::窗口最小化;
        Some(信)
    }

    fn 结束窗口(&mut self, id: u32) -> bool {
        运行时::请求关闭窗口(id)
    }

    fn CPU核心数(&self) -> u32 {
        unsafe { sched_cpu_count() }
    }

    fn 就绪数(&self) -> u32 {
        unsafe { sched_ready_count() }
    }

    fn 上下文切换(&self) -> u64 {
        unsafe { sched_ctx_switches() }
    }

    fn 运行毫秒(&self) -> u64 {
        unsafe { kapi_gettime_ms() }
    }

    fn 总内存(&self) -> u64 {
        unsafe { mem_get_total_bytes() }
    }

    fn 空闲内存(&self) -> u64 {
        unsafe { mem_get_free_bytes() }
    }

    fn 总页数(&self) -> u64 {
        unsafe { nr_total_pages() as u64 }
    }

    fn 空闲页数(&self) -> u64 {
        unsafe { nr_free_pages() as u64 }
    }

    fn 网络状态(&self) -> 文本<网络容量> {
        let mut 出: 文本<网络容量> = 文本::空();
        unsafe {
            let 量 = net_status_query(core::ptr::addr_of_mut!(网络缓冲) as *mut u8, 网络缓冲容量 as i32);
            if 量 > 0 {
                let 长 = (量 as usize).min(网络缓冲容量);
                let 字节 = core::slice::from_raw_parts(core::ptr::addr_of!(网络缓冲) as *const u8, 长);
                if let Ok(内容) = core::str::from_utf8(字节) {
                    出.设(内容);
                }
            }
        }
        出
    }
}

// ============================================================================
// 应用壳
// ============================================================================

struct 壳 {
    应: 任务管理器,
    宿: 任务宿主,
}

impl 应用接口 for 壳 {
    fn 调整(&mut self, 宽: u32, 高: u32) {
        // 整屏：应用自己铺满客户区，不留窗口边框。
        self.应.调整(宽, 高);
    }

    fn 事件(&mut self, 输入: &事件) {
        if let 事件::键盘 { 码: 27, 按下: true, .. } = *输入 {
            运行时::退出(0);
        }
        match self.应.事件(输入) {
            动作::无 => {}
            动作::结束任务(tid) => {
                self.宿.结束任务(tid);
            }
            动作::结束窗口(id) => {
                self.宿.结束窗口(id);
            }
        }
    }

    fn 更新(&mut self) {
        采样任务();
        采样窗口();
        self.应.更新(&self.宿);
    }

    fn 需要重绘(&self) -> bool {
        self.应.需要重绘()
    }

    fn 绘制(&mut self, 画布: &mut dyn 画布) {
        self.应.绘制(&self.宿, 画布);
    }

    fn 光标增量(&mut self, 画布: &mut dyn 画布) -> bool {
        self.应.光标增量(画布)
    }
}

#[no_mangle]
pub extern "C" fn main(_argc: i32, _argv: *const *const u8) -> i32 {
    let mut 应用 = 壳 {
        应: 任务管理器::新建(),
        宿: 任务宿主,
    };
    运行时::跑应用(&mut 应用)
}
