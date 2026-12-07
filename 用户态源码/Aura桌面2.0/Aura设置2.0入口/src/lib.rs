//! # Aura 设置 2.0 —— 可执行入口
//!
//! 壳负责三件事：配置文件读写、主题生效、系统信息与电源；
//! 19 页行表与交互在 `Aura设置2.0`，平台在 `Aura运行时2.0`。

#![no_std]
#![allow(non_snake_case)]

use core::panic::PanicInfo;

use aura_graphics_engine_2::图形行为::{事件, 按键};
use aura_graphics_engine_2::图形渲染::画布;
use aura_graphics_engine_2::图形结构::{点, 矩形};
use aura_graphics_engine_2::图形样式::颜色;
use aura_graphics_engine_2::文本;
use aura_runtime_2 as 运行时;
use aura_runtime_2::应用 as 应用接口;
use aura_settings_2::宿主::{系统信息, 配置容量};
use aura_settings_2::宿主接口 as 宿主;
use aura_settings_2::{动作, 设置, 设置快照};

#[panic_handler]
fn 恐慌(_: &PanicInfo) -> ! {
    运行时::退出(101)
}

#[no_mangle]
pub extern "C" fn exit_app(code: i32) {
    运行时::退出(code)
}

extern "C" {
    fn desktop_set_theme(深色: i32);
    fn mem_get_total_bytes() -> u64;
    fn mem_get_free_bytes() -> u64;
    fn sched_cpu_count() -> u32;
    fn kapi_gettime_ms() -> u64;
}

// ============================================================================
// 宿主
// ============================================================================

static mut 路径缓冲: [u8; 256] = [0; 256];
static mut 配置缓冲: [u8; 配置容量] = [0; 配置容量];
static mut 壁纸目录缓冲: [u8; 256] = [0; 256];
static mut 壁纸配置缓冲: [u8; 256] = [0; 256];

/// 家目录 + 后缀 → NUL 结尾 C 串，返回可用切片。
unsafe fn 家路径(缓冲: &'static mut [u8], 后缀: &[u8]) -> &'static [u8] {
    let 家 = 运行时::家目录();
    let mut 长 = 0usize;
    if !家.is_null() {
        while 长 + 1 < 缓冲.len() && *家.add(长) != 0 {
            缓冲[长] = *家.add(长);
            长 += 1;
        }
    }
    for b in 后缀 {
        if 长 < 缓冲.len() {
            缓冲[长] = *b;
            长 += 1;
        }
    }
    &缓冲[..长]
}

/// 配置文件路径：`<家目录>/settings.json`（键名与第 1 代完全一致）。
fn 配置路径() -> &'static [u8] {
    unsafe {
        let 缓冲 = &mut *core::ptr::addr_of_mut!(路径缓冲);
        let 家 = 运行时::家目录();
        let mut 长 = 0usize;
        if !家.is_null() {
            while 长 + 1 < 缓冲.len() && *家.add(长) != 0 {
                缓冲[长] = *家.add(长);
                长 += 1;
            }
        }
        for 字节 in "/settings.json\0".as_bytes() {
            if 长 + 1 >= 缓冲.len() {
                break;
            }
            缓冲[长] = *字节;
            长 += 1;
        }
        &缓冲[..长]
    }
}

fn 写数(出: &mut 文本<20>, mut 值: u32) {
    let mut 位 = [0u8; 10];
    let mut 长 = 0usize;
    if 值 == 0 {
        出.追加('0');
        return;
    }
    while 值 > 0 && 长 < 位.len() {
        位[长] = b'0' + (值 % 10) as u8;
        值 /= 10;
        长 += 1;
    }
    while 长 > 0 {
        长 -= 1;
        出.追加(位[长] as char);
    }
}

// ============================================================================
// 壁纸选择 / 导入对话框（第 1 代 wb_open 的 2.0 实现）
// ============================================================================

const 壁纸项最多: usize = 12;
const 壁纸项容量: usize = 96;

struct 壁纸框 {
    开: bool,
    值: [文本<壁纸项容量>; 壁纸项最多],
    标签: [文本<壁纸项容量>; 壁纸项最多],
    数: usize,
    悬停: Option<usize>,
    宽: u32,
    高: u32,
}

impl 壁纸框 {
    fn 新建() -> Self {
        Self {
            开: false,
            值: [文本::空(); 壁纸项最多],
            标签: [文本::空(); 壁纸项最多],
            数: 0,
            悬停: None,
            宽: 1024,
            高: 768,
        }
    }

    fn 调整(&mut self, 宽: u32, 高: u32) {
        self.宽 = 宽;
        self.高 = 高;
    }

    fn 加(&mut self, 值: &str, 标签: &str) {
        if self.数 >= 壁纸项最多 {
            return;
        }
        self.值[self.数].设(值);
        self.标签[self.数].设(标签);
        self.数 += 1;
    }

