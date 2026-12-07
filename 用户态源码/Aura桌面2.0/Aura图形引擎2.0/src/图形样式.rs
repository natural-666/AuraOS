//! 图形样式 —— 颜色、背景、边框、文本样式、透明度。
//!
//! 样式与节点**一一对应**（下标就是节点号），继承在 [`样式表::计算`] 里按父链
//! 逐级回退：子节点没有显式设置的属性，直接用父节点的。这比"每个节点存全量
//! 计算样式"省内存，也避免改一个属性要重算整棵树。
//!
//! 颜色一律 RGBA8，预乘与否由渲染层决定；本层的 [`颜色::混合`] 用直线插值
//! （非预乘，source-over），整数运算，无浮点。

use crate::图形结构::最大节点;

// ============================================================================
// 颜色
// ============================================================================

/// RGBA8 颜色。
#[derive(Clone, Copy, PartialEq, Eq, Debug)]
pub struct 颜色 {
    pub r: u8,
    pub g: u8,
    pub b: u8,
    pub a: u8,
}

impl 颜色 {
    pub const 透明: Self = Self::rgba(0, 0, 0, 0);
    pub const 黑: Self = Self::rgb(0, 0, 0);
    pub const 白: Self = Self::rgb(255, 255, 255);

    pub const fn rgb(r: u8, g: u8, b: u8) -> Self {
        Self { r, g, b, a: 255 }
    }

    pub const fn rgba(r: u8, g: u8, b: u8, a: u8) -> Self {
        Self { r, g, b, a }
    }

    /// 0xAARRGGBB（与帧缓冲 32bpp 的常见排布一致）。
    pub const fn 从ARGB(v: u32) -> Self {
        Self {
            r: ((v >> 16) & 0xFF) as u8,
            g: ((v >> 8) & 0xFF) as u8,
            b: (v & 0xFF) as u8,
            a: ((v >> 24) & 0xFF) as u8,
        }
    }

    pub const fn 到ARGB(&self) -> u32 {
        ((self.a as u32) << 24)
            | ((self.r as u32) << 16)
            | ((self.g as u32) << 8)
            | (self.b as u32)
    }

    /// 只改透明度。
    pub const fn 不透明(&self, a: u8) -> Self {
        Self { a, ..*self }
    }

    /// source-over 混合：`self` 叠在 `底` 上。
    pub fn 混合(&self, 底: 颜色) -> 颜色 {
        let sa = self.a as u32;
        if sa == 0 {
            return 底;
        }
        if sa == 255 {
            return *self;
        }
        let da = 底.a as u32;
        let 反 = 255 - sa;
        // out_a = sa + da * (1 - sa)
        let 输a = sa + da * 反 / 255;
        if 输a == 0 {
            return 颜色::透明;
        }
        let 通道 = |s: u8, d: u8| -> u8 {
            let v = (s as u32 * sa + d as u32 * da * 反 / 255) / 输a;
            if v > 255 { 255 } else { v as u8 }
        };
        颜色::rgba(通道(self.r, 底.r), 通道(self.g, 底.g), 通道(self.b, 底.b), 输a as u8)
    }
}

impl Default for 颜色 {
    fn default() -> Self {
        颜色::透明
    }
}

// ============================================================================
// 样式属性
// ============================================================================

/// 背景。
#[derive(Clone, Copy, PartialEq, Eq, Debug)]
pub enum 背景 {
    无,
    纯色(颜色),
    /// 线性渐变：起止色 + 角度（0.1 度为单位，0 = 从左到右）。
    线性渐变 { 起: 颜色, 止: 颜色, 角度: u16 },
    /// 位图背景，`资源` 由后端（图形管理/图片解码）解释。
    位图(u32),
}

impl 背景 {
    pub fn 首个颜色(&self) -> 颜色 {
        match self {
            背景::无 => 颜色::透明,
            背景::纯色(c) | 背景::线性渐变 { 起: c, .. } => *c,
            背景::位图(_) => 颜色::透明,
        }
    }
}

impl Default for 背景 {
    fn default() -> Self {
        背景::无
    }
}

/// 边框。
#[derive(Clone, Copy, PartialEq, Eq, Debug)]
pub struct 边框 {
    pub 宽: u16,
    pub 色: 颜色,
    /// 圆角半径（像素）；0 = 直角。
    pub 圆角: u16,
}

impl 边框 {
    pub const fn 无() -> Self {
        Self { 宽: 0, 色: 颜色::透明, 圆角: 0 }
    }

    pub const fn 实线(宽: u16, 色: 颜色) -> Self {
        Self { 宽, 色, 圆角: 0 }
    }
}

impl Default for 边框 {
    fn default() -> Self {
        Self::无()
    }
}

/// 水平对齐。
#[derive(Clone, Copy, PartialEq, Eq, Debug)]
pub enum 对齐 {
    左,
    中,
    右,
}

impl Default for 对齐 {
    fn default() -> Self {
        对齐::左
    }
}

