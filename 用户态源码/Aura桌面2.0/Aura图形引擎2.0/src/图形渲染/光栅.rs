//! 抗锯齿光栅器 —— 移植自 `raster.c`（自研，纯整数）。
//!
//! 保留的三个关键设计：
//!
//! 1. **4 条子扫描线 × x 方向解析覆盖率**。y 方向采样 4 次、x 方向算区间重叠，
//!    得到 8 位覆盖率。比 4×4 逐点采样准，且 x 方向没有阶梯。
//! 2. **满覆盖走段、边缘才逐点**。整行连续的满覆盖交给 [`画布::填矩形`]（后端可
//!    按行 memset），只有抗锯齿边缘像素才逐点混色 —— 旧实现全逐点画壁纸，
//!    一帧 80 万次虚拟调用，是卡顿主因。
//! 3. **描边靠"多环 + 非零环绕"合并**。每段线扩成一个方向一致的四边形，相邻段
//!    重叠处 winding = ±2 仍然填充，因此不需要额外的连接/圆角处理。
//!
//! 与 C 版的差异：法线长度一律用 [`crate::图形渲染::定点::整数开方`] 走 64 位
//! （C 版曾用 i32 截断，698px 长的任务栏上下边整段消失）。

use crate::图形结构::{点, 矩形};
use crate::图形渲染::定点::{乘, 从整数, 取整, 取整上, 整数开方, 绝对值, 除, 一, 定点};
use crate::图形渲染::画布;
use crate::图形样式::颜色;

// ============================================================================
// 绘制表面
// ============================================================================

/// 光栅器需要的两种写入方式。
///
/// 不直接用 `画布` 是因为"满覆盖段"必须一次交给后端（性能），而抗锯齿边缘
/// 需要带覆盖率的混色。任何 [`画布`] 都自动是 `表面`（见下面的 blanket impl）。
pub trait 表面 {
    /// 画一行里 [x0, x1) 的实色段。
    fn 填段(&mut self, y: i32, x0: i32, x1: i32, 色: 颜色);
    /// 画一个部分覆盖的像素（`覆盖` 0..=255）。
    fn 混合像素(&mut self, x: i32, y: i32, 色: 颜色, 覆盖: u8);
}

impl<T: 画布 + ?Sized> 表面 for T {
    fn 填段(&mut self, y: i32, x0: i32, x1: i32, 色: 颜色) {
        if x1 <= x0 {
            return;
        }
        self.填矩形(矩形::新(x0, y, (x1 - x0) as u32, 1), 色);
    }

    fn 混合像素(&mut self, x: i32, y: i32, 色: 颜色, 覆盖: u8) {
        if 覆盖 == 0 || 色.a == 0 {
            return;
        }
        let a = ((色.a as u32 * 覆盖 as u32 + 127) / 255) as u8;
        if a == 0 {
            return;
        }
        // 只有"色本身不透明且满覆盖"才能直写；半透明色直写会丢掉 alpha。
        if a == 255 {
            self.填像素(x, y, 色);
            return;
        }
        match self.读像素(x, y) {
            Some(底) => {
                let 前景 = 颜色::rgba(色.r, 色.g, 色.b, a);
                self.填像素(x, y, 前景.混合(底));
            }
            // 后端不能回读：只在覆盖率过半时落一个实色，避免边缘整圈变黑。
            None => {
                if 覆盖 >= 128 {
                    self.填像素(x, y, 色);
                }
            }
        }
    }
}

// ============================================================================
// 路径
// ============================================================================

/// 路径顶点上限（与 C 版 `WB_RS_PTS_MAX` 一致）。
pub const 最大点: usize = 256;
/// 子路径（环）上限：描边每段占一环；现有圆角最大 r=12 展平后 36 段（4+4×8），64 留余量。
pub const 最大环: usize = 64;

/// 三次贝塞尔拟合 90° 圆弧的常数 0.5522847（16.16）。
const 弧常数: 定点 = 36196;

/// 平坦度阈值：1/4 像素。
const 平坦阈值: 定点 = 16384;

