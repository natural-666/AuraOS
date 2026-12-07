/* ============================================================================
 * ulinux.h — 用户态 Linux syscall 兼容层（号表 + 包装）
 * ----------------------------------------------------------------------------
 * 目标：让【照 Linux 常规方式编译的用户态程序】能直接跑，而不是要求每个程序
 *   都改写成本项目的 kapi_* 私有接口。
 *
 * 依据（Linux 经验，不使用其源码）：
 *   · 系统调用号就是 ABI 契约。内核已经按 Linux x86-64 的号实现了
 *     read/write/open/close/stat/fstat/lseek/mmap/mprotect/munmap/brk/
 *     getdents64/openat/newfstatat/arch_prctl/clock_gettime/... （见
 *     内核源码/aura加载器.c 的 aura_syscall_dispatch switch）。
 *   · 寄存器约定：rax=号，rdi/rsi/rdx/r10/r8/r9 = a0..a5，返回值 rax，
 *     负值 = -errno。与 Linux x86-64 完全一致。
 *   · 入口指令：`syscall`（0F 05）。内核在 CPL0 与 CPL3 两个特权级都会解码
 *     并分发，故同一份用户态代码在 ring0/ring3 都能跑 —— 这正是"边界不破"。
 *
 * 【为什么单独一份头文件，而不是塞进 ulib.h】
 *   ulib.h 里混着大量"内核导出符号"（kapi_* / wm_* / fbcon_*）的直接声明，
 *   那是本项目的【内部接口】，不是 ABI。兼容层必须只依赖 syscall 边界，
 *   这样才能在 ring3（无直接内核调用）下成立。把两者分开，边界才看得清。
 *
 * 【当前状态与缺口】
 *   已可用：文件读写/打开关闭/stat/lseek/目录遍历/mmap/mprotect/brk/
 *           arch_prctl/getpid/exit/clock_gettime/getrandom
 *   缺口  ：mkdir(83) / unlink(87) / chdir(80) / rename(82) / dup(32) /
 *           pipe(22) / nanosleep(35) / gettimeofday(96 已实现) /
 *           futex(202) / epoll(232...) / socket(41...) / rt_sigaction 真语义
 *   缺口处理原则：**先在用户态给出诚实降级**（返回 -ENOSYS 并记录），
 *     不假装成功 —— 假装成功会让上层产生难以定位的错乱（本项目已多次吃亏）。
 * ==========================================================================*/
#ifndef AURA_ULINUX_H
#define AURA_ULINUX_H

#include <stdint.h>
#include <stddef.h>

/* ==================== Aura原生 ABI（本项目私有，非 Linux） ====================
 * 【契约单一来源】这四个号段与全部号定义都来自 AuraABI.h ——
 *   该文件由 内核源码/AuraABI.h 同步生成（scripts/sync_abi.py），
 *   构建期由scripts/sync_abi.py --check 校验，漂移即失败。
 *   这里不再硬编码任何号值（历史上 ulib.h/ulinux.h/内核 三处各写一份）。 */
#include "AuraABI.h"

#define HD_SYS_PUTS        AURA_SYS_PUTS
#define HD_SYS_SNPRINTF    AURA_SYS_SNPRINTF
#define HD_SYS_KMALLOC     AURA_SYS_KMALLOC
#define HD_SYS_KFREE       AURA_SYS_KFREE
#define HD_SYS_GETTIME     AURA_SYS_GETTIME
#define HD_SYS_TASK_YIELD  AURA_SYS_TASK_YIELD
#define HD_SYS_EXIT        AURA_SYS_EXIT
#define HD_SYS_MSLEEP      AURA_SYS_MSLEEP
#define HD_SYS_SVC_REGISTER   AURA_SYS_SVC_REGISTER
#define HD_SYS_SVC_UNREGISTER AURA_SYS_SVC_UNREGISTER
#define HD_SYS_NET_RXDEQ      AURA_SYS_NET_RXDEQ
#define HD_SYS_NET_XMIT       AURA_SYS_NET_XMIT
#define HD_SYS_PUTN           AURA_SYS_PUTN

/* 契约纪律的编译期保障：核心号一旦被改动，这里立刻失败。 */
_Static_assert(AURA_SYS_PUTS == 0x5000L, "Aura原生 ABI 号不可改动（契约）");
_Static_assert(AURA_NR_read == 0, "Linux 号必须与 ABI 契约一致");
_Static_assert(AURA_NR_futex == 202, "Linux 号必须与 ABI 契约一致");


