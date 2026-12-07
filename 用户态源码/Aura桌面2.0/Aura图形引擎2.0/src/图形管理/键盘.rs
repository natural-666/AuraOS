//! 键盘 —— 修饰键状态、扫描码回退翻译、重复键识别、焦点路由。
//!
//! 移植自 `窗口管理模块.c` 的键盘处理两条结论：
//!
//! 1. **优先用驱动已解码的 ascii**（C3 修复）。原实现丢弃 ascii、只用自建的
//!    "Set1 + Set2 混合表"，两套编码在同一字节空间重叠时必然误映射（Set1 的
//!    F1 码 0x3B 被当成字母 'f'）。这里的 [`翻译`] 只在 `ascii == 0` 时回退查表，
//!    且**不再收录**那张混合表里的 Set2 扩展区 —— 那一段与 F1..F10 的 Set1 码
//!    正面冲突，正是缺陷来源。功能键应当以 `码` 形式交给快捷键层。
//! 2. **抬起也要成事件**（C3 修复）。原实现 break 码直接丢弃，应用无法感知抬起。
//! 3. **无字符键不丢**（C3 修复）。Esc/F1-F12/方向键走"仅码值"的事件，留给快捷键。
//!
//! 扫描码到修饰键的对应关系用 Set1 make 码；`按下` 由调用方给出，不靠 bit7 猜。

use crate::图形行为::{修饰键, 事件};

/// 修饰键的 Set1 扫描码。
pub const 码_SHIFT_L: u8 = 0x2A;
pub const 码_SHIFT_R: u8 = 0x36;
pub const 码_CTRL: u8 = 0x1D;
pub const 码_ALT: u8 = 0x38;
pub const 码_CAPS: u8 = 0x3A;
pub const 码_SUPER_L: u8 = 0x5B;

/// 一次键盘输入翻译后的结果。
#[derive(Clone, Copy, PartialEq, Eq, Debug)]
pub struct 键事件 {
    /// 字符键 = Unicode 码点；功能键 = 原始扫描码。
    pub 码: u32,
    /// 0 = 非字符键。
    pub 字符: u8,
    pub 按下: bool,
    pub 修饰: 修饰键,
    /// 长按自动重复（同一码连续按下且未抬起）。
    pub 重复: bool,
}

/// 扫描码 → ASCII 回退表（仅当驱动没有给出 ascii 时使用）。
///
/// 覆盖 Set1 的字母/数字/符号/空格/退格/Tab/回车。**不包含** Set2 扩展区：
/// 那一段（0x3B..=0x85）与 Set1 的功能键码空间重叠，收录它等于把 F1 变成 'f'。
pub fn 翻译(码: u8, ascii: u8) -> u8 {
    if ascii != 0 {
        return ascii;
    }
    match 码 {
        // 数字行
        c @ 0x02..=0x0A => b'1'.wrapping_add(c - 0x02),
        0x0B => b'0',
        0x0C => b'-',
        0x0D => b'=',
        0x0E => 0x08, // Backspace
        0x0F => b'\t',
        // q..p
        c @ 0x10..=0x19 => b'q'.wrapping_add(c - 0x10),
        0x1A => b'[',
        0x1B => b']',
        0x1C => b'\n',
        // a..l
        c @ 0x1E..=0x26 => b'a'.wrapping_add(c - 0x1E),
        0x27 => b';',
        0x28 => b'\'',
        0x29 => b'`',
        0x2B => b'\\',
        // z..m
        c @ 0x2C..=0x32 => b'z'.wrapping_add(c - 0x2C),
        0x33 => b',',
        0x34 => b'.',
        0x35 => b'/',
        0x39 => b' ',
        _ => 0,
    }
}

/// 是否修饰键（修饰键只改状态，不产生语义按键事件）。
pub fn 是修饰键(码: u8) -> bool {
    matches!(码, 码_SHIFT_L | 码_SHIFT_R | 码_CTRL | 码_ALT | 码_CAPS | 码_SUPER_L | 0x5C)
}

/// 键盘状态。
///
/// 焦点不在这里：焦点属于交互状态（`图形行为::交互状态::焦点`），键盘只是
/// 按键的翻译者。两处都存焦点必然分叉，C 版就吃过这个亏。
pub struct 键盘状态 {
    pub 修饰: 修饰键,
    上次码: u8,
    上次按下: bool,
    pub 已按下数: u32,
}

impl 键盘状态 {
    pub const fn 新建() -> Self {
        Self {
            修饰: 修饰键::无,
            上次码: 0,
            上次按下: false,
            已按下数: 0,
        }
    }

    /// 处理一个扫描码：更新修饰状态并返回语义事件（修饰键本身返回 `None`）。
    pub fn 处理(&mut self, 码: u8, ascii: u8, 按下: bool) -> Option<键事件> {
        self.更新修饰(码, 按下);
        if 是修饰键(码) {
            return None;
        }
        let 字符 = if 按下 { 翻译(码, ascii) } else { 0 };
        let 重复 = 按下 && self.上次按下 && self.上次码 == 码;
        self.上次码 = 码;
        self.上次按下 = 按下;
        if 按下 {
            self.已按下数 = self.已按下数.saturating_add(1);
        }
        Some(键事件 {
            码: if 字符 != 0 { 字符 as u32 } else { 码 as u32 },
            字符,
            按下,
            修饰: self.修饰,
            重复,
        })
    }

    fn 更新修饰(&mut self, 码: u8, 按下: bool) {
        match 码 {
            码_SHIFT_L | 码_SHIFT_R => self.修饰 = self.修饰.设(修饰键::SHIFT, 按下),
            码_CTRL => self.修饰 = self.修饰.设(修饰键::CTRL, 按下),
            码_ALT => self.修饰 = self.修饰.设(修饰键::ALT, 按下),
            码_SUPER_L | 0x5C => self.修饰 = self.修饰.设(修饰键::SUPER, 按下),
            // CapsLock 是"按下即翻转"，重复的 make 码不能反复翻转。
            码_CAPS if 按下 => self.翻转大写锁定(),
            _ => {}
        }
    }

    fn 翻转大写锁定(&mut self) {
        let 开 = !self.修饰.含(修饰键::CAPS);
        self.修饰 = self.修饰.设(修饰键::CAPS, 开);
    }

    /// 把扫描码翻译结果转成语义事件（供引擎投递到场景树）。
    pub fn 成事件(&self, 键: &键事件) -> 事件 {
        事件::键盘 {
            码: 键.码,
            按下: 键.按下,
            修饰: 键.修饰,
            重复: 键.重复,
        }
    }
}

impl Default for 键盘状态 {
    fn default() -> Self {
        Self::新建()
    }
}