/// 一条路径：多个闭合环，每个环记起点下标。
///
/// `Copy` 是有意的 —— 描边时要把内部缓冲整体挪出来再递归调用填充。
#[derive(Clone, Copy)]
pub struct 路径 {
    x: [定点; 最大点],
    y: [定点; 最大点],
    点数: usize,
    环起点: [usize; 最大环],
    环数: usize,
}

impl 路径 {
    pub const fn 新建() -> Self {
        Self {
            x: [0; 最大点],
            y: [0; 最大点],
            点数: 0,
            环起点: [0; 最大环],
            环数: 1,
        }
    }

    pub fn 清空(&mut self) {
        self.点数 = 0;
        self.环数 = 1;
        self.环起点[0] = 0;
    }

    pub fn 点数(&self) -> usize {
        self.点数
    }

    pub fn 环数(&self) -> usize {
        self.环数
    }

    /// 开始一个新环（多环用于描边合并）。
    pub fn 开始环(&mut self) {
        if self.环数 == 0 {
            self.清空();
        }
        if self.环起点[self.环数 - 1] == self.点数 {
            return; // 空环：与上一环起点重合，忽略
        }
        if self.环数 >= 最大环 {
            return;
        }
        self.环起点[self.环数] = self.点数;
        self.环数 += 1;
    }

    /// 追加顶点。与上一点重合的点跳过（零长边会让边表出现退化项）。
    pub fn 追加(&mut self, x: 定点, y: 定点) {
        if self.点数 >= 最大点 {
            return;
        }
        if self.点数 > 0 && self.x[self.点数 - 1] == x && self.y[self.点数 - 1] == y {
            return;
        }
        self.x[self.点数] = x;
        self.y[self.点数] = y;
        self.点数 += 1;
    }

    pub fn 移动到(&mut self, x: 定点, y: 定点) {
        self.追加(x, y);
    }

    pub fn 线到(&mut self, x: 定点, y: 定点) {
        self.追加(x, y);
    }

    /// 三次贝塞尔，递归展平成折线（深度上限 8，够 1/4 像素精度）。
    pub fn 三次到(
        &mut self,
        x1: 定点,
        y1: 定点,
        x2: 定点,
        y2: 定点,
        x3: 定点,
        y3: 定点,
    ) {
        if self.点数 == 0 {
            self.追加(x1, y1);
        }
        let x0 = self.x[self.点数 - 1];
        let y0 = self.y[self.点数 - 1];
        self.三次递归(x0, y0, x1, y1, x2, y2, x3, y3, 0);
    }

    /// 二次贝塞尔（升阶成三次再展平）。
    pub fn 二次到(&mut self, cx: 定点, cy: 定点, x: 定点, y: 定点) {
        if self.点数 == 0 {
            return;
        }
        let x0 = self.x[self.点数 - 1];
        let y0 = self.y[self.点数 - 1];
        // 升阶：c1 = p0 + 2/3(c - p0)，c2 = p3 + 2/3(c - p3)
        let 三二 = 除(从整数(2), 从整数(3));
        let c1x = x0 + 乘(cx - x0, 三二);
        let c1y = y0 + 乘(cy - y0, 三二);
        let c2x = x + 乘(cx - x, 三二);
        let c2y = y + 乘(cy - y, 三二);
        self.三次到(c1x, c1y, c2x, c2y, x, y);
    }

    fn 三次递归(
        &mut self,
        x0: 定点,
        y0: 定点,
        x1: 定点,
        y1: 定点,
        x2: 定点,
        y2: 定点,
        x3: 定点,
        y3: 定点,
        深: u32,
    ) {
        if 深 >= 8 || 平坦(x0, y0, x1, y1, x2, y2, x3, y3) {
            self.追加(x3, y3);
            return;
        }
        let x01 = 中(x0, x1);
        let y01 = 中(y0, y1);
        let x12 = 中(x1, x2);
        let y12 = 中(y1, y2);
        let x23 = 中(x2, x3);
        let y23 = 中(y2, y3);
        let x012 = 中(x01, x12);
        let y012 = 中(y01, y12);
        let x123 = 中(x12, x23);
        let y123 = 中(y12, y23);
        let xm = 中(x012, x123);
        let ym = 中(y012, y123);
        self.三次递归(x0, y0, x01, y01, x012, y012, xm, ym, 深 + 1);
        self.三次递归(xm, ym, x123, y123, x23, y23, x3, y3, 深 + 1);
    }

