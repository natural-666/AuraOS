//! # Aura 桌面主程序 2.0
//!
//! 第 1 代 `dt/桌面.c`（3389 行）的 Rust 改造，原文件见 `../参考/桌面第一代.c`。
//!
//! 分层：`宿主`（唯一接缝）→ `状态` → `布局` → `桌面`（状态变节点树、事件变动作）。
//! 绘制全交 `aura-graphics-engine-2`：桌面只产出节点树，不碰帧缓冲、不持有 `GraphicsContext`。
//!
//! 宿主用法：`更新()` → `需要重绘()` → `绘制()`；输入走 `事件()`，返回的 `动作` 由宿主执行。
//!
//! 与第 1 代差异：元数据只在启动时扫一次（不再每帧 `hdun_read_meta`）、无全局静态游标；
//! 壁纸为静态 ARGB 数据（`壁纸数据.rs`，1920×1080，由工具生成）；搜索/日历/通知尚未移植。
//!
//! 约束：`no_std`、零动态分配、零 `unsafe`；容量定长，越界/池满以返回值暴露。

#![no_std]
#![deny(unsafe_code)]
#![allow(non_snake_case)]

/* 本文件注释规则：极简明了，只说明做什么，不做解释。 */

#[path = "宿主.rs"]
pub mod 宿主;
#[path = "状态.rs"]
pub mod 状态;
#[path = "布局.rs"]
pub mod 布局;
#[path = "桌面.rs"]
pub mod 桌面;

#[path = "壁纸数据.rs"]
mod 壁纸数据;

/// 图标池 / 壁纸池：全仓仅这两处允许 unsafe（定长 static 缓冲，避免大数组进栈）。
#[path = "图标池.rs"]
#[allow(unsafe_code)]
mod 图标池;
#[path = "壁纸池.rs"]
#[allow(unsafe_code)]
mod 壁纸池;

pub use 宿主::{宿主 as 宿主接口, 时刻};
pub use 状态::{主题, 桌面状态, 桌面项, 运行窗口项, 运行窗口最多};
pub use 桌面::动作;
