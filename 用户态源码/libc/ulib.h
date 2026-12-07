/* ============================================================================
 * ulib.h — AuraOS 用户态 C 运行库（libc）头文件
 * ----------------------------------------------------------------------------
 * 接口收口后，本文件【不再包含任何内核接口声明】。
 * 内核与用户态的全部接口契约统一到:
 *     内核源码/Aura内核接口.h
 *
 * 【本文件现在只剩两类东西，都是用户态 libc 自己的，不属内核契约】
 *   1. libc 函数声明(kmalloc/printf/strlen/...): 由 libc/ulib.c 提供实现，
 *      它们在用户态有实打实的代码，不是内核导出符号的转发。
 *   2. aura_syscall / aura_syscall6: static inline 的 syscall 指令封装，
 *      属于【实现】而非声明，故不能随接口头一起搬走。
 *
 * 【应用怎么用】
 *     #include "libc/ulib.h"              // libc + syscall 封装
 *     #include "Aura内核接口.h"            // 内核接口契约(编译时加 -I../内核源码)
 *   多数应用两者都需要。契约头已自带 <stdint.h>/<stddef.h>/<stdbool.h>。
 * ==========================================================================*/

#ifndef ULIB_H
#define ULIB_H

#include <stddef.h>
#include <stdint.h>
#include <stdbool.h>

/* 内核与用户态的唯一接口契约(类型/常量/238 条原型)。
   编译用户态时由 Makefile 的 -I../内核源码 找到。 */
#include "Aura内核接口.h"

/* ---------------- 字符串/内存 (ulib.c 提供用户态实现) -------------------
 * 这些是标准 C 名字，用户态 libc 里有真实实现（不依赖内核/glibc）。
 * 声明集中在此，避免各 .c 文件隐式声明（隐式 int 返回值在 64 位下会截断指针，
 * 是"第三方库移植后莫名崩溃"的经典来源）。 */
void  *memcpy(void *d, const void *s, size_t n);
void  *memmove(void *d, const void *s, size_t n);
void  *memset(void *p, int v, size_t n);
int    memcmp(const void *a, const void *b, size_t n);
void  *memchr(const void *p, int c, size_t n);
size_t malloc_usable_size(void *p);   /* 堆实现提供（libc/堆.c） */
int    strcmp(const char *a, const char *b);
int    strncmp(const char *a, const char *b, size_t n);
char  *strncpy(char *d, const char *s, size_t n);
char  *strrchr(const char *s, int c);
char  *strstr(const char *h, const char *n);
size_t strcspn(const char *s, const char *rej);

/* ---------------- libc 基础接口 (ulib.c 提供用户态实现) ----------------- */
/* gfp_t / GFP_KERNEL 已由 Aura内核接口.h 定义(权威源是内核的 uint64_t,
   原先此处写的是 int, 与内核不一致)。kmalloc 的声明也在契约头里
   (内核导出的符号), 故此处不再重复 —— 只保留纯用户态 libc 函数。 */
void  kfree(void *p);
int   printf(const char *fmt, ...);
int   snprintf(char *buf, size_t n, const char *fmt, ...);
size_t strlen(const char *s);
char  *strcpy(char *d, const char *s);
char  *strchr(const char *s, int c);
char  *strcat(char *d, const char *s);
char  *strtok_r(char *str, const char *delim, char **saveptr);
void  msleep(uint32_t ms);
void  task_yield(void);
void  exit_app(int code);
uint64_t aura_gettime_ms(void);

/* [2026-09 统一通信接口] 原生直调内核的 kapi_* 包装(经内核导出表绑定)。
   这批是【用户态 libc 的包装函数】，实现在 libc/usys.c，故留在本文件。 */
extern void     kapi_puts(const char *s);
extern void     kapi_putn(const char *s, long len);   /* 按长度输出，不查 '\0'(二进制安全) */
extern void     kapi_eputs(const char *s);      /* stderr 版输出(2>/2>&1 可作用) */
extern void     kapi_msleep(uint32_t ms);
extern uint64_t kapi_gettime_ms(void);
extern void     kapi_exit(int code);
extern int      kapi_svc_register(const char *name, void *fn);
extern int      kapi_svc_unregister(const char *name);

/* [2026-09 阻塞同步原语] 替代忙等锁：句柄 u32（池内下标+1），0=无效。 */
extern uint32_t kapi_mutex_create(void);
extern int      kapi_mutex_destroy(uint32_t h);
extern int      kapi_mutex_lock(uint32_t h);
extern int      kapi_mutex_unlock(uint32_t h);
extern uint32_t kapi_cond_create(void);
extern int      kapi_cond_destroy(uint32_t h);
extern int      kapi_cond_wait(uint32_t cond_h, uint32_t mutex_h);
extern int      kapi_cond_signal(uint32_t cond_h);
extern int      kapi_cond_broadcast(uint32_t cond_h);

