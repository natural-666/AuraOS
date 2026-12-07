/* ============================================================================
 * 调度接口.h —— 调度对外接口的英文旧名 → 引擎中文实现 的统一别名层
 * ----------------------------------------------------------------------------
 * 背景：Aura调度引擎.c 已把对外接口整体中文化(调度_*)，
 * 但其它内核模块(加载器/入口/自检/文件系统/显示/中断/IPC 等)、契约头、
 * 内核导出符号表、以及用户态 .aua 二进制，仍按旧英文名(sched_* 与 sec_task_caps)
 * 调用 —— 引擎里已无这些英文符号，链接整体断链。
 *
 * 处置：这里用预处理宏把英文标识符统一映射到中文实现。要点：
 *   1) 宏只替换标识符 token，不碰字符串字面量 ⇒ 内核导出符号表 g_kernel_exports
 *      里的键仍是英文(用户态 .aua 按英文名解析不变)，值经宏替换后自动指向中文实现。
 *   2) 签名以引擎中文定义为唯一真值源：任何参数/返回类型不一致会在编译期
 *      暴露(重复声明冲突/参数不匹配)，而不是链接后静默错位。
 *   3) 本头刻意【不含】printk/契约类型等重量依赖，可被 驱动文件(x86-64)/Aura显示.c
 *      这类"有意不 include 契约头"的编译单元单独包含。
 *
 * 后续清理方向：把各模块调用点逐步改写为中文名后，本头可整段删除。
 * ==========================================================================*/
#ifndef AURA_SCHED_INTERFACE_H
#define AURA_SCHED_INTERFACE_H

/* ---- 任务管理 ---- */
#define sched_add_task            调度_建任务
#define sched_add_task_caps       调度_建任务_带能力
#define sched_del_task            调度_删任务
#define sched_run                 调度_运行
#define sched_task_yield          调度_让出
#define sched_sleep               调度_睡眠
#define sched_sleep_ms            调度_睡眠毫秒
#define sched_wake                调度_唤醒
#define sched_wake_blocked        调度_唤醒阻塞
#define sched_block_self          调度_阻塞自身
#define sched_isolate             调度_隔离核
#define sched_set_priority        调度_设优先级

/* ---- 初始化 / 引导 ---- */
#define sched_init                调度_初始化
#define sched_bootstrap_complete  调度_引导完成

/* ---- 信息查询 / 枚举 ---- */
#define sched_task_count          调度_任务数
#define sched_ready_count         调度_就绪负载      /* 全局就绪总数(跨核求和) */
#define sched_ready_global        调度_全局就绪
#define sched_ctx_switches        调度_切换计数
#define sched_cpu_count           调度_核数
#define sched_enum_tasks          调度_枚举任务
#define sched_invariant_count     调度_不变量数
#define sched_next_deadline_us    调度_下次醒时微秒
#define sched_current_task        调度_当前任务
#define sched_current_tid         调度_当前任务号
#define sched_current_tgid        调度_当前组号
#define sched_task_exists         调度_任务存在

/* ---- 阻塞同步原语 ---- */
#define sched_mutex_create        调度_互斥_建
#define sched_mutex_destroy       调度_互斥_销
#define sched_mutex_lock          调度_互斥_加锁
#define sched_mutex_unlock        调度_互斥_解锁
#define sched_cond_create         调度_条件_建
#define sched_cond_destroy        调度_条件_销
#define sched_cond_wait           调度_条件_等待
#define sched_cond_signal         调度_条件_发
#define sched_cond_broadcast      调度_条件_广播

/* ---- 能力位(安全层 TCB 字段访问封装，实现已中文化为 任务能力位) ---- */
#define sec_task_caps             任务能力位

#endif /* AURA_SCHED_INTERFACE_H */
