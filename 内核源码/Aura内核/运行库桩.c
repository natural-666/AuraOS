/*
 * 注释规则：二字词语，四字成语，五字短语，极简明了，只述所为，不作解释。
 * 运行库桩.c - AuraOS 标准库桩函数
 * 为 freestanding 环境提供 printf/string/strtol 等函数的空实现
 * 【归属纠正】堆分配器（slab/malloc/free/kmalloc/kfree/
 *   calloc/realloc/aligned_alloc）已迁至 Aura内核/内核堆.c。
 * 适配Aura调度引擎
*/

#include <stdarg.h>
#include <stddef.h>
#include <stdint.h>
#include <stdbool.h>
#include <stdatomic.h>
#include <string.h>
#include "../驱动文件(x86-64)/fbcon.h"

/* 【自洽改造】按名查服务改为走模块总线；总线未注册时回退。
   这样本文件不再直接依赖"服务注册表"的符号。 */
static void *服务查找_总线(const char *名字)
{
    extern long 模块总线_调用(uint16_t, uint16_t, void *, uint32_t, void *, uint32_t);
    struct { const char *名字; } 问 = { 名字 };
    struct { void *地址; } 答 = { (void *)0 };
    if (模块总线_调用(0x0903u, 0x0001u, &问, sizeof(问), &答, sizeof(答)) >= 0)
        return 答.地址;
    extern void *svc_lookup(const char *name);
    return svc_lookup(名字);
}


/* slab/堆分配器已迁至 Aura内核/内核堆.c。
   本文件的 strdup 仍要用 malloc，这里保留声明（原先靠本文件内的定义可见）。 */
void *malloc(size_t size);

/* 裸机最小 FILE 类型定义（替代 <stdio.h>） */
typedef struct { int _unused; } FILE;

/* 本文件定义的格式化输出（定义在本文件后部，malloc 诊断需前置声明） */
int printk_impl(const char *fmt, ...);

/* MAX_ALLOC_ORDER 随 slab 一并迁至 内存管理/内核堆.c */

/* ========== printf 系列 ========== */

/* 简单的内核输出缓冲区 */
static char kprint_buf[4096];
static int kprint_buf_idx = 0;

/* 内核日志环形缓冲 —— printk 的格式化输出同时存入此环,
   journalctl / dmesg 命令经 klog_read 读取(保留最近 KLOG_SIZE 字节)。 */
#define KLOG_SIZE 16384
static char g_klog[KLOG_SIZE];
static int  g_klog_head = 0;    /* 下一个写入位置 */
static int  g_klog_count = 0;   /* 已存字节数(<=KLOG_SIZE) */

void klog_put(const char *s, int len) {
    for (int i = 0; i < len; i++) {
        g_klog[g_klog_head] = s[i];
        g_klog_head = (g_klog_head + 1) % KLOG_SIZE;
        if (g_klog_count < KLOG_SIZE) g_klog_count++;
    }
}

/* 读取内核日志。cap<=0 = 探测模式(返回日志总字节数);
   否则从 offset 处拷贝最多 cap-1 字节到 out(offset=0 为最旧), 返回实际拷贝数。 */
int klog_read(char *out, int cap, int offset) {
    /* 【并发修复】写侧 klog_put 由 printk 的 print_lock（自旋+关中断）保护，
       而读侧原来裸读 head/count/内容：一旦此刻有 printk 正在写环（多核或
       读侧在开中断的上下文里），会读到"head 已更新、数据只写了一半"的撕裂
       日志，甚至按旧的 count 算出越界索引。
       这里用关中断做同核互斥（read 不会在 printk 持锁期间被同核 ISR 打断），
       多核下为弱保护 —— 但至少不再无保护地读共享状态。
       klog_put 本身不加锁：它【必须】在 print_lock 内被调用（见 printk_impl），
       若自己也加锁就会自死锁。 */
    unsigned long flags;
    __asm__ __volatile__("pushfq\n\tpopq %0\n\tcli" : "=r"(flags) : : "memory");
    if (cap <= 0) {
        int n0 = g_klog_count;
        __asm__ __volatile__("pushq %0\n\tpopfq" : : "r"(flags) : "memory");
        return n0;
    }
    if (!out || offset < 0 || offset >= g_klog_count) {
        __asm__ __volatile__("pushq %0\n\tpopfq" : : "r"(flags) : "memory");
        return 0;
    }
    int start = g_klog_head - g_klog_count;
    if (start < 0) start += KLOG_SIZE;
    int n = g_klog_count - offset;
    if (n > cap - 1) n = cap - 1;
    int pos = start + offset;
    if (pos >= KLOG_SIZE) pos -= KLOG_SIZE;
    for (int i = 0; i < n; i++) {
        out[i] = g_klog[pos];
        pos++;
        if (pos >= KLOG_SIZE) pos = 0;
    }
    out[n] = '\0';
    __asm__ __volatile__("pushq %0\n\tpopfq" : : "r"(flags) : "memory");
    return n;
}

extern int dbg_putchar(int c);   /* COM1 串口输出（定义于本文件下方） */

/* GUI 终端输出钩子——printf/kprint 的输出流副本（串口照常双输出）。
   窗口内终端注册后，命令执行输出会显示在 GUI 窗口里。
   【关键】钩子是【应用侧函数指针】，只在注册它的那个地址空间里可达。
   嵌套运行子应用时 CR3 换成子应用页表，父应用的回调页被摘掉 —— 直接调用就是
   在别人的地址空间里跳父应用的地址（实测 #PF cr2=0x601f4cc，落在父应用镜像窗）。
   故登记时记下注册者的页表根，flush 时只有对得上才调用。 */
static void (*g_gui_term_output)(const char *s, int len) = NULL;
static uint64_t g_gui_term_pml4 = 0;       /* 注册该回调时的 CR3 页表根 */

static uint64_t kprint_cur_pml4(void) {
    uint64_t cr3;
    __asm__ __volatile__("movq %%cr3, %0" : "=r"(cr3));
    return cr3 & ~0xFFFULL;
}

void term_set_output_hook(void (*cb)(const char *s, int len)) {
    g_gui_term_output = cb;
    g_gui_term_pml4 = cb ? kprint_cur_pml4() : 0;
}

static void kprint_flush(void) {
    if (kprint_buf_idx <= 0) return;
    /* 命令输出同时推给窗口内终端（若已注册且当前就在它的地址空间里） */
    if (g_gui_term_output && g_gui_term_pml4 == kprint_cur_pml4()) {
        g_gui_term_output(kprint_buf, kprint_buf_idx);
    }
    /* 先写 COM1 串口（-nographic -serial stdio 下可见，终端模块交互闭环），
       再写 fbcon 屏幕（图形模式仍可见）。双输出。 */
    for (int i = 0; i < kprint_buf_idx; i++) {
        dbg_putchar(kprint_buf[i]);
    }
    if (fbcon_is_initialized()) {
        /* 【启动提速】整串交给 fbcon_puts 一次输出。
           原实现逐字符调用 fbcon_putchar，而后者每字符都要:
             加锁(cli+原子自旋) → 画 8x16 字形 → 擦旧光标+画新光标 → 解锁
           启动期几十行日志就是几千次"擦/画光标"(每次 256 个像素写 + 一次锁),
           在多核下还会与光标 tick 抢 fb 锁, 一旦超时就空转 ~0.2s ——
           这正是"跑码一行行蹦、明显卡顿"的来源。
           fbcon_puts 内部把光标重绘合并成整串一次, 锁竞争也随之下降一个量级。
           缓冲区填满(无 NUL 余量)时退回逐字符, 避免截掉尾部字符。 */
        extern void fbcon_puts(const char *s);
        if (kprint_buf_idx < (int)sizeof(kprint_buf)) {
            kprint_buf[kprint_buf_idx] = '\0';
            fbcon_puts(kprint_buf);
        } else {
            for (int i = 0; i < kprint_buf_idx; i++) {
                fbcon_putchar(kprint_buf[i]);
            }
        }
    }
    kprint_buf_idx = 0;
}

/* AURA_SYS_PUTN 的下沉路径（定义放在打印锁之后，见下方 printk_impl 之前）。 */

/* ========== vsnprintf 实现 (参考标准格式化语义) ========== */

/* 内部辅助：输出一个字符到缓冲区 */
static int fmt_putchar(char *buf, size_t size, size_t pos, char c) {
    /* buf==NULL 合法：C99 允许 snprintf(NULL, 0, ...) 只取长度 */
    if (buf && pos < size) buf[pos] = c;
    return (int)(pos + 1);
}

/* 内部辅助：输出字符串到缓冲区。
   【修复 %-Ns】原实现只做"前置填充"，于是 "%-10s" 被当成右对齐 ——
   而左对齐是表格类输出（ls/ps/df 的列）最常用的修饰符，错了会让所有
   列错位。现在按 left 选择填充方向。 */
static int fmt_puts(char *buf, size_t size, size_t pos, const char *s,
                    int pad, char pc, int left) {
    int len = 0;
    if (s) { while (s[len]) len++; }
    else { s = "(null)"; len = 6; }
    int fill = (pad > len) ? (pad - len) : 0;
    if (!left) {
        for (int i = 0; i < fill; i++) pos = fmt_putchar(buf, size, pos, pc);
    }
    for (int i = 0; i < len; i++) pos = fmt_putchar(buf, size, pos, s[i]);
    if (left) {
        for (int i = 0; i < fill; i++) pos = fmt_putchar(buf, size, pos, ' ');
    }
    return (int)pos;
}

