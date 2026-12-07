//! 图形结构 —— 场景树与几何骨架。
//!
//! 这一层只回答"有什么、在哪里、多大"：不涉及颜色（→ 图形样式）、
//! 不涉及绘制（→ 图形渲染）。其余四层都以本模块的 [`矩形`] / [`点`] 为坐标契约。
//!
//! 节点用「池 + 父/首子/次兄」三指针表示，遍历不需要堆、也不需要递归容器：
//!
//! ```text
//!   父
//!    └─ 首子 → 次兄 → 次兄 → 无节点
//!         └─ 首子 …
//! ```

/// 无效节点号。
pub const 无节点: u32 = u32::MAX;

/// 节点池上限（定长，无动态分配）。
pub const 最大节点: usize = 512;

/// 文本池容量（字节，UTF-8，NUL 结尾）。
pub const 文本池容量: usize = 16384;

/// 遍历递归深度上限（防环、防畸形树把栈打穿）。
pub const 最大深度: u32 = 32;

// ============================================================================
// 几何
// ============================================================================

/// 宽高（无符号，像素）。
#[derive(Clone, Copy, PartialEq, Eq, Debug, Default)]
pub struct 尺寸 {
    pub 宽: u32,
    pub 高: u32,
}

impl 尺寸 {
    pub const fn 新(宽: u32, 高: u32) -> Self {
        Self { 宽, 高 }
    }

    pub const fn 零() -> Self {
        Self { 宽: 0, 高: 0 }
    }

    pub fn 面积(&self) -> u64 {
        self.宽 as u64 * self.高 as u64
    }
}

/// 坐标（有符号，允许负偏移：视口外的节点照常有坐标）。
#[derive(Clone, Copy, PartialEq, Eq, Debug, Default)]
pub struct 点 {
    pub x: i32,
    pub y: i32,
}

impl 点 {
    pub const fn 新(x: i32, y: i32) -> Self {
        Self { x, y }
    }

    pub const fn 零() -> Self {
        Self { x: 0, y: 0 }
    }
}

/// 轴对齐矩形：左上角 + 宽高。
#[derive(Clone, Copy, PartialEq, Eq, Debug, Default)]
pub struct 矩形 {
    pub x: i32,
    pub y: i32,
    pub 宽: u32,
    pub 高: u32,
}

impl 矩形 {
    pub const fn 新(x: i32, y: i32, 宽: u32, 高: u32) -> Self {
        Self { x, y, 宽, 高 }
    }

    pub const fn 零() -> Self {
        Self { x: 0, y: 0, 宽: 0, 高: 0 }
    }

    /// 右边界（不含）。用 i64 计算，避免宽高贴近 u32 上界时回绕。
    pub fn 右(&self) -> i64 {
        self.x as i64 + self.宽 as i64
    }

    /// 下边界（不含）。
    pub fn 下(&self) -> i64 {
        self.y as i64 + self.高 as i64
    }

    pub fn 空(&self) -> bool {
        self.宽 == 0 || self.高 == 0
    }

    /// 点是否落在矩形内（左上闭、右下开）。
    pub fn 包含(&self, p: 点) -> bool {
        let (px, py) = (p.x as i64, p.y as i64);
        px >= self.x as i64 && py >= self.y as i64 && px < self.右() && py < self.下()
    }

    /// 与另一矩形求交；无交集返回 `None`（而不是零矩形，避免"零矩形也算命中"）。
    pub fn 相交(&self, 另一: &矩形) -> Option<矩形> {
        let 左 = if self.x > 另一.x { self.x } else { 另一.x };
        let 上 = if self.y > 另一.y { self.y } else { 另一.y };
        let 右 = if self.右() < 另一.右() { self.右() } else { 另一.右() };
        let 下 = if self.下() < 另一.下() { self.下() } else { 另一.下() };
        if 右 <= 左 as i64 || 下 <= 上 as i64 {
            return None;
        }
        Some(矩形::新(左, 上, (右 - 左 as i64) as u32, (下 - 上 as i64) as u32))
    }

    /// 按边距内缩（可能退化成零矩形，不会变成负宽高）。
    pub fn 内缩(&self, 边距: 边距) -> 矩形 {
        let 宽 = self.宽 as i64 - 边距.左 as i64 - 边距.右 as i64;
        let 高 = self.高 as i64 - 边距.上 as i64 - 边距.下 as i64;
        矩形::新(
            self.x + 边距.左,
            self.y + 边距.上,
            if 宽 > 0 { 宽 as u32 } else { 0 },
            if 高 > 0 { 高 as u32 } else { 0 },
        )
    }

