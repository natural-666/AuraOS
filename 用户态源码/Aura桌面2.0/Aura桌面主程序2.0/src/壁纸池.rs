//! 运行时壁纸池 —— 设置应用切换壁纸时桌面用的共享像素缓冲。
//!
//! 编译期那张壁纸（`壁纸数据.rs`）保持不动；这里放的是"设置里选了另一张"
//! 之后要显示的内容。四种内置配色是程序化生成的，不占镜像体积；外部
//! `.bgra` 文件按 B,G,R,A 逐像素转成 ARGB u32。缓冲是静态的（不进栈），
//! 传给 `引擎::设背景位图` 后一直有效。

pub const 宽: u32 = 960;
pub const 高: u32 = 540;
const 像素数: usize = (宽 * 高) as usize;

static mut 缓冲: [u32; 像素数] = [0u32; 像素数];
static mut 当前宽: u32 = 0;
static mut 当前高: u32 = 0;

/// 四套内置渐变（起色 → 止色，均为 r,g,b）。
const 配色: [(u32, u32, u32, u32, u32, u32); 4] = [
    (22, 12, 48, 92, 28, 74),    // 暮紫
    (8, 26, 52, 18, 76, 112),    // 深海
    (14, 40, 34, 32, 92, 66),    // 松林
    (58, 20, 28, 128, 48, 40),   // 赤霞
];

const fn ARGB(r: u32, g: u32, b: u32) -> u32 {
    0xFF00_0000u32 | (r << 16) | (g << 8) | b
}

/// 生成第 `编号` 张内置壁纸，返回可直接交引擎的静态切片。
pub fn 生成(编号: u32) -> (&'static [u32], u32, u32) {
    let i = (编号 as usize) % 配色.len();
    let (r0, g0, b0, r1, g1, b1) = 配色[i];
    let 出 = unsafe { &mut *core::ptr::addr_of_mut!(缓冲) };
    let mut y = 0u32;
    while y < 高 {
        let mut x = 0u32;
        while x < 宽 {
            // 纵向渐变 + 中心一处柔光，纯整数，避免 libm。
            let t = y * 256 / 高;
            let dx = (x as i32 - 宽 as i32 / 2).abs();
            let dy = (y as i32 - 高 as i32 / 2).abs();
            let 光 = (255i32 - (dx + dy) / 6).max(0) as u32 / 12;
            let r = (r0 + (r1 - r0) * t / 256 + 光).min(255);
            let g = (g0 + (g1 - g0) * t / 256 + 光).min(255);
            let b = (b0 + (b1 - b0) * t / 256 + 光).min(255);
            出[(y * 宽 + x) as usize] = ARGB(r, g, b);
            x += 1;
        }
        y += 1;
    }
    unsafe {
        当前宽 = 宽;
        当前高 = 高;
        (&*core::ptr::addr_of!(缓冲), 宽, 高)
    }
}

/// 从外部 `.bgra` 文件读入。尺寸由文件长度推断（约定 960×540 或 320×180）。
pub fn 读入(
    源宽: u32,
    源高: u32,
    读: impl FnOnce(&mut [u8]) -> usize,
) -> Option<(&'static [u32], u32, u32)> {
    let n = (源宽 as usize).checked_mul(源高 as usize)?;
    if n == 0 || n > 像素数 {
        return None;
    }
    // 借同一块静态缓冲的低 4n 字节当字节视图，读完再逐像素转成 u32。
    // 从后往前写 u32 会覆盖尚未读的字节，故先读字节，再从末尾往前转。
    let 基 = core::ptr::addr_of_mut!(缓冲) as *mut u8;
    let 需 = n * 4;
    let 字节视图 = unsafe { core::slice::from_raw_parts_mut(基, 需) };
    if 读(字节视图) != 需 {
        return None;
    }
    let 出 = unsafe { &mut *core::ptr::addr_of_mut!(缓冲) };
    let mut k = n;
    while k > 0 {
        k -= 1;
        let o = k * 4;
        // SAFETY: o < 4n < 4*像素数，且从后往前，写 u32 不会覆盖还没读的字节。
        let (b, g, r, a) = unsafe {
            (
                *基.add(o) as u32,
                *基.add(o + 1) as u32,
                *基.add(o + 2) as u32,
                *基.add(o + 3) as u32,
            )
        };
        出[k] = (a << 24) | (r << 16) | (g << 8) | b;
    }
    unsafe {
        当前宽 = 源宽;
        当前高 = 源高;
        Some((&*core::ptr::addr_of!(缓冲), 源宽, 源高))
    }
}

/// 当前壁纸缓冲（切换后引擎会一直持有这个引用）。
pub fn 像素() -> &'static [u32] {
    unsafe {
        let n = (当前宽 * 当前高) as usize;
        if n == 0 {
            return &[];
        }
        core::slice::from_raw_parts(core::ptr::addr_of!(缓冲) as *const u32, n)
    }
}