/* 内部辅助：输出数字到缓冲区 */
static int fmt_num(char *buf, size_t size, size_t pos,
                   unsigned long long num, int base, int uppercase,
                   int is_signed, int precision, int has_prefix) {
    static const char digits_lo[] = "0123456789abcdef";
    static const char digits_hi[] = "0123456789ABCDEF";
    const char *d = uppercase ? digits_hi : digits_lo;
    char tmp[21]; /* 足够存放 64 位数的最大表示 */
    int i = 0;

    if (is_signed && (long long)num < 0) {
        pos = fmt_putchar(buf, size, pos, '-');
        num = (unsigned long long)(-(long long)num);
    }

    /* 处理 # 前缀 (0x) */
    if (has_prefix && base == 16 && num != 0) {
        pos = fmt_putchar(buf, size, pos, '0');
        pos = fmt_putchar(buf, size, pos, uppercase ? 'X' : 'x');
    }

    /* 转换数字 */
    if (num == 0) {
        if (precision != 0) tmp[i++] = '0';
    } else {
        while (num > 0) {
            tmp[i++] = d[num % base];
            num /= base;
        }
    }

    /* 【栈安全】精度来自格式串，完全由调用方控制。旧实现直接把 precision
       当循环上界写 tmp[21]，形如 "%.999999d" 会当场写穿栈帧。
       tmp 最多容纳 sizeof(tmp)-1 个数字字符，故先把精度钳到该上限。 */
    if (precision > (int)sizeof(tmp) - 1) precision = (int)sizeof(tmp) - 1;
    /* 精度补零 */
    while (i < precision) { tmp[i++] = '0'; }

    /* 反向输出 */
    while (i--) { pos = fmt_putchar(buf, size, pos, tmp[i]); }
    return (int)pos;
}

/*
 * vsnprintf - 格式化字符串到缓冲区
 * @buf: 输出缓冲区
 * @size: 缓冲区大小
 * @fmt: 格式字符串
 * @ap: 可变参数列表
 *
 * 支持格式: %d %i %u %x %X %p %s %c %% %ld %lu %lx %lld %llu %llx %zd %zu %#x
 * 返回值: 如果缓冲区足够大时应该写入的字符数（不含结尾\0）
 */
int vsnprintf(char *buf, size_t size, const char *fmt, va_list ap) {
    size_t pos = 0;
    int width, precision;
    char pad_char;

    /* 【语义修复】size==0 表示"只计算长度、一个字节都不写"，且 buf 允许为
       NULL。原实现把 size 抬到 1 来"避免 pos<size 恒假"，代价是
       snprintf(NULL, 0, fmt, ...)（glibc 里极常见的探长用法）会真的往 NULL
       写一个字符 —— 直接 #PF。现在保留 size 原值，由 fmt_putchar 与结尾
       写 '\0' 两处共同保证"buf 非空且 pos<size 才写"。 */

    while (*fmt) {
        if (*fmt != '%') {
            pos = fmt_putchar(buf, size, pos, *fmt++);
            continue;
        }
        fmt++; /* 跳过 '%' */

        /* 解析标志 */
        int alternate = 0;
        int left_align = 0;
        int zero_pad = 0;

        for (;;) {
            if (*fmt == '#') { alternate = 1; fmt++; }
            else if (*fmt == '-') { left_align = 1; fmt++; }
            else if (*fmt == '0') { zero_pad = 1; fmt++; }
            else break;
        }

        /* 解析宽度 */
        /* 宽度/精度都来自格式串，解析时钳上限，避免超长数字导致 int 溢出
           （溢出后会变负数，进而让补零/填充循环行为失控） */
        width = 0;
        while (*fmt >= '0' && *fmt <= '9') {
            if (width < 1000000) width = width * 10 + (*fmt - '0');
            fmt++;
        }

        /* 解析精度 */
        precision = -1;
        if (*fmt == '.') {
            fmt++;
            precision = 0;
            while (*fmt >= '0' && *fmt <= '9') {
                if (precision < 1000000) precision = precision * 10 + (*fmt - '0');
                fmt++;
            }
        }

        /* 解析长度修饰符 */
        int is_long = 0;
        int is_longlong = 0;
        int is_size = 0;

        if (*fmt == 'l') {
            is_long = 1;
            fmt++;
            if (*fmt == 'l') { is_longlong = 1; is_long = 0; fmt++; }
        } else if (*fmt == 'z') {
            is_size = 1;
            fmt++;
        } else if (*fmt == 'h') {
            /* 【修复参数错位】h / hh 必须被消费掉。
               原实现不认识 'h'：解析停在 'h'，switch 落到 default 输出字面
               "%h"，并且【完全没有 va_arg】—— 之后每一个参数都错位一格，
               后续 %d/%s 拿到的是上一个参数（打印乱值、%s 甚至会解引用垃圾
               指针）。h/hh 的实参已按默认提升为 int，直接走 int 分支即可，
               截断只是显示语义，不影响参数消费。 */
            fmt++;
            if (*fmt == 'h') fmt++;
        } else if (*fmt == 'j' || *fmt == 't') {
            /* intmax_t / ptrdiff_t：在本内核里都是 64 位 */
            is_longlong = 1;
            fmt++;
        }

        pad_char = (zero_pad && !left_align) ? '0' : ' ';

        /* 处理转换说明符 */
        switch (*fmt) {
        case 'd':
        case 'i': {
            long long val;
            if (is_longlong)      val = va_arg(ap, long long);
            else if (is_long)     val = va_arg(ap, long);
            else if (is_size)     val = (long long)(long)va_arg(ap, size_t);
            else                  val = va_arg(ap, int);
            pos = fmt_num(buf, size, pos, (unsigned long long)val, 10, 0, 1,
                          precision < 0 ? 1 : precision, 0);
            break;
        }
        case 'u': {
            unsigned long long val;
            if (is_longlong)      val = va_arg(ap, unsigned long long);
            else if (is_long)     val = va_arg(ap, unsigned long);
            else if (is_size)     val = va_arg(ap, size_t);
            else                  val = va_arg(ap, unsigned int);
            pos = fmt_num(buf, size, pos, val, 10, 0, 0,
                          precision < 0 ? 1 : precision, 0);
            break;
        }
        case 'x': {
            unsigned long long val;
            if (is_longlong)      val = va_arg(ap, unsigned long long);
            else if (is_long)     val = va_arg(ap, unsigned long);
            else if (is_size)     val = va_arg(ap, size_t);
            else                  val = va_arg(ap, unsigned int);
            pos = fmt_num(buf, size, pos, val, 16, 0, 0,
                          precision < 0 ? 1 : precision, alternate);
            break;
        }
        case 'X': {
            unsigned long long val;
            if (is_longlong)      val = va_arg(ap, unsigned long long);
            else if (is_long)     val = va_arg(ap, unsigned long);
            else if (is_size)     val = va_arg(ap, size_t);
            else                  val = va_arg(ap, unsigned int);
            pos = fmt_num(buf, size, pos, val, 16, 1, 0,
                          precision < 0 ? 1 : precision, alternate);
            break;
        }
        case 'p': {
            unsigned long long val = (unsigned long long)(uintptr_t)va_arg(ap, void *);
            pos = fmt_putchar(buf, size, pos, '0');
            pos = fmt_putchar(buf, size, pos, 'x');
            pos = fmt_num(buf, size, pos, val, 16, 0, 0, 1, 0);
            break;
        }
        case 's': {
            const char *s = va_arg(ap, const char *);
            pos = fmt_puts(buf, size, pos, s, width, pad_char, left_align);
            break;
        }
        case 'c': {
            char c = (char)va_arg(ap, int);
            pos = fmt_putchar(buf, size, pos, c);
            break;
        }
        case '%': {
            pos = fmt_putchar(buf, size, pos, '%');
            break;
        }
        case '\0': {
            /* 格式字符串以 % 结尾 */
            pos = fmt_putchar(buf, size, pos, '%');
            goto done;
        }
        default: {
            /* 未知格式符，原样输出 */
            pos = fmt_putchar(buf, size, pos, '%');
            pos = fmt_putchar(buf, size, pos, *fmt);
            break;
        }
        }
        fmt++;
    }

done:
    /* 添加结尾空字符（buf 可能为 NULL：size==0 的探测式调用） */
    if (buf && size > 0) {
        if (pos < size) buf[pos] = '\0';
        else buf[size - 1] = '\0';
    }
    return (int)pos;
}

/* 【fortify 转发统一钳制】vsnprintf 返回"本应写入的完整长度"，
   它完全可能大于剩余空间。旧 __printf_chk/__fprintf_chk 直接把这个返回值
   累加到 kprint_buf_idx：一旦 idx > sizeof(kprint_buf)，
   sizeof(kprint_buf) - kprint_buf_idx 作为 size_t 会下溢成天文数字，
   下一次格式化就会写穿 kprint_buf。同文件的 printk_impl/printf/vprintf
   已各自做了钳制，fortify 入口漏了 —— 这里收口为一个实现。 */
static int kprint_vfmt(const char *fmt, va_list ap) {
    int room = (int)sizeof(kprint_buf) - kprint_buf_idx - 1;
    if (room < 0) room = 0;
    int ret = vsnprintf(kprint_buf + kprint_buf_idx, (size_t)room + 1, fmt, ap);
    if (ret > 0) {
        kprint_buf_idx += (ret < room) ? ret : room;   /* 只累加实际写入量 */
        if (kprint_buf_idx >= (int)sizeof(kprint_buf) - 1) kprint_flush();
    }
    return ret;
}

int __printf_chk(int flag, const char *fmt, ...) {
    (void)flag;
    va_list ap;
    va_start(ap, fmt);
    int ret = kprint_vfmt(fmt, ap);
    va_end(ap);
    kprint_flush();  /* 立即输出到VGA */
    return ret;
}

int __fprintf_chk(FILE *f, int flag, const char *fmt, ...) {
    (void)f; (void)flag;
    va_list ap;
    va_start(ap, fmt);
    int ret = kprint_vfmt(fmt, ap);
    va_end(ap);
    return ret;
}

int __snprintf_chk(char *s, size_t maxlen, int flag, size_t slen,
                   const char *fmt, ...) {
    (void)flag; (void)slen;
    va_list ap;
    va_start(ap, fmt);
    int ret = vsnprintf(s, maxlen, fmt, ap);
    va_end(ap);
    return ret;
}

int __vsnprintf_chk(char *s, size_t maxlen, int flag, size_t slen,
                    const char *fmt, va_list ap) {
    (void)flag; (void)slen;
    return vsnprintf(s, maxlen, fmt, ap);
}

/* ========== string.h 函数 ========== */