    /// 平移。
    pub fn 偏移(&self, dx: i32, dy: i32) -> 矩形 {
        矩形::新(self.x + dx, self.y + dy, self.宽, self.高)
    }
}

/// 四边边距（盒模型用）。
#[derive(Clone, Copy, PartialEq, Eq, Debug, Default)]
pub struct 边距 {
    pub 上: i32,
    pub 右: i32,
    pub 下: i32,
    pub 左: i32,
}

impl 边距 {
    pub const fn 零() -> Self {
        Self { 上: 0, 右: 0, 下: 0, 左: 0 }
    }

    pub const fn 全(v: i32) -> Self {
        Self { 上: v, 右: v, 下: v, 左: v }
    }

    pub const fn 横纵(横: i32, 纵: i32) -> Self {
        Self { 上: 纵, 右: 横, 下: 纵, 左: 横 }
    }

    pub fn 水平(&self) -> i32 {
        self.左 + self.右
    }

    pub fn 垂直(&self) -> i32 {
        self.上 + self.下
    }
}

// ============================================================================
// 节点与场景树
// ============================================================================

/// 节点语义类别。渲染不区分它，只有布局/命中测试会用到。
#[derive(Clone, Copy, PartialEq, Eq, Debug)]
pub enum 节点类别 {
    根,
    容器,
    文本,
    图片,
    控件,
}

/// 一个节点。
///
/// `布局盒` 由布局阶段写入（相对视口），`内容盒` = 布局盒 内缩 `边距`。
/// `期望尺寸` 的任一分量为 0 表示"由父决定"（撑满可用空间）。
#[derive(Clone, Copy)]
pub struct 节点 {
    pub 号: u32,
    pub 类别: 节点类别,
    pub 父: u32,
    pub 首子: u32,
    pub 次兄: u32,
    pub 期望尺寸: 尺寸,
    pub 布局盒: 矩形,
    pub 内容盒: 矩形,
    pub 边距: 边距,
    /// 0 = 无文本；否则是文本池里的 id。
    pub 文本号: u32,
    pub 可见: bool,
    /// false = 鼠标穿透（pointer-events: none）。
    pub 可命中: bool,
    /// 滚动偏移（仅容器有意义），由图形行为写入。
    pub 滚动: i32,
}

/// 空节点常量：池未使用的槽位都是它。
const 空节点: 节点 = 节点 {
    号: 无节点,
    类别: 节点类别::容器,
    父: 无节点,
    首子: 无节点,
    次兄: 无节点,
    期望尺寸: 尺寸::零(),
    布局盒: 矩形::零(),
    内容盒: 矩形::零(),
    边距: 边距::零(),
    文本号: 0,
    可见: true,
    可命中: true,
    滚动: 0,
};

/// 场景树：节点池 + 文本池 + 根节点号。
pub struct 场景树 {
    节点: [节点; 最大节点],
    用量: usize,
    根: u32,
    文本: [u8; 文本池容量],
    文本用量: usize,
}

impl 场景树 {
    pub const fn 新建() -> Self {
        Self {
            节点: [空节点; 最大节点],
            用量: 0,
            根: 无节点,
            文本: [0u8; 文本池容量],
            文本用量: 0,
        }
    }

    pub fn 清空(&mut self) {
        self.节点 = [空节点; 最大节点];
        self.用量 = 0;
        self.根 = 无节点;
        self.文本 = [0u8; 文本池容量];
        self.文本用量 = 0;
    }

    pub fn 用量(&self) -> usize {
        self.用量
    }

    pub fn 根(&self) -> u32 {
        self.根
    }

    pub fn 设根(&mut self, 号: u32) {
        if self.取(号).is_some() {
            self.根 = 号;
        }
    }

    pub fn 取(&self, 号: u32) -> Option<&节点> {
        let i = 号 as usize;
        if 号 == 无节点 || i >= self.用量 {
            return None;
        }
        Some(&self.节点[i])
    }

    pub fn 取可变(&mut self, 号: u32) -> Option<&mut 节点> {
        let i = 号 as usize;
        if 号 == 无节点 || i >= self.用量 {
            return None;
        }
        Some(&mut self.节点[i])
    }

    /// 分配一个节点并挂到 `父` 的末尾；父为 `无节点` 时作为根。
    /// 池满返回 `无节点`（调用方必须检查）。
    pub fn 分配(&mut self, 类别: 节点类别, 父: u32) -> u32 {
        if self.用量 >= 最大节点 {
            return 无节点;
        }
        let 号 = self.用量 as u32;
        self.用量 += 1;
        self.节点[号 as usize] = 节点 {
            号,
            类别,
            父,
            ..空节点
        };
        if 父 == 无节点 {
            if self.根 == 无节点 {
                self.根 = 号;
            }
        } else {
            self.追加子(父, 号);
        }
        号
    }

