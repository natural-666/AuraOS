#ifndef TIME_RT_H
#define TIME_RT_H

#include <stdint.h>

/* 本地时区偏移(秒)。默认 UTC+8(北京时间) */
void time_set_zone_offset(int offset_sec);
int  time_get_zone_offset(void);

/* 初始化软件 wall-clock：启动时读一次 RTC，并记录 monotonic 时间基准。
   之后 time_get_now() 基于单调时钟累加，不再每次都读 RTC。
   这借鉴 通用 jiffies/xtime 机制。 */
void time_init_clock(void);

/* 读取 CMOS RTC，返回本地时间(已加时区偏移)。
   参数: ph/pm/ps 分别为时/分/秒(0-23 / 0-59 / 0-59)。
   返回 0 成功, -1 失败。 */
int time_get_now(int *ph, int *pm, int *ps);

/* 把时分秒格式化为 "HH:MM:SS"(含结尾 '\0', 长度 9)。
   调用方需提供至少 9 字节缓冲。 */
void time_format_hms(char *buf, int h, int m, int s);

/* 读取 CMOS 日历(年/月/日)。
   参数: py/pm/pd 分别为 年(如 2026)/月(1-12)/日(1-31)；可传 NULL 表示不取。
   返回 0 成功, -1 失败(调用方应保留上次值)。
   : 与 time_get_now() 一起构成"统一时间接口"——应用(任务栏/日历等)
   不要再自行访问 0x70/0x71 端口。 */
int time_get_date(int *py, int *pm, int *pd);

#endif /* TIME_RT_H */
