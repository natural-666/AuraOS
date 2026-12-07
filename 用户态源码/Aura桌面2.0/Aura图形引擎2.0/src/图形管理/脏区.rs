//! 脏区表 —— 一帧里只重画"变过的那几块"。
//!
//! 引擎仍然每帧重建绘制列表（遍历节点树是纯 CPU、代价与节点数成正比），
//! 但**光栅化只发生在脏矩形里**：像素量与脏区面积成正比，而不是屏幕面积。
//! 桌面静止时（鼠标不动、时钟没跳秒）脏区为空，一帧的像素工作量是 0。
//!
//! 三条约束决定这里只能放定长数组：
//!
//! * `no_std` + 零分配：不能 `Vec<矩形>`；
//! * 脏区数量失控（每个像素一个区）时，逐个重画比整屏还慢 —— 超过
//!   [`最大脏区`] 或总面积过半就直接退化成整屏重绘；
//! * 相邻的小脏区要合并：一个图标悬停 + 离开会留下两块，合并成一块后
//!   只需一次命令重放。

use crate::图形结构::矩形;

/// 一帧最多保留多少个独立脏区（超出即退化为整屏）。
pub const 最大脏区: usize = 24;

/// 两个脏区在任一方向上的间隙不超过它，就合并成一个包围盒。
const 合并间隙: i32 = 2;

/// 定长脏区集合。
#[derive(Clone, Copy)]
pub struct 脏区表 {
    区: [矩形; 最大脏区],
    用量: usize,
    /// true = 整屏重绘（首帧、视口变化、场景重建、脏区溢出）。
    全屏: bool,
}

impl 脏区表 {
    /// 新建即"整屏脏"：第一帧没有上一帧可复用。
    pub const fn 新建() -> Self {
        Self {
            区: [矩形::零(); 最大脏区],
            用量: 0,
            全屏: true,
        }
    }

    pub fn 清空(&mut self) {
        self.用量 = 0;
        self.全屏 = false;
    }

    /// 标记整屏重绘（场景重建、主题切换等无法局部化的变化）。
    pub fn 标记全屏(&mut self) {
        self.全屏 = true;
        self.用量 = 0;
    }

    pub fn 全屏(&self) -> bool {
        self.全屏
    }

    pub fn 用量(&self) -> usize {
        self.用量
    }

    pub fn 取(&self, i: usize) -> Option<矩形> {
        if i < self.用量 {
            Some(self.区[i])
        } else {
            None
        }
    }

    /// 标记一块矩形为脏。空矩形、整屏模式、退化情况都安全。
    pub fn 标记(&mut self, 盒: 矩形) {
        if self.全屏 || 盒.空() {
            return;
        }
        // 与已有脏区相交/贴近的先合并，避免"拖拽一次留下几十块"。
        let mut 新 = 盒;
        let mut i = 0;
        while i < self.用量 {
            if 相连(&self.区[i], &新) {
                新 = 包围(self.区[i], 新);
                self.移除(i);
                i = 0;
                continue;
            }
            i += 1;
        }
        if self.用量 >= 最大脏区 {
            // 脏区太碎：合并的收益已经抵不过重放次数，直接整屏。
            self.标记全屏();
            return;
        }
        self.区[self.用量] = 新;
        self.用量 += 1;
    }

    /// 是否该放弃局部重绘：脏区总面积超过视口的 60%。
    ///
    /// 局部重绘每个区都要完整重放一遍绘制列表（O(命令数)），
    /// 面积过半后整屏一次走完更划算。
    pub fn 需要全屏(&self, 视口: 矩形) -> bool {
        if self.全屏 {
            return true;
        }
        if self.用量 == 0 {
            return false;
        }
        let 视口面积 = 视口.宽 as u64 * 视口.高 as u64;
        if 视口面积 == 0 {
            return true;
        }
        let mut 面积 = 0u64;
        let mut i = 0;
        while i < self.用量 {
            面积 += self.区[i].宽 as u64 * self.区[i].高 as u64;
            i += 1;
        }
        面积 * 5 >= 视口面积 * 3
    }

    fn 移除(&mut self, i: usize) {
        if i >= self.用量 {
            return;
        }
        let mut k = i;
        while k + 1 < self.用量 {
            self.区[k] = self.区[k + 1];
            k += 1;
        }
        self.用量 -= 1;
    }
}

impl Default for 脏区表 {
    fn default() -> Self {
        Self::新建()
    }
}

/// 两矩形的包围盒。
fn 包围(a: 矩形, b: 矩形) -> 矩形 {
    let 左 = a.x.min(b.x);
    let 上 = a.y.min(b.y);
    let 右 = a.右().max(b.右());
    let 下 = a.下().max(b.下());
    矩形::新(左, 上, (右 - 左 as i64) as u32, (下 - 上 as i64) as u32)
}

/// 相交，或间隙不超过 [`合并间隙`]。
///
/// 判据：包围盒在 x/y 方向的跨度都不超过"两矩形自身跨度之和 + 间隙"。
/// 只要某一方向离得远，跨度就会超，不合并。
fn 相连(a: &矩形, b: &矩形) -> bool {
    if a.空() || b.空() {
        return false;
    }
    let 左 = a.x.min(b.x) as i64;
    let 上 = a.y.min(b.y) as i64;
    let 跨x = a.右().max(b.右()) - 左;
    let 跨y = a.下().max(b.下()) - 上;
    跨x <= a.宽 as i64 + b.宽 as i64 + 合并间隙 as i64
        && 跨y <= a.高 as i64 + b.高 as i64 + 合并间隙 as i64
}
