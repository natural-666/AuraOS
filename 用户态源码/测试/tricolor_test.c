/*
 * 三色圆（TRICOLOR）用户态行为测试驱动。
 * 直接 #include 整个 ☰（USERLAND_TEST 模式，ucontext 协程切换），
 * 平台钩子由 tricolor_platform.c 强定义覆盖（可控虚拟时钟 + 单核）。
 * 验证：红(HARD) > 绿(SOFT) > 蓝(FAIR) 仲裁优先级，以及共享 256 槽圆上的三手各自旋转。
 * 任务：硬实时×3 / 软实时×3 / 虚拟截止×3。
 */
#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <stdbool.h>
#include <stdatomic.h>
#include "☰.c"

extern uint64_t g_vclock;   /* 定义在 tricolor_platform.c */

/* ---- 测试任务定义 ---- */
enum { RED = 0, GREEN = 1, BLUE = 2 };
typedef struct {
    const char *name;
    int         color;      /* RED/GREEN/BLUE */
    uint32_t    tid;
    uint32_t    period_ticks;
} TaskArg;

#define NTASK 9
static TaskArg g_tasks[NTASK] = {
    /* 红：硬实时，周期 1/2/3 tick，wcet 远小于周期 */
    { "硬实时-H1", RED,   1, 1 },
    { "硬实时-H2", RED,   2, 2 },
    { "硬实时-H3", RED,   3, 3 },
    /* 绿：软实时，周期 2/3/4 tick */
    { "软实时-S1", GREEN, 4, 2 },
    { "软实时-S2", GREEN, 5, 3 },
    { "软实时-S3", GREEN, 6, 4 },
    /* 蓝：虚拟截止（FAIR），不同 pri → 不同权重；也按周期睡眠以便被蓝手反复摘取 */
    { "公平-F1",   BLUE,  7, 2 },  /* pri 8  → 高权重 */
    { "公平-F2",   BLUE,  8, 3 },  /* pri 16 → 中权重 */
    { "公平-F3",   BLUE,  9, 4 },  /* pri 24 → 低权重 */
};

static unsigned long g_exec[NTASK + 1];   /* 每个任务被调度的次数 */
static uint64_t      g_last_us[NTASK + 1]; /* 末次执行时刻 */
static unsigned long g_trace_cap = 60;     /* 前若干条轨迹打印上限 */
static unsigned long g_trace_cnt = 0;

static const char *color_tag(int c) {
    return c == RED ? "红" : (c == GREEN ? "绿" : "蓝");
}

static void task_entry(void *arg) {
    TaskArg *t = (TaskArg *)arg;
    for (;;) {
        g_exec[t->tid]++;
        g_last_us[t->tid] = g_vclock;
        if (g_trace_cnt < g_trace_cap) {
            g_trace_cnt++;
            printf("[+%5llu us] %s(%s) 第%lu次运行\n",
                   (unsigned long long)g_vclock, t->name, color_tag(t->color),
                   g_exec[t->tid]);
        }
        sched_sleep(t->period_ticks);   /* 用户态：swapcontext 切回调度器 */
    }
}

int main(void) {
    /* 启用三色圆：TRICOLOR | EDF(实时抢占判定) | TICKLESS */
    sched_init(1, 6, SCHED_FLAG_TRICOLOR | SCHED_FLAG_EDF | SCHED_FLAG_TICKLESS);
    sched_bootstrap_complete();

    /* 创建任务：默认 FAIR；HARD/SOFT 经 sched_rt_admit 声明策略+周期+wcet */
    for (int i = 0; i < NTASK; i++) {
        int pri = (g_tasks[i].color == RED)   ? 0
                : (g_tasks[i].color == GREEN) ? 4
                : (g_tasks[i].color == BLUE)   ? (8 + (i - 6) * 8)   /* 8/16/24 区分权重 */
                : 0;
        SchedResult ar = sched_add_task(g_tasks[i].tid, pri, task_entry, &g_tasks[i]);
        if (ar != SCHED_OK) fprintf(stderr, "[!] add_task 失败 tid=%u color=%d r=%d\n",
                                     g_tasks[i].tid, g_tasks[i].color, ar);
        if (g_tasks[i].color == RED) {
            /* wcet 取周期的一小部分，保证 Σwcet/period ≤ 0.9 */
            uint64_t period_us = (uint64_t)g_tasks[i].period_ticks * 1000ull;
            uint64_t wcet_us   = period_us / 5;
            SchedResult r = sched_rt_admit(g_tasks[i].tid, SCHED_POLICY_HARD, period_us, wcet_us);
            if (r != SCHED_OK) fprintf(stderr, "[!] HARD 准入失败 tid=%u r=%d\n", g_tasks[i].tid, r);
        } else if (g_tasks[i].color == GREEN) {
            uint64_t period_us = (uint64_t)g_tasks[i].period_ticks * 1000ull;
            uint64_t wcet_us   = period_us / 4;
            sched_rt_admit(g_tasks[i].tid, SCHED_POLICY_SOFT, period_us, wcet_us);
        }
    }

    /* 主循环：每步推进 250us 虚拟时间，调用一次 sched_run（一次上下文切换） */
    const uint64_t STEP_US = 250;
    const unsigned long LOOPS = 4000;   /* 模拟 1.0 秒 */
    for (unsigned long k = 0; k < LOOPS; k++) {
        g_vclock += STEP_US;
        sched_run();
    }

    /* 统计：红>绿>蓝 的仲裁应当体现在调度次数上 */
    printf("\n===== 三色圆调度统计（模拟 %llu us，共 %lu 步）=====\n",
           (unsigned long long)(STEP_US * LOOPS), LOOPS);
    unsigned long tot_red = 0, tot_green = 0, tot_blue = 0;
    for (int i = 0; i < NTASK; i++) {
        unsigned long e = g_exec[g_tasks[i].tid];
        printf("  %-12s [%s] 调度%4lu 次   末次@%llu us\n",
               g_tasks[i].name, color_tag(g_tasks[i].color), e,
               (unsigned long long)g_last_us[g_tasks[i].tid]);
        if (g_tasks[i].color == RED) tot_red += e;
        else if (g_tasks[i].color == GREEN) tot_green += e;
        else tot_blue += e;
    }
    printf("  -------------------------------------------\n");
    printf("  红(HARD)=%lu  绿(SOFT)=%lu  蓝(FAIR)=%lu\n", tot_red, tot_green, tot_blue);
    printf("  期望：红 ≥ 绿 ≥ 蓝（硬实时优先，公平类填充空闲）\n");

    /* 调度器内部三色圆诊断 */
    sched_stats_dump();
    return 0;
}
