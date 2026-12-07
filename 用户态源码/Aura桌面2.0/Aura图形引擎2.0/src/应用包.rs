//! 应用包 —— `.aua` 绿色版应用的读取、清单与双击启动。
//!
//! AuraOS 的应用软件只有**一个文件**：`名字.aua`。它自带显示名/图标/主题色等
//! 描述信息，也自带可执行镜像，复制到任何目录都能直接双击运行 —— 没有安装
//! 步骤、没有注册表、没有外部依赖目录。对桌面来说，链路只有两段：
//!
//! ```text
//!   扫描目录 → 包::解析(文件字节) → 清单.登记(路径, 元数据) → 画图标
//!   双击图标 → 清单.双击(号, 启动器) → 宿主 run_aura_app(路径) → 应用跑起来
//! ```
//!
//! 包格式与 `pack_aura.sh` / 内核 `aura加载器.c` 同源（12 字节头）：
//!
//! ```text
//!   "AURA" | ver(u8) | meta_len(u32 LE) | 保留(3B) | 元数据(meta_len) | ELF64 镜像
//! ```
//!
//! 元数据是 `key=value`，行分隔符 `\n` 或 `;`。本层认识的键：
//!
//! * `name`    包名（也用于按名查找）
//! * `display` 显示名
//! * `icon`    图标号
//! * `color`   主题色，ARGB，如 `0xFFFFC94A`
//! * `version` 版本号
//!
//! 未知键一律原样保留，用 [`包::字段`] 按 key 取 —— 以后加键不用改本模块。
//!
//! `绿色版` 的三条语义在这里被固化：
//!
//! 1. **路径即身份**：清单只登记路径，不写系统注册表；重建清单 = 重新扫目录。
//! 2. **删除即卸载**：文件没了，清单项跟着没，不留残渣。
//! 3. **零分配**：清单/文本全是定长数组，容量满或路径过长都是可观测的返回值。
//!
//! 资源（图标位图、字体、声音）编进 ELF 的只读段随包携带，因此单文件真的自足。

// ============================================================================
// 常量
// ============================================================================

/// `.aua` 头长度：魔数(4) + 版本(1) + 元数据长度(4) + 保留(3)。
pub const 包头长度: usize = 12;

/// 包魔数，与 `pack_aura.sh` 写入的 `0x41 0x55 0x52 0x41` 一致。
pub const 魔数: [u8; 4] = *b"AURA";

/// 本层能解析的格式版本。
pub const 格式版本: u8 = 1;

/// 桌面一次最多收录多少个应用（定长清单）。
pub const 最大应用: usize = 64;

/// 单个应用路径的最大字节数（UTF-8，保留 1 字节 NUL）。
pub const 路径容量: usize = 160;

/// 包名最大字节数。
pub const 包名容量: usize = 32;

/// 显示名最大字节数（中文显示名 16 个汉字）。
pub const 显示名容量: usize = 48;

/// 版本号最大字节数。
pub const 版本容量: usize = 16;

// ============================================================================
// 定长文本
// ============================================================================

/// 定长 UTF-8 文本：写满即截断，且**只在字符边界截断**，不会写出半个汉字。
#[derive(Clone, Copy)]
pub struct 文本<const N: usize> {
    字节: [u8; N],
    长度: usize,
}

impl<const N: usize> 文本<N> {
    pub const fn 空() -> Self {
        Self { 字节: [0u8; N], 长度: 0 }
    }

    pub fn 从(源: &str) -> Self {
        let mut 文本 = Self::空();
        文本.设(源);
        文本
    }

    /// 写入文本。返回 `true` = 完整写入，`false` = 被截断。
    pub fn 设(&mut self, 源: &str) -> bool {
        let 源字节 = 源.as_bytes();
        let 上限 = N.saturating_sub(1);
        let mut 长 = 源字节.len().min(上限);
        // 截断点若落在多字节字符中间，回退到最近的字符边界。
        while 长 > 0 && core::str::from_utf8(&源字节[..长]).is_err() {
            长 -= 1;
        }
        self.字节[..长].copy_from_slice(&源字节[..长]);
        self.长度 = 长;
        长 == 源字节.len()
    }

