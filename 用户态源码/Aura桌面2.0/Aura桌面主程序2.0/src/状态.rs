//! 状态 —— 第 1 代 `桌面.c` 的 `g_dt_*` / `g_icon_*` / `g_tb.*` 收拢成一个可整体替换的结构体。
/* 本文件注释规则：极简明了，只说明做什么，不做解释。 */
//! 全部定长数组 + `Copy`：换主题/重扫/重建都不申请内存；第 1 代靠全局下标手工同步，漏一处就越界。

use aura_graphics_engine_2::文本;
use aura_graphics_engine_2::图形结构::{点, 尺寸};
use aura_graphics_engine_2::图形样式::颜色;

use crate::宿主::时刻;
use crate::布局;

/// 桌面最多显示多少个图标（第 1 代 `DESKTOP_MAX = 60`）。
pub const 桌面项最多: usize = 48;
/// 名字/缓冲容量。
pub const 名称容量: usize = 64;
/// 开始菜单/任务栏最多展示多少个应用。
pub const 应用最多: usize = 24;
/// 任务栏"运行中窗口"按钮上限（与内核窗口槽数一致）。
pub const 运行窗口最多: usize = 8;
/// 通知中心条目上限与单条字节数。
pub const 通知最多: usize = 6;
pub const 通知容量: usize = 96;

/// 一个运行中窗口（由宿主每帧从窗口层同步进来）。
#[derive(Clone, Copy, PartialEq, Eq, Debug)]
pub struct 运行窗口项 {
    pub 号: u32,
    pub 标题: 文本<64>,
    pub 最小化: bool,
    pub 聚焦: bool,
}

impl 运行窗口项 {
    pub const fn 空() -> Self {
        Self {
            号: 0,
            标题: 文本::空(),
            最小化: false,
            聚焦: false,
        }
    }
}

// ============================================================================
// 主题
// ============================================================================

/// 深色 / 浅色。色值照搬第 1 代 `th_*` 系列。
#[derive(Clone, Copy, PartialEq, Eq, Debug)]
pub enum 主题 {
    深色,
    浅色,
}

impl 主题 {
    pub const fn 切换(self) -> Self {
        match self {
            主题::深色 => 主题::浅色,
            主题::浅色 => 主题::深色,
        }
    }

    /// 桌面底色：第 1 代用户指定的深红（旧壁纸平均色 0xFF7E1438）。
    pub const fn 桌面底(self) -> 颜色 {
        match self {
            主题::深色 => 颜色::从ARGB(0xFF6E1230),
            主题::浅色 => 颜色::从ARGB(0xFFE8DDE2),
        }
    }

    pub const fn 任务栏(self) -> 颜色 {
        match self {
            主题::深色 => 颜色::从ARGB(0xFF1F1F1F),
            主题::浅色 => 颜色::从ARGB(0xFFF0F0F0),
        }
    }

    pub const fn 文字(self) -> 颜色 {
        match self {
            主题::深色 => 颜色::从ARGB(0xFFFFFFFF),
            主题::浅色 => 颜色::从ARGB(0xFF1F1F1F),
        }
    }

    pub const fn 次要文字(self) -> 颜色 {
        match self {
            主题::深色 => 颜色::从ARGB(0xFFB0B0B0),
            主题::浅色 => 颜色::从ARGB(0xFF707070),
        }
    }

    pub const fn 按钮(self) -> 颜色 {
        match self {
            主题::深色 => 颜色::从ARGB(0xFF3A3A3A),
            主题::浅色 => 颜色::从ARGB(0xFFE0E0E0),
        }
    }

    pub const fn 线(self) -> 颜色 {
        match self {
            主题::深色 => 颜色::从ARGB(0xFF404040),
            主题::浅色 => 颜色::从ARGB(0xFFC8C8C8),
        }
    }

    pub const fn 菜单底(self) -> 颜色 {
        match self {
            主题::深色 => 颜色::从ARGB(0xFF282828),
            主题::浅色 => 颜色::从ARGB(0xFFF5F5F5),
        }
    }

    pub const fn 悬停(self) -> 颜色 {
        match self {
            主题::深色 => 颜色::从ARGB(0xFF3D3D3D),
            主题::浅色 => 颜色::从ARGB(0xFFDCDCDC),
        }
    }

    pub const fn 磁贴(self) -> 颜色 {
        match self {
            主题::深色 => 颜色::从ARGB(0xFF282828),
            主题::浅色 => 颜色::从ARGB(0xFFEAEAEA),
        }
    }

    pub const fn 磁贴边(self) -> 颜色 {
        match self {
            主题::深色 => 颜色::从ARGB(0xFF333333),
            主题::浅色 => 颜色::从ARGB(0xFFD5D5D5),
        }
    }