    /// 整圆（4 段三次贝塞尔）。
    pub fn 圆(&mut self, 圆心: 点, 半径: u32) {
        if 半径 == 0 {
            return;
        }
        self.清空();
        let cx = 从整数(圆心.x);
        let cy = 从整数(圆心.y);
        let r = 从整数(半径 as i32);
        let k = 乘(r, 弧常数);
        self.移动到(cx + r, cy);
        self.三次到(cx + r, cy + k, cx + k, cy + r, cx, cy + r);
        self.三次到(cx - k, cy + r, cx - r, cy + k, cx - r, cy);
        self.三次到(cx - r, cy - k, cx - k, cy - r, cx, cy - r);
        self.三次到(cx + k, cy - r, cx + r, cy - k, cx + r, cy);
    }

    /// 圆角矩形（四角同半径；半径自动夹到半宽半高，与 CSS 一致）。
    pub fn 圆角矩形(&mut self, 盒: 矩形, 半径: u16) {
        if 盒.空() {
            return;
        }
        self.清空();
        let x = 从整数(盒.x);
        let y = 从整数(盒.y);
        let w = 从整数(盒.宽 as i32);
        let h = 从整数(盒.高 as i32);
        let 限 = if 盒.宽 < 盒.高 { 盒.宽 / 2 } else { 盒.高 / 2 };
        let 半 = if 半径 as u32 > 限 { 限 } else { 半径 as u32 };
        let r = 从整数(半 as i32);
        if r <= 0 {
            self.移动到(x, y);
            self.线到(x + w, y);
            self.线到(x + w, y + h);
            self.线到(x, y + h);
            return;
        }
        let k = 乘(r, 弧常数);
        self.移动到(x + r, y);
        self.线到(x + w - r, y);
        self.三次到(x + w - r + k, y, x + w, y + r - k, x + w, y + r);
        self.线到(x + w, y + h - r);
        self.三次到(x + w, y + h - r + k, x + w - r + k, y + h, x + w - r, y + h);
        self.线到(x + r, y + h);
        self.三次到(x + r - k, y + h, x, y + h - r + k, x, y + h - r);
        self.线到(x, y + r);
        self.三次到(x, y + r - k, x + r - k, y, x + r, y);
    }

    fn 包围盒(&self) -> Option<(定点, 定点, 定点, 定点)> {
        if self.点数 == 0 {
            return None;
        }
        let mut 小x = self.x[0];
        let mut 大x = self.x[0];
        let mut 小y = self.y[0];
        let mut 大y = self.y[0];
        let mut i = 1;
        while i < self.点数 {
            if self.x[i] < 小x {
                小x = self.x[i];
            }
            if self.x[i] > 大x {
                大x = self.x[i];
            }
            if self.y[i] < 小y {
                小y = self.y[i];
            }
            if self.y[i] > 大y {
                大y = self.y[i];
            }
            i += 1;
        }
        Some((小x, 小y, 大x, 大y))
    }
}

impl Default for 路径 {
    fn default() -> Self {
        Self::新建()
    }
}

fn 中(a: 定点, b: 定点) -> 定点 {
    ((a as i64 + b as i64) / 2) as 定点
}

fn 平坦(
    x0: 定点,
    y0: 定点,
    x1: 定点,
    y1: 定点,
    x2: 定点,
    y2: 定点,
    x3: 定点,
    y3: 定点,
) -> bool {
    let d1x = x0 - 2 * x1 + x2;
    let d1y = y0 - 2 * y1 + y2;
    let d2x = x1 - 2 * x2 + x3;
    let d2y = y1 - 2 * y2 + y3;
    绝对值(d1x) < 平坦阈值
        && 绝对值(d1y) < 平坦阈值
        && 绝对值(d2x) < 平坦阈值
        && 绝对值(d2y) < 平坦阈值
}

