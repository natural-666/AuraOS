//! 桌面窗口层 —— 几何 / Z 序 / 标题栏 / 最小化最大化 / 合成 / 事件路由。
//!
//! 机制层是纯 Rust：运行时 `共享窗口.rs` 用一块 kmalloc 共享内存存放
//! 每窗口的离屏缓冲与事件队列，桌面与应用任务直接读写，内核无窗口代码。
//! 应用任务只往自己的缓冲画，本层按 Z 序把缓冲 blit 到 LFB，并负责窗口装饰。
//! 设计参照第一代 `窗口管理模块.c`：
//!   * `window_create` 按真实屏幕 clamp（留任务栏、限制最小 320×200）；
//!   * 每窗口独立 `back_buffer`，桌面统一合成，窗口之间不互相覆盖；
//!   * 最大化用运行时真实屏幕尺寸，最小化保留还原几何；
//!   * 输入先判窗口命中，命中就路由给焦点窗口，否则才交给桌面。

use aura_graphics_engine_2::图形结构::{点, 尺寸, 矩形};
use aura_graphics_engine_2::图形样式::颜色;
use aura_graphics_engine_2::图形渲染::画布;
use aura_graphics_engine_2::图形行为::{事件, 按键};
use aura_runtime_2 as 运行时;

pub const 标题高: u32 = 28;
const 最大窗口: usize = 8;
const 最小宽: u32 = 320;
const 最小高: u32 = 200;
const 任务栏高: u32 = 44;
const 键宽: i32 = 18;
const 键隙: i32 = 4;

const 无号: u32 = u32::MAX;

#[derive(Clone, Copy)]
pub struct 窗口项 {
    pub 号: u32,
    pub 路径: [u8; 160],
    pub 路径长: usize,
    pub 标题: [u8; 64],
    pub 标题长: usize,
    pub x: i32,
    pub y: i32,
    pub 宽: u32,
    pub 高: u32,
    pub 层级: u32,
    pub 最小化: bool,
    pub 最大化: bool,
    pub 还原: (i32, i32, u32, u32),
}

impl 窗口项 {
    const fn 空() -> Self {
        Self {
            号: 无号,
            路径: [0; 160],
            路径长: 0,
            标题: [0; 64],
            标题长: 0,
            x: 0,
            y: 0,
            宽: 0,
            高: 0,
            层级: 0,
            最小化: false,
            最大化: false,
            还原: (0, 0, 0, 0),
        }
    }

    pub fn 路径串(&self) -> &str {
        core::str::from_utf8(&self.路径[..self.路径长]).unwrap_or("")
    }

    pub fn 标题串(&self) -> &str {
        core::str::from_utf8(&self.标题[..self.标题长]).unwrap_or("应用")
    }

    pub fn 盒(&self) -> 矩形 {
        矩形::新(self.x, self.y, self.宽, self.高)
    }

    pub fn 内容盒(&self) -> 矩形 {
        矩形::新(
            self.x,
            self.y + 标题高 as i32,
            self.宽,
            self.高.saturating_sub(标题高),
        )
    }
}

pub struct 窗口层 {
    项: [窗口项; 最大窗口],
    用量: usize,
    号计数: u32,
    层级计数: u32,
    焦点: u32,
    /// 拖动/缩放会话：索引、按下点、原始几何、是否缩放、边缘位。
    拖动: Option<(usize, 点, (i32, i32, u32, u32), bool)>,
}

impl 窗口层 {
    pub const fn 新建() -> Self {
        Self {
            项: [窗口项::空(); 最大窗口],
            用量: 0,
            号计数: 1,
            层级计数: 1,
            焦点: 无号,
            拖动: None,
        }
    }

    pub fn 用量(&self) -> usize {
        self.用量
    }

    /// 任务栏/任务管理器用的窗口摘要（不暴露内部数组）。
    pub fn 摘要(&self, 序: usize) -> Option<(u32, &str, bool, bool)> {
        if 序 >= self.用量 {
            return None;
        }
        let w = &self.项[序];
        Some((w.号, w.标题串(), w.最小化, w.号 == self.焦点))
    }