/* strcmp, strncmp 等通常由编译器内置提供，但 freestanding 可能没有 */
#ifndef __HAVE_ARCH_STRCMP
int strcmp(const char *cs, const char *ct) {
    unsigned char c1, c2;
    while (1) {
        c1 = *cs++;
        c2 = *ct++;
        if (c1 != c2) return c1 < c2 ? -1 : 1;
        if (!c1) break;
    }
    return 0;
}
#endif

#ifndef __HAVE_ARCH_STRNCMP
int strncmp(const char *cs, const char *ct, size_t count) {
    unsigned char c1, c2;
    while (count) {
        c1 = *cs++;
        c2 = *ct++;
        if (c1 != c2) return c1 < c2 ? -1 : 1;
        if (!c1) break;
        count--;
    }
    return 0;
}
#endif

#ifndef __HAVE_ARCH_STRCHR
char *strchr(const char *s, int c) {
    while (*s) {
        if (*s == (char)c) return (char *)s;
        s++;
    }
    return c == 0 ? (char *)s : NULL;
}
#endif

#ifndef __HAVE_ARCH_STRRCHR
char *strrchr(const char *s, int c) {
    const char *last = NULL;
    while (*s) {
        if (*s == (char)c) last = s;
        s++;
    }
    return c == 0 ? (char *)s : (char *)last;
}
#endif

#ifndef __HAVE_ARCH_STRSTR
char *strstr(const char *haystack, const char *needle) {
    /* 标准契约：两参数均为 nonnull，不做 NULL 比较（编译器会告警） */
    if (!*needle) return (char *)haystack;
    /* 【越界读】旧实现 memcmp(haystack, needle, nlen) 会一次性比较 nlen 字节，
       当 haystack 剩余长度小于 nlen 时越过结尾 '\0' 继续读。
       改为逐字符比较：任一串先到 '\0' 立即停止，绝不越过 haystack 结尾。 */
    while (*haystack) {
        const char *h = haystack, *n = needle;
        while (*h && *h == *n) { h++; n++; }
        if (*n == '\0') return (char *)haystack;
        haystack++;
    }
    return NULL;
}
#endif

#ifndef __HAVE_ARCH_STRCPY
char *strcpy(char *dest, const char *src) {
    char *ret = dest;
    while ((*dest++ = *src++));
    return ret;
}
#endif

#ifndef __HAVE_ARCH_STRNCPY
char *strncpy(char *dest, const char *src, size_t n) {
    char *ret = dest;
    while (n && (*dest++ = *src++)) n--;
    while (n--) *dest++ = '\0';
    return ret;
}
#endif

#ifndef __HAVE_ARCH_STRLEN
size_t strlen(const char *s) {
    const char *sc;
    for (sc = s; *sc != '\0'; ++sc);
    return sc - s;
}
#endif

#ifndef __HAVE_ARCH_MEMSET
void *memset(void *s, int c, size_t count) {
    /* 计数回绕会把清零扩散到页表/IDT：越界计数只记录并拒绝本次清零 */
    if (count > ((size_t)1 << 31)) {
        static int once = 0;
        if (!once) {
            once = 1;
            printk_impl("[MM-GUARD] memset dst=%p count=%lu site=%p\n",
                   s, (unsigned long)count, __builtin_return_address(0));
        }
        return s;
    }
    unsigned char *xs = s;
    while (count--) *xs++ = (unsigned char)c;
    return s;
}
#endif

#ifndef __HAVE_ARCH_MEMCPY
void *memcpy(void *dest, const void *src, size_t count) {
    /* 同 memset：越界计数不执行逐字节覆盖 */
    if (count > ((size_t)1 << 31)) {
        static int once = 0;
        if (!once) {
            once = 1;
            printk_impl("[MM-GUARD] memcpy dst=%p src=%p count=%lu site=%p\n",
                   dest, src, (unsigned long)count, __builtin_return_address(0));
        }
        return dest;
    }
    unsigned char *d = dest;
    const unsigned char *s = src;
    while (count--) *d++ = *s++;
    return dest;
}
#endif

/* __memcpy_chk: GCC fortified memcpy */
void *__memcpy_chk(void *dest, const void *src, size_t count, size_t dest_len) {
    (void)dest_len;
    return memcpy(dest, src, count);
}

/* exit: 简单停机 */
void exit(int status) {
    (void)status;
    __asm__ __volatile__ ("cli; hlt");
    __builtin_unreachable();
}

#ifndef __HAVE_ARCH_MEMCMP
int memcmp(const void *cs, const void *ct, size_t count) {
    const unsigned char *su1 = cs, *su2 = ct;
    int res = 0;
    while (count--) {
        if ((res = *su1 - *su2) != 0) break;
        su1++; su2++;
    }
    return res;
}
#endif

#ifndef __HAVE_ARCH_MEMMOVE
void *memmove(void *dest, const void *src, size_t count) {
    unsigned char *d = dest;
    const unsigned char *s = src;
    if (d <= s || d >= s + count) {
        while (count--) *d++ = *s++;
    } else {
        d += count - 1;
        s += count - 1;
        while (count--) *d-- = *s--;
    }
    return dest;
}
#endif

#ifndef __HAVE_ARCH_STRCSPN
size_t strcspn(const char *s, const char *reject) {
    const char *p;
    size_t count = 0;
    while (*s) {
        for (p = reject; *p; p++) {
            if (*s == *p) return count;
        }
        s++;
        count++;
    }
    return count;
}
#endif

#ifndef __HAVE_ARCH_STRTOK_R
char *strtok_r(char *str, const char *delim, char **saveptr) {
    char *token;
    if (str == NULL) str = *saveptr;
    str += strspn(str, delim);
    if (*str == '\0') { *saveptr = str; return NULL; }
    token = str;
    str += strcspn(str, delim);
    if (*str) { *str++ = '\0'; }
    *saveptr = str;
    return token;
}
#endif

/* ========== stdlib.h 函数 ========== */

long strtol(const char *nptr, char **endptr, int base) {
    long result = 0;
    int sign = 1;
    /* 跳过空白 */
    while (*nptr == ' ' || *nptr == '\t' || *nptr == '\n') nptr++;
    /* 处理符号 */
    if (*nptr == '-') { sign = -1; nptr++; }
    else if (*nptr == '+') nptr++;
    /* 确定基数 */
    if (base == 0) {
        if (*nptr == '0') {
            nptr++;
            if (*nptr == 'x' || *nptr == 'X') { base = 16; nptr++; }
            else base = 8;
        } else base = 10;
    }
    /* 转换 */
    while (1) {
        int digit;
        if (*nptr >= '0' && *nptr <= '9') digit = *nptr - '0';
        else if (*nptr >= 'a' && *nptr <= 'f') digit = *nptr - 'a' + 10;
        else if (*nptr >= 'A' && *nptr <= 'F') digit = *nptr - 'A' + 10;
        else break;
        if (digit >= base) break;
        result = result * base + digit;
        nptr++;
    }
    if (endptr) *endptr = (char *)nptr;
    return sign * result;
}

unsigned long strtoul(const char *nptr, char **endptr, int base) {
    /* 与 strtol 一致, 但无符号(供 .aua 元数据 color=0x... 解析) */
    unsigned long result = 0;
    int sign = 1;
    while (*nptr == ' ' || *nptr == '\t' || *nptr == '\n') nptr++;
    if (*nptr == '-') { sign = -1; nptr++; }
    else if (*nptr == '+') nptr++;
    if (base == 0) {
        if (*nptr == '0') {
            nptr++;
            if (*nptr == 'x' || *nptr == 'X') { base = 16; nptr++; }
            else base = 8;
        } else base = 10;
    }
    while (1) {
        int digit;
        if (*nptr >= '0' && *nptr <= '9') digit = *nptr - '0';
        else if (*nptr >= 'a' && *nptr <= 'f') digit = *nptr - 'a' + 10;
        else if (*nptr >= 'A' && *nptr <= 'F') digit = *nptr - 'A' + 10;
        else break;
        if (digit >= base) break;
        result = result * base + (unsigned long)digit;
        nptr++;
    }
    if (endptr) *endptr = (char *)nptr;
    return (sign < 0) ? (unsigned long)(-(long)result) : result;
}


/* ========== printf / snprintf / vprintf 标准签名 ========== */

/* T1: printk 静默开关。终端模块运行后置 1 → 后续 printk 直接输出纯文本,
   终端界面不再刷 [INFO] 前缀。启动阶段为 0 → 保留内核日志前缀便于调试。 */
int g_printk_silent = 0;

/* 【启动日志开关】默认 0 = 只打印"结果"（进度/错误），
 * 不打印每次装载的地址空间/TLS/页表细节。引导器菜单加 `bootlog=1` 可打开，
 * 排障时用它把完整装载过程打到串口/屏幕。
 * 收口的三类噪声：
 *   [ELF] 读入 ... magic=        —— 每次装载都刷一行
 *   [地址空间] ...窗=... guard=  —— 每个栈/堆窗一行，应用一多就刷屏
 *   [页表] 应用地址空间已建立 ...—— 每次装载一行
 * （另有两条纯诊断打印已在 直接删除：[MM-ALLOC]/[ELF] 读缓冲） */
int g_boot_verbose = 0;

/* print/串口输出锁 —— 多核并发 称printk/printf/vprintf 会竞态写共享的
   kprint_buf/kprint_buf_idx 及日志环 g_klog, 导致串口乱码与缓冲越界。
   用"自旋锁 + 关中断"(标准 spin_lock_irqsave 语义) 包裹"格式化+入环+flush"整串:
   关中断保证同一 CPU 上 ISR 内的 printk 不会重入本锁造成自死锁;
   自旋锁保证多核互斥。flags 存调用方栈(不能放锁内, 否则多核抢锁会互相覆盖)。 */