// ============================================================================
// 光栅器
// ============================================================================

/// 覆盖率缓冲宽度上限（一行）。
pub const 覆盖宽: usize = 2048;

/// 覆盖率 + 交点缓冲 + 描边临时路径。
///
/// 单线程、不可重入（与 C 版一致）；放进 `static` 或引擎结构体，别每帧建在栈上。
pub struct 光栅器 {
    覆盖: [u16; 覆盖宽],
    交点x: [定点; 最大点 + 2],
    交点方向: [i8; 最大点 + 2],
    描边路径: 路径,
}

impl 光栅器 {
    pub const fn 新建() -> Self {
        Self {
            覆盖: [0; 覆盖宽],
            交点x: [0; 最大点 + 2],
            交点方向: [0; 最大点 + 2],
            描边路径: 路径::新建(),
        }
    }

    /// 填充一条路径（非零环绕 + 抗锯齿）。`裁剪` 是设备像素矩形。
    pub fn 填充<S: 表面 + ?Sized>(
        &mut self,
        目标: &mut S,
        路径: &路径,
        色: 颜色,
        裁剪: 矩形,
    ) {
        if 路径.点数 < 2 || 路径.环数 == 0 || 色.a == 0 || 裁剪.空() {
            return;
        }
        let (小x, 小y, 大x, 大y) = match 路径.包围盒() {
            Some(v) => v,
            None => return,
        };
        let 裁剪x0 = 裁剪.x.max(0);
        let 裁剪y0 = 裁剪.y.max(0);
        let 裁剪x1 = (裁剪.x + 裁剪.宽 as i32).max(0);
        let 裁剪y1 = (裁剪.y + 裁剪.高 as i32).max(0);
        let 起 = (取整(小y) - 1).max(裁剪y0);
        let 止 = (取整上(大y) + 1).min(裁剪y1);
        if 止 <= 起 {
            return;
        }
        // 只扫路径包围盒 ∩ 裁剪。小图标/圆角按钮不再清零、扫描整条 2048 宽的行。
        let cx0 = 取整(小x).max(裁剪x0);
        let 止x = (取整上(大x) + 1).min(裁剪x1);
        if 止x <= cx0 {
            return;
        }
        let mut n = (止x - cx0) as usize;
        if n > 覆盖宽 {
            n = 覆盖宽;
        }
        if n == 0 {
            return;
        }

        let mut 行 = 起;
        while 行 < 止 {
            let mut i = 0;
            while i < n {
                self.覆盖[i] = 0;
                i += 1;
            }
            let mut 子 = 0;
            while 子 < 4 {
                // 子扫描线 y = 行 + 1/8, 3/8, 5/8, 7/8
                let sy = (从整数(行) as i64
                    + (((一 as i64) * (2 * 子 as i64 + 1)) >> 3)) as 定点;
                let 交点数 = self.收集交点(路径, sy);
                if 交点数 >= 2 {
                    self.排序交点(交点数);
                    self.累加环绕(交点数, cx0, n);
                }
                子 += 1;
            }
            self.输出行(目标, 行, cx0, n, 色);
            行 += 1;
        }
    }