    pub fn 取(&self) -> &str {
        // 只由 `设` 写入，故这里必定是合法 UTF-8；真出问题也只退化成空串。
        core::str::from_utf8(&self.字节[..self.长度]).unwrap_or("")
    }

    pub fn 为空(&self) -> bool {
        self.长度 == 0
    }

    pub fn 字节(&self) -> &[u8] {
        &self.字节[..self.长度]
    }

    /// 追加一个字符（重命名输入条用）。返回 `false` = 已满。
    pub fn 追加(&mut self, 字符: char) -> bool {
        let mut 缓冲 = [0u8; 4];
        let 编码 = 字符.encode_utf8(&mut 缓冲).as_bytes();
        if self.长度 + 编码.len() > N.saturating_sub(1) {
            return false;
        }
        let 止 = self.长度 + 编码.len();
        self.字节[self.长度..止].copy_from_slice(编码);
        self.长度 = 止;
        true
    }

    /// 追加一段文本。返回 `false` = 有字符没塞下（已按字截断）。
    pub fn 追加_str(&mut self, 源: &str) -> bool {
        let mut 完整 = true;
        for c in 源.chars() {
            if !self.追加(c) {
                完整 = false;
            }
        }
        完整
    }

    /// 删掉最后一个字符（按 UTF-8 字符边界，不会留下半个汉字）。
    pub fn 退格(&mut self) {
        while self.长度 > 0 {
            self.长度 -= 1;
            if self.字节[self.长度] & 0xC0 != 0x80 {
                break;
            }
        }
    }
}

impl<const N: usize> PartialEq for 文本<N> {
    fn eq(&self, 其他: &Self) -> bool {
        self.取() == 其他.取()
    }
}

impl<const N: usize> Eq for 文本<N> {}

impl<const N: usize> core::fmt::Debug for 文本<N> {
    fn fmt(&self, f: &mut core::fmt::Formatter<'_>) -> core::fmt::Result {
        f.write_str(self.取())
    }
}

// ============================================================================
// 包错误
// ============================================================================

/// 解析失败的原因。全部是"文件不对"，与运行环境无关。
#[derive(Clone, Copy, PartialEq, Eq, Debug)]
pub enum 包错误 {
    /// 连 12 字节头都不够。
    太短,
    /// 前 4 字节不是 `AURA`。
    魔数不符,
    /// 格式版本本层不认识。
    版本不支持(u8),
    /// `meta_len` 指到文件外面去了。
    元数据越界,
    /// 头之后没有 ELF 镜像。
    镜像缺失,
    /// 镜像不是 ELF64（`\x7fELF`）。
    镜像非ELF,
    /// 路径不以 `.aua` 结尾（只由 [`双击文件`] 产生：校验前先看扩展名）。
    扩展名不符,
}

// ============================================================================
// 元数据
// ============================================================================

/// 应用自带图标的规格：包尾最后 `宽 × 高 × 4` 字节是 B,G,R,A 像素。
///
/// 这是 `.aua` 自包含的一部分：图标随包走，桌面不认识任何具体应用名。
#[derive(Clone, Copy, PartialEq, Eq, Debug)]
pub struct 图标规格 {
    pub 宽: u32,
    pub 高: u32,
}

impl 图标规格 {
    /// 像素字节数；宽高相乘溢出（畸形元数据）返回 `None`。
    pub const fn 字节数(&self) -> Option<usize> {
        match (self.宽 as usize).checked_mul(self.高 as usize) {
            Some(n) => n.checked_mul(4),
            None => None,
        }
    }
}

