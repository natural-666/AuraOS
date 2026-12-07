/* ============================================================================
 * 注释规则：二字词语，四字成语，五字短语，极简明了，只述所为，不作解释。
 * time_rt —— AuraOS 时间模块(独立编译链接)
 * 功能: 读取 CMOS RTC 实时时钟, 提供墙上时间(时/分/秒)与格式化。
 *        纯数据逻辑, 不含任何显示绘制(绘制由 fbcon 等调用方负责)。
 * ==========================================================================*/

#include "time_rt.h"

/* 前向声明：单调时间源(由内核平台层提供，HPET/TSC) */
extern uint64_t 平台_取微秒(void);

/* 端口 IO(独立内联, 不依赖其它模块) */
static inline uint8_t tio_inb(uint16_t port) {
    uint8_t v;
    __asm__ __volatile__("inb %1, %0" : "=a"(v) : "Nd"(port));
    return v;
}
static inline void tio_outb(uint16_t port, uint8_t val) {
    __asm__ __volatile__("outb %0, %1" :: "a"(val), "Nd"(port));
}

/* RTC 即本地墙上时钟：VirtualBox 默认 "Hardware Clock in UTC Time"=关、
   真机 BIOS 也把 RTC 设为本地时间，qemu(默认 UTC)只是少数场景。
   旧版写死 +8h 会让 VirtualBox/真机 顶栏偏 +8h。
   若需 UTC 环境(部分 qemu)显示本地时区，改这里或加 cmdline tz= 即可。 */
static int g_zone_offset = 0;

/* 软件 wall-clock 状态(软件时钟思想的简化版):
   boot_total_sec: 上次对齐时 RTC 读到的本地时间(已加时区)转换成的 0~86399 秒数
   boot_mono_us:  对齐时 平台_取微秒() 的单调时间基准
   initialized:   是否已初始化(未初始化时 time_get_now 回退到直接读 RTC)
   每隔 TIME_RESYNC_US 重新回读 RTC 对齐一次，吸收单调时钟的比例误差，
   避免"恒定多秒"无限累积。 */
static int      g_boot_total_sec = 0;
static uint64_t g_boot_mono_us   = 0;
static int      g_clock_initialized = 0;

/* 每 10 分钟用 RTC 重新对齐一次(吸收单调时钟比例误差/漂移) */
#define TIME_RESYNC_US (10ULL * 60 * 1000000)

void time_set_zone_offset(int offset_sec) { g_zone_offset = offset_sec; }
int  time_get_zone_offset(void)           { return g_zone_offset; }

/* BCD -> 十进制 */
static int bcd2bin(uint8_t b) {
    return (int)((b & 0x0F) + ((b >> 4) * 10));
}

/* 【RTC 数据格式】CMOS Status Register B(0x0B):
     bit2 DM  = 1 表示时/分/秒/日期寄存器是【二进制】而非 BCD；
     bit1 24/12 = 0 表示【12 小时制】，此时小时寄存器 bit7 是 PM 标志。
   旧实现无条件 bcd2bin()，在二进制模式或 12 小时制的固件上会把时间读成
   完全错误的值（例如 0x15 被当成 BCD 15 而不是二进制 21）。 */
#define RTC_REG_STATUS_B 0x0B
#define RTC_B_DM         (1u << 2)
#define RTC_B_2412       (1u << 1)

static uint8_t cmos_read(uint8_t reg);   /* 定义在本段之后，先给原型 */

static int rtc_bin_mode(void) { return (cmos_read(RTC_REG_STATUS_B) & RTC_B_DM) != 0; }
static int rtc_12h_mode(void) { return (cmos_read(RTC_REG_STATUS_B) & RTC_B_2412) == 0; }

/* 按当前数据模式解码一个寄存器值；mode12 时传入的字节含 PM 位，需先屏蔽 */
static int rtc_decode(uint8_t v, int bin_mode) {
    if (bin_mode) return (int)(v & 0x7F);
    return bcd2bin((uint8_t)(v & 0x7F));
}

/* 读取 CMOS RTC 寄存器(0x70 选地址, 0x71 读数) */
static uint8_t cmos_read(uint8_t reg) {
    tio_outb(0x70, reg);
    return tio_inb(0x71);
}

/* 读一次 RTC，返回本地秒数(已加时区)，范围 0~86399。
   修复"时间时对时不对(偶尔读到 0 点)":
   原实现直接连读时/分/秒三个寄存器 —— 若正好撞上 RTC 的更新周期(UIP=1),
   寄存器正在被刷新, 会读到"撕裂"的组合(实测 21:04 被读成 00:12, 而同一时刻
   日期却正常: 日期接口等了 UIP)。现补上: 等 UIP=0 + 连续两遍一致才采信。 */
/* 读一遍时/分/秒并统一做数据模式解码 + 12→24 小时换算 */
static void rtc_read_hms(uint8_t *ph, uint8_t *pm, uint8_t *ps,
                         int bin_mode, int mode12) {
    uint8_t raw_h = cmos_read(0x04);
    int h = rtc_decode(raw_h, bin_mode);        /* rtc_decode 屏蔽 bit7(PM) */
    if (mode12) {
        int pm = (raw_h & 0x80) != 0;
        if (pm && h < 12) h += 12;              /* 12:xx PM 保持 12，1~11 PM 加 12 */
        else if (!pm && h == 12) h = 0;         /* 12:xx AM → 00:xx */
    }
    *ph = (uint8_t)h;
    *pm = (uint8_t)rtc_decode(cmos_read(0x02), bin_mode);
    *ps = (uint8_t)rtc_decode(cmos_read(0x00), bin_mode);
}