/* ============================================================================
 * Linux x86-64 syscall 号 —— 【契约单一来源】
 * ----------------------------------------------------------------------------
 * 这里不再逐个硬编码数字，全部来自 AuraABI.h（由 内核源码/AuraABI.h 同步）。
 * 为什么必须同源：内核的分发表里写的是 `case 83:` 这类数字，用户态这边写的是
 *   包装函数里的号 —— 两边曾经靠人肉保持一致。一旦漂移，症状是"应用发的号
 *   内核不认"（或反过来），极难定位。现在只有一份定义。
 * 命名保留 LX_ 前缀以免与其它头文件的名字冲突；值来自 AURA_NR_*。
 * ==========================================================================*/
#define LX_read             AURA_NR_read
#define LX_write            AURA_NR_write
#define LX_open             AURA_NR_open
#define LX_close            AURA_NR_close
#define LX_stat             AURA_NR_stat
#define LX_fstat            AURA_NR_fstat
#define LX_poll             AURA_NR_poll
#define LX_lseek            AURA_NR_lseek
#define LX_mmap             AURA_NR_mmap
#define LX_mprotect         AURA_NR_mprotect
#define LX_munmap           AURA_NR_munmap
#define LX_brk              AURA_NR_brk
#define LX_rt_sigaction     AURA_NR_rt_sigaction
#define LX_rt_sigprocmask   AURA_NR_rt_sigprocmask
#define LX_rt_sigreturn     AURA_NR_rt_sigreturn
#define LX_ioctl            AURA_NR_ioctl
#define LX_pread64          AURA_NR_pread64
#define LX_pwrite64         AURA_NR_pwrite64
#define LX_readv            AURA_NR_readv
#define LX_writev           AURA_NR_writev
#define LX_access           AURA_NR_access
#define LX_pipe             AURA_NR_pipe
#define LX_select           AURA_NR_select
#define LX_sched_yield      AURA_NR_sched_yield
#define LX_shmat            AURA_NR_shmat
#define LX_shmctl           AURA_NR_shmctl
#define LX_dup              AURA_NR_dup
#define LX_dup2             AURA_NR_dup2
#define LX_nanosleep        AURA_NR_nanosleep
#define LX_getpid           AURA_NR_getpid
#define LX_socket           AURA_NR_socket
#define LX_connect          AURA_NR_connect
#define LX_accept           AURA_NR_accept
#define LX_sendto           AURA_NR_sendto
#define LX_recvfrom         AURA_NR_recvfrom
#define LX_sendmsg          AURA_NR_sendmsg
#define LX_recvmsg          AURA_NR_recvmsg
#define LX_send             AURA_NR_send
#define LX_bind             AURA_NR_bind
#define LX_listen           AURA_NR_listen
#define LX_getsockname      AURA_NR_getsockname
#define LX_socketpair       AURA_NR_socketpair
#define LX_clone            AURA_NR_clone
#define LX_fork             AURA_NR_fork
#define LX_vfork            AURA_NR_vfork
#define LX_execve           AURA_NR_execve
#define LX_exit             AURA_NR_exit
#define LX_wait4            AURA_NR_wait4
#define LX_kill             AURA_NR_kill
#define LX_uname            AURA_NR_uname
#define LX_shmdt            AURA_NR_shmdt
#define LX_shmget           AURA_NR_shmget
#define LX_fcntl            AURA_NR_fcntl
#define LX_fsync            AURA_NR_fsync
#define LX_getcwd           AURA_NR_getcwd
#define LX_chdir            AURA_NR_chdir
#define LX_rename           AURA_NR_rename
#define LX_mkdir            AURA_NR_mkdir
#define LX_rmdir            AURA_NR_rmdir
#define LX_creat            AURA_NR_creat
#define LX_link             AURA_NR_link
#define LX_unlink           AURA_NR_unlink
#define LX_symlink          AURA_NR_symlink
#define LX_readlink         AURA_NR_readlink
#define LX_chmod            AURA_NR_chmod
#define LX_chown            AURA_NR_chown
#define LX_gettimeofday     AURA_NR_gettimeofday
#define LX_getuid           AURA_NR_getuid
#define LX_getgid           AURA_NR_getgid
#define LX_geteuid          AURA_NR_geteuid
#define LX_getegid          AURA_NR_getegid
#define LX_setpgid          AURA_NR_setpgid
#define LX_getppid          AURA_NR_getppid
#define LX_setsid           AURA_NR_setsid
#define LX_getpgid          AURA_NR_getpgid
#define LX_sigaltstack      AURA_NR_sigaltstack
#define LX_arch_prctl       AURA_NR_arch_prctl
#define LX_gettid           AURA_NR_gettid
#define LX_time             AURA_NR_time
#define LX_futex            AURA_NR_futex
#define LX_sched_setaffinity AURA_NR_sched_setaffinity
#define LX_getdents64       AURA_NR_getdents64
#define LX_set_tid_address  AURA_NR_set_tid_address
#define LX_clock_gettime    AURA_NR_clock_gettime
#define LX_clock_nanosleep  AURA_NR_clock_nanosleep
#define LX_exit_group       AURA_NR_exit_group
#define LX_epoll_wait       AURA_NR_epoll_wait
#define LX_epoll_ctl        AURA_NR_epoll_ctl
#define LX_tgkill           AURA_NR_tgkill
#define LX_openat           AURA_NR_openat
#define LX_newfstatat       AURA_NR_newfstatat
#define LX_readlinkat       AURA_NR_readlinkat
#define LX_pselect6         AURA_NR_pselect6
#define LX_ppoll            AURA_NR_ppoll
#define LX_set_robust_list  AURA_NR_set_robust_list
#define LX_timerfd_create   AURA_NR_timerfd_create
#define LX_eventfd          AURA_NR_eventfd
#define LX_timerfd_settime  AURA_NR_timerfd_settime
#define LX_timerfd_gettime  AURA_NR_timerfd_gettime
#define LX_epoll_create1    AURA_NR_epoll_create1
#define LX_pipe2            AURA_NR_pipe2
#define LX_prlimit64        AURA_NR_prlimit64
#define LX_getrandom        AURA_NR_getrandom
#define LX_rseq             AURA_NR_rseq