/// 一份应用包的描述信息。全部定长，可随意拷贝。
#[derive(Clone, Copy, PartialEq, Eq, Debug)]
pub struct 元数据 {
    pub 包名: 文本<包名容量>,
    pub 显示名: 文本<显示名容量>,
    pub 版本: 文本<版本容量>,
    /// 旧式图标号；未声明 = `None`（桌面用默认图标）。
    pub 图标: Option<u32>,
    /// 包尾内嵌图标（`icon=宽,高`）；未声明 = `None`。
    pub 图标资源: Option<图标规格>,
    /// 主题色（ARGB）；未声明 = `None`（桌面用系统主题色）。
    pub 主题色: Option<u32>,
}

impl 元数据 {
    pub const fn 新建() -> Self {
        Self {
            包名: 文本::空(),
            显示名: 文本::空(),
            版本: 文本::空(),
            图标: None,
            图标资源: None,
            主题色: None,
        }
    }

    /// 显示名（空则以包名兜底）。
    pub fn 显示(&self) -> &str {
        if self.显示名.为空() {
            self.包名.取()
        } else {
            self.显示名.取()
        }
    }
}

/// 包内图标的借用视图（像素指向包字节，不拷贝）。
#[derive(Clone, Copy)]
pub struct 图标视图<'a> {
    /// `宽 × 高 × 4`，字节序 B,G,R,A。
    pub 像素: &'a [u8],
    pub 宽: u32,
    pub 高: u32,
}

// ============================================================================
// 包视图
// ============================================================================

/// 一个已经过校验的 `.aua` 包：元数据 + ELF 镜像切片。
///
/// 它是**借用视图**，不拥有字节；宿主把文件读进缓冲后解析，缓冲活多久它就活多久。
pub struct 包<'a> {
    元数据: 元数据,
    原文: &'a [u8],
    镜像: &'a [u8],
    全量: &'a [u8],
}

impl<'a> 包<'a> {
    /// 校验头部并切出元数据与 ELF 镜像。不做任何内存分配。
    pub fn 解析(字节: &'a [u8]) -> Result<Self, 包错误> {
        if 字节.len() < 包头长度 {
            return Err(包错误::太短);
        }
        if !字节.starts_with(&魔数) {
            return Err(包错误::魔数不符);
        }
        let 版本 = 字节[4];
        if 版本 != 格式版本 {
            return Err(包错误::版本不支持(版本));
        }
        let 元数据长 = u32::from_le_bytes([字节[5], 字节[6], 字节[7], 字节[8]]) as usize;
        let 元数据止 = match 包头长度.checked_add(元数据长) {
            Some(止) => 止,
            None => return Err(包错误::元数据越界),
        };
        if 元数据止 > 字节.len() {
            return Err(包错误::元数据越界);
        }
        let 镜像 = &字节[元数据止..];
        if 镜像.len() < 4 {
            return Err(包错误::镜像缺失);
        }
        if !镜像.starts_with(b"\x7fELF") {
            return Err(包错误::镜像非ELF);
        }
        let 原文 = &字节[包头长度..元数据止];
        let 图标字段 = 查字段(原文, "icon");
        let 元数据 = 元数据 {
            包名: 文本::从(查字段(原文, "name").unwrap_or("")),
            显示名: 文本::从(查字段(原文, "display").unwrap_or("")),
            版本: 文本::从(查字段(原文, "version").unwrap_or("")),
            // `icon=宽,高` = 包尾内嵌图标；`icon=数字` 是旧式图标号。
            图标: 图标字段.filter(|值| !值.contains(',')).and_then(解析数),
            图标资源: 图标字段.and_then(解析图标规格),
            主题色: 查字段(原文, "color").and_then(解析数),
        };
        Ok(Self { 元数据, 原文, 镜像, 全量: 字节 })
    }

    pub fn 元数据(&self) -> &元数据 {
        &self.元数据
    }

