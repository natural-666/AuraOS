/* ============================================================================
 * ulib.c — AuraOS 用户态应用 C 运行库实现
 * ----------------------------------------------------------------------------
 * 把用户态应用对内核的访问收敛到 syscall 门 (int 0x80)。
 * 这是"应用软件不进内核"的核心: as/ 应用只链接本文件, 不链接任何内核 .o。
 *
 * 格式化器(snprintf/printf)在用户态本地实现(极简, freestanding 安全),
 * 不依赖内核; 仅 kmalloc/kfree/gettime/yield/exit/msleep 走 syscall。
 * ==========================================================================*/

#include "ulib.h"
#include <stdarg.h>

/* ---------------- 极简内核态安全 snprintf (用户态本地实现) ---------------- */
static void ulib_itoa(char *buf, unsigned long long v, int base, bool upper) {
    char tmp[24]; int i = 0;
    if (v == 0) tmp[i++] = '0';
    while (v) { int d = v % base; v /= base;
        tmp[i++] = (char)((d < 10) ? ('0' + d) : (upper ? ('A' + d - 10) : ('a' + d - 10))); }
    while (i) *buf++ = tmp[--i];
    *buf = '\0';
}

/* 带宽度/填充地输出一段文本。
   新增: 原 vsnprintf 不支持宽度与 0 填充 —— 任务栏时钟写
   snprintf(buf, "%02d:%02d", h, m) 时 '0' 被当普通字符原样输出, 界面显示成
   "02d:02d"。这里统一补上(带符号数字的 0 填充把符号放在最前: -05 而非 0-5)。 */
static void ulib_out(char **po, char *end, int *plen,
                     const char *s, int slen, int width, int zero, int left) {
    int pad = (width > slen) ? width - slen : 0;
    /* 符号(+-)要留在补零之前 */
    if (zero && slen > 1 && (s[0] == '-' || s[0] == '+')) {
        if (*po < end) **po = s[0];
        (*po)++; (*plen)++;
        s++; slen--;
    }
    if (!left)
        for (int i = 0; i < pad; i++) { if (*po < end) **po = zero ? '0' : ' '; (*po)++; (*plen)++; }
    for (int i = 0; i < slen; i++) { if (*po < end) **po = s[i]; (*po)++; (*plen)++; }
    if (left)
        for (int i = 0; i < pad; i++) { if (*po < end) **po = ' '; (*po)++; (*plen)++; }
}

