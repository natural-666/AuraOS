/* ============================================================================
 * AuraABI.h — 本文件是【生成副本】，请勿手改！
 * ----------------------------------------------------------------------------
 * 权威定义源：内核源码/AuraABI.h
 * 同步方式  ：python3 scripts/sync_abi.py
 * 校验方式  ：python3 scripts/sync_abi.py --check
 *
 * 【为什么要有副本而不是直接 include】
 *   内核源码/ 与用户态源码/ 是两套独立构建（不同 CFLAGS、不同链接基址、
 *   历史上没有共享 include 路径）。引入共享路径要改两个 Makefile 的搜索
 *   路径，风险大于收益，故采用"权威文件 + 生成副本"。
 *   为防漂移，副本带权威文件的【内容指纹】，构建期会被校验。
 * ==========================================================================*/
/* 权威内容指纹: 18f35878f8030973 */
/* ============================================================================
 * AuraABI.h — 内核/用户态 ABI 契约的【单一权威定义源】
 * ----------------------------------------------------------------------------
 * 【为什么要有这个文件】
 *   在这之前，同一份 ABI 号表在【三处】各自硬编码：
 *     · 内核内核源码/aura加载器.c        #define AURA_SYS_PUTS 0x5000
 *     · 用户态 用户态源码/libc/ulib.h          #define AURA_SYS_PUTS 0x5000
 *     · 用户态 用户态源码/libc/ulinux.h        #define HD_SYS_PUTS     0x5000L
 *   三份内容当时恰好一致，但【没有任何机制保证它们不漂移】。
 *   一旦有人只改一处，症状是"应用发的号内核不认"或反过来 —— 这类 bug
 *   极难定位，而且往往在很久以后才发作。
 *
 *   更根本的问题：ABI 号是【契约】，不是实现细节。契约应当只有一份定义。
 *   这与 Linux 的做法一致：syscall 号只在 include/uapi/asm-generic/unistd.h
 *   定义一次，内核与用户态共用（用户态经 glibc 的 sys/syscall.h 引用同一批号）。
 *
 * 【本文件的使用方式】
 *   它是【单一定义源】，但被【复制】到两处（内核与用户态各一份），原因：
 *     · 内核源码目录与用户态源码目录是两套独立构建（不同 CFLAGS、不同基址），
 *       历史上没有共享 include 路径；
 *     · 引入共享 include 路径要改两个 Makefile 的搜索路径，风险大于收益。
 *   为了不让"复制"退化成"漂移"，配套两重保障：
 *     ① 本文件头部的【版本指纹】（ABI_SIG）—— 两处必须完全相同；
 *     ② 用户态源码/libc/AuraABI.h 是【生成副本】，由工具同步，
 *        且工具会在构建期校验（见 scripts/check_abi.py 与 Makefile 的钩子）。
 *
 * 【契约纪律（不可违反）】
 *   1. 已发布的号【永不修改、永不复用】。要废弃某个号，就让它留在表里
 *      并如实返回 ENOSYS —— 这与 Linux 的"我们从不破坏用户态"同一原则。
 *   2. 新号只能【追加】，且不得与既有号冲突。
 *   3. 号的语义（参数个数/含义）同样是契约 —— 改了要当作新号追加。
 * ==========================================================================*/
#ifndef AURA_ABI_H
#define AURA_ABI_H

/* ============================================================================
 * ABI 版本指纹
 * ----------------------------------------------------------------------------
 * 每次改动本文件的号表（新增/废弃），都要改动这个指纹。
 * scripts/check_abi.py 会比对内核侧与用户态侧两份副本的指纹是否一致 ——
 * 不一致即构建失败。这样"复制"就不会悄悄变成"漂移"。
 * ==========================================================================*/
#define AURA_ABI_SIG  "hdabi-2026.10.03-1"