    /// 内嵌的 ELF64 镜像（从 `\x7fELF` 起，到文件末尾）。
    pub fn 镜像(&self) -> &'a [u8] {
        self.镜像
    }

    pub fn 镜像长度(&self) -> usize {
        self.镜像.len()
    }

    /// 取任意元数据键（`\n` / `;` 分隔的 `key=value`）。
    ///
    /// 这是给未来扩展留的口子：新增键（比如 `category=开发`）不需要改本模块。
    pub fn 字段(&self, 键: &str) -> Option<&'a str> {
        查字段(self.原文, 键)
    }

    /// 包尾内嵌图标（`icon=宽,高`）。未声明、尺寸溢出或长度越界都返回 `None`。
    ///
    /// 数据位置是通用规则：取包的最后 `宽×高×4` 字节，因此封包时无需回填偏移。
    pub fn 图标(&self) -> Option<图标视图<'a>> {
        let 规格 = self.元数据.图标资源?;
        let 长 = 规格.字节数()?;
        if 长 == 0 {
            return None;
        }
        let 元数据止 = 包头长度 + self.原文.len();
        if self.全量.len() < 元数据止 + 长 {
            return None;
        }
        let 起 = self.全量.len() - 长;
        if 起 < 元数据止 {
            return None;
        }
        Some(图标视图 {
            像素: &self.全量[起..],
            宽: 规格.宽,
            高: 规格.高,
        })
    }
}

/// 解析 `宽,高`；任何多余字符/缺项都算失败（旧式 `icon=数字` 返回 None）。
fn 解析图标规格(文本: &str) -> Option<图标规格> {
    let (宽, 高) = 文本.split_once(',')?;
    let 宽 = 解析数(宽)?;
    let 高 = 解析数(高)?;
    if 宽 == 0 || 高 == 0 {
        return None;
    }
    Some(图标规格 { 宽, 高 })
}

/// 在元数据原文里按键取值。键两侧的空白被忽略。
fn 查字段<'a>(原文: &'a [u8], 键: &str) -> Option<&'a str> {
    let 键 = 键.trim();
    if 键.is_empty() {
        return None;
    }
    let mut 起 = 0usize;
    while 起 < 原文.len() {
        let mut 止 = 起;
        while 止 < 原文.len() && 原文[止] != b'\n' && 原文[止] != b';' {
            止 += 1;
        }
        if let Ok(行) = core::str::from_utf8(&原文[起..止]) {
            if let Some(等号) = 行.find('=') {
                if 行[..等号].trim() == 键 {
                    return Some(行[等号 + 1..].trim());
                }
            }
        }
        起 = 止 + 1;
    }
    None
}

/// 解析十进制或 `0x` 前缀的十六进制无符号数；任何多余字符都算失败。
fn 解析数(文本: &str) -> Option<u32> {
    let 文本 = 文本.trim();
    let 字节 = 文本.as_bytes();
    let (基数, 起) = if 字节.len() > 2 && 字节[0] == b'0' && (字节[1] | 0x20) == b'x' {
        (16u64, 2usize)
    } else {
        (10u64, 0usize)
    };
    if 字节.len() <= 起 {
        return None;
    }
    let mut 值 = 0u64;
    for &c in &字节[起..] {
        let 位 = match c {
            b'0'..=b'9' => (c - b'0') as u64,
            b'a'..=b'f' => (c - b'a' + 10) as u64,
            b'A'..=b'F' => (c - b'A' + 10) as u64,
            _ => return None,
        };
        if 位 >= 基数 {
            return None;
        }
        值 = 值 * 基数 + 位;
        if 值 > u32::MAX as u64 {
            return None;
        }
    }
    Some(值 as u32)
}

/// 路径是不是一个 `.aua` 应用包（大小写不敏感）。
pub fn 是应用包路径(路径: &str) -> bool {
    let 字节 = 路径.as_bytes();
    let 长 = 字节.len();
    长 > 4
        && 字节[长 - 4] == b'.'
        && (字节[长 - 3] | 0x20) == b'a'
        && (字节[长 - 2] | 0x20) == b'u'
        && (字节[长 - 1] | 0x20) == b'a'
}

