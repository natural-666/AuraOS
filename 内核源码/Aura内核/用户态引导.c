// ============================================================================
// 用户态引导.c — 内核初始化【完成之后】才执行的那一段
// ----------------------------------------------------------------------------
// 为什么单独成文件
//
//   「加载命令行/桌面/任何用户态软件」不是内核初始化的一部分。它们的前提是
//   内核已经把 CPU/内存/中断/驱动/文件系统全部建立好 —— 也就是说，这件事
//   必须发生在 kernel_main 的最后一个阶段之后，而不是散落在初始化流程中间。
//
//   原先这块代码（init= 解析、应用包转存、VFS 注册、headless/任务化分流、
//   崩溃重载循环）全部塞在 内核入口.c 里，后果有二：
//     ① 内核入口里出现了"用户态知识"（哪个包、什么路径、怎么托管），
//        读代码的人分不清哪部分是内核职责、哪部分是用户态策略；
//     ② 模块转存与注册被排进了驱动探测之前的关键路径 —— 用户态的东西
//        挤占内核初始化窗口。
//
//   现在：kernel_main 只做到"初始化完成"这条横幅，然后把控制权交给本文件。
//   本文件的输入只有一个 —— 内核命令行 init=<模块路径>；内核仍然不认识
//   "桌面""终端"这些名字，它们一视同仁，都是"要被加载的一个模块"。
//
//   顺序保证（用户的要求）：模块字节转存 → VFS 注册 → 执行 init，全部发生在
//   横幅之后。转存之所以还不能再往后拖，是因为应用镜像就落在 __mb2_stage
//   那段地址上，必须在第一次装载应用之前把字节搬走。
// ============================================================================

#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>
#include <string.h>
#include "Aura内核唯一总契约头.h"
#include "Aura内核接口.h"
#include "multiboot2.h"

/* ---- 内核侧提供的事实（引导器交进来的模块表与命令行） ---- */
extern struct mb2_module g_mb2_modules[];
extern int              g_mb2_module_count;
extern bool             cmdline_has(const char *cmd, const char *key);

/* ---- 用户态装载服务（aura加载器.c） ---- */
extern int      run_user_app_body(const char *path, int argc, char **argv);
extern int      run_user_app_sync(const char *path, int argc, char **argv);
extern uint32_t run_app_as_task(const char *path, int argc, const char **argv, int pri);
extern int      app_task_alive(uint32_t tid);
extern int      app_task_result(uint32_t tid);

/* ---- 延迟驱动探测（驱动接口与管理.c） ---- */
extern int aura_drivers_init_deferred(void);

/* 取出 init=<模块路径>; 返回静态缓冲(启动期一次性使用)。
   实现与原 内核入口.c 中的版本逐字一致，只是搬了位置。 */
static const char *boot_init_path(void) {
    extern char g_boot_cmdline[512];
    static char path[192];
    const char *p = g_boot_cmdline;
    while (p && *p) {
        while (*p == ' ' || *p == '\t') p++;
        if (strncmp(p, "init=", 5) == 0) {
            const char *s = p + 5;
            int n = 0;
            while (*s && *s != ' ' && *s != '\t' && n < (int)sizeof(path) - 1)
                path[n++] = *s++;
            path[n] = '\0';
            return n > 0 ? path : NULL;
        }
        while (*p && *p != ' ' && *p != '\t') p++;
    }
    return NULL;
}

/* 内核初始化阶段还需要知道"要启动谁/是否无窗口"（用于导出 term_is_headless、
   决定是否隔离 BSP 等），但不该再自己解析一遍命令行 —— 解析只有这一处实现。 */
const char *用户态_init路径(void) {
    return boot_init_path();
}
bool 用户态_无窗口(void) {
    return cmdline_has(g_boot_cmdline, "headless=1") || !boot_init_path();
}

/* 串口直写（只走 COM1，不经 fbcon/printk）。
   用途：定位"横幅之后什么都没有"这类故障 —— 若连 printk 都没出来，说明卡在
   printk 之前的路径上；只有绕过整条控制台栈，才能在串口里留下痕迹。 */
static void serial_raw(const char *s) {
    extern int dbg_putchar(int c);
    while (s && *s) dbg_putchar(*s++);
}

/* 任务化宿主：把 init 作为调度任务运行，本任务只按退出码重载。
   逐次重载是因为用户态程序可能崩；内核不替它判断"该不该重来"。 */