    /// 任务栏按钮：最小化→还原并置顶；已是焦点→最小化；否则置顶。
    pub fn 切换(&mut self, 号: u32) -> bool {
        let mut i = 0;
        while i < self.用量 && self.项[i].号 != 号 {
            i += 1;
        }
        if i >= self.用量 {
            return false;
        }
        if self.项[i].最小化 {
            self.项[i].最小化 = false;
            运行时::窗口设状态(号, 运行时::窗口正常);
            self.置顶(i);
        } else if self.焦点 == 号 {
            self.项[i].最小化 = true;
            运行时::窗口设状态(号, 运行时::窗口最小化);
            self.焦点 = 无号;
        } else {
            self.置顶(i);
        }
        true
    }

    /// 外部（任务管理器）请求关闭：置内核状态，应用退出后由 `清理已退出` 回收。
    pub fn 请求关闭(&mut self, 号: u32) -> bool {
        let mut i = 0;
        while i < self.用量 && self.项[i].号 != 号 {
            i += 1;
        }
        if i >= self.用量 {
            return false;
        }
        运行时::请求关闭窗口(号)
    }

    fn 写字节(出: &mut [u8], 源: &str) -> usize {
        let b = 源.as_bytes();
        let n = b.len().min(出.len());
        出[..n].copy_from_slice(&b[..n]);
        n
    }

    /// 已运行的同路径应用：还原并置顶，不重复启动。
    pub fn 按路径还原(&mut self, 路径: &str) -> bool {
        let mut i = 0;
        while i < self.用量 {
            if self.项[i].路径串() == 路径 {
                self.项[i].最小化 = false;
                运行时::窗口设状态(self.项[i].号, 运行时::窗口正常);
                self.置顶(i);
                return true;
            }
            i += 1;
        }
        false
    }

    /// 创建一个窗口（按屏幕比例给合适的初始几何，参考第一代 clamp）。
    /// 返回窗口号；失败（表满/内核缓冲分配失败）返回 None。
    pub fn 创建(&mut self, 路径: &str, 标题: &str, 屏: 尺寸) -> Option<u32> {
        if self.用量 >= 最大窗口 || 路径.is_empty() {
            return None;
        }
        let 工作高 = 屏.高.saturating_sub(任务栏高);
        let 宽 = ((屏.宽 * 3) / 5)
            .max(最小宽)
            .min(屏.宽.saturating_sub(40).max(最小宽));
        let 高 = ((工作高 * 3) / 5)
            .max(最小高)
            .min(工作高.saturating_sub(40).max(最小高));
        let 错开 = (self.用量 as i32 % 5) * 24;
        let x = ((屏.宽 as i32 - 宽 as i32) / 2 + 错开)
            .max(0)
            .min((屏.宽 as i32 - 宽 as i32).max(0));
        let y = ((工作高 as i32 - 高 as i32) / 2 + 错开)
            .max(0)
            .min((工作高 as i32 - 高 as i32).max(0));

        let 号 = self.号计数;
        self.号计数 = self.号计数.wrapping_add(1).max(1);
        let 内容高 = 高.saturating_sub(标题高);
        let mut 标题nul = [0u8; 66];
        let n = Self::写字节(&mut 标题nul, 标题);
        标题nul[n] = 0;
        if !运行时::窗口创建(
            号,
            x,
            y + 标题高 as i32,
            宽,
            内容高,
            &标题nul[..=n],
        ) {
            return None;
        }

        let mut 项 = 窗口项::空();
        项.号 = 号;
        项.路径长 = Self::写字节(&mut 项.路径, 路径);
        项.标题长 = Self::写字节(&mut 项.标题, 标题);
        项.x = x;
        项.y = y;
        项.宽 = 宽;
        项.高 = 高;
        项.还原 = (x, y, 宽, 高);
        项.层级 = self.下一个层级();
        self.项[self.用量] = 项;
        self.用量 += 1;
        self.焦点 = 号;
        运行时::窗口设焦点(号);
        Some(号)
    }

    /// 启动失败时回收刚建的槽。
    pub fn 移除末(&mut self, 号: u32) {
        let mut i = 0;
        while i < self.用量 {
            if self.项[i].号 == 号 {
                运行时::窗口销毁(号);
                let mut k = i;
                while k + 1 < self.用量 {
                    self.项[k] = self.项[k + 1];
                    k += 1;
                }
                self.用量 -= 1;
                if self.焦点 == 号 {
                    self.焦点 = if self.用量 > 0 {
                        self.项[self.用量 - 1].号
                    } else {
                        无号
                    };
                }
                return;
            }
            i += 1;
        }
    }