// ============================================================================
// 清单
// ============================================================================

/// 清单项没有自带图标（桌面退回"主题色块 + 首字"）。
pub const 无图标槽: u8 = 0xFF;

/// 清单里的一条：应用包在哪儿 + 它的描述信息。
#[derive(Clone, Copy, PartialEq, Eq, Debug)]
pub struct 清单项 {
    /// 包在 VFS 里的完整路径。**这就是应用的身份**，不是包名。
    pub 路径: 文本<路径容量>,
    pub 元数据: 元数据,
    /// 桌面图标池里的槽号；`无图标槽` = 该包没带图标。
    pub 图标槽: u8,
}

impl 清单项 {
    pub const fn 空() -> Self {
        Self { 路径: 文本::空(), 元数据: 元数据::新建(), 图标槽: 无图标槽 }
    }

    /// 给人看的名字：显示名 → 包名 → 文件名（去掉 `.aua`）。
    pub fn 显示名(&self) -> &str {
        let 显示 = self.元数据.显示();
        if !显示.is_empty() {
            return 显示;
        }
        let 路径 = self.路径.取();
        let 末段 = match 路径.rfind('/') {
            Some(位置) => &路径[位置 + 1..],
            None => 路径,
        };
        if 是应用包路径(末段) {
            &末段[..末段.len() - 4]
        } else {
            末段
        }
    }
}

/// 登记结果。
#[derive(Clone, Copy, PartialEq, Eq, Debug)]
pub enum 登记结果 {
    新增(u32),
    /// 同路径已存在，描述信息被刷新（文件被替换后重扫）。
    更新(u32),
    已满,
    路径过长,
}

impl 登记结果 {
    /// 拿到索引（新增/更新才有）。
    pub fn 号(&self) -> Option<u32> {
        match *self {
            登记结果::新增(号) | 登记结果::更新(号) => Some(号),
            _ => None,
        }
    }

    pub fn 成功(&self) -> bool {
        self.号().is_some()
    }
}

/// 桌面应用清单：定长、无分配、可整体重建。
///
/// 它**不是**安装表：只是一个索引缓存。文件删了，重扫一次就没了；
/// 想"卸载"直接删文件即可，符合绿色版语义。
#[derive(Clone)]
pub struct 应用清单 {
    项: [清单项; 最大应用],
    用量: usize,
}

impl 应用清单 {
    pub const fn 新建() -> Self {
        Self { 项: [清单项::空(); 最大应用], 用量: 0 }
    }

    pub fn 清空(&mut self) {
        self.用量 = 0;
    }

    pub fn 用量(&self) -> usize {
        self.用量
    }

    pub fn 已满(&self) -> bool {
        self.用量 >= 最大应用
    }

    pub fn 取(&self, 号: u32) -> Option<&清单项> {
        let 位置 = 号 as usize;
        if 位置 >= self.用量 {
            return None;
        }
        Some(&self.项[位置])
    }

    /// 记录某条清单项占用图标池的哪个槽（`无图标槽` = 清除）。
    pub fn 设图标槽(&mut self, 号: u32, 槽: u8) {
        let 位置 = 号 as usize;
        if 位置 < self.用量 {
            self.项[位置].图标槽 = 槽;
        }
    }

    /// 按包在 VFS 里的路径查找。
    pub fn 按路径(&self, 路径: &str) -> Option<u32> {
        for 位置 in 0..self.用量 {
            if self.项[位置].路径.取() == 路径 {
                return Some(位置 as u32);
            }
        }
        None
    }

