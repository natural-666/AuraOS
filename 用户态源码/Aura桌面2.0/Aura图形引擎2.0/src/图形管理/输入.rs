//! 输入环 —— 移植自 `窗口管理模块.c` 的输入环实现。
//!
//! 原实现的核心结论（全部保留）：
//!
//! 1. **单生产者 / 单消费者无锁环**：PS/2 中断只写尾，渲染循环只写头。中断上下文
//!    不能拿锁（消费线程持锁时中断进来就是自旋死锁），所以这里不用任何锁。
//! 2. **坐标在中断内固化**：原实现让消费端回填"当前鼠标位置"，环内积压时所有事件
//!    共享同一个最新坐标 → 点击/抬起位置漂移。这里由生产者在推送时就写好坐标。
//! 3. **首次回调丢弃**：VM 启动期鼠标初始化会误报一次按钮变化，不丢弃会误弹右键菜单。
//! 4. **逐键位判定**：左/右/中键分别比较位变化，各自生成按下/抬起（原实现只看左键，
//!    右键菜单因此永远弹不出来）。
//! 5. **纯移动也要成事件**：只在按钮变化时推事件的话，窗口拖拽、悬停高亮全部失效，
//!    而光标因为每帧直接读坐标仍在动 —— 缺陷会被光标掩盖。
//! 6. **相邻 MOVE 合并**：一帧可积压数百个 MOVE，逐个派发会做数百次命中测试，
//!    反过来让 8042 丢字节。只合并**相邻**的 MOVE，其后的按下/抬起/滚轮保持原序。
//!
//! `unsafe` 说明：无锁环必须用 `UnsafeCell` 才能在中断里写、在主循环里读。
//! 本文件是 crate 内**唯一**放行 `unsafe` 的地方，三个不变量写在每个 `unsafe`
//! 块旁边：单生产者、单消费者、槽位在发布前写入。

#![allow(unsafe_code)]

use core::cell::UnsafeCell;
use core::sync::atomic::{AtomicUsize, Ordering};

use crate::图形结构::点;

/// 环形缓冲容量。原实现是 1024（单个事件 40+ 字节、约 40KB）；
/// 2.0 的原始事件只有 16 字节，256 槽（4KB）在同样积压深度下已足够。
pub const 输入环容量: usize = 256;

/// 硬件层原始事件：坐标已固化，尚未翻译成语义事件。
#[derive(Clone, Copy, Debug)]
pub enum 原始事件 {
    鼠标移动 { 位置: 点, 左键按下: bool },
    鼠标按下 { 位置: 点, 键: u8 },
    鼠标抬起 { 位置: 点, 键: u8 },
    滚轮 { 位置: 点, 增量: i8 },
    扫描码 { 码: u8, ascii: u8, 按下: bool },
}

const 空事件: 原始事件 = 原始事件::鼠标移动 {
    位置: 点::零(),
    左键按下: false,
};

/// 鼠标按键位（与 PS/2 包里的 buttons 位一一对应）。
pub const 键位左: u8 = 0x01;
pub const 键位右: u8 = 0x02;
pub const 键位中: u8 = 0x04;

/// SPSC 无锁环。
pub struct 输入环 {
    缓冲: UnsafeCell<[原始事件; 输入环容量]>,
    头: AtomicUsize,
    尾: AtomicUsize,
}

// 安全性：`缓冲` 只在"尾槽"（生产者）与"头槽"（消费者）被访问，两者永不重叠；
// 头/尾用 Acquire/Release 配对，保证槽位内容先于索引发布。因此跨线程共享是安全的。
unsafe impl Sync for 输入环 {}

impl 输入环 {
    pub const fn 新建() -> Self {
        Self {
            缓冲: UnsafeCell::new([空事件; 输入环容量]),
            头: AtomicUsize::new(0),
            尾: AtomicUsize::new(0),
        }
    }

    pub fn 清空(&self) {
        self.头.store(0, Ordering::Relaxed);
        self.尾.store(0, Ordering::Relaxed);
    }

    /// 生产者（中断上下文）调用。满则返回 `false`；调用方可以丢掉这次移动
    /// （下一个移动会带来更新的坐标），但**不应该**丢掉按下/抬起。
    pub fn 推送(&self, 事件: 原始事件) -> bool {
        let 尾 = self.尾.load(Ordering::Relaxed);
        let 下一 = (尾 + 1) % 输入环容量;
        if 下一 == self.头.load(Ordering::Acquire) {
            return false;
        }
        // 安全性：`尾` 槽只属于生产者，本函数是唯一写入者（SPSC 契约）。
        unsafe {
            (*self.缓冲.get())[尾] = 事件;
        }
        // Release：保证槽位写入先于尾索引对消费者可见（原 C 版用 mfence）。
        self.尾.store(下一, Ordering::Release);
        true
    }

    /// 消费者调用。
    pub fn 弹出(&self) -> Option<原始事件> {
        let 头 = self.头.load(Ordering::Relaxed);
        if 头 == self.尾.load(Ordering::Acquire) {
            return None;
        }
        // 安全性：`头` 槽只属于消费者，生产者不会写到它（头==尾的槽位永不被写）。
        let 事件 = unsafe { (*self.缓冲.get())[头] };
        self.头.store((头 + 1) % 输入环容量, Ordering::Release);
        Some(事件)
    }

    /// 只看队首不移除（合并相邻 MOVE 用，仅消费者侧）。
    pub fn 窥视(&self) -> Option<原始事件> {
        let 头 = self.头.load(Ordering::Acquire);
        if 头 == self.尾.load(Ordering::Acquire) {
            return None;
        }
        Some(unsafe { (*self.缓冲.get())[头] })
    }

    /// 丢弃队首（与 [`输入环::窥视`] 配对）。
    pub fn 跳过(&self) {
        让头前进(self);
    }

    pub fn 为空(&self) -> bool {
        self.头.load(Ordering::Acquire) == self.尾.load(Ordering::Acquire)
    }
}

fn 让头前进(环: &输入环) {
    let 头 = 环.头.load(Ordering::Relaxed);
    环.头.store((头 + 1) % 输入环容量, Ordering::Release);
}

impl Default for 输入环 {
    fn default() -> Self {
        Self::新建()
    }
}

/// 把 PS/2 的 buttons 位翻译成"这一位是否按下"，配合逐键位判定使用。
pub fn 位按下(buttons: u8, 位: u8) -> bool {
    buttons & 位 != 0
}
