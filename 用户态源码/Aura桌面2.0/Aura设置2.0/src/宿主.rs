//! 宿主接口 —— 设置的持久化、主题生效与系统信息。
//!
//! 第 1 代把 `disk_is_mounted / disk_write_file / desktop_set_theme / g_boot_info`
//! 全部直接 `extern`，还自己复制了一份 `StBootInfo`。2.0 只认下面这个 trait：
//! 换文件系统、换显示协议、换主题通道，都不用动设置逻辑。

use aura_graphics_engine_2::文本;

/// 配置文件一次最多读 1023 字节。
pub const 配置容量: usize = 1024;

/// "关于本机"需要的信息。
#[derive(Clone, Copy, PartialEq, Eq, Debug)]
pub struct 系统信息 {
    pub 版本: 文本<24>,
    pub 处理器: 文本<48>,
    pub 厂商: 文本<20>,
    pub 核心数: u32,
    pub 内存mb: u32,
    pub 可用mb: u32,
    pub 分辨率: 文本<20>,
    pub 运行秒: u64,
}

impl 系统信息 {
    pub const fn 空() -> Self {
        Self {
            版本: 文本::空(),
            处理器: 文本::空(),
            厂商: 文本::空(),
            核心数: 0,
            内存mb: 0,
            可用mb: 0,
            分辨率: 文本::空(),
            运行秒: 0,
        }
    }
}

/// 设置应用需要的全部环境能力。
pub trait 宿主 {
    /// 读设置文件（空文本 = 没有配置文件）。
    fn 读配置(&mut self) -> 文本<配置容量>;

    /// 写设置文件。返回 `false` = 写入失败（磁盘只读/未挂载）。
    fn 写配置(&mut self, 内容: &str) -> bool;

    /// 主题真实生效（第 1 代 `desktop_set_theme`）。
    fn 应用主题(&mut self, 深色: bool);

    /// 系统信息（第 1 代 `g_boot_info`）。
    fn 系统信息(&self) -> 系统信息;

    /// 打开壁纸选择器（可选，第 1 代的 `wb_open`）。
    fn 选择壁纸(&mut self) {}

    fn 关机(&mut self) {}

    fn 重启(&mut self) {}
}