/* ============================================================================
 * Aura原生 ABI（本项目私有，与 Linux 号段 0..~450 刻意分开）
 * ----------------------------------------------------------------------------
 * 为什么用 0x5000 段：Linux 的号在同一区间内会持续增长（现已到 450+），
 *   若我们用小号，将来接 Linux 号时会冲突。0x5000 之上留出足够空间，
 *   且一眼能看出"这是Aura自己的号"。
 * 参数约定：a0/a1/a2 三个寄存器（历史约定，见 aura_syscall）。
 *   新增号若需要更多参数，用 aura_syscall6（6 参）。
 * ==========================================================================*/
#define AURA_SYS_PUTS           0x5000L   /* a0=const char*          输出字符串 */
#define AURA_SYS_SNPRINTF       0x5001L   /* a0=buf a1=size a2=fmt   内核代格式化 */
#define AURA_SYS_KMALLOC        0x5002L   /* a0=size                 -> 内核堆地址 */
#define AURA_SYS_KFREE          0x5003L   /* a0=ptr                  释放 */
#define AURA_SYS_GETTIME        0x5004L   /* a0=uint64* ms 出参取毫秒时间 */
#define AURA_SYS_TASK_YIELD     0x5005L   /* 无参让出 CPU */
#define AURA_SYS_EXIT           0x5006L   /* a0=code                 退出（长跳回加载器） */
#define AURA_SYS_MSLEEP         0x5007L   /* a0=ms                   睡眠 */
#define AURA_SYS_SVC_REGISTER   0x5008L   /* a0=name a1=handler      注册服务 */
#define AURA_SYS_SVC_UNREGISTER 0x5009L   /* a0=name                 注销服务 */
#define AURA_SYS_NET_RXDEQ      0x500A   /* a0=buf a1=cap -> a2=len 取网络包 */
#define AURA_SYS_NET_XMIT       0x500B   /* a0=buf a1=len           发网络包 */
/* a0=buf a1=len 按长度输出(二进制安全)。
 * 与 PUTS 的区别: PUTS 内核侧按 strlen 走, 数据里出现 0x00 就截断; 本调用不查 '\0',
 * 只认 len —— base64 -d / cat 二进制 / gunzip -c 等必须走这条路。 */
#define AURA_SYS_PUTN           0x500C

/* ============================================================================
 * Linux x86-64 syscall 号 —— 只列本内核【已实现】的那些
 * ----------------------------------------------------------------------------
 * 为什么也要在这里定义：用户态（ulinux.h）与内核（aura加载器.c 的 case 号）
 *   都用到这些号，同样必须同源。历史上两边各自写数字（如 `case 83:` 与
 *   `lx_mkdir` 里的 83），全靠人肉保持一致。
 *
 * 【只用宏名，不用 enum】原因：内核与用户态两套构建的 C 标准/告警级别不同，
 *   enum 的底层类型在不同编译器下可能不同；宏是纯文本替换，最可控。
 *   这与 Linux 的 __NR_* 用宏是一致的。
 * ==========================================================================*/
#define AURA_NR_read             0
#define AURA_NR_write            1
#define AURA_NR_open             2
#define AURA_NR_close            3
#define AURA_NR_stat             4
#define AURA_NR_fstat            5
#define AURA_NR_poll             7
#define AURA_NR_lseek            8
#define AURA_NR_mmap             9
#define AURA_NR_mprotect        10
#define AURA_NR_munmap          11
#define AURA_NR_brk             12
#define AURA_NR_rt_sigaction    13
#define AURA_NR_rt_sigprocmask  14
#define AURA_NR_rt_sigreturn    15
#define AURA_NR_ioctl           16
#define AURA_NR_pread64         17
#define AURA_NR_pwrite64        18
#define AURA_NR_readv           19
#define AURA_NR_writev          20
#define AURA_NR_access          21
#define AURA_NR_pipe            22
#define AURA_NR_select          23
#define AURA_NR_sched_yield     24
#define AURA_NR_shmat           29
#define AURA_NR_shmctl          30
#define AURA_NR_dup             32
#define AURA_NR_dup2            33
#define AURA_NR_nanosleep       35
#define AURA_NR_getpid          39
#define AURA_NR_socket          41
#define AURA_NR_connect         42
#define AURA_NR_accept          43
#define AURA_NR_sendto          44
#define AURA_NR_recvfrom        45
#define AURA_NR_sendmsg         46
#define AURA_NR_recvmsg         47
/* 48 号在 Linux 是 shutdown，不是 send（历史实现把 send 错放在这里，
   shutdown(fd,how) 于是被当成"从地址 how 发 a2 字节"）。send 请用
   sendto(44) 或 sendmsg(46)。 */