static void init_as_task(void *arg) {
    (void)arg;
    /* 启动时序标记：用来区分"任务没被派发"和"派发了但卡在加载" */
    printk("[形态] init任务开始\n");
    const char *path = boot_init_path();
    if (!path) {
        printk("[应用层] 未指定 init=<模块路径>, 不启动用户态程序\n");
        for (;;) { sched_yield(); }
    }
    printk("[BOOT] 启动用户态程序: %s\n", path);
    /* 任务化宿主的清屏请求：真正清屏在加载器里、进应用之前执行，
       那里 [TASK]/[ELF]/[地址空间]/[RING3] 都打完了，清一次才是干净首帧。 */
    {
        extern int g_boot_clear_pending;
        g_boot_clear_pending = 1;
    }
    int retry = 0;
    for (;;) {
        uint32_t tid = run_app_as_task(path, 0, NULL, 0);
        int r;
        if (tid) {
            /* 延迟驱动探测：应用任务已经跑起来（首帧由它在别的核
               上绘制），本任务本来也只是在等它退出，正好在这里把 USB/网络补探测。
               为什么不用独立任务：实测 sched_add_task(1004, 1, ...) 创建成功
               返回 0，但任务体从未执行（连第一行串口标记都没有）；而本任务
               是确定会被调度的。先绕开这个未定位的调度问题，行为等价。 */
            static int deferred_done;
            if (!deferred_done) {
                deferred_done = 1;
                /* 【诊断】这里原先先 sched_sleep_ms(300) 让应用画首帧，
                   实测延迟探测从此再也不出现（连任务开始标记都没有）。现在先去掉
                   睡眠，直接补探测，把"sched_sleep_ms 不醒"这个变量隔离出来；
                   探测日志只走串口，不会糊到界面上。 */
                printk("[BOOT] 延迟驱动探测开始\n");
                (void)aura_drivers_init_deferred();
                printk("[BOOT] 延迟驱动探测结束\n");
            }
            /* 【取证·调度器保持纯粹】睡眠相关的取证放在调用侧，
               不在 Aura调度引擎.c 里加任何东西。三次串口标记足以区分：
                 · 有「sleep 前」立刻有「sleep 后」 → 调度_睡眠 早退(空操作)
                 · 有「sleep 前」永远没有「sleep 后」 → 睡了不醒
                 · 一条都没有 → app_task_alive 返回 0，循环根本没进 */
            {
                static int slept_once = 0;
                int alive = app_task_alive(tid);
                if (!slept_once) {
                    slept_once = 1;
                    serial_raw(alive ? "[形态] 等待循环: alive=1\n"
                                     : "[形态] 等待循环: alive=0(跳过)\n");
                }
                while (app_task_alive(tid)) {
                    if (slept_once == 1) {
                        slept_once = 2;
                        serial_raw("[形态] sleep 前\n");
                        sched_sleep(1);
                        serial_raw("[形态] sleep 后\n");
                    } else {
                        sched_sleep(1);
                    }
                }
            }
            r = app_task_result(tid);
        } else {
            /* 任务化不可用(任务表满/分配失败): 本任务体内执行, 保证可用性不降级 */
            r = run_user_app_body(path, 0, NULL);
        }
        if (r == 0) {
            retry = 0;
            printk("[BOOT] %s 已退出, 重新加载...\n", path);
        } else {
            retry++;
            if (retry == 1 || (retry % 5) == 0)
                printk("[BOOT] %s 异常退出(码 %d), 已重载 %d 次\n", path, r, retry);
        }
    }
}

/* ============================================================================
 * 唯一对外入口：内核初始化完成之后，由 kernel_main 调用一次。
 * ----------------------------------------------------------------------------
 * headless=1（引导菜单的桌面/终端项都用它）→ BSP 主线同步跑 init，独占帧缓冲；
 * 否则 → 把 init 交给调度器当任务跑，BSP 回调度循环。
 * 两种模式都不返回：headless 在内部死循环，任务化在最后返回给调用方去跑
 * sched_run（那里才是真正的"交出控制权"）。
 * ==========================================================================*/
