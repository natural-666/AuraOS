//! 窗口层 —— z 序、焦点、标题栏三键、拖动/缩放、最小化/最大化。
//!
//! 第 1 代把这套状态散在 `窗口管理模块.c` 的全局变量里；2.0 收进一个定长表，
//! 并且**不持有像素**：窗口只是主场景树里的一个容器节点（`根`）+ 一块内容区
//! （`内容`）。所以窗口的绘制仍然走同一条 `构建绘制列表 → 光栅化` 管线，
//! 脏区、裁剪、文本度量对窗口内容自动生效。
//!
//! 两个刻意的设计：
//!
//! * **z 序用单调递增的 `层级`，不移动节点链**。重排节点链会让「按下时记住的
//!   节点号」在拖动过程中失效；层级只在绘制排序时读，节点号全程稳定。
//! * **几何全部绝对坐标**。窗口内容节点的坐标 = 窗口盒 + 内容偏移，由桌面
//!   在窗口移动/缩放后统一重排（见 `桌面` 的 `重排窗口`），引擎不猜测布局。
//!
//! 进程模型（一个窗口对应一个 `.aua`、崩溃隔离、IPC）不在这里：本模块只解决
//! "窗口在哪儿、谁在上面、点中了谁"。

use crate::图形结构::{点, 矩形, 尺寸};
use crate::图形管理::鼠标::{标题键, 标题键命中, 拖动会话, 拖动模式};

/// 同时存在的窗口上限（定长，无堆）。
pub const 最大窗口: usize = 8;

/// 无效窗口号。
pub const 无窗口: u32 = u32::MAX;

/// 标题栏高度。
pub const 标题高: i32 = 28;

/// 缩放手柄宽度。
pub const 边缘宽: i32 = 5;

/// 窗口最小尺寸。
pub const 最小宽: u32 = 220;
pub const 最小高: u32 = 140;

/// 一个窗口。
#[derive(Clone, Copy)]
pub struct 窗口 {
    /// 窗口号（也是应用实例号，由桌面分配）。
    pub 号: u32,
    /// 外层盒（含标题栏），屏幕绝对坐标。
    pub 盒: 矩形,
    /// 标题文本在场景树文本池里的 id（0 = 无标题）。
    pub 标题号: u32,
    /// 窗口容器的节点号（主场景树）。
    pub 根: u32,
    /// 内容区根节点（窗口容器的首子）。
    pub 内容: u32,
    /// 层级：大的在上。
    pub 层级: u32,
    pub 最小化: bool,
    pub 最大化: bool,
    /// 等待宿主销毁（关掉后由桌面回收节点）。
    pub 关闭: bool,
}

impl 窗口 {
    const fn 空() -> Self {
        Self {
            号: 无窗口,
            盒: 矩形::零(),
            标题号: 0,
            根: 0,
            内容: 0,
            层级: 0,
            最小化: false,
            最大化: false,
            关闭: false,
        }
    }

    /// 内容区（去掉标题栏）。
    pub fn 内容盒(&self) -> 矩形 {
        let 高 = (self.盒.高 as i32 - 标题高).max(0) as u32;
        矩形::新(self.盒.x, self.盒.y + 标题高, self.盒.宽, 高)
    }

    pub fn 可见(&self) -> bool {
        !self.最小化
    }
}

/// 窗口表 + 焦点 + 拖动会话。
pub struct 窗口管理器 {
    项: [窗口; 最大窗口],
    用量: usize,
    焦点: u32,
    拖动: 拖动会话,
    层级计数: u32,
    /// 最大化前的几何，还原时用。
    还原盒: [矩形; 最大窗口],
}

impl 窗口管理器 {
    pub const fn 新建() -> Self {
        Self {
            项: [窗口::空(); 最大窗口],
            用量: 0,
            焦点: 无窗口,
            拖动: 拖动会话::新建(),
            层级计数: 1,
            还原盒: [矩形::零(); 最大窗口],
        }
    }

    pub fn 清空(&mut self) {
        self.项 = [窗口::空(); 最大窗口];
        self.用量 = 0;
        self.焦点 = 无窗口;
        self.拖动.结束();
        self.层级计数 = 1;
        self.还原盒 = [矩形::零(); 最大窗口];
    }