    /// 应用任务已退出（Esc / 崩溃）时回收窗口槽，避免桌面留一个空壳。
    pub fn 清理已退出(&mut self) {
        let mut i = 0;
        while i < self.用量 {
            let 号 = self.项[i].号;
            let tid = 运行时::窗口任务(号);
            // 外部（任务管理器 / 标题栏关闭）把内核状态置成"请求关闭"时也要回收，
            // 哪怕 tid 还没被认领（槽刚建就关）或应用已经退出。
            let 已关 = 运行时::窗口状态(号) == 运行时::窗口请求关闭;
            if 已关 || (tid != 0 && !运行时::任务存活(tid)) {
                self.移除末(号);
                continue;
            }
            i += 1;
        }
    }

    fn 下一个层级(&mut self) -> u32 {
        let v = self.层级计数;
        self.层级计数 = self.层级计数.wrapping_add(1).max(1);
        v
    }

    fn 置顶(&mut self, i: usize) {
        self.项[i].层级 = self.下一个层级();
        let 号 = self.项[i].号;
        self.焦点 = 号;
        运行时::窗口设焦点(号);
    }

    /// 命中：可见窗口里层级最高、且盒包含该点。
    fn 命中(&self, p: 点) -> Option<usize> {
        let mut 最优 = None;
        let mut 最高 = 0u32;
        let mut i = 0;
        while i < self.用量 {
            let w = &self.项[i];
            if !w.最小化 && w.盒().包含(p) && (最优.is_none() || w.层级 > 最高) {
                最优 = Some(i);
                最高 = w.层级;
            }
            i += 1;
        }
        最优
    }

    fn 键命中(&self, w: &窗口项, p: 点) -> Option<u32> {
        if p.y < w.y || p.y >= w.y + 标题高 as i32 {
            return None;
        }
        let 右 = w.x + w.宽 as i32;
        let 段 = [(0u32, 右 - (键宽 + 键隙) * 3), (1, 右 - (键宽 + 键隙) * 2), (2, 右 - (键宽 + 键隙))];
        for (键, 起) in 段 {
            if p.x >= 起 && p.x < 起 + 键宽 && p.y >= w.y + 5 && p.y < w.y + 5 + 键宽 {
                return Some(键);
            }
        }
        None
    }

    /// 执行标题栏三键（与 Windows 11 一致，从左到右）：
    /// 0=最小化(黄/横线) 1=最大化·还原(绿/方框) 2=关闭(红/叉)。
    fn 执行键(&mut self, i: usize, 键: u32, 屏: 尺寸) {
        let 号 = self.项[i].号;
        match 键 {
            0 => {
                self.项[i].最小化 = true;
                运行时::窗口设状态(号, 运行时::窗口最小化);
                if self.焦点 == 号 {
                    self.焦点 = 无号;
                }
            }
            1 => {
                if self.项[i].最大化 {
                    let (x, y, w, h) = self.项[i].还原;
                    self.项[i].x = x;
                    self.项[i].y = y;
                    self.项[i].宽 = w;
                    self.项[i].高 = h;
                    self.项[i].最大化 = false;
                } else {
                    self.项[i].还原 = (self.项[i].x, self.项[i].y, self.项[i].宽, self.项[i].高);
                    let 工作高 = 屏.高.saturating_sub(任务栏高);
                    self.项[i].x = 0;
                    self.项[i].y = 0;
                    self.项[i].宽 = 屏.宽;
                    self.项[i].高 = 工作高;
                    self.项[i].最大化 = true;
                }
                self.同步几何(i);
            }
            _ => {
                运行时::窗口设状态(号, 运行时::窗口请求关闭);
                self.移除末(号);
            }
        }
    }

    /// Windows 11 风格三键图案：1px 白色线条，居中画在色块上。
    /// 0=最小化(底部横线) 1=最大化(方框) 2=关闭(叉)。
    fn 画键图案(画布: &mut dyn 画布, 盒: 矩形, 序: usize) {
        let 线 = 颜色::rgba(255, 255, 255, 240);
        let s = ((盒.宽 as i32).min(盒.高 as i32) / 2 - 4).max(2);
        let cx = 盒.x + 盒.宽 as i32 / 2;
        let cy = 盒.y + 盒.高 as i32 / 2;
        let 长 = (s * 2 + 1) as u32;
        match 序 {
            0 => {
                画布.填矩形(矩形::新(cx - s, cy + s - 1, 长, 1), 线);
            }
            1 => {
                画布.填矩形(矩形::新(cx - s, cy - s, 长, 1), 线);
                画布.填矩形(矩形::新(cx - s, cy + s, 长, 1), 线);
                画布.填矩形(矩形::新(cx - s, cy - s, 1, 长), 线);
                画布.填矩形(矩形::新(cx + s, cy - s, 1, 长), 线);
            }
            _ => {
                let mut i = -s;
                while i <= s {
                    画布.填矩形(矩形::新(cx + i, cy + i, 1, 1), 线);
                    画布.填矩形(矩形::新(cx + i, cy - i, 1, 1), 线);
                    i += 1;
                }
            }
        }
    }

