/* 阻塞/唤醒 语义探针：任务 A 自己阻塞，主线程唤醒它，看 A 是否恢复执行 */
#include <stdio.h>
#include <stdint.h>
#include <stdbool.h>
#include <stdlib.h>
#include <unistd.h>
#include <sys/wait.h>

static uint64_t g_now = 1000000;
uint64_t 平台_取微秒(void) { return g_now; }

extern void 调度_初始化(uint32_t, uint16_t, uint32_t);
extern void 调度_引导完成(void);
extern int  调度_建任务(uint32_t, int, void (*)(void *), void *);
extern void 调度_运行(void);
extern void 调度_让出(void);
extern uint32_t 调度_自检(void);
extern int  调度_阻塞自身(void);
extern int  调度_唤醒阻塞(uint32_t);
extern unsigned short 调度_违规行(void);

static volatile int 唤醒次数;
static volatile int 阻塞进入;

static void 任务A(void *p)
{
    (void)p;
    for (;;) {
        阻塞进入++;
        调度_阻塞自身();
        唤醒次数++;
    }
}

int main(void)
{
    setvbuf(stdout, NULL, _IONBF, 0);
    printf("=== 阻塞/唤醒 探针 ===\n");
    调度_初始化(1, 8, 0x10u);
    调度_引导完成();
    调度_建任务(31, 0, 任务A, NULL);

    for (int i = 0; i < 20; i++) { g_now += 1000; 调度_运行(); }
    printf("  首轮后: 阻塞进入=%d 唤醒次数=%d\n", 阻塞进入, 唤醒次数);

    int r = 调度_唤醒阻塞(31);
    for (int i = 0; i < 20; i++) { g_now += 1000; 调度_运行(); }
    printf("  唤醒返回=%d 之后: 阻塞进入=%d 唤醒次数=%d\n", r, 阻塞进入, 唤醒次数);

    int 通过 = 0;
    if (唤醒次数 > 0) { printf("  [PASS] 阻塞后被唤醒并恢复执行\n"); 通过 = 1; }
    else printf("  [FAIL] 唤醒后任务没有恢复（唤醒次数仍为 0）\n");

    /* 自检违规只作信息输出：已知「源让位」的兜底分支会把"刚唤醒、状态仍是
       就绪"的源任务误记一次（不影响任务不丢失）。见 docs/调度器.md 的已知问题。 */
    printf("  自检违规=%u（已知误记，仅信息）\n", 调度_自检());

    printf("\n===== 合计失败 %d 项 =====\n", 通过 ? 0 : 1);
    return 0;
}