    pub fn 用量(&self) -> usize {
        self.用量
    }

    /// 按槽位取（绘制时按层级排序后逐个取）。
    pub fn 槽(&self, i: usize) -> Option<&窗口> {
        if i < self.用量 {
            Some(&self.项[i])
        } else {
            None
        }
    }

    pub fn 槽可变(&mut self, i: usize) -> Option<&mut 窗口> {
        if i < self.用量 {
            Some(&mut self.项[i])
        } else {
            None
        }
    }

    pub fn 索引(&self, 号: u32) -> Option<usize> {
        let mut i = 0;
        while i < self.用量 {
            if self.项[i].号 == 号 {
                return Some(i);
            }
            i += 1;
        }
        None
    }

    pub fn 取(&self, 号: u32) -> Option<&窗口> {
        self.索引(号).map(|i| &self.项[i])
    }

    pub fn 取可变(&mut self, 号: u32) -> Option<&mut 窗口> {
        match self.索引(号) {
            Some(i) => Some(&mut self.项[i]),
            None => None,
        }
    }

    /// 登记一个窗口并置顶。表满返回 `false`。
    pub fn 登记(&mut self, 号: u32, 盒: 矩形, 标题号: u32, 根: u32, 内容: u32) -> bool {
        if 号 == 无窗口 || self.索引(号).is_some() || self.用量 >= 最大窗口 {
            return false;
        }
        let 层级 = self.下一个层级();
        self.项[self.用量] = 窗口 {
            号,
            盒,
            标题号,
            根,
            内容,
            层级,
            最小化: false,
            最大化: false,
            关闭: false,
        };
        self.用量 += 1;
        self.焦点 = 号;
        true
    }

    /// 注销窗口（桌面负责回收场景树节点）。
    pub fn 移除(&mut self, 号: u32) -> bool {
        let i = match self.索引(号) {
            Some(i) => i,
            None => return false,
        };
        let mut k = i;
        while k + 1 < self.用量 {
            self.项[k] = self.项[k + 1];
            self.还原盒[k] = self.还原盒[k + 1];
            k += 1;
        }
        self.用量 -= 1;
        if self.焦点 == 号 {
            self.焦点 = if self.用量 > 0 { self.项[self.用量 - 1].号 } else { 无窗口 };
        }
        true
    }

    pub fn 焦点(&self) -> u32 {
        self.焦点
    }

    pub fn 设焦点(&mut self, 号: u32) {
        if self.索引(号).is_some() {
            self.焦点 = 号;
            self.置顶(号);
        }
    }

    /// 置顶：只改层级号，不动场景树节点链。
    pub fn 置顶(&mut self, 号: u32) {
        let 层级 = self.下一个层级();
        if let Some(w) = self.取可变(号) {
            w.层级 = 层级;
        }
    }

    /// 这个节点号是不是某个窗口的容器根（桌面层遍历时据此跳过）。
    pub fn 是窗口根(&self, 号: u32) -> bool {
        let mut i = 0;
        while i < self.用量 {
            if self.项[i].根 == 号 {
                return true;
            }
            i += 1;
        }
        false
    }

    fn 下一个层级(&mut self) -> u32 {
        let v = self.层级计数;
        self.层级计数 = self.层级计数.wrapping_add(1);
        v
    }

    /// 屏幕坐标命中的最上层可见窗口。
    pub fn 命中(&self, 位置: 点) -> u32 {
        let mut 最优 = 无窗口;
        let mut 最优层级 = 0u32;
        let mut i = 0;
        while i < self.用量 {
            let w = &self.项[i];
            if w.可见() && w.盒.包含(位置) && (最优 == 无窗口 || w.层级 > 最优层级) {
                最优 = w.号;
                最优层级 = w.层级;
            }
            i += 1;
        }
        最优
    }

