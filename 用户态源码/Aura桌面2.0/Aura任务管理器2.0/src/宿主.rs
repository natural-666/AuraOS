//! 宿主接口 —— 任务管理器需要的内核数据全部从这里进来。
//!
//! 第 1 代直接 `extern sched_enum_tasks / wm_snap_windows / nr_total_pages / net_status_query`，
//! 并且自带 `SchedTaskInfo`、`WMSnapInfo` 两份结构体副本（ABI 一改就错位）。
//! 2.0 把结构体定义收在本模块，宿主负责把内核数据翻译进来：
//! 内核 ABI 变了只改宿主实现，应用逻辑一行不动。

use aura_graphics_engine_2::文本;

/// 任务名容量（第 1 代 `SchedTaskInfo.name` 是 48）。
pub const 名称容量: usize = 40;
/// 窗口标题容量（第 1 代 `WMSnapInfo.title` 是 48）。
pub const 标题容量: usize = 48;
/// 网络状态一次性最多读 511 字节。
pub const 网络容量: usize = 512;

/// 一条调度任务。
#[derive(Clone, Copy, PartialEq, Eq, Debug)]
pub struct 任务信息 {
    pub 名称: 文本<名称容量>,
    pub tid: u32,
    /// 0=系统 1=后台 2=应用（与第 1 代 `kind` 一致）。
    pub 类型: u8,
    /// 0=就绪 1=运行 2=睡眠 3=让出 4=空。
    pub 状态: u8,
    /// 累计 CPU tick。
    pub cpu: u64,
}

impl 任务信息 {
    pub const fn 空() -> Self {
        Self {
            名称: 文本::空(),
            tid: 0,
            类型: 2,
            状态: 0,
            cpu: 0,
        }
    }
}

/// 一个打开的窗口（作为"应用进程"显示）。
#[derive(Clone, Copy, PartialEq, Eq, Debug)]
pub struct 窗口信息 {
    pub id: u32,
    pub 标题: 文本<标题容量>,
    pub 可见: bool,
}

impl 窗口信息 {
    pub const fn 空() -> Self {
        Self { id: 0, 标题: 文本::空(), 可见: false }
    }
}

/// 任务管理器需要的全部环境能力。
pub trait 宿主 {
    // ---- 调度器 ----
    fn 任务数(&self) -> usize;
    fn 任务(&self, 序: usize) -> Option<任务信息>;
    fn 结束任务(&mut self, tid: u32) -> bool;

    // ---- 窗口 ----
    fn 窗口数(&self) -> usize;
    fn 窗口(&self, 序: usize) -> Option<窗口信息>;
    fn 结束窗口(&mut self, id: u32) -> bool;

    // ---- 统计 ----
    fn CPU核心数(&self) -> u32;
    fn 就绪数(&self) -> u32;
    fn 上下文切换(&self) -> u64;
    fn 运行毫秒(&self) -> u64;

    // ---- 内存 ----
    fn 总内存(&self) -> u64;
    fn 空闲内存(&self) -> u64;
    fn 总页数(&self) -> u64;
    fn 空闲页数(&self) -> u64;

    // ---- 网络 ----
    /// 多行文本；返回空串表示协议栈未初始化。
    fn 网络状态(&self) -> 文本<网络容量>;
}
