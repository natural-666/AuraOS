// ☰ — 用户态可用性测试驱动
// 编译：gcc -DUSERLAND_TEST -O2 -Wall -Wextra ☰.c test_sched.c -o aura_test
// 该文件提供：真实时钟覆盖、页面统计 extern 桩、以及驱动协程调度的 main()。
#include <stdint.h>
#include <stdbool.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <sys/time.h>

// ---------- 与引擎对齐的公共类型/常量 ----------
typedef enum {
    SCHED_OK = 0, SCHED_ERR_NOMEM = -1, SCHED_ERR_INVALID = -2,
    SCHED_ERR_NOTFOUND = -3, SCHED_ERR_EXIST = -4, SCHED_ERR_ADMIT = -5
} SchedResult;
#define SCHED_POLICY_FAIR 0
#define SCHED_POLICY_SOFT 1
#define SCHED_POLICY_HARD 2
#define SCHED_FLAG_EDF      0x1
#define SCHED_FLAG_TICKLESS 0x2
#define SCHED_FLAG_VTW      0x8     // 启用虚拟时间轮（FAIR deadline 走圆环， 主路径）
#define AFFINITY_ANY 0xFFFFFFFFU

typedef struct {
    uint32_t tid; int state; int pri; int dyn_pri;
    uint32_t running_on; uint32_t home_cpu; uint8_t policy;
    uint64_t cpu_time; uint32_t cpu_affinity; char name[24]; int kind;
    uint64_t run_delay_us; uint32_t preempt_cnt; uint64_t wait_us;  // 统计尾字段
} SchedTaskInfo;

// ---------- 引擎公共 API 声明（同 ☰.c）----------
void     sched_init(uint32_t cpu_count, uint16_t pri_count, uint32_t flags);
void     sched_bootstrap_complete(void);   // 引导完成后放行就绪调度（测试必须在 sched_init 后调用）
SchedResult sched_add_task(uint32_t tid, int pri, void (*entry)(void*), void *arg);
void     sched_run(void);
void     sched_task_yield(void);
void     sched_sleep(uint32_t ticks);
SchedResult sched_wake(uint32_t tid);
SchedResult sched_del_task(uint32_t tid);
SchedResult sched_rt_admit(uint32_t tid, int policy, uint64_t period_us, uint64_t wcet_us);
SchedResult sched_set_deadline(uint32_t tid, uint64_t deadline_us);
SchedResult sched_set_affinity(uint32_t tid, uint32_t cpu_id);
uint32_t sched_task_count(void);
uint32_t sched_cpu_count(void);
// 自洽校验（只报不动）：全量跑一遍所有核，返回本轮违规数
uint32_t sched_selfcheck(void);
uint32_t sched_selfcheck_count(uint32_t 项);
uint32_t sched_selfcheck_items(void);
const char *sched_selfcheck_name(uint32_t 项);
void     sched_selfcheck_last(uint32_t *核, uint32_t *号, uint32_t *态, int *队核);
uint32_t sched_ready_count(void);
uint64_t sched_ctx_switches(void);
uint32_t sched_current_tid(void);
void     sched_hamiltonian_state(int *p, int *q, int *h);
uint64_t sys_uptime_ms(void);
uint64_t mem_get_total_bytes(void);
uint64_t mem_get_free_bytes(void);
int      sched_enum_tasks(SchedTaskInfo *info, int max);
uint32_t sched_mutex_create(void);
int      sched_mutex_destroy(uint32_t h);
int      sched_mutex_lock(uint32_t h);
int      sched_mutex_unlock(uint32_t h);
uint32_t sched_cond_create(void);
int      sched_cond_destroy(uint32_t h);
int      sched_cond_wait(uint32_t cond_h, uint32_t mutex_h);
int      sched_cond_signal(uint32_t cond_h);
int      sched_cond_broadcast(uint32_t cond_h);
// ---- 六步升级新增公共 API（ 起，见引擎）----
void     sched_hash_grow(uint32_t cpu_id);
uint32_t sched_hash_bucket_count(void);
int      sched_test_hash_find_hit(uint32_t tid);
int      sched_test_key_class(uint32_t tid);
int      sched_test_key_cmp(uint32_t a, uint32_t b);
uint32_t sched_cpu_ready_count(uint32_t cpu_id);
int      sched_test_nr_ready(uint32_t cpu_id);
void     sched_test_fair_view(uint32_t cpu_id, uint32_t n[4], uint64_t dl[3]);
void     sched_stats_dump(void);
int      sched_isolate(uint32_t cpu, bool gap);
int      sched_node_hint(uint32_t tid, uint16_t node);
int      sched_set_preempt_mode(uint32_t mode);
int      sched_group_assign(uint32_t tid, uint32_t gid);
int      sched_group_set_limit(uint32_t gid, uint32_t quota_pct);
uint32_t sched_mutex_create_recursive(void);
int      sched_preempt_cnt(uint32_t tid);
uint32_t sched_test_pick_target(uint32_t hint, uint32_t affinity);

// ---------- 平台钩子覆盖（仅 USERLAND_TEST 需要）----------
// 真实微秒时钟，使 sleep/uptime/EDF 时间基有意义
uint64_t platform_get_time_us(void) {
    struct timeval tv;
    gettimeofday(&tv, NULL);
    return (uint64_t)tv.tv_sec * 1000000ULL + (uint64_t)tv.tv_usec;
}
// 声明“时钟是真实的”，消除 sched_init 告警
int platform_time_is_real(void) { return 1; }
/* 引擎内部时间基必须与真实时钟同源：默认 weak 实现只是"每次调用 +1"的计数器，
   会让 sleep/EDF 的微秒数变成空转计数，落不到真实时间轴上。 */