    /// 描边一条路径：每段线扩成方向一致的四边形，交给非零环绕合并。
    pub fn 描边<S: 表面 + ?Sized>(
        &mut self,
        目标: &mut S,
        路径: &路径,
        色: 颜色,
        线宽: u32,
        闭合: bool,
        裁剪: 矩形,
    ) {
        if 路径.点数 < 2 || 线宽 == 0 || 色.a == 0 {
            return;
        }
        let 半宽 = 从整数((线宽 / 2).max(1) as i32);
        // 路径是 Copy，先整体挪出来，避免 &mut self 与 &self.描边路径 打架。
        let mut 出 = self.描边路径;
        出.清空();
        let 段数 = if 闭合 { 路径.点数 } else { 路径.点数 - 1 };
        let mut i = 0;
        while i < 段数 {
            let j = if i + 1 == 路径.点数 { 0 } else { i + 1 };
            let x0 = 路径.x[i];
            let y0 = 路径.y[i];
            let x1 = 路径.x[j];
            let y1 = 路径.y[j];
            let dx = x1 as i64 - x0 as i64;
            let dy = y1 as i64 - y0 as i64;
            if dx != 0 || dy != 0 {
                let 边长 = 整数开方((dx * dx + dy * dy) as u64) as i64;
                if 边长 > 0 {
                    // 法线 = 单位法向 × 半宽，量纲保持 16.16
                    let nx = ((-dy * 半宽 as i64) / 边长) as 定点;
                    let ny = ((dx * 半宽 as i64) / 边长) as 定点;
                    if 出.点数 + 4 <= 最大点 && 出.环数 < 最大环 {
                        出.开始环();
                        出.追加(x0 + nx, y0 + ny);
                        出.追加(x1 + nx, y1 + ny);
                        出.追加(x1 - nx, y1 - ny);
                        出.追加(x0 - nx, y0 - ny);
                    }
                }
            }
            i += 1;
        }
        if 出.点数 >= 2 {
            self.填充(目标, &出, 色, 裁剪);
        }
        self.描边路径 = 出;
    }

    /// 便捷：填圆角矩形（无圆角时直接走后端的矩形快路径）。
    pub fn 填圆角矩形<S: 表面 + ?Sized>(
        &mut self,
        目标: &mut S,
        盒: 矩形,
        圆角: u16,
        色: 颜色,
        裁剪: 矩形,
    ) {
        if 盒.空() {
            return;
        }
        if 圆角 == 0 {
            // 直角矩形：逐行整段写（`填段` 在后端会落到按行快路径）。
            let 止 = 盒.y + 盒.高 as i32;
            let mut 行 = 盒.y;
            while 行 < 止 {
                目标.填段(行, 盒.x, 盒.x + 盒.宽 as i32, 色);
                行 += 1;
            }
            return;
        }
        let mut 路 = 路径::新建();
        路.圆角矩形(盒, 圆角);
        self.填充(目标, &路, 色, 裁剪);
    }

    /// 便捷：填圆。
    pub fn 填圆<S: 表面 + ?Sized>(
        &mut self,
        目标: &mut S,
        圆心: 点,
        半径: u32,
        色: 颜色,
        裁剪: 矩形,
    ) {
        let mut 路 = 路径::新建();
        路.圆(圆心, 半径);
        self.填充(目标, &路, 色, 裁剪);
    }

    /// 便捷：圆角矩形描边（闭合路径）。
    pub fn 描边圆角矩形<S: 表面 + ?Sized>(
        &mut self,
        目标: &mut S,
        盒: 矩形,
        圆角: u16,
        线宽: u32,
        色: 颜色,
        裁剪: 矩形,
    ) {
        let mut 路 = 路径::新建();
        路.圆角矩形(盒, 圆角);
        self.描边(目标, &路, 色, 线宽, true, 裁剪);
    }

    // ---- 内部 ----

    fn 收集交点(&mut self, 路径: &路径, sy: 定点) -> usize {
        let mut 数 = 0usize;
        let mut 环 = 0;
        while 环 < 路径.环数 {
            let s = 路径.环起点[环];
            let e = if 环 + 1 < 路径.环数 {
                路径.环起点[环 + 1]
            } else {
                路径.点数
            };
            if s < e {
                let mut i = s;
                while i < e {
                    let j = if i + 1 == e { s } else { i + 1 };
                    let xa = 路径.x[i];
                    let ya = 路径.y[i];
                    let xb = 路径.x[j];
                    let yb = 路径.y[j];
                    // 水平边不参与；半开区间 [ylo, yhi) 避免顶点被算两次
                    if ya != yb {
                        let (lo, hi) = if ya < yb { (ya, yb) } else { (yb, ya) };
                        if sy >= lo && sy < hi {
                            let t = 除(sy - ya, yb - ya);
                            let xi = xa + 乘(t, xb - xa);
                            if 数 < 最大点 + 2 {
                                self.交点x[数] = xi;
                                self.交点方向[数] = if yb > ya { 1 } else { -1 };
                                数 += 1;
                            }
                        }
                    }
                    i += 1;
                }
            }
            环 += 1;
        }
        数
    }