/* 收口注记: 本文件原有的 88 条内核接口原型
   (term_ / kbd_ / e1000e_ / fbcon_ / wm_get_ / sched_ / sys_ / app_ /
    run_ / kapi_gui_ 等)已全部迁入
   Aura内核接口.h 按类型分区，此处不再重复。同理原先的 PAGE_SIZE /
   KERN_INFO / SchedResult / SCHED_OK / printk 宏也已迁入契约头。 */

/* ---------------------------------------------------------------------------
 * 接口收口说明：以下内容【不在本文件】，全部在 Aura内核接口.h
 * ---------------------------------------------------------------------------
 *   - 内核兼容类型/宏(PAGE_SIZE / KERN_INFO / SchedResult / SCHED_OK)
 *   - 内核直调类原型 80 余条(term_ / kbd_ / e1000e_ / fbcon_ / wm_get_ 等)
 *   - 调度与文件系统原型 60 余条(sched_ / sys_ / app_ / run_ / fd_ / nr_)
 *   - printk -> printf 转发宏
 *   - AURA_SYS_* 号：权威源是 内核源码/AuraABI.h，本文件只 include 它。
 *     为什么必须单一权威源：这里曾经另抄一份，注释里对同一号给出了
 *     不同的参数编号（权威写 "a0=buf a1=cap"，副本写 "a1=buf a2=cap"）。
 *     核对 libc/usys.c 的实际调用 aura_syscall(SYS_PUTS, (long)s, 0, 0)
 *     与内核 aura加载器.c 的 regs[5]=rdi 可确认权威源的编号才对 ——
 *     两份手抄必然漂移，故只保留一份。
 *
 *   shell_start / aura_shell_main 属【终端模块自己实现】的入口
 *   (命令行源码/终端模块/Aura终端tty.c)，不是内核接口，故声明留在下方。
 * ------------------------------------------------------------------------- */
extern int   shell_start(void);
extern void  aura_shell_main(void);

/* 系统调用号的权威定义(Aura原生 ABI + Linux 兼容号 104 个) */
#include "AuraABI.h"

/* aura_syscall: AuraOS 用户态→内核 ABI。
 *
 * 【修正：注释与实现不一致的陈旧 bug】
 * 上面这段说明早就写明"应改用 syscall 指令"，但函数体一直是 `int $0x80` ——
 * 注释与实现背离，而这条 `int $0x80` 路径在 ring0 下是坏的：
 *   · 内核的 aura_syscall_asm 桩按【ring3 帧】读取寄存器
 *     （ring3 帧含 SS/RSP，共 40 字节；ring0 帧只有 RIP/CS/RFLAGS，24 字节），
 *     偏移差 16 字节 ⇒ 取到的"调用号"实际是栈里的返回地址/RFLAGS。
 *   实测（debin 应用）：[ELF] syscall 32518144 未支持 (a0=2048)
 *     32518144=0x1F00180 正是应用内的返回地址，2048=0x800 是 RFLAGS。
 *
 * 正确路径是 `syscall` 指令（0F 05）：
 *   · 在 CPL0 触发 #UD → 内核 aura_ud_dispatch 解码该指令并按 System V
 *     约定取 rax=号、rdi/rsi/rdx/r10/r8/r9=a0..a5；
 *   · 在 CPL3 触发 #GP → 同样解码分发（两个入口产生完全相同的参数视图）。
 *   即两个特权级共用同一条 ABI，这才是"同一份用户态代码在 ring0/ring3 都能跑"。
 *
 * 寄存器约定：rax=号, rdi=a0, rsi=a1, rdx=a2, r10=a3, r8=a4, r9=a5（Linux x86-64 同构）。
 * 返回值：rax；负值 = -errno。
 *
 * 说明：本函数只覆盖前 3 个参数（现有 kapi_* 最多用 3 个）。
 * 需要更多参数时用 aura_syscall6()。 */
static inline long aura_syscall(long n, long a1, long a2, long a3) {
    long ret;
    register long r10 __asm__("r10") = 0;
    register long r8  __asm__("r8")  = 0;
    register long r9  __asm__("r9")  = 0;
    __asm__ __volatile__ ("syscall"
        : "=a"(ret)
        : "a"(n), "D"(a1), "S"(a2), "d"(a3), "r"(r10), "r"(r8), "r"(r9)
        : "rcx", "r11", "memory");
    return ret;
}

/* 6 参数版本：供未来文件/内存类 syscall（openat/mmap 等）使用。
   为什么单独写一个而不是把上面改成 6 参：现有调用点全是 3 参，保持签名不变
   可避免改动几十处调用点（"改动面最小"优先）。 */
static inline long aura_syscall6(long n, long a1, long a2, long a3,
                                   long a4, long a5, long a6) {
    long ret;
    register long r10 __asm__("r10") = a4;
    register long r8  __asm__("r8")  = a5;
    register long r9  __asm__("r9")  = a6;
    __asm__ __volatile__ ("syscall"
        : "=a"(ret)
        : "a"(n), "D"(a1), "S"(a2), "d"(a3), "r"(r10), "r"(r8), "r"(r9)
        : "rcx", "r11", "memory");
    return ret;
}

#endif /* ULIB_H */