    fn 同步几何(&self, i: usize) {
        let w = &self.项[i];
        运行时::窗口设几何(
            w.号,
            w.x,
            w.y + 标题高 as i32,
            w.宽,
            w.高.saturating_sub(标题高),
        );
    }

    /// 焦点窗口号（用于键盘事件路由）。
    pub fn 焦点(&self) -> u32 {
        self.焦点
    }

    /// 投递事件给焦点窗口，坐标换成客户区相对坐标。
    fn 投递(&self, 类型: u32, p: 点, 数据: u32) {
        if self.焦点 == 无号 {
            return;
        }
        let mut i = 0;
        while i < self.用量 {
            if self.项[i].号 == self.焦点 && !self.项[i].最小化 {
                let w = &self.项[i];
                运行时::窗口投递(
                    w.号,
                    类型,
                    p.x - w.x,
                    p.y - (w.y + 标题高 as i32),
                    数据,
                );
                return;
            }
            i += 1;
        }
    }

    /// 处理一个输入事件。返回 `true` = 桌面也需要处理；`false` = 已被窗口消费。
    pub fn 处理输入(&mut self, e: &事件, 屏: 尺寸) -> bool {
        match *e {
            事件::移动(p) => {
                if let Some((i, 起, 原, 缩放)) = self.拖动 {
                    let dx = p.x - 起.x;
                    let dy = p.y - 起.y;
                    let w = &mut self.项[i];
                    if 缩放 {
                        let 新宽 = (原.2 as i32 + dx).max(最小宽 as i32) as u32;
                        let 新高 = (原.3 as i32 + dy).max(最小高 as i32) as u32;
                        w.宽 = 新宽.min(屏.宽.saturating_sub(w.x.max(0) as u32));
                        w.高 = 新高.min(屏.高.saturating_sub(任务栏高).saturating_sub(w.y.max(0) as u32));
                    } else {
                        w.x = (原.0 + dx).max(0).min(屏.宽 as i32 - w.宽 as i32);
                        w.y = (原.1 + dy).max(0).min(屏.高 as i32 - 任务栏高 as i32 - w.高 as i32);
                    }
                    // 实时同步几何：内核 `分配像素` 现在复用已分配容量，
                    // 纯移动零分配、缩放只在跨容量台阶时扩容一次。应用每圈读到
                    // 新的宽高后立即 `调整()` 重排内容，框与内容一起跟手。
                    self.同步几何(i);
                    return false;
                }
                if let Some(i) = self.命中(p) {
                    self.投递(运行时::事件移动, p, 0);
                    let _ = i;
                    false
                } else {
                    true
                }
            }
            事件::按下 { 位置: p, 键, 双击, .. } => {
                if let Some(i) = self.命中(p) {
                    self.置顶(i);
                    if let Some(键号) = self.键命中(&self.项[i], p) {
                        self.执行键(i, 键号, 屏);
                        self.拖动 = None;
                        return false;
                    }
                    let w = &self.项[i];
                    let 在标题 = p.y < w.y + 标题高 as i32;
                    let 在边缘 = p.x >= w.x + w.宽 as i32 - 8 || p.y >= w.y + w.高 as i32 - 8;
                    if 在标题 || 在边缘 {
                        self.拖动 = Some((i, p, (w.x, w.y, w.宽, w.高), 在边缘 && !在标题));
                        return false;
                    }
                    let 码 = match 键 { 按键::左 => 1, 按键::右 => 2, 按键::中 => 3 };
                    let 数据 = 码 | if 双击 { 0x100 } else { 0 };
                    self.投递(运行时::事件按下, p, 数据);
                    false
                } else {
                    self.焦点 = 无号;
                    self.拖动 = None;
                    true
                }
            }
            事件::抬起 { 位置: p, 键, .. } => {
                let 拖动中 = self.拖动;
                self.拖动 = None;
                if let Some((i, _, _, _)) = 拖动中 {
                    // 拖动中已每帧同步；松手再补一次保证最终几何落定。
                    self.同步几何(i);
                    return false;
                }
                if self.命中(p).is_some() {
                    let 码 = match 键 { 按键::左 => 1, 按键::右 => 2, 按键::中 => 3 };
                    self.投递(运行时::事件抬起, p, 码);
                    false
                } else {
                    true
                }
            }
            事件::键盘 { 码, 按下, .. } => {
                if self.焦点 != 无号 && 按下 {
                    let 数据 = (码 & 0xFFFF) | 0x10000;
                    self.投递(运行时::事件键盘, 点::新(0, 0), 数据);
                    false
                } else {
                    true
                }
            }
            事件::滚轮 { 位置: p, 增量, .. } => {
                if self.命中(p).is_some() {
                    self.投递(运行时::事件滚轮, p, (增量 as i32) as u32);
                    false
                } else {
                    true
                }
            }
            事件::离开 => true,
        }
    }