    /// 图标文字：深色底白字，浅色底黑字。
    pub const fn 图标文字(self) -> 颜色 {
        match self {
            主题::深色 => 颜色::从ARGB(0xFFFFFFFF),
            主题::浅色 => 颜色::从ARGB(0xFF1F1F1F),
        }
    }
}

impl Default for 主题 {
    fn default() -> Self {
        主题::深色
    }
}

// ============================================================================
// 桌面项
// ============================================================================

/// 桌面文件夹里的一项（对应第 1 代 `DesktopEntry`）。
#[derive(Clone, Copy, PartialEq, Eq, Debug)]
pub struct 桌面项 {
    pub 名称: 文本<名称容量>,
    pub 是目录: bool,
    /// 若是某个应用包的快捷方式，这里是对应的应用清单下标。
    pub 应用: Option<u32>,
}

impl 桌面项 {
    pub const fn 空() -> Self {
        Self { 名称: 文本::空(), 是目录: false, 应用: None }
    }

    /// 去掉 `.desktop` 后缀后的名字。
    pub fn 显示名(&self) -> &str {
        let 名 = self.名称.取();
        match 名.find(".desktop") {
            Some(位) => &名[..位],
            None => 名,
        }
    }
}

// ============================================================================
// 交互中间态
// ============================================================================

/// 图标拖拽会话。
#[derive(Clone, Copy, PartialEq, Eq, Debug)]
pub struct 拖拽态 {
    pub 源: usize,
    pub 起点: 点,
    pub 当前: 点,
    pub 已拖动: bool,
}

/// 图标重命名输入条。
#[derive(Clone, Copy, PartialEq, Eq, Debug)]
pub struct 重命名态 {
    pub 目标: usize,
    pub 缓冲: 文本<名称容量>,
}

/// 键盘处理结果。
#[derive(Clone, Copy, PartialEq, Eq, Debug)]
pub enum 重命名结果 {
    继续,
    提交,
    取消,
}

impl 重命名态 {
    pub fn 新建(目标: usize, 初始: &str) -> Self {
        let mut 缓冲 = 文本::空();
        缓冲.设(初始);
        Self { 目标, 缓冲 }
    }

    /// 喂一个键码（ASCII 用字符编码；`\b` 退格、`\r` 回车、`27` ESC）。
    pub fn 按键(&mut self, 码: u32) -> 重命名结果 {
        match 码 {
            8 => {
                self.缓冲.退格();
                重命名结果::继续
            }
            10 | 13 => 重命名结果::提交,
            27 => 重命名结果::取消,
            _ => {
                if let Some(c) = char::from_u32(码) {
                    if !c.is_control() {
                        self.缓冲.追加(c);
                    }
                }
                重命名结果::继续
            }
        }
    }
}

// ============================================================================
// 桌面状态
// ============================================================================

/// 桌面全部可变状态。
#[derive(Clone, Copy)]
pub struct 桌面状态 {
    pub 屏幕: 尺寸,
    pub 主题: 主题,
    pub 图标: [桌面项; 桌面项最多],
    pub 图标数: usize,
    /// 图标边长档位：小/中/大（见 `布局::图标尺寸*`）。
    pub 图标尺寸: u32,
    pub 悬停图标: Option<usize>,
    /// 当前选中图标（存名称：刷新/排序/拖动后下标会变）
    pub 选中名: 文本<名称容量>,
    pub 拖拽: Option<拖拽态>,
    pub 重命名: Option<重命名态>,
    pub 开始菜单: bool,
    pub 右键菜单: Option<点>,
    pub 右键悬停: Option<usize>,
    /// 已展开的二级菜单父项序号（None = 未展开）。
    pub 右键子菜单: Option<usize>,
    /// 二级菜单内悬停项。
    pub 右键子菜单悬停: Option<usize>,
    pub 磁贴悬停: Option<usize>,
    /// 开始菜单底栏的电源按钮是否悬停。
    pub 电源按钮悬停: bool,
    /// 电源弹层是否展开。
    pub 电源菜单开: bool,
    /// 电源弹层悬停项（0=注销 1=重启 2=关机）。
    pub 电源悬停: Option<usize>,
    /// 托盘：音量 / WiFi 按钮悬停与弹层。
    pub 音量按钮悬停: bool,
    pub wifi按钮悬停: bool,
    pub 音量菜单开: bool,
    pub 音量悬停: Option<usize>,
    pub wifi菜单开: bool,
    pub wifi悬停: Option<usize>,
    /// 音量（0..=100）与静音状态。
    pub 音量: u8,
    pub 静音: bool,
    /// 任务栏"运行中窗口"按钮（由宿主每帧同步）。
    pub 运行窗口: [运行窗口项; 运行窗口最多],
    pub 运行窗口数: usize,
    pub 悬停运行窗口: Option<usize>,
    /// 开始菜单搜索框。
    pub 搜索中: bool,
    pub 搜索词: 文本<名称容量>,
    /// 日历 / 通知中心浮层。
    pub 悬停时钟: bool,
    pub 悬停通知按钮: bool,
    pub 日历开: bool,
    pub 通知开: bool,
    pub 通知: [文本<通知容量>; 通知最多],
    pub 通知数: usize,
    pub 时刻: 时刻,
    /// 需要重绘（局部脏区或整屏）。
    pub 脏: bool,
    /// 只有悬停/时钟这类软变化；鼠标还在动时可推迟整帧，只刷光标。
    pub 软脏: bool,
    /// 变化无法局部化（主题切换、图标增删、视口变化……），重建后整屏重绘。
    /// `false` 时只重绘 `引擎` 里已标记的脏区。
    pub 结构脏: bool,
    /// 节点树需要重建（应用列表/主题/拖拽落点这类结构变化）。
    /// 悬停、时钟走秒、菜单开关只就地改样式/文本/可见性，置 `false`。
    pub 需重建: bool,
}