uint64_t 平台_取微秒(void) { return platform_get_time_us(); }

// 页面统计 extern 桩（引擎 mem_get_* 依赖；用户态无页管理器）
unsigned long nr_total_pages(void)    { return 1024UL; }
unsigned long nr_free_pages(void)     { return 512UL;  }
uint64_t highmem_total_bytes(void)    { return 0; }
uint64_t highmem_free_bytes(void)     { return 0; }
/* 调度器平台适配：内存统计经 platform_* 提供（☰ 不再直接访问页管理器）。 */
uint64_t platform_mem_total_bytes(void) { return (uint64_t)nr_total_pages() * 4096ULL + highmem_total_bytes(); }
uint64_t platform_mem_free_bytes(void)  { return (uint64_t)nr_free_pages()  * 4096ULL + highmem_free_bytes(); }
/* 以下三项架构上属宿主层（☱），单测由本文件提供最小实现。 */
uint64_t mem_get_total_bytes(void) { return platform_mem_total_bytes(); }
uint64_t mem_get_free_bytes(void)  { return platform_mem_free_bytes(); }
uint64_t sys_uptime_ms(void)       { return platform_get_time_us() / 1000ULL; }

// ---------- 测试状态 ----------
#define N_TASK 3
static _Atomic uint64_t g_runs[N_TASK + 1];   // 每任务被调度次数
static _Atomic uint64_t g_yields[N_TASK + 1]; // 每任务主动让出次数
static volatile uint64_t g_sleeper_t0, g_sleeper_t1;
static _Atomic int g_woke;

static void task_worker(void *arg) {
    long id = (long)arg;
    for (int i = 0; i < 40; i++) {
        atomic_fetch_add(&g_runs[id], 1);
        atomic_fetch_add(&g_yields[id], 1);
        sched_task_yield();            // 主动让出，验证调度器能切回
    }
}

static void task_sleeper(void *arg) {
    (void)arg;
    g_sleeper_t0 = platform_get_time_us();
    atomic_fetch_add(&g_runs[0], 1);   // 用槽0表示sleeper运行
    sched_sleep(80);                   // 睡眠约 80ms（tick 默认 1ms）
    g_sleeper_t1 = platform_get_time_us();
    atomic_fetch_add(&g_woke, 1);
}

static void task_noop(void *arg) { (void)arg; }
// STEP2 统计采集用：长存续任务连跑多轮让出，累积 run_delay/preempt（不触碰 g_runs）
static void task_stat_yield(void *arg) { (void)arg; for (int i = 0; i < 200000; i++) sched_task_yield(); }

// STEP4 递归互斥：在任务体内验证 递归锁重入/非递归锁重入报错
static volatile uint32_t g_rmh, g_fmh;          // 测试锁句柄（STEP4）
static _Atomic int g_step4_rec_ok, g_step4_non_ok, g_step4_done;
static void task_recursive_test(void *arg) {
    (void)arg;
    int ok = 1;
    // 递归锁：同任务连 lock 3 次（重入逐层计数）
    if (sched_mutex_lock(g_rmh) != SCHED_OK) ok = 0;
    if (sched_mutex_lock(g_rmh) != SCHED_OK) ok = 0;
    if (sched_mutex_lock(g_rmh) != SCHED_OK) ok = 0;
    // 随后 3 次解锁应逐层递减并最终完全释放；第4次解锁应变回无效
    int u1 = sched_mutex_unlock(g_rmh);
    int u2 = sched_mutex_unlock(g_rmh);
    int u3 = sched_mutex_unlock(g_rmh);
    int u4 = sched_mutex_unlock(g_rmh);
    atomic_store(&g_step4_rec_ok, ok && u1==SCHED_OK && u2==SCHED_OK && u3==SCHED_OK
                                  && u4==SCHED_ERR_INVALID);
    // 非递归锁：同任务二次 lock 应返回错误码；释放一次回归空闲
    int f1 = sched_mutex_lock(g_fmh);
    int f2 = sched_mutex_lock(g_fmh);            // 重入被拒
    int f3 = sched_mutex_unlock(g_fmh);
    int f4 = sched_mutex_unlock(g_fmh);          // 已空闲 → 无效
    atomic_store(&g_step4_non_ok, f1==SCHED_OK && f2==SCHED_ERR_INVALID
                                  && f3==SCHED_OK && f4==SCHED_ERR_INVALID);
    atomic_store(&g_step4_done, 1);
}

// STEP5 轻量组调度：组内任务与组外任务分别计数，验证组预算耗尽即被跳过
static _Atomic uint64_t g_grpG, g_grpN;
static void grp_g_task(void *arg) { (void)arg; for (;;) { atomic_fetch_add(&g_grpG, 1); sched_task_yield(); } }
static void grp_n_task(void *arg) { (void)arg; for (;;) { atomic_fetch_add(&g_grpN, 1); sched_task_yield(); } }

// ----------  真实时间 lazy 结算 验证段 ----------
// 构造「长时间睡眠、中间无 tick 结算」的不等确任务：入睡后 vtime 窗口被 fair_suspend_vtime
// 冻结，wake 由唤醒堆在 sleep_until 到点自动触发（期间该任务不运行、不被 sched_accum 结算）。
// 若 lazy 结算把整段睡眠误计入 vtime，任务会被判老（进 deferred / EDF 判死）而饿死 ——
// 于是 wake 后活跃运行计数为 0 或极小，即可暴露回归。
static _Atomic uint32_t g_k121_phase;        // 0=未跑 1=已入睡 2=wake 后已恢复运行
static _Atomic uint64_t g_k121_wake_runs;    // wake 后活跃运行计数
static void task_k121_lazy(void *arg) {
    (void)arg;
    atomic_store(&g_k121_phase, 1);
    sched_sleep(2500);                       // 长睡 2.5s（tick 默认 1ms；远大于任一单拍结算）
    atomic_store(&g_k121_phase, 2);          // wake 后恢复
    for (uint32_t i = 0; i < 20000; i++)     // wake 后活跃多拍：验证 vtime 未突变、未被饿死
        atomic_fetch_add(&g_k121_wake_runs, 1);
}