    /// 按 Z 序合成所有可见窗口（边框 + 标题栏三键 + 应用离屏内容）。
    pub fn 合成(&self, 画布: &mut dyn 画布) {
        // 8 个窗口以内，用插入排序定顺序，不分配。
        let mut 顺序 = [0usize; 最大窗口];
        let mut 数 = 0;
        let mut i = 0;
        while i < self.用量 {
            if !self.项[i].最小化 {
                let mut 位 = 数;
                while 位 > 0 && self.项[顺序[位 - 1]].层级 > self.项[i].层级 {
                    顺序[位] = 顺序[位 - 1];
                    位 -= 1;
                }
                顺序[位] = i;
                数 += 1;
            }
            i += 1;
        }

        let mut k = 0;
        while k < 数 {
            let w = &self.项[顺序[k]];
            let 盒 = w.盒();
            let 聚焦 = w.号 == self.焦点;

            // 外框：1px 边框 + 标题栏底色。
            画布.填矩形(盒, 颜色::rgba(16, 18, 24, 255));
            画布.填矩形(
                矩形::新(w.x, w.y, w.宽, 标题高),
                if 聚焦 { 颜色::rgba(46, 92, 150, 255) } else { 颜色::rgba(42, 46, 56, 255) },
            );
            画布.文本(点::新(w.x + 10, w.y + 7), w.标题串(), 颜色::rgba(240, 242, 246, 255), 14);

            // 三键：最小化 / 最大化 / 关闭。
            let 右 = w.x + w.宽 as i32;
            let 三键 = [
                (右 - (键宽 + 键隙) * 3, 颜色::rgba(230, 186, 70, 255)),
                (右 - (键宽 + 键隙) * 2, 颜色::rgba(90, 190, 120, 255)),
                (右 - (键宽 + 键隙), 颜色::rgba(220, 90, 90, 255)),
            ];
            for (序, (bx, c)) in 三键.into_iter().enumerate() {
                let 键盒 = 矩形::新(bx, w.y + 5, 键宽 as u32, 键宽 as u32);
                画布.填矩形(键盒, c);
                Self::画键图案(画布, 键盒, 序);
            }

            // 应用内容：内核共享的离屏缓冲，按 1:1 块拷贝。
            let 内 = w.内容盒();
            let 已认领 = 运行时::窗口已认领(w.号);
            if let Some((字节, cw, ch)) = 运行时::窗口像素(w.号) {
                let n = (cw as usize) * (ch as usize);
                if n > 0 && 字节.len() >= n * 4 {
                    let 像素 = unsafe {
                        core::slice::from_raw_parts(字节.as_ptr() as *const u32, n)
                    };
                    画布.拷贝(内, 像素, cw);
                }
            }
            if !已认领 {
                // 槽建好了但应用任务从未 claim：典型场景是从终端 `gui` 单核进
                // 桌面，BSP 主线不是调度任务，应用任务永远拿不到 CPU。别留纯黑，
                // 画一条能指明出路的提示。
                画布.填矩形(内, 颜色::rgba(26, 30, 40, 255));
                画布.文本(
                    点::新(内.x + 16, 内.y + 20),
                    "应用未启动",
                    颜色::rgba(240, 242, 246, 255),
                    16,
                );
                画布.文本(
                    点::新(内.x + 16, 内.y + 48),
                    "窗口任务未被调度，请查看串口日志",
                    颜色::rgba(168, 176, 188, 255),
                    13,
                );
            }
            运行时::窗口清脏(w.号);
            k += 1;
        }
    }
}