static atomic_flag g_print_lock = ATOMIC_FLAG_INIT;
static inline void print_lock_irqsave(unsigned long *flags) {
    __asm__ __volatile__("pushfq\n\tpopq %0\n\tcli" : "=r"(*flags) : : "memory");
    while (atomic_flag_test_and_set_explicit(&g_print_lock, memory_order_acquire)) {
        __asm__ __volatile__("pause");
    }
}
static inline void print_unlock_irqrestore(unsigned long flags) {
    atomic_flag_clear_explicit(&g_print_lock, memory_order_release);
    __asm__ __volatile__("pushq %0\n\tpopfq" : : "r"(flags) : "memory");
}

/* T1: printk 实现: 根据 g_printk_silent 决定是否加 "[INFO] " 前缀。
   替代原 Aura内核唯一总契约头.h 中把 KERN_INFO 写进 printf 格式串的宏, 做到运行时切换。
    整串输出加 print 锁, 防多核/中断并发写坏缓冲与串口乱码。 */
/* AURA_SYS_PUTN 的下沉路径：严格按 len 输出，不把 0x00 当字符串结尾。
 * 与 kprint_flush 同一条链路（GUI 终端钩子 → COM1 → fbcon），区别只是
 * 不经过 vsnprintf、不查 '\0' —— 这是 base64 -d / cat 二进制 / gunzip -c
 * 唯一能保住全部字节的出口。 */
void kprint_raw(const char *s, long len) {
    if (!s || len <= 0) return;
    if (len > 0x7FFFFFFFL) len = 0x7FFFFFFFL;
    /* 分块持锁: 串口 115200 下一个字节 ≈87µs, 整段(可达 32KB)持锁+关中断会冻结
       系统数秒。256 字节/块既把单次关中断压到 ~22ms(与旧 tty_outn 的块大小一致),
       又不影响长度语义 —— 块边界不再截断任何字节。 */
    const long CHUNK = 256;
    for (long off = 0; off < len; ) {
        long k = len - off;
        if (k > CHUNK) k = CHUNK;
        const char *p = s + off;
        unsigned long flags;
        print_lock_irqsave(&flags);
        if (g_gui_term_output && g_gui_term_pml4 == kprint_cur_pml4())
            g_gui_term_output(p, (int)k);
        for (long i = 0; i < k; i++) dbg_putchar((unsigned char)p[i]);
        if (fbcon_is_initialized()) {
            for (long i = 0; i < k; i++) {
                unsigned char c = (unsigned char)p[i];
                if (c) fbcon_putchar(c); /* 文本屏无 NUL 字形: 跳过该字节, 但不截断后续 */
            }
        }
        print_unlock_irqrestore(flags);
        off += k;
    }
}

int printk_impl(const char *fmt, ...) {
    unsigned long flags;
    print_lock_irqsave(&flags);
    va_list ap;
    va_start(ap, fmt);
    int prefix_len = g_printk_silent ? 0 : (int)(sizeof("[INFO] ") - 1);
    if (prefix_len > 0) {
        /* 前缀也走铁口边界：kprint_vfmt 可能把 idx 留在 sizeof-1 而不 flush,
           此时直接 memcpy 会越过 kprint_buf 尾; 余量不足就先落屏再钳制。 */
        if (prefix_len > (int)sizeof(kprint_buf) - kprint_buf_idx) {
            kprint_flush();
            if (prefix_len > (int)sizeof(kprint_buf) - kprint_buf_idx)
                prefix_len = (int)sizeof(kprint_buf) - kprint_buf_idx;
        }
        if (prefix_len > 0) {
            memcpy(kprint_buf + kprint_buf_idx, "[INFO] ", prefix_len);
            kprint_buf_idx += prefix_len;
        }
    }
    int ret = vsnprintf(kprint_buf + kprint_buf_idx,
                        sizeof(kprint_buf) - kprint_buf_idx, fmt, ap);
    va_end(ap);
    if (ret > 0) {
        size_t remain = sizeof(kprint_buf) - kprint_buf_idx;
        int n = (ret < (int)remain) ? ret : (int)remain;
        kprint_buf_idx += n;
        klog_put(kprint_buf + kprint_buf_idx - n, n);   /* 入日志环 */
        kprint_flush();
    }
    print_unlock_irqrestore(flags);
    return ret;
}

int printf(const char *fmt, ...) {
    unsigned long flags;
    print_lock_irqsave(&flags);
    va_list ap;
    va_start(ap, fmt);
    int ret = vsnprintf(kprint_buf + kprint_buf_idx,
                        sizeof(kprint_buf) - kprint_buf_idx, fmt, ap);
    va_end(ap);
    if (ret > 0) {
        /* vsnprintf 返回"完整长度"，可能 > 剩余空间（被截断）——
           取实际写入量，防 idx 越界写坏 kprint_buf */
        size_t remain = sizeof(kprint_buf) - kprint_buf_idx;
        kprint_buf_idx += (ret < (int)remain) ? ret : (int)remain;
        kprint_flush();
    }
    print_unlock_irqrestore(flags);
    return ret;
}

int snprintf(char *buf, size_t size, const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    int ret = vsnprintf(buf, size, fmt, ap);
    va_end(ap);
    return ret;
}

int vprintf(const char *fmt, va_list ap) {
    unsigned long flags;
    print_lock_irqsave(&flags);
    int ret = vsnprintf(kprint_buf + kprint_buf_idx,
                        sizeof(kprint_buf) - kprint_buf_idx, fmt, ap);
    if (ret > 0) {
        size_t remain = sizeof(kprint_buf) - kprint_buf_idx;
        kprint_buf_idx += (ret < (int)remain) ? ret : (int)remain;
        kprint_flush();
    }
    print_unlock_irqrestore(flags);
    return ret;
}


/* ========== 缺失的桩函数 ========== */

int dbg_putchar(int c) {
    /* 调试字符输出到 COM1 (0x3F8)，轮询等待发送就绪。
        有限自旋(纯局部变量, 无任何 static 状态)——THRE 长时间不置位时
       丢弃该字节, 避免死等拖垮系统。预算 20000 次(inb 级), 正常路径首个
       循环即命中, 零额外开销; 宿主串口文件 IO 卡顿时最多丢日志不卡系统。 */
    if (c == '\n') dbg_putchar('\r');
    for (int spin = 0; spin < 20000; spin++) {
        uint8_t lsr;
        __asm__ __volatile__("inb %%dx, %%al" : "=a"(lsr) : "d"((uint16_t)0x3FD));
        if (lsr & 0x20) {
            __asm__ __volatile__("outb %%al, %%dx" : : "a"((uint8_t)c), "d"((uint16_t)0x3F8));
            return c;
        }
    }
    return c;   /* 超时: 丢弃该字节 */
}

int kbd_read_char(void) {
    /* 【根因修复】移除 COM1 串口读路径。
       历史注(): COM1 读是为"串口键盘"(QEMU -serial stdio/server tcp)设计。
       但 COM1 同时是 printk 的输出口——执行命令时内核输出的日志(含终端回显的
       VT100 颜色转义 \e[32m 等)会被本函数从 COM1 RX 读回, 冒充键盘输入:
         · 日志内容/转义序列混入命令行 → 'ls' 变 'lls'、'l lss' 等交错垃圾;
         · ESC 序列触发终端 history_navigate/序列解析 → 历史回填 + 重复执行;
         · "执行命令 → 内核打日志 → 日志被读回 → 又触发命令"自我循环 → 刷屏;
         · 输入量随内核日志暴涨 → CPU 忙 → 顶栏时间刷新卡顿。
       VirtualBox 部署中键盘走 PS/2(ring), 串口键盘场景需另行以独立 COM 口
       (非日志口)实现。键盘输入现在只来自 PS/2 环形缓冲区。 */
    extern int kbd_read_char_ps2(void);
    return kbd_read_char_ps2();
}

/* ========== ctype / locale ========== */

const unsigned short **__ctype_b_loc(void) {
    static const unsigned short ctype_table[256] = {
        /* 简化的ctype表：只设置基本的字母/数字/空格标志 */
        0,0,0,0,0,0,0,0,0,2,2,2,2,2,0,0, /* 0-15: 控制字符, \t\n\v\f\r=space */
        0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0, /* 16-31 */
        2,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0, /* 32-47: space=2 */
        512,512,512,512,512,512,512,512, /* 48-55: digit */
        512,512,0,0,0,0,0,0,             /* 56-63: digit */
        0,1024,1024,1024,1024,1024,1024,0, /* 64-71: upper */
        0,0,0,0,0,0,0,0,
        0,0,0,0,0,0,0,0,
        0,0,0,0,0,0,0,0,                 /* 72-95 */
        0,2048,2048,2048,2048,2048,2048,0, /* 96-103: lower */
        0,0,0,0,0,0,0,0,
        0,0,0,0,0,0,0,0,
        0,0,0,0,0,0,0,0,                 /* 104-127 */
    };
    static const unsigned short *table_ptr = ctype_table;
    return &table_ptr;
}

/* ========== stdio FILE ========== */

/* stdin/stdout/stdout 占位 */
FILE _stdin_file  = {0};
FILE _stdout_file = {0};
FILE _stderr_file = {0};
FILE *stdin  = &_stdin_file;
FILE *stdout = &_stdout_file;
FILE *stderr = &_stderr_file;

int fflush(FILE *stream) {
    (void)stream;
    return 0;
}

/* ========== 键盘输入 ========== */

/* US键盘扫描码到ASCII映射 (仅按下, 不含0x80释放位) */
static const char scancode_to_ascii[128] = {
    0, 27, '1','2','3','4','5','6','7','8','9','0','-','=','\b',
    '\t', 'q','w','e','r','t','y','u','i','o','p','[',']','\n',
    0, 'a','s','d','f','g','h','j','k','l',';','\'','`',
    0, '\\', 'z','x','c','v','b','n','m',',','.','/', 0,
    '*', 0, ' ', 0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,
    '-',
    0,0,0,0,0,0,0,0,0,0,
    0,0,0,0,0,0,0,0,0,
};

static const char scancode_to_ascii_shift[128] = {
    0, 27, '!','@','#','$','%','^','&','*','(',')','_','+','\b',
    '\t', 'Q','W','E','R','T','Y','U','I','O','P','{','}','\n',
    0, 'A','S','D','F','G','H','J','K','L',':','"','~',
    0, '|', 'Z','X','C','V','B','N','M','<','>','?', 0,
    '*', 0, ' ', 0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,
    '+',
    0,0,0,0,0,0,0,0,0,0,
    0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,
    0,0,0,0,0,0,0,0,0,0,0,0,0,
};