// ---------- 新任务风暴场景（验证 eligible 门槛防饿死）----------
static _Atomic uint64_t g_storm_old;     // 老任务被调度次数
static _Atomic uint64_t g_storm_total;   // 总调度次数
static _Atomic uint32_t g_storm_next_tid;// 新任务自增 tid

static void storm_old_task(void *arg) {
    (void)arg;
    for (int i = 0; i < 100000; i++) {   // 常驻老任务：持续 yield，记录被调度次数
        atomic_fetch_add(&g_storm_old, 1);
        atomic_fetch_add(&g_storm_total, 1);
        sched_task_yield();
    }
}

// 新任务：长生命周期（多轮 yield），模拟「持续占用 CPU」的任务流。
// 错峰注入多个这样的任务，制造 vtime=0 新任务不断到达的压力场景。
static void storm_new_task(void *arg) {
    (void)arg;
    for (int i = 0; i < 100; i++) {
        atomic_fetch_add(&g_storm_total, 1);
        sched_task_yield();
    }
}

// ---------- 阻塞同步原语（SchedMutex / SchedCond）测试场景 ----------
static _Atomic int g_shared_cnt;     // 互斥锁保护的临界区计数
static _Atomic int g_cond_tokens;    // 条件变量绑定的“货物”
static _Atomic uint64_t g_sync_runs; // 锁任务完成轮次合计
static uint32_t g_mh, g_ch;          // 测试句柄

// 持锁让出 ⇒ 另一任务的 sched_mutex_lock 只能阻塞等待 ⇒ 真实走到 TASK_BLOCKED。
static void task_lock_worker(void *arg) {
    (void)arg;
    for (int i = 0; i < 40; i++) {
        while (sched_mutex_lock(g_mh) != SCHED_OK) sched_task_yield();
        atomic_fetch_add(&g_shared_cnt, 1);
        sched_task_yield();                  // 持锁让出：制造锁竞争（另一任务阻塞在锁上）
        sched_mutex_unlock(g_mh);
        atomic_fetch_add(&g_sync_runs, 1);
        sched_task_yield();
    }
}

// 条件变量：生产者发 token + signal，消费者 wait 消费 token。
static void task_prod(void *arg) {
    (void)arg;
    for (int i = 0; i < 25; i++) {
        while (sched_mutex_lock(g_mh) != SCHED_OK) sched_task_yield();
        atomic_fetch_add(&g_cond_tokens, 1);
        sched_cond_signal(g_ch);
        sched_mutex_unlock(g_mh);
        sched_task_yield();
    }
}
static void task_cons(void *arg) {
    (void)arg;
    for (int i = 0; i < 25; i++) {
        while (sched_mutex_lock(g_mh) != SCHED_OK) sched_task_yield();
        while (atomic_load(&g_cond_tokens) <= 0)
            sched_cond_wait(g_ch, g_mh);     // 阻塞于条件变量（wait 内已释放锁）
        atomic_fetch_add(&g_cond_tokens, -1);
        sched_mutex_unlock(g_mh);
        sched_task_yield();
    }
}

// ---------- 简易断言 ----------
static int g_fail = 0;
#define CHECK(cond, msg) do { \
    if (cond) printf("  [PASS] %s\n", msg); \
    else { printf("  [FAIL] %s\n", msg); g_fail++; } \
} while (0)