static int cmos_read_local_sec(void)
{
    int bin_mode = rtc_bin_mode();
    int mode12   = rtc_12h_mode();
    uint8_t h = 0, m = 0, s = 0;
    for (int attempt = 0; attempt < 5; attempt++) {
        int g;
        for (g = 0; g < 20000; g++) {
            if (!(cmos_read(0x0A) & 0x80)) break;      /* 等更新周期结束 */
            __asm__ __volatile__("pause");
        }
        rtc_read_hms(&h, &m, &s, bin_mode, mode12);
        for (g = 0; g < 20000; g++) {
            if (!(cmos_read(0x0A) & 0x80)) break;
            __asm__ __volatile__("pause");
        }
        uint8_t h2, m2, s2;
        rtc_read_hms(&h2, &m2, &s2, bin_mode, mode12);
        if (h == h2 && m == m2 && s == s2) break;      /* 两遍一致 → 采信 */
    }
    int total = (int)h * 3600 + (int)m * 60 + (int)s + g_zone_offset;
    total %= 86400;
    if (total < 0) total += 86400;
    return total;
}

/* 初始化软件 wall-clock：启动时读一次 RTC，记录单调时间基准。
   之后 time_get_now() 用 monotonic 时间差累加，定期回读 RTC 对齐。 */
void time_init_clock(void)
{
    g_boot_total_sec = cmos_read_local_sec();
    g_boot_mono_us   = 平台_取微秒();
    g_clock_initialized = 1;
}

/* 读当前墙上时间(已加时区偏移)。
   T3: 简化方案——直接读 CMOS RTC 返回墙上时间, 不依赖 monotonic/Hpet 时钟,
   避免 HPET 周期计算错误 / TSC 跨核漂移 / monotonic 比例误差等导致的"时间跳变"
   或"累积偏快"问题。CMOS RTC 自身走 host 时间(通过 VBoxManage --rtc 或 BIOS
   默认), 速度天然准确。性能: 3 次端口 IO ≈ 数百 ns, 每秒被调 <10 次, 几乎无感。 */
int time_get_now(int *ph, int *pm, int *ps)
{
    int total = cmos_read_local_sec();

    *ph = total / 3600;
    *pm = (total / 60) % 60;
    *ps = total % 60;
    return 0;
}

/* 读取 CMOS 日历(年/月/日)。返回 0 成功, -1 读取失败。
   : 新增。此前内核统一时间接口只有 time_get_now()(时/分/秒),
   应用(如桌面任务栏)为了拿"日期"各自裸读 CMOS 端口(0x70/0x71) → 与内核
   两套实现, 实测结果不一致(任务栏读到 2 月 24 日)。按"统一接口"原则把日期
   并进来: 应用只调函数, 端口访问/BCD 换算只在内核实现一份。
   读法与 time_get_now() 同一套规则, 另加两道保险:
     ① 等 RTC 更新周期结束(UIP=0)再读;
     ② 连续两遍一致才采信(避免跨秒/跨日进位时读到半新半旧的组合)。 */
int time_get_date(int *py, int *pm, int *pd)
{
    int bin_mode = rtc_bin_mode();      /* 日历寄存器同样受 Status B 的 DM 位支配 */
    int d1 = 0, m1 = 0, y1 = 0;
    int ok = 0;
    for (int attempt = 0; attempt < 5 && !ok; attempt++) {
        int g;
        for (g = 0; g < 20000; g++) {
            if (!(cmos_read(0x0A) & 0x80)) break;      /* 等 UIP 清零 */
            __asm__ __volatile__("pause");
        }
        d1 = rtc_decode(cmos_read(0x07), bin_mode);
        m1 = rtc_decode(cmos_read(0x08), bin_mode);
        y1 = rtc_decode(cmos_read(0x09), bin_mode);
        for (g = 0; g < 20000; g++) {
            if (!(cmos_read(0x0A) & 0x80)) break;
            __asm__ __volatile__("pause");
        }
        int d2 = rtc_decode(cmos_read(0x07), bin_mode);
        int m2 = rtc_decode(cmos_read(0x08), bin_mode);
        int y2 = rtc_decode(cmos_read(0x09), bin_mode);
        if (d1 == d2 && m1 == m2 && y1 == y2) ok = 1;
    }
    if (!ok) return -1;
    if (d1 < 1 || d1 > 31 || m1 < 1 || m1 > 12) return -1;   /* 基本合法性 */
    /* 世纪: 寄存器 0x32(0/0xFF = 平台未实现), 否则按 2000 年基准 */
    {
        uint8_t cc = cmos_read(0x32);
        int cent = 0;
        if (cc != 0 && cc != 0xFF) {
            int c = rtc_decode(cc, bin_mode);
            if (c >= 19 && c <= 21) cent = c * 100;
        }
        y1 = cent ? cent + y1 : 2000 + y1;
    }
    if (py) *py = y1;
    if (pm) *pm = m1;
    if (pd) *pd = d1;
    return 0;
}

/* 格式化为 "HH:MM:SS" */
void time_format_hms(char *buf, int h, int m, int s)
{
    buf[0] = (char)('0' + (h / 10) % 10);
    buf[1] = (char)('0' + (h % 10));
    buf[2] = ':';
    buf[3] = (char)('0' + (m / 10) % 10);
    buf[4] = (char)('0' + (m % 10));
    buf[5] = ':';
    buf[6] = (char)('0' + (s / 10) % 10);
    buf[7] = (char)('0' + (s % 10));
    buf[8] = '\0';
}
