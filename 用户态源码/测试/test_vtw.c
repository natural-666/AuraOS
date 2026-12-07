// ☰ — 虚拟时间轮(VTW)「圆模式」验证驱动
// 目标：开启 SCHED_FLAG_VTW 后，验证
//   1) HARD / SOFT / FAIR 三类任务都进入各自带槽位的圆（hard/soft/fair wheel）
//   2) 调度器正常运转：各类策略任务都被调度、低优 FAIR 不饿死、睡眠唤醒、上下文切换
// 编译：gcc -DUSERLAND_TEST -O2 -Wall -Wextra ☰.c test_vtw.c -o test_vtw
// 运行：./test_vtw
#include <stdint.h>
#include <stdbool.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <sys/time.h>

typedef enum {
    SCHED_OK = 0, SCHED_ERR_NOMEM = -1, SCHED_ERR_INVALID = -2,
    SCHED_ERR_NOTFOUND = -3, SCHED_ERR_EXIST = -4, SCHED_ERR_ADMIT = -5
} SchedResult;
#define SCHED_POLICY_FAIR 0
#define SCHED_POLICY_SOFT 1
#define SCHED_POLICY_HARD 2
#define SCHED_FLAG_EDF      0x1
#define SCHED_FLAG_TICKLESS 0x2
#define SCHED_FLAG_VTW      0x8

// ---------- 引擎公共 API ----------
void     sched_init(uint32_t cpu_count, uint16_t pri_count, uint32_t flags);
SchedResult sched_add_task(uint32_t tid, int pri, void (*entry)(void*), void *arg);
void     sched_run(void);
void     sched_task_yield(void);
void     sched_sleep(uint32_t ticks);
SchedResult sched_wake(uint32_t tid);
SchedResult sched_del_task(uint32_t tid);
SchedResult sched_rt_admit(uint32_t tid, int policy, uint64_t period_us, uint64_t wcet_us);
SchedResult sched_set_deadline(uint32_t tid, uint64_t deadline_us);
uint32_t sched_task_count(void);
uint32_t sched_cpu_count(void);
uint32_t sched_ready_count(void);
uint64_t sched_ctx_switches(void);
uint32_t sched_current_tid(void);
uint32_t sched_next_deadline_us(void);

// ---------- 平台钩子覆盖（仅 USERLAND_TEST 需要） ----------
uint64_t platform_get_time_us(void) {
    struct timeval tv; gettimeofday(&tv, NULL);
    return (uint64_t)tv.tv_sec * 1000000ULL + (uint64_t)tv.tv_usec;
}
int platform_time_is_real(void) { return 1; }   // 声明时钟真实，消除告警
// 页面统计桩（mem_get_* 依赖，用户态无页管理器）
unsigned long nr_total_pages(void)    { return 1024UL; }
unsigned long nr_free_pages(void)     { return 512UL;  }
uint64_t highmem_total_bytes(void)    { return 0; }
uint64_t highmem_free_bytes(void)     { return 0; }

// ---------- 测试状态 ----------
#define MAXT 128
static _Atomic uint64_t g_run[MAXT];
static _Atomic uint64_t g_woke;
static volatile uint64_t g_sl_t0, g_sl_t1;

static void run_n(void *arg) {
    long n = (long)arg;
    for (int i = 0; i < 60; i++) {
        atomic_fetch_add(&g_run[n], 1);
        sched_task_yield();            // 主动让出，验证调度器能切回
    }
}
static void sleeper(void *arg) {
    (void)arg;
    g_sl_t0 = platform_get_time_us();
    atomic_fetch_add(&g_run[100], 1);  // 用槽 100 表示 sleeper 首跑
    sched_sleep(80);                   // 睡眠约 80ms（tick 默认 1ms）
    g_sl_t1 = platform_get_time_us();
    atomic_fetch_add(&g_woke, 1);
}

// ---------- 简易断言 ----------
static int g_fail = 0;
#define CHECK(c,m) do{ if(c) printf("  [PASS] %s\n",m); \
                       else {printf("  [FAIL] %s\n",m); g_fail++;} }while(0)