void 用户态引导(void) {
    /* ① 用户态载荷落位：模块【字节】的转存已在阶段8（调度器启动前）完成，
       这里只做"注册进 VFS"。
       为什么不在这里转存：实测在初始化完成后从 BSP 主线做大块 kmalloc，
       第四次申请(1.2MB)会挂死（串口停在 [形态] 分配前 #3）。同一段代码在
       调度器启动前拷 5.7MB 字库毫无问题 —— 说明问题在"非任务上下文 + 大块
       分配"这条路径上，与注册无关。先按已知可用的顺序，把该缺陷单独留待定位。 */
    serial_raw("[形态] 注册开始\n");
    {
        extern void install_iso_apps(void);
        install_iso_apps();
    }
    serial_raw("[形态] 注册完成\n");

    const char *init_path = boot_init_path();
    bool headless = cmdline_has(g_boot_cmdline, "headless=1") || !init_path;

    if (!headless) {
        /* 任务化宿主【主线保活】
           实测：直接 sched_add_task 之后 `[形态] 创建完成` 永远不打印 ——
           BSP 主线在返回瞬间被时钟中断切进了刚建好的 init 任务（此时
           本核->当前 为空，调度_运行 直接挑一个任务切走，连抢占模式都不看），
           主线栈被永久放弃，内核主循环再也进不去。
           上一版用 调度_设抢占模式(2)/恢复(0) 包住创建，但"恢复"那行同样执行
           不到，系统永久停在抢占关闭状态，连 调度_抢占点 也一起失效。
           改为关中断完成创建：tick 打不进来，主线必定走到下面的 sti。
           调度_建任务 内部只恢复它进来时看到的标志，所以 cli 会保持生效。 */
        serial_raw("[形态] 创建 init 任务\n");
        /* 用"同步宿主执行流"把整个引导窗口合上：tick 看到本核处于该状态就
           不驱动调度，主线因此不会被"本核->当前 为空时直接挑任务切走"这条
           路径吃掉。实测仅靠关中断不够——sti 之后到打印之前的那一瞬间
           仍可能被 tick 切走（[形态] 创建完成 依旧不出现）。 */
        {
            extern void sched_sync_host_enter(uint32_t cpu);
            extern void sched_sync_host_leave(uint32_t cpu);
            extern uint32_t 平台_当前核(void);
            uint32_t 本核 = 平台_当前核();
            sched_sync_host_enter(本核);
            unsigned long 标志;
            __asm__ __volatile__("pushfq; popq %0; cli" : "=r"(标志) :: "memory");
            sched_add_task(1003, 0, init_as_task, NULL);
            __asm__ __volatile__("pushq %0; popfq" :: "r"(标志) : "memory");
            serial_raw("[形态] 创建完成\n");
            sched_sync_host_leave(本核);
        }
        return;
    }

    /* ---- headless：BSP 主线同步执行 init，等价 /sbin/init ---- */
    if (!init_path) {
        printk("[KERNEL] 无窗口模式但未指定 init=<模块路径>, 内核驻留\n");
        for (;;) { sched_yield(); }
    }
    if (cmdline_has(g_boot_cmdline, "noinit=1")) {
        printk("[KERNEL] noinit=1 诊断模式: 不加载用户态程序, 内核驻留观察\n");
        for (;;) { sched_yield(); }
    }
    fbcon_clear();
    /* 无窗口模式没有"界面就绪"这个时间点，而且 BSP 接下来会同步跑 init
       （单核时后台任务根本没机会跑），所以这里直接同步补探测。
       日志走串口，正是无窗口模式的主输出通道。 */
    printk("[BOOT] 无窗口模式：同步补探测延迟驱动\n");
    (void)aura_drivers_init_deferred();

    int init_retry = 0;
    printk("[BOOT] 同步宿主执行 init=%s\n", init_path);
    for (;;) {
        /* init 是宿主线程程序，必须同步执行：用 run_user_app 会把它任务化后
           立即返回 0，本循环会把 0 当成"已退出"并疯狂重载。 */
        int r = run_user_app_sync(init_path, 0, NULL);
        if (r == 0) {
            init_retry = 0;
            printk("\n[应用层] %s 已退出, 重新加载...\n", init_path);
        } else {
            init_retry++;
            if (init_retry == 1 || (init_retry % 5) == 0)
                printk("\n[应用层] %s 异常(码 %d), 已重载 %d 次, 继续尝试...\n",
                       init_path, r, init_retry);
        }
    }
}