int vsnprintf(char *buf, size_t n, const char *fmt, va_list ap) {
    int len = 0; const char *p = fmt; char *o = buf;
    char *end = buf + ((n > 0) ? (n - 1) : 0);
    char tmp[32];
    while (*p) {
        if (*p != '%') { if (o < end) *o = *p; o++; len++; p++; continue; }
        p++;
        /* flags('0'=补零 / '-'=左对齐) + 宽度: 支持 "%02d" "%04x" "%-6s" */
        int zero = 0, left = 0, width = 0, guard = 0;
        while ((*p == '0' || *p == '-') && guard++ < 4) {
            if (*p == '0') zero = 1; else left = 1;
            p++;
        }
        while (*p >= '0' && *p <= '9' && guard++ < 12) { width = width * 10 + (*p - '0'); p++; }
        if (zero) left = 0;                    /* 同时给 0 与 '-': 以补零为准 */

        /* 长度修饰符 —— 必须接受标准 C 的 l/ll/z/j/t/h/hh。
           原实现完全不解析它们, 于是 "%lu" 落到下面"未支持的转换: 原样输出"
           分支: 屏幕上出现字面 "lu" 且数值丢失(实测 `内存` 打印 "lu  lu  lu",
           df/lsof/iotop 等 20 余处同样乱码)。而各数字分支本就按 long/
           unsigned long 取参(本平台 64 位) —— 所以 l/ll/z/j/t 只需【跳过】;
           h/hh 需按 short/char 截断, 记入 lmod。 */
        int lmod = 0;                          /* 0=不截断, 1=short, 2=char */
        while (*p == 'l' || *p == 'h' || *p == 'z' || *p == 'j' || *p == 't') {
            if (*p == 'h') lmod = (lmod == 1) ? 2 : 1;
            p++;
        }

        int sl = 0;
        if (*p == 's') {
            const char *s = va_arg(ap, const char*); if (!s) s = "(null)";
            while (s[sl]) sl++;
            ulib_out(&o, end, &len, s, sl, width, 0, left); p++;
        } else if (*p == 'c') {
            tmp[0] = (char)va_arg(ap, int);
            ulib_out(&o, end, &len, tmp, 1, width, 0, left); p++;
        } else if (*p == 'd' || *p == 'i') {
            long v = va_arg(ap, long);
            if (lmod == 1) v = (short)v; else if (lmod == 2) v = (signed char)v;
            if (v < 0) { tmp[0] = '-'; ulib_itoa(tmp + 1, (unsigned long long)(-v), 10, false); }
            else       { ulib_itoa(tmp, (unsigned long long)v, 10, false); }
            while (tmp[sl]) sl++;
            ulib_out(&o, end, &len, tmp, sl, width, zero, left); p++;
        } else if (*p == 'u') {
            unsigned long v = va_arg(ap, unsigned long);
            if (lmod == 1) v = (unsigned short)v; else if (lmod == 2) v = (unsigned char)v;
            ulib_itoa(tmp, v, 10, false);
            while (tmp[sl]) sl++;
            ulib_out(&o, end, &len, tmp, sl, width, zero, left); p++;
        } else if (*p == 'o') {                    /* 八进制(改权限消息用) */
            unsigned long v = va_arg(ap, unsigned long);
            if (lmod == 1) v = (unsigned short)v; else if (lmod == 2) v = (unsigned char)v;
            ulib_itoa(tmp, v, 8, false);
            while (tmp[sl]) sl++;
            ulib_out(&o, end, &len, tmp, sl, width, zero, left); p++;
        } else if (*p == 'x' || *p == 'X') {
            unsigned long long v = va_arg(ap, unsigned long long);
            if (lmod == 1) v = (unsigned short)v; else if (lmod == 2) v = (unsigned char)v;
            ulib_itoa(tmp, v, 16, *p == 'X');
            while (tmp[sl]) sl++;
            ulib_out(&o, end, &len, tmp, sl, width, zero, left); p++;
        } else if (*p == 'p') {
            unsigned long long v = va_arg(ap, unsigned long long);
            tmp[0] = '0'; tmp[1] = 'x';
            ulib_itoa(tmp + 2, v, 16, false);
            while (tmp[sl]) sl++;
            ulib_out(&o, end, &len, tmp, sl, width, 0, left); p++;
        } else if (*p == '%') {
            if (o < end) *o = '%'; o++; len++; p++;
        } else if (*p) {                       /* 未支持的转换: 原样输出 */
            if (o < end) *o = *p; o++; len++; p++;
        }
    }
    /* 结尾符写在容量内(原实现 o 可能已越过 n-1 → 越界写 1 字节) */
    if (n > 0) { char *t = (o <= end) ? o : end; *t = '\0'; }
    return len;
}

int snprintf(char *buf, size_t n, const char *fmt, ...) {
    va_list ap; va_start(ap, fmt);
    int r = vsnprintf(buf, n, fmt, ap);
    va_end(ap);
    return r;
}

int printf(const char *fmt, ...) {
    static char buf[2048];
    va_list ap; va_start(ap, fmt);
    int r = vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    /* 按长度输出: printf("%c", 0) 之类的数据字节不再让整行从 0x00 处截断。
       vsnprintf 至少保留 n-1 字节，r 可能 > n-1(被截断)，故取二者较小值。 */
    int n = (r > (int)sizeof(buf) - 1) ? (int)sizeof(buf) - 1 : r;
    if (n > 0) kapi_putn(buf, n);
    return r;
}

/* kmalloc/kfree 不再在此定义——同名内核符号经导出表绑定(见 ulib.h extern),
   避免 wrapper 与内核符号名冲突; 应用 `kmalloc(size,flags)` 直接 call 内核实现。 */

void msleep(uint32_t ms) {
    kapi_msleep(ms);
}

void task_yield(void) {
    sched_yield();
}

void exit_app(int code) {
    kapi_exit(code);
    for (;;) __asm__ __volatile__("hlt");
}

uint64_t aura_gettime_ms(void) {
    return kapi_gettime_ms();
}