static int kb_shift = 0;

/* 从PS/2键盘端口读取一个字符 (轮询方式) */
static char kb_getchar(void) {
    for (;;) {
        /* 检查键盘是否有数据 */
        uint8_t status;
        __asm__ __volatile__ ("inb %%dx, %%al" : "=a"(status) : "d"((uint16_t)0x64));
        if (status & 0x01) {  /* 输出缓冲区有数据 */
            uint8_t scancode;
            __asm__ __volatile__ ("inb %%dx, %%al" : "=a"(scancode) : "d"((uint16_t)0x60));

            /* 忽略鼠标数据 */
            if (status & 0x20) continue;

            /* 处理释放键 (bit7=1) */
            if (scancode & 0x80) {
                uint8_t key = scancode & 0x7F;
                if (key == 0x2A || key == 0x36) kb_shift = 0;  /* Shift释放 */
                continue;
            }

            /* 处理按下键 */
            if (scancode == 0x2A || scancode == 0x36) {
                kb_shift = 1;  /* Shift按下 */
                continue;
            }

            /* 转换为ASCII */
            char c = kb_shift ? scancode_to_ascii_shift[scancode]
                              : scancode_to_ascii[scancode];
            if (c) return c;
        }
        __asm__ __volatile__ ("pause");
    }
}

char *fgets(char *s, int size, FILE *stream) {
    (void)stream;
    if (size <= 0) return NULL;

    int i = 0;
    while (i < size - 1) {
        char c = kb_getchar();

        if (c == '\n' || c == '\r') {
            /* 回显换行 */
            s[i++] = '\n';
            fbcon_putchar('\n');
            break;
        } else if (c == '\b') {
            /* 退格 */
            if (i > 0) {
                i--;
                /* 回显退格: 空格+退格 */
                fbcon_putchar(' ');
                fbcon_putchar('\b');
            }
            continue;
        } else if (c >= ' ' && c < 127) {
            /* 普通可打印字符 */
            s[i++] = c;
            /* 回显到帧缓冲 */
            fbcon_putchar(c);
        }
        /* 忽略其他控制字符 */
    }
    s[i] = '\0';
    return s;
}

/* ========== math.h 函数 ========== */

int abs(int j) {
    return j < 0 ? -j : j;
}

double sin(double x) {
    /* Taylor series approximation */
    double term = x, sum = x;
    for (int i = 1; i < 10; i++) {
        term *= -x * x / ((2 * i) * (2 * i + 1));
        sum += term;
    }
    return sum;
}

double cos(double x) {
    double term = 1.0, sum = 1.0;
    for (int i = 1; i < 10; i++) {
        term *= -x * x / ((2 * i - 1) * (2 * i));
        sum += term;
    }
    return sum;
}

/* ========== strdup ========== */

char *strdup(const char *s) {
    size_t len = strlen(s) + 1;
    char *d = malloc(len);
    if (d) memcpy(d, s, len);
    return d;
}

/* ========== math.h 补充 ========== */

float fmodf(float x, float y) {
    return (float)((double)x - (double)y * (int)((double)x / (double)y));
}

/* ========== multiboot2 / 启动相关 ========== */

/* multiboot2 信息指针（由启动引导.S定义，这里只声明） */
/* void *mb2_info_ptr; -- 定义在启动引导.S中 */

/* 停机函数 */
void halt(void) {
    while (1) {
        __asm__ __volatile__ ("cli; hlt");
    }
}

/* ========== PCI 桩函数 ========== */

struct resource { void *start; void *end; unsigned long flags; };
struct 平台_设备 { const char *name; void *dev; };

struct resource *平台_取资源(void *dev, unsigned int type, unsigned int num) {
    (void)dev; (void)type; (void)num;
    return NULL;
}

int 平台_取中断号(void *dev, unsigned int num) {
    (void)dev; (void)num;
    return 0;
}

void pci_release_regions(void *pdev) { (void)pdev; }
int pci_enable_device(void *pdev) { (void)pdev; return 0; }
int pci_request_regions(void *pdev, const char *res_name) { (void)pdev; (void)res_name; return 0; }
int pci_set_dma_mask(void *pdev, unsigned long long mask) { (void)pdev; (void)mask; return 0; }
int pci_set_consistent_dma_mask(void *pdev, unsigned long long mask) { (void)pdev; (void)mask; return 0; }
void pci_disable_device(void *pdev) { (void)pdev; }
/* 【本文件不提供驱动注册的桩】
 *   pci_register_driver / pci_unregister_driver / 平台_驱动注册 / 平台_驱动注销
 *   四个接口由 驱动文件/驱动接口与管理.c 提供真实实现（注册进总线 + 遍历已枚举
 *   设备 + 按 id_table 匹配 + 调用 probe）。此处【不能】给它们放空桩 ——
 *   一旦放桩，调用方会得到"注册成功"，但驱动从未进入总线、probe 永不执行，
 *   且没有任何错误线索，这类静默失效极难定位。
 *   其余 pci_enable_device 等仍是保守默认（返回成功），供尚未对接真实硬件的
 *   驱动使用；pci_iomap/pci_iounmap 同样由 驱动接口与管理.c 用真实页表映射实现。 */

/* ========== 设备驱动模型桩函数 ========== */

/* device_initialize 已由 Aura内核/驱动接口与管理.c 提供真实实现（分配 device_private、
   初始化内嵌 kobject）；空桩若保留会与之重复定义，导致链接失败。 */

/* 软件包管理.c 编入内核后引用桌面"应用列表刷新"钩子 —— 命令行版无桌面,
   以弱桩满足链接; 桌面版由窗口管理服务提供强符号覆盖。 */
__attribute__((weak)) void wm_notify_apps_changed(void) { }

/* ========== 网络子系统钩子: 现由【内核内建协议栈】提供 ==========
 *  原 netif_receive_packet / net_stats_bump 空桩已整块移除 —— 网络协议栈模块已编回
 *   内核(见 Makefile 的 $(APP_DIR)/服务/网络协议栈模块.c)。空桩与真实实现并存会:
 *   ① 重复符号(链接失败); ② 收到的包被直接丢弃、收发统计恒 0 ⇒ ifconfig/netstat
 *   显示的全是假数据("承诺与行为不一致")。
 *   现在: e1000e 驱动(poll → netif_receive_packet)与 aura_net_xmit 直达真实协议栈。 */

/* ========== fortified 函数 ========== */

int __memset_chk(void *dest, int c, size_t len, size_t destlen) {
    (void)destlen;
    return memset(dest, c, len) != NULL ? 0 : -1;
}

char *__strncpy_chk(char *dest, const char *src, size_t n, size_t destlen) {
    (void)destlen;
    return strncpy(dest, src, n);
}

int __vfprintf_chk(FILE *stream, int flag, const char *fmt, va_list ap) {
    (void)stream; (void)flag;
    /* 与 __printf_chk 同一条路径: 持打印锁 → 铁口边界格式化 → 立即落屏。
       旧实现不加锁、不推进 kprint_buf_idx、不 flush, 写下的字节会被下一次
       printk 从同一 idx 起覆盖(输出静默丢失), 并与持锁写者撕裂缓冲。 */
    unsigned long lf;
    print_lock_irqsave(&lf);
    int ret = kprint_vfmt(fmt, ap);
    kprint_flush();
    print_unlock_irqrestore(lf);
    return ret;
}


/* ========== S_ISDIR (stat 宏) ========== */

/* stat 模定义 */
#define S_IFMT  0170000
#define S_IFDIR 0040000
#define S_IFLNK 0120000

int S_ISDIR(int mode) {
    return (mode & S_IFMT) == S_IFDIR;
}

int S_ISLNK(int mode) {
    return (mode & S_IFMT) == S_IFLNK;
}

/* ========== ISR/IRQ 桩函数（中断向量） ========== */

/* 栈回溯(保守): 从 rsp 起向上扫 2KB, 把落在内核代码段的字都当候选返回地址。
   内核以 -O1 编译, rbp 常被复用为通用寄存器, 帧指针链不可靠 —— 所以宁可多打
   几个候选, 也不漏掉真正那一次调用点。只在异常/panic 路径调用, 不影响热路径。 */
void aura_dump_stack(uint64_t rsp, uint64_t rbp) {
    extern char _kernel_start[], _text_end[];
    uint64_t ks = (uint64_t)(uintptr_t)_kernel_start;
    uint64_t ke = (uint64_t)(uintptr_t)_text_end;
    printk_impl("[栈] RSP=%016lx RBP=%016lx 代码段=[%016lx,%016lx)\n",
                (unsigned long)rsp, (unsigned long)rbp,
                (unsigned long)ks, (unsigned long)ke);
    if (rsp < 0x1000ULL) { printk_impl("[栈] RSP 非法, 跳过回溯\n"); return; }
    const uint64_t *p = (const uint64_t *)(uintptr_t)(rsp & ~7ULL);
    int n = 0;
    for (int i = 0; i < 256 && n < 16; i++) {
        uint64_t v = p[i];
        if (v >= ks && v < ke) {
            printk_impl("[栈]  #%d %016lx\n", n, (unsigned long)v);
            n++;
        }
    }
    if (!n) printk_impl("[栈] 栈上无内核代码地址(整段都在应用/空闲栈)\n");
}

/* 页错误处理程序 -- : 打印完整现场后停机(原实现只 hlt,
   把最关键的 CR2(故障地址) 和 RIP 全丢, 导致"崩溃无现场"无从定位)。
   中断帧布局(#PF 带错误码): [rsp]=错误码, [rsp+8]=RIP, CS, RFLAGS, [RSP, SS]。 */