impl 桌面状态 {
    pub const fn 新建(屏幕: 尺寸) -> Self {
        Self {
            屏幕,
            主题: 主题::深色,
            图标: [桌面项::空(); 桌面项最多],
            图标数: 0,
            图标尺寸: 布局::图标尺寸中,
            悬停图标: None,
            选中名: 文本::空(),
            拖拽: None,
            重命名: None,
            开始菜单: false,
            右键菜单: None,
            右键悬停: None,
            右键子菜单: None,
            右键子菜单悬停: None,
            磁贴悬停: None,
            电源按钮悬停: false,
            电源菜单开: false,
            电源悬停: None,
            音量按钮悬停: false,
            wifi按钮悬停: false,
            音量菜单开: false,
            音量悬停: None,
            wifi菜单开: false,
            wifi悬停: None,
            音量: 60,
            静音: false,
            运行窗口: [运行窗口项::空(); 运行窗口最多],
            运行窗口数: 0,
            悬停运行窗口: None,
            搜索中: false,
            搜索词: 文本::空(),
            悬停时钟: false,
            悬停通知按钮: false,
            日历开: false,
            通知开: false,
            通知: [文本::空(); 通知最多],
            通知数: 0,
            时刻: 时刻 {
                年: 2026,
                月: 1,
                日: 1,
                时: 0,
                分: 0,
                秒: 0,
            },
            脏: true,
            软脏: false,
            结构脏: true,
            需重建: true,
        }
    }

    pub fn 标脏(&mut self) {
        self.脏 = true;
        self.软脏 = false;
        self.结构脏 = true;
        self.需重建 = true;
    }

    /// 只有一块小区域变化（悬停高亮、时钟走秒）：节点树保持不变，
    /// 调用方就地改样式/文本并标记脏区，重绘只动那块区域。
    pub fn 标区域脏(&mut self) {
        self.脏 = true;
        self.软脏 = true;
    }

    /// 小区域变化但必须立即重绘（拖拽跟手），不算软脏。
    pub fn 标立即区域脏(&mut self) {
        self.脏 = true;
        self.软脏 = false;
    }

    /// 命中图标（按单元格，不看图标实际绘制位置 —— 拖拽中的图标仍按原槽计算）。
    pub fn 命中图标(&self, 位置: 点) -> Option<usize> {
        for i in 0..self.图标数 {
            let 格 = 布局::图标格(i, self.屏幕.宽, self.图标尺寸);
            if 格.包含(位置) {
                return Some(i);
            }
        }
        None
    }

    /// 把 `源` 图标搬到 `目标` 槽（数组搬移，与第 1 代 `icon_reorder` 一致）。
    pub fn 移动图标(&mut self, 源: usize, 目标: usize) {
        if 源 == 目标 || 源 >= self.图标数 || 目标 >= self.图标数 {
            return;
        }
        let 项 = self.图标[源];
        if 源 < 目标 {
            let mut i = 源;
            while i < 目标 {
                self.图标[i] = self.图标[i + 1];
                i += 1;
            }
        } else {
            let mut i = 源;
            while i > 目标 {
                self.图标[i] = self.图标[i - 1];
                i -= 1;
            }
        }
        self.图标[目标] = 项;
        self.标脏();
    }
}

impl Default for 桌面状态 {
    fn default() -> Self {
        Self::新建(尺寸::新(1024, 768))
    }
}