    /// 把已分配的 `子` 挂到 `父` 的子链末尾。
    pub fn 追加子(&mut self, 父: u32, 子: u32) {
        if 父 == 子 || self.取(父).is_none() || self.取(子).is_none() {
            return;
        }
        if let Some(n) = self.取可变(子) {
            n.父 = 父;
            n.次兄 = 无节点;
        }
        let 首子 = match self.取(父) {
            Some(n) => n.首子,
            None => return,
        };
        if 首子 == 无节点 {
            if let Some(n) = self.取可变(父) {
                n.首子 = 子;
            }
            return;
        }
        // 沿次兄走到链尾。深度上限兼作环保护。
        let mut 末 = 首子;
        let mut 步 = 0u32;
        while 步 < 最大节点 as u32 {
            步 += 1;
            let 下 = match self.取(末) {
                Some(n) => n.次兄,
                None => return,
            };
            if 下 == 无节点 {
                break;
            }
            末 = 下;
        }
        if let Some(n) = self.取可变(末) {
            n.次兄 = 子;
        }
    }

    /// 从父的子链里摘除 `子`（不回收槽位，池只增不减）。
    pub fn 摘除子(&mut self, 父: u32, 子: u32) {
        let 首子 = match self.取(父) {
            Some(n) => n.首子,
            None => return,
        };
        if 首子 == 子 {
            let 后 = self.取(子).map(|n| n.次兄).unwrap_or(无节点);
            if let Some(n) = self.取可变(父) {
                n.首子 = 后;
            }
        } else {
            let mut 前 = 首子;
            let mut 步 = 0u32;
            while 步 < 最大节点 as u32 {
                步 += 1;
                let 下 = match self.取(前) {
                    Some(n) => n.次兄,
                    None => return,
                };
                if 下 == 无节点 {
                    return;
                }
                if 下 == 子 {
                    let 后 = self.取(子).map(|n| n.次兄).unwrap_or(无节点);
                    if let Some(n) = self.取可变(前) {
                        n.次兄 = 后;
                    }
                    break;
                }
                前 = 下;
            }
        }
        if let Some(n) = self.取可变(子) {
            n.父 = 无节点;
            n.次兄 = 无节点;
        }
    }

    /// 把一段 UTF-8 文本放进文本池，返回 id（0 表示失败/不可用）。
    pub fn 添加文本(&mut self, 内容: &str) -> u32 {
        let 字节 = 内容.as_bytes();
        if self.文本用量 + 字节.len() + 1 > 文本池容量 {
            return 0;
        }
        let 起 = self.文本用量;
        self.文本[起..起 + 字节.len()].copy_from_slice(字节);
        self.文本[起 + 字节.len()] = 0;
        self.文本用量 += 字节.len() + 1;
        (起 as u32) + 1
    }

    /// 就地改写已有文本（新内容不得超过原槽字节数），避免每秒往池里追加。
    pub fn 改写文本(&mut self, 号: u32, 内容: &str) -> bool {
        if 号 == 0 {
            return false;
        }
        let 起 = (号 - 1) as usize;
        if 起 >= self.文本用量 {
            return false;
        }
        let mut 末 = 起;
        while 末 < 文本池容量 && self.文本[末] != 0 {
            末 += 1;
        }
        if 末 >= 文本池容量 {
            return false;
        }
        let 字节 = 内容.as_bytes();
        if 字节.len() > 末 - 起 {
            return false;
        }
        self.文本[起..起 + 字节.len()].copy_from_slice(字节);
        // 清掉旧内容尾部并补 NUL。
        for i in 起 + 字节.len()..=末 {
            self.文本[i] = 0;
        }
        true
    }

    /// 按 id 取回文本；越界/非法 UTF-8 返回空串（渲染层因此永不会 panic）。
    pub fn 文本(&self, 号: u32) -> &str {
        if 号 == 0 {
            return "";
        }
        let 起 = (号 - 1) as usize;
        if 起 >= self.文本用量 {
            return "";
        }
        let mut 末 = 起;
        while 末 < 文本池容量 && self.文本[末] != 0 {
            末 += 1;
        }
        core::str::from_utf8(&self.文本[起..末]).unwrap_or("")
    }
}

impl Default for 场景树 {
    fn default() -> Self {
        Self::新建()
    }
}