    /// 4 张内置壁纸 + 家目录 `壁纸/` 下的 `.bgra` 文件（用户自己导入的素材）。
    fn 打开(&mut self) {
        self.数 = 0;
        self.悬停 = None;
        for i in 0..4u32 {
            let mut 值: 文本<壁纸项容量> = 文本::空();
            值.追加_str("builtin:");
            值.追加((b'0' + i as u8) as char);
            let mut 标: 文本<壁纸项容量> = 文本::空();
            标.追加_str("内置壁纸 ");
            标.追加((b'1' + i as u8) as char);
            self.加(值.取(), 标.取());
        }

        let 目录 = unsafe {
            let b = &mut *core::ptr::addr_of_mut!(壁纸目录缓冲);
            let p = 家路径(b, "/壁纸\0".as_bytes());
            // 导入目录不存在就建一个，用户把 .bgra 放进去即可出现在列表里。
            运行时::建目录(p);
            p
        };
        let mut 前缀: 文本<128> = 文本::空();
        if let Ok(s) = core::str::from_utf8(&目录[..目录.len().saturating_sub(1)]) {
            前缀.设(s);
        }
        let 前 = 前缀;
        let 值表 = &mut self.值;
        let 标签表 = &mut self.标签;
        let 数 = &mut self.数;
        运行时::列目录(目录, &mut |名, 是目录| {
            if 是目录 || *数 >= 壁纸项最多 || !名.ends_with(".bgra") {
                return;
            }
            let mut 路: 文本<壁纸项容量> = 文本::空();
            路.追加_str(前.取());
            路.追加('/');
            路.追加_str(名);
            let mut 标: 文本<壁纸项容量> = 文本::空();
            标.追加_str("导入: ");
            标.追加_str(名);
            值表[*数].设(路.取());
            标签表[*数].设(标.取());
            *数 += 1;
        });
        self.开 = true;
    }

    fn 盒(&self) -> 矩形 {
        let 高 = 92 + self.数 as i32 * 34;
        let 宽 = 460i32;
        矩形::新(
            ((self.宽 as i32 - 宽) / 2).max(0),
            ((self.高 as i32 - 高) / 2).max(0),
            宽 as u32,
            高 as u32,
        )
    }

    fn 项盒(&self, 盒: 矩形, 序: usize) -> 矩形 {
        矩形::新(盒.x + 10, 盒.y + 48 + 序 as i32 * 34, 盒.宽 - 20, 32)
    }

    /// 返回 `true` = 对话框已消费该输入。
    fn 处理(&mut self, 输入: &事件) -> bool {
        if !self.开 {
            return false;
        }
        let 盒 = self.盒();
        match *输入 {
            事件::移动(p) => {
                let mut 悬 = None;
                for i in 0..self.数 {
                    if self.项盒(盒, i).包含(p) {
                        悬 = Some(i);
                        break;
                    }
                }
                self.悬停 = 悬;
                盒.包含(p)
            }
            事件::按下 { 位置, 键, .. } => {
                if 键 == 按键::左 {
                    for i in 0..self.数 {
                        if self.项盒(盒, i).包含(位置) {
                            self.应用(i);
                            return true;
                        }
                    }
                }
                if !盒.包含(位置) {
                    self.开 = false;
                    return false;
                }
                true
            }
            事件::键盘 { 码: 27, 按下: true, .. } => {
                self.开 = false;
                true
            }
            _ => true,
        }
    }

    /// 写 `<家目录>/wallpaper.cfg` 并通知桌面重新载入背景。
    fn 应用(&mut self, 序: usize) {
        let 值 = self.值[序];
        let 路径 = unsafe {
            let b = &mut *core::ptr::addr_of_mut!(壁纸配置缓冲);
            家路径(b, b"/wallpaper.cfg\0")
        };
        运行时::写文件(路径, 值.取().as_bytes());
        运行时::壁纸已变更();
        self.开 = false;
    }

    fn 绘制(&self, 画布: &mut dyn 画布) {
        if !self.开 {
            return;
        }
        let 盒 = self.盒();
        let 白 = 颜色::从ARGB(0xFFFFFFFF);
        let 灰 = 颜色::从ARGB(0xFFA8B0BC);
        画布.填矩形(盒, 颜色::从ARGB(0xFF4CC2FF));
        画布.填矩形(
            矩形::新(盒.x + 1, 盒.y + 1, 盒.宽 - 2, 盒.高 - 2),
            颜色::从ARGB(0xFF22262E),
        );
        画布.文本(点::新(盒.x + 14, 盒.y + 14), "选择壁纸 / 导入 .bgra", 白, 15);
        for i in 0..self.数 {
            let 项 = self.项盒(盒, i);
            let 底 = if self.悬停 == Some(i) {
                颜色::从ARGB(0xFF3D6EA8)
            } else {
                颜色::从ARGB(0xFF303742)
            };
            画布.填矩形(项, 底);
            画布.文本(点::新(项.x + 10, 项.y + 8), self.标签[i].取(), 白, 13);
        }
        画布.文本(
            点::新(盒.x + 14, 盒.y + 盒.高 as i32 - 26),
            "点击即生效 · Esc 关闭 · 导入请放 .bgra 到 家目录/壁纸/",
            灰,
            12,
        );
    }
}

struct 设置宿主;

