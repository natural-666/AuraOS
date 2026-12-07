/*
 * as/libc/term_kernel_stub.c
 * Stubs ONLY for GCC _FORTIFY_SOURCE / builtin check functions that are NOT
 * exported by the kernel symbol table.
 *
 * IMPORTANT: Do NOT define kernel-exported symbols here (kbd_read_char,
 * fbcon_*, sched_*, pkg_*, wm_*, sys_*, run_aura_app, desktop_start, ...).
 * Those are resolved at load time by aura加载器.c against the kernel export
 * table. If we define them as strong symbols, the linker bakes the stub into
 * the .aua and the loader skips re-resolution, leaving the module calling the
 * stub (-1 / 0) instead of the real kernel implementation.
 */

#include <stddef.h>
#include <stdint.h>
#include <stdarg.h>

/* ==== GCC _FORTIFY_SOURCE check functions (not in kernel export table) ==== */
void *__memcpy_chk(void *dest, const void *src, size_t n, size_t destlen) {
    (void)destlen;
    return __builtin_memcpy(dest, src, n);
}

/* : 补 __memset_chk —— 媒体库/浏览器在 -O1 下 memset 会被 glibc 头
   转成 fortify 版本, 缺失时加载期报"未解析符号: __memset_chk"。 */
void *__memset_chk(void *dest, int c, size_t n, size_t destlen) {
    (void)destlen;
    return __builtin_memset(dest, c, n);
}

/* : 补 __memmove_chk —— Aura图形渲染引擎 engine_js.o 引用它(glibc 头把
   memmove 转成 fortify 版), 桌面链入引擎后该符号成为桌面的未解析符号:
   内核导出表没有它 → 加载器按"重定位不完整"【拒绝加载整个桌面】。
   注意: 本函数必须排在其它 .o 之前参与链接(本文件已在 LIBC_OBJS 里)。 */
void *__memmove_chk(void *dest, const void *src, size_t n, size_t destlen) {
    (void)destlen;
    return __builtin_memmove(dest, src, n);
}

char *__strncat_chk(char *dest, const char *src, size_t n, size_t destlen) {
    (void)destlen;
    /* hand-rolled strncat to avoid pulling in libc strncat */
    char *d = dest;
    while (*d) d++;
    while (n && (*d++ = *src++)) n--;
    if (!n) *d = 0;
    return dest;
}

/* printf/snprintf/strncpy 的 fortify 检查版: 转发 ulib 的 vsnprintf/等价实现。
   桌面/浏览器等应用 .aua 用 <stdio.h> 编译时会生成对这几个符号的调用,
   内核导出表没有它们 → 必须由本 stub 在用户态兜底, 否则运行时跳 0 崩溃。 */
int vsnprintf(char *buf, size_t n, const char *fmt, va_list ap);
int printf(const char *fmt, ...);

int __printf_chk(int flag, const char *fmt, ...) {
    (void)flag;
    static char buf[2048];
    va_list ap; va_start(ap, fmt);
    int r = vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    printf("%s", buf);
    return r;
}

int __snprintf_chk(char *s, size_t n, int flag, size_t slen, const char *fmt, ...) {
    (void)flag; (void)slen;
    va_list ap; va_start(ap, fmt);
    int r = vsnprintf(s, n, fmt, ap);
    va_end(ap);
    return r;
}

char *__strncpy_chk(char *d, const char *s, size_t n, size_t dlen) {
    (void)dlen;
    size_t i = 0;
    while (i < n && s[i]) { d[i] = s[i]; i++; }
    while (i < n) d[i++] = 0;
    return d;
}

/* 桌面/窗口服务等 .aua 对 strcpy 编译出 __strcpy_chk 调用(栈溢出检查版),
   此前缺失导致加载器报"未解析符号: __strcpy_chk"且跳过 GOT 写入 → 运行时跳垃圾
   地址 → 加载器内 #GP → 崩溃任务粘死调度(启动非确定性/桌面冻结)。 */
char *__strcpy_chk(char *d, const char *s, size_t dlen) {
    (void)dlen;
    return __builtin_memcpy(d, s, __builtin_strlen(s) + 1);
}