    fn 排序交点(&mut self, 数: usize) {
        let mut i = 1;
        while i < 数 {
            let kx = self.交点x[i];
            let kd = self.交点方向[i];
            let mut k = i;
            while k > 0 && self.交点x[k - 1] > kx {
                self.交点x[k] = self.交点x[k - 1];
                self.交点方向[k] = self.交点方向[k - 1];
                k -= 1;
            }
            self.交点x[k] = kx;
            self.交点方向[k] = kd;
            i += 1;
        }
    }

    fn 累加环绕(&mut self, 数: usize, cx0: i32, n: usize) {
        let mut wind: i32 = 0;
        let mut 段起: 定点 = 0;
        let mut i = 0;
        while i < 数 {
            let 前 = wind;
            wind += self.交点方向[i] as i32;
            let x = self.交点x[i];
            if 前 == 0 && wind != 0 {
                段起 = x;
            } else if 前 != 0 && wind == 0 {
                self.累加覆盖(段起, x, cx0, n);
            }
            i += 1;
        }
    }

    /// 把解析区间 [a, b) 的 x 覆盖率累加进本行（4 条子行各占 1/4 → 每像素 64）。
    fn 累加覆盖(&mut self, a: 定点, b: 定点, cx0: i32, n: usize) {
        if b <= a {
            return;
        }
        let mut i0 = a >> 16;
        let mut i1 = ((b as i64 + 一 as i64 - 1) >> 16) as i32;
        if i0 < cx0 {
            i0 = cx0;
        }
        let 右 = cx0 + n as i32;
        if i1 > 右 {
            i1 = 右;
        }
        let mut i = i0;
        while i < i1 {
            let l = i << 16;
            let r = l + 一;
            let a2 = if a > l { a } else { l };
            let b2 = if b < r { b } else { r };
            let ov = b2 - a2;
            if ov > 0 {
                let idx = (i - cx0) as usize;
                if idx < n {
                    let 加 = ((ov as i64 * 64) >> 16) as u16;
                    self.覆盖[idx] = self.覆盖[idx].saturating_add(加);
                }
            }
            i += 1;
        }
    }

    fn 输出行<S: 表面 + ?Sized>(
        &self,
        目标: &mut S,
        行: i32,
        cx0: i32,
        n: usize,
        色: 颜色,
    ) {
        // 第一轮：连续满覆盖段，一次填一整段
        let mut run: Option<usize> = None;
        let mut i = 0;
        while i <= n {
            let 满 = i < n && self.覆盖[i] >= 256;
            if 满 {
                if run.is_none() {
                    run = Some(i);
                }
            } else if let Some(s) = run {
                目标.填段(行, cx0 + s as i32, cx0 + i as i32, 色);
                run = None;
            }
            i += 1;
        }
        // 第二轮：抗锯齿边缘像素
        let mut j = 0;
        while j < n {
            let cov = self.覆盖[j];
            if cov != 0 && cov < 256 {
                let 覆盖8 = ((cov as u32 * 255 + 128) / 256) as u8;
                目标.混合像素(cx0 + j as i32, 行, 色, 覆盖8);
            }
            j += 1;
        }
    }
}

impl Default for 光栅器 {
    fn default() -> Self {
        Self::新建()
    }
}

/// 圆的包围盒（布局/脏矩形用）。
pub fn 圆包围盒(圆心: 点, 半径: u32) -> 矩形 {
    矩形::新(圆心.x - 半径 as i32, 圆心.y - 半径 as i32, 半径 * 2, 半径 * 2)
}