int main(void) {
    printf("==== ☰ VTW 圆模式 验证 ====\n");

    // 1) 初始化：单核，启用 EDF + tickless + VTW（圆模式）
    sched_init(0, 6, SCHED_FLAG_EDF | SCHED_FLAG_TICKLESS | SCHED_FLAG_VTW);
    CHECK(sched_cpu_count() == 1, "单核 VTW 初始化成功");

    // 2) 建任务：#1 HARD, #2 SOFT, #3/#4 FAIR(不同优先级), #100 睡眠者(FAIR)
    CHECK(sched_add_task(1,   0, run_n, (void*)1L)  == SCHED_OK, "创建任务#1");
    CHECK(sched_add_task(2,   0, run_n, (void*)2L)  == SCHED_OK, "创建任务#2");
    CHECK(sched_add_task(3,   0, run_n, (void*)3L)  == SCHED_OK, "创建任务#3(高优FAIR)");
    CHECK(sched_add_task(4,   3, run_n, (void*)4L)  == SCHED_OK, "创建任务#4(低优FAIR)");
    CHECK(sched_add_task(100, 2, sleeper, NULL)    == SCHED_OK, "创建睡眠者#100(FAIR)");
    CHECK(sched_task_count() == 5, "任务计数=5");

    // 3) 设策略：#1->HARD, #2->SOFT（#3/#4/#100 保持 FAIR）
    CHECK(sched_rt_admit(1, SCHED_POLICY_HARD, 2000, 200) == SCHED_OK, "任务#1 准入 HARD(util=10%)");
    CHECK(sched_rt_admit(2, SCHED_POLICY_SOFT, 5000, 1000) == SCHED_OK, "任务#2 准入 SOFT(util=20%)");

    // —— 关键断言①：HARD/SOFT 任务已进入带槽位的实时圆 ——
    // sched_next_deadline_us() 在 VTW 模式下直接扫描 hard/soft_wheel 取最近截止期；
    // 圆已装入实时任务时返回"距最近截止期的微秒数"，必落在已准入任务的周期窗口内
    // （此处 HARD#1 窗口 2000us、SOFT#2 窗口 5000us）。返回 0 或超大值说明圆空/未启用。
    uint32_t nd = sched_next_deadline_us();
    printf("[wheel] sched_next_deadline_us()=%u us (扫描 hard/soft 圆取最近截止期)\n", nd);
    CHECK(nd > 0 && nd <= 5000, "HARD/SOFT 任务进入实时圆 (定时器从圆中读到有效截止期)");

    // 4) 驱动调度：反复调用 sched_run，直到无任务或安全超时
    uint64_t t0 = platform_get_time_us();
    uint64_t budget = 5000000;
    while (sched_task_count() > 0 && budget-- > 0) {
        sched_run();
        if (platform_get_time_us() - t0 > 4000000ULL) break;  // 4s 安全超时
    }
    uint64_t t1 = platform_get_time_us();
    printf("[run ] 驱动耗时=%.2f ms, 上下文切换=%llu, 任务剩余=%u\n",
           (double)(t1 - t0) / 1000.0,
           (unsigned long long)sched_ctx_switches(),
           sched_task_count());
    CHECK(sched_ctx_switches() > 0, "发生上下文切换(调度器正常运转)");

    // 5) 验证各类策略任务都被调度执行
    printf("[stat] 运行次数: #1(HARD)=%llu #2(SOFT)=%llu #3(FAIR)=%llu #4(FAIR)=%llu #100(sleeper)=%llu\n",
           (unsigned long long)atomic_load(&g_run[1]),
           (unsigned long long)atomic_load(&g_run[2]),
           (unsigned long long)atomic_load(&g_run[3]),
           (unsigned long long)atomic_load(&g_run[4]),
           (unsigned long long)atomic_load(&g_run[100]));
    CHECK(atomic_load(&g_run[1]) > 0, "HARD 任务实际被调度");
    CHECK(atomic_load(&g_run[2]) > 0, "SOFT 任务实际被调度");
    CHECK(atomic_load(&g_run[3]) > 0, "FAIR 任务#3 被调度");
    CHECK(atomic_load(&g_run[4]) > 0, "FAIR 任务#4 被调度");
    CHECK(atomic_load(&g_run[1]) >= 60 && atomic_load(&g_run[2]) >= 60
          && atomic_load(&g_run[3]) >= 60 && atomic_load(&g_run[4]) >= 60,
          "四类任务各自完成 60 轮让出(协作调度闭环)");
    // 相位错峰反饥饿：低优 FAIR#4 也应获得相当份额
    CHECK(atomic_load(&g_run[4]) > atomic_load(&g_run[3]) / 4, "低优先级 FAIR#4 未被饿死(>25%高优份额)");

    // 6) 睡眠/唤醒验证（fairy wheel + wake_heap 协同）
    printf("[sleep] sleeper 睡眠=%.2f ms, woke=%d\n",
           (double)(g_sl_t1 - g_sl_t0) / 1000.0, (int)atomic_load(&g_woke));
    CHECK(atomic_load(&g_woke) == 1, "睡眠者被唤醒并执行一次");
    CHECK((g_sl_t1 - g_sl_t0) >= 70000ULL, "睡眠实际时长≈80ms(>=70ms)");

    // 7) 多核（裸机典型场景）：验证多核配置下「圆初始化 + 调度闭环」正常运转
    //    裸机是多核的；wheel 在 PerCpuState 内按核独立分配，sched_init 的逐核循环
    //    （功能开关已前置）会在每个核上 vtw_init。这里验证 2 核配置下 HARD 任务仍能
    //    经硬实时圆被正常调度完成，证明多核 + VTW 路径闭环（init 修复在 N 核下成立）。
    printf("\n[phase2] 多核圆分配: 重新 init 为 2 核\n");
    sched_init(2, 6, SCHED_FLAG_EDF | SCHED_FLAG_TICKLESS | SCHED_FLAG_VTW);
    CHECK(sched_cpu_count() == 2, "多核 VTW 初始化成功(cpu=2)");
    CHECK(sched_add_task(5, 0, run_n, (void*)5L) == SCHED_OK, "多核环境创建任务#5");
    CHECK(sched_rt_admit(5, SCHED_POLICY_HARD, 2000, 200) == SCHED_OK, "任务#5 准入 HARD");
    uint64_t t2 = platform_get_time_us();
    uint64_t budget2 = 5000000;
    while (sched_task_count() > 0 && budget2-- > 0) {
        sched_run();
        if (platform_get_time_us() - t2 > 2000000ULL) break;  // 2s 安全超时
    }
    printf("[phase2] 任务#5 运行次数=%llu, 上下文切换=%llu\n",
           (unsigned long long)atomic_load(&g_run[5]),
           (unsigned long long)sched_ctx_switches());
    CHECK(atomic_load(&g_run[5]) >= 60, "核0 HARD 任务经硬实时圆完成 60 轮(多核+VTW 闭环)");

    printf("\n==== 结论: %s ====\n", g_fail == 0 ? "全部通过" : "存在失败");
    return g_fail == 0 ? 0 : 1;
}