void isr14_dump(uint64_t cr2, uint64_t rip, uint64_t rsp);
__attribute__((naked)) void isr_14(void) {
    __asm__ __volatile__ (
        "cli\n"
        "movq %cr2, %rdi\n"        /* 参数1: CR2 故障线性地址 */
        "movq 8(%rsp), %rsi\n"     /* 参数2: 异常 RIP(错误码之上) */
        "movq %rsp, %rdx\n"        /* 参数3: 当前 RSP(帧基址) */
        "call isr14_dump\n"
        "1:\n"
        "hlt\n"
        "jmp 1b\n"
    );
}
/* 【统一停机现场】原来各向量的"内核态致命异常"各有各的收尾：有的打一行就 hlt，有的直接 hlt
   不打印。现场缺三样东西，每次定位都要靠猜：
     · 触发原因（哪个异常、CR2 指向哪）；
     · 日志尾巴（出事前最后几行 —— 通常正是"谁调用了什么"）；
     · 统一边界标记，便于在串口日志里一眼切分。
   这里提供唯一入口，调用者不再自己拼 printk + hlt。 */
__attribute__((noreturn))
void kernel_panic(const char *why, uint64_t cr2, uint64_t rip, uint64_t rsp) {
    uint64_t cr3 = 0;
    __asm__ __volatile__("movq %%cr3, %0" : "=r"(cr3));

    printk_impl("\n============ KERNEL PANIC ============\n");
    printk_impl("原因: %s\n", why ? why : "(未说明)");
    printk_impl("CR2=%016lx  RIP=%016lx  RSP=%016lx  CR3=%016lx\n",
                (unsigned long)cr2, (unsigned long)rip,
                (unsigned long)rsp, (unsigned long)cr3);

    /* 回归栈：异常帧内 +32 是被中断上下文的 RSP（布局见 isr14_dump 上方注释） */
    if (rsp >= 0x1000ULL) {
        uint64_t bt = *(const uint64_t *)(uintptr_t)(rsp + 32);
        if (bt >= 0x1000ULL && bt != rsp) aura_dump_stack(bt, 0);
    }

    /* 日志尾巴：出事前最后约 1KB —— 比任何猜测都准 */
    {
        static char tail[1024];
        int total = klog_read(0, 0, 0);
        if (total > 0) {
            int want = total > (int)sizeof(tail) - 1 ? (int)sizeof(tail) - 1 : total;
            int got = klog_read(tail, want + 1, total - want);
            if (got > 0) {
                tail[got] = '\0';
                printk_impl("---- 日志尾 %d 字节 ----\n%s\n", got, tail);
            }
        }
    }
    printk_impl("=====================================\n");
    printk_impl("系统已停机（中断关闭）。按上述现场定位；继续运行请重启。\n");
    for (;;) __asm__ __volatile__("cli; hlt");
}

void isr14_dump(uint64_t cr2, uint64_t rip, uint64_t rsp) {
    /* 注意: 本文件内 printk 宏不可用, 直接调 printk_impl(本文件即其定义处) */
    printk_impl("[PF-PANIC] #PF 故障地址 CR2=%016lx  RIP=%016lx  RSP=%016lx\n",
                (unsigned long)cr2, (unsigned long)rip, (unsigned long)rsp);
    /* 【崩溃定位】RIP 落在蹦床页时，直接指出是哪个内核导出的桩 */
    {
        extern int aura_prog_thunk_lookup(uint64_t, uint64_t *, int *, const char **);
        uint64_t 页基 = 0; int 槽号 = -1; const char *名字 = NULL;
        if (aura_prog_thunk_lookup(rip, &页基, &槽号, &名字)) {
            printk_impl("[PF] RIP 在蹦床页: 基址=%016lx 槽号=%d 导出=%s 槽内偏移=%lu\n",
                        (unsigned long)页基, 槽号, 名字 ? 名字 : "?",
                        (unsigned long)(rip - 页基));
        }
    }
    /* 帧内 +32 处是【被中断上下文的 RSP】(见上方帧布局注释);
       用它回溯才能看到"是谁调到了出事的这段代码"。 */
    if (rsp >= 0x1000ULL) aura_dump_stack(*(const uint64_t *)(uintptr_t)(rsp + 32), 0);
    /* 修复【#PF 冻机 → 应用隔离】:
       #GP/#UD 早有"应用隔离"(长跳回加载器返回 -2, 调用者继续运行), 唯独 #PF
       一律 hlt 停机 —— 于是应用(.aua, 如桌面)一旦在内核给的服务模块里踩到
       非法地址, 整个系统就冻住(实测表现: "鼠标指针突然不动", 日志停在
       [PF-PANIC] RIP=3400bb7 = 窗口管理服务 gc_blit_rgb_scaled)。
       现改为与 #GP/#UD 同一机制: 应用上下文(g_elf_depth>0) → 标 g_app_crashed
       并长跳回加载器 → elf_run_buffer 统一清理, 返回 -2 给调用者(终端/桌面),
       系统继续运行; 只有内核自身 #PF(g_elf_depth==0)才保留原停机诊断。 */
    {
        extern int  aura_app_running(void);
        extern int  g_app_crashed;
        extern void aura_prog_exit(void);
        /* 【判据加固】先判故障 RIP 是否落在内核 .text：
           落在内核 .text 里说明是内核代码在跑（CPL0），不是应用肇事。
           原逻辑只看 g_elf_depth>0 就隔离，于是"应用运行期间的内核 #PF"
           （如加载器在父应用窄页表下写子应用段，CR2=0x2300000）被误判成
           应用违规，把父应用（终端/桌面）杀掉并自动重载。 */
        extern char _kernel_start[], _text_end[];
        uint64_t ks = (uint64_t)(uintptr_t)_kernel_start;
        uint64_t ke = (uint64_t)(uintptr_t)_text_end;
        if (rip >= ks && rip < ke) {
            /* 内核态 #PF → 统一停机现场（含日志尾），不再只打一行 */
            kernel_panic("内核上下文 #PF（应用运行期间）", cr2, rip, rsp);
        }
        if (aura_app_running()) {
            printk_impl("[PF] 应用上下文 → 已隔离终止当前应用(#PF), 系统继续运行\n");
            g_app_crashed = 1;
            aura_prog_exit();          /* 长跳回加载器, 不返回 */
        }
        kernel_panic("内核上下文 #PF", cr2, rip, rsp);
    }
    /* 停机: 不再 iretq 回崩溃点(那会反复异常 → #DF → triple fault, 现场全丢) */
}

/* 双重故障处理程序 -- : 打印标识后停机(#DF = 前一次异常处理中又异常) */
void isr8_dump(void);
__attribute__((naked)) void isr_8(void) {
    __asm__ __volatile__ (
        "cli\n"
        "call isr8_dump\n"
        "1:\n"
        "hlt\n"
        "jmp 1b\n"
    );
}
void isr8_dump(void) {
    /* #DF 说明前一次异常处理中又出事（多半是栈已坏）：统一走 panic，
       至少把日志尾留下来 —— 真正的肇事点几乎总是尾巴的最后几行。 */
    kernel_panic("双重故障 #DF（异常处理中再次异常，常见于栈损坏）", 0, 0, 0);
}

/* 一般保护错误处理程序 */
__attribute__((naked)) void isr_13(void) {
    __asm__ __volatile__ (
        "cli\n"
        "1:\n"
        "hlt\n"
        "jmp 1b\n"
    );
}

/* 其他 ISR（历史占位）——真正的异常入口见本文件下方"异常入口收尾"一节 */
void isr_6(void)  { /* 无效操作码：IDT 未使用该符号（#UD 走 aura_ud_asm） */ }

/* sched_run 声明（来自 Aura调度引擎.c，通过Aura内核唯一总契约头.h导出） */
extern void sched_run(void);
/* 中断控制与架构.c——时钟中断改走 handle_irq(32)，
   irq_desc/handler 机制真正接管，调度由注册的时钟 handler 驱动 */
extern void handle_irq(unsigned int irq);

/* 关键修复: 中断入口必须保存 SSE(XMM) 寄存器。
   ----------------------------------------------------------------------------
   Makefile 的 CFLAGS 没有 -mno-sse / -mgeneral-regs-only，所以 GCC 会在普通
   内核代码里自由使用 XMM 寄存器——尤其是结构体赋值(input_ring_push 里的
   `g_input_ring[tail] = *e;`)和 memcpy 会被优化成 movups/movdqa。
   原 handler 只压了 9 个通用寄存器，XMM 完全没保存：一旦中断打断了正在用
   XMM 的代码(渲染循环的像素搬运、事件结构体拷贝)，handler 内的 C 代码就会
   覆写这些 XMM，返回后被中断的计算得到垃圾数据 → 花屏/错乱/挂死。
   实测: headless(几乎无鼠标中断)能跑到桌面循环；GUI 模式鼠标一动产生真实
   IRQ12，系统立刻卡在调度阶段进不了主循环——完全吻合。
   这里保存 caller-saved 的 xmm0-xmm15(256B)，用 movups 不要求 16B 对齐。
   栈对齐核算: 中断压入 40B → RSP%16==8；再压 9*8=72B → RSP%16==0，
   满足 System V 对 call 的对齐要求；sub $256 不改变对齐。
   上面这版"只存 XMM0-15"的实现已被下方的 fxsave64 版
   完全取代（后者额外覆盖 x87/MMX/MXCSR）。原处两份 #define 并存，
   宏被重定义（编译告警 "_SAVE_FPU redefined"），生效的是后者 ——
   这里删除旧定义，只保留历史说明，避免"看到的是 A、生效的是 B"。 */