    /// 按包名或显示名查找（同名时返回先登记的那个）。
    pub fn 按名称(&self, 名称: &str) -> Option<u32> {
        for 位置 in 0..self.用量 {
            let 项 = &self.项[位置];
            if 项.元数据.包名.取() == 名称
                || 项.元数据.显示名.取() == 名称
                || 项.显示名() == 名称
            {
                return Some(位置 as u32);
            }
        }
        None
    }

    /// 登记一个应用包（同路径覆盖描述信息，不新增槽位）。
    pub fn 登记(&mut self, 路径: &str, 元数据: &元数据) -> 登记结果 {
        let 位置 = if let Some(已有) = self.按路径(路径) {
            let 位置 = 已有 as usize;
            self.项[位置].元数据 = *元数据;
            return 登记结果::更新(已有);
        } else {
            if self.已满() {
                return 登记结果::已满;
            }
            self.用量
        };

        let mut 项 = 清单项::空();
        if !项.路径.设(路径) {
            // 路径被截断就意味着"双击启动的是另一个文件"，宁可拒绝。
            return 登记结果::路径过长;
        }
        项.元数据 = *元数据;
        self.项[位置] = 项;
        self.用量 += 1;
        登记结果::新增(位置 as u32)
    }

    /// 移除一条（文件被删除后调用）。后面的项整体前移。
    pub fn 移除(&mut self, 路径: &str) -> bool {
        let 位置 = match self.按路径(路径) {
            Some(号) => 号 as usize,
            None => return false,
        };
        let 末位 = self.用量 - 1;
        for 移 in 位置..末位 {
            // 先取值再赋值：直接 `self.项[移] = self.项[移 + 1]` 会同时可变/不可变借用。
            let 后继 = self.项[移 + 1];
            self.项[移] = 后继;
        }
        self.用量 = 末位;
        true
    }

    /// **双击**第 `号` 项：把路径交给宿主的启动器，由系统装载运行。
    ///
    /// 启动器就是宿主桥（例如 `run_aura_app` 的包装）。索引无效时返回 `None`
    /// 且不调用启动器 —— 桌面不会因为残留索引启动错文件。
    pub fn 双击<F>(&self, 号: u32, 启动: F) -> Option<i32>
    where
        F: FnOnce(&str) -> i32,
    {
        self.取(号).map(|项| 启动(项.路径.取()))
    }

    /// 按路径双击（桌面拖放/关联打开用）。
    pub fn 双击路径<F>(&self, 路径: &str, 启动: F) -> Option<i32>
    where
        F: FnOnce(&str) -> i32,
    {
        self.按路径(路径).and_then(|号| self.双击(号, 启动))
    }
}

impl Default for 应用清单 {
    fn default() -> Self {
        Self::新建()
    }
}

// ============================================================================
// 与宿主 / 文件系统对接的薄辅助
// ============================================================================

/// 宿主遍历目录时调用：`路径` 是 `.aua` 且文件字节能解析才登记。
///
/// 返回 `true` = 登记成功（新增或更新）。解析失败、非 `.aua`、清单已满
/// 都返回 `false` —— 一个坏包不会拖垮整次扫描。
pub fn 登记文件(清单: &mut 应用清单, 路径: &str, 字节: &[u8]) -> bool {
    if !是应用包路径(路径) {
        return false;
    }
    match 包::解析(字节) {
        Ok(视图) => 清单.登记(路径, 视图.元数据()).成功(),
        Err(_) => false,
    }
}

/// 打开/双击一个**任意来源**的 `.aua`（拖进窗口、从 U 盘点开）。
///
/// 先校验包格式再交给启动器：坏包不会进入装载流程，错误能明确报给用户。
/// 启动器只拿路径（由它自己从 VFS 读文件），避免两处各持一份镜像。
pub fn 双击文件<F>(路径: &str, 字节: &[u8], 启动: F) -> Result<i32, 包错误>
where
    F: FnOnce(&str) -> i32,
{
    if !是应用包路径(路径) {
        return Err(包错误::扩展名不符);
    }
    包::解析(字节)?;
    Ok(启动(路径))
}