/* ---------------- 极简 string/mem 实现 (freestanding, 不依赖内核) ---------------- */
size_t strlen(const char *s) { size_t n = 0; while (s[n]) n++; return n; }
int    strcmp(const char *a, const char *b) {
    while (*a && *a == *b) { a++; b++; }
    return (unsigned char)*a - (unsigned char)*b;
}
int    strncmp(const char *a, const char *b, size_t n) {
    /* 【修复】旧写法 `while (n-- && ...)` 在"前 n 字节完全相同"时
     * 会把 n 从 0 回绕成 SIZE_MAX, 于是 return 里 `n ? ... : 0` 恒真, 又去比
     * 第 n+1 个字节 —— 匹配的字符串反而被判为不等。
     * 后果: strstr("...<script...", "<script") 永远返回 NULL(第 8 字节 '>' vs
     * '\0'), Aura桌面.html 抽不到脚本、QuickJS 收到 0 字节, 界面塌成静态骨架。
     * 开发机用 glibc 的 strncmp 所以回归台看不出来, 只有 .aua 里跑才复现。 */
    while (n && *a && *a == *b) { a++; b++; n--; }
    if (!n) return 0;
    return (unsigned char)*a - (unsigned char)*b;
}
char  *strcpy(char *d, const char *s) { char *r = d; while ((*d++ = *s++)); return r; }
char  *strncpy(char *d, const char *s, size_t n) {
    size_t i = 0; while (i < n && s[i]) { d[i] = s[i]; i++; }
    while (i < n) d[i++] = 0; return d;
}
char  *strcat(char *d, const char *s) { return strcpy(d + strlen(d), s); }
char  *strchr(const char *s, int c) { while (*s) { if (*s == (char)c) return (char*)s; s++; } return NULL; }
/* strtok_r - 可重入字符串切分 (终端模块 shell 需要) */
char *strtok_r(char *str, const char *delim, char **saveptr) {
    if (str) *saveptr = str;
    if (!*saveptr) return NULL;
    char *s = *saveptr;
    while (*s && strchr(delim, *s)) s++;
    if (!*s) { *saveptr = NULL; return NULL; }
    char *tok = s;
    while (*s && !strchr(delim, *s)) s++;
    if (*s) { *s = '\0'; *saveptr = s + 1; }
    else    { *saveptr = NULL; }
    return tok;
}
char  *strrchr(const char *s, int c) {
    const char *p = s + strlen(s); while (p >= s) { if (*p == (char)c) return (char*)p; p--; } return NULL;
}
char  *strstr(const char *h, const char *n) {
    if (!*n) return (char*)h; size_t nl = strlen(n);
    for (; *h; h++) if (!strncmp(h, n, nl)) return (char*)h; return NULL;
}
size_t strcspn(const char *s, const char *rej) {
    for (size_t i = 0; s[i]; i++) if (strchr(rej, s[i])) return i; return strlen(s);
}
void  *memset(void *p, int v, size_t n) { unsigned char *b = p; while (n--) *b++ = (unsigned char)v; return p; }
void  *memcpy(void *d, const void *s, size_t n) {
    unsigned char *a = d; const unsigned char *b = s; while (n--) *a++ = *b++; return d;
}
void  *memmove(void *d, const void *s, size_t n) {
    unsigned char *a = d; const unsigned char *b = s;
    if (a < b) while (n--) *a++ = *b++; else { a += n; b += n; while (n--) *--a = *--b; } return d;
}
/* : 补 memcmp —— 媒体/图像解码器.c(PNG/BMP 魔数判别)等上层需要,
   原先 libc 未实现、内核导出表也未登记, 加载期会报"未解析符号: memcmp"。 */
int memcmp(const void *a, const void *b, size_t n) {
    const unsigned char *x = (const unsigned char *)a;
    const unsigned char *y = (const unsigned char *)b;
    while (n--) {
        if (*x != *y) return (int)*x - (int)*y;
        x++; y++;
    }
    return 0;
}
/* : 补 memchr —— Lexbor 的 tokenizer/序列化用它扫描定界符。
   此前 libc 无实现、内核导出表也没有，第三方库链接后表现为"未解析符号"。 */
void *memchr(const void *p, int c, size_t n) {
    const unsigned char *s = (const unsigned char *)p;
    unsigned char v = (unsigned char)c;
    while (n--) { if (*s == v) return (void *)s; s++; }
    return NULL;
}

/* ---------------- 内核未导出符号的用户态弱桩兜底 ----------------
 * 这些符号终端 ELF 链接期需要, 但内核导出表未登记(内核无对应实现)。
 * 用户态侧提供弱空实现/sched_yield 转发, 保证 ELF 可加载运行。
 * 真正需要这些功能时, 应在内核侧补齐并登记到内核导出表。 */
__attribute__((weak)) void  sched_yield(void) { /* 兜底 no-op: 严禁调用 task_yield(), 否则与 task_yield() 互递归 → 栈溢出崩溃 */ }
__attribute__((weak)) void  window_set_title(Window *w, const char *t) { (void)w; (void)t; }
__attribute__((weak)) void  window_set_rect(Window *w, int x, int y, int ww, int hh) { (void)w; (void)x; (void)y; (void)ww; (void)hh; }
__attribute__((weak)) void  window_get_rect(Window *w, int *x, int *y, int *ww, int *hh) { (void)w; (void)x; (void)y; (void)ww; (void)hh; }
__attribute__((weak)) void  window_request_repaint(Window *w) { (void)w; }
__attribute__((weak)) int   wm_get_focused_window_index(void) { return -1; }
__attribute__((weak)) void  wm_notify_apps_changed(void) { }  /* 软件包服务(命令行版)刷新桌面应用列表——命令行无桌面, 弱桩兜底 */
