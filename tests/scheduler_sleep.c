/* scheduler_sleep.c —— 定时睡眠路径探针
 *
 * 背景：内核里终端应用进入 ring3 后不再产出任何输出，串口日志显示
 *   [调度统计] 进入=3437 挡回=0 选中=7
 * 即调度器进了几千次，却只选中过 7 次任务 —— 说明就绪集合空了、且再没恢复。
 *
 * 现有 smoke 测试只覆盖「阻塞自身 / 唤醒阻塞」，那条路是好的。
 * 本探针专门覆盖【定时睡眠】：任务 调度_睡眠(N) 后，时间推进到醒点，
 * 看它是否被放回就绪集合并真正恢复执行。
 *
 * 与内核的差异（诚实标注）：
 *   · 用 swapcontext 模拟上下文切换，不是真的 CPU 切换
 *   · 时间由 g_now 手动推进，不是真的时钟中断
 *   · 平台_发核间 不会被调用（USERLAND_TEST 下 weak 空实现），
 *     所以本探针能证明"唤醒入队"正确，但不能证明"IPI 催派"生效。
 */
#include <stdio.h>
#include <stdint.h>
#include <stdbool.h>
#include <stdlib.h>
#include <unistd.h>

static uint64_t g_now = 1000000;
uint64_t 平台_取微秒(void) { return g_now; }

extern void 调度_初始化(uint32_t, uint16_t, uint32_t);
extern void 调度_引导完成(void);
extern int  调度_建任务(uint32_t, int, void (*)(void *), void *);
extern void 调度_运行(void);
extern void 调度_睡眠(uint32_t);
extern uint32_t 调度_自检(void);
extern void 调度_睡眠统计(uint32_t *插, uint32_t *插败, uint32_t *弹,
                           uint32_t *丢, uint32_t *成, uint32_t *cas败);
extern void 调度_唤醒统计(uint32_t *, uint32_t *, uint32_t *);
extern unsigned short 调度_违规行(void);

static volatile int 睡前进;
static volatile int 睡后醒;
static volatile uint32_t 自检快照;

static void 任务A(void *p)
{
    (void)p;
    for (;;) {
        睡前进++;
        /* 睡 100 拍 = 100ms（USERLAND_TEST 下 拍间隔 取默认 1000us） */
        调度_睡眠(100);
        睡后醒++;
    }
}

int main(void)
{
    setvbuf(stdout, NULL, _IONBF, 0);
    printf("=== 定时睡眠路径探针 ===\n");

    调度_初始化(1, 8, 0x10u);
    调度_引导完成();
    调度_建任务(41, 0, 任务A, NULL);

    /* 第一轮：让它睡下去 */
    for (int i = 0; i < 10; i++) { g_now += 1000; 调度_运行(); }
    printf("  入睡后: 睡前进=%d 睡后醒=%d\n", 睡前进, 睡后醒);

    /* 推进到醒点之后，再跑若干轮 */
    g_now += 200000;             /* +200ms，远超 100ms 醒点 */
    for (int i = 0; i < 50; i++) { g_now += 1000; 调度_运行(); }

    uint32_t 插 = 0, 插败 = 0, 弹出 = 0, 丢弃 = 0, 成功 = 0, cas败 = 0;
    调度_睡眠统计(&插, &插败, &弹出, &丢弃, &成功, &cas败);
    uint32_t 唤醒成功 = 0, 唤醒挂起 = 0, 唤醒失败 = 0;
    调度_唤醒统计(&唤醒成功, &唤醒挂起, &唤醒失败);

    printf("  睡眠统计: 插入=%u 插入失败=%u 弹出=%u 丢弃=%u 唤醒成功=%u CAS失败=%u\n",
           插, 插败, 弹出, 丢弃, 成功, cas败);
    printf("  唤醒统计: 成功=%u 挂起=%u 失败=%u\n",
           唤醒成功, 唤醒挂起, 唤醒失败);
    printf("  醒点之后: 睡前进=%d 睡后醒=%d\n", 睡前进, 睡后醒);

    自检快照 = 调度_自检();
    printf("  自检违规=%u 首条违规行=%u\n", 自检快照, 调度_违规行());

    int 失败 = 0;
    if (插 == 0) {
        printf("  [FAIL] 睡眠根本没有插入唤醒堆\n"); 失败++;
    } else {
        printf("  [PASS] 睡眠已插入唤醒堆\n");
    }
    if (弹出 == 0) {
        printf("  [FAIL] 到期后没有从唤醒堆弹出\n"); 失败++;
    } else {
        printf("  [PASS] 到期后已从唤醒堆弹出\n");
    }
    if (睡后醒 == 0) {
        printf("  [FAIL] 唤醒后任务没有恢复执行（这就是内核里的症状）\n"); 失败++;
    } else {
        printf("  [PASS] 唤醒后任务恢复执行\n");
    }

    printf("\n===== 合计失败 %d 项 =====\n", 失败);
    return 失败 ? 1 : 0;
}