/* arch_prctl 子功能号（TLS 初始化必需：glibc 用 FS_BASE 找 TCB） */
#define LX_ARCH_SET_GS      0x1001
#define LX_ARCH_SET_FS      0x1002
#define LX_ARCH_GET_FS      0x1003
#define LX_ARCH_GET_GS      0x1004

/* errno（负值形式：内核返回 -errno） */
#define LX_EPERM    1
#define LX_ENOENT   2
#define LX_ESRCH    3
#define LX_EINTR    4
#define LX_EIO      5
#define LX_ENXIO    6
#define LX_EBADF    9
#define LX_EAGAIN   11
#define LX_ENOMEM   12
#define LX_EACCES   13
#define LX_EFAULT   14
#define LX_EBUSY    16
#define LX_EEXIST   17
#define LX_EXDEV    18
#define LX_ENODEV   19
#define LX_ENOTDIR  20
#define LX_EISDIR   21
#define LX_EINVAL   22
#define LX_ENFILE   23
#define LX_EMFILE   24
#define LX_ENOTTY   25
#define LX_EFBIG    27
#define LX_ENOSPC   28
#define LX_ESPIPE   29
#define LX_EROFS    30
#define LX_EPIPE    32
#define LX_ERANGE   34
#define LX_ENOSYS   38
#define LX_ENOTEMPTY 39
#define LX_EOPNOTSUPP 95

/* open 标志（Linux 值） */
#define LX_O_RDONLY   0
#define LX_O_WRONLY   1
#define LX_O_RDWR     2
#define LX_O_CREAT    0100
#define LX_O_EXCL     0200
#define LX_O_TRUNC    01000
#define LX_O_APPEND   02000
#define LX_O_DIRECTORY 0200000

/* ============================================================================
 * 底层：把 Linux 号打进内核。返回【负值即 -errno】，与 Linux 一致。
 * ==========================================================================*/
long aura_syscall6(long n, long a1, long a2, long a3, long a4, long a5, long a6);

static inline long lx_raw6(long n, long a1, long a2, long a3,
                           long a4, long a5, long a6) {
    return aura_syscall6(n, a1, a2, a3, a4, a5, a6);
}
static inline long lx_raw3(long n, long a1, long a2, long a3) {
    return aura_syscall6(n, a1, a2, a3, 0, 0, 0);
}
static inline long lx_raw1(long n, long a1) {
    return aura_syscall6(n, a1, 0, 0, 0, 0, 0);
}
static inline long lx_raw0(long n) {
    return aura_syscall6(n, 0, 0, 0, 0, 0, 0);
}