/* ============================================================================
 * FXSAVE64 / FXRSTOR64 版保存区 —— 【修复"中断破坏浮点状态"】
 * ----------------------------------------------------------------------------
 * 【缺陷】_SAVE_FPU 只保存 xmm0-15（256 字节），【完全没有保存】
 *   x87 状态（st0-st7 与 x87 控制/状态字）、MMX 寄存器、以及 MXCSR。
 *   而 CR0.TS/EM 早已被清（CPU初始化 里清了 TS），即 FPU 可自由使用 ——
 *   也就是说应用可以随意用 x87/MMX，中断却会在打断它之后把它们改掉。
 *   后果：中断打断浮点代码 → st/mm 被破坏 → 应用算出错误结果或崩，
 *   且没有任何诊断（这正是"最难查"的一类缺陷：错在别处、崩在这里）。
 *
 * 【为什么用 fxsave64 而不是手写 st0-7 + mxcsr】
 *   · fxsave64 一条指令就完整保存 x87(含状态/控制字/标签字) + MMX +
 *     XMM0-15 + MXCSR + 保留区，正好 512 字节，是 Intel/AMD 规定的
 *     标准布局；手写版本极易漏项（例如 x87 tag word 与 FPU 指令指针）。
 *   · 与 Linux 的做法一致：内核态上下文切换用 fxsave/fxrstor 保存完整
 *     FPU 状态（Linux 的 fpu__save 最终落到 fxsave64）。
 *
 * 【栈布局与对齐（关键）】
 *   fxsave64 要求目标地址【16 字节对齐】，否则 #GP。
 *   本桩在保存前的栈状态：CPU 压了 RIP/CS/RFLAGS(24B) + 9 个 GPR(72B)
 *   ⇒ RSP 相对 16 的偏移是 (24+72) mod 16 = 0 ⇒ 已对齐。
 *   为同时把"9 个 GPR 的地址区间"整体上移 512 字节（保持原有
 *   [512..583] 偏移约定），我们：
 *       subq $512      RSP -= 512           （仍然 16 对齐）
 *       fxsave64       (%rsp)               OK
 *   保存区仍在 GPR 之上，故 GPR 的新偏移正是 512..583，
 *   而 RIP/CS/RFLAGS 的偏移（旧 328/336/344）也随之 +512，
 *   但本桩不使用它们（irq_* 只 iretq，不读 RIP），故无影响。
 *
 * 【恢复】fxrstor64 之后 addq $512 把 RSP 移回 GPR 区，再逐个 pop。
 * ==========================================================================*/
#define K42_SAVE_FPU \
        "subq $512, %rsp\n\t" \
        "fxsave64 (%rsp)\n\t"

#define K42_RESTORE_FPU \
        "fxrstor64 (%rsp)\n\t" \
        "addq $512, %rsp\n\t"



/* ============================================================================
 * 【异常入口收尾】原实现是本组最致命的缺陷：
 *   `void isr_0(void) { }` 与 `default_handler()` 都是【普通 C 函数】，
 *   编译器以 `ret` 结尾 —— 而 CPU 为异常压入的是异常帧([err,]RIP,CS,RFLAGS[,RSP,SS])。
 *   `ret` 会把帧里的 RIP 弹进 PC，即【跳回故障指令】，于是：
 *     除零/未列异常 → 重新执行 → 再次异常 → 永久异常风暴，且【零打印】。
 *   同时 default_handler 只写 8259 EOI、不发 LAPIC EOI，本机走 IO-APIC ⇒
 *   该向量在 LAPIC ISR 里永不清除 ⇒ 永久阻塞该向量及更低优先级。
 *
 * 借用 Linux 式原理（非代码）：异常入口属于"必须自己收尾"的裸汇编代码 ——
 *   它的栈帧由硬件决定，与 ABI 规定的函数序言/尾声不同，故内核 C 函数不能
 *   直接充当异常入口；Linux 以统一入口桩 + 分类跳转表达这一点。本实现自研：
 *   · exc_noerr：无错误码异常（#DE 等）——补压 0 占位，使帧形如带错误码；
 *   · exc_err：带错误码异常（#GP/#PF 等）。
 *   二者统一：落证据位 → 报告 → 发 LAPIC EOI → 停机保留现场。
 *   选"停机"而非"iretq 返回"：帧里的返回地址就是故障指令，返回必然重触发；
 *   与既有 isr_8(isr8_dump)/isr_14(isr14_dump) 风格一致。
 *   于是"未知异常"从【静默风暴】变成【有串口输出的一次性停机】。
 * ==========================================================================*/

/* 证据位：异常入口落 'X'、处理内部落 'Z'，用于区分"卡在入口"还是"卡在处理内部" */
static inline void exc_mark(uint8_t v) {
    __asm__ __volatile__("outb %%al, $0xE9" : : "a"(v));            /* QEMU debugcon */
    __asm__ __volatile__("movw $0x3F8, %%dx\n\toutb %%al, %%dx"
                         : : "a"(v) : "dx");                         /* COM1 */
}
/* 发送 LAPIC EOI（与 irq_0 同口径：0xFEE00000 + 0xB0） */
static inline void exc_lapic_eoi(void) {
    volatile uint32_t *eoi = (volatile uint32_t *)0xFEE00000UL;
    *(volatile uint32_t *)((uintptr_t)eoi + 0xB0) = 0;
}

/* 异常/中断进入时 CPU 已自动清 IF（IDT 设为 INTERRUPT 门）；仍显式 cli 以防门型被误改。
   栈布局（PROLOGUE 之后，自栈顶）：[0..255] XMM | [256..327] 9 GPR
                                  | [328] 错误码 | [336] RIP | [344] CS | [352] RFLAGS */
#define EXC_PROLOGUE \
        "cli\n\t" \
        "pushq %rax\n\t" "pushq %rcx\n\t" "pushq %rdx\n\t" \
        "pushq %rsi\n\t" "pushq %rdi\n\t" "pushq %r8\n\t"  \
        "pushq %r9\n\t"  "pushq %r10\n\t" "pushq %r11\n\t" \
        K42_SAVE_FPU

/* 注: 不设 EXC_EPILOGUE —— 两个异常入口都是【安全停机】语义（不再 iretq），
   故无需恢复寄存器。这与既有 isr_8(isr8_dump)/isr_14(isr14_dump) 一致。 */

/* 无错误码异常：占位压 0 后与带错误码分支合流 */
__attribute__((naked, used)) void exc_noerr(void) {
    __asm__ __volatile__ (
        "movb $'N', %al\n\t" "outb %al, $0xE9\n\t"
        "pushq $0\n\t"
        EXC_PROLOGUE
        "movl $0, %edi\n\t"
        "movq 336(%rsp), %rsi\n\t"
        "movq %rsp, %rdx\n\t"
        "xorl %ecx, %ecx\n\t"
        "call exc_default_stop\n\t"
        "1:\n\thlt\n\tjmp 1b\n\t"
    );
}
/* 带错误码异常：[328] = 错误码, [336] = RIP */
__attribute__((naked, used)) void exc_err(void) {
    __asm__ __volatile__ (
        "movb $'E', %al\n\t" "outb %al, $0xE9\n\t"
        EXC_PROLOGUE
        "movl $1, %edi\n\t"
        "movq 336(%rsp), %rsi\n\t"
        "movq %rsp, %rdx\n\t"
        "xorl %ecx, %ecx\n\t"
        "call exc_default_stop\n\t"
        "1:\n\thlt\n\tjmp 1b\n\t"
    );
}
/* 无返回：报告后停机保留现场（不再 iretq 回故障点，避免异常风暴） */
void exc_default_stop(uint64_t vec, uint64_t rip, uint64_t rsp, uint64_t cr2) {
    extern int aura_app_running(void);
    extern int g_app_crashed;
    extern void aura_prog_exit(void);
    /* 注意: printk_impl 就是本文件定义的函数(返回 int), 此处不得再声明为 void
       —— 同名不同返回类型属冲突声明(实测编译报 conflicting types)。 */
    exc_mark('Z');
    /* 应用上下文（.aua 在 ring0 跑）—— 与 #UD/#GP/#PF 同一隔离机制：
       终止当前应用并长跳回加载器，系统继续运行。 */
    if (aura_app_running()) {
        printk_impl("[EXC] 应用上下文异常(RIP=%016lx) -> 已隔离, 系统继续\n",
                    (unsigned long)rip);
        g_app_crashed = 1;
        aura_prog_exit();                    /* 不返回 */
    }
    /* 帧内 +360 处是【被异常打断的 RSP】(见 EXC_PROLOGUE 布局注释),
       从它回溯才能看到真正的调用链, 而不是异常入口自身。 */
    if (rsp >= 0x1000ULL) aura_dump_stack(*(const uint64_t *)(uintptr_t)(rsp + 360), 0);
    printk_impl("[EXC-PANIC] 未处理异常 RIP=%016lx RSP=%016lx CR2=%016lx (向量标记=%lu)\n",
                (unsigned long)rip, (unsigned long)rsp,
                (unsigned long)cr2, (unsigned long)vec);
    exc_lapic_eoi();                           /* 必发：否则该向量在 LAPIC ISR 中永久挂起 */
    printk_impl("[EXC-PANIC] 已发 LAPIC EOI, 停机保留现场\n");
}

/* irq_0: 定时器中断处理函数
 * 由Local APIC Timer触发（向量32），连接时钟中断到调度器
 * 流程: 保存寄存器 → 发送APIC EOI → sti启用中断 → 调用handle_irq(32)
 *       （内部执行注册的时钟 handler，handler 调 sched_run）→ cli → 恢复寄存器 → iretq
 *
 * EOI在handle_irq之前发送: 若handler分发idle任务（while(1){hlt}），EOI不会被延迟
 * sti在handle_irq之前执行: idle任务的hlt需要中断唤醒，中断门自动清除了IF标志
 * cli在恢复寄存器前执行: 防止pop期间中断破坏栈一致性
 * 安全性: ctx_switch为协作式（直接调用entry），调用entry时所有自旋锁已释放，嵌套中断不会死锁
 *  原"call sched_run"改为"call handle_irq(32)"——handle_irq 执行 irq_desc[32]
 *       的 handler 链（request_irq 注册的时钟 handler 内部调 sched_run），
 *       使中断控制与架构的 irq_desc/request_irq/handled_count 机制真实运行。
 *       irq_desc[32] 未注册时 handle_irq 安全返回（sched_run 有 sched_cpu_valid 守卫）。 */
