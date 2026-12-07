/* capability.h —— 自检与安全权限 安全与权限：capability 位图定义
 * ============================================================================
 * 仅含"能力位"的宏定义, 不依赖任何具体类型(尤其不依赖 TaskTCB), 因此可被
 * Aura调度引擎.c(调度器, 自身是类型/函数的提供方, 不能 include Aura内核唯一总契约头.h)与
 * Aura内核唯一总契约头.h(含类型与函数声明)共同引用, 避免重复定义/漂移。
 *
 * 设计思路与 Linux 能力制(capability)对齐：MMU 负责硬隔离(每任务页表/U 位/ring3),
 * capability 负责"特权操作"的策略层授权。每个任务持一份能力位图(TaskTCB.caps),
 * 受保护操作在 syscall 入口与服务网关统一查 sec_cap_check。
 *   自研实现、仅参照思路、不抄 Linux 源码、不触犯 GPL。
 * ==========================================================================*/
#ifndef _AURA_CAPABILITY_H
#define _AURA_CAPABILITY_H

/* 能力位（按本内核实际敏感操作划分；uint32 足够 32 位） */
#define AURA_CAP_RAWIO     (1u << 0)   /* 端口I/O / MMIO 直接访问 */
#define AURA_CAP_SYS_ADMIN (1u << 1)   /* 全局管理兜底 */
#define AURA_CAP_SVC_REG   (1u << 2)   /* 注册/注销内核服务(向内核注入回调) */
#define AURA_CAP_MEM_MAP   (1u << 3)   /* 映射内核/高位内存区 */
#define AURA_CAP_TASK      (1u << 4)   /* 创建/终止任务与进程 */
#define AURA_CAP_IPC       (1u << 5)   /* 创建 IPC 对象(管道/socket/eventfd) */
#define AURA_CAP_SIGNAL    (1u << 6)   /* 发送信号 / 信号投递 */
#define AURA_CAP_MODULE    (1u << 7)   /* 加载 .aua 模块 */
#define AURA_CAP_DEBUG     (1u << 8)   /* 调试 / 追踪接口 */
#define AURA_CAP_NET       (1u << 9)   /* 网络配置类操作 */

#define AURA_CAP_FULL      (0xFFFFFFFFu)                                       /* 内核/可信任务：全部能力 */
/* 不可信用户应用默认集。
   【收紧】MODULE / DEBUG 已从 USER 移除：加载 `.hdun/.ml` 与
   内核跟踪不再对普通应用开放。系统组件（cm/、as/、run/、系统/、Aura*、
   软件包服务）由加载器 app_caps_for_path() 按路径授 FULL，因此终端、桌面、
   命令包（含 sudo/strace/crontab 等）功能不受影响；第三方应用保持受限集。 */
#define AURA_CAP_USER      (AURA_CAP_IPC | AURA_CAP_SIGNAL | AURA_CAP_TASK)

#endif /* _AURA_CAPABILITY_H */