    /// 按下时调用：标题栏三键优先，其次边缘缩放，最后标题栏拖动。
    ///
    /// 返回命中的标题键（由桌面执行关闭/最小化/最大化）。
    pub fn 按下(&mut self, 位置: 点, _屏幕: 尺寸) -> Option<(u32, 标题键)> {
        let 号 = self.命中(位置);
        if 号 == 无窗口 {
            return None;
        }
        self.设焦点(号);
        let 盒 = self.取(号)?.盒;

        if let Some(键) = 标题键命中(盒, 位置, 标题高) {
            return Some((号, 键));
        }

        let 边 = 拖动会话::边缘命中(盒, 位置, 标题高, 边缘宽);
        if 边 != 0 {
            self.拖动.开始缩放(盒, 位置, 边);
            return None;
        }
        if 位置.y < 盒.y + 标题高 {
            self.拖动.开始移动(盒, 位置);
        }
        None
    }

    /// 指针移动：返回被拖动/缩放的窗口与新几何（调用方据此重排窗口内容）。
    pub fn 更新拖动(&mut self, 当前: 点, 屏幕: 尺寸) -> Option<(u32, 矩形)> {
        if !self.拖动.活动() {
            return None;
        }
        let 号 = self.焦点;
        let 新盒 = self.拖动.更新(当前, 屏幕, 尺寸::新(最小宽, 最小高))?;
        if let Some(w) = self.取可变(号) {
            if !w.最大化 {
                w.盒 = 新盒;
            }
        }
        Some((号, 新盒))
    }

    pub fn 结束拖动(&mut self) {
        self.拖动.结束();
    }

    pub fn 正在拖动(&self) -> bool {
        self.拖动.活动()
    }

    /// 最小化（几何保留，点击任务栏可还原）。
    pub fn 最小化(&mut self, 号: u32) -> bool {
        match self.取可变(号) {
            Some(w) => {
                w.最小化 = true;
                if self.焦点 == 号 {
                    self.焦点 = self.下一个可见焦点(号);
                }
                true
            }
            None => false,
        }
    }

    /// 从最小化恢复并置顶。
    pub fn 还原(&mut self, 号: u32) -> bool {
        if self.取可变(号).is_none() {
            return false;
        }
        if let Some(w) = self.取可变(号) {
            w.最小化 = false;
        }
        self.设焦点(号);
        true
    }

    /// 切换最大化。`工作区` 是不被任务栏遮挡的屏幕区域。
    pub fn 切换最大化(&mut self, 号: u32, 工作区: 矩形) -> bool {
        let i = match self.索引(号) {
            Some(i) => i,
            None => return false,
        };
        if self.项[i].最大化 {
            let 旧 = self.还原盒[i];
            self.项[i].盒 = 旧;
            self.项[i].最大化 = false;
        } else {
            self.还原盒[i] = self.项[i].盒;
            self.项[i].盒 = 工作区;
            self.项[i].最大化 = true;
        }
        true
    }

    fn 下一个可见焦点(&self, 排除: u32) -> u32 {
        let mut 最优 = 无窗口;
        let mut 层级 = 0u32;
        let mut i = 0;
        while i < self.用量 {
            let w = &self.项[i];
            if w.号 != 排除 && w.可见() && (最优 == 无窗口 || w.层级 > 层级) {
                最优 = w.号;
                层级 = w.层级;
            }
            i += 1;
        }
        最优
    }

    /// 绘制顺序：可见窗口按层级从低到高写入 `出`，返回个数。
    ///
    /// 用插入排序（窗口 ≤ 8），不分配、不依赖 `sort`（`no_std` 也无需 alloc）。
    pub fn 绘制顺序(&self, 出: &mut [u32; 最大窗口]) -> usize {
        let mut 数 = 0;
        let mut i = 0;
        while i < self.用量 {
            if self.项[i].可见() {
                let 层级 = self.项[i].层级;
                let mut 位 = 数;
                while 位 > 0 && self.项[出[位 - 1] as usize].层级 > 层级 {
                    出[位] = 出[位 - 1];
                    位 -= 1;
                }
                出[位] = i as u32;
                数 += 1;
            }
            i += 1;
        }
        数
    }
}

impl Default for 窗口管理器 {
    fn default() -> Self {
        Self::新建()
    }
}

/// 窗口拖动模式的对外别名（宿主可能只关心"在拖还是在缩放"）。
pub type 拖动状态 = 拖动模式;