__attribute__((naked)) void irq_0(void) {
    __asm__ __volatile__ (
        "pushq %rax\n\t"
        "pushq %rcx\n\t"
        "pushq %rdx\n\t"
        "pushq %rsi\n\t"
        "pushq %rdi\n\t"
        "pushq %r8\n\t"
        "pushq %r9\n\t"
        "pushq %r10\n\t"
        "pushq %r11\n\t"
        K42_SAVE_FPU
        /* LAPIC EOI 已上移到 handle_irq 入口统一完成（early-EOI）。
           本入口与 handle_irq 各发一次会把嵌套中断的 in-service 位一起清掉。 */
        "movb $0x20, %al\n\t"
        "outb %al, $0x20\n\t"       /* 8259 主片 EOI —— PIT 走 ExtINT 时必须
                                       清除 8259 ISR[0], 否则 PIT 只触发一次。
                                       (LAPIC 定时器路径时此写 8259 无害) */
        /* : 移除 sti —— 原设计"sti 后 call handle_irq"是为 idle 任务
           hlt 唤醒(见注释), 但代价是 handle_irq 全程 IF=1: 1000Hz 时钟中断
           可随时嵌套重入 handler。实测嵌套确实发生(tick 标记 B→C 同号后, C→Z 编号
           仍跳 3~7), 且崩溃形态为 triple fault 且所有异常现场打印(#PF/#DF/)全部
           未触发 —— 异常处理链(IDT/GDT/TSS/栈)本身被重入写坏。
           命令行模式无 sched_run/idle, 本就不需要在此开中断; iretq 返回时会从
           中断帧自动恢复 RFLAGS(IF=1), 中断在 handler 返回后立即恢复, 不会丢。 */
        "movl $32, %edi\n\t"
        "call handle_irq\n\t"
        "cli\n\t"
        K42_RESTORE_FPU
        "popq %r11\n\t"
        "popq %r10\n\t"
        "popq %r9\n\t"
        "popq %r8\n\t"
        "popq %rdi\n\t"
        "popq %rsi\n\t"
        "popq %rcx\n\t"
        "popq %rdx\n\t"
        "popq %rax\n\t"
        "iretq\n\t"
    );
}

/* ========== 终端命令执行(服务分派) ==========
 * 架构: 终端命令表(185 条)已随命令行核心迁入用户态 cm/Aura终端tty.aua。
 * 内核 fbcon 顶栏菜单、以及 as/终端.aua(GUI 终端) 都需要 terminal_execute_cmd,
 * 但两者只能经【内核导出表】解析符号 —— .aua 之间不互相解析。原实现把这里留成
 * 空弱桩并注释"运行时由加载器绑定", 而加载器只认内核导出表, 故:
 *   · as/终端.aua 因该符号未登记而【重定位失败被拒载】(桌面点终端打不开);
 *   · 顶栏菜单点了不执行(恒为空桩)。
 *
 * 【根治】改为经【服务注册表】分派 —— 与窗口管理 window 系、
 *   软件包 pkg 系、壁纸 wall 系薄壳同一张面: 
 *   1) 命令行核心(Aura终端tty.aua)在自身 main 里把真实实现注册为
 *      kapi_svc_register("terminal_execute_cmd", terminal_execute_cmd_real);
 *   2) 本函数登记进内核导出表, 任何 .aua 调用它都经导出表进来 -> svc_lookup 分派;
 *   3) 保留 __attribute__((weak)): 若将来有 ELF 与本文件同链, 其强定义仍可覆盖。
 *
 * 无递归风险: 终端模块源码内仅【定义】该函数(Aura终端tty.c:9363),
 *   全文件无自我调用, 故其内部命令执行路径不会绕回本分派器。
 * 未注册时: 返回 -38(ENOSYS), 与薄壳家族"未注册软失败"语义一致; 不返回 0,
 *   以免把"命令没执行"伪装成"执行成功"。 */
extern void *svc_lookup(const char *name);       /* 服务注册表.c */
__attribute__((weak)) int terminal_execute_cmd(const char *line) {
    int (*h)(const char *) = (int (*)(const char *))服务查找_总线("terminal_execute_cmd");
    if (!h) return -38;
    return h(line);
}

/* PIC 端口写（irq_1/irq_12 EOI 用）——运行库桩 无 outb 定义，内联裸汇编 */
static inline void k37_outb(uint16_t port, uint8_t val) {
    __asm__ __volatile__ ("outb %%al, %%dx" : : "a"(val), "d"(port));
}

/* IRQ1/IRQ12/IRQ2 改 naked（中断 handler 必须 iretq 结尾，普通 C 函数 ret
   会从栈顶弹 RIP 错误偏移）。PS/2 数据读取与状态机分发通过 call 调 C 实现，
   避免在汇编里做条件分支。 */
extern void k37_kbd_dispatch(void);
extern void k37_mouse_dispatch(void);

__attribute__((naked)) void irq_1(void) {
    __asm__ __volatile__ (
        "pushq %rax\n\t"
        "pushq %rcx\n\t"
        "pushq %rdx\n\t"
        "pushq %rsi\n\t"
        "pushq %rdi\n\t"
        "pushq %r8\n\t"
        "pushq %r9\n\t"
        "pushq %r10\n\t"
        "pushq %r11\n\t"
        K42_SAVE_FPU
        "call k37_kbd_dispatch\n\t"
        K42_RESTORE_FPU
        "movl $0x1B, %ecx\n\t"
        "rdmsr\n\t"
        "andl $0xFFFFF000, %eax\n\t"
        "movl $0, 0xB0(%rax)\n\t"   /* LAPIC EOI —— 键盘走 IO-APIC(IRQ1->向量33)
                                       fixed delivery, 必须写 LAPIC EOI 清除 ISR,
                                       否则键盘中断只触发一次 */
        "movb $0x20, %al\n\t"
        "outb %al, $0x20\n\t"     /* 8259 主片 EOI (兼容, 无害) */
        "popq %r11\n\t"
        "popq %r10\n\t"
        "popq %r9\n\t"
        "popq %r8\n\t"
        "popq %rdi\n\t"
        "popq %rsi\n\t"
        "popq %rdx\n\t"
        "popq %rcx\n\t"
        "popq %rax\n\t"
        "iretq\n\t"
    );
}

__attribute__((naked)) void irq_2(void) {   /* 级联（无实际操作） */
    __asm__ __volatile__ (
        "movb $0x20, %al\n\t"
        "outb %al, $0xA0\n\t"
        "outb %al, $0x20\n\t"
        "iretq\n\t"
    );
}

void irq_3(void)  { /* COM2 */ }
void irq_4(void)  { /* COM1 */ }
void irq_5(void)  { /* 硬盘 */ }
void irq_6(void)  { /* 软盘 */ }
void irq_7(void)  { /* 并口 */ }
void irq_8(void)  { /* RTC */ }
void irq_9(void)  { /* ACPI */ }
void irq_10(void) { /* 未使用 */ }
void irq_11(void) { /* 未使用 */ }

__attribute__((naked)) void irq_12(void) {
    __asm__ __volatile__ (
        "pushq %rax\n\t"
        "pushq %rcx\n\t"
        "pushq %rdx\n\t"
        "pushq %rsi\n\t"
        "pushq %rdi\n\t"
        "pushq %r8\n\t"
        "pushq %r9\n\t"
        "pushq %r10\n\t"
        "pushq %r11\n\t"
        K42_SAVE_FPU
        "call k37_mouse_dispatch\n\t"
        K42_RESTORE_FPU
        "movl $0x1B, %ecx\n\t"
        "rdmsr\n\t"
        "andl $0xFFFFF000, %eax\n\t"
        "movl $0, 0xB0(%rax)\n\t"   /* LAPIC EOI: 鼠标走 IO-APIC(IRQ12->向量44),
                                       fixed delivery 必须清 LAPIC ISR, 否则只触发一次 */
        "movb $0x20, %al\n\t"
        "outb %al, $0xA0\n\t"     /* PIC 从片 EOI */
        "outb %al, $0x20\n\t"     /* PIC 主片 EOI */
        "popq %r11\n\t"
        "popq %r10\n\t"
        "popq %r9\n\t"
        "popq %r8\n\t"
        "popq %rdi\n\t"
        "popq %rsi\n\t"
        "popq %rdx\n\t"
        "popq %rcx\n\t"
        "popq %rax\n\t"
        "iretq\n\t"
    );
}

/* 键盘 IRQ1 C 分发——读 0x64 状态确认有键盘数据后调驱动接口与管理状态机 */
void k37_kbd_dispatch(void) {
    /* 修复 IRQ1 竞态。原代码在 status&0x01==0 时直接 return, 但 8042 输出
       缓冲区数据可能比 IO-APIC IRQ 信号晚几十微秒到达——首次读 status 时 OBF
       还没置 1, 数据丢失。同时去掉冗余 status 检查: IRQ1 触发就调
       keyboard_handle_interrupt, 它内部根据 OBF 决定是否读 0x60 (无数据时 0x60
       返回 0xFF 已被过滤)。即便 AUX 位被 VirtualBox 误置, 读 0x60 也只是拿到
       0xFF 垃圾被 keyboard_process_scancode 丢弃。 */
    extern void keyboard_handle_interrupt(void);
    keyboard_handle_interrupt();
}

/* 鼠标 IRQ12 C 分发——读 0x64 状态确认有数据后调驱动接口与管理包状态机 */
void k37_mouse_dispatch(void) {
    uint8_t status;
    __asm__ __volatile__ ("inb %%dx, %%al" : "=a"(status) : "d"((uint16_t)0x64));
    if (status & 0x01) {
        extern void mouse_handle_interrupt(void);
        mouse_handle_interrupt();
    }
}

/* ========== 其他缺失函数 ========== */

int test_and_set_bit(int nr, void *addr) {
    (void)nr; (void)addr;
    return 0;
}

#ifndef __HAVE_ARCH_STRSPN
size_t strspn(const char *s, const char *accept) {
    const char *p;
    size_t count = 0;
    while (*s) {
        for (p = accept; *p; p++) {
            if (*s == *p) { count++; break; }
        }
        if (!*p) return count;
        s++;
    }
    return count;
}
#endif

/* stack_top64 由启动引导.S 在 .bss 段中定义 */
/* 如果链接器找不到，提供一个占位 */
static char __stack64_buf[16384] __attribute__((aligned(16)));
void *stack_top64 = &__stack64_buf[16384];
