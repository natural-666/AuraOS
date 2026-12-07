/*
 * 三色圆测试的平台钩子强定义（与 tricolor_test.c 分文件链接，覆盖调度器的弱符号）。
 * 提供：可控虚拟时钟 + 单核 + 中断无操作。
 */
#include <stdint.h>
#include <stdbool.h>

/* 可控虚拟时钟：由主循环推进 */
uint64_t g_vclock = 0;

uint64_t platform_get_time_us(void) { return g_vclock; }
uint32_t platform_current_cpu(void) { return 0; }

/* 中断屏蔽：用户态无中断语义，置空（返回 0 而非未初始化） */
uint32_t platform_irq_save(void) { return 0; }
void    platform_irq_restore(uint32_t s) { (void)s; }

/* 内存统计 extern 桩（用户态测试无需真实页表） */
unsigned long nr_total_pages(void)   { return 0; }
unsigned long nr_free_pages(void)    { return 0; }
unsigned long highmem_total_bytes(void) { return 0; }
unsigned long highmem_free_bytes(void)  { return 0; }
