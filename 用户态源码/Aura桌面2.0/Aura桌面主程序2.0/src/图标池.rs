//! 桌面图标池：把 `.aua` **自带的** 图标像素拷进来。
//!
//! 图标是应用的自包含资源：封包时 `pack_aura.sh` 把 BGRA 像素追加到包尾，
//! 元数据写 `icon=宽,高`。桌面/窗口管理器只按这条通用规则读包，
//! 不认识任何具体应用名 —— 应用只要符合格式，图标和双击启动都自动生效。
//!
//! 池是定长静态缓冲（288KB 不进栈）；槽位在每次扫描桌面目录时重新分配。

pub const 槽数: usize = 8;
/// 单槽边长上限（像素）。包里的图标超过这个值就跳过，不额外开缩放缓冲。
pub const 边长上限: u32 = 96;
pub const 每槽字节: usize = (边长上限 * 边长上限 * 4) as usize;

static mut 池: [[u8; 每槽字节]; 槽数] = [[0u8; 每槽字节]; 槽数];
static mut 规格: [(u32, u32); 槽数] = [(0, 0); 槽数];
static mut 用量: usize = 0;

/// 扫描开始：槽位重新分配（像素不必擦，写入时覆盖）。
pub fn 重置() {
    // SAFETY: 单线程桌面主循环，调用点不在任何 `取` 的借用期内。
    unsafe {
        用量 = 0;
    }
}

/// 申请一个槽并读入图标像素：`读取` 必须刚好填满 `宽×高×4` 字节。
///
/// 返回槽号；尺寸超限、池满、读取字节数不符都返回 `None`（应用退回色块+首字）。
pub fn 读入(宽: u32, 高: u32, 读取: impl FnOnce(&mut [u8]) -> usize) -> Option<u8> {
    if 宽 == 0 || 高 == 0 || 宽 > 边长上限 || 高 > 边长上限 {
        return None;
    }
    let 需 = (宽 as usize) * (高 as usize) * 4;
    // SAFETY: 槽号由 `用量` 单调分配，同一时刻只有一个可变借用。
    let 槽 = unsafe { 用量 };
    if 槽 >= 槽数 {
        return None;
    }
    // SAFETY: 同上，槽位未被其它借用持有。
    let 缓冲 = unsafe { &mut *core::ptr::addr_of_mut!(池[槽]) };
    if 读取(&mut 缓冲[..需]) != 需 {
        return None;
    }
    // SAFETY: 写完后才发布槽位，读者只会看到完整的一槽。
    unsafe {
        规格[槽] = (宽, 高);
        用量 = 槽 + 1;
    }
    Some(槽 as u8)
}

/// 取某槽图标：返回 (像素 `宽×高×4`, 宽, 高)，字节序 B,G,R,A。
pub fn 取(槽: u8) -> Option<(&'static [u8], u32, u32)> {
    let 槽 = 槽 as usize;
    // SAFETY: 只读已发布的槽位；像素写入后不再改动。
    unsafe {
        if 槽 >= 用量 {
            return None;
        }
        let (宽, 高) = 规格[槽];
        let 长 = (宽 as usize) * (高 as usize) * 4;
        Some((&(&*core::ptr::addr_of!(池[槽]))[..长], 宽, 高))
    }
}
