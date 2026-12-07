//! 宿主接口 —— 文件管理器只需要两件事：有哪些盘、某个目录里有什么。
//!
//! 第 1 代直接 `extern disk_enum / disk_get_count / sys_listdir`，靠 `void *arg`
//! 把手写状态传进 C 回调。2.0 用 `&mut dyn FnMut`，路径和条目都由宿主翻译，
//! 应用不认 VFS 的 ABI。

use aura_graphics_engine_2::文本;

/// 条目名/卷名最大字节数。
pub const 名称容量: usize = 96;
/// 完整路径最大字节数。
pub const 路径容量: usize = 256;

/// 一块磁盘。`编号` 由宿主给出（1 基），用于拼 VFS 路径 `"N:/"`。
#[derive(Clone, Copy, PartialEq, Eq, Debug)]
pub struct 磁盘信息 {
    pub 编号: u32,
    pub 卷名: 文本<名称容量>,
    pub 标号: 文本<名称容量>,
    pub 总字节: u64,
    pub 空闲字节: u64,
}

impl 磁盘信息 {
    pub const fn 空() -> Self {
        Self {
            编号: 0,
            卷名: 文本::空(),
            标号: 文本::空(),
            总字节: 0,
            空闲字节: 0,
        }
    }
}

pub trait 宿主 {
    /// 磁盘数量。
    fn 磁盘数(&self) -> usize;

    /// 第 `序` 块磁盘。
    fn 磁盘(&self, 序: usize) -> Option<磁盘信息>;

    /// 列举目录。回调参数：(名字, 是否目录)。宿主负责跳过 `.`/`..`，
    /// 应用也会再过滤一次（防御坏宿主）。
    fn 列举(&self, 路径: &str, 回调: &mut dyn FnMut(&str, bool));
}