/* 是否失败：Linux 约定 -4095..-1 为 errno */
static inline int lx_is_err(long r) { return (unsigned long)r >= (unsigned long)-4095L; }
static inline long lx_err(long r)   { return lx_is_err(r) ? -r : 0; }

/* ==================== 文件与 I/O ==================== */

static inline long lx_read(int fd, void *buf, size_t n) {
    return lx_raw3(LX_read, fd, (long)buf, (long)n);
}
static inline long lx_write(int fd, const void *buf, size_t n) {
    return lx_raw3(LX_write, fd, (long)buf, (long)n);
}
static inline long lx_open(const char *path, int flags, int mode) {
    return lx_raw3(LX_open, (long)path, flags, mode);
}
static inline long lx_close(int fd) {
    return lx_raw1(LX_close, fd);
}
static inline long lx_lseek(int fd, long off, int whence) {
    return lx_raw3(LX_lseek, fd, off, whence);
}
static inline long lx_stat(const char *path, void *st) {
    return lx_raw3(LX_stat, (long)path, (long)st, 0);
}
static inline long lx_fstat(int fd, void *st) {
    return lx_raw3(LX_fstat, fd, (long)st, 0);
}
static inline long lx_openat(int dirfd, const char *path, int flags, int mode) {
    return lx_raw6(LX_openat, dirfd, (long)path, flags, mode, 0, 0);
}
static inline long lx_newfstatat(int dirfd, const char *path, void *st, int flags) {
    return lx_raw6(LX_newfstatat, dirfd, (long)path, (long)st, flags, 0, 0);
}
static inline long lx_getdents64(int fd, void *buf, size_t n) {
    return lx_raw3(LX_getdents64, fd, (long)buf, (long)n);
}
static inline long lx_access(const char *path, int mode) {
    return lx_raw3(LX_access, (long)path, mode, 0);
}
static inline long lx_getcwd(char *buf, size_t n) {
    return lx_raw3(LX_getcwd, (long)buf, (long)n, 0);
}
static inline long lx_writev(int fd, const void *iov, int n) {
    return lx_raw3(LX_writev, fd, (long)iov, n);
}
static inline long lx_fcntl(int fd, int cmd, long arg) {
    return lx_raw3(LX_fcntl, fd, cmd, arg);
}
static inline long lx_ioctl(int fd, unsigned long req, void *arg) {
    return lx_raw3(LX_ioctl, fd, (long)req, (long)arg);
}

/* ==================== 内存 ==================== */

static inline long lx_brk(void *addr) {
    return lx_raw1(LX_brk, (long)addr);
}
static inline long lx_mmap(void *addr, size_t len, int prot, int flags,
                           int fd, long off) {
    return lx_raw6(LX_mmap, (long)addr, (long)len, prot, flags, fd, off);
}
static inline long lx_munmap(void *addr, size_t len) {
    return lx_raw3(LX_munmap, (long)addr, (long)len, 0);
}
static inline long lx_mprotect(void *addr, size_t len, int prot) {
    return lx_raw3(LX_mprotect, (long)addr, (long)len, prot);
}

/* ==================== 进程/时间/杂项 ==================== */