/// 文本样式。
#[derive(Clone, Copy, PartialEq, Eq, Debug)]
pub struct 文本样式 {
    pub 字色: 颜色,
    pub 字号: u16,
    /// 行高（像素）；0 = 由字号推算。
    pub 行高: u16,
    pub 粗体: bool,
    pub 对齐: 对齐,
    /// 超出容器时省略号截断，而不是溢出到容器外。
    pub 省略: bool,
}

impl 文本样式 {
    pub const fn 默认() -> Self {
        Self {
            字色: 颜色::黑,
            字号: 16,
            行高: 0,
            粗体: false,
            对齐: 对齐::左,
            省略: true,
        }
    }

    pub fn 有效行高(&self) -> u16 {
        if self.行高 == 0 {
            if self.字号 == 0 { 1 } else { self.字号 }
        } else {
            self.行高
        }
    }
}

impl Default for 文本样式 {
    fn default() -> Self {
        Self::默认()
    }
}

/// 一个节点可设置的样式集合。
#[derive(Clone, Copy, PartialEq, Eq, Debug)]
pub struct 样式 {
    pub 背景: 背景,
    pub 边框: 边框,
    pub 文本: 文本样式,
    /// 整体不透明度（0..=255），渲染时与各颜色的 alpha 相乘。
    pub 不透明度: u8,
    /// 子节点是否被裁剪到本节点内容盒内。
    pub 裁剪: bool,
    /// 毛玻璃：0 = 关闭；>0 = 模糊半径（像素）。开启后背景色作为磨砂色调，
    /// 由后端对节点盒内的底层画面做模糊再混合。
    pub 毛玻璃: u8,
}

impl 样式 {
    pub const fn 默认() -> Self {
        Self {
            背景: 背景::无,
            边框: 边框::无(),
            文本: 文本样式::默认(),
            不透明度: 255,
            裁剪: false,
            毛玻璃: 0,
        }
    }

    /// 子样式缺失时向父样式回退。
    ///
    /// 语义是"属性级继承"，不是整块复制：这里先整块复制，再由调用方覆盖自己
    /// 显式设置过的字段（[`样式表`] 记录 `是否设置` 位图）。
    pub fn 继承(&self, 父: &样式) -> 样式 {
        let mut 出 = *self;
        if 出.背景 == 背景::无 {
            出.背景 = 父.背景;
        }
        if 出.边框 == 边框::无() {
            出.边框 = 父.边框;
        }
        if 出.文本 == 文本样式::默认() {
            出.文本 = 父.文本;
        }
        if 出.不透明度 == 255 {
            出.不透明度 = 父.不透明度;
        }
        出
    }
}

impl Default for 样式 {
    fn default() -> Self {
        Self::默认()
    }
}

// ============================================================================
// 样式表
// ============================================================================

/// 按节点号索引的样式表。
///
/// `已设`: 该节点是否显式设置过样式。未设置的节点在 [`样式表::计算`] 里
/// 直接继承父节点的计算值，从而避免"默认值覆盖父值"。
pub struct 样式表 {
    项: [样式; 最大节点],
    已设: [bool; 最大节点],
}

impl 样式表 {
    pub const fn 新建() -> Self {
        Self {
            项: [样式::默认(); 最大节点],
            已设: [false; 最大节点],
        }
    }

    pub fn 清空(&mut self) {
        self.项 = [样式::默认(); 最大节点];
        self.已设 = [false; 最大节点];
    }

    /// 覆盖某节点的样式（标记为已设置）。
    pub fn 设(&mut self, 号: u32, 样式: 样式) -> bool {
        let i = 号 as usize;
        if 号 as usize >= 最大节点 {
            return false;
        }
        self.项[i] = 样式;
        self.已设[i] = true;
        true
    }

    /// 只改一部分（闭包式），便于"只设一个属性"。
    pub fn 改(&mut self, 号: u32, 改: impl FnOnce(&mut 样式)) -> bool {
        let i = 号 as usize;
        if i >= 最大节点 {
            return false;
        }
        if !self.已设[i] {
            self.项[i] = 样式::默认();
            self.已设[i] = true;
        }
        改(&mut self.项[i]);
        true
    }

    /// 取原始项（不继承）。
    pub fn 原始(&self, 号: u32) -> 样式 {
        let i = 号 as usize;
        if i >= 最大节点 || !self.已设[i] {
            样式::默认()
        } else {
            self.项[i]
        }
    }

    /// 计算样式：未显式设置的属性向父样式回退。
    ///
    /// 只做一层回退（父节点应当已经是计算后的值），不做整链递归 —— 调用方
    /// 按树的自顶向下顺序调用即可，代价是 O(1) 而不是 O(深度)。
    pub fn 计算(&self, 号: u32, 父: &样式) -> 样式 {
        let i = 号 as usize;
        if i >= 最大节点 || !self.已设[i] {
            return *父;
        }
        self.项[i].继承(父)
    }

    /// 是否显式设置过。
    pub fn 已设置(&self, 号: u32) -> bool {
        let i = 号 as usize;
        i < 最大节点 && self.已设[i]
    }
}

impl Default for 样式表 {
    fn default() -> Self {
        Self::新建()
    }
}