#define AURA_NR_shutdown        48
#define AURA_NR_bind            49
#define AURA_NR_listen          50
#define AURA_NR_getsockname     51
#define AURA_NR_socketpair      53
#define AURA_NR_clone           56
#define AURA_NR_fork            57
#define AURA_NR_vfork           58
#define AURA_NR_execve          59
#define AURA_NR_exit            60
#define AURA_NR_wait4           61
#define AURA_NR_kill            62
#define AURA_NR_uname           63
#define AURA_NR_shmdt           67
#define AURA_NR_shmget          68
#define AURA_NR_fcntl           72
#define AURA_NR_fsync           74
#define AURA_NR_getcwd          79
#define AURA_NR_chdir           80
#define AURA_NR_rename          82
#define AURA_NR_mkdir           83
#define AURA_NR_rmdir           84
#define AURA_NR_creat           85
#define AURA_NR_link            86
#define AURA_NR_unlink          87
#define AURA_NR_symlink         88
#define AURA_NR_readlink        89
#define AURA_NR_chmod           90
#define AURA_NR_chown           92
#define AURA_NR_gettimeofday    96
#define AURA_NR_getuid         102
#define AURA_NR_getgid         104
#define AURA_NR_geteuid        107
#define AURA_NR_getegid        108
#define AURA_NR_setpgid        109
#define AURA_NR_getppid        110
#define AURA_NR_setsid         112
#define AURA_NR_getpgid        121
#define AURA_NR_sigaltstack    131
#define AURA_NR_arch_prctl     158
#define AURA_NR_gettid         186
#define AURA_NR_time           201
#define AURA_NR_futex          202
#define AURA_NR_sched_setaffinity 203
#define AURA_NR_getdents64     217
#define AURA_NR_set_tid_address 218
#define AURA_NR_clock_gettime  228
#define AURA_NR_clock_nanosleep 230
#define AURA_NR_exit_group     231
#define AURA_NR_epoll_wait     232
#define AURA_NR_epoll_ctl      233
#define AURA_NR_tgkill         234
#define AURA_NR_openat         257
#define AURA_NR_newfstatat     262
#define AURA_NR_readlinkat     267
#define AURA_NR_pselect6       270
#define AURA_NR_ppoll          271
#define AURA_NR_set_robust_list 273
#define AURA_NR_timerfd_create 283
#define AURA_NR_eventfd        284
#define AURA_NR_timerfd_settime 286
#define AURA_NR_timerfd_gettime 287
#define AURA_NR_epoll_create1  291
#define AURA_NR_pipe2          293
#define AURA_NR_prlimit64      302
#define AURA_NR_getrandom      318
#define AURA_NR_rseq           334

/* ============================================================================
 * 号段划分（避免不同机制撞号）
 * ----------------------------------------------------------------------------
 *   0x000000 .. 0x000FFF  Linux 原生号（0..334+）
 *   0x100000 ..           事件对象句柄基址（eventfd/timerfd）
 *   0x200000 ..           管道句柄基址
 *   0x300000 ..           socketpair 句柄基址
 *   0x400000 ..           socket 句柄基址
 *   0x5000   .. 0x5FFF    Aura原生 ABI（本文件上半部分）
 * 新增机制必须【取新的段】，不得复用别人的段 —— 否则句柄会互相解释错。
 * ==========================================================================*/
#define AURA_FD_EVENT_BASE   0x100000
#define AURA_FD_PIPE_BASE    0x200000
#define AURA_FD_SPAIR_BASE   0x300000
#define AURA_FD_SOCKET_BASE  0x400000

#endif /* AURA_ABI_H */