impl 宿主 for 设置宿主 {
    fn 读配置(&mut self) -> 文本<配置容量> {
        let mut 出: 文本<配置容量> = 文本::空();
        unsafe {
            let 缓冲 = &mut *core::ptr::addr_of_mut!(配置缓冲);
            let 读 = 运行时::读文件(配置路径(), 缓冲);
            if 读 > 0 {
                let 长 = 读.min(缓冲.len());
                if let Ok(内容) = core::str::from_utf8(&缓冲[..长]) {
                    出.设(内容);
                }
            }
        }
        出
    }

    fn 写配置(&mut self, 内容: &str) -> bool {
        运行时::写文件(配置路径(), 内容.as_bytes())
    }

    fn 应用主题(&mut self, 深色: bool) {
        // 桌面 2.0 的主题通道与旧 dt 桌面共用 `desktop_set_theme`。
        unsafe { desktop_set_theme(if 深色 { 1 } else { 0 }) };
    }

    fn 系统信息(&self) -> 系统信息 {
        let mut 信 = 系统信息::空();
        信.版本.设("AuraOS 2.0");
        信.处理器.设("x86-64");
        信.厂商.设("HunDun");
        unsafe {
            信.核心数 = sched_cpu_count();
            信.内存mb = (mem_get_total_bytes() / (1024 * 1024)) as u32;
            信.可用mb = (mem_get_free_bytes() / (1024 * 1024)) as u32;
            信.运行秒 = kapi_gettime_ms() / 1000;
        }
        let mut 分辨率: 文本<20> = 文本::空();
        写数(&mut 分辨率, 运行时::屏宽());
        分辨率.追加('×');
        写数(&mut 分辨率, 运行时::屏高());
        信.分辨率 = 分辨率;
        信
    }

    fn 关机(&mut self) {
        运行时::关机();
    }

    fn 重启(&mut self) {
        运行时::重启();
    }
}

// ============================================================================
// 应用壳
// ============================================================================

struct 壳 {
    应: 设置,
    宿: 设置宿主,
    上次秒: u64,
    上次快照: 设置快照,
    壁纸框: 壁纸框,
}

impl 应用接口 for 壳 {
    fn 调整(&mut self, 宽: u32, 高: u32) {
        self.应.调整(宽, 高);
        self.壁纸框.调整(宽, 高);
    }

    fn 事件(&mut self, 输入: &事件) {
        // 壁纸选择框打开时优先吃掉输入（Esc 是关对话框，不是退出应用）。
        if self.壁纸框.处理(输入) {
            return;
        }
        if let 事件::键盘 { 码: 27, 按下: true, .. } = *输入 {
            运行时::退出(0);
        }
        let 动 = self.应.事件(&mut self.宿, 输入);
        match 动 {
            动作::无 => {}
            动作::主题(深) => {
                self.宿.应用主题(深);
                // 2.0 桌面不读旧 dt 主题通道，必须同时写内核全局设置。
                运行时::设键(运行时::键主题, 深 as u32);
            }
            动作::选择壁纸 => self.壁纸框.打开(),
            动作::关机 => 运行时::关机(),
            动作::重启 => 运行时::重启(),
        }
    }

    fn 更新(&mut self) {
        // 系统信息一秒刷一次；每帧刷会把界面一直标脏，光标就没法走增量路径。
        let 秒 = unsafe { kapi_gettime_ms() / 1000 };
        if 秒 != self.上次秒 {
            self.上次秒 = 秒;
            self.应.刷新系统信息(&self.宿);
        }
        // 设置项真实下发：值变了才写内核全局区，桌面每帧读取并生效。
        let 快 = self.应.快照();
        if 快 != self.上次快照 {
            self.上次快照 = 快;
            运行时::设键(运行时::键音量, 快.音量);
            运行时::设键(运行时::键静音, 快.静音);
            运行时::设键(运行时::键亮度, 快.亮度);
            运行时::设键(运行时::键鼠标速度, 快.鼠标速度);
            运行时::设键(运行时::键键盘速度, 快.键盘速度);
            运行时::设键(运行时::键触控板, 快.触控板);
            运行时::设键(运行时::键强调色, 快.强调色);
        }
    }

    fn 需要重绘(&self) -> bool {
        self.应.需要重绘() || self.壁纸框.开
    }

    fn 绘制(&mut self, 画布: &mut dyn 画布) {
        self.应.绘制(画布);
        self.壁纸框.绘制(画布);
    }

    fn 光标增量(&mut self, 画布: &mut dyn 画布) -> bool {
        self.应.光标增量(画布)
    }
}

#[no_mangle]
pub extern "C" fn main(_argc: i32, _argv: *const *const u8) -> i32 {
    let mut 宿 = 设置宿主;
    let 应 = 设置::新建(&mut 宿);
    let mut 应用 = 壳 {
        应,
        宿,
        上次秒: 0,
        上次快照: 设置快照::空(),
        壁纸框: 壁纸框::新建(),
    };
    // `跑应用` 会自动认领桌面建好的窗口槽，走窗口模式；无槽才回退整屏。
    运行时::跑应用(&mut 应用)
}