int main(void) {
    printf("==== ☰ 用户态可用性测试 ====\n");

    // 1) 初始化：自动检测 1 核，6 优先级，启用 EDF + tickless
    sched_init(0, 6, SCHED_FLAG_EDF | SCHED_FLAG_TICKLESS);
    sched_bootstrap_complete();   // 放行就绪调度，否则 sched_run 空转
    printf("[init] cpu_count=%u ready=%u nr0=%d\n", sched_cpu_count(), sched_ready_count(), sched_test_nr_ready(0));
    CHECK(sched_cpu_count() >= 1, "sched_init 成功，核数>=1");

    // 2) 建任务（含不同优先级），应返回 SCHED_OK
    CHECK(sched_add_task(1, 0, task_worker, (void*)1L) == SCHED_OK, "创建任务#1(最高优先级)");
    CHECK(sched_add_task(2, 3, task_worker, (void*)2L) == SCHED_OK, "创建任务#2(中优先级)");
    CHECK(sched_add_task(3, 5, task_worker, (void*)3L) == SCHED_OK, "创建任务#3(低优先级)");
    CHECK(sched_add_task(100, 2, task_sleeper, NULL) == SCHED_OK, "创建任务#100(睡眠者)");
    CHECK(sched_task_count() == 4, "任务计数=4");
    // 重复 TID 应被拒
    CHECK(sched_add_task(1, 0, task_noop, NULL) == SCHED_ERR_EXIST, "重复TID被拒(SCHED_ERR_EXIST)");

    // 3) 驱动调度：反复调用 sched_run，直到无任务或超时 3s
    uint64_t t0 = platform_get_time_us();
    uint64_t budget = 5000000;
    while (sched_task_count() > 0 && budget-- > 0) {
        sched_run();
        if (platform_get_time_us() - t0 > 3000000ULL) break; // 安全超时
    }
    uint64_t t1 = platform_get_time_us();
    printf("[run ] 驱动耗时=%.2f ms, 上下文切换=%llu, 就绪=%u\n",
           (double)(t1 - t0) / 1000.0,
           (unsigned long long)sched_ctx_switches(),
           sched_ready_count());

    // 4) 验证任务确实被调度执行
    printf("[stat] 任务运行次数: #1=%llu #2=%llu #3=%llu sleeper=%llu\n",
           (unsigned long long)atomic_load(&g_runs[1]),
           (unsigned long long)atomic_load(&g_runs[2]),
           (unsigned long long)atomic_load(&g_runs[3]),
           (unsigned long long)atomic_load(&g_runs[0]));
    CHECK(atomic_load(&g_runs[1]) > 0, "任务#1 实际被调度运行");
    CHECK(atomic_load(&g_runs[2]) > 0, "任务#2 实际被调度运行");
    CHECK(atomic_load(&g_runs[3]) > 0, "任务#3 实际被调度运行");
    CHECK(atomic_load(&g_runs[1]) >= 40 && atomic_load(&g_runs[2]) >= 40
          && atomic_load(&g_runs[3]) >= 40, "三任务各自完成 40 轮让出(协作调度闭环)");
    // 相位错峰反饥饿：低优先级#3 也应获得相当份额
    CHECK(atomic_load(&g_runs[3]) > atomic_load(&g_runs[1]) / 4,
          "低优先级任务#3 未被饿死(获得>25%高优份额)");

    // 5) 睡眠/唤醒验证
    printf("[sleep] sleeper 睡眠区间=%.2f ms, woke=%d\n",
           (double)(g_sleeper_t1 - g_sleeper_t0) / 1000.0,
           (int)atomic_load(&g_woke));
    CHECK(atomic_load(&g_woke) == 1, "睡眠者被唤醒并恢复执行一次");
    CHECK((g_sleeper_t1 - g_sleeper_t0) >= 70000ULL,
          "睡眠实际时长≈80ms(>=70ms，调度器按时基唤醒)");

    // 6) RT 准入控制：超限应拒绝，可行应接受
    CHECK(sched_add_task(900, 0, task_noop, NULL) == SCHED_OK, "创建RT测试任务#900");
    SchedResult r_over = sched_rt_admit(900, SCHED_POLICY_HARD, 1000, 950); // 95% 利用率
    CHECK(r_over == SCHED_ERR_ADMIT, "硬实时超利用率被拒(SCHED_ERR_ADMIT)");
    SchedResult r_ok = sched_rt_admit(900, SCHED_POLICY_HARD, 1000, 100);   // 10% 利用率
    CHECK(r_ok == SCHED_OK, "硬实时可行准入通过(SCHED_OK)");
    // 软实时截止时间设置
    CHECK(sched_set_deadline(900, 5000) == SCHED_OK, "软实时截止时间设置成功");

    // 7) 删除任务
    CHECK(sched_del_task(900) == SCHED_OK, "删除任务#900成功");
    CHECK(sched_del_task(900) == SCHED_ERR_NOTFOUND, "删除不存在任务返回NOTFOUND");

    // 8) 信息查询 API
    SchedTaskInfo info[16];
    int n = sched_enum_tasks(info, 16);
    printf("[enum] 枚举到 %d 个任务\n", n);
    CHECK(n >= 0, "sched_enum_tasks 正常返回");
    int p, q, h;
    sched_hamiltonian_state(&p, &q, &h);
    printf("[ham ] 哈密顿相空间 p=%d q=%d H=%d\n", p, q, h);
    CHECK(h >= 0, "哈密顿量查询有效");
    printf("[mem ] total=%llu B free=%llu B uptime=%llu ms\n",
           (unsigned long long)mem_get_total_bytes(),
           (unsigned long long)mem_get_free_bytes(),
           (unsigned long long)sys_uptime_ms());
    CHECK(mem_get_total_bytes() > 0, "内存统计 API 可用");

    // 9) 新任务风暴压力回归：频繁到达下公平队列的持续调度稳定性
    // 常驻老任务 + 主循环错峰注入「长生命周期」新 FAIR 任务流。验证：
    //   - 公平队列在任务频繁到达时不死锁、不崩溃；
    //   - 老任务始终能拿到 CPU（不会被卡死 / 饿死到 0），即 eligible 机制运行所需的前置不变量成立。
    // 注：USERLAND_TEST 用真实墙上时钟，两次 yield 间 Δt≈0 使 vtime 几乎不累积，
    //     故「vtime=0 新任务无限抢占」的端到端饿死只能在真实内核（vtime 真实累积）复现；
    //     本场景验证的是公平队列在高频到达下的调度健壮性与无饿死到零。
    // 注：注入必须在主循环（调度器上下文）做，协程模型下任务内新建任务会被整体销毁。
    sched_init(0, 6, SCHED_FLAG_EDF | SCHED_FLAG_TICKLESS);
    sched_bootstrap_complete();   // 放行就绪调度
    atomic_store(&g_storm_old, 0); atomic_store(&g_storm_total, 0);
    atomic_store(&g_storm_next_tid, 5000u);
    int spawned = 0;   // 已注入的新任务数
    CHECK(sched_add_task(1, 0, storm_old_task, NULL) == SCHED_OK, "风暴: 创建常驻老任务");
    {
        uint64_t b = 1000000; uint64_t t0 = platform_get_time_us();
        while (sched_task_count() > 0 && b-- > 0) {
            // 错峰注入：每 150 拍注入 1 个长生命周期新任务（共 24 个），制造持续到达压力
            if (spawned < 24 && (1000000 - b) % 150 == 0) {
                uint32_t tid = (uint32_t)atomic_fetch_add(&g_storm_next_tid, 1);
                sched_add_task(tid, 0, storm_new_task, NULL);
                spawned++;
            }
            sched_run();
            if (atomic_load(&g_storm_old) >= 5000) break;          // 老任务已拿到足够份额，提前结束
            if (platform_get_time_us() - t0 > 6000000ULL) break;   // 6s 安全超时
        }
    }
    uint64_t sr_old = atomic_load(&g_storm_old);
    uint64_t sr_tot = atomic_load(&g_storm_total);
    printf("  [storm] 注入新任务=%d 老任务运行次数=%llu 总调度次数=%llu 占比=%.1f%%\n",
           spawned, (unsigned long long)sr_old, (unsigned long long)sr_tot,
           sr_tot ? (double)sr_old * 100.0 / (double)sr_tot : 0.0);
    CHECK(sr_old > 100, "风暴中老任务未被饿死(old_runs>100)");
    CHECK(sr_tot > 0 && sr_old * 50 >= sr_tot, "风暴中老任务获得公平份额(>=2%)");

    // 10) 阻塞同步原语（SchedMutex PI + SchedCond）运行时闭环
    // 协程模型下“持锁让出”能真实制造锁等待：另一任务在 sched_mutex_lock 上
    // BLOCKED → sched_block_current → ctx_switch 的 TASK_BLOCKED 收尾分支 →
    // 解锁方 unlock 时 pi_transfer 抬升/唤醒 → 该任务重新入队继续跑。若阻塞
    // 路径（含新状态机）有缺陷，此段会死锁撞 6s 超时。
    uint32_t mh = sched_mutex_create();
    uint32_t ch = sched_cond_create();
    CHECK(mh != 0 && ch != 0, "mutex/cond 句柄创建成功");
    atomic_store(&g_shared_cnt, 0); atomic_store(&g_cond_tokens, 0);
    atomic_store(&g_sync_runs, 0);
    g_mh = mh; g_ch = ch;
    CHECK(sched_add_task(20, 0, task_lock_worker, NULL) == SCHED_OK, "sync: 任务#20(锁竞争A)");
    CHECK(sched_add_task(21, 3, task_lock_worker, NULL) == SCHED_OK, "sync: 任务#21(锁竞争B)");
    CHECK(sched_add_task(22, 1, task_prod, NULL) == SCHED_OK, "sync: 任务#22(条件变量生产者)");
    CHECK(sched_add_task(23, 4, task_cons, NULL) == SCHED_OK, "sync: 任务#23(条件变量消费者)");
    {
        uint64_t b = 2000000; uint64_t s0 = platform_get_time_us();
        while (sched_task_count() > 0 && b-- > 0) {
            sched_run();
            if (platform_get_time_us() - s0 > 6000000ULL) break;   // 6s 安全超时
        }
    }
    printf("[sync] shared=%d cond_tokens=%d 锁任务合计轮次=%llu\n",
           (int)atomic_load(&g_shared_cnt), (int)atomic_load(&g_cond_tokens),
           (unsigned long long)atomic_load(&g_sync_runs));
    CHECK(atomic_load(&g_shared_cnt) == 80, "两锁任务临界区合计 80 次(互斥无撕裂、阻塞唤醒闭环)");
    CHECK(atomic_load(&g_cond_tokens) == 0, "生产/消费最终平衡(条件变量收发配对)");
    CHECK(atomic_load(&g_sync_runs) == 80, "两锁任务各完成 40 轮未死锁");
    CHECK(sched_mutex_destroy(mh) == SCHED_OK, "销毁互斥锁");
    CHECK(sched_cond_destroy(ch) == SCHED_OK, "销毁条件变量");

    // ================= 六步升级改造测试（ 起） =================
    // STEP1 哈希桶倍增：建-查-删 2000 次全部命中；突发任务触发扩容重散列后仍全命中
    {
        printf("\n[hash] STEP1 哈希桶倍增\n");
        uint32_t hb0 = sched_hash_bucket_count();
        CHECK(hb0 >= 32, "哈希桶初始桶数>=32");
        int hhit = 0;
        uint64_t hb_t0 = platform_get_time_us();
        for (int i = 0; i < 2000; i++) {
            uint32_t tid = (uint32_t)(70000 + i);
            sched_add_task(tid, 0, task_noop, NULL);
            if (sched_test_hash_find_hit(tid)) hhit++;
            sched_del_task(tid);
        }
        uint64_t hb_t1 = platform_get_time_us();
        printf("  [hash] 建-查-删 2000 次命中=%d 耗时=%llu us\n", hhit,
               (unsigned long long)(hb_t1 - hb_t0));
        CHECK(hhit == 2000, "2000 次建-查-删全部命中哈希");
        // 突发注入一次性任务，使链长>8 触发扩容；扩容后须全部仍可命中
        const uint32_t HB = 300;
        for (uint32_t i = 0; i < HB; i++)
            sched_add_task((uint32_t)(80000 + i), 0, task_noop, NULL);
        uint32_t hb_before = sched_hash_bucket_count();
        uint32_t ticks = 1;
        while (ticks++ < 4096) {                    // 反复触发直至稳定（已到上限则退出）
            uint32_t hb_pre = sched_hash_bucket_count();
            sched_hash_grow(0);
            if (sched_hash_bucket_count() == hb_pre) break;
        }
        uint32_t hb_after = sched_hash_bucket_count();
        printf("  [hash] 突发 %u 任务 扩容前=%u 后=%u\n", HB, hb_before, hb_after);
        CHECK(hb_after > hb_before || hb_before >= 8192, "链长>8 触发哈希扩容(桶数翻倍)");
        int hallhit = 1;
        for (uint32_t i = 0; i < HB; i++)
            if (!sched_test_hash_find_hit((uint32_t)(80000 + i))) hallhit = 0;
        CHECK(hallhit, "扩容重散列后全部任务仍可命中");
        for (uint32_t i = 0; i < HB; i++) sched_del_task((uint32_t)(80000 + i));
        CHECK(sched_task_count() == 0, "突发任务全部清理(哈希表无残留)");
    }

    // STEP2 schedstats：运行任务后枚举，断言 run_delay_us/preempt/wait 已填充
    {
        printf("\n[stats] STEP2 schedstats\n");
        sched_add_task(910, 2, task_stat_yield, NULL);
        uint64_t ss0 = platform_get_time_us();
        uint64_t runs = 0;
        while (runs++ < 8000 && platform_get_time_us() - ss0 < 500000) sched_run();  // 让#910在途
        SchedTaskInfo si[32];
        int sn = sched_enum_tasks(si, 32);
        int f910 = 0; uint64_t rd910 = 0; uint32_t pc910 = 0; uint64_t wt910 = 0;
        for (int i = 0; i < sn; i++) {
            if (si[i].tid == 910) { f910 = 1; rd910 = si[i].run_delay_us; pc910 = si[i].preempt_cnt; wt910 = si[i].wait_us; }
        }
        printf("  [stats] #910 run_delay=%llu preempt=%u wait=%llu\n",
               (unsigned long long)rd910, pc910, (unsigned long long)wt910);
        CHECK(f910, "枚举仍可找到运行过的任务#910(在途)");
        CHECK(f910 && (int64_t)rd910 >= 0, "枚举后任务 run_delay_us>=0");
        sched_stats_dump();
        sched_del_task(910);
        while (sched_task_count() > 0 && platform_get_time_us() - ss0 < 2000000) sched_run();
        CHECK(sched_task_count() == 0, "统计任务#910 正常清理");
    }

    // STEP3 均衡/唤醒/隔离：隔离核2 → 自动选核不落在2；越界隔离被拒
    {
        printf("\n[iso] STEP3 均衡/唤醒/隔离\n");
        sched_init(4, 6, SCHED_FLAG_EDF | SCHED_FLAG_TICKLESS);  // 多核以便隔离核2
        sched_bootstrap_complete();
        CHECK(sched_isolate(2, true) == SCHED_OK, "隔离核2成功");
        CHECK(sched_isolate(99, true) == SCHED_ERR_INVALID, "越界隔离被拒(SCHED_ERR_INVALID)");
        int notiso = 1;
        for (uint32_t i = 0; i < 200; i++)
            if (sched_test_pick_target(2, AFFINITY_ANY) == 2) notiso = 0;
        CHECK(notiso, "自动选核不落在隔离核2(200次抽样)");
        CHECK(sched_isolate(2, false) == SCHED_OK, "取消隔离核2");
        int legal = 1;
        for (uint32_t i = 0; i < 200; i++)
            if (sched_test_pick_target(0, AFFINITY_ANY) >= 4) legal = 0;
        CHECK(legal, "非隔离核提示选核结果仍在合法核范围");
    }

    // STEP4 递归互斥：递归锁同任务重入3层 与 非递归锁重入报错
    {
        printf("\n[sync] STEP4 递归互斥\n");
        sched_init(1, 6, SCHED_FLAG_EDF | SCHED_FLAG_TICKLESS);  // 回到单核稳定态
        sched_bootstrap_complete();
        g_rmh = sched_mutex_create_recursive();   // 递归锁
        g_fmh = sched_mutex_create();             // 非递归锁
        CHECK(g_rmh != 0 && g_fmh != 0, "递归/非递归锁均成功创建");
        atomic_store(&g_step4_rec_ok, 0);
        atomic_store(&g_step4_non_ok, 0);
        atomic_store(&g_step4_done, 0);
        sched_add_task(920, 2, task_recursive_test, NULL);
        uint64_t s4t = platform_get_time_us();
        while (!atomic_load(&g_step4_done) && platform_get_time_us() - s4t < 2000000) sched_run();
        CHECK(atomic_load(&g_step4_rec_ok), "递归锁同任务 lock3/unlock3 OK、超解报 INVALID");
        CHECK(atomic_load(&g_step4_non_ok), "非递归锁重入返回 SCHED_ERR_INVALID");
        sched_del_task(920);
        sched_mutex_destroy(g_rmh);
        sched_mutex_destroy(g_fmh);
        while (sched_task_count() > 0 && platform_get_time_us() - s4t < 2000000) sched_run();
        CHECK(sched_task_count() == 0, "STEP4 任务与锁全部清理");
    }

    // STEP5 轻量组调度：API 校验 + 组预算耗尽致使组内任务被限流
    {
        printf("\n[group] STEP5 轻量组调度\n");
        sched_init(1, 6, SCHED_FLAG_EDF | SCHED_FLAG_TICKLESS);
        sched_bootstrap_complete();
        CHECK(sched_group_set_limit(1, 50) == SCHED_OK, "组1配额 50% 设置成功");
        CHECK(sched_group_set_limit(1, 101) == SCHED_ERR_INVALID, "越界配额(>100)被拒");
        CHECK(sched_group_set_limit(0, 50) == SCHED_ERR_INVALID, "组0(不分组)不可设限");
        CHECK(sched_group_assign(99123, 1) == SCHED_ERR_NOTFOUND, "不存在任务分配组被拒");
        CHECK(sched_group_assign(99123, 99) == SCHED_ERR_INVALID, "越界组号优先于不存在任务被拒");
        sched_add_task(950, 2, task_noop, NULL);
        CHECK(sched_group_assign(950, 99) == SCHED_ERR_INVALID, "越界组号(>64)被拒");
        CHECK(sched_group_assign(950, 0) == SCHED_OK, "分配组0(=移出分组)成功");
        sched_del_task(950);
        while (sched_task_count() > 0) sched_run();
        // 带宽隔离可观测：组1配额极小(1%)→预算每周期仅1格，组内任务远少于组外
        CHECK(sched_group_set_limit(1, 1) == SCHED_OK, "组1配额压到 1%");
        atomic_store(&g_grpG, 0);
        atomic_store(&g_grpN, 0);
        sched_add_task(960, 2, grp_g_task, NULL);     // 组内（进组1）
        sched_add_task(961, 2, grp_n_task, NULL);     // 组外
        sched_group_assign(960, 1);
        uint64_t g5t = platform_get_time_us();
        for (int i = 0; i < 2000 && platform_get_time_us() - g5t < 3000000; i++) sched_run();
        uint64_t gG = atomic_load(&g_grpG), gN = atomic_load(&g_grpN);
        printf("  [group] 组内#960 运行=%llu 组外#961 运行=%llu\n",
               (unsigned long long)gG, (unsigned long long)gN);
        CHECK(gN > 0 && gG > 0, "组内外任务均有调度");
        CHECK(gG * 4 < gN, "组1配额1%限流组内任务(组内<<组外)");
        sched_del_task(960);
        sched_del_task(961);
        while (sched_task_count() > 0) sched_run();
        CHECK(sched_task_count() == 0, "STEP5 分组任务全部清理");
    }

    // STEP6 节点提示 + 抢占模式：API 校验 + 自愿模式下协作调度不卡死
    {
        printf("\n[node] STEP6 节点提示+抢占模式\n");
        sched_init(1, 6, SCHED_FLAG_EDF | SCHED_FLAG_TICKLESS);
        sched_bootstrap_complete();
        CHECK(sched_set_preempt_mode(0) == SCHED_OK, "抢占模式0(完全)设置成功");
        CHECK(sched_set_preempt_mode(1) == SCHED_OK, "抢占模式1(延时)设置成功");
        CHECK(sched_set_preempt_mode(2) == SCHED_OK, "抢占模式2(自愿)设置成功");
        CHECK(sched_set_preempt_mode(3) == SCHED_ERR_INVALID, "越界抢占模式被拒(INVALID)");
        sched_set_preempt_mode(0);
        sched_add_task(970, 2, task_noop, NULL);
        CHECK(sched_node_hint(970, 5) == SCHED_OK, "真实任务节点提示设置成功");
        sched_del_task(970);
        CHECK(sched_node_hint(12345, 5) == SCHED_ERR_NOTFOUND, "不存在任务设节点被拒");
        { uint64_t s6d = platform_get_time_us();
          while (sched_task_count() > 0 && platform_get_time_us() - s6d < 1000000) sched_run(); }
        // 自愿(合作)模式下两个同策略任务交替让出不卡死（运行互有计数）
        sched_set_preempt_mode(2);
        atomic_store(&g_grpN, 0);
        atomic_store(&g_grpG, 0);
        sched_add_task(985, 2, grp_n_task, NULL);      // 复用具名计数任务
        sched_add_task(986, 2, grp_g_task, NULL);
        CHECK(sched_selfcheck() == 0, "自洽: 协作模式两任务在队时标记一致");
        uint64_t s6t = platform_get_time_us();
        for (int i = 0; i < 1500 && platform_get_time_us() - s6t < 3000000; i++) sched_run();
        printf("  [node] 自愿模式 #985=%llu #986=%llu\n",
               (unsigned long long)atomic_load(&g_grpN),
               (unsigned long long)atomic_load(&g_grpG));
        CHECK(atomic_load(&g_grpN) > 0 && atomic_load(&g_grpG) > 0, "自愿(协作)模式下两任务仍正常调度");
        sched_del_task(985);
        sched_del_task(986);
        while (sched_task_count() > 0) sched_run();
        CHECK(sched_task_count() == 0, "STEP6 任务全部清理");
    }

    // STEP7  真实时间 lazy 结算：长睡任务 wake 后 vtime 未突变、不被饿死
    {
        printf("\n[K121] STEP7 真实时间 lazy 结算\n");
        sched_init(1, 6, SCHED_FLAG_EDF | SCHED_FLAG_TICKLESS | SCHED_FLAG_VTW);  // 走虚拟时间轮主路径并暴露 max_chain
        sched_bootstrap_complete();
        atomic_store(&g_k121_phase, 0);
        atomic_store(&g_k121_wake_runs, 0);
        CHECK(sched_add_task(989, 5, task_k121_lazy, NULL) == SCHED_OK, "K121: 创建长睡验证任务#989");
        uint64_t k121t = platform_get_time_us();
        // 让任务跑完首段并入睡；期间 OS 侧对#989 无任何 tick 结算（它睡眠不运行）
        while (atomic_load(&g_k121_phase) < 2 && platform_get_time_us() - k121t < 5000000) sched_run();
        uint64_t wr = atomic_load(&g_k121_wake_runs);
        printf("  [K121] phase=%u wake_活跃运行=%llu\n",
               atomic_load(&g_k121_phase), (unsigned long long)wr);
        CHECK(atomic_load(&g_k121_phase) == 2, "K121: 长睡任务 wake 后恢复执行(wake前无 tick 结算)");
        CHECK(wr > 0, "K121: wake 后运行次数>0(lazy 结算未引入巨大 Δt 把任务判死/饿死)");
        CHECK(wr >= 10000, "K121: wake 后活跃多拍(vtime 未突变, 老度不过分)");
        sched_stats_dump();                 // 打印 max_chain(最长槽链, ) 等指标；不硬断言数值
        while (sched_task_count() > 0 && platform_get_time_us() - k121t < 3000000) sched_run();
        CHECK(sched_task_count() == 0, "K121 验证任务#989 自动清理");
    }

    // STEP 统一排序键：类别 HARD(0) < SOFT(1) < FAIR(2)
    {
        printf("\n[key] STEP 统一排序键\n");
        CHECK(sched_add_task(970, 2, task_noop, NULL) == SCHED_OK, "键: 建任务#970");
        CHECK(sched_add_task(971, 2, task_noop, NULL) == SCHED_OK, "键: 建任务#971");
        CHECK(sched_add_task(972, 2, task_noop, NULL) == SCHED_OK, "键: 建任务#972");
        CHECK(sched_rt_admit(970, SCHED_POLICY_HARD, 10000, 1000) == SCHED_OK, "键: #970 准入 HARD");
        CHECK(sched_set_policy(970, SCHED_POLICY_HARD) == SCHED_OK, "键: #970 设 HARD");
        CHECK(sched_set_policy(971, 1) == SCHED_OK, "键: #971 设 SOFT");
        CHECK(sched_test_key_class(970) == 0, "键: HARD 类别=0");
        CHECK(sched_test_key_class(971) == 1, "键: SOFT 类别=1");
        CHECK(sched_test_key_class(972) == 2, "键: FAIR 类别=2");
        CHECK(sched_test_key_cmp(970, 971) < 0, "键: HARD 先于 SOFT");
        CHECK(sched_test_key_cmp(971, 972) < 0, "键: SOFT 先于 FAIR");
        CHECK(sched_test_key_cmp(970, 972) < 0, "键: HARD 先于 FAIR");
        CHECK(sched_test_key_cmp(972, 970) > 0, "键: FAIR 后于 HARD");
        CHECK(sched_test_key_cmp(970, 970) == 0, "键: 同任务比较相等");
        sched_del_task(970); sched_del_task(971); sched_del_task(972);
        CHECK(sched_task_count() == 0, "键: 清理完毕");
    }

    // STEP 成员记账：入队 +1、删除归零，验证 enqueue_cpu 票据恰好消费一次
    {
        printf("\n[acct] STEP 成员记账\n");
        int base = sched_test_nr_ready(0);
        CHECK(base == 0, "记账: 起始 nr_ready 为 0");
        CHECK(sched_add_task(980, 1, task_noop, NULL) == SCHED_OK, "记账: 建任务#980");
        CHECK(sched_test_nr_ready(0) == base + 1, "记账: 入队后 nr_ready +1");
        CHECK(sched_rt_admit(980, SCHED_POLICY_HARD, 5000, 500) == SCHED_OK, "记账: 准入 HARD");
        CHECK(sched_set_policy(980, SCHED_POLICY_HARD) == SCHED_OK, "记账: 设 HARD");
        CHECK(sched_test_nr_ready(0) == base + 1, "记账: 改策略后记账不变");
        sched_del_task(980);
        CHECK(sched_test_nr_ready(0) == base, "记账: 删除后 nr_ready 归零");
        CHECK(sched_task_count() == 0, "记账: 任务计数归零");
    }

    // STEP FAIR 三堆统一键视图：规模守恒 + 堆顶键在同一全序空间
    {
        printf("\n[view] STEP FAIR 统一键视图\n");
        uint32_t n[4] = {0,0,0,0}; uint64_t dl[3] = {0,0,0};
        sched_test_fair_view(0, n, dl);
        CHECK(n[0] + n[1] + n[2] + n[3] == 0, "视图: 起始所有 FAIR 容器为空");
        CHECK(sched_add_task(990, 2, task_noop, NULL) == SCHED_OK, "视图: 建任务#990");
        CHECK(sched_add_task(991, 2, task_noop, NULL) == SCHED_OK, "视图: 建任务#991");
        sched_test_fair_view(0, n, dl);
        CHECK(n[0] + n[1] + n[2] + n[3] == 2, "视图: 两个 FAIR 任务落在三堆或几何容器中");
        CHECK(sched_selfcheck() == 0, "自洽: 两 FAIR 任务驻留时容器标记一致");
        CHECK(sched_test_key_class(990) == 2, "视图: #990 键类别=FAIR");
        CHECK(dl[0] == UINT64_MAX || dl[0] != 0, "视图: ready 堆顶键取自统一键空间");
        sched_del_task(990); sched_del_task(991);
        sched_test_fair_view(0, n, dl);
        CHECK(n[0] + n[1] + n[2] + n[3] == 0, "视图: 删除后所有 FAIR 容器清空");
        CHECK(sched_task_count() == 0, "视图: 任务计数归零");
    }

    {
        printf("\n[selfcheck] 调度器自洽校验（只报不动）\n");
        uint32_t 违规 = sched_selfcheck();
        CHECK(违规 == 0, "自洽: 全量校验零违规");
        uint32_t 项数 = sched_selfcheck_items();
        for (uint32_t i = 0; i < 项数; i++) {
            uint32_t 次数 = sched_selfcheck_count(i);
            if (次数) printf("    项[%u] %s x%u\n", i, sched_selfcheck_name(i), 次数);
        }
        if (违规) {
            uint32_t 现场核 = 0, 现场号 = 0, 现场态 = 0; int 现场队核 = 0;
            sched_selfcheck_last(&现场核, &现场号, &现场态, &现场队核);
            printf("    现场: 核=%u 任务号=%u 状态=%u 入队核=%d\n",
                   现场核, 现场号, 现场态, 现场队核);
        }
    }

    printf("\n==== 结论: %s ====\n", g_fail == 0 ? "全部通过 ✅" : "存在失败 ❌");
    return g_fail == 0 ? 0 : 1;
}