static inline long lx_getpid(void)            { return lx_raw0(LX_getpid); }
static inline long lx_gettid(void)            { return lx_raw0(LX_gettid); }
static inline long lx_getuid(void)            { return lx_raw0(LX_getuid); }
static inline long lx_getgid(void)            { return lx_raw0(LX_getgid); }
static inline long lx_geteuid(void)           { return lx_raw0(LX_geteuid); }
static inline long lx_getegid(void)           { return lx_raw0(LX_getegid); }
static inline long lx_getppid(void)           { return lx_raw0(LX_getppid); }
static inline long lx_uname(void *buf)        { return lx_raw1(LX_uname, (long)buf); }
static inline long lx_time(long *t)           { return lx_raw1(LX_time, (long)t); }
static inline long lx_gettimeofday(void *tv, void *tz) {
    return lx_raw3(LX_gettimeofday, (long)tv, (long)tz, 0);
}
static inline long lx_clock_gettime(int clk, void *ts) {
    return lx_raw3(LX_clock_gettime, clk, (long)ts, 0);
}
static inline long lx_getrandom(void *buf, size_t n, unsigned int flags) {
    return lx_raw3(LX_getrandom, (long)buf, (long)n, (long)flags);
}
static inline long lx_arch_prctl(int code, unsigned long addr) {
    return lx_raw3(LX_arch_prctl, code, (long)addr, 0);
}
static inline long lx_set_tid_address(int *tidptr) {
    return lx_raw1(LX_set_tid_address, (long)tidptr);
}
static inline long lx_set_robust_list(void *head, size_t len) {
    return lx_raw3(LX_set_robust_list, (long)head, (long)len, 0);
}
static inline long lx_prlimit64(int pid, int res, const void *nw, void *old) {
    return lx_raw6(LX_prlimit64, pid, res, (long)nw, (long)old, 0, 0);
}
static inline long lx_rt_sigaction(int sig, const void *act, void *old, size_t sz) {
    return lx_raw6(LX_rt_sigaction, sig, (long)act, (long)old, (long)sz, 0, 0);
}
static inline long lx_rt_sigprocmask(int how, const void *set, void *old, size_t sz) {
    return lx_raw6(LX_rt_sigprocmask, how, (long)set, (long)old, (long)sz, 0, 0);
}
static inline long lx_tgkill(int tgid, int tid, int sig) {
    return lx_raw3(LX_tgkill, tgid, tid, sig);
}

/* 退出（不返回） */
static inline void lx_exit(int code) {
    lx_raw1(LX_exit_group, code);
    for (;;) __asm__ __volatile__("hlt");      /* 内核未接管时不要跑野代码 */
}
static inline void lx_exit_thread(int code) {
    lx_raw1(LX_exit, code);
    for (;;) __asm__ __volatile__("hlt");
}

/* ============================================================================
 * 缺口：内核尚未实现的 syscall —— 用户态【诚实报告】，不假装成功。
 * ----------------------------------------------------------------------------
 * 为什么不做"假成功"：返回 0 会让上层以为操作生效（例如 mkdir 成功），
 *   后续行为错乱且极难定位。返回 -ENOSYS 则上层能明确知道"这条路没实现"。
 * 为什么不在用户态自己模拟：
 *   mkdir/unlink 这类必须由【拥有文件系统的内核】执行，用户态无权改 VFS。
 *   若将来内核补上号 83/87/80/82，只需删掉这里的桩即可，调用点无需改动。
 * ==========================================================================*/
static inline long lx_mkdir(const char *path, int mode) {
    (void)path; (void)mode;
    return -(long)LX_ENOSYS;      /* TODO 内核补 case 83 后改为真实调用 */
}
static inline long lx_unlink(const char *path) {
    (void)path;
    return -(long)LX_ENOSYS;      /* TODO 内核补 case 87 */
}
static inline long lx_rmdir(const char *path) {
    (void)path;
    return -(long)LX_ENOSYS;      /* TODO 内核补 case 84 */
}
static inline long lx_chdir(const char *path) {
    (void)path;
    return -(long)LX_ENOSYS;      /* TODO 内核补 case 80 */
}
static inline long lx_rename(const char *a, const char *b) {
    (void)a; (void)b;
    return -(long)LX_ENOSYS;      /* TODO 内核补 case 82 */
}
static inline long lx_dup(int fd) {
    (void)fd;
    return -(long)LX_ENOSYS;
}
static inline long lx_pipe(int *fds) {
    (void)fds;
    return -(long)LX_ENOSYS;
}
static inline long lx_nanosleep(const void *req, void *rem) {
    (void)req; (void)rem;
    return -(long)LX_ENOSYS;      /* 可先用Aura原生 MSLEEP 近似，但语义不同 */
}
static inline long lx_futex(void *uaddr, int op, int val, const void *t, void *u2, int v3) {
    (void)uaddr; (void)op; (void)val; (void)t; (void)u2; (void)v3;
    return -(long)LX_ENOSYS;
}
static inline long lx_socket(int d, int t, int p) {
    (void)d; (void)t; (void)p;
    return -(long)LX_ENOSYS;      /* 网络栈有，但 socket 族 syscall 未接 */
}
static inline long lx_epoll_create1(int flags) {
    (void)flags;
    return -(long)LX_ENOSYS;
}

#endif /* AURA_ULINUX_H */
