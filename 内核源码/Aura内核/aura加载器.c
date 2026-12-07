// ============================================================================
/* 注释规则：二字词语，四字成语，五字短语，极简明了，只述所为，不作解释。 */
// AuraOS ELF 加载器 + 通用 ABI 兼容层 v1.1
//   · 静态 ELF64 (ET_EXEC)：PT_LOAD 段拷贝 + bss 清零 + 栈/堆固定高区
//   · 入口 `syscall` 指令(LSTAR/#UD/#GP 三通道)；int 0x80 门为 i386 寄存器约定兼容入口
//   · 现状：应用仍以 ring0 运行（页表 U=0），属待消除缺陷，不是设计目标
// ============================================================================

#include <stdint.h>
#include "模块总线.h"
#include <stdbool.h>
#include <string.h>
#include "Aura内核唯一总契约头.h"

/* 内核运行库(运行库桩.c)实现，未在头文件公开，此处显式声明。 */
unsigned long strtoul(const char *nptr, char **endptr, int base);

/* ==================== ELF64 结构（自给自足，不依赖外部头） ==================== */
typedef struct {
    uint32_t e_magic;          /* 0x464C457F "\x7FELF" */
    uint8_t  e_class;          /* 2=ELF64 */
    uint8_t  e_data;           /* 1=LE */
    uint8_t  e_version;
    uint8_t  e_osabi;
    uint8_t  e_abiver;
    uint8_t  e_pad[7];
    uint16_t e_type;           /* 2=ET_EXEC */
    uint16_t e_machine;        /* 0x3E=x86-64 */
    uint32_t e_version2;
    uint64_t e_entry;
    uint64_t e_phoff;
    uint64_t e_shoff;
    uint32_t e_flags;
    uint16_t e_ehsize;
    uint16_t e_phentsize;
    uint16_t e_phnum;
    uint16_t e_shentsize;
    uint16_t e_shnum;
    uint16_t e_shstrndx;
} Elf64_Ehdr;

typedef struct {
    uint32_t p_type;           /* 1=PT_LOAD */
    uint32_t p_flags;
    uint64_t p_offset;
    uint64_t p_vaddr;
    uint64_t p_paddr;
    uint64_t p_filesz;
    uint64_t p_memsz;
    uint64_t p_align;
} Elf64_Phdr;

typedef struct {
    uint32_t sh_name;
    uint32_t sh_type;          /* 1=PROGBITS 2=SYMTAB 3=STRTAB 4=RELA 9=REL */
    uint64_t sh_flags;
    uint64_t sh_addr;
    uint64_t sh_offset;
    uint64_t sh_size;
    uint32_t sh_link;          /* RELA/SYMTAB 关联的字符串表/符号表索引 */
    uint32_t sh_info;          /* RELA: 受重定位的段索引 */
    uint64_t sh_addralign;
    uint64_t sh_entsize;
} Elf64_Shdr;

typedef struct {
    uint32_t st_name;
    uint8_t  st_info;
    uint8_t  st_other;
    uint16_t st_shndx;
    uint64_t st_value;
    uint64_t st_size;
} Elf64_Sym;

typedef struct {
    uint64_t r_offset;         /* 需重定位的虚拟地址 */
    uint64_t r_info;           /* sym=>>32, type=&0xffffffff */
    int64_t  r_addend;
} Elf64_Rela;

#define SHT_SYMTAB  2
#define SHT_STRTAB  3
#define SHT_RELA    4
#define R_X86_64_64     1     /* S+A */
#define R_X86_64_PC32   2     /* S+A-P */
#define R_X86_64_PLT32  4     /* S+A-P (call) */
/* 关闭 PIE 的 x86-64 小代码模型用这两类绝对地址重定位（宽 4 字节）。
   装载时必须确认 S+A 能原样截断/符号扩展成 32 位，否则拒绝而非写错地址。 */
#define R_X86_64_32     10    /* S+A，零扩展 */
#define R_X86_64_32S    11    /* S+A，符号扩展 */
/* Rust 大代码模型：函数指针/虚表用 PC64，语义同 PC32，宽度 8 字节 */
#define R_X86_64_PC64   24    /* S+A-P (64-bit) */

/* 内核导出符号查询(内核导出符号.c) */
void *kernel_export_lookup(const char *name);

/* ==================== 程序地址布局（0-4GB 恒等映射内） ==================== */
/* 应用地址区间 [PROG_APP_LO, PROG_APP_HI) 是唯一策略源：落在 __mb2_stage 暂存区
   （引导期已排空、分配器永不发放）。改基址必须同步改这里，否则加载器拒绝而非静默踩踏。 */
#define PROG_APP_LO 0x01800000UL   /* 24MB：应用最低基址（BASE_任务管理器） */
/* 80MB 天花板：引擎镜像 ~77.5MB 已装进 64MB 暂存区。禁止把应用搬到 >=1GB ——
   那里是 framebuffer(0x80000000) 与 MMIO(0x81400000)，会把应用压进显存。 */
#define PROG_APP_HI 0x05000000UL   /* 80MB：应用天花板 = 暂存区内(≤_kernel_end) */
/* 栈/堆由 地址空间.c 单一分配源给出（base+固定偏移必然重叠）；这里只保留栈大小 */
#define PROG_STACK_SIZE 0x00100000UL
/* 元数据声明的 stack_size 是不可信输入，必须夹在合理区间：
   · 下限 64KB：argv/auxv 与常规调用链的最低可用量；
   · 上限 8MB：本内核任一应用的真实需求都远小于此，而更大的窗会把
     256MB 动态区挤占掉（栈窗失败会让整个应用装载失败并换址重试空转）。 */
#define PROG_STACK_MIN  0x00010000UL
#define PROG_STACK_MAX  0x00800000UL

/* ==================== .aua 装载元数据（全部可选） ==================== */
/* 加载器只按 key 解析，不看应用名/扩展名；旧包缺这些 key 时取默认值 */
struct app_load_meta {
    uint64_t align;      /* 镜像基址对齐（默认 4KB） */
    uint64_t span_min;   /* 最小连续跨度（默认 0 = 用实际段跨度） */
    uint64_t stack_size; /* 栈窗大小（默认 1MB） */
    /* 堆窗期望大小（默认 8MB，按档位降级）。每实例独占一窗：24MB 时动态区只够 6 个实例；
       需要大堆的包（引擎的 QuickJS）在元数据里显式声明 heap_size。 */
    uint64_t heap_size;
    int      exec_w;     /* 1=允许 W+X 段（默认，旧行为）；0=出现 W+X 段即拒绝 */
    /* 【换址重试】第几次装载尝试（0 = 首次）。地址窗分配/建表冲突时，
       调用方把它 +1 后重新调用，装载器据此换一个起始地址，而不是杀应用。 */
    uint32_t place_attempt;
};

static void app_meta_defaults(struct app_load_meta *m) {
    m->align      = 0x1000;
    m->span_min   = 0;
    m->stack_size = PROG_STACK_SIZE;
    m->heap_size  = 0x00800000ULL;      /* 8MB：见 struct app_load_meta 处说明 */
    m->exec_w     = 1;
    m->place_attempt = 0;
}

/* 装载返回码: 地址窗冲突/无位 → 换地址重试；页表资源/映射失败 → 重试无用。 */
#define ELF_RC_ADDR (-3)
#define ELF_RC_PT   (-4)

/* 在 .aua 头之后的元数据文本里找 key=value；分隔符 '\n' 或 ';'。 */
static uint64_t app_meta_u64(const uint8_t *d, uint32_t meta_len,
                             const char *key, uint64_t dflt) {
    const uint8_t *base = d + 12;                 /* AURA_HDR_SIZE */
    size_t klen = strlen(key);
    uint32_t p = 0;
    while (p < meta_len) {
        uint32_t q = p;
        while (q < meta_len && base[q] != '\n' && base[q] != ';') q++;
        if (q - p > klen && memcmp(base + p, key, klen) == 0 && base[p + klen] == '=')
            return (uint64_t)strtoul((const char *)base + p + klen, NULL, 0);
        p = q + 1;
    }
    return dflt;
}

static void app_meta_parse(const uint8_t *d, uint32_t meta_len, struct app_load_meta *m) {
    app_meta_defaults(m);
    m->align      = app_meta_u64(d, meta_len, "load_align",  m->align);
    m->span_min   = app_meta_u64(d, meta_len, "load_span",   m->span_min);
    m->stack_size = app_meta_u64(d, meta_len, "stack_size", m->stack_size);
    m->heap_size  = app_meta_u64(d, meta_len, "heap_size",  m->heap_size);
    m->exec_w     = (int)app_meta_u64(d, meta_len, "exec_w", (uint64_t)m->exec_w);
    if (m->align < 0x1000) m->align = 0x1000;
    /* 对齐必须是 2 的幂：非 2 幂时窗内对齐算式不是向上取整，换址每次都会落到窗外。
       归一到下一个 2 的幂（上限 2MB），而不是把整包判死。 */
    if (m->align & (m->align - 1)) {
        uint64_t a = 0x1000ULL;
        while (a < m->align && a < 0x200000ULL) a <<= 1;
        printk("[ELF] load_align=%lx 非 2 的幂 → 归一到 %lx\n",
               (unsigned long)m->align, (unsigned long)a);
        m->align = a;
    }
    if (m->stack_size == 0) m->stack_size = PROG_STACK_SIZE;
    /* 栈窗大小来自应用元数据（不可信输入）：超出 [64KB,8MB] 时
       夹到边界并出声，绝不原样透传给分配器/memset。 */
    if (m->stack_size < PROG_STACK_MIN || m->stack_size > PROG_STACK_MAX) {
        uint64_t adj = m->stack_size < PROG_STACK_MIN ? PROG_STACK_MIN : PROG_STACK_MAX;
        printk("[ELF] stack_size=%lx 超出 [%lx,%lx] → 夹到 %lx\n",
               (unsigned long)m->stack_size,
               (unsigned long)PROG_STACK_MIN, (unsigned long)PROG_STACK_MAX,
               (unsigned long)adj);
        m->stack_size = adj;
    }
    if (m->heap_size == 0) m->heap_size = 0x00800000ULL;
}

/* 与 用户态访问.h 的 UACCESS_APP_LO/HI 必须同源，否则"能装载却拒访问"；
   编译期断言钉住：改一边忘另一边即构建失败。 */
#include "用户态访问.h"
_Static_assert(UACCESS_APP_LO == PROG_APP_LO,
               "用户态访问.h 的 UACCESS_APP_LO 必须与 aura加载器.c 的 PROG_APP_LO 一致");
_Static_assert(UACCESS_APP_HI == PROG_APP_HI,
               "用户态访问.h 的 UACCESS_APP_HI 必须与 aura加载器.c 的 PROG_APP_HI 一致");

/* ==================== 运行状态 ==================== */
#define PROG_DEPTH_MAX  8
#define PROG_ARGV_MAX   64
#define PROG_CWD_MAX      512
#define PROG_CWD_DEFAULT  "/"
#define APP_NAME_MAX 64
#define PIPE_BUF_SIZE 65536
#define GENT_MAX 128
#define DIR_FD_MAX      8

/* per-任务(per-TID)运行上下文：由 sched_current_tid() 定位独立槽位，避免并发加载互相覆盖
   返回点/深度栈/堆顶/auxv/IO 路由（覆盖会让 exit 长跳到别人的返回点）。
   g_prog_ret_* 必须保持全局符号（内嵌汇编直接引用），exit 前由 ctx 重载；
   g_user_int_request / g_app_crashed 也被其它内核文件直接访问，保持全局。 */
/* 镜像基址不再登记/互斥：每次装载向地址空间分配器申请独立窗，由分配器保证不相交。 */
/* 槽数 32：覆盖 16 应用任务 + 终端嵌套 + 服务（原 8 槽在第 9 个并发起就串状态）。
   槽不回收是有意的 —— 同 TID 复用会继承脏状态，宁可耗尽也不串。 */
#define PROG_CTX_SLOTS 32
struct prog_ctx {
    uint32_t inited;                                 /* 1=已初始化(与 owner 分离: 无调度任务时 TID 合法值就是 0) */
    uint32_t owner;                                  /* 占用它的 TID(仅 inited==1 时有意义) */
    int      depth;                                  /* 原 g_elf_depth */
    int      state_sp;                               /* 原 g_state_sp */
    uint64_t ret_rsp_stack[PROG_DEPTH_MAX];          /* 原 g_ret_rsp_stack */
    uint64_t ret_rip_stack[PROG_DEPTH_MAX];
    uint64_t ret_rbp_stack[PROG_DEPTH_MAX];
    uint64_t brk_stack[PROG_DEPTH_MAX];
    uint64_t brk;                                    /* 原 g_brk */
    /* 本任务堆区间上限，按 base 相对推导（原用全局常量 ⇒ 各任务堆区间互相包含） */
    uint64_t heap_ceil;
    char     cwd[PROG_DEPTH_MAX][PROG_CWD_MAX];      /* 原 g_prog_cwd */
    char     name[PROG_DEPTH_MAX][APP_NAME_MAX];     /* 原 g_app_name */
    int      active[PROG_DEPTH_MAX];                 /* 原 g_app_active */
    uint64_t start_ms[PROG_DEPTH_MAX];               /* 本层应用启动时刻(uptime ms) */
    char     argv_str[PROG_ARGV_MAX][256];           /* 原 g_prog_argv_str */
    uint8_t  auxv_hdr[4096];                         /* 原 g_auxv_* */
    char     auxv_execfn[128];
    uint8_t  auxv_random[16];
    char     auxv_platform[16];
    int      in_fd, out_fd, err_fd;                  /* 原 g_user_in_fd/out_fd;  新增 err_fd */
    char     pipe_buf[PIPE_BUF_SIZE];                /* 原 g_pipe_* (捕获缓冲) */
    long     pipe_len, pipe_pos;
    int      pipe_mode;                              /* bit0=捕获 bit1=喂入 */
    /* 管道输入缓冲与捕获缓冲必须分离：单缓冲下"边喂入边捕获"会自噬，a|b|c 拓扑无法实现 */
    char     pipe_in_buf[PIPE_BUF_SIZE];
    long     pipe_in_len, pipe_in_pos;
    long     pipe_cap_total;                         /* 捕获总量(超限告警用) */
    char     path_buf[320];                          /* 原 sy_path_buf */
    int      dir_probe_n;                            /* 原 g_dir_probe_n */
    int      gente_count;                            /* 原 g_gent_* */
    char     gente_name[GENT_MAX][64];
    bool     gente_dir[GENT_MAX];
    char     dir_fd_path[DIR_FD_MAX][256];           /* 原 g_dir_fd_* */
    int      dir_fd_count;
    uint64_t top_ret_rsp, top_ret_rip, top_ret_rbp;  /* 本任务"最内层返回点"(g_prog_ret_* 的 per-task 副本) */
    uint64_t img_win[PROG_DEPTH_MAX];                 /* 每层镜像窗 lo（0=未分配），退出逐层归还 */
    /* 本层镜像窗 hi：uaccess 判据与递归校验需要完整 [lo,hi) */
    uint64_t img_win_hi[PROG_DEPTH_MAX];
    /* 本层堆/栈窗：退出按记录值归还，绝不靠 base+固定偏移重算（重算即与邻居重叠） */
    uint64_t heap_base, heap_ceil_set;
    uint64_t heap_base_stack[PROG_DEPTH_MAX];
    uint64_t heap_ceil_stack[PROG_DEPTH_MAX];
    uint64_t stk_win_lo[PROG_DEPTH_MAX], stk_win_hi[PROG_DEPTH_MAX];
    uint64_t hpb_win_lo[PROG_DEPTH_MAX], hpb_win_hi[PROG_DEPTH_MAX];
    uint64_t interp_win_lo[PROG_DEPTH_MAX], interp_win_hi[PROG_DEPTH_MAX];
    /* ring3 外部符号蹦床窗（每层一页，U=1）。ring0 层为 0。 */
    uint64_t thunk_win_lo[PROG_DEPTH_MAX], thunk_win_hi[PROG_DEPTH_MAX];
    /* ring3 层的应用侧堆顶：kmalloc 在 CPL3 下必须返回【用户地址】，
       不能把内核堆(高半区)指针交给应用。由窗口高址向下分配。 */
    uint64_t umalloc_cur[PROG_DEPTH_MAX];
    /* 本层私有页表根（0=该层用内核主页表）。按任务存，强杀回收与并发隔离都靠它。 */
    uint64_t mm_root[PROG_DEPTH_MAX];
    uint32_t ring3_plan[PROG_DEPTH_MAX];          /* 本层走 ring3（建表时决定） */
    uint32_t entered_ok[PROG_DEPTH_MAX];          /* 本层已执行过一次入口（防退出后重入） */
};
static struct prog_ctx g_prog_ctxs[PROG_CTX_SLOTS];

/* 取本任务上下文槽: TID 哈希 + 线性探测; 无调度任务上下文(tid=0)固定用 0 号槽。 */
extern uint32_t sched_current_tid(void);
static struct prog_ctx *prog_ctx_find(uint32_t t) {
    for (uint32_t i = 0; i < PROG_CTX_SLOTS; i++)
        if (g_prog_ctxs[i].inited && g_prog_ctxs[i].owner == t) return &g_prog_ctxs[i];
    return NULL;
}
static struct prog_ctx *prog_ctx(void) {
    uint32_t t = sched_current_tid();
    /* 两遍扫描：先找本任务槽，再找空闲槽。占用必须用 inited 判定 ——
       以 owner==0 当空闲会跳过 TID 0 已用槽的初始化，IO 路由留 0（应为 -1）→ 输出进 stdin，终端黑屏。 */
    for (uint32_t i = 0; i < PROG_CTX_SLOTS; i++)
        if (g_prog_ctxs[i].inited && g_prog_ctxs[i].owner == t) return &g_prog_ctxs[i];
    for (uint32_t i = 0; i < PROG_CTX_SLOTS; i++) {
        struct prog_ctx *c = &g_prog_ctxs[i];
        if (!c->inited) {
            c->inited = 1;
            c->owner = t;
            c->brk = 0;                           /* 堆顶由装载时给出的堆窗设定 */
            c->heap_base = 0;                     /* 0 = 尚无堆窗 */
            memset(&c->cwd[0][0], 0, sizeof(c->cwd));
            c->in_fd = -1;                        /* IO 路由默认 -1 */
            c->out_fd = -1;
            c->err_fd = -1;                       /* stderr 独立路由(默认=屏幕) */
            c->pipe_cap_total = 0;
            return c;
        }
    }
    /* 槽满兜底落 0 号槽会与其它任务共享状态，打印限流告警（原本静默发生） */
    {
        static int ctx_full_n = 0;
        if (ctx_full_n < 5) {
            ctx_full_n++;
            printk("[CTX] 警告: prog_ctx 槽满(%d), TID %u 落到 0 号槽 —— 状态可能串扰!\n",
                   (int)PROG_CTX_SLOTS, (unsigned)t);
        }
    }
    return &g_prog_ctxs[0];
}

/* 【进程资源槽位】本任务上下文在 g_prog_ctxs 里的稳定下标，作为"按进程分配的资源"的统一 key
   （VFS fd 表等）。用下标而不是 TID，是因为下标与 slot 生命周期一一对应、
   不会随 TID 复用而指到别人的资源；tid=0（内核主线程）固定落 0 号槽，
   与 prog_ctx() 的兜底行为一致。 */
/* 【用户态驱动】当前任务当前深度的应用页表根（0 = 用户态未建表）。
   驱动映射 MMIO/DMA 时需要知道"该往哪张页表里塞页"。 */
uint64_t aura_prog_mm_root(void)
{
    struct prog_ctx *c = prog_ctx();
    int d = c->depth - 1;
    if (d < 0) d = 0;
    return c->mm_root[d];
}

int aura_prog_slot(void) {
    return (int)(prog_ctx() - &g_prog_ctxs[0]);
}

/* 旧名 → 本任务 ctx 字段(宏映射; 引用点零改动) */
#define g_elf_depth        (prog_ctx()->depth)
#define g_state_sp         (prog_ctx()->state_sp)
#define g_ret_rsp_stack    (prog_ctx()->ret_rsp_stack)
#define g_ret_rip_stack    (prog_ctx()->ret_rip_stack)
#define g_ret_rbp_stack    (prog_ctx()->ret_rbp_stack)
#define g_brk_stack        (prog_ctx()->brk_stack)
#define g_brk              (prog_ctx()->brk)
/* 本任务堆窗：下界/上界成对使用；两者为 0 表示"尚无堆窗"，brk/mmap 直接 ENOMEM */
#define g_heap_base        (prog_ctx()->heap_base)
#define g_heap_ceil        (prog_ctx()->heap_ceil_set)
#define g_prog_cwd         (prog_ctx()->cwd)
#define g_app_name         (prog_ctx()->name)
#define g_app_active       (prog_ctx()->active)
#define g_prog_argv_str    (prog_ctx()->argv_str)
#define g_auxv_hdr         (prog_ctx()->auxv_hdr)
#define g_auxv_execfn      (prog_ctx()->auxv_execfn)
#define g_auxv_random      (prog_ctx()->auxv_random)
#define g_auxv_platform    (prog_ctx()->auxv_platform)
#define g_user_in_fd       (prog_ctx()->in_fd)
#define g_user_out_fd      (prog_ctx()->out_fd)
#define g_user_err_fd      (prog_ctx()->err_fd)
#define g_pipe_buf         (prog_ctx()->pipe_buf)
#define g_pipe_len         (prog_ctx()->pipe_len)
#define g_pipe_pos         (prog_ctx()->pipe_pos)
#define g_pipe_mode        (prog_ctx()->pipe_mode)
#define g_pipe_in_buf      (prog_ctx()->pipe_in_buf)
#define g_pipe_in_len      (prog_ctx()->pipe_in_len)
#define g_pipe_in_pos      (prog_ctx()->pipe_in_pos)
#define g_pipe_cap_total   (prog_ctx()->pipe_cap_total)
#define sy_path_buf        (prog_ctx()->path_buf)
#define g_dir_probe_n      (prog_ctx()->dir_probe_n)
#define g_gent_count       (prog_ctx()->gente_count)
#define g_gent_name        (prog_ctx()->gente_name)
#define g_gent_dir         (prog_ctx()->gente_dir)
#define g_dir_fd_path      (prog_ctx()->dir_fd_path)
#define g_dir_fd_count     (prog_ctx()->dir_fd_count)

/* exit 返回点：必须是全局符号（内嵌汇编直接引用）；并发下会互相覆盖，
   故另存 per-task 副本，加载跳转时写入本任务副本，exit 前重载回全局再长跳。 */
/* 内核页表根物理地址：必须在第一次切到应用窄表【之前】记下 —— 之后现读 CR3 只会读到窄表，
   恢复回去等于把内核留在窄视图（后续访问的段/页可能不在表里 → #PF）。0 = 尚未进过 ring3。 */
static uint64_t g_kern_pml4_phys = 0;

uint64_t        g_prog_ret_rsp = 0;
uint64_t        g_prog_ret_rip = 0;

/* 每层应用实例的地址空间根（PML4 物理地址）已移入 per-TID ctx 的 mm_root[]：
   全局数组会在两个任务同深度装载时互相覆盖（退出时回收别人的表）。
   退出（正常 exit / 异常隔离 / Ctrl+Alt+Q）三条路径都汇聚到同一处清理。 */
/* 帧指针：elf_run_buffer 的 epilogue 用 lea -0x28(%rbp) 恢复栈；exit 长跳回来
   若 rbp 不恢复，会以垃圾 rbp 算 rsp → #PF 套 #PF → triple fault（VBox Guru 1155）。 */
uint64_t        g_prog_ret_rbp = 0;

/* 换 CR3 过渡栈：位于内核 .bss（各应用私有页表都保留该区），
   只在 cli 之后、跳到应用之前的几条指令内使用，不做任何 C 调用。 */
static uint8_t g_xstack[512] __attribute__((aligned(16)));

/* 本任务"最内层返回点"的 per-task 副本：capture 写完全局后立即存 ctx（并发会覆盖），
   reload 在 exit 开头用 ctx 覆盖全局再长跳。 */
void prog_ret_capture(void) {
    struct prog_ctx *c = prog_ctx();
    c->top_ret_rsp = g_prog_ret_rsp;
    c->top_ret_rip = g_prog_ret_rip;
    c->top_ret_rbp = g_prog_ret_rbp;
}
void prog_ret_reload(void) {
    struct prog_ctx *c = prog_ctx();
    g_prog_ret_rsp = c->top_ret_rsp;
    g_prog_ret_rip = c->top_ret_rip;
    g_prog_ret_rbp = c->top_ret_rbp;
    /* 长跳回 ring0 前必须恢复内核页表：CR3 仍指向应用窄表时，访问表外页即 #PF（日志 GPFF<7）。
       放在 reload 而非 exit 入口，崩溃隔离路径也能覆盖；g_kern_pml4_phys==0 时不动。 */
    if (g_kern_pml4_phys) {
        extern void pt_switch(uint64_t pml4_phys);
        pt_switch(g_kern_pml4_phys);
    }
}

/* ==================== 失败路径清理（唯一入口） ====================
   本层资源（私有页表 + 镜像/栈/堆/解释器四窗）只有 prog_release_layer 一处回收：
   装载失败、正常退出、异常隔离、任务强杀四条路径都调它，避免各自漏一项。 */
static uint64_t pt_current_cr3(void) {
    uint64_t v;
    __asm__ __volatile__("mov %%cr3, %0" : "=r"(v) : : "memory");
    return v & ~0xFFFULL;
}
static void prog_release_layer(struct prog_ctx *c, int d, uint64_t pml4, uint64_t parent) {
    if (!c || d < 0 || d >= PROG_DEPTH_MAX) return;
    if (pml4) {
        c->mm_root[d] = 0;
        /* 当前 CR3 正指着本层表时先切走，否则回收后下一次访存即 #PF。 */
        if (pt_current_cr3() == pml4 && parent) pt_switch(parent);
        pt_free_app_space(pml4);
        /* 清掉该 CR3 的 VMA 记录。必须在 pt_free_app_space
           之后：那时本层页表已不是当前 CR3，本函数只丢记录，不会按当前 CR3
           去解映射；叶页已由 pt_free_tree 按 PTE_APP_FRAME 回收。重复调用安全。 */
        vma_release_space(pml4);
    }
    if (c->img_win[d])       mm_dyn_free(c->img_win[d]);
    if (c->stk_win_lo[d])    mm_dyn_free(c->stk_win_lo[d]);
    if (c->hpb_win_lo[d])    mm_dyn_free(c->hpb_win_lo[d]);
    if (c->interp_win_lo[d]) mm_dyn_free(c->interp_win_lo[d]);
    if (c->thunk_win_lo[d])  mm_dyn_free(c->thunk_win_lo[d]);
    c->img_win[d] = c->img_win_hi[d] = 0;
    c->stk_win_lo[d] = c->stk_win_hi[d] = 0;
    c->hpb_win_lo[d] = c->hpb_win_hi[d] = 0;
    c->interp_win_lo[d] = c->interp_win_hi[d] = 0;
    c->thunk_win_lo[d] = c->thunk_win_hi[d] = 0;
}

static void loader_buf_release_tid(uint32_t tid);       /* 定义见"在途缓冲栈"段 */

/* 任务被强杀时的清理入口：按 TID 回收在途包缓冲 + 各层动态窗/解释器窗/私有页表,
   并复位该任务上下文。幂等：已回收的层字段为 0, 重复调用即空操作。
   前置条件：该任务已不在任何 CPU 上运行。现状无调用者——IPC与进程管理.c kill 为协作式,
   目标任务在 syscall 边界自行 aura_prog_exit, 已走下方统一清理。 */
void aura_prog_reap(uint32_t tid) {
    struct prog_ctx *c = prog_ctx_find(tid);
    if (!c) return;
    loader_buf_release_tid(tid);
    uint64_t kern = pt_kernel_pml4_phys();
    for (int d = PROG_DEPTH_MAX - 1; d >= 0; d--) {
        prog_release_layer(c, d, c->mm_root[d], kern);
        c->active[d] = 0;
        c->ring3_plan[d] = 0;
        c->entered_ok[d] = 0;
        c->start_ms[d] = 0;
    }
    c->depth = 0;
    c->state_sp = 0;
    c->brk = 0;
    c->heap_base = 0;
    c->heap_ceil_set = 0;
    c->top_ret_rsp = c->top_ret_rip = c->top_ret_rbp = 0;
}

static uint64_t sy_rdmsr(uint32_t msr);                 /* 定义见下方 MSR 段 */
static void     sy_wrmsr(uint32_t msr, uint64_t val);
#define MSR_FS_BASE_ADDR  0xC0000100ull                 /* 与下方 MSR_FS_BASE 同值(此处提前用) */
static uint64_t g_kernel_tls_base = 0;                  /* 进入应用前保存的内核 TLS 基址 */
static int      g_kernel_tls_saved = 0;

/* 由 elf_run_buffer 在【最外层进入前】调用: 保存内核自己的 TLS 基址 */
void prog_save_kernel_tls(void) {
    g_kernel_tls_base = sy_rdmsr((uint32_t)MSR_FS_BASE_ADDR);
    g_kernel_tls_saved = 1;
}

/* 1 = 当前执行流在 CPL3（定义在下方 ring3 基础设施区）。 */
extern volatile int g_ring3_active;

/* 由 aura_prog_exit 汇编在长跳前调用: 恢复内核 TLS 基址 + 收口中断上下文。
   资源回收不在本函数做 —— 长跳落到 elf_run_buffer 的统一清理块后由
   prog_release_layer 回收（失败/退出/强杀同一入口）。 */
void prog_on_exit_cleanup(void) {
    /* ① ring3 执行流结束: 清标志。否则长跳回内核后第一次 syscall 会被误判
       为"来自 CPL3"，切栈并 iretq 到 0x1B/0x23 —— 那是下一个应用才该有的返回路径。 */
    g_ring3_active = 0;
    /* ② 恢复内核 TLS 基址(仅当被应用改过且我们保存过时才写回, 避免无谓 wrmsr) */
    if (g_kernel_tls_saved &&
        sy_rdmsr((uint32_t)MSR_FS_BASE_ADDR) != g_kernel_tls_base) {
        sy_wrmsr((uint32_t)MSR_FS_BASE_ADDR, g_kernel_tls_base);
    }
    /* ③ 本长跳可能正抛弃一个中断上下文（#PF/#GP 发生在时钟中断的用户钩子里）：
       必须先收口 —— 补发 EOI、清 RUNNING、退嵌套计数。否则该向量永久 in-service，
       100Hz 定时器再也不送达（实测顶栏时钟停走/光标停闪）。 */
    extern void irq_abandon_ctx(void);
    irq_abandon_ctx();
    /* ④ 【锁收口】长跳直接绕过函数的解锁路径：若异常/强杀正好落在
       VFS 元数据区或 VMA 临界区内，锁会永久停在占用态 —— 之后每一次文件
       操作 / mmap 都在关中断下自旋（现场表现："按了 Ctrl+Alt+Q 之后整机卡死"，
       且崩的不是肇事点）。所有长跳都经过本函数，这里统一清一次。 */
    extern void vfs_meta_abort(void);
    extern void vma_lock_abort(void);
    vfs_meta_abort();
    vma_lock_abort();
}

int             g_app_crashed = 0;          /* 应用异常/被终止标志(长跳回加载器后转成返回码) */

/* 供异常处理器判断"当前是否在 .aua 应用上下文中"：是则走隔离（返回 -2，调用者继续），
   否则保留原内核停机诊断。 */
int aura_app_running(void) { return g_elf_depth > 0; }

/* 用户地址判定：按【本层实际窗】而不是全局常量区间 —— 窗由分配器动态给出，两把尺不可能同时正确。
 * kind: 0=任意(镜像+栈+堆) 1=只要动态窗(栈/堆) 2=只要镜像窗
 * 返回: 1 允许 / 0 拒绝 / -1 无窗信息（调用方回退静态判据） */
int aura_user_range_ok(uintptr_t addr, size_t len, int kind) {
    struct prog_ctx *c;
    int d;
    if (len == 0) return 1;
    if (addr == 0) return 0;
    if (g_elf_depth <= 0) return -1;              /* 内核/引导上下文：无窗 */
    c = prog_ctx();
    d = g_elf_depth - 1;
    if (d < 0 || d >= PROG_DEPTH_MAX) return -1;

    /* 减法形式且必须显式判上界：addr>hi 时 hi-addr 回绕成巨大值，只判下界等于不判 */
    if (kind != 2) {
        if (c->stk_win_lo[d] && c->stk_win_hi[d] > c->stk_win_lo[d] &&
            addr >= c->stk_win_lo[d] && addr < c->stk_win_hi[d] &&
            len <= c->stk_win_hi[d] - addr) return 1;
        if (c->hpb_win_lo[d] && c->hpb_win_hi[d] > c->hpb_win_lo[d] &&
            addr >= c->hpb_win_lo[d] && addr < c->hpb_win_hi[d] &&
            len <= c->hpb_win_hi[d] - addr) return 1;
        if (kind == 1) return 0;
    }
    if (c->img_win[d] && c->img_win_hi[d] > c->img_win[d] &&
        addr >= c->img_win[d] && addr < c->img_win_hi[d] &&
        len <= c->img_win_hi[d] - addr) return 1;
    return 0;
}

/* syscall 追踪环：异常时 dump 崩溃前最近的调用。g_st_depth 记录调用时深度，
   只看 depth>0，避免终端模块的 yield 风暴把应用记录挤出环。 */
#define SYSTRACE_N 32
static uint64_t g_st_num[SYSTRACE_N];
static uint64_t g_st_a0[SYSTRACE_N];
static uint64_t g_st_a1[SYSTRACE_N];
static uint8_t  g_st_depth[SYSTRACE_N];
static int      g_st_idx = 0;

/* 打印应用(depth>0)最近发出的 syscall。
 * 只在【应用崩溃】(#GP/#UD 隔离)与动态链接自检失败时调用 —— 异常路径的故障报告，
 * 不是成功路径的探针。最多 17 行，换来能定位"崩在第几个 syscall、调的什么"。 */
static void dump_syscall_trace(void) {
    printk("[TRACE] 崩溃前应用 syscall (新→旧, num/arg0/arg1):\n");
    int shown = 0;
    for (int n = 0; n < SYSTRACE_N && shown < 16; n++) {
        int k = (g_st_idx - 1 - n) & (SYSTRACE_N - 1);
        if (g_st_depth[k] == 0) continue;
        printk("  #%d: %lu 0x%lx 0x%lx\n", n,
               (unsigned long)g_st_num[k],
               (unsigned long)g_st_a0[k],
               (unsigned long)g_st_a1[k]);
        shown++;
    }
    if (shown == 0) printk("  (无应用 syscall 记录 —— 说明崩在【第一次 syscall 之前】)\n");
}

/* ring3 开关：默认 0 = 应用在 ring0 执行。置 1 时只有路径匹配 filter 的应用经 iretq 进 CPL3。
 * 必须带路径过滤：迁移是逐个做的（终端还有 117 个内核符号未迁，进 ring3 必崩），
 * 过滤器让"迁移一个验证一个"，出问题可单点回退。 */
int g_ring3_enabled = 0;
static const char *g_ring3_path_filter = 0;

/* ring3→ring0 的入口内核栈（TSS.rsp0）：CPL3 下任何中断/异常都要切到它，
 * 与内核主线共用会互相踩栈。局限：只有【全局】一份 ⇒ 多 ring3 任务共用，
 * 单核单应用可用，并发多应用不行。
 * 64KB：ring3 应用的一次 syscall 可能嵌套加载/执行子应用(命令包)，
 * 16KB 在"终端→命令包→打印"这条链上余量不足。 */
static char g_ring3_kstack[65536] __attribute__((aligned(16)));

/* 1 = 当前执行流正在 CPL3 运行。syscall 入口据此区分来源：
 * CPL3 必须切内核栈并用 iretq 回 CPL3；CPL0(ring0 应用/嵌套应用) 原地返回。
 * 应用运行期间方为 1；进入内核第一件事就是清 0，退出/异常统一清 0。 */
volatile int g_ring3_active = 0;

void ring3_set_enabled(int on) { g_ring3_enabled = on ? 1 : 0; }
int  ring3_get_enabled(void)   { return g_ring3_enabled; }
void ring3_set_path_filter(const char *sub) { g_ring3_path_filter = sub; }
const char *ring3_path_filter(void) { return g_ring3_path_filter; }
uint64_t ring3_kstack_top(void) {
    return (uint64_t)(uintptr_t)&g_ring3_kstack[sizeof(g_ring3_kstack)];
}

/* 路径是否属于 ring3 目标（朴素子串匹配，不依赖 strstr 可用性） */
int ring3_app_eligible(const char *path) {
    if (!g_ring3_enabled) return 0;
    if (!g_ring3_path_filter) return 1;          /* 无过滤 = 全部 */
    if (!path) return 0;
    for (const char *p = path; *p; p++) {
        const char *a = p, *b = g_ring3_path_filter;
        while (*a && *b && *a == *b) { a++; b++; }
        if (!*b) return 1;
    }
    return 0;
}

/* 【ring3 验证专用】强制走同步加载（不任务化）：任务化路径传给应用的是内核指针 argv，
 * 而 Aura 原生 syscall 无 copy_from_user，CPL3 下无法安全读内核指针 ⇒ 只能同步。 */
static int g_ring3_force_sync = 0;
void ring3_set_force_sync(int on) { g_ring3_force_sync = on ? 1 : 0; }
int  ring3_force_sync_active(void) { return g_ring3_force_sync; }

/* 开机首帧清屏请求。
   任务化宿主(引导菜单第一项)没有 headless 分支里的 fbcon_clear(), 不补这一步会把
   一整屏内核初始化 + 应用加载日志留在用户界面顶端(影响观感)。
   置位方: aura_init_main_elf(引导 init 任务)。消费方: 加载器在【真正进应用之前】
   清一次 —— 那里连 [TASK]/[ELF]/[地址空间]/[RING3] 都打完了, 清屏才能得到干净首帧。
   只对开机首个应用生效, 故终端/桌面里启动的应用不会被清屏打断。 */
int g_boot_clear_pending = 0;

/* 进入 CPL3：唯一正确方式是 iretq + 栈帧携带用户段选择子
 *     SS(0x23) RSP RFLAGS CS(0x1B) RIP
 * 前提（缺一即 #GP 或 #PF）：CS/SS 的 RPL=3；被访问页逐级 U=1。
 * RFLAGS 置 IF=1 使应用可被时钟中断抢占；刻意不置 IOPL（否则应用可直接 in/out）。 */
void arch_enter_user(uint64_t entry, uint64_t user_rsp) {
    uint64_t cs = 0x1B, ss = 0x23, rflags = 0x202;
    printk("[RING3] 进入 CPL3: entry=%lx rsp=%lx (CS=%lx SS=%lx)\n",
           (unsigned long)entry, (unsigned long)user_rsp,
           (unsigned long)cs, (unsigned long)ss);
    /* 开机首次进应用: 启动日志已经全部落到串口/日志环, 这里清一次屏, 用户第一眼即界面本体 */
    if (g_boot_clear_pending) {
        extern void fbcon_clear(void);
        g_boot_clear_pending = 0;
        fbcon_clear();
    }
    __asm__ __volatile__(
        "mov %[ss], %%rax\n\t" "push %%rax\n\t"
        "mov %[rs], %%rax\n\t" "push %%rax\n\t"
        "mov %[rf], %%rax\n\t" "push %%rax\n\t"
        "mov %[cs], %%rax\n\t" "push %%rax\n\t"
        "mov %[ip], %%rax\n\t" "push %%rax\n\t"
        /* 用户态不得继承内核寄存器内容（否则等于把它当寄存器文件用） */
        "xor %%rax, %%rax\n\t" "xor %%rbx, %%rbx\n\t" "xor %%rcx, %%rcx\n\t"
        "xor %%rdx, %%rdx\n\t" "xor %%rsi, %%rsi\n\t" "xor %%rdi, %%rdi\n\t"
        "xor %%rbp, %%rbp\n\t" "xor %%r8,  %%r8\n\t"  "xor %%r9,  %%r9\n\t"
        "xor %%r10, %%r10\n\t" "xor %%r11, %%r11\n\t" "xor %%r12, %%r12\n\t"
        "xor %%r13, %%r13\n\t" "xor %%r14, %%r14\n\t" "xor %%r15, %%r15\n\t"
        "iretq\n\t"
        :
        : [ip] "r"(entry), [rs] "r"(user_rsp),
          [cs] "r"(cs), [ss] "r"(ss), [rf] "r"(rflags)
        : "rax", "memory");
    for (;;) { __asm__ __volatile__("cli; hlt"); }   /* 不会到达 */
}

/* ==================== ring3 syscall 入口（LSTAR） ====================
   为什么必须另开一个入口，而不是复用 #UD 陷阱页：
     陷阱页的 ud2 只在 CPL0 下才会触发 #UD（ring0 应用的 syscall 走的是异常模拟）；
     CPL3 的 syscall 会真正按 IA32_LSTAR 跳转，且【不切栈】——RSP 仍是用户栈、
     STAR 已把 CS/SS 换成内核段(0x08/0x10)、SFMASK 已清 IF。此时若直接 ud2，
     异常帧会压在用户栈上，TSS.rsp0 完全不参与，等于放弃内核栈隔离。

   入口职责（只做搬运，不做策略）：
     1) 区分来源：用【进入时的 RSP 是否落在本 ring3 应用的栈窗内】判断。
        为什么不用全局 g_ring3_active：它是全 CPU/全任务共享的。timer 抢占后
        调度器可能在同一 CPU 上切到别的 ring0 任务，此时标志仍是 1，那个任务的
        syscall 会被误判成 CPL3 —— 切内核栈 + iretq 到 0x1B/0x23，必崩
        (实测: ring3 终端里 gui 拉起桌面任务, 桌面首条 syscall 即崩)。
        栈窗是每个应用独占的，RSP 落在里面当且仅当该应用在 CPL3 发 syscall。
        注：真正严谨的做法是 swapgs + 每 CPU 标志，留待后续。
     2) 保存用户 RSP/RIP/RFLAGS(syscall 只用 rcx/r11 传返回点，不压栈)与进入时 CR3。
     3) 统一以 15 个通用寄存器组成 regs[] 交给 C 层，与 #UD 路径同一套参数布局。
     4) 回 CPL3 前把 CR3 换回进入时的值（内核函数可能调用 loader_kernel_pml4()
        切到内核主页表；内核表里应用页 U=0，带着它 iretq 必 #PF）。
        用进入时快照而不是 g_elf_depth 反查：嵌套/并发加载会让深度偏移失效。 */
long aura_syscall_dispatch(long num, long a0, long a1, long a2, long a3, long a4, long a5);
/* P0-2: from_user 区分 CPL3/CPL0 来源。只有 CPL3 来源强制用户指针边界
   （见 dispatch_core 前的注释）；CPL0 与内核同权限且既有 ABI 会传内核堆缓冲。 */
static long dispatch_core(long num, long a0, long a1, long a2, long a3, long a4,
                          long a5, int from_user);

static volatile uint64_t g_sys_u_rsp;      /* 进入时的用户 RSP */
static volatile uint64_t g_sys_u_rip;      /* rcx: 返回地址 */
static volatile uint64_t g_sys_u_flags;    /* r11: 用户 RFLAGS */
static volatile uint64_t g_sys_cr3;        /* 进入时的 CR3(返回前恢复) */
static uint64_t g_sys_kstack_top;          /* 内核栈顶（aura_lstar_init 填充） */
/* 当前 ring3 应用的用户栈窗 [lo, hi)：syscall 入口据此区分 CPL3/CPL0 来源 */
static volatile uint64_t g_ring3_stk_lo, g_ring3_stk_hi;

static uint64_t ring3_read_cr3(void) {
    uint64_t v;
    __asm__ __volatile__("mov %%cr3, %0" : "=r"(v));
    return v;
}

long aura_syscall_regs(uint64_t *regs, int from_user) {
    long r = dispatch_core((long)regs[0], (long)regs[5], (long)regs[4],
                           (long)regs[3], (long)regs[9], (long)regs[7],
                           (long)regs[8], from_user);      /* a5 = r9 */
    if (from_user) {
        extern void pt_switch(uint64_t pml4_phys);
        uint64_t want = g_sys_cr3;
        if (want && ring3_read_cr3() != want) pt_switch(want);
    }
    return r;
}

__asm__(
    ".globl aura_syscall_entry\n"
    ".type aura_syscall_entry,@function\n"
    "aura_syscall_entry:\n"
    "    cmpq g_ring3_stk_lo(%rip), %rsp\n"
    "    jb 9f\n"                          /* 低于栈窗 ⇒ CPL0 来源 */
    "    cmpq g_ring3_stk_hi(%rip), %rsp\n"
    "    jae 9f\n"                         /* 高于栈窗 ⇒ CPL0 来源 */
    /* ---------- 来自 CPL3 ---------- */
    "    movq %rsp, g_sys_u_rsp(%rip)\n"
    "    movq %rcx, g_sys_u_rip(%rip)\n"
    "    movq %r11, g_sys_u_flags(%rip)\n"
    "    movq g_sys_kstack_top(%rip), %rsp\n"
    "    push %r15\n" "    push %r14\n" "    push %r13\n" "    push %r12\n"
    "    push %r11\n" "    push %r10\n" "    push %r9\n"  "    push %r8\n"
    "    push %rbp\n" "    push %rdi\n" "    push %rsi\n" "    push %rdx\n"
    "    push %rcx\n" "    push %rbx\n" "    push %rax\n"
    "    movq %cr3, %rax\n"                /* rax 已入 regs[0]，可安全借用 */
    "    movq %rax, g_sys_cr3(%rip)\n"
    "    mov %rsp, %rdi\n"
    "    mov $1, %esi\n"
    "    sub $8, %rsp\n"                   /* SysV: call 前须 16 字节对齐 */
    "    call aura_syscall_regs\n"
    "    add $8, %rsp\n"
    "    mov %rax, 0(%rsp)\n"              /* 返回值落在 rax 槽 */
    "    pop %rax\n" "    pop %rbx\n" "    pop %rcx\n" "    pop %rdx\n"
    "    pop %rsi\n" "    pop %rdi\n" "    pop %rbp\n" "    pop %r8\n"
    "    pop %r9\n"  "    pop %r10\n" "    pop %r11\n" "    pop %r12\n"
    "    pop %r13\n" "    pop %r14\n" "    pop %r15\n"
    /* 回 CPL3 的 iretq 帧：SS RSP RFLAGS CS RIP */
    "    pushq $0x23\n"
    "    pushq g_sys_u_rsp(%rip)\n"
    "    pushq g_sys_u_flags(%rip)\n"
    /* 【关键修复】上面压的是 R11，也就是 SYSCALL 刚进入时保存的
       RFLAGS —— 而 SYSCALL 会按 SFMASK 先把 IF 清掉再存，所以这份标志里
       IF=0。原样 iretq 回去，应用从【第一次系统调用】起就一直运行在关中断
       状态：时钟中断再也打不进来 → 抢占不发生、睡着的任务永远不被唤醒。
       实测：14 秒内上下文切换恒为 2 次、就绪恒为 0、sched_sleep 永不返回。
       返回用户态必须恢复 IF=1（否则应用不可抢占），这里对栈上那份标志
       直接置位，不动任何寄存器（rax 此时是返回值）。 */
    "    orq $0x200, (%rsp)\n"
    "    pushq $0x1B\n"
    "    pushq g_sys_u_rip(%rip)\n"
    "    movl $1, g_ring3_active(%rip)\n"
    "    iretq\n"
    /* ---------- 来自 CPL0：栈不动，按 SysV 语义回到 rcx ---------- */
    "9:\n"
    "    push %r15\n" "    push %r14\n" "    push %r13\n" "    push %r12\n"
    "    push %r11\n" "    push %r10\n" "    push %r9\n"  "    push %r8\n"
    "    push %rbp\n" "    push %rdi\n" "    push %rsi\n" "    push %rdx\n"
    "    push %rcx\n" "    push %rbx\n" "    push %rax\n"
    "    mov %rsp, %rdi\n"
    "    xor %esi, %esi\n"
    "    sub $8, %rsp\n"
    "    call aura_syscall_regs\n"
    "    add $8, %rsp\n"
    "    mov %rax, 0(%rsp)\n"
    "    pop %rax\n" "    pop %rbx\n" "    pop %rcx\n" "    pop %rdx\n"
    "    pop %rsi\n" "    pop %rdi\n" "    pop %rbp\n" "    pop %r8\n"
    "    pop %r9\n"  "    pop %r10\n" "    pop %r11\n" "    pop %r12\n"
    "    pop %r13\n" "    pop %r14\n" "    pop %r15\n"
    "    push %r11\n"                      /* 恢复用户 RFLAGS（IF 等） */
    "    popfq\n"
    "    jmp *%rcx\n"                      /* syscall 的返回地址 */
    ".size aura_syscall_entry, .-aura_syscall_entry\n"
);

/* 应用入口初始 RSP(诊断: 对比崩溃时 rsp, 判断栈指针是否被应用改错) */
uint64_t        g_app_entry_sp = 0;


/* cwd / 运行应用名 / auxv 三者均已 per-TID 化（prog_ctx，旧名由上方宏映射转发）。
 * 目录伪 fd 表同样 per-TID 化（dir_fd_path / dir_fd_count）。 */
/* 目录伪 fd 基址 2000：VFS 的 MAX_FDS=256，原 100+idx 与真实 fd 号段重叠，
   sy_close 透传会误关他人的真实 fd。判定仍用 ">= DIR_FD_BASE"。 */
#define DIR_FD_BASE     2000

/* 文件系统/串口接口 */
extern int sys_mkdir(const char *path);
extern ssize_t sys_read(int fd, void *buf, size_t count);
extern ssize_t sys_write(int fd, const void *buf, size_t count);
extern off_t sys_lseek(int fd, off_t offset, int whence);
extern int sys_listdir(const char *path, void (*cb)(const char *name, bool is_dir, void *arg), void *arg);
extern int dbg_putchar(int c);
extern void kprint_raw(const char *s, long len);   /* AURA_SYS_PUTN: 按长度输出(二进制安全) */
extern uint64_t 平台_取微秒(void);
extern int sys_open(const char *path, int flags, int mode);
extern int sys_close(int fd);
extern int sys_create_file(const char *path);

/* 用户态 IO 路由（命令重定向）与管道缓冲：均已 per-TID 化（in_fd/out_fd/pipe_*）。
 * -1 = 默认屏幕/无输入；管道模式下前一条命令的输出被捕获到 64KB 内存，作为下一条的 stdin。 */

/* 跟踪模式——开启后, 应用加载时的内核服务绑定记录写入日志环(供 strace 显示) */
static int g_trace_on = 0;
extern void klog_put(const char *s, int len);

/* 命令中断请求（Ctrl+C）：键盘置位，应用每次 syscall 入口检查 ——
   有应用在跑则标记异常并长跳回加载器（等效终止），空闲时仅回显 ^C。 */
volatile int g_user_int_request = 0;
/* Ctrl+Z 挂起请求（ps2_km.c 写，syscall 入口消费）：AP 核 IF=0 无法外部抢占，
   挂起只能由任务自己在【可观察点】(syscall 入口)主动让出。 */
volatile int g_user_susp_request = 0;
/* 丢弃过期挂起请求：终端在【执行命令之前】调用 —— 否则在提示符上按的 Ctrl+Z
   会留到下一个应用的第一次 syscall，表现为"应用刚启动就莫名被挂起"。 */
int sys_susp_request_clear(void) {
    g_user_susp_request = 0;
    return 0;
}
extern void aura_prog_exit(void);

/* 应用可见的 stdio 必须经【路由层】：直接映射裸 FS 版会绕过重定向与管道
   （`cat f | wc` 恒 0 字节、`tr < p1` 无输出、`>` 无效）。
   包装保持 ulib 声明的 int/size_t ABI，内部转发 sy_read/sy_write（需前置声明，否则隐式 int 冲突）。 */
long sy_read(long fd, void *buf, long count);
long sy_write(long fd, const void *buf, long count);

/* rt_sigreturn(号 15) 分支要把 syscall 上下文转交 信号层.c 的 sg_sigreturn()，
   它需要 regs 指针；regs 由本文件后部的 aura_ud_dispatch() 记录在 g_sig_regs 里，
   故此处（使用点之前）前置声明。 */
static uint64_t *sig_regs_for_dispatch(void);
ssize_t sys_read_rt(int fd, void *buf, size_t count) {
    return (ssize_t)sy_read((long)fd, buf, (long)count);
}
ssize_t sys_write_rt(int fd, const void *buf, size_t count) {
    return (ssize_t)sy_write((long)fd, buf, (long)count);
}

static int sy_user_out_active(void) {
    return (g_pipe_mode & 1) || (g_user_out_fd >= 0);
}

/* 管道捕获按位 "& 1"：令"喂入+捕获"同时成立（a|b|c 的中间段需要）；
   超限不再静默，记入 cap_total 供告警。 */
static long sy_user_out_write(const void *buf, long count) {
    if (g_pipe_mode & 1) {                           /* 管道捕获 */
        g_pipe_cap_total += count;
        long space = PIPE_BUF_SIZE - g_pipe_len;
        if (space <= 0) return count;
        long n = (count > space) ? space : count;
        for (long i = 0; i < n; i++)
            g_pipe_buf[g_pipe_len + i] = ((const char *)buf)[i];
        g_pipe_len += n;
        return count;
    }
    if (g_user_out_fd >= 0)                      /* 写失败必须如实返回，不能报 count */
        return (long)sys_write(g_user_out_fd, buf, (size_t)count);
    return count;
}

/* Aura 原生 ABI（as/ 用户态应用专用）：号段 0x5000+ 与通用 ABI(0-300) 隔离。
   kmalloc/kfree/printk/snprintf/sched_* 已在 Aura内核唯一总契约头.h 声明，此处只补 time_get_now。 */
extern int time_get_now(int *ph, int *pm, int *ps);

/* ABI 号表唯一权威源：契约号不再本文件硬编码（曾有本文件/ulib.h/ulinux.h 三份无防漂移）。
 * 纪律：已发布号永不修改、永不复用，新号只能追加。 */
#include "AuraABI.h"
/* 接口契约（238 条导出符号原型，用户态/内核唯一真值源）：
   本文件用其中的 e1000e_tx_packet / e1000e_rx_poll 兑现两个网络契约号。 */
#include "Aura内核接口.h"

/* 静态断言钉死契约来源：有人在本文件另写一套号，编译期即失败 */
_Static_assert(AURA_SYS_PUTS == 0x5000L, "Aura原生 ABI 号不可改动（契约）");
_Static_assert(AURA_SYS_NET_XMIT == 0x500BL, "Aura原生 ABI 号不可改动（契约）");
_Static_assert(AURA_NR_read == 0, "Linux 号必须与 ABI 契约一致");
_Static_assert(AURA_NR_mkdir == 83, "Linux 号必须与 ABI 契约一致");
_Static_assert(AURA_NR_futex == 202, "Linux 号必须与 ABI 契约一致");

/* 既有代码用 AURA_SYS_*（头文件已提供同名宏），此处无需再定义；改名只改头文件一处 */


/* ==================== 路径根映射：通用风格统一根 "/" ==================== */
/* sy_path_buf 已 per-TID 化(prog_ctx.path_buf, 旧名宏映射)。 */

/* 【cwd 解析】base + "/" + rel 规范化（处理 "."、".."、重复 '/'），结果写进本进程的
   sy_path_buf。用于让 chdir 真正生效：原实现把 "./x" 补成根下 "/x"（"." 被
   当成根），于是 `cd /tmp` 之后 `./a` 仍然打开 `/a` —— chdir 形同虚设，
   而 sys_chdir/sys_getcwd 明明都在、shell 也在每命令前同步 cwd。 */
static long sy_getcwd(char *buf, long size);     /* 定义在通用文件 syscall 一节 */
static const char *sy_path_join(const char *base, const char *rel) {
    char joined[640];
    snprintf(joined, sizeof(joined), "%s/%s", (base && base[0]) ? base : "/", rel);

    char *out = sy_path_buf;
    int olen = 1;
    out[0] = '/';
    int starts[64];
    int sp = 0;
    const char *p = joined;
    while (*p) {
        while (*p == '/') p++;
        if (!*p) break;
        const char *seg = p;
        while (*p && *p != '/') p++;
        int slen = (int)(p - seg);
        if (slen == 1 && seg[0] == '.') continue;                 /* "." */
        if (slen == 2 && seg[0] == '.' && seg[1] == '.') {        /* ".." 回退一段 */
            if (sp > 0) { sp--; olen = starts[sp]; if (olen < 1) olen = 1; }
            continue;
        }
        if (olen + slen + 2 >= (int)sizeof(((struct prog_ctx *)0)->path_buf)) break;  /* 截断，不越界 */
        if (sp < 64) starts[sp++] = olen;
        for (int i = 0; i < slen; i++) out[olen++] = seg[i];
        out[olen++] = '/';
    }
    if (olen > 1) olen--;                                          /* 去尾 '/' */
    out[olen] = '\0';
    return out;
}

static const char *sy_map_path(const char *p) {
    if (!p) return p;
    if (p[0] == '/') {
        /* 已是根路径，原样使用 */
        return p;
    }
    /* 显式相对路径（"./x"、"../x"、"."、".."）按 cwd 解析 —— POSIX 核心行为 */
    if (p[0] == '.' && (p[1] == '/' || p[1] == '.' || p[1] == '\0')) {
        char cwd[320];
        if (sy_getcwd(cwd, (long)sizeof(cwd)) < 0 || !cwd[0]) {
            cwd[0] = '/'; cwd[1] = '\0';
        }
        return sy_path_join(cwd, p);
    }
    /* 裸名字（"cm/命令/x.ml"）保持根相对：本系统既有约定，内核自身大量使用，
       改掉会连带影响所有历史路径；已知偏差，记录在兼容性清单里。 */
    return p;
}

/* ==================== 通用 ABI: 文件 syscall ==================== */

/* 目录探测：sys_listdir 成功即视为目录；计数已 per-TID 化 */
static void sy_dir_probe_cb(const char *name, bool is_dir, void *arg) {
    (void)name; (void)is_dir; (void)arg;
    g_dir_probe_n++;
}

/* getdents64 收集缓冲：目录项暂存后逐项拷入用户缓冲；已 per-TID 化，上限 GENT_MAX */
static void sy_gent_cb(const char *name, bool is_dir, void *arg) {
    (void)arg;
    if (!name || !*name) return;
    if (strcmp(name, ".") == 0 || strcmp(name, "..") == 0) return;
    if (g_gent_count >= GENT_MAX) return;
    snprintf(g_gent_name[g_gent_count], sizeof(g_gent_name[0]), "%s", name);
    g_gent_dir[g_gent_count] = is_dir;
    g_gent_count++;
}

long sy_read(long fd, void *buf, long count) {
    if (fd == 0) {                               /* stdin */
        if (g_pipe_mode & 2) {                   /* 从管道【输入缓冲】读 */
            long n = g_pipe_in_len - g_pipe_in_pos;
            if (n <= 0) return 0;
            if (n > count) n = count;
            for (long i = 0; i < n; i++)
                ((char *)buf)[i] = g_pipe_in_buf[g_pipe_in_pos + i];
            g_pipe_in_pos += n;
            return n;
        }
        if (g_user_in_fd >= 0)                   /* 输入重定向生效 */
            return (long)sys_read(g_user_in_fd, buf, (size_t)count);
        return 0;                                /* 无输入设备 */
    }
    return (long)sys_read((int)fd, buf, (size_t)count);
}

/* stdout/stderr 分离路由：旧实现把 fd1/fd2 合并进同一 out_fd，"重定向 stderr"结构上不可能。
 * fd1 → 管道捕获 → out_fd → 屏幕；fd2 → 捕获(并入管道) → err_fd → 屏幕。
 * 即 `cmd > f` 时 stderr 不进文件。 */
long sy_write(long fd, const void *buf, long count) {
    if (fd == 1 || fd == 2) {                    /* stdout/stderr */
        if (fd == 2) {
            if (g_pipe_mode & 1)                 /* 管道中: stderr 并入管道(同 bash) */
                return sy_user_out_write(buf, count);
            if (g_user_err_fd >= 0)              /* 2> / 2>> / 2>&1 */
                return (long)sys_write(g_user_err_fd, buf, (size_t)count);
            const char *s = (const char *)buf;   /* 默认: stderr 始终上屏 */
            for (long i = 0; i < count; i++) dbg_putchar((unsigned char)s[i]);
            return count;
        }
        if (sy_user_out_active())                /* 重定向或管道捕获 */
            return sy_user_out_write(buf, count);
        const char *s = (const char *)buf;
        for (long i = 0; i < count; i++) dbg_putchar((unsigned char)s[i]);
        return count;
    }
    return (long)sys_write((int)fd, buf, (size_t)count);
}

static long sy_open(const char *path, long flags, long mode) {
    (void)mode;
    const char *p = sy_map_path(path);
    long r = (long)sys_open(p, (int)flags, 0644);
    if (r >= 0) return r;
    /* 文件打开失败 → 尝试当目录打开（busybox ls 用 open(dir)+getdents64） */
    /* 分配前先复用"已关闭"的空槽；只增不减会让 8 次目录打开后目录功能永久失效 */
    int slot = -1;
    for (int i = 0; i < DIR_FD_MAX; i++)
        if (g_dir_fd_path[i][0] == '\0') { slot = i; break; }
    if (slot < 0 && g_dir_fd_count < DIR_FD_MAX) slot = (int)g_dir_fd_count++;
    if (slot >= 0) {
        g_dir_probe_n = 0;
        if (sys_listdir(p, sy_dir_probe_cb, NULL) == 0) {
            snprintf(g_dir_fd_path[slot], sizeof(g_dir_fd_path[0]), "%s", p);
            return (long)(DIR_FD_BASE + slot);
        }
    }
    return r;
}

static long sy_close(long fd) {
    /* 目录伪 fd(2000+) 必须在此清空槽位归还 sy_open：透传 sys_close 不会递减计数，
       8 次目录打开后目录功能永久失效（伪 fd 在 VFS 里是超界号，仅返回无副作用）。 */
    if (fd >= DIR_FD_BASE && fd < DIR_FD_BASE + DIR_FD_MAX) {
        int slot = (int)(fd - DIR_FD_BASE);
        if (slot >= 0 && slot < DIR_FD_MAX) g_dir_fd_path[slot][0] = '\0';
        return 0;
    }
    return (long)sys_close((int)fd);
}
static long sy_lseek(long fd, long off, long whence) {
    return (long)sys_lseek((int)fd, (off_t)off, (int)whence);
}

/* glibc 的 open()/stat() 内部走 openat(257)/newfstatat(262)；
   AT_FDCWD(-100) 时忽略 dirfd，按路径映射（与 sy_open/sy_stat 一致）。 */
static long sy_stat(const char *path, void *buf);   /* 前向声明 */
static long sy_openat(long dirfd, const char *path, long flags, long mode) {
    (void)dirfd;
    return sy_open(path, flags, mode);
}
static long sy_newfstatat(long dirfd, const char *path, void *buf, long flags) {
    (void)dirfd; (void)flags;
    return sy_stat(path, buf);
}

/* x86-64 stat 结构（简化：仅常用字段，布局按 glibc 兼容区填） */
struct linux_stat64 {
    uint64_t st_dev;
    uint64_t st_ino;
    uint64_t st_nlink;
    uint32_t st_mode;
    uint32_t st_uid;
    uint32_t st_gid;
    uint32_t __pad0;
    uint64_t st_rdev;
    int64_t  st_size;
    int64_t  st_blksize;
    int64_t  st_blocks;
    int64_t  st_atime;
    int64_t  st_atime_nsec;
    int64_t  st_mtime;
    int64_t  st_mtime_nsec;
    int64_t  st_ctime;
    int64_t  st_ctime_nsec;
    int64_t  __unused[3];
};

static long sy_stat(const char *path, void *buf) {
    const char *p = sy_map_path(path);
    int fd = sys_open(p, 0, 0);
    if (fd < 0) return -2;                       /* ENOENT */
    long size = (long)sys_lseek(fd, 0, 2);
    sys_lseek(fd, 0, 0);
    sys_close(fd);
    if (buf) {
        struct linux_stat64 *st = (struct linux_stat64 *)buf;
        memset(st, 0, sizeof(*st));
        st->st_size = size;
        st->st_mode = 0100644;                   /* S_IFREG|0644 */
        st->st_uid = 0; st->st_gid = 0;
        st->st_blksize = 4096;
        st->st_blocks = (size + 511) / 512;
    }
    return 0;
}

static long sy_fstat(long fd, void *buf) {
    long size = (long)sys_lseek((int)fd, 0, 2);
    if (size < 0) return -9;                     /* EBADF: 无效 fd 不得伪装成功 */
    sys_lseek((int)fd, 0, 0);
    if (buf) {
        struct linux_stat64 *st = (struct linux_stat64 *)buf;
        memset(st, 0, sizeof(*st));
        st->st_size = size;
        st->st_mode = 0100644;
        st->st_blksize = 4096;
    }
    return 0;
}

static long sy_access(const char *path, long mode) {
    (void)mode;
    const char *p = sy_map_path(path);
    int fd = sys_open(p, 0, 0);
    if (fd < 0) return -2;
    sys_close(fd);
    return 0;
}

struct aura_iovec { void *iov_base; size_t iov_len; };
static long sy_writev(long fd, const void *iov, long iovcnt) {
    const struct aura_iovec *vec = (const struct aura_iovec *)iov;
    /* iovcnt 必须限幅：越界遍历 iov 数组会把垃圾指针当成用户缓冲 */
    if (iovcnt < 0 || iovcnt > 1024 || (iovcnt > 0 && !iov)) return -22;
    long total = 0;
    for (long i = 0; i < iovcnt; i++) {
        long n = sy_write(fd, vec[i].iov_base, (long)vec[i].iov_len);
        if (n < 0) return n;
        total += n;
    }
    return total;
}

/* ==================== 通用 ABI: 内存/时间/进程 syscall ==================== */

static long sy_brk(long addr) {
    if (addr == 0) return (long)g_brk;           /* 查询 */
    /* 低于本任务堆窗下界一律 ENOMEM(-12)：曾把 brk 初值写成绝对 192MB，与窗口
       [base+168M, base+192M) 不一致；glibc 把"返回更高的 g_brk"当成功，继续在 _end 处写 → #PF。
       报错后 glibc 回退 mmap（mmap 走建表时已映射的私有页）。 */
    uint64_t hb = g_heap_base;
    if (!hb) return -12;                         /* 尚无堆窗（非应用上下文） */
    if ((uint64_t)addr < hb) {
        static int brk_low_n = 0;
        if (brk_low_n < 3) {
            brk_low_n++;
            printk("[BRK] 低于本任务堆窗 %lx (<%lx) → ENOMEM，交回 mmap\n",
                   (unsigned long)(uint64_t)addr, (unsigned long)hb);
        }
        return -12;                              /* ENOMEM */
    }
    if ((uint64_t)addr >= g_heap_ceil) {
        /* 越界必须明确报 ENOMEM(-12)：只"返回旧 brk"会被 glibc 的 sbrk 当成功，
           继续在未映射区写 → 踩内核内存/跳飞（实测 RIP=0x10006 #GP）。 */
        static int brk_ovf_n = 0;
        if (brk_ovf_n < 5) {
            brk_ovf_n++;
            printk("[BRK] 越界请求 %lx (堆窗 %lx..%lx) → ENOMEM\n",
                   (unsigned long)(uint64_t)addr, (unsigned long)hb,
                   (unsigned long)g_heap_ceil);
        }
        return -12;                              /* ENOMEM */
    }
    /* 堆扩展区必须清零（与 mmap 语义一致）：不清零则新拿到的是上个应用/内核残留数据，
       glibc 启动期读到残留指针即跳飞。 */
    if ((uint64_t)addr > g_brk)
        memset((void *)(uintptr_t)g_brk, 0, (size_t)((uint64_t)addr - g_brk));
    g_brk = (uint64_t)addr;
    return (long)g_brk;
}

static long sy_gettimeofday(void *tv, void *tz) {
    (void)tz;
    if (tv) {
        uint64_t us = 平台_取微秒();
        /* 秒/微秒：无真实 epoch，从启动时刻计时 */
        uint64_t *v = (uint64_t *)tv;
        v[0] = us / 1000000;      /* tv_sec */
        v[1] = us % 1000000;      /* tv_usec */
    }
    return 0;
}

static long sy_time(void *t) {
    uint64_t us = 平台_取微秒();
    if (t) *(uint64_t *)t = us / 1000000;
    return (long)(us / 1000000);
}

/* clock_gettime(228)：timespec = {tv_sec, tv_nsec}，与 gettimeofday 同源(启动计时)。
   musl 的 ls/stat 需要它取时间戳。 */
static long sy_clock_gettime(long clk_id, void *tp) {
    (void)clk_id;
    if (tp) {
        uint64_t us = 平台_取微秒();
        uint64_t *t = (uint64_t *)tp;
        t[0] = us / 1000000;          /* tv_sec */
        t[1] = (us % 1000000) * 1000; /* tv_nsec */
    }
    return 0;
}

/* getcwd(79)：取回本层 cwd（musl 的 pwd 需要）；sys_getcwd 定义在后段，此处前向声明 */
extern int sys_getcwd(char *buf, int size);
static long sy_getcwd(char *buf, long size) {
    return (long)sys_getcwd(buf, (int)size);
}

/* fcntl(72)：无 exec/fork 语义，F_DUPFD/F_GETFD/F_SETFD/F_GETFL/F_SETFL 均可"假装成功"；
   musl 的 opendir 用 F_SETFD 设 close-on-exec，不实现则 opendir 失败、ls 中断。 */
static long sy_fcntl(long fd, long cmd, long arg) {
    (void)fd; (void)arg;
    if (cmd == 0 || cmd == 1 || cmd == 2 || cmd == 3 || cmd == 4) return 0;
    return -38;    /* 其他命令: ENOSYS */
}

/* exit：长跳回加载器（程序在 ring0 直接执行，无用户态返回路径） */
extern void aura_prog_exit(void) __asm__("aura_prog_exit");
static void sy_exit(long code) {
    (void)code;
    /* [瘦身] 退出前清理本任务注册的用户态服务槽, 防 handler 指向已释放代码段。
       只有最外层退出(depth<=1)才做任务级清理: 嵌套应用与父应用共用同一 TID, 内层退出时清理会把外层注册的
       服务一起清掉 → 外层 handler 悬垂(指向随后被覆盖的代码段, 调用即跳飞)。窗口管理服务靠 keep 标志例外。 */
    extern int g_aura_keep_svc_on_exit;
    if (!g_aura_keep_svc_on_exit && g_elf_depth <= 1)
        svc_purge_tasks(sched_current_tid());
    /* 静默退出——不再打印"[ELF] 程序退出", 避免打断终端画面 */
    aura_prog_exit();            /* 不返回 */
}

/* ====================  cwd 系统调用(导出符号表 bind 给用户态) ====================
   sys_chdir 记录当前层 cwd(终端每次启动外部命令前同步, 使独立命令包继承正确目录);
   sys_getcwd 取回当前层 cwd(命令包解析相对路径用)。 */
int sys_chdir(const char *path) {
    if (!path || !*path) return -1;
    int d = g_elf_depth - 1;
    if (d < 0) d = 0;
    if (d >= PROG_DEPTH_MAX) return -1;
    strncpy(g_prog_cwd[d], path, PROG_CWD_MAX - 1);
    g_prog_cwd[d][PROG_CWD_MAX - 1] = '\0';
    return 0;
}

int sys_getcwd(char *buf, int size) {
    if (!buf || size <= 0) return -1;
    int d = g_elf_depth - 1;
    if (d < 0) d = 0;
    if (d >= PROG_DEPTH_MAX) return -1;
    const char *src = g_prog_cwd[d][0] ? g_prog_cwd[d] : PROG_CWD_DEFAULT;
    int n = 0;
    while (src[n] && n < size - 1) { buf[n] = src[n]; n++; }
    buf[n] = '\0';
    return n;
}

/* 枚举当前运行中的应用链(供 ps 真实视图)。
   index 0 = 最外层(终端模块), 依次向内; 返回 1=有效 / 0=无更多。 */
int app_enum(int index, char *name, int cap, int *depth) {
    if (index < 0 || index >= PROG_DEPTH_MAX) return 0;
    if (!g_app_active[index]) return 0;
    if (name && cap > 0) {
        int n = 0;
        while (g_app_name[index][n] && n < cap - 1) { name[n] = g_app_name[index][n]; n++; }
        name[n] = '\0';
    }
    if (depth) *depth = index;
    return 1;
}

/* 本层应用已运行秒数(以 uptime 为基准的真实值; 未激活返回 0) */
extern uint64_t sys_uptime_ms(void);   /* Aura调度引擎.c */
unsigned int app_uptime(int index) {
    if (index < 0 || index >= PROG_DEPTH_MAX) return 0;
    if (!g_app_active[index]) return 0;
    uint64_t now = sys_uptime_ms();
    uint64_t st  = prog_ctx()->start_ms[index];
    if (now < st) return 0;
    return (unsigned int)((now - st) / 1000);
}

/* 当前用户名(全局): su 切换写入, 提示符/whoami 读取。管理员信任模型, 不做密码校验。
   初值置空 —— 内核不假定 "root" 账户存在, 用户态从 /etc/passwd 读出(数据驱动)。 */
#define PROG_USER_MAX 32
static char g_global_user[PROG_USER_MAX] = "";

int sys_set_user(const char *name) {
    if (!name || !*name) return -1;
    int n = 0;
    while (name[n] && n < PROG_USER_MAX - 1) { g_global_user[n] = name[n]; n++; }
    g_global_user[n] = '\0';
    return 0;
}

int sys_get_user(char *buf, int cap) {
    if (!buf || cap <= 0) return -1;
    int n = 0;
    while (g_global_user[n] && n < cap - 1) { buf[n] = g_global_user[n]; n++; }
    buf[n] = '\0';
    return n;
}

/* 用户态 IO 路由: in/out/err 三路; NULL = 该路恢复默认(屏幕/无输入)。
   out/err_append: 0=覆盖 1=追加; err_to_out=1 等价 2>&1。
   终端在命令执行前后成对调用(执行后传全 NULL 恢复)。 */
int sys_set_user_io2(const char *in_path, const char *out_path, int out_append,
                     const char *err_path, int err_append, int err_to_out) {
    /* 关闭旧句柄: err 可能是 out 的别名(2>&1), 别名不重复关 —— 否则 out 被提前释放,
       后续 out 写入落到已关闭的 fd(典型"重定向后输出丢失")。 */
    if (g_user_in_fd >= 0) { sys_close(g_user_in_fd); g_user_in_fd = -1; }
    if (g_user_err_fd >= 0 && g_user_err_fd != g_user_out_fd)
        sys_close(g_user_err_fd);
    g_user_err_fd = -1;
    if (g_user_out_fd >= 0) { sys_close(g_user_out_fd); g_user_out_fd = -1; }

    if (in_path && *in_path) {
        int fd = sys_open(in_path, 0, 0644);
        if (fd >= 0) g_user_in_fd = fd;
    }
    if (out_path && *out_path) {
        /* 0x41 = O_WRONLY|O_CREAT; 0x400 = O_APPEND; 0x200 = O_TRUNC
           覆盖写必须带 O_TRUNC —— 否则新内容比旧内容短时, 旧尾巴会残留在文件里。 */
        int flags = 0x41 | (out_append ? 0x400 : 0x200);
        int fd = sys_open(out_path, flags, 0644);
        if (fd < 0) {
            sys_create_file(out_path);
            fd = sys_open(out_path, flags, 0644);
        }
        if (fd >= 0) g_user_out_fd = fd;
    }
    if (err_to_out) {
        g_user_err_fd = g_user_out_fd;           /* 2>&1: 复用 stdout 句柄 */
    } else if (err_path && *err_path) {
        int flags = 0x41 | (err_append ? 0x400 : 0x200);
        int fd = sys_open(err_path, flags, 0644);
        if (fd < 0) {
            sys_create_file(err_path);
            fd = sys_open(err_path, flags, 0644);
        }
        if (fd >= 0) g_user_err_fd = fd;
    }
    return 0;
}

/* 旧接口: 等价于"只设 in/out, stderr 回屏幕" */
int sys_set_user_io(const char *in_path, const char *out_path, int out_append) {
    return sys_set_user_io2(in_path, out_path, out_append, NULL, 0, 0);
}

int sys_trace_ctl(int mode) {
    /* 自检与安全权限 闸门：开启/关闭内核跟踪需要 AURA_CAP_DEBUG（strace 类诊断接口）。
       当前 USER 集含该位，strace 命令不受影响；收紧时只需从 USER 移除。 */
    {
        TaskTCB *cur = sched_current_task();
        if (cur && sec_cap_check(cur, AURA_CAP_DEBUG) != 0) {
            sec_cap_audit(sched_current_tid(), AURA_CAP_DEBUG, sec_task_caps(cur));
            return -EPERM;
        }
    }
    int old = g_trace_on;
    g_trace_on = mode ? 1 : 0;
    return old;
}

/* 管道控制位: bit0=开始捕获(清空捕获缓冲与总量) bit1=开始喂入(输入读指针归零)
     bit2=把捕获缓冲转交为输入缓冲(N 段管道级联原语, 返回字节数) 0=关闭并清空。
   需要"转交"这一原语: a|b|c 里 b 边读 a 的输出边产出给 c, 只有一块缓冲必然读写互相踩踏。 */
int sys_pipe_ctl(int mode) {
    if (mode & 4) {
        long n = g_pipe_len;
        if (n > PIPE_BUF_SIZE) n = PIPE_BUF_SIZE;
        for (long i = 0; i < n; i++) g_pipe_in_buf[i] = g_pipe_buf[i];
        g_pipe_in_len = n;
        g_pipe_in_pos = 0;
        g_pipe_len = 0;
        g_pipe_pos = 0;
        return (int)n;
    }
    if (mode & 1) { g_pipe_len = 0; g_pipe_pos = 0; g_pipe_cap_total = 0; }
    if (mode & 2) { g_pipe_in_pos = 0; }
    if (mode == 0) {
        g_pipe_len = 0; g_pipe_pos = 0;
        g_pipe_in_len = 0; g_pipe_in_pos = 0;
        g_pipe_cap_total = 0;
    }
    g_pipe_mode = mode & 3;
    return 0;
}

/* 捕获总量查询 —— 终端据此告警"输出超 64KB 已被截断"; 旧实现静默丢弃, 不可观测 */
long sys_pipe_captured(void) { return g_pipe_cap_total; }

/* 取走捕获内容 —— 命令替换 $(cmd) 用。与 sys_pipe_ctl(4) 转交的区别:
   取走后缓冲归零, 语义是【搬运】而非【引用】。 */
int sys_pipe_take(char *buf, int cap) {
    if (!buf || cap <= 0) return 0;
    long n = g_pipe_len;
    if (n > (long)cap - 1) n = (long)cap - 1;
    for (long i = 0; i < n; i++) buf[i] = (char)g_pipe_buf[i];
    buf[n] = '\0';
    g_pipe_len = 0;
    g_pipe_pos = 0;
    g_pipe_cap_total = 0;
    return (int)n;
}

/* 管道状态查询 —— 命令替换的嵌套保护依据: 单缓冲无法嵌套捕获,
   内层检测到已捕获时须拒绝, 而不是静默冲掉外层结果。 */
int sys_pipe_state(void) { return g_pipe_mode; }

/* 加载缓冲追踪: run_aura_app 读完整个 .aua 包(kmalloc, busybox 达 2.1MB), 正常路径会 kfree,
   但异常(#GP/#UD/#PF)走 aura_prog_exit 长跳, 直接绕过 kfree —— 每次崩溃永久泄漏一份镜像,
   几次后 512KB 以上 kmalloc 全部失败, 任何应用都报"读取失败"。长跳点先 release 再跳。 */
/* 在途缓冲【栈】: 加载可嵌套。单个全局指针会让内层覆盖外层(外层崩溃时镜像永久泄漏),
   且崩溃长跳前已 kfree、返回后再 kfree 一次(双重释放)。release 清空整栈,
   之后各层 untrack_own 都返回 0, 不会二次释放。 */
#define LOADER_BUF_MAX (PROG_DEPTH_MAX + 2)
/* 记录所属 TID：任务被强杀时按 TID 精确回收，不会误放别的任务的在途镜像。 */
struct loader_buf_rec { void *p; uint32_t tid; };
static struct loader_buf_rec g_loader_buf_stack[LOADER_BUF_MAX];
static int   g_loader_buf_sp = 0;

static void loader_buf_track(void *p) {
    if (p && g_loader_buf_sp < LOADER_BUF_MAX) {
        g_loader_buf_stack[g_loader_buf_sp].p = p;
        g_loader_buf_stack[g_loader_buf_sp].tid = sched_current_tid();
        g_loader_buf_sp++;
    }
}
/* 仅当 p 仍是栈顶时弹出并返回 1 —— 调用方据此决定是否 kfree。 */
static int loader_buf_untrack_own(void *p) {
    if (g_loader_buf_sp > 0 && g_loader_buf_stack[g_loader_buf_sp - 1].p == p) {
        g_loader_buf_sp--;
        return 1;
    }
    return 0;
}
/* 长跳离场前调用: 清空整栈并释放全部在途镜像。幂等(重复调用安全)。 */
static void loader_buf_release(void) {
    while (g_loader_buf_sp > 0) {
        void *p = g_loader_buf_stack[--g_loader_buf_sp].p;
        g_loader_buf_stack[g_loader_buf_sp].p = 0;
        kfree(p);
    }
}
/* 成功进入应用前调用: 从在途栈摘除并释放包缓冲。此时段已拷贝、argv 在用户栈、
   AT_PHDR 指向镜像窗或本任务 ctx 副本, 运行期不再引用包缓冲。
   缓冲不在栈内则不释放 —— 所有权在调用方。 */
static void loader_buf_release_at_entry(void *p) {
    if (!p) return;
    for (int i = g_loader_buf_sp - 1; i >= 0; i--) {
        if (g_loader_buf_stack[i].p != p) continue;
        for (int k = i; k < g_loader_buf_sp - 1; k++)
            g_loader_buf_stack[k] = g_loader_buf_stack[k + 1];
        g_loader_buf_sp--;
        g_loader_buf_stack[g_loader_buf_sp].p = 0;
        kfree(p);
        return;
    }
}
/* 任务强杀时按 TID 回收在途包缓冲（该任务已不再运行，可安全释放）。 */
static void loader_buf_release_tid(uint32_t tid) {
    for (int i = g_loader_buf_sp - 1; i >= 0; i--) {
        if (g_loader_buf_stack[i].tid != tid) continue;
        void *p = g_loader_buf_stack[i].p;
        for (int k = i; k < g_loader_buf_sp - 1; k++)
            g_loader_buf_stack[k] = g_loader_buf_stack[k + 1];
        g_loader_buf_sp--;
        g_loader_buf_stack[g_loader_buf_sp].p = 0;
        kfree(p);
    }
}

/* ==================== 紧急终止当前应用(Ctrl+Alt+Q) ====================
   与 #GP/#UD 异常隔离共用同一机制: 标记 g_app_crashed 后长跳回加载器返回点,
   由 elf_run_buffer 统一清理并返回 -2; 调用者(终端/桌面)据此继续运行。
   当前无应用在跑时仅提示。 */
void aura_app_request_abort(void) {
    if (g_elf_depth > 0) {
        printk("\n[K67] Ctrl+Alt+Q: 终止当前应用(深度=%d)\n", g_elf_depth);
        g_app_crashed = 1;
        loader_buf_release();      /* 长跳前释放，否则泄漏 */
        aura_prog_exit();        /* 不返回 */
    }
    printk("\n[K67] Ctrl+Alt+Q: 当前没有运行中的应用(终端空闲)\n");
}

/* execve：暂不支持（返回 ENOEXEC） */
static long sy_execve(const char *path, void *argv, void *envp) {
    (void)path; (void)argv; (void)envp;
    printk("[ELF] execve 暂不支持（程序需静态链接）\n");
    return -8;                    /* ENOEXEC */
}

/* ====================  glibc 静态程序启动 + busybox 支持 ==================== */

/* ioctl：无 tty 设备，返回 ENOTTY（glibc isatty 正确判 false） */
static long sy_ioctl(long fd, long req, long arg) {
    (void)fd; (void)req; (void)arg;
    return -25;                   /* ENOTTY */
}

struct linux_utsname {
    char sysname[65], nodename[65], release[65], version[65], machine[65], domainname[65];
};
static long sy_uname(void *buf) {
    struct linux_utsname *u = (struct linux_utsname *)buf;
    memset(u, 0, sizeof(*u));
    snprintf(u->sysname, 65, "AuraOS");
    snprintf(u->nodename, 65, "aura");
    snprintf(u->release, 65, "1.0.0-aura");
    snprintf(u->version, 65, "#1 AuraOS");
    snprintf(u->machine, 65, "x86_64");
    return 0;
}

/* arch_prctl：TLS 初始化——wrmsr 设置 FS 基址（CPL0 可写 MSR） */
#define MSR_FS_BASE 0xC0000100u
static void sy_wrmsr(uint32_t msr, uint64_t val) {
    __asm__ __volatile__("wrmsr" : :
        "c"((uint32_t)msr), "a"((uint32_t)val), "d"((uint32_t)(val >> 32)) : "memory");
}
static uint64_t sy_rdmsr(uint32_t msr) {
    uint32_t lo, hi;
    __asm__ __volatile__("rdmsr" : "=a"(lo), "=d"(hi) : "c"((uint32_t)msr));
    return ((uint64_t)hi << 32) | lo;
}
static long sy_arch_prctl(long code, long addr) {
    switch (code) {
        case 0x1002:                          /* ARCH_SET_FS */
            sy_wrmsr(MSR_FS_BASE, (uint64_t)addr);
            return 0;
        case 0x1003:                          /* ARCH_GET_FS */
            if (addr) *(uint64_t *)addr = sy_rdmsr(MSR_FS_BASE);
            return 0;
        case 0x1001:                          /* ARCH_SET_GS（单线程不用） */
            return 0;
        default:
            return -22;                       /* EINVAL */
    }
}

/* getdents64：目录列举（fd 来自 sy_open 的伪目录 fd） */
struct linux_dirent64 {
    uint64_t d_ino;
    uint64_t d_off;
    uint16_t d_reclen;
    uint8_t  d_type;
    char     d_name[256];
};
static long sy_getdents64(long fd, void *buf, long count) {
    int idx = (int)(fd - DIR_FD_BASE);
    if (fd < DIR_FD_BASE || idx < 0 || idx >= g_dir_fd_count) return -9;   /* EBADF */
    const char *path = g_dir_fd_path[idx];
    g_gent_count = 0;
    if (sys_listdir(path, sy_gent_cb, NULL) != 0) return -2;               /* ENOENT */
    uint8_t *out = (uint8_t *)buf;
    long used = 0;
    for (int i = 0; i < g_gent_count; i++) {
        size_t nl = strlen(g_gent_name[i]);
        uint16_t reclen = (uint16_t)((19 + nl + 1 + 7) & ~(size_t)7);      /* 8B 对齐 */
        if (used + reclen > count) break;
        struct linux_dirent64 *de = (struct linux_dirent64 *)(out + used);
        memset(de, 0, (size_t)reclen);
        de->d_ino = 100 + i;
        de->d_off = (uint64_t)(i + 1);
        de->d_reclen = reclen;
        de->d_type = g_gent_dir[i] ? 4 : 8;   /* DT_DIR / DT_REG */
        memcpy(de->d_name, g_gent_name[i], nl);
        used += reclen;
    }
    return used;
}

/* getrandom: 时间混合 xorshift64 字节流(原实现全清零, shuf 洗牌会退化成固定顺序) */
static long sy_getrandom(void *buf, long len, long flags) {
    (void)flags;
    if (!buf || len <= 0) return len;
    static uint64_t s = 88172645463325252ULL;
    uint64_t mix = (uint64_t)平台_取微秒() ^ (s += 0x9E3779B97F4A7C15ULL);
    unsigned char *p = (unsigned char *)buf;
    for (long i = 0; i < len; i++) {
        mix ^= mix << 13; mix ^= mix >> 7; mix ^= mix << 17;
        p[i] = (unsigned char)(mix >> 32);
    }
    s ^= mix;
    return len;
}

/* 导出包装: 终端模块经内核导出表按名 bind "sys_getrandom"
   (原缺此符号, 加载时报"未解析符号: sys_getrandom") */
long sys_getrandom(void *buf, unsigned long len, unsigned int flags) {
    return sy_getrandom(buf, (long)len, (long)flags);
}

/* 终端空闲(hlt)累计微秒 —— 顶栏 CPU 占用率的真实数据源。
   终端模式无 TCB 调度时"任务数/核数"恒 0%; 调用方按 100% - idle/窗口时长 计算。 */
volatile uint64_t g_cpu_idle_us;

/* 【CPU 统计数据源】导出给 ring3 应用读取全局空闲累计。
   旧实现让应用自报"工作段"忙碌时间来反推 CPU，但命令执行期间主循环卡在
   run_line、既不累加忙碌也不结算窗口，导致执行命令时 CPU 显示偏低、空闲时
   反而显得高（与直觉相反）。改用内核真实 hlt 空闲量：空闲时它跟着涨 ⇒ CPU 低，
   执行命令时不休眠 ⇒ CPU 高，口径与系统真实占用一致。 */
uint64_t sys_cpu_idle_us(void) { return g_cpu_idle_us; }

/* ==================== syscall 分发：内核与用户态唯一契约面 ====================
   统一 Linux x86-64 ABI(glibc 按 ABI 硬编码, 不会迁就偏差):
   rax=调用号, rdi/rsi/rdx/r10/r8/r9 = a0..a5, rax=结果(负值 = -errno)。 */
/* ring3 蹦床号段(0x6000+i)的实现：把一次 syscall 转成"按名调用内核导出"。
   实现在下方 thunk 基础设施之后(需要每层蹦床名表)。 */
static long ring3_call_export(long num, long a0, long a1, long a2,
                              long a3, long a4, long a5);

/* ==================== P0-2: syscall 用户指针边界 ====================
 *
 * 【为什么只在 CPL3 来源强制】用户指针校验的前提是"内核比用户更有权限"。
 * 当前默认应用跑在 CPL0（与内核同权限，可直接读写内核内存，本来就没有边界）；
 * 且既有原生 ABI 依赖把【内核堆缓冲】交给 syscall（usys.c 的 kmalloc →
 * kapi_kmalloc，打印/网络/绘图缓冲都走它）。在 CPL0 一律套 access_ok 会把这些
 * 合法缓冲判死，破坏现有桌面/终端工作负载，却换不来任何安全收益。
 * 特权边界真实存在的是 CPL3 来源：内核代用户读写，必须只允许该进程自己的
 * 地址空间（镜像/栈/堆窗 + mmap VMA）。故 from_user=1 时强制，=0 时放行。
 *
 * 失败统一 -EFAULT；长度一律用有符号检查（负长度是攻击面，不是"大长度"）。
 * ========================================================================== */
#ifndef EFAULT
#define EFAULT 14
#endif
/* 非空指针 + 完整区间校验 */
static int u_ptr_ok(int fu, long p, long len) {
    if (!fu) return 1;
    if (len < 0) return 0;                      /* 负长度是攻击面，不是"大长度" */
    /* 【零长度先判】原顺序先判 p <= 0，于是
       read/write/send/recv(fd, NULL, 0) 报 EFAULT。Linux 下 count==0 不接触
       内存、指针值无意义，直接成功（返回 0）—— 对"缓冲为空就传 NULL"的调用方
       属于误杀，且与 ABI 相反。零长度一律放行，交给处理函数按 len==0 早退。 */
    if (len == 0) return 1;
    if (p <= 0) return 0;
    return access_ok_any((const void *)(uintptr_t)p, (size_t)len) ? 1 : 0;
}
/* 允许 NULL 的可选出参/缓冲 */
static int u_ptr_ok0(int fu, long p, long len) {
    if (!fu || p == 0) return 1;
    return u_ptr_ok(fu, p, len);
}
/* 用户串：整串（含 NUL）必须落在本进程可访问区间，且有长度上限 */
static int u_str_ok(int fu, long p) {
    if (!fu) return 1;
    if (p <= 0) return 0;
    return strnlen_user((const char *)(uintptr_t)p, UACCESS_MAX_STR) != 0;
}

/* 【真正的 sendmsg/recvmsg】Linux x86-64 的 msghdr（56B）：0 msg_name / 8 msg_namelen / 16 msg_iov /
   24 msg_iovlen / 32 msg_control / 40 msg_controllen / 48 msg_flags；
   iovec（16B）：0 base / 8 len。
   原实现把 msghdr 本身当 (buf,len) 传下去（a1=msg, a2=flags），于是
   sendmsg 取 "flags" 当字节数 → 几乎永远发 0 字节并报成功；append 类调用方
   会以为数据已发出。这里按真实布局逐段收发。 */
#define AURA_MSGHDR_SZ 56
#define AURA_IOV_SZ    16
#define AURA_IOV_MAX   64

static long do_sock_msg(int fu, long fd, long msgp, int is_recv) {
    extern long ipc_sock_send(int, const void *, uint64_t);
    extern long ipc_sock_recv(int, void *, uint64_t);
    if (msgp <= 0) return -14;                            /* EFAULT */
    if (!u_ptr_ok(fu, msgp, AURA_MSGHDR_SZ)) return -14;
    unsigned char *m = (unsigned char *)(uintptr_t)msgp;
    uint64_t iovp = *(uint64_t *)(m + 16);
    uint64_t iovn = *(uint64_t *)(m + 24);
    if (iovn == 0) return 0;
    if (iovn > AURA_IOV_MAX) return -90;                  /* EMSGSIZE */
    if (!u_ptr_ok(fu, (long)iovp, (long)(iovn * AURA_IOV_SZ))) return -14;
    long total = 0;
    for (uint64_t i = 0; i < iovn; i++) {
        unsigned char *e = (unsigned char *)(uintptr_t)iovp + i * AURA_IOV_SZ;
        uint64_t base = *(uint64_t *)e;
        uint64_t len  = *(uint64_t *)(e + 8);
        if (len == 0) continue;
        if (!u_ptr_ok(fu, (long)base, (long)len)) return total ? total : -14;
        long r = is_recv ? ipc_sock_recv((int)fd, (void *)(uintptr_t)base, len)
                         : ipc_sock_send((int)fd, (const void *)(uintptr_t)base, len);
        if (r < 0) return total ? total : r;
        total += r;
        if (is_recv && (uint64_t)r < len) break;          /* 读到短数据即停 */
    }
    return total;
}

long aura_syscall_dispatch(long num, long a0, long a1, long a2, long a3, long a4,
                             long a5) {
    /* 兼容入口（#UD 模拟 / 原生 0x500x）：均为 CPL0 来源 */
    return dispatch_core(num, a0, a1, a2, a3, a4, a5, 0);
}

/* int 0x80 门（IDT DPL=3）专用入口：门对 CPL3 开放，from_user 由桩读 CS.RPL
   传入（第 8 参），CPL3 来源强制用户指针边界 —— 否则 int 0x80 成为绕过 P0-2 的后门。 */
long aura_syscall_dispatch_gate(long num, long a0, long a1, long a2, long a3,
                                long a4, long a5, long from_user) {
    return dispatch_core(num, a0, a1, a2, a3, a4, a5, (int)from_user);
}

static long dispatch_core(long num, long a0, long a1, long a2, long a3, long a4,
                             long a5, int from_user) {
    /* Ctrl+C 请求 —— 有应用在跑则终止该命令(长跳回加载器), 空闲时回显 ^C。
       检查点选在 syscall 入口: 命令只要还在做 I/O 就能被中断。 */
    if (g_user_int_request) {
        g_user_int_request = 0;
        if (g_elf_depth > 0) {
            printk("\n^C\n");
            g_app_crashed = 1;
            loader_buf_release();        /* 长跳前释放在途缓冲 */
            aura_prog_exit();          /* 不返回 */
        } else {
            printk("^C\n");
        }
    }
    /* Ctrl+Z —— 挂起当前应用(协作式; AP 核 IF=0 无法从外部抢占, 只能在可观察点自行让出)。
       返回点即"被 resume 之后", 应用从此处继续 —— 任务栈原封不动, 无需恢复现场。 */
    if (g_user_susp_request) {
        g_user_susp_request = 0;
        if (g_elf_depth > 0) {
            extern int sched_task_can_suspend(void);
            extern int sched_task_suspend(void);
            if (sched_task_can_suspend()) {
                printk("\n^Z 已挂起(输入 bg 恢复, fg 恢复并等待)\n");
                sched_task_suspend();
                printk("[已恢复运行]\n");
            } else {
                /* 终端外壳跑在 BSP 主线上(非调度任务) ⇒ 无可挂起的任务体。
                   如实说明, 不假装挂起成功。 */
                printk("\n^Z: 当前上下文非调度任务, 无法挂起\n");
            }
        } else {
            printk("^Z\n");
        }
    }
    /* 补上 g_pending_kill 的消费点(信号层槽满时的兜底): 此前无人消费, kill 静默丢失。
       按设计意图"由目标任务在下一个 syscall 边界自行退出": 只在确实登记了待终止时才终止。
       开销: pm_check_self_kill 先看在册计数(通常为 0), 不进入 32 槽扫描。 */
    if (g_elf_depth > 0) {
        extern int pm_check_self_kill(void);
        if (pm_check_self_kill()) {
            printk("\n[进程已被终止]\n");
            g_app_crashed = 1;
            loader_buf_release();        /* 长跳前释放在途缓冲 */
            aura_prog_exit();             /* 不返回 */
        }
    }
    /* 记录进追踪环(异常时 dump) */
    {
        int sti = g_st_idx & (SYSTRACE_N - 1);
        g_st_num[sti]   = (uint64_t)num;
        g_st_a0[sti]    = (uint64_t)a0;
        g_st_a1[sti]    = (uint64_t)a1;
        g_st_depth[sti] = (uint8_t)g_elf_depth;
        g_st_idx++;
    }
    switch (num) {
        case 0:  { /* read: 事件对象/管道/socketpair 优先, 其余交给 VFS ——
                     与 Linux "统一 fd 上的 read" 语义一致。 */
                   /* P0-2: buf 是内核要写的用户缓冲，CPL3 来源先验完整区间 */
                   if (!u_ptr_ok(from_user, a1, a2)) return -EFAULT;
                   extern int ev_is_evfd(int fd); extern long ev_read(int fd, void *buf, uint64_t count);
                   extern int ipc_is_pipefd(int fd); extern int ipc_is_sockfd(int fd);
                   extern int ipc_is_socketfd(int fd); extern long ipc_sock_recv(int,void*,uint64_t);
                   extern long ipc_pipe_read(int fd, void *buf, uint64_t count);
                   extern long ipc_sock_read(int fd, void *buf, uint64_t count);
                   extern int ipc_resolve_fd(int fd);
                   /* 【关键】先解析重定向：dup 出来的句柄要落到原对象上 */
                   int f = ipc_resolve_fd((int)a0);
                   if (ev_is_evfd(f))     return ev_read(f, (void *)a1, (uint64_t)a2);
                   if (ipc_is_pipefd(f))  return ipc_pipe_read(f, (void *)a1, (uint64_t)a2);
                   if (ipc_is_sockfd(f))  return ipc_sock_read(f, (void *)a1, (uint64_t)a2);
                   if (ipc_is_socketfd(f)) return ipc_sock_recv(f, (void *)a1, (uint64_t)a2);
                   return sy_read(a0, (void *)a1, a2); }
        case 1:  { /* P0-2: buf 是内核要读的用户缓冲 */
                   if (!u_ptr_ok(from_user, a1, a2)) return -EFAULT;
                   extern int ev_is_evfd(int fd); extern long ev_write(int fd, const void *buf, uint64_t count);
                   extern int ipc_is_pipefd(int fd); extern int ipc_is_sockfd(int fd);
                   extern int ipc_is_socketfd(int fd); extern long ipc_sock_send(int,const void*,uint64_t);
                   extern long ipc_pipe_write(int fd, const void *buf, uint64_t count);
                   extern long ipc_sock_write(int fd, const void *buf, uint64_t count);
                   extern int ipc_resolve_fd(int fd);
                   int f = ipc_resolve_fd((int)a0);
                   if (ev_is_evfd(f))     return ev_write(f, (const void *)a1, (uint64_t)a2);
                   if (ipc_is_pipefd(f))  return ipc_pipe_write(f, (const void *)a1, (uint64_t)a2);
                   if (ipc_is_sockfd(f))  return ipc_sock_write(f, (const void *)a1, (uint64_t)a2);
                   if (ipc_is_socketfd(f)) return ipc_sock_send(f, (const void *)a1, (uint64_t)a2);
                   return sy_write(a0, (const void *)a1, a2); }
        case 2:  if (!u_str_ok(from_user, a0)) return -EFAULT;
                 return sy_open((const char *)a0, a1, a2);
        case 3:  { extern int ev_is_evfd(int fd); extern long ev_close(int fd);
                   extern int ipc_is_pipefd(int fd); extern int ipc_is_sockfd(int fd);
                   extern int ipc_is_socketfd(int fd); extern long ipc_socket_close(int fd);
                   extern long ipc_pipe_close(int fd); extern long ipc_sock_close(int fd);
                   extern int ipc_is_dupfd(int fd); extern int ipc_dup_close(int fd);
                   /* epoll 句柄取独立段 0x600000+: 旧 0..15 与 VFS fd 撞号,
                      close(ep) 会关掉同号真实文件 */
                   { extern int ev_is_epfd(int fd); extern long ev_epoll_close(int fd);
                     if (ev_is_epfd((int)a0)) return ev_epoll_close((int)a0); }
                   /* dup 句柄先释放重定向登记并减引用, 不能直接落到原对象上 ——
                      否则会一并减掉原对象的 readers/writers: "关一个副本, 原件也失效" */
                   if (ipc_is_dupfd((int)a0)) return ipc_dup_close((int)a0);
                   int f = (int)a0;
                   if (ev_is_evfd(f))      return ev_close(f);
                   if (ipc_is_pipefd(f))   return ipc_pipe_close(f);
                   if (ipc_is_sockfd(f))   return ipc_sock_close(f);
                   if (ipc_is_socketfd(f)) return ipc_socket_close(f);
                   return sy_close(a0); }
        case 4:  if (!u_str_ok(from_user, a0)) return -EFAULT;
                 if (!u_ptr_ok0(from_user, a1, (long)sizeof(struct linux_stat64))) return -EFAULT;
                 return sy_stat((const char *)a0, (void *)a1);
        case 5:  if (!u_ptr_ok0(from_user, a1, (long)sizeof(struct linux_stat64))) return -EFAULT;
                 return sy_fstat(a0, (void *)a1);
        case 8:  return sy_lseek(a0, a1, a2);
        /* ---- 内存管理: 转发到 内存区域.c 的 VMA 层(有区间表、可部分解除、支持 MAP_FIXED、每页真映射) ----
           原三个号指向 sy_mmap 的 bump 分配器: prot/flags/fd/off 全丢弃、munmap 无法归还。 */
        case 9:  { extern long vma_mmap(uint64_t,uint64_t,int,int,int,uint64_t);
                   return vma_mmap((uint64_t)a0, (uint64_t)a1, (int)a2, (int)a3, (int)a4, (uint64_t)a5); }
        case 10: { extern long vma_mprotect(uint64_t,uint64_t,int);
                   return vma_mprotect((uint64_t)a0, (uint64_t)a1, (int)a2); }
        case 11: { extern long vma_munmap(uint64_t,uint64_t);
                   return vma_munmap((uint64_t)a0, (uint64_t)a1); }
        case 12: return sy_brk(a0);
        case 16: return sy_ioctl(a0, a1, a2);
        case 20: { /* P0-2: iovec 数组与每段 iov_base 都必须在本进程地址空间内。
                     上限与 sy_writev 一致(1024)，先判上限再乘，乘法不回绕。 */
                   if (from_user) {
                       if (a2 < 0 || a2 > 1024) return -EINVAL;
                       if (!u_ptr_ok(1, a1, a2 * (long)sizeof(struct aura_iovec))) return -EFAULT;
                       const struct aura_iovec *vec = (const struct aura_iovec *)(uintptr_t)a1;
                       for (long i = 0; i < a2; i++)
                           if (!u_ptr_ok(1, (long)vec[i].iov_base, (long)vec[i].iov_len))
                               return -EFAULT;
                   }
                   return sy_writev(a0, (const void *)a1, a2); }
        /* 33 在 Linux 是 dup2 而不是 access(access 是 21, 已在上方接线);
           原实现两个号都指向 access, 而 dup2 从未被实现 —— 已删除该错误别名。 */
        case 39: { extern long pm_getpid(void);  return pm_getpid(); }   /* 真实进程号 */
        case 72: return sy_fcntl(a0, a1, a2);
        case 79: { /* P0-2: 内核最多写 PROG_CWD_MAX 字节，按此与实际 size 的较小值验 */
                   long cap = a1;
                   if (from_user && cap > 0) {
                       if (cap > PROG_CWD_MAX) cap = PROG_CWD_MAX;
                       if (!u_ptr_ok(1, a0, cap)) return -EFAULT;
                   }
                   return sy_getcwd((char *)a0, a1); }
        case 59: return sy_execve((const char *)a0, (void *)a1, (void *)a2);
        case 60: sy_exit(a0); return 0;
        case 63: if (!u_ptr_ok(from_user, a0, (long)sizeof(struct linux_utsname))) return -EFAULT;
                 return sy_uname((void *)a0);
        case 96: if (!u_ptr_ok0(from_user, a0, 16)) return -EFAULT;
                 return sy_gettimeofday((void *)a0, (void *)a1);
        case 102: return 0;                     /* getuid（root） */
        case 104: return 0;                     /* getgid */
        case 107: return 0;                     /* geteuid */
        case 108: return 0;                     /* getegid */
        case 110: { extern long pm_getppid(void); return pm_getppid(); }  /* 真实父进程 */
        case 158: /* ARCH_GET_FS 把 FS 基址写回 *addr(8 字节)；SET_FS 的 addr 是值不是指针 */
                  if (from_user && a0 == 0x1003 && a1 && !u_ptr_ok(1, a1, 8)) return -EFAULT;
                  return sy_arch_prctl(a0, a1);
        case 201: if (!u_ptr_ok0(from_user, a0, 8)) return -EFAULT;
                  return sy_time((void *)a0);
        case 228: if (!u_ptr_ok0(from_user, a1, 16)) return -EFAULT;
                  return sy_clock_gettime(a0, (void *)a1);
        case 217: if (!u_ptr_ok(from_user, a1, a2)) return -EFAULT;
                  return sy_getdents64(a0, (void *)a1, a2);
        case 218: return 0;                     /* set_tid_address */
        case 231: sy_exit(a0); return 0;        /* exit_group */
        case 257: if (!u_str_ok(from_user, a1)) return -EFAULT;
                  return sy_openat(a0, (const char *)a1, a2, a3);
        case 262: if (!u_str_ok(from_user, a1)) return -EFAULT;
                  if (!u_ptr_ok0(from_user, a2, (long)sizeof(struct linux_stat64))) return -EFAULT;
                  return sy_newfstatat(a0, (const char *)a1, (void *)a2, a3);
        case 267: return -2;                    /* readlinkat：ENOENT */
        case 13:  { /* 原为 `return 0` 假成功(handler 装上了却没人处理); 现走 信号层.c。
                       P0-2: act/oldact 按 x86-64 struct sigaction 32 字节校验。 */
                    const long sa_sz = 32;   /* handler/flags/restorer/mask */
                    if (!u_ptr_ok0(from_user, a1, sa_sz)) return -EFAULT;
                    if (!u_ptr_ok0(from_user, a2, sa_sz)) return -EFAULT;
                    extern long sg_sigaction(int sig, const void *act, void *oldact, unsigned long sz);
                    return sg_sigaction((int)a0, (const void *)a1, (void *)a2, (unsigned long)a3); }
        case 14:  { const long set_sz = 8;    /* sigset_t（内核只读写低 64 位） */
                    if (!u_ptr_ok0(from_user, a1, set_sz)) return -EFAULT;
                    if (!u_ptr_ok0(from_user, a2, set_sz)) return -EFAULT;
                    extern long sg_sigprocmask(int how, const void *set, void *oldset, unsigned long sz);
                    return sg_sigprocmask((int)a0, (const void *)a1, (void *)a2, (unsigned long)a3); }
        case 15:  { /* rt_sigreturn: 信号蹦床在 handler 返回时发出。sg_sigreturn 校验帧魔数
                       (防用户伪造)后从 sig_saved 恢复寄存器。此前只有号定义无 case,
                       落 default 返回 -38, 信号机制实际是半残的。regs 由 aura_ud_dispatch 记录。 */
                    extern long sg_sigreturn(uint64_t *regs, uint64_t *rip_slot);
                    uint64_t *regs = sig_regs_for_dispatch();
                    if (!regs) return -22;          /* EINVAL: 无 syscall 上下文 */
                    /* rip_slot 与 regs 布局对应: RIP 槽 = regs + 120 */
                    return sg_sigreturn(regs, (uint64_t *)((char *)regs + 120));
                }
        case 186: { extern long pm_gettid(void); return pm_gettid(); }  /* 真线程号 */
        case 273: return 0;                     /* set_robust_list */
        case 302:                               /* prlimit64(填 rlimit 出参=INFINITY) */
            if (a3) {
                if (!u_ptr_ok(from_user, a3, 16)) return -EFAULT;
                uint64_t *rl = (uint64_t *)a3; rl[0] = ~0ULL; rl[1] = ~0ULL;
            }
            return 0;
        case 318: if (!u_ptr_ok(from_user, a0, a1)) return -EFAULT;
                  return sy_getrandom((void *)a0, a1, a2);
        case 334: return -38;                   /* rseq：ENOSYS，glibc 优雅降级 */
        /* ==================== 进程与调度 ABI ====================
           实现集中在 进程管理.c, 这里只转发(与 Linux 分文件同理)。
           新增号一律按 Linux 号, 既有 case 绝不修改 —— 这是契约。 */
        case 17: return -38;                    /* pread64：未实现，如实返回 ENOSYS */
        case 18: return -38;                    /* pwrite64 */
        case 19: return -38;                    /* readv */
        case 21: return sy_access((const char *)a0, a1);   /* access(21) —— 注意：33 是 dup2 而不是 access（原实现把 33 也标成 access，是错的） */
        /* ---- 补齐短项---- */
        case 23:  { /* select(23) 此前缺失(误以为 23 是 dup2, 实际 33 才是); 接 事件层.c 的 ev_select */
                    extern long ev_select(long,void*,void*,void*,void*);
                    if (from_user) {
                        if (a0 > 1024) return -EINVAL;          /* 与 ev_select 上限一致 */
                        long bytes = a0 > 0 ? (a0 + 7) / 8 : 0; /* fd_set 位图字节数 */
                        if (!u_ptr_ok0(1, a1, bytes) || !u_ptr_ok0(1, a2, bytes) ||
                            !u_ptr_ok0(1, a3, bytes)) return -EFAULT;
                        if (!u_ptr_ok0(1, a4, 16)) return -EFAULT;   /* timeval */
                    }
                    return ev_select(a0, (void *)a1, (void *)a2, (void *)a3, (void *)a4); }
        case 32:  { /* dup(fd) 真实现(重定向表 + 引用计数), 见 进程间通信.c。
                       VFS 的 fd(0..255) 由 文件系统模块.c 的 static fd_table 管理, 仍返回 ENOSYS。 */
                    extern int ipc_dup(int oldfd);
                    return ipc_dup((int)a0); }
        case 33:  { extern int ipc_dup2(int oldfd, int newfd);
                    return ipc_dup2((int)a0, (int)a1); }
        case 58:  { /* vfork: 父挂起、子共享地址空间直到 exec —— 本内核无每进程地址空间,
                       故与 fork 一样【如实返回 ENOSYS】。 */
                    extern long pm_fork(void); return pm_fork(); }
        case 86:  { /* link: 硬链接需 inode 引用计数与别名链, 而当前 dentry 与 inode 是 1:1 建立
                       (create_dentry 内建 inode)。故【如实返回 ENOSYS】。 */
                    return -38; }
        case 92:  { /* chown: 单一权限等级(uid=0), 无属主概念; 返回 0 是诚实语义
                       ("改成 root 拥有"本就是现状), 与 Linux root 对无属主 fs 的行为一致。 */
                    return 0; }
        case 131: { /* sigaltstack: 信号已跑在内核准备的专用信号栈(见 信号层.c), 应用再指定无意义。
                       返回 0 表示"接受", 但如实标注: 不会切换到应用指定的栈。 */
                    return 0; }
        case 203: { /* sched_setaffinity: 单核无足以隔离的绑定意义, 返回 0(接受)但不改变绑定 */
                    return 0; }
        case 24: { extern long pm_sched_yield(void); return pm_sched_yield(); }
        case 35: { extern long pm_nanosleep(const void *req, void *rem); return pm_nanosleep((const void *)a0, (void *)a1); }
        case 56: { extern long pm_clone(long,long,long,long,long); return pm_clone(a0, a1, a2, a3, a4); }
        case 57: { extern long pm_fork(void); return pm_fork(); }
        case 61: { extern long pm_wait4(long pid, void *st, long opt, void *ru);
                   return pm_wait4(a0, (void *)a1, a2, (void *)a3); }
        case 62: { extern long pm_kill(long pid, long sig); return pm_kill(a0, a1); }
        case 112: { extern long pm_setsid(void); return pm_setsid(); }
        case 121: { extern long pm_getpgid(long pid); return pm_getpgid(a0); }
        case 109: { extern long pm_setpgid(long pid, long pgid); return pm_setpgid(a0, a1); }
        /* ==================== I/O 多路复用 ====================
           实现集中在 事件层.c。此前内核完全没有事件通知 —— e1000e_poll 只能挂在时钟中断里轮询。 */
        case 7:   { extern long ev_poll(void *fds, unsigned long nfds, long timeout_ms);
                    return ev_poll((void *)a0, (unsigned long)a1, a2); }
        case 271: { extern long ev_ppoll(void*,unsigned long,const void*,const void*,unsigned long);
                    return ev_ppoll((void *)a0, (unsigned long)a1, (const void *)a2,
                                    (const void *)a3, (unsigned long)a4); }
        case 270: { extern long ev_select(long,void*,void*,void*,void*);
                    /* pselect6: 按 select 语义处理前 4 个参数, 超时暂不透传
                       (内部 30s 上限) —— 已知简化, 精确超时请用 ppoll/select。 */
                    if (from_user) {
                        if (a0 > 1024) return -EINVAL;
                        long bytes = a0 > 0 ? (a0 + 7) / 8 : 0;
                        if (!u_ptr_ok0(1, a1, bytes) || !u_ptr_ok0(1, a2, bytes) ||
                            !u_ptr_ok0(1, a3, bytes)) return -EFAULT;
                    }
                    return ev_select(a0, (void *)a1, (void *)a2, (void *)a3, 0); }
        case 232: { extern long ev_epoll_wait(int,int,void*,int);
                    /* P0-2: epoll_event 为 12 字节；内核最多写 EP_MAX_ITEMS(32) 条，
                       按 maxevents 与 32 的较小值校验，避免恶意大数乘出回绕。 */
                    if (from_user && a1 && a2 > 0) {
                        long cap = a2 > 32 ? 32 : a2;
                        if (!u_ptr_ok(1, a1, cap * 12L)) return -EFAULT;
                    }
                    return ev_epoll_wait((int)a0, (void *)a1, (int)a2, (int)a3); }
        case 233: { extern long ev_epoll_ctl(int,int,int,void*);
                    if (!u_ptr_ok0(from_user, a3, 12)) return -EFAULT;   /* struct epoll_event */
                    return ev_epoll_ctl((int)a0, (int)a1, (int)a2, (void *)a3); }
        case 291: { extern long ev_epoll_create1(int); return ev_epoll_create1((int)a0); }
        case 284: { extern long ev_eventfd(unsigned int initval, int flags);
                    return ev_eventfd((unsigned int)a0, (int)a1); }
        case 283: { extern long ev_timerfd_create(int clockid, int flags);
                    return ev_timerfd_create((int)a0, (int)a1); }
        case 286: { extern long ev_timerfd_settime(int,int,const void*,void*);
                    /* itimerspec = 4 × long = 32 字节；oldv 为可选出参 */
                    if (!u_ptr_ok(from_user, a2, 32)) return -EFAULT;
                    if (!u_ptr_ok0(from_user, a3, 32)) return -EFAULT;
                    return ev_timerfd_settime((int)a0, (int)a1, (const void *)a2, (void *)a3); }
        case 287: { extern long ev_timerfd_gettime(int,void*);
                    if (!u_ptr_ok(from_user, a1, 32)) return -EFAULT;
                    return ev_timerfd_gettime((int)a0, (void *)a1); }
        /* ==================== IPC ====================
           实现集中在 进程间通信.c。此前 pipe(22)/socketpair/shmat 全空 —— pipe 是 shell 管道底座。 */
        case 22:  { extern long ipc_pipe(void *fds);
                    if (!u_ptr_ok(from_user, a0, 2 * (long)sizeof(int))) return -EFAULT;
                    return ipc_pipe((void *)a0); }
        case 293: { extern long ipc_pipe2(void *fds, int flags);
                    if (!u_ptr_ok(from_user, a0, 2 * (long)sizeof(int))) return -EFAULT;
                    return ipc_pipe2((void *)a0, (int)a1); }
        case 53:  { extern long ipc_socketpair(int,int,int,void*);
                    if (!u_ptr_ok(from_user, a3, 2 * (long)sizeof(int))) return -EFAULT;
                    return ipc_socketpair((int)a0, (int)a1, (int)a2, (void *)a3); }
        /* ---- socket 族: 只做 AF_UNIX 子集 ----
           socket→bind(路径)→listen→connect→accept→send/recv 足以支撑本机服务↔客户端。
           其它族【如实返回 EAFNOSUPPORT(-97)】, 不假装能连网。 */
        case 41:  { extern long ipc_socket(int,int,int); return ipc_socket((int)a0,(int)a1,(int)a2); }
        case 42:  { extern long ipc_connect(int,const void*,int);
                    /* AF_UNIX：实现从 addr+2 起最多扫 108 字节 ⇒ 需要 110 字节可读 */
                    if (!u_ptr_ok(from_user, a1, 110)) return -EFAULT;
                    return ipc_connect((int)a0, (const void *)a1, (int)a2); }
        case 49:  { extern long ipc_bind(int,const void*,int);
                    if (!u_ptr_ok(from_user, a1, 110)) return -EFAULT;
                    return ipc_bind((int)a0, (const void *)a1, (int)a2); }
        case 50:  { extern long ipc_listen(int,int); return ipc_listen((int)a0, (int)a1); }
        case 43:  { extern long ipc_accept(int,void*,void*);
                    return ipc_accept((int)a0, (void *)a1, (void *)a2); }
        case 44:  { extern long ipc_sock_send(int,const void*,uint64_t);
                    /* sendto(fd, buf, len, flags, dest, addrlen)：已连接时可忽略 dest */
                    if (!u_ptr_ok(from_user, a1, a2)) return -EFAULT;
                    return ipc_sock_send((int)a0, (const void *)a1, (uint64_t)a2); }
        case 45:  { extern long ipc_sock_recv(int,void*,uint64_t);
                    if (!u_ptr_ok(from_user, a1, a2)) return -EFAULT;
                    return ipc_sock_recv((int)a0, (void *)a1, (uint64_t)a2); }
        case 46:  return do_sock_msg(from_user, a0, a1, 0);   /* sendmsg：按 msghdr/iovec 真发 */
        case 47:  return do_sock_msg(from_user, a0, a1, 1);   /* recvmsg */
        case 48:  { extern long ipc_sock_shutdown(int,int);
                    return ipc_sock_shutdown((int)a0, (int)a1); } /* shutdown（Linux 48 号） */
        case 51:  { extern int ipc_is_socketfd(int fd);  /* getsockname：简化填 AF_UNIX */
                    if (!ipc_is_socketfd((int)a0)) return -9;
                    if (a1 && a2) {   /* P0-2: 两处都直接解引用 */
                        if (!u_ptr_ok(from_user, a1, 2)) return -EFAULT;
                        if (!u_ptr_ok(from_user, a2, 4)) return -EFAULT;
                        *(int *)a2 = 2; ((char *)a1)[0] = 1; ((char *)a1)[1] = 0;
                    }
                    return 0; }
        case 29:  { extern long ipc_shmat(int,const void*,int);
                    return ipc_shmat((int)a0, (const void *)a1, (int)a2); }
        case 30:  { extern long ipc_shmctl(int,int,void*);
                    return ipc_shmctl((int)a0, (int)a1, (void *)a2); }
        case 67:  { extern long ipc_shmdt(const void*); return ipc_shmdt((const void *)a0); }
        case 68:  { extern long ipc_shmget(int,size_t,int);
                    return ipc_shmget((int)a0, (size_t)a1, (int)a2); }
        /* ---- futex: glibc 线程的底座 ----
           内核只保存"以用户态地址为键的等待队列", 不解释那 4 字节的内容 —— 锁语义属用户态。 */
        case 202: { extern long fx_futex(uint64_t,int,int32_t,const void*,uint64_t,int32_t);
                    return fx_futex((uint64_t)a0, (int)a1, (int32_t)a2,
                                    (const void *)a3, (uint64_t)a4, (int32_t)a5); }
        /* ==================== 文件系统写类 ====================
           此前 syscall 表里一个写类都没有(只能读、不能建也不能删)。
           内核已有实现(sys_mkdir/sys_unlink/sys_chmod/... 在 文件系统模块.c), 这里只把既有实现挂到 Linux 号上。 */
        case 80:  { extern int sys_chdir(const char *path);
                    if (!u_str_ok(from_user, a0)) return -EFAULT;
                    return sys_chdir((const char *)a0); }
        case 83:  { extern int sys_mkdir(const char *path);
                    if (!u_str_ok(from_user, a0)) return -EFAULT;
                    /* 走模块总线；未注册（早期）时回退直接调用 */
                    {
                        文件_单路径请求 问 = { (const char *)a0 };
                        文件_应答 答 = { -1 };
                        if (模块总线_调用(模块_文件, 文件方法_建目录, &问, sizeof(问), &答, sizeof(答)) >= 0)
                            return 答.结果;
                    }
                    return sys_mkdir((const char *)a0); }
        case 84:  { extern int sys_rmdir(const char *path);
                    if (!u_str_ok(from_user, a0)) return -EFAULT;
                    {
                        文件_单路径请求 问 = { (const char *)a0 };
                        文件_应答 答 = { -1 };
                        if (模块总线_调用(模块_文件, 文件方法_删目录, &问, sizeof(问), &答, sizeof(答)) >= 0)
                            return 答.结果;
                    }
                    return sys_rmdir((const char *)a0); }
        case 87:  { extern int sys_unlink(const char *path);
                    if (!u_str_ok(from_user, a0)) return -EFAULT;
                    {
                        文件_单路径请求 问 = { (const char *)a0 };
                        文件_应答 答 = { -1 };
                        if (模块总线_调用(模块_文件, 文件方法_删文件, &问, sizeof(问), &答, sizeof(答)) >= 0)
                            return 答.结果;
                    }
                    return sys_unlink((const char *)a0); }
        case 90:  { extern int sys_chmod(const char *path, unsigned int mode);
                    if (!u_str_ok(from_user, a0)) return -EFAULT;
                    return sys_chmod((const char *)a0, (unsigned int)a1); }
        case 88:  { extern int sys_symlink(const char *target, const char *linkpath);
                    if (!u_str_ok(from_user, a0) || !u_str_ok(from_user, a1)) return -EFAULT;
                    return sys_symlink((const char *)a0, (const char *)a1); }
        case 89:  { extern int sys_readlink(const char *path, char *buf, int cap);
                    if (!u_str_ok(from_user, a0)) return -EFAULT;
                    if (!u_ptr_ok(from_user, a1, a2)) return -EFAULT;
                    return sys_readlink((const char *)a0, (char *)a1, (int)a2); }
        case 82:  { extern int sys_rename(const char *oldp, const char *newp);
                    if (!u_str_ok(from_user, a0) || !u_str_ok(from_user, a1)) return -EFAULT;
                    {
                        文件_重命名请求 问 = { (const char *)a0, (const char *)a1 };
                        文件_应答 答 = { -1 };
                        if (模块总线_调用(模块_文件, 文件方法_重命名, &问, sizeof(问), &答, sizeof(答)) >= 0)
                            return 答.结果;
                    }
                    return sys_rename((const char *)a0, (const char *)a1); }
        case 85:  { extern int sys_create_file(const char *path);
                    /* creat(path, mode)：等价 open(path, O_CREAT|O_WRONLY|O_TRUNC) */
                    if (!u_str_ok(from_user, a0)) return -EFAULT;
                    /* sys_create_file: 0 新建 / -1 失败 / -2 已存在。
                       旧代码把所有非 0 都当失败并 return -1 —— 既把"已存在"
                       误判成错误（creat 对已存在文件应当截断后打开），也与
                       本分发器统一的 -errno 约定不一致（-1 是 EPERM）。 */
                    int r = sys_create_file((const char *)a0);
                    if (r == -1) return -EIO;
                    return sy_open((const char *)a0,
                                   1 /*O_WRONLY*/ | O_TRUNC, (int)a1); }
        case 74:  { /* fsync: 纯内存 VFS, 数据本就在"已提交"状态, 成功返回 0 是诚实语义(同 tmpfs) */
                    return 0; }
        /* clock_nanosleep(clockid, flags, request, remain)
           TIMER_ABSTIME(1) 时第 3 参是【绝对】时间; 本实现按相对处理(已知简化), 其余语义正确。 */
        case 230: { extern long pm_nanosleep(const void *req, void *rem);
                    return pm_nanosleep((const void *)a2, (void *)a3); }
        /* ==================== 真信号(信号层.c) ====================
           13/14 号已就地改为真实现(原 `return 0` 假成功: handler 装上了却没人处理);
           15 号(rt_sigreturn)在 #UD 处理器里特判 —— 它需要寄存器帧指针, 不走通用分发。 */
        case 234: { /* tgkill(tgid, tid, sig): 单线程模型下 tid 即进程号, 与 kill 同路 */
                    extern int sg_raise_pending(uint32_t tid, int sig);
                    extern int sched_task_exists(uint32_t tid);
                    if (a1 <= 0 || !sched_task_exists((uint32_t)a1)) return -3;  /* ESRCH */
                    return sg_raise_pending((uint32_t)a1, (int)a2); }
        /* ---------------- Aura原生 ABI (as/ 用户态应用) ---------------- */
        case AURA_SYS_PUTS: {
            const char *s = (const char *)a0;
            if (s) {
                if (!u_str_ok(from_user, a0)) return -EFAULT;
                if (sy_user_out_active()) {      /* 重定向/管道捕获生效 */
                    long len = 0;
                    while (s[len]) len++;
                    sy_user_out_write(s, len);
                } else {
                    printk("%s", s);
                }
            }
            return 0;
        }
        case AURA_SYS_PUTN: {
            /* a0=buf a1=len：按长度输出，不查 '\0'（二进制安全）。
               PUTS 走 printk("%s") 会在第一个 0x00 处截断，二进制数据必须走本路。 */
            const char *s = (const char *)a0;
            long len = (long)a1;
            if (!s || len <= 0) return 0;
            if (!u_ptr_ok(from_user, a0, len)) return -EFAULT;
            if (sy_user_out_active()) {      /* 重定向/管道: 同样是长度语义 */
                sy_user_out_write(s, len);
            } else {
                kprint_raw(s, len);
            }
            return 0;
        }
        case AURA_SYS_SNPRINTF: {
            /* 用户态无格式化器, 内核代格式化: a0=buf a1=size a2=fmt a3..a5=参数 */
            const char *fmt = (const char *)a2;
            if (!u_ptr_ok(from_user, a0, a1)) return -EFAULT;
            if (fmt && !u_str_ok(from_user, a2)) return -EFAULT;
            /* 交界层自检 B5.1 抓到：原实现只把 fmt 传给 snprintf，
               含 %d/%s 的格式串会去读根本没传进来的 vararg（栈上垃圾）。
               这里把 ABI 约定的 a3..a5 一并转发；fmt 不含格式符时多传参数无害。 */
            return fmt ? snprintf((char *)a0, (size_t)a1, fmt, a3, a4, a5) : -1;
        }
        case AURA_SYS_KMALLOC:  return (long)kmalloc((size_t)a0, 0);
        case AURA_SYS_KFREE:    kfree((void *)a0); return 0;
        case AURA_SYS_GETTIME: {
            uint64_t *ms = (uint64_t *)a0;
            if (!u_ptr_ok0(from_user, a0, 8)) return -EFAULT;
            if (ms) *ms = 平台_取微秒() / 1000ULL;
            return 0;
        }
        case AURA_SYS_TASK_YIELD: {
            /* 终端模式: 应用在主线上同步运行、无 TCB 可切 ⇒ sched_run() 立即返回, 调用方(终端等键盘)
               变成 100% 忙等, CPU 占用率永远是 0 或 100 的假值。改为真 hlt 到下一个中断, 并把 idle 微秒
               返回给调用方, 顶栏据此算"100% - idle 占比"。桌面模式(有调度任务)仍走 sched_run。 */
            /* 【CPU 占用率恒 100% 根因修复】原判定 sched_ready_count()==0
               经调度接口别名宏落到引擎的 调度_就绪负载 —— 那是 <<8 定点指数平滑的
               【负载均值】, 衰减极慢且稳态非零, 永远 != 0 ⇒ hlt 分支恒假 ⇒ 应用高频
               轮询空转, 顶栏/性能预览 CPU 恒 100%。引擎对外的就绪数接口
               (调度_就绪负载/调度_核就绪数)全是负载均值口径, 没有现成的
               "就绪队列长度"; 引擎不动 —— 用现成的 调度_枚举任务 逐任务统计
               真实就绪态(状态值==任务就绪), 语义与旧调度器的就绪队列长度一致。 */
            /* 【根因修复 · ring0 应用不得做任务切换】
               CPL0 应用与内核共用【同一个栈】。在应用执行流里做真正的任务切换,
               恢复时栈帧/返回地址会错位 —— 实测: 第 2 次 yield 真正发生切换后,
               执行流从镜像窗(0x1a2a1e3)飞到 0x10004, 在那里执行 syscall,
               返回 0x10006 处 `mov %ax,%es` 用非法段选择子触发 #GP, 应用被隔离终止。
               判据与"是否已进 CPL3"统一: 未进 ring3 的应用, yield 一律降级为
               "只停 CPU、不切任务"(hlt 到下一个中断), 与同步宿主模型的语义等价。
               ring3 应用有独立页表 + 独立栈 + LSTAR 入口, 可安全被调度器抢占。 */
            if (g_elf_depth > 0 && !g_ring3_active) {
                uint64_t t0 = 平台_取微秒();
                /* 单次 hlt 常被密集中断(网络/鼠标/tick)立刻打醒, 只让出几十微秒,
                   CPU 仍显示接近 100%。这里至少让出 1ms; 期间任何中断(含键盘)
                   都会立刻唤醒, 不影响响应。 */
                do {
                    __asm__ __volatile__("sti; hlt" ::: "memory");
                } while (平台_取微秒() - t0 < 1000ULL);
                uint64_t dt = 平台_取微秒() - t0;
                g_cpu_idle_us += dt;
                return (long)dt;
            }
            /* 【任务化 CPU 占用修复】ring3 应用(引导菜单第一项)是真正的调度
               任务: 没有其它可运行任务时 sched_run() 会立刻返回, 调用方(终端键盘空转分支)
               于是在高频轮询里空转 —— 实测顶栏 CPU 恒 100%, 与"被调度管理"的初衷相悖。
               改为"无就绪任务就 hlt 到下一个中断"并累计 idle; tick 中断照常进入,
               有任务唤醒(准时器/IO)时仍能被立即抢占。 */
            /* 【CPU 恒 100% 修复】原实现把"hlt 并累计空闲"关在
               `g_elf_depth > 0` 里。任务化应用在自己的 prog_ctx 里深度可能为 0，
               于是 hlt 分支被跳过 → sched_run() 立刻返回 → 应用高频空转 →
               内核空闲累计不涨 → 顶栏 CPU 恒 100%（ps 已证实"就绪 0"）。
               现在改为只看"有没有可运行任务"：没有就 hlt 到下一个中断并计入
               空闲，与调用者处于哪个上下文无关；IF=0 时不能睡，退回 sched_run。 */
            {
                任务快照 就绪扫描[32];
                int 枚举数 = 调度_枚举任务(就绪扫描, 32);
                int 真实就绪 = 0;
                uint32_t 自己 = sched_current_tid();
                for (int 扫描序 = 0; 扫描序 < 枚举数; 扫描序++) {
                    /* 排除调用者自己：本任务正在执行 yield，
                       即便调度器把它的状态留在"就绪"（派发路径未改写状态时），
                       它也不是"等待 CPU 的任务"。不排除会让 真实就绪 恒 >= 1，
                       hlt 分支永不执行、空闲累计不涨、CPU 恒 100%（实测）。 */
                    if (就绪扫描[扫描序].tid == 自己) continue;
                    if (就绪扫描[扫描序].state == 任务就绪) 真实就绪++;
                }
                if (真实就绪 == 0) {
                    /* IF=0 时绝不能 hlt（会睡死），退回普通让出 */
                    uint64_t 标志 = 0;
                    __asm__ __volatile__("pushfq; popq %0" : "=r"(标志));
                    if (标志 & 0x200ULL) {
                        uint64_t t0 = 平台_取微秒();
                        do {   /* 同 ring0 分支: 至少让出 1ms, 免得被密集中断打醒后仍旧空转 */
                            __asm__ __volatile__("sti; hlt" ::: "memory");
                        } while (平台_取微秒() - t0 < 1000ULL);
                        uint64_t dt = 平台_取微秒() - t0;
                        g_cpu_idle_us += dt;
                        return (long)dt;
                    }
                }
            }
            sched_run();
            return 0;
        }
        case AURA_SYS_MSLEEP: {
            /* 注意：桌面运行时把本调用当作「泵调度器」——BSP 同步宿主下时钟
               中断不驱动这条主线，只有这里的 sched_run() 能派发应用任务。
               不可改成 hlt 等待，否则泵频率骤降、应用任务饿死。 */
            uint64_t end = 平台_取微秒() + (uint64_t)a0 * 1000ULL;
            while (平台_取微秒() < end) sched_run();
            return 0;
        }
        case AURA_SYS_SVC_REGISTER:      /* [瘦身] 服务注册: a0=符号名 a1=handler */
            /* 注册内核服务须持 CAP_SVC_REG；审计输出放锁外，统一"锁外打印"约定。
               sec_cap_check 返回 0=允许、-EPERM=拒绝：判定必须写 `!= 0`。
               原写法把"有权"当拒绝、把"无权"当放行 —— 任意应用可抢注桌面/终端
               依赖的服务名（系统功能被顶替）。 */
            {
                TaskTCB *cur = sched_current_task();
                if (sec_cap_check(cur, AURA_CAP_SVC_REG) != 0) {
                    sec_cap_audit(sched_current_tid(), AURA_CAP_SVC_REG,
                                  cur ? sec_task_caps(cur) : 0);
                    return -EPERM;
                }
            }
            if (!u_str_ok(from_user, a0)) return -EFAULT;
            return svc_register((const char *)a0, (void *)a1, sched_current_tid());
        case AURA_SYS_SVC_UNREGISTER:    /* [瘦身] 服务注销: a0=符号名 */
            {
                TaskTCB *cur = sched_current_task();
                if (sec_cap_check(cur, AURA_CAP_SVC_REG) != 0) {   /* P0-3：同注册 */
                    sec_cap_audit(sched_current_tid(), AURA_CAP_SVC_REG,
                                  cur ? sec_task_caps(cur) : 0);
                    return -EPERM;
                }
            }
            if (!u_str_ok(from_user, a0)) return -EFAULT;
            return svc_unregister((const char *)a0, sched_current_tid());
        case AURA_SYS_NET_XMIT:          /* 补齐: a0=buf a1=len 发网络包 */
            /* 该号在 AuraABI.h 已发布且被 _Static_assert 钉死, 但分发器此前无 case ⇒ 落 default 返回 ENOSYS。
               实现选择: 直接转调网卡驱动原语, 不经服务注册表 —— 壳式转发只会把 ENOSYS 推迟一层,
               且需要当前并不存在的用户态网络服务; e1000e 收发原语签名与本号约定一致, 是唯一能真正兑现它的落点。 */
            if (!a0 || a1 == 0) return -22;                /* EINVAL: 参数非法 */
            /* 【长度不得静默截断】驱动按 uint16_t 收长度、TX 缓冲只有 2KB。
               旧实现先 (uint16_t)a1 截断再校验：65536 变成 0、65537 变成 1，
               校验的和实际发送的不是同一个长度，超长请求也被悄悄改写。
               现按【原始长度】校验并显式拒绝超上限者。 */
            if (a1 > 2048) return -22;                    /* EINVAL: 超过 TX 缓冲 */
            if (!u_ptr_ok(from_user, a0, (long)a1)) return -EFAULT;
            return e1000e_tx_packet((const void *)a0, (uint16_t)a1);
        case AURA_SYS_NET_RXDEQ:         /* 补齐: a0=buf a1=cap -> a2=len 取网络包 */
            if (!a0 || a1 == 0) return -22;                /* EINVAL */
            if (!u_ptr_ok(from_user, a0, a1)) return -EFAULT;
            if (a2 && !u_ptr_ok(from_user, a2, 8)) return -EFAULT;
            {
                int n = e1000e_rx_poll((void *)a0, (int)a1);
                if (n < 0) return n;                       /* 驱动报错的原样上抛 */
                if (n > 0 && a2) *(long *)a2 = (long)n;    /* a2 作长度出参 */
                return n;
            }
        case AURA_SYS_EXIT:
            /* 真正退出: crt0 的 _start 调 exit_app(ret) 发此调用。原实现返回 0(no-op),
               exit_app 落入 hlt 死循环 → 独立命令包(clear 等)执行完即卡死整个终端。现与标准 exit(60) 同路径。 */
            sy_exit(a0);
            return 0;
        default:
            /* ring3 蹦床号段: 0x6000+i = 调用本层第 i 个导出符号 */
            if (num >= 0x6000L && num < 0x6000L + 1024L)
                return ring3_call_export(num, a0, a1, a2, a3, a4, a5);
            printk("[ELF] syscall %ld 未支持 (a0=%ld)\n", num, a0);
            return -38;           /* ENOSYS */
    }
}

/* ==================== 原生接口收口: kapi_* 导出包装 ====================
   原生 .aua 的「用户→内核」统一走导出符号表, 不再依赖 AURA_SYS_* 号; 以下 kapi_* 是原生 libc 直调的
   kernel 侧薄包装(逻辑与原 0x500x 分支一致), 经 内核导出符号.c 登记。
   通用 ABI(0-300, sy_*) 仍是 guest(如 busybox)的 Linux 兼容门, 保留不动。 */
void kapi_puts(const char *s) {
    if (!s) return;
    if (sy_user_out_active()) {              /* 重定向/管道捕获生效 */
        long len = 0;
        while (s[len]) len++;
        sy_user_out_write(s, len);
    } else {
        printk("%s", s);
    }
}
/* 按长度输出(二进制安全)。与 kapi_puts 的唯一区别: 不查 '\0'。
   终端包(tty)不链接 usys.o, 其中的 kapi_putn 引用由本函数在加载期绑定;
   链接了 usys.o 的应用则用自己的同名定义(加载器只绑定【未定义】符号)。 */
void kapi_putn(const char *s, long len) {
    if (!s || len <= 0) return;
    if (len > 0x7FFFFFFFL) len = 0x7FFFFFFFL;
    if (sy_user_out_active()) sy_user_out_write(s, len);
    else kprint_raw(s, len);
}
/* stderr 版 —— 终端自身的诊断走 fd 2, 使 `2>` / `2>&1` 能作用于终端自己的报错。
   旧实现终端所有输出都走 stdout, "stderr"这一概念在终端侧根本不存在。 */
void kapi_eputs(const char *s) {
    if (!s) return;
    long len = 0;
    while (s[len]) len++;
    (void)sy_write(2, s, len);
}
/* printk 前缀开关：ring3 应用访问不到内核全局 g_printk_silent，改由 syscall 设置。
   返回旧值，便于调用方恢复。 */
int kapi_set_printk_silent(int on) {
    extern int g_printk_silent;
    int old = g_printk_silent;
    g_printk_silent = on ? 1 : 0;
    return old;
}

void kapi_msleep(uint32_t ms) {
    /* 同 AURA_SYS_MSLEEP：桌面运行时依赖本循环高频泵调度，保持原语义。 */
    uint64_t end = 平台_取微秒() + (uint64_t)ms * 1000ULL;
    while (平台_取微秒() < end) sched_run();
}
uint64_t kapi_gettime_ms(void) {
    return 平台_取微秒() / 1000ULL;
}
void kapi_exit(int code) {
    sy_exit(code);            /* 与原 0x5006 同路径: 长跳回加载器返回点, 不返回 */
    for (;;) __asm__ __volatile__("hlt");   /* 兜底(理论上不可达) */
}
/* 服务注册收口: 补 owner_tid(内核 syscall 分发时注入当前 tid)。直接暴露裸
   svc_register(name,fn,tid) 调用方拿不到 tid, 故加 kapi_ 包装。 */
int kapi_svc_register(const char *name, void *fn) {
    return svc_register(name, fn, (uint32_t)sched_current_tid());
}
int kapi_svc_unregister(const char *name) {
    return svc_unregister(name, (uint32_t)sched_current_tid());
}

/* ==================== 图形栈"服务保留"与就绪查询(终端 gui 命令用) ====================
   桌面已与引导直启统一为普通应用任务(run_app_as_task), 终端 gui 只负责启动/等待/恢复屏幕。
   本模块保留两个原语: 退出时不清理服务注册的开关; 图形栈就绪查询。 */
int g_aura_keep_svc_on_exit = 0;          /* 1 = 程序退出时不清理其服务注册 */

void kapi_gui_keep_services(int on) {
    g_aura_keep_svc_on_exit = on ? 1 : 0;
    printk("[GUI] 服务注册退出保留: %s\n", g_aura_keep_svc_on_exit ? "开" : "关");
}
int kapi_svc_ready(const char *name) {    /* 1 = 该符号的 handler 已注册 */
    return svc_lookup(name) ? 1 : 0;
}
/* ==================== 阻塞同步原语收口：kapi_*（替代用户态忙等锁） ====================
   [2026-09] 原生 .aua 的阻塞互斥锁 / 条件变量薄包装，逻辑在 Aura调度引擎.c
   的 sched_mutex_* / sched_cond_*，此处经 内核导出符号.c 登记供用户态绑定。
   handle = u32（池内下标+1），0=无效；函数指针由加载器 bind 到对应 sched_*。 */
uint32_t kapi_mutex_create(void)    { return sched_mutex_create(); }
int      kapi_mutex_destroy(uint32_t h) { return sched_mutex_destroy(h); }
int      kapi_mutex_lock(uint32_t h)    { return sched_mutex_lock(h); }
int      kapi_mutex_unlock(uint32_t h)  { return sched_mutex_unlock(h); }
uint32_t kapi_cond_create(void)     { return sched_cond_create(); }
int      kapi_cond_destroy(uint32_t h) { return sched_cond_destroy(h); }
int      kapi_cond_wait(uint32_t ch, uint32_t mh)   { return sched_cond_wait(ch, mh); }
int      kapi_cond_signal(uint32_t h)   { return sched_cond_signal(h); }
int      kapi_cond_broadcast(uint32_t h){ return sched_cond_broadcast(h); }

/* ==================== int 0x80 门入口(IDT 0x80, DPL=3; 兼容入口) ====================
 * 应用侧约定(i386 风格, 内嵌 hello 演示包实证): eax=号, rbx/rcx/rdx/rsi/rdi/rbp = a0..a5。
 * 目标 aura_syscall_dispatch_gate(num,a0..a5,from_user) 共 8 参:
 *   rdi=num rsi=a0 rdx=a1 rcx=a2 r8=a3 r9=a4, 栈=[a5, from_user]。
 * 原实现错位: rcx(a1) 被 arg4 覆盖后又被当作 a1 搬运, 且 num 未传、a5 丢失、
 * r8-r11 未保存即改写。现全部寄存器先入栈, 暂存-定位两步走, 调用前显式 16B 对齐。
 * 号/参数全部来自寄存器, 不解析中断帧 —— ring0/ring3 帧长差异(24B/40B)不影响取参;
 * CS 槽在 15 个 push 之后固定位于 128(%rsp), 读 CS.RPL 即知来源特权级。 */
__asm__(
    ".globl aura_syscall_asm\n"
    ".type aura_syscall_asm,@function\n"
    "aura_syscall_asm:\n"
    "    push %rax\n"
    "    push %rbx\n"
    "    push %rcx\n"
    "    push %rdx\n"
    "    push %rsi\n"
    "    push %rdi\n"
    "    push %rbp\n"
    "    push %r8\n"
    "    push %r9\n"
    "    push %r10\n"
    "    push %r11\n"
    "    push %r12\n"
    "    push %r13\n"
    "    push %r14\n"
    "    push %r15\n"
    /* from_user = (CS.RPL == 3)；CS@128(%rsp) 与帧长无关 */
    "    mov 128(%rsp), %r12\n"
    "    and $3, %r12\n"
    "    cmp $3, %r12\n"
    "    sete %r12b\n"
    "    movzbl %r12b, %r12d\n"
    /* 暂存: 只写 r8-r11，源寄存器(rax/rbx/rcx/rdx/rsi/rdi/rbp)此时全部完好 */
    "    mov %rsi, %r8\n"       /* r8  = a3 = arg5 */
    "    mov %rdi, %r9\n"       /* r9  = a4 = arg6 */
    "    mov %rbp, %r10\n"      /* r10 = a5（栈参） */
    "    mov %rcx, %r11\n"      /* r11 = a1（rcx 马上要改作 arg4，先存） */
    /* 定位: 此后每个源寄存器都在被覆盖前已读完 */
    "    mov %rdx, %rcx\n"      /* arg4 = a2 */
    "    mov %r11, %rdx\n"      /* arg3 = a1 */
    "    mov %rbx, %rsi\n"      /* arg2 = a0 */
    "    mov %rax, %rdi\n"      /* arg1 = num */
    /* 栈参 + 对齐: and 后 rsp≡0, sub 16 仍 ≡0; call 入口 a5@8(%rsp) from_user@16(%rsp) */
    "    mov %rsp, %r13\n"
    "    and $-16, %rsp\n"
    "    sub $16, %rsp\n"
    "    mov %r10, (%rsp)\n"
    "    mov %r12, 8(%rsp)\n"
    "    call aura_syscall_dispatch_gate\n"
    "    mov %r13, %rsp\n"
    "    pop %r15\n"
    "    pop %r14\n"
    "    pop %r13\n"
    "    pop %r12\n"
    "    pop %r11\n"
    "    pop %r10\n"
    "    pop %r9\n"
    "    pop %r8\n"
    "    pop %rbp\n"
    "    pop %rdi\n"
    "    pop %rsi\n"
    "    pop %rdx\n"
    "    pop %rcx\n"
    "    pop %rbx\n"
    "    add $8, %rsp\n"        /* 丢弃保存的 num: rax 已是返回值 */
    "    iretq\n"
    ".size aura_syscall_asm, .-aura_syscall_asm\n"
);

/* #GP（带错误码）：syscall 指令在 CPL0 触发 #GP 而非 #UD。
   入口栈顶=RIP，下面 CS/RFLAGS/错误码 —— 丢错误码后与 #UD 帧一致，复用模拟器。 */
__asm__(
    ".globl aura_gp_asm\n"
    ".type aura_gp_asm,@function\n"
    "aura_gp_asm:\n"
    "    push %rax\n"
    "    push %rbx\n"
    "    push %rcx\n"
    "    push %rdx\n"
    "    movq 32(%rsp), %rax\n"     /* 错误码位于 4个push之前的rsp */
    "    movw $0x3F8, %dx\n"
    "    movb $'G', %al\n"
    "    outb %al, %dx\n"
    "    movb $'P', %al\n"
    "    outb %al, %dx\n"
    "    mov %ax, %bx\n"
    "    mov %bx, %cx\n"
    "    shr $12, %cx\n"
    "    and $0xF, %cx\n"
    "    mov %cl, %al\n"
    "    add $'0', %al\n"
    "    cmp $9, %al\n"
    "    jbe .Lh1\n"
    "    add $7, %al\n"
    ".Lh1:\n"
    "    outb %al, %dx\n"
    "    mov %bx, %cx\n"
    "    shr $8, %cx\n"
    "    and $0xF, %cx\n"
    "    mov %cl, %al\n"
    "    add $'0', %al\n"
    "    cmp $9, %al\n"
    "    jbe .Lh2\n"
    "    add $7, %al\n"
    ".Lh2:\n"
    "    outb %al, %dx\n"
    "    mov %bx, %cx\n"
    "    shr $4, %cx\n"
    "    and $0xF, %cx\n"
    "    mov %cl, %al\n"
    "    add $'0', %al\n"
    "    cmp $9, %al\n"
    "    jbe .Lh3\n"
    "    add $7, %al\n"
    ".Lh3:\n"
    "    outb %al, %dx\n"
    "    mov %bx, %cx\n"
    "    and $0xF, %cx\n"
    "    mov %cl, %al\n"
    "    add $'0', %al\n"
    "    cmp $9, %al\n"
    "    jbe .Lh4\n"
    "    add $7, %al\n"
    ".Lh4:\n"
    "    outb %al, %dx\n"
    "    pop %rdx\n"
    "    pop %rcx\n"
    "    pop %rbx\n"
    "    pop %rax\n"
    "    add $8, %rsp\n"          /* 丢弃 #GP 错误码 → 栈顶 = RIP */
    "    jmp aura_ud_asm\n"
);

/* exit 长跳（程序退出后恢复加载器执行点） */
__asm__(
    ".globl aura_prog_exit\n"
    ".type aura_prog_exit,@function\n"
    "aura_prog_exit:\n"
    "    call prog_ret_reload\n"          /* 阶段①: 从本任务 ctx 重载返回点(防并发覆盖跳错) */
    "    call prog_on_exit_cleanup\n"     /* 统一清理: 回收最内层窗 + 恢复内核 TLS(FS_BASE)，
                                             正常退出与异常隔离语义一致 */
    "    mov g_prog_ret_rsp(%rip), %rsp\n"
    "    mov g_prog_ret_rbp(%rip), %rbp\n"   /* 必须恢复帧指针, 否则 epilogue 以垃圾 rbp 恢复栈 → triple fault */
    "    mov g_prog_ret_rip(%rip), %rax\n"
    "    sti\n"                               /* 长跳抛弃了中断帧, iretq 本会恢复 IF=1;
                                                 不补 sti 则时钟中断永久关闭(光标停闪/顶栏时间停走) */
    "    jmp *%rax\n"
);

/* ==================== #UD → syscall 指令模拟 ====================
   glibc 用 `syscall`(0F 05), 而应用跑在 ring0 → 在 CPL0 触发 #UD, 在此解码后分发。
   帧: push r15→rax(栈顶 rax), 其后 RIP/CS/RFLAGS; ring0→ring0 无错误码 ⇒ RIP 槽 = rsp+120 = regs[15]。 */

/* 信号层的用户 RSP 读写钩子(文件作用域): handler 的 RSP 要指向我们构造的信号帧,
   而两个入口的"被中断用户 RSP"算法不同 —— 每次进 #UD 把 regs 指针记到 g_sig_regs, 钩子据此读写,
   信号层不必了解帧布局。布局: regs[0]=rax…regs[14]=r15, RIP@+120, CS@+128, RFLAGS@+136, 用户RSP@+144。 */
static uint64_t *g_sig_regs = 0;

/* sig_regs_for_dispatch 定义在下方，rt_sigreturn 分支在文件前段就要用 ——
   声明放在顶部前置声明区。regs[0]=rax … regs[14]=r15，RIP 槽 = regs+120。 */

static uint64_t *sig_regs_for_dispatch(void) {
    return g_sig_regs;
}

static void sig_get_user_rsp(uint64_t *regs, uint64_t *out) {
    if (out) *out = (uint64_t)regs + 144;
}
static void sig_set_user_rsp(uint64_t *regs, uint64_t v) {
    /* 写回"用户 RSP"所在槽(regs+144)。ring0→ring0 异常不压 RSP, 该槽本是 handler 栈的下一格;
       应用 RSP 在同步执行模型下固定已知, 恢复时以帧里保存值为准。 */
    *(uint64_t *)((char *)regs + 144) = v;
}

long aura_ud_dispatch(uint64_t *regs, uint64_t *rip_slot) {
    uint64_t rip = *rip_slot;
    g_sig_regs = regs;
    {   /* 注册钩子（幂等） */
        extern void sg_set_rsp_hooks(void (*g)(uint64_t *, uint64_t *),
                                     void (*s)(uint64_t *, uint64_t));
        static int hook_done = 0;
        if (!hook_done) { hook_done = 1; sg_set_rsp_hooks(sig_get_user_rsp, sig_set_user_rsp); }
    }



    /* syscall 指令入口(LSTAR 陷阱页): 硬件已存 rcx=返回地址、r11=RFLAGS;
       rax=号, rdi/rsi/rdx/r10/r8=参数; 且把 CS/SS 改成 STAR(=0), 返回时须恢复 CS=0x08。 */
    {
        extern void aura_syscall_tramp(void);
        if (rip == (uint64_t)(uintptr_t)aura_syscall_tramp) {
            long r = aura_syscall_dispatch((long)regs[0], (long)regs[5], (long)regs[4],
                                             (long)regs[3], (long)regs[9], (long)regs[7],
                                             (long)regs[8]);   /* a5 = r9 */
            *rip_slot = regs[2];                          /* 返回地址(rcx) */
            ((volatile uint64_t *)regs)[16] = 0x08;       /* CS 槽恢复 */
            ((volatile uint64_t *)regs)[17] = regs[10];   /* RFLAGS 槽=r11 */
            return r;                                     /* 返回值→rax */
        }
    }

    uint8_t *p = (uint8_t *)(uintptr_t)rip;
    if (p[0] == 0x0F && p[1] == 0x05) {          /* syscall 指令 */
        uint64_t num = regs[0];                   /* rax */
        /* Linux x86-64 ABI：rdi rsi rdx r10 r8 r9 —— 必须传满 6 个，
           否则像 sendto/recvfrom/futex 这类第 6 参数有意义的调用会拿到垃圾。 */
        uint64_t a0 = regs[5];                    /* rdi */
        uint64_t a1 = regs[4];                    /* rsi */
        uint64_t a2 = regs[3];                    /* rdx */
        uint64_t a3 = regs[9];                    /* r10 */
        uint64_t a4 = regs[7];                    /* r8  */
        uint64_t a5 = regs[8];                    /* r9  */
        *rip_slot = rip + 2;                      /* 跳过指令 */
        /* rt_sigreturn(15) 必须在分发【之前】拦截: 它要的是寄存器帧与 RIP 槽,
           而不是 6 个普通参数; 走通用分发拿不到这两样。返回后调用方照常写回 CPU。 */
        if (num == 15) {
            extern long sg_sigreturn(uint64_t *regs, uint64_t *rip_slot);
            return sg_sigreturn(regs, rip_slot);
        }
        long sret = aura_syscall_dispatch((long)num, (long)a0, (long)a1, (long)a2,
                                            (long)a3, (long)a4, (long)a5);
        /* 信号投递点, 选在 syscall 返回【之前】: handler 要改用户上下文(RIP/RSP),
         * 而这里是唯一"能改 regs 与 rip_slot、且调用方随后会写回 CPU"的位置
         * (同 Linux 返回用户态前检查 TIF_SIGPENDING)。用户 RSP = regs+120+24 = regs+144。 */
        {
            extern long sg_deliver_pending(uint64_t *regs, uint64_t *rip_slot, uint64_t user_rsp);
            uint64_t ursp = (uint64_t)regs + 120 + 24;
            sg_deliver_pending(regs, rip_slot, ursp);
        }
        return sret;
    }
    /* 真正的 user RSP。CPU push 24B(ring0→ring0 无错误码), handler push 15 个寄存器(120B),
       rax 槽 = handler 入口 RSP - 120 ⇒ #GP 时 RSP = rslot + 120 + 24 = rslot + 144。 */
    uint64_t *rslot = (uint64_t*)regs;            /* rax 槽 */
    uint64_t user_rsp = (uint64_t)rslot + 120 + 24;
    uint8_t *ustack = (uint8_t*)user_rsp;
    /* 应用异常默认静默(仅由调用者报"命令未找到"), sys_trace_ctl(2) 打开诊断。
       内核自身异常必须全量 dump: 原逻辑在 g_elf_depth>0 时把内核崩溃也静默跳过,
       直接走"应用隔离"长跳 → 带病继续 → 二次异常 → #DF → triple fault(现场全丢)。 */
    extern char _text_end[];
    bool rip_in_kernel = (rip >= 0x100000UL) && (rip < (uint64_t)(uintptr_t)_text_end);
    /* 判据统一: 应用执行期间(g_elf_depth>0)的异常, 无论 RIP 落在哪, 一律按"应用隔离"处理
       (长跳终止应用、系统继续)。原要求"RIP 不在内核区"才隔离 —— 但应用段下限仅 4MB,
       可落进内核区地址(实测崩溃包基址≈0x1800000), 于是"应用跳进内核地址"被误判为内核异常
       → cli;hlt 停机(即 [KERNEL-PANIC] RIP=1115d4 那次)。 */
    /* 里程碑C 诊断: cmdline 加 appexc=1 时, 应用异常在隔离前先打印精简现场(RIP/操作码/通用寄存器),
       默认静默。动态链接程序(ld.so/glibc)启动早期的 #GP 走隔离路径、现场全丢, 故需要它;
       不含针对 busybox 的硬编码探针地址(对 ld.so/hello 未映射, 读之二次 #PF)。 */
    if (g_elf_depth > 0) {
        if (cmdline_has(g_boot_cmdline, "appexc=1")) {
            printk("[APPEXC] #GP/#UD RIP=%016lx op=%02x %02x %02x %02x %02x %02x %02x user_rsp=%016lx\n",
                   (unsigned long)rip, p[0], p[1], p[2], p[3], p[4], p[5], p[6],
                   (unsigned long)user_rsp);
            printk("[APPEXC] rax=%016lx rbx=%016lx rcx=%016lx rdx=%016lx\n",
                   (unsigned long)regs[0], (unsigned long)regs[1], (unsigned long)regs[2], (unsigned long)regs[3]);
            printk("[APPEXC] rsi=%016lx rdi=%016lx rbp=%016lx rsp=%016lx\n",
                   (unsigned long)regs[4], (unsigned long)regs[5], (unsigned long)regs[6], (unsigned long)user_rsp);
            printk("[APPEXC] r8 =%016lx r9 =%016lx r10=%016lx r11=%016lx\n",
                   (unsigned long)regs[7], (unsigned long)regs[8], (unsigned long)regs[9], (unsigned long)regs[10]);
            printk("[APPEXC] r12=%016lx r13=%016lx r14=%016lx r15=%016lx\n",
                   (unsigned long)regs[11], (unsigned long)regs[12], (unsigned long)regs[13], (unsigned long)regs[14]);
            dump_syscall_trace();
        }
        goto ud_reported;
    }
    {
    /* 消除双真值: 原用硬编码 0x1400000 作内核区上界, 与 rip_in_kernel(_text_end) 构成两处真值
       (同一地址一处判"内核"、另一处判"OTHER", 内核镜像早已超过 0x1400000); 现统一复用 rip_in_kernel。 */
    const char *zone = rip_in_kernel ? "KERNEL" :
                       ((rip >= 0x400000 && rip < 0x500000) ? "USER" : "OTHER");
    printk("[ELF] K42: 非syscall #GP/#UD RIP=%016lx ZONE=%s\n",
           (unsigned long)rip, zone);
    /* 打印故障任务身份: g_app_name 按 sched_current_tid() 取本任务槽位,
       显示的即崩溃任务的顶层/本层应用名, 而非被并发应用覆盖掉的全局值。 */
    printk("[ELF]   故障任务: tid=%u 深度=%d 顶层=%s 本层=%s\n",
           (unsigned)sched_current_tid(), g_elf_depth,
           (g_elf_depth > 0 && g_app_name[0][0]) ? g_app_name[0] : "-",
           (g_elf_depth > 0 && g_elf_depth <= PROG_DEPTH_MAX) ? g_app_name[g_elf_depth-1] : "-");
    printk("[ELF]   op bytes: %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x\n",
           p[0], p[1], p[2], p[3], p[4], p[5], p[6], p[7],
           p[8], p[9], p[10], p[11], p[12], p[13], p[14], p[15]);
    printk("[ELF]   user_rsp=%016lx 栈顶16B: %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x\n",
           (unsigned long)user_rsp,
           ustack[0], ustack[1], ustack[2], ustack[3], ustack[4], ustack[5], ustack[6], ustack[7],
           ustack[8], ustack[9], ustack[10], ustack[11], ustack[12], ustack[13], ustack[14], ustack[15]);
    printk("[ELF]   rax=%016lx rbx=%016lx rcx=%016lx rdx=%016lx\n",
           (unsigned long)regs[0], (unsigned long)regs[1], (unsigned long)regs[2], (unsigned long)regs[3]);
    printk("[ELF]   rsi=%016lx rdi=%016lx rbp=%016lx r15=%016lx\n",
           (unsigned long)regs[4], (unsigned long)regs[5], (unsigned long)regs[6],
           (unsigned long)regs[14]);
    printk("[ELF]   r8 =%016lx r9 =%016lx r10=%016lx r11=%016lx r12=%016lx r13=%016lx r14=%016lx\n",
           (unsigned long)regs[7], (unsigned long)regs[8], (unsigned long)regs[9],
           (unsigned long)regs[10], (unsigned long)regs[11], (unsigned long)regs[12],
           (unsigned long)regs[13]);
    printk("[K67] 入口sp=%016lx 崩溃rsp=%016lx (差=%ld)\n",
           (unsigned long)g_app_entry_sp, (unsigned long)user_rsp,
           (long)((int64_t)user_rsp - (int64_t)g_app_entry_sp));
    printk("[K67] MSR_FS_BASE=%016lx (TLS 基址, 应指向 TCB/堆区)\n",
           (unsigned long)sy_rdmsr(0xC0000100u));
    {
        volatile uint64_t *ur = (volatile uint64_t *)(uintptr_t)user_rsp;
        printk("[K67] 崩溃栈 6x8B: %016lx %016lx %016lx %016lx %016lx %016lx\n",
               (unsigned long)ur[0], (unsigned long)ur[1], (unsigned long)ur[2],
               (unsigned long)ur[3], (unsigned long)ur[4], (unsigned long)ur[5]);
    }

    /* dump 崩溃前应用(depth>0)自己发的 syscall(从最新往回, 最多 16 条) */
    dump_syscall_trace();

    }   /* 诊断段(静默门)结束 */

ud_reported:
    /* 内核区异常 = 内核自身崩溃: 打印现场后【停机保留现场】。原两条路都丢现场:
         · g_elf_depth>0: 长跳回加载器(状态已破坏 → 二次异常 → triple fault)
         · g_elf_depth==0: return -1 → iretq 回崩溃指令 → 反复异常 → triple fault
       停机后 VBox 不报 Guru, 串口日志保留 RIP/寄存器/栈现场, 可用 objdump -d 精确定位。 */
    /* 停机判据必须【同时】要求"无应用上下文": 应用段可落进内核地址区(实测崩溃包基址≈0x1800000),
       只判 rip_in_kernel 会把"应用跳进内核地址"也停机, 完全抵消上游的隔离修复(一边说隔离、一边停机)。
       现在: 只有 g_elf_depth==0(内核自身异常)才停机; 有应用在跑则继续走下面的应用隔离。 */
    if (rip_in_kernel && g_elf_depth == 0) {
        printk("[KERNEL-PANIC] 内核自身异常 RIP=%016lx rsp=%016lx —— 停机保留现场\n",
               (unsigned long)rip, (unsigned long)user_rsp);
        printk("[KERNEL-PANIC] 请用 objdump 反汇编 RIP 定位崩溃函数(上方 K42/寄存器 dump 为现场)\n");
        /* 栈回溯 v2: 内核以 -O1 编译(-fomit-frame-pointer), rbp 无帧链, 按 rbp 上溯拿到的是
           随机数据(实测 ret=5e00015e00025e)。改为栈扫描: 逐槽打印, 落在内核 .text 的值即候选返回地址。 */
        {
            volatile uint64_t *sp = (volatile uint64_t *)(unsigned long)user_rsp;
            for (int k = 0; k < 40; k++) {
                uint64_t v = sp[k];
                const char *tag = ((v >= 0x1000000UL) && (v < 0x1040000UL))
                                  ? " <== 内核代码(候选返回地址)" : "";
                printk("[K42-BT] sp+%02d = %016lx%s\n", k * 8, (unsigned long)v, tag);
            }
        }
        for (;;) { __asm__ __volatile__("cli; hlt"); }
    }
    /* 应用隔离: 异常发生在 .aua 执行期间(g_elf_depth>0)时不 hlt 拖垮系统 —— 打印诊断后长跳回加载器
       (等价 exit), 由 elf_run_buffer 统一清理并返回 -2, 调用者(终端/桌面)继续运行。 */
    if (g_elf_depth > 0) {
        g_app_crashed = 1;
        loader_buf_release();        /* 长跳前释放在途缓冲，否则每崩溃泄漏一份应用镜像 */
        aura_prog_exit();          /* 长跳回加载器 1: 标签, 不返回 */
    }
    return -1;   /* 非 syscall 的 #UD/#GP 且无应用上下文(内核自身异常) */
}

__asm__(
    ".globl aura_ud_asm\n"
    ".type aura_ud_asm,@function\n"
    "aura_ud_asm:\n"
    "    push %r15\n"
    "    push %r14\n"
    "    push %r13\n"
    "    push %r12\n"
    "    push %r11\n"
    "    push %r10\n"
    "    push %r9\n"
    "    push %r8\n"
    "    push %rbp\n"
    "    push %rdi\n"
    "    push %rsi\n"
    "    push %rdx\n"
    "    push %rcx\n"
    "    push %rbx\n"
    "    push %rax\n"
    "    mov %rsp, %rdi\n"          /* regs (rax..r15, 共15个, 120B) */
    /* CPU 异常压帧顺序 RFLAGS→CS→RIP(RIP 最后压=栈顶); 15 个寄存器(120B)之后 RIP=120, CS=128, RFLAGS=136。
       原 lea 136 读到的是 RFLAGS(0x246|RF 位), 被当作"跳飞 RIP" —— 历史所有"非 syscall 异常"报告均为假值。 */
    "    lea 120(%rsp), %rsi\n"     /* &RIP 槽 (ring0->ring0 无错误码) */
    "    call aura_ud_dispatch\n"
    "    cmp $-1, %rax\n"
    "    je 1f\n"
    "    mov %rax, 0(%rsp)\n"       /* rax = syscall 结果 */
    "    pop %rax\n"
    "    pop %rbx\n"
    "    pop %rcx\n"
    "    pop %rdx\n"
    "    pop %rsi\n"
    "    pop %rdi\n"
    "    pop %rbp\n"
    "    pop %r8\n"
    "    pop %r9\n"
    "    pop %r10\n"
    "    pop %r11\n"
    "    pop %r12\n"
    "    pop %r13\n"
    "    pop %r14\n"
    "    pop %r15\n"
    "    iretq\n"
    "1:\n"
    "    pop %rax\n"
    "    pop %rbx\n"
    "    pop %rcx\n"
    "    pop %rdx\n"
    "    pop %rsi\n"
    "    pop %rdi\n"
    "    pop %rbp\n"
    "    pop %r8\n"
    "    pop %r9\n"
    "    pop %r10\n"
    "    pop %r11\n"
    "    pop %r12\n"
    "    pop %r13\n"
    "    pop %r14\n"
    "    pop %r15\n"
    "    mov $0xBAD0, %eax\n"       /* 标记：未识别的 #UD */
    "    hlt\n"
    "    jmp 1b\n"
);

/* syscall 指令陷阱页 —— LSTAR 指向此处。
   背景: EFER.SCE=1 后应用(glibc)的 syscall 在 CPL0 不触发 #UD/#GP, 而是直接跳 IA32_LSTAR;
   原 LSTAR=0 → CPU 在地址 0 执行 IVT 残留数据, 到 0x3 处遇非法指令才 #UD(busybox 全部"跳飞"的真因)。
   修法: LSTAR=本陷阱页(ud2) → #UD 进 aura_ud_dispatch, 特判转 syscall 分发。 */
__asm__(
    ".globl aura_syscall_tramp\n"
    ".type aura_syscall_tramp,@function\n"
    "aura_syscall_tramp:\n"
    "    ud2\n"
    ".size aura_syscall_tramp, .-aura_syscall_tramp\n"
);

/* 初始化 IA32_LSTAR(0xC0000082) = syscall 陷阱页, 幂等, 加载应用前调用。
   MSR 号必须查手册: 0xC0000080=EFER / 81=STAR / 82=LSTAR —— 相邻只差 2, 凭记忆几乎必错
   (曾误改成 0x80 写 EFER, 启动直接 [KERNEL-PANIC])。wrmsr 不报失败, 回读校验是唯一发现手段。 */

void aura_lstar_init(void) {
    /* LSTAR 指向真入口(不是 ud2 陷阱页): ring3 的 syscall 不会触发异常,
       必须由本入口完成切栈/分发/iretq。ring0 的 syscall 也走这里(入口内分流),
       故 #UD 陷阱页只在 LSTAR 被外部覆盖时才有意义, 保留符号不动。 */
    extern void aura_syscall_entry(void);
    uint64_t tramp = (uint64_t)(uintptr_t)aura_syscall_entry;
    if (!g_sys_kstack_top) {
        extern uint64_t ring3_kstack_top(void);
        g_sys_kstack_top = ring3_kstack_top();
    }
    sy_wrmsr(0xC0000082u, tramp);                       /* IA32_LSTAR = 0xC0000082 */

    /* 回读校验: 不报告失败, MSR 写错或被覆盖都毫无痕迹 —— 回读是唯一发现手段。仅在不一致时报告。 */
    uint64_t rb = sy_rdmsr(0xC0000082u);
    if (rb != tramp)
        printk("[LSTAR] !! 写入失败: 期望 %lx 实读 %lx\n",
               (unsigned long)tramp, (unsigned long)rb);

    /* EFER.SCE(bit0) 必须为 1，否则 syscall 指令不走 LSTAR 跳转。
       同样只在异常时报告。 */
    if (!(sy_rdmsr(0xC0000080u) & 1u))
        printk("[LSTAR] !! EFER.SCE=0: syscall 不会按 LSTAR 跳转\n");
}

/* ==================== ELF 加载 ==================== */

/* g_aura_verbose —— ABI 兼容桩, 【不是探针开关】。
   已发布的 cm/Aura终端tty.aua 链接期引用了它; 删导出符号 = 单方面撕毁 ABI(编译期无提示,
   只在运行时表现为"重定位失败" → 终端每 ~12s 重载一次)。导出表契约: 只增不减。 */
int g_aura_verbose = 0;

/* 动态基址分配结果属装载期诊断, 每次执行应用都会刷一行到帧缓冲控制台
   (表现为"终端里凭空多出一行 [INFO] [ELF] 动态基址 …")。默认关闭; 排查基址/镜像窗时置 1。 */
int g_elf_base_verbose = 0;

/* 整文件读入堆(内存 FS)。上限 64MB: 超过即【明确拒绝】, 不静默截断。
   kmalloc 已统一清零(见 运行库桩.c ), 故不再重复 memset 整块缓冲。 */
#define ELF_READ_MAX   (64u << 20)
static uint8_t *elf_read_all(const char *path, uint32_t *out_size) {
    int fd = sys_open(path, 0, 0);
    if (fd < 0) { printk("[ELF] 读取失败: 无法打开: %s\n", path); return NULL; }
    uint32_t cap = 512 * 1024;
    long fsz = -1;                                  /* 已知文件大小；-1 = 未知 */
    {
        fsz = (long)sys_lseek(fd, 0, 2 /*SEEK_END*/);
        if (fsz > 0) {
            if ((uint64_t)fsz > (uint64_t)ELF_READ_MAX) {
                printk("[ELF] 读取失败: 文件过大(%ld > %u): %s\n",
                       fsz, (unsigned)ELF_READ_MAX, path);
                sys_close(fd);
                return NULL;
            }
            cap = (uint32_t)fsz;
        }
        sys_lseek(fd, 0, 0 /*SEEK_SET*/);      /* 空文件/lseek 不支持时仍从 0 读 */
    }
    uint8_t *buf = (uint8_t *)kmalloc(cap, GFP_KERNEL);
    if (!buf) {
        printk("[ELF] 读取失败: 缓冲分配失败(%u 字节): %s\n", (unsigned)cap, path);
        sys_close(fd);
        return NULL;
    }
    uint32_t off = 0;
    for (;;) {
        if (off == cap) {
            /* 已知大小且已读满：正好读完，直接收尾（否则恰为上限的文件会被误拒、正常文件会多扩容一次） */
            if (fsz >= 0 && (uint64_t)fsz == (uint64_t)off) break;
            if (cap >= ELF_READ_MAX) {
                printk("[ELF] 读取失败: 超过读取上限(%u 字节): %s\n",
                       (unsigned)ELF_READ_MAX, path);
                kfree(buf); sys_close(fd); return NULL;
            }
            uint32_t ncap = cap * 2;           /* cap <= 64MB, 不会回绕 */
            if (ncap > ELF_READ_MAX) ncap = ELF_READ_MAX;
            uint8_t *nb = (uint8_t *)kmalloc(ncap, GFP_KERNEL);
            if (!nb) {
                printk("[ELF] 读取失败: 扩容分配失败(%u 字节): %s\n",
                       (unsigned)ncap, path);
                kfree(buf); sys_close(fd); return NULL;
            }
            memcpy(nb, buf, off);
            kfree(buf);
            buf = nb;
            cap = ncap;
        }
        ssize_t n = sys_read(fd, buf + off, cap - off);
        if (n < 0) {
            printk("[ELF] 读取失败: 读取错误(fd=%d off=%u): %s\n",
                   fd, (unsigned)off, path);
            kfree(buf); sys_close(fd); return NULL;
        }
        if (n == 0) break;                                    /* EOF */
        if (n > (ssize_t)(cap - off)) n = (ssize_t)(cap - off);  /* 契约外超量: 截到本轮上限 */
        off += (uint32_t)n;
    }
    sys_close(fd);
    { extern int g_boot_verbose;   /* 默认 0：装载细节只在 bootlog=1 时打印 */
      if (g_boot_verbose && cap >= 300000u)
          printk("[ELF] 读入 %s bytes=%u magic=%02x%02x%02x%02x\n", path, (unsigned)off,
                 buf[0], buf[1], buf[2], buf[3]); }
    *out_size = off;
    return buf;
}

/* 前向声明: 加载后重定位未定义符号到内核导出表 */
static bool elf_relocate(const uint8_t *d, uint32_t size, uint64_t lbase);

/* ==================== 应用段可装载性判据 ====================
   目的: 让按 Linux 常规方式链接的 ELF(默认 p_vaddr=0x400000) 也能装入, 同时保持"绝不覆写内核"。
   ① 低地址区 [1MB,14MB): 实测无内核内容(BOOT 段只占 1MB~1MB+4KB);
   ② 传统区 [PROG_APP_LO, PROG_APP_HI); 两区都排除与引导数据段/内核实占的重叠。
   注意: 精确边界检查, 比原粗粒度常量更严 —— 不是放松安全性。 */
#define LOW_LOAD_LO   0x00100000UL   /* 1MB：BIOS/IVT/引导残留之上 */
#define LOW_LOAD_HI   0x00E00000UL   /* 14MB：内核 .text 物理起点(16MB)之下的安全余量 */
#define BOOT_DATA_HI  0x00110000UL   /* 引导数据段物理终点 ~1MB+64KB */

static bool seg_range_is_loadable(uint64_t vaddr, uint64_t memsz) {
    uint64_t end;
    if (memsz > UINT64_MAX - vaddr) return false;      /* 回绕保护 */
    end = vaddr + memsz;

    /* 与引导数据段重叠 -> 拒绝（那段是启动时 multiboot2 信息等，仍在用） */
    if (vaddr < BOOT_DATA_HI && end > 0x00100000UL) return false;

    /* 与内核【实占内存】重叠 → 拒绝。原是两个硬编码常量(KERNEL_PHYS_HI=0x1829000), 注释声称
       = __mb2_stage 起点, 实测 __mb2_stage=0x01853000 —— 低估 168KB, 内核每长一点就继续拉大。
       本判据是"绝不覆写内核"的【唯一实现】: 落在 [0x01829000,0x01853000) 的段会被接受并写进内核 .bss 尾部。
       故改为直接引用链接器符号, 让边界由【链接期】决定, 永不漂移。 */
    {
        /* __mb2_stage 起点 = 内核【实占】终点。不能用 _kernel_end: 暂存区本就是给应用用的
           (传统应用区间正取自这段), 算进"内核"会让应用被误判拒载。 */
        extern char __mb2_stage[];
        uint64_t kphys_hi = (uint64_t)(uintptr_t)__mb2_stage;
        /* 高半区符号(内核 .bss 在高半区) → 转物理; 低半区地址原样保留。
           不能直接 aura_virt_to_phys(v): 它对非高半区返回 0, 会把 kphys_hi 清成 0 ⇒ 区间判据恒真。
           偏移量统一走 AURA_HIGHHALF_OFFSET, 不再手写副本(偏移一变, 副本会静默错且无编译信号)。 */
        if (kphys_hi >= AURA_HIGHHALF_OFFSET)
            kphys_hi = aura_virt_to_phys((const void *)(uintptr_t)kphys_hi);
        const uint64_t KERNEL_PHYS_LO = 0x01000000ULL;   /* 16MB：.text 物理起点 */
        if (vaddr < kphys_hi && end > KERNEL_PHYS_LO) return false;
    }

    if (vaddr >= LOW_LOAD_LO && end <= LOW_LOAD_HI) return true;         /* ① 低地址区 */
    if (vaddr >= PROG_APP_LO  && end <= PROG_APP_HI)  return true;       /* ② 传统区[24,80MB) */
    return false;
}

/* 单地址版本：重定位目标只校验【地址本身】落在可装载区间(写入宽度由 rtype 决定, 已单独校验);
   与 seg_range_is_loadable 共用同一组区间常量, 避免"两把尺"。 */
static bool addr_is_loadable(uint64_t addr) {
    extern char __mb2_stage[];
    uint64_t kphys_hi = (uint64_t)(uintptr_t)__mb2_stage;
    /* 统一换算，见 seg_range_is_loadable 处的说明（低半区原样保留） */
    if (kphys_hi >= AURA_HIGHHALF_OFFSET)
        kphys_hi = aura_virt_to_phys((const void *)(uintptr_t)kphys_hi);
    if (addr >= 0x01000000ULL && addr < kphys_hi) return false;     /* 内核实占区 */
    if (addr >= LOW_LOAD_LO && addr < LOW_LOAD_HI) return true;
    if (addr >= PROG_APP_LO && addr < PROG_APP_HI) return true;
    return false;
}

/* 校验并加载 ELF，返回入口地址（0=失败）。段按 p_vaddr 直接写内存（恒等映射）。 */
/* ==================== 标准 Linux ELF(动态链接)装载支持 ====================
   .aua = ET_EXEC + 绝对地址 + 未定义符号由内核导出表解析; Linux 二进制 = ET_DYN(PIE) + PT_INTERP + 由 ld.so 解析。
   路径: 允许 ET_DYN → 载入解释器 → AT_BASE=其基址, 入口改为解释器入口 → 跳过 elf_relocate
   (ld.so 自己会做相对重定位, 内核再做一遍会翻倍)。
   解释器/库缺失时【明确拒绝】, 不静默回退到直接跳主程序入口; 仍跑 ring0, glibc 一致性检查可能不过。 */

/* p_type 常量：PT_LOAD=1（见上），此处补齐解释器所需的 PT_INTERP=3 */
#define PT_INTERP 3

/* 自检要用到定义在文件后段的 elf_run_argv（先声明，避免隐式声明） */
int elf_run_argv(const char *path, int argc, const char **argv);

/* 找 PT_INTERP 段，把其中的解释器路径拷进 out（强制 NUL 结尾）。
 * 返回 1=找到并已拷贝，0=该 ELF 无 PT_INTERP（静态链接），-1=格式非法。
 * 边界判据一律用减法形式（不变式 X3：加法形式可回绕）。 */
static int elf_find_interp(const uint8_t *d, uint32_t size, char *out, int cap) {
    if (cap < 2) return -1;
    out[0] = '\0';
    if (size < sizeof(Elf64_Ehdr)) {
        printk("[ELF][DIAG] interp: 文件过小 size=%u\n", (unsigned)size);
        return -1;
    }
    const Elf64_Ehdr *eh = (const Elf64_Ehdr *)d;
    if (eh->e_magic != 0x464C457F || eh->e_class != 2 || eh->e_data != 1) {
        printk("[ELF][DIAG] interp: 非ELF64LE magic=%x class=%u data=%u size=%u\n",
               (unsigned)eh->e_magic, (unsigned)eh->e_class, (unsigned)eh->e_data,
               (unsigned)size);
        return -1;
    }
    if (eh->e_phentsize < sizeof(Elf64_Phdr) || eh->e_phnum == 0) {
        printk("[ELF][DIAG] interp: 程序头无效 phentsize=%u phnum=%u\n",
               (unsigned)eh->e_phentsize, (unsigned)eh->e_phnum);
        return -1;
    }
    if (eh->e_phoff > size) {
        printk("[ELF][DIAG] interp: phoff 越界 phoff=%lx size=%u\n",
               (unsigned long)eh->e_phoff, (unsigned)size);
        return -1;
    }
    if ((uint64_t)eh->e_phnum * eh->e_phentsize > size - eh->e_phoff) {
        printk("[ELF][DIAG] interp: phdr 表越过文件末尾 phnum=%u phentsize=%u phoff=%lx size=%u\n",
               (unsigned)eh->e_phnum, (unsigned)eh->e_phentsize,
               (unsigned long)eh->e_phoff, (unsigned)size);
        return -1;
    }

    for (int i = 0; i < eh->e_phnum; i++) {
        const Elf64_Phdr *ph = (const Elf64_Phdr *)(d + eh->e_phoff +
                                                   (uint64_t)i * eh->e_phentsize);
        if (ph->p_type != PT_INTERP) continue;
        if (ph->p_offset > size || ph->p_filesz > size - ph->p_offset) {
            printk("[ELF] PT_INTERP 段数据越界 (off=%lx filesz=%lx)\n",
                   (unsigned long)ph->p_offset, (unsigned long)ph->p_filesz);
            return -1;
        }
        /* p_filesz 含结尾 NUL 的长度上限; 拷贝后再补一个 NUL 双保险,
           防畸形 ELF 用满 filesz 而不带终止符。
           超长路径必须显式拒绝：截断后报"解释器缺失"会把真实原因藏起来。 */
        uint64_t n = ph->p_filesz;
        if (n > (uint64_t)(cap - 1)) {
            printk("[ELF] PT_INTERP 路径过长(%lu > %d) → 拒绝\n",
                   (unsigned long)n, cap - 1);
            return -1;
        }
        memcpy(out, d + ph->p_offset, (size_t)n);
        out[n] = '\0';
        printk("[ELF] PT_INTERP = %s\n", out);
        return 1;
    }
    return 0;
}

/* 全部 PT_LOAD 覆盖区间的结束地址（向上 2MB 对齐）：解释器基址的天然候选 ——
   它必然高过主程序所有段, 天然不重叠, 不需要"扫描空闲区"这类容易出错的逻辑。 */
static uint64_t elf_span_end(const uint8_t *d, uint32_t size) {
    if (size < sizeof(Elf64_Ehdr)) return 0;
    const Elf64_Ehdr *eh = (const Elf64_Ehdr *)d;
    if (eh->e_phentsize < sizeof(Elf64_Phdr) || eh->e_phnum == 0) return 0;
    if (eh->e_phoff > size) return 0;
    if ((uint64_t)eh->e_phnum * eh->e_phentsize > size - eh->e_phoff) return 0;
    uint64_t hi = 0;
    for (int i = 0; i < eh->e_phnum; i++) {
        const Elf64_Phdr *ph = (const Elf64_Phdr *)(d + eh->e_phoff +
                                                   (uint64_t)i * eh->e_phentsize);
        if (ph->p_type != 1) continue;
        if (ph->p_memsz > UINT64_MAX - ph->p_vaddr) continue;   /* 溢出则不参与 */
        uint64_t e = ph->p_vaddr + ph->p_memsz;
        if (e > hi) hi = e;
    }
    /* 2MB 向上对齐：解释器的可执行段需要按页映射，且与应用段页对齐一致 */
    if (hi > UINT64_MAX - 0x1FFFFFULL) return 0;    /* 对齐加法回绕 → 交由调用方拒绝 */
    return (hi + 0x1FFFFFUL) & ~0x1FFFFFUL;
}

/* 段表/重定位表容量：合法 ELF 可达十几段，旧上限 12/16 会把段静默丢出 keep 或重定位判据 */
#define ELF_SEG_MAX 32

/* 统计 PT_LOAD 段数(判据与装载循环一致); 调用方须已校验程序头表 */
static int elf_count_load(const uint8_t *d, uint32_t size) {
    const Elf64_Ehdr *eh = (const Elf64_Ehdr *)d;
    int n = 0;
    for (int i = 0; i < eh->e_phnum; i++) {
        const Elf64_Phdr *ph = (const Elf64_Phdr *)(d + eh->e_phoff +
                                                   (uint64_t)i * eh->e_phentsize);
        if (ph->p_type != 1 || ph->p_memsz == 0) continue;
        if (ph->p_memsz > UINT64_MAX - ph->p_vaddr) continue;
        n++;
    }
    (void)size;
    return n;
}

/* 把 ET_DYN 映像的 PT_LOAD 段映射到 [abs_base, abs_base+span):
   只做"段拷贝 + bss 清零", 【不做任何重定位】(理由见上方动态链接装载支持)。
   目标必须完整落在本次分配窗 [win_lo,win_hi) 内 —— 只判"在应用区"挡不住越窗外写。
   返回 0 成功, -1 失败(已打印诊断)。 */
static int elf_map_dyn(const uint8_t *d, uint32_t size, uint64_t abs_base,
                       uint64_t win_lo, uint64_t win_hi) {
    const Elf64_Ehdr *eh = (const Elf64_Ehdr *)d;
    for (int i = 0; i < eh->e_phnum; i++) {
        const Elf64_Phdr *ph = (const Elf64_Phdr *)(d + eh->e_phoff +
                                                   (uint64_t)i * eh->e_phentsize);
        if (ph->p_type != 1) continue;
        if (ph->p_memsz == 0) continue;
        if (ph->p_memsz > UINT64_MAX - ph->p_vaddr) {
            printk("[ELF] 解释器段大小回绕 vaddr=%lx memsz=%lx -> 拒绝\n",
                   (unsigned long)ph->p_vaddr, (unsigned long)ph->p_memsz);
            return -1;
        }
        if (ph->p_filesz > ph->p_memsz) {
            printk("[ELF] 解释器段 filesz>memsz vaddr=%lx -> 拒绝\n",
                   (unsigned long)ph->p_vaddr);
            return -1;
        }
        if (ph->p_filesz > UINT64_MAX - ph->p_offset) {
            printk("[ELF] 解释器段偏移回绕 off=%lx filesz=%lx -> 拒绝\n",
                   (unsigned long)ph->p_offset, (unsigned long)ph->p_filesz);
            return -1;
        }
        if (ph->p_offset > size || ph->p_filesz > size - ph->p_offset) {
            printk("[ELF] 解释器段数据越界 off=%lx filesz=%lx size=%lx\n",
                   (unsigned long)ph->p_offset, (unsigned long)ph->p_filesz,
                   (unsigned long)size);
            return -1;
        }
        /* abs_base + p_vaddr 同样可能回绕(与主程序段同一类畸形输入) */
        if (ph->p_vaddr > UINT64_MAX - abs_base) {
            printk("[ELF] 解释器段基址溢出 vaddr=%lx base=%lx → 拒绝\n",
                   (unsigned long)ph->p_vaddr, (unsigned long)abs_base);
            return -1;
        }
        uint64_t dst = abs_base + ph->p_vaddr;
        if (!seg_range_is_loadable(dst, ph->p_memsz)) {
            printk("[ELF] 解释器段非法区间 (dst=%lx memsz=%lx) -> 拒绝\n",
                   (unsigned long)dst, (unsigned long)ph->p_memsz);
            return -1;
        }
        /* 窗内校验：段可跨 2MB 块但不能越出本窗（越出就会写进邻居应用/内核） */
        if (dst < win_lo || dst >= win_hi || ph->p_memsz > win_hi - dst) {
            printk("[ELF] 解释器段越出窗 [%lx,%lx): dst=%lx memsz=%lx -> 拒绝\n",
                   (unsigned long)win_lo, (unsigned long)win_hi,
                   (unsigned long)dst, (unsigned long)ph->p_memsz);
            return -1;
        }
        memcpy((void *)(uintptr_t)dst, d + ph->p_offset, (size_t)ph->p_filesz);
        if (ph->p_memsz > ph->p_filesz)
            memset((void *)(uintptr_t)(dst + ph->p_filesz), 0,
                   (size_t)(ph->p_memsz - ph->p_filesz));
    }
    return 0;
}

/* 从 VFS 载入动态链接器(ld.so)。
 * interp_path: PT_INTERP 路径; attempt: 换址重试轮次(与主程序同源, 避免又压回同一冲突区)
 * out_base/out_entry: 解释器实际基址与入口; out_lo/out_hi: 独占窗(调用方负责归还)
 * 返回 0 成功; ELF_RC_ADDR = 地址无位(换址重试); -1 = 格式/读取问题。 */
static int elf_load_interp(const char *interp_path, uint32_t attempt,
                           uint64_t *out_base, uint64_t *out_entry,
                           uint64_t *out_lo, uint64_t *out_hi) {
    uint32_t isize = 0;
    uint8_t *id = elf_read_all(interp_path, &isize);
    if (!id) {
        printk("[ELF] 解释器缺失: %s\n", interp_path);
        printk("[ELF]   → 动态链接需要 ld.so 与 libc.so.6 已存在于 VFS"
               "（当前由 ISO 预置提供）。\n");
        printk("[ELF]   → 内核尚无 mount/chroot/procfs，无法从块设备构造 rootfs。\n");
        return -1;
    }
    if (isize < sizeof(Elf64_Ehdr) ||
        ((const Elf64_Ehdr *)id)->e_magic != 0x464C457F ||
        ((const Elf64_Ehdr *)id)->e_class != 2 ||
        ((const Elf64_Ehdr *)id)->e_data != 1 ||
        ((const Elf64_Ehdr *)id)->e_machine != 0x3E) {
        printk("[ELF] 解释器不是 x86-64 ELF64: %s\n", interp_path);
        kfree(id);
        return -1;
    }
    const Elf64_Ehdr *ie = (const Elf64_Ehdr *)id;
    /* 解释器必须是位置无关映像（ET_DYN/ET_EXEC 均可，ET_EXEC 偏移为 0） */
    if (ie->e_type != 3 && ie->e_type != 2) {
        printk("[ELF] 解释器类型异常 e_type=%u: %s\n", ie->e_type, interp_path);
        kfree(id);
        return -1;
    }
    if (ie->e_phentsize < sizeof(Elf64_Phdr) || ie->e_phnum == 0 ||
        ie->e_phoff > isize ||
        (uint64_t)ie->e_phnum * ie->e_phentsize > isize - ie->e_phoff) {
        printk("[ELF] 解释器程序头无效: %s\n", interp_path);
        kfree(id);
        return -1;
    }
    /* 解释器本身也是可执行镜像, 必须走同一个地址窗分配器: 旧实现"贴着主程序末尾直接写",
       越过窗口尾就压进邻居应用/内核(一条真实的互相踩踏来源)。现在独占一个窗, 且登记进 keep。 */
    uint64_t span = elf_span_end(id, isize);
    if (span == 0) {
        /* 算不出跨度却确实有可装载段 = 段地址畸形；不能退化成 2MB，否则段会写到窗外 */
        if (elf_count_load(id, isize) > 0) {
            printk("[ELF] 解释器段跨度非法(溢出/畸形) -> 拒绝: %s\n", interp_path);
            kfree(id);
            return -1;
        }
        span = 0x00200000UL;              /* 无 PT_LOAD 视作最小 2MB */
    }
    if (span > UINT64_MAX - 0x200000UL) {
        printk("[ELF] 解释器跨度回绕 span=%lx -> 拒绝\n", (unsigned long)span);
        kfree(id);
        return -1;
    }
    uint64_t lo = 0, hi = 0;
    if (mm_dyn_alloc_attempt(span + 0x200000UL, 3 /*镜像*/, sched_current_tid(),
                             attempt, &lo, &hi) != 0) {
        printk("[ELF] 解释器窗无位 span=%lx attempt=%u -> 换址重试\n",
               (unsigned long)span, attempt);
        kfree(id);
        return ELF_RC_ADDR;
    }
    uint64_t base = (lo + 0x1FFFFFUL) & ~0x1FFFFFUL;
    if (base < lo || span > hi - base) {
        printk("[ELF] 解释器窗内无法对齐 base=%lx span=%lx -> 换址重试\n",
               (unsigned long)base, (unsigned long)span);
        mm_dyn_free(lo);
        kfree(id);
        return ELF_RC_ADDR;
    }
    if (elf_map_dyn(id, isize, base, lo, hi) != 0) {
        mm_dyn_free(lo);
        kfree(id);
        return -1;
    }

    uint64_t entry = ie->e_entry + base;
    if (entry < base || entry >= base + span) {
        printk("[ELF] 解释器入口越窗 %lx (窗 [%lx,%lx)) -> 拒绝\n",
               (unsigned long)entry, (unsigned long)lo, (unsigned long)hi);
        mm_dyn_free(lo);
        kfree(id);
        return -1;
    }
    printk("[ELF] 解释器已载入: %s base=%lx entry=%lx size=%u 窗=[%lx,%lx)\n",
           interp_path, (unsigned long)base, (unsigned long)entry, isize,
           (unsigned long)lo, (unsigned long)hi);
    kfree(id);      /* 段已拷入目标地址，源缓冲不再需要 */
    *out_base = base;
    *out_entry = entry;
    *out_lo = lo;
    *out_hi = hi;
    return 0;
}

/* lbase: ET_EXEC 传 0（绝对地址，行为不变）；ET_DYN 传分配到的基址，段实际地址 = p_vaddr + lbase。
   has_interp 为真时【跳过 elf_relocate】—— libc 符号必须留给 ld.so 用 libc.so.6 解析；
   交给内核导出表会解析失败被误判"重定位不完整"，或更糟：把内核里恰好同名的符号接上去。 */
static uint64_t elf_validate_load(const uint8_t *d, uint32_t size,
                                  uint64_t lbase, int has_interp,
                                  uint64_t win_lo, uint64_t win_hi) {
    if (size < sizeof(Elf64_Ehdr)) { printk("[ELF] 文件过小\n"); return 0; }
    const Elf64_Ehdr *eh = (const Elf64_Ehdr *)d;
    if (eh->e_magic != 0x464C457F || eh->e_class != 2 || eh->e_data != 1) {
        printk("[ELF] 非 ELF64 LE 文件\n");
        return 0;
    }
    /* e_type: 2=ET_EXEC(绝对地址链接) 3=ET_DYN(PIE/共享对象，段地址是相对偏移)。
       ET_DYN + PT_INTERP 是 ELF 规范本身，内核支持它是【通用机制】，不是"兼容 Linux 的开关"。
       原实现硬拒 ET_DYN 且要 linuxelf=1 才放行 —— 保留开关只会让动态链接永远是"未验证的次要路径"。 */
    if (eh->e_type != 2 && eh->e_type != 3) {
        printk("[ELF] 非可执行映像(e_type=%u，仅支持 ET_EXEC/ET_DYN)\n",
               (unsigned)eh->e_type);
        return 0;
    }
    if (eh->e_machine != 0x3E) { printk("[ELF] 非 x86-64 架构\n"); return 0; }
    if (eh->e_phentsize < sizeof(Elf64_Phdr) || eh->e_phnum == 0) {
        printk("[ELF] 程序头无效\n");
        return 0;
    }
    /* 边界判据必须用减法形式：原 `e_phoff + (i+1)*e_phentsize > size` 在 e_phoff 接近 2^64 时
       回绕成小值 ⇒ 判据为假 ⇒ d+e_phoff 指向缓冲区之前 ⇒ 越界读（读到的内容还会进日志 = 信息泄漏）。 */
    if (eh->e_phoff > size ||
        (uint64_t)eh->e_phnum * eh->e_phentsize > size - eh->e_phoff) {
        printk("[ELF] 程序头越过文件末尾 (phoff=%lx phnum=%u phentsize=%u size=%lx)\n",
               (unsigned long)eh->e_phoff, (unsigned)eh->e_phnum,
               (unsigned)eh->e_phentsize, (unsigned long)size);
        return 0;
    }
    for (int i = 0; i < eh->e_phnum; i++) {
        if ((uint64_t)(i + 1) * eh->e_phentsize > size - eh->e_phoff) {
            printk("[ELF] 程序头越界\n");
            return 0;
        }
        const Elf64_Phdr *ph = (const Elf64_Phdr *)(d + eh->e_phoff + (uint64_t)i * eh->e_phentsize);
        if (ph->p_type != 1) continue;                       /* PT_LOAD */
        /* 溢出加固：原 `p_vaddr + p_memsz > PROG_TEXT_LIMIT` 可回绕（memsz=2^64-vaddr+小量），
           判据为假 ⇒ 通过校验 ⇒ memcpy 仍按 p_vaddr 写，畸形 .aua 可越过 4MB 下限直接覆写内核镜像。
           加载器是整机信任边界：两个加法都必须不溢出，段区间必须完整落在合法窗内。 */
        if (ph->p_memsz > UINT64_MAX - ph->p_vaddr) {
            printk("[ELF] 段大小溢出(回绕) vaddr=%lx memsz=%lx -> 拒绝\n",
                   (unsigned long)ph->p_vaddr, (unsigned long)ph->p_memsz);
            return 0;
        }
        if (ph->p_filesz > UINT64_MAX - ph->p_offset) {
            printk("[ELF] 段文件偏移溢出(回绕) off=%lx filesz=%lx -> 拒绝\n",
                   (unsigned long)ph->p_offset, (unsigned long)ph->p_filesz);
            return 0;
        }
        /* p_memsz 为 0 的 PT_LOAD 无意义(且会让下方 bss 判定退化), 一并拒绝 */
        if (ph->p_memsz == 0) {
            printk("[ELF] 段 memsz=0 非法 vaddr=%lx -> 拒绝\n", (unsigned long)ph->p_vaddr);
            return 0;
        }
        /* p_vaddr + lbase 先做无回绕检查: 两个加数各自合法不代表和合法
           (畸形 ET_DYN 可令和回绕到低地址, 随后按"合法区间"通过校验并写入)。 */
        if (ph->p_vaddr > UINT64_MAX - lbase) {
            printk("[ELF] 段基址+加载基址溢出 vaddr=%lx lbase=%lx -> 拒绝\n",
                   (unsigned long)ph->p_vaddr, (unsigned long)lbase);
            return 0;
        }
        uint64_t dst = ph->p_vaddr + lbase;
        /* p_align 是 ELF 规范的一部分，原实现完全不查 —— 后果是"两段用不同文件偏移覆盖同一页"
           这种畸形映像能通过校验，装载结果取决于 phdr 顺序（后写者赢），语义不确定。
           规范要求: p_align 为 0/1 或 2 的幂；p_align>1 时 p_vaddr ≡ p_offset (mod p_align)。 */
        if (ph->p_align > 1) {
            if (ph->p_align & (ph->p_align - 1)) {
                printk("[ELF] 段 p_align 非 2 的幂 align=%lx vaddr=%lx -> 拒绝\n",
                       (unsigned long)ph->p_align, (unsigned long)ph->p_vaddr);
                return 0;
            }
            /* 无符号减法对 2^k 取模等价于"差值的低位"，不依赖 p_vaddr >= p_offset */
            if ((ph->p_vaddr - ph->p_offset) & (ph->p_align - 1)) {
                printk("[ELF] 段 vaddr/offset 与 p_align 不同余 vaddr=%lx off=%lx align=%lx -> 拒绝\n",
                       (unsigned long)ph->p_vaddr, (unsigned long)ph->p_offset,
                       (unsigned long)ph->p_align);
                return 0;
            }
        }
        /* 动态基址：段必须完整落在本次分配的镜像窗内（窗由单一分配源保证互不相交），
           不再用 PROG_APP_LO/HI 这类"应用只能住这里"的常量。 */
        if (win_lo && (dst < win_lo || dst >= win_hi || ph->p_memsz > win_hi - dst)) {
            printk("[ELF] 段越出镜像窗 [%lx,%lx): vaddr=%lx memsz=%lx lbase=%lx -> 拒绝\n",
                   (unsigned long)win_lo, (unsigned long)win_hi,
                   (unsigned long)ph->p_vaddr, (unsigned long)ph->p_memsz,
                   (unsigned long)lbase);
            return 0;
        }
        if (!win_lo && !seg_range_is_loadable(dst, ph->p_memsz)) {
            /* 低地址区允许：原判据把应用锁死在 [24MB,56MB)（__mb2_stage 死区），
               代价是任何按 Linux 常规链接的程序（默认 p_vaddr=0x400000）全被拒（busybox 实测被拒）。
               新判据只要求不与内核映像/引导代码/暂存区重叠 —— 精确边界检查，比粗粒度常量更严。 */
            printk("[ELF] 段落在内核/非法区域 (vaddr=%lx memsz=%lx) -> 拒绝\n",
                   (unsigned long)ph->p_vaddr, (unsigned long)ph->p_memsz);
            return 0;
        }
        /* 文件内数据必须完整可读(且不得小于可写镜像 —— filesz > memsz 属畸形) */
        if (ph->p_filesz > ph->p_memsz) {
            printk("[ELF] 段 filesz>memsz 非法 vaddr=%lx\n", (unsigned long)ph->p_vaddr);
            return 0;
        }
        if (ph->p_offset > size || ph->p_filesz > size - ph->p_offset) {
            printk("[ELF] 段数据越界 off=%lx filesz=%lx size=%lx\n",
                   (unsigned long)ph->p_offset, (unsigned long)ph->p_filesz,
                   (unsigned long)size);
            return 0;
        }
        /* 拷贝到 lbase 偏移后的地址。ET_EXEC 时 lbase=0，与原行为完全一致。 */
        memcpy((void *)(uintptr_t)dst, d + ph->p_offset, (size_t)ph->p_filesz);
        if (ph->p_memsz > ph->p_filesz) {                    /* bss 清零 */
            memset((void *)(uintptr_t)(dst + ph->p_filesz), 0,
                   (size_t)(ph->p_memsz - ph->p_filesz));
        }
    }
    /* 重定位必须检查返回值：原实现【丢弃返回值】—— "存在未解析符号/不支持类型/IRELATIVE 失败"
       都不影响"加载成功"的结论，应用带着 0 值 GOT 继续跑 → 跳飞（实测 GOT=0 → 执行流跳到内核函数地址 → #GP）。
       不完整即拒绝加载；带 PT_INTERP 时【不执行】本步骤 —— 那是 .aua 专用解析，对 libc 符号既解析不了也不该解析。 */
    if (!has_interp && !elf_relocate(d, size, lbase)) {
        printk("[ELF] 重定位不完整(未解析符号/不支持类型/IRELATIVE 失败) → 拒绝加载\n");
        return 0;
    }
    /* 入口地址合法性：原实现直接返回 e_entry, 不校验它是否落在任何 PT_LOAD 段内 ——
       畸形/损坏的包会让 CPU 直接跳进空洞或内核代码。这里拦下"0/低地址/超界"这类明显非法值。 */
    if (eh->e_entry > UINT64_MAX - lbase) {
        printk("[ELF] 入口地址+加载基址溢出 e_entry=%lx lbase=%lx → 拒绝加载\n",
               (unsigned long)eh->e_entry, (unsigned long)lbase);
        return 0;
    }
    uint64_t real_entry = eh->e_entry + lbase;
    if (win_lo) {
        if (real_entry < win_lo || real_entry >= win_hi) {
            printk("[ELF] 入口越出镜像窗 %lx (窗 [%lx,%lx)) → 拒绝加载\n",
                   (unsigned long)real_entry, (unsigned long)win_lo, (unsigned long)win_hi);
            return 0;
        }
    } else if (real_entry < 0x1000UL || real_entry >= PROG_APP_HI) {
        printk("[ELF] 入口地址非法 %lx (e_entry=%lx lbase=%lx) → 拒绝加载\n",
               (unsigned long)real_entry, (unsigned long)eh->e_entry,
               (unsigned long)lbase);
        return 0;
    }
    /* 入口必须落在某个【可执行】PT_LOAD 内: 仅"在应用区间"仍可能跳进未装载的空洞或不可执行数据段 */
    {
        int in_exec = 0;
        for (int i = 0; i < eh->e_phnum; i++) {
            const Elf64_Phdr *ph = (const Elf64_Phdr *)(d + eh->e_phoff +
                                                        (uint64_t)i * eh->e_phentsize);
            if (ph->p_type != 1 || !(ph->p_flags & 1)) continue;   /* PF_X */
            if (ph->p_memsz > UINT64_MAX - ph->p_vaddr ||
                ph->p_vaddr > UINT64_MAX - lbase) continue;
            uint64_t s = ph->p_vaddr + lbase;
            if (real_entry >= s && (real_entry - s) < ph->p_memsz) { in_exec = 1; break; }
        }
        if (!in_exec) {
            printk("[ELF] 入口不在任何可执行段内 %lx → 拒绝加载\n",
                   (unsigned long)real_entry);
            return 0;
        }
    }
    return real_entry;
}

/* 重定位: 解析 .rela 中对内核导出符号(未定义)的引用。
 * 应用独立编译(不链内核 .o), 对 window_/gc_/wm_/fbcon_/kbd 等内核函数的调用在 .rela 中是未定义符号;
 * 此处用内核导出表解析地址并写入。应用自身符号在动态基址下也需 +lbase(ET_EXEC 绝对地址链接, 换基址后全部重写)。 */
/* ==================== ring3 外部符号蹦床（thunk） ====================
   背景: ring0 应用在加载期把外部符号重定位成【内核函数地址】再直接 call。
   CPL3 下内核页 U=0, 这样 call 第一条指令就 #PF。ring3 层改用蹦床:
       每个外部符号占 8 字节(每层一页 U=1 的蹦床页):
           mov $0x6000+i, %eax    (B8 imm32)
           syscall                (0F 05)
           ret                    (C3)
   重定位把符号绑到蹦床地址, 实参原样留在寄存器里 → 内核按 syscall 号
   0x6000+i 调用同名导出函数, 返回值经 rax 回来。参数语义不变(用户指针
   在内核 CR3 下可解引用), 因此应用侧源码零改动。

   为什么"每符号一个 syscall 号"而不是"号 + 索引":
     syscall 只提供 6 个参数位, 再塞索引进 rax 会挤掉第 6 个实参;
     0x6000+i 与 Linux 号段(0..450)不冲突, 也不需要额外的寄存器约定。 */
#define AURA_SYS_KEXPORT_BASE 0x6000L
#define THUNK_MAX             256
#define THUNK_STR             48
/* 16 字节/槽：4096/16=256，正好容纳 THUNK_MAX 个蹦床。
   不能再用 8 字节：蹦床必须先把 SysV 第 4 参数 rcx 搬到 r10（见 thunk_addr）。 */
#define THUNK_SLOT            16

struct thunk_tbl {
    int  n;
    char name[THUNK_MAX][THUNK_STR];
    /* 每个槽位只报一次"目标缺失": 该打印走 printk 会落到屏幕上,
       高频调用(光标闪烁/性能采样每帧几次)会瞬间刷爆终端, 把真正的错误淹没。 */
    uint8_t reported[THUNK_MAX];
};
static struct thunk_tbl g_thunk[PROG_DEPTH_MAX];
static uint64_t g_thunk_page[PROG_DEPTH_MAX];
/* >=0: 本次 elf_relocate 把外部符号绑到该层蹦床；-1: 沿用内核地址(ring0) */
static int g_reloc_thunk_depth = -1;

/* 语义上无法在 ring3 直调的导出: 分发时按空实现返回 0。
   目前只有 fbcon_register_shell_hooks —— 它登记的是本应用函数指针,
   内核会在中断/重绘路径回调。跨环回调需要"事件泵"，留待下一步。 */
static int ring3_export_neutral(const char *name) {
    static const char *list[] = { "fbcon_register_shell_hooks" };
    for (unsigned i = 0; i < sizeof(list) / sizeof(list[0]); i++) {
        const char *a = name, *b = list[i];
        while (*a && *b && *a == *b) { a++; b++; }
        if (!*a && !*b) return 1;
    }
    return 0;
}

/* 取(或新建)name 在本层的蹦床地址；0 = 表满/未准备 */
static uint64_t thunk_addr(int d, const char *name) {
    if (d < 0 || d >= PROG_DEPTH_MAX || !g_thunk_page[d] || !name) return 0;
    struct thunk_tbl *t = &g_thunk[d];
    for (int i = 0; i < t->n; i++) {
        const char *a = t->name[i], *b = name;
        while (*a && *b && *a == *b) { a++; b++; }
        if (!*a && !*b) return g_thunk_page[d] + (uint64_t)i * THUNK_SLOT;
    }
    if (t->n >= THUNK_MAX) {
        printk("[RING3] 蹦床表满(%d), 无法绑定 %s\n", THUNK_MAX, name);
        return 0;
    }
    int i = t->n++;
    int k = 0;
    while (name[k] && k < THUNK_STR - 1) { t->name[i][k] = name[k]; k++; }
    t->name[i][k] = '\0';
    uint8_t *p = (uint8_t *)(uintptr_t)(g_thunk_page[d] + (uint64_t)i * THUNK_SLOT);
    uint32_t num = (uint32_t)(AURA_SYS_KEXPORT_BASE + i);
    /* 【ABI 关键】应用按 SysV 调用蹦床：a0..a2=rdi/rsi/rdx，a3=rcx，a4=r8，a5=r9。
       但 syscall 指令会把返回 RIP 写入 rcx、flags 写入 r11 —— 第 4 参数会丢失，
       内核入口按 Linux syscall ABI 从 r10 取 a3(aura_syscall_regs 的 regs[9])。
       所以这里先把 rcx 搬到 r10；否则 4 参数以上的导出全部拿到垃圾 a3，
       实测症状：fbcon_draw_char(x,y,c,fg,bg) 的 fg 错 → 顶栏颜色退化、状态段丢失。 */
    p[0] = 0x49; p[1] = 0x89; p[2] = 0xCA;   /* mov %rcx, %r10 */
    p[3] = 0xB8; p[4] = (uint8_t)num; p[5] = (uint8_t)(num >> 8);
    p[6] = (uint8_t)(num >> 16); p[7] = (uint8_t)(num >> 24);  /* mov $num,%eax */
    p[8] = 0x0F; p[9] = 0x05;                  /* syscall */
    p[10] = 0xC3;                              /* ret */
    for (int j = 11; j < THUNK_SLOT; j++) p[j] = 0x90;   /* NOP 填充 */
    return (uint64_t)(uintptr_t)p;
}

/* 【崩溃定位】给定 RIP，若落在某一层的蹦床页内，反查槽号与导出名。
   为什么需要：实测应用 #PF 时 RIP 会落在蹦床页(每层一页, 16 字节/槽)，
   而日志只打 RIP，看不出"是调用哪个内核导出时炸的"。有了槽号+名字，
   下一次同类崩溃就能直接指向具体导出。 */
int aura_prog_thunk_lookup(uint64_t rip, uint64_t *页基, int *槽号, const char **名字)
{
    for (int d = 0; d < PROG_DEPTH_MAX; d++) {
        uint64_t base = g_thunk_page[d];
        if (!base) continue;
        if (rip >= base && rip < base + 0x1000u) {
            int slot = (int)((rip - base) / THUNK_SLOT);
            if (页基) *页基 = base;
            if (槽号) *槽号 = slot;
            if (名字) *名字 = (slot >= 0 && slot < g_thunk[d].n) ? g_thunk[d].name[slot] : "?";
            return 1;
        }
    }
    return 0;
}

static int name_eq(const char *a, const char *b) {
    while (*a && *b && *a == *b) { a++; b++; }
    return !*a && !*b;
}

/* ring3 分发里被特殊处理的导出: 不走内核导出表也能正确分发。
   预检(见 elf_relocate)时必须放行, 否则会误判成"未解析符号"而拒绝加载。 */
static int ring3_export_special(const char *nm) {
    return ring3_export_neutral(nm) ||
           name_eq(nm, "kmalloc") || name_eq(nm, "kfree");
}

/* ring3 侧的 kmalloc：从本层堆窗【高址向下】分配，返回用户 VA。
   为什么不能直接用内核 kmalloc：它返回高半区地址(0xffffffff8xxxxxxx)，
   CPL3 一写就 #PF（实测 tty 在 memcpy 里崩在 0xffffffffeff287a0）。
   向下分配是为了不和 sys_brk/malloc 自下而上的增长撞车。 */
static long ring3_umalloc(uint64_t size) {
    int d = g_elf_depth - 1;
    if (d < 0 || d >= PROG_DEPTH_MAX || !prog_ctx()->ring3_plan[d]) return 0;
    uint64_t lo = prog_ctx()->hpb_win_lo[d], hi = prog_ctx()->hpb_win_hi[d];
    if (!lo || !hi || hi <= lo) return 0;
    size = (size + 15) & ~15ULL;
    if (!size) size = 16;
    uint64_t cur = prog_ctx()->umalloc_cur[d];
    if (cur > hi || cur < lo) cur = hi;
    if (cur - lo < size) return 0;
    cur -= size;
    prog_ctx()->umalloc_cur[d] = cur;
    return (long)cur;
}

/* 蹦床号 → 按名调用导出。只对本层确实是 ring3 的层开放：
   ring0 应用若误发 0x6000 号段，直接拒绝而不是执行任意导出。 */
static long ring3_call_export(long num, long a0, long a1, long a2,
                              long a3, long a4, long a5) {
    int d = g_elf_depth - 1;
    if (d < 0 || d >= PROG_DEPTH_MAX || !prog_ctx()->ring3_plan[d]) return -13;
    int i = (int)(num - AURA_SYS_KEXPORT_BASE);
    if (i < 0 || i >= g_thunk[d].n) return -38;
    const char *nm = g_thunk[d].name[i];
    if (ring3_export_neutral(nm)) return 0;      /* 跨环回调类: 明确空实现 */
    /* 内核堆只属于内核：应用侧的 malloc 语义改成"用户堆窗内分配" */
    if (name_eq(nm, "kmalloc")) return ring3_umalloc((uint64_t)a0);
    if (name_eq(nm, "kfree"))   return 0;
    void *fn = kernel_export_lookup(nm);
    if (!fn) {
        /* 【去重】每个槽位只报一次: 该打印落到屏幕上, 高频调用
           (光标闪烁/面板自愈/性能采样)会瞬间刷爆终端, 把真正的错误淹没。 */
        if (!g_thunk[d].reported[i]) {
            g_thunk[d].reported[i] = 1;
            printk("[RING3] 蹦床目标已消失: %s\n", nm);
        }
        return -38;
    }
    typedef long (*kfn6)(long, long, long, long, long, long);
    return ((kfn6)fn)(a0, a1, a2, a3, a4, a5);
}

static bool elf_relocate(const uint8_t *d, uint32_t size, uint64_t lbase) {
    const Elf64_Ehdr *eh = (const Elf64_Ehdr *)d;
    /* e_shnum==0 表示"没有节头表", 此时跳过重定位是合理的(调用方已按绝对地址加载);
       但节头表的边界判据原来也是可回绕的加法形式, 同样会越界读 —— 改为减法形式。 */
    if (eh->e_shnum == 0) return true;              /* 无节头表：跳过（见上） */
    if (eh->e_shoff > size ||
        (uint64_t)eh->e_shnum * eh->e_shentsize > size - eh->e_shoff) {
        printk("[ELF] 节头表越过文件末尾 (shoff=%lx shnum=%u shentsize=%u size=%lx)\n",
               (unsigned long)eh->e_shoff, (unsigned)eh->e_shnum,
               (unsigned)eh->e_shentsize, (unsigned long)size);
        return false;                               /* 畸形：拒绝加载，不"带病继续" */
    }
    if (eh->e_shentsize < sizeof(Elf64_Shdr)) {
        printk("[ELF] 节头表项宽非法 shentsize=%u\n", (unsigned)eh->e_shentsize);
        return false;
    }

    /* 找符号表与字符串表(通常第一个 SYMTAB 关联 STRTAB) */
    const Elf64_Shdr *shdrs = (const Elf64_Shdr *)(d + eh->e_shoff);

    /* 逐节校验 sh_offset/sh_size 落在文件内: 原来各节从未与文件长度比较,
       于是 strbase、RELA 表指针、符号表指针都可能指向缓冲区之外 ⇒ 越界读
       (还会把越界读到的"符号名"打进日志)。加载器是整机信任边界。 */
    for (int i = 0; i < eh->e_shnum; i++) {
        const Elf64_Shdr *s = &shdrs[i];
        /* SHT_NOBITS = 8（.bss 不占文件空间，故不参与"越过文件末尾"的判定）。
           本文件自给自足地定义 ELF 结构，不依赖外部 elf.h，故此处用数值并注明。 */
        if (s->sh_type == 8 /* SHT_NOBITS */) continue;
        if (s->sh_offset > size || s->sh_size > size - s->sh_offset) {
            printk("[ELF] 节 %d (%lx/%lx) 越过文件末尾 (size=%lx) → 拒绝\n",
                   i, (unsigned long)s->sh_offset, (unsigned long)s->sh_size,
                   (unsigned long)size);
            return false;
        }
    }

    const Elf64_Shdr *symtab = NULL, *strtab = NULL;
    for (int i = 0; i < eh->e_shnum; i++) {
        /* 只接受"符号表 + 真正的字符串表"配对: 原实现只看 sh_link 下标,
           链接目标可以是任意节(甚至 NOBITS), 于是 st_name 会指向越界/非字符串区。 */
        if (shdrs[i].sh_type == SHT_SYMTAB && shdrs[i].sh_link < eh->e_shnum &&
            shdrs[shdrs[i].sh_link].sh_type == SHT_STRTAB) {
            const Elf64_Shdr *st = &shdrs[shdrs[i].sh_link];
            if (st->sh_offset > size || st->sh_size > size - st->sh_offset) {
                printk("[ELF] 字符串表越过文件末尾 off=%lx size=%lx -> 拒绝\n",
                       (unsigned long)st->sh_offset, (unsigned long)st->sh_size);
                return false;
            }
            symtab = &shdrs[i];
            strtab = st;
            break;
        }
    }
    /* 无符号表时【不得整体跳过重定位】: 原 `if (!symtab || !strtab) return true;` 在进 RELA 循环前就返回成功,
       strip 过的静态 ELF 只有 .rela.plt、没有 .symtab ⇒ IRELATIVE(IFUNC) 分支永不执行 ⇒ GOT 槽保持 0
       ⇒ 首次经该槽调用即跳 0。正确认识: IRELATIVE 的地址来自 r_addend, 与符号表无关 ——
       故"找符号表"与"遍历 RELA"解耦; 只在确实需要读符号(rtype != 37)时判失败。 */
    bool ok = true;
    const bool have_symtab = (symtab && strtab);

    /* strbase 仅在需要读符号时使用；没有符号表时给 NULL，后面按 rtype 分流 */
    const char *strbase = have_symtab ? (const char *)(d + strtab->sh_offset) : (const char *)0;

    /* 一次性收集 PT_LOAD 区间: 重定位目标必须落在【已装载段】内。
       原判据 addr_is_loadable 只保证目标落在区间常量里, 畸形包因此可让加载器把 8 字节写到别的应用栈/堆或内核数据。
       注意: -mcmodel=large 把外部符号地址写成 .text 里的立即数, 目标落在 RX 段是【设计如此】,
       故只校验"在段内"不要求 W(W^X 在本加载器不成立, 已记入缺陷清单)。 */
    uint64_t seg_lo[ELF_SEG_MAX], seg_hi[ELF_SEG_MAX];
    uint8_t  seg_x[ELF_SEG_MAX];
    int seg_n = 0;
    if (eh->e_phentsize < sizeof(Elf64_Phdr) || eh->e_phoff > size ||
        (uint64_t)eh->e_phnum * eh->e_phentsize > size - eh->e_phoff) {
        printk("[ELF] 重定位: 程序头越过文件末尾 -> 拒绝\n");
        return false;
    }
    /* 段数超过表容量必须显式拒绝: 旧上限 16 静默少收集, 后续 RELA 全被判"目标不在段内" */
    int nload = elf_count_load(d, size);
    if (nload > ELF_SEG_MAX) {
        printk("[ELF] 重定位: PT_LOAD 段数 %d 超过表上限 %d -> 拒绝\n",
               nload, ELF_SEG_MAX);
        return false;
    }
    for (int i = 0; i < eh->e_phnum; i++) {
        const Elf64_Phdr *ph = (const Elf64_Phdr *)(d + eh->e_phoff +
                                                    (uint64_t)i * eh->e_phentsize);
        if (ph->p_type != 1 || ph->p_memsz == 0) continue;
        if (ph->p_memsz > UINT64_MAX - ph->p_vaddr) continue;
        seg_lo[seg_n] = ph->p_vaddr;
        seg_hi[seg_n] = ph->p_vaddr + ph->p_memsz;
        seg_x[seg_n] = (ph->p_flags & 1) ? 1 : 0;      /* PF_X */
        seg_n++;
    }

    /* 遍历所有 RELA 节 */
    for (int i = 0; i < eh->e_shnum; i++) {
        const Elf64_Shdr *r = &shdrs[i];
        if (r->sh_type != SHT_RELA) continue;
        /* 表项宽必须 >= Elf64_Rela(24): 原实现允许任意 sh_entsize,
           小于 24 时对最后一条的读取会越过 sh_offset+sh_size 进入文件缓冲之外。 */
        if (r->sh_entsize < sizeof(Elf64_Rela)) {
            printk("[ELF] RELA 表项宽非法 sh_entsize=%lu -> 拒绝\n",
                   (unsigned long)r->sh_entsize);
            ok = false;
            continue;
        }
        uint32_t cnt = (uint32_t)(r->sh_entsize ? r->sh_size / r->sh_entsize : 0);
        for (uint32_t j = 0; j < cnt; j++) {
            const Elf64_Rela *rel = (const Elf64_Rela *)(d + r->sh_offset + (uint64_t)j * r->sh_entsize);
            uint32_t symidx = (uint32_t)(rel->r_info >> 32);
            uint32_t rtype  = (uint32_t)(rel->r_info & 0xffffffff);
            /* 先按类型分流: 不支持的 fail-closed(不等查完符号才判失败), 同时确定写入宽度供"不得越过段尾"检查。
               6=GLOB_DAT / 7=JUMP_SLOT / 8=RELATIVE 是 PIE(-fPIE) 的常客: RELATIVE 无符号, 写 lbase+addend;
               GLOB_DAT/JUMP_SLOT 与 R_X86_64_64 同形(S+A)。 */
            if (rtype != R_X86_64_64 && rtype != R_X86_64_PC32 &&
                rtype != R_X86_64_PLT32 && rtype != R_X86_64_PC64 &&
                rtype != R_X86_64_32 && rtype != R_X86_64_32S &&
                rtype != 37 /*IRELATIVE*/ &&
                rtype != 8 /*RELATIVE*/ && rtype != 6 /*GLOB_DAT*/ &&
                rtype != 7 /*JUMP_SLOT*/) {
                printk("[ELF] 不支持的重定位类型 %u @%lx\n",
                       (unsigned)rtype, (unsigned long)rel->r_offset);
                ok = false;
                continue;
            }
            uint32_t wwidth = (rtype == R_X86_64_PC32 || rtype == R_X86_64_PLT32 ||
                               rtype == R_X86_64_32 || rtype == R_X86_64_32S) ? 4 : 8;
            /* 符号索引校验(仅在有符号表时): 原实现不校验任何边界 —— 畸形包可令 symidx 越出符号表(越界读),
               r_offset 指向任意地址(向内核内存写 4/8 字节); 且判据曾用 sh_entsize 而非 sizeof(Elf64_Sym),
               畸形包把 entsize 设成 1 仍能通过 ⇒ 仍然越界读。故要求 entsize>=24 且偏移在表内。
               没有符号表不算错(RELATIVE/IRELATIVE 不需要), 只有确实要读符号时才是失败(下方分流判)。 */
            if (have_symtab && (symtab->sh_entsize < sizeof(Elf64_Sym) ||
                (uint64_t)symidx * symtab->sh_entsize + sizeof(Elf64_Sym) > symtab->sh_size)) {
                printk("[ELF] 符号索引/表项大小越界 symidx=%u entsize=%lu → 拒绝\n",
                       (unsigned)symidx, (unsigned long)symtab->sh_entsize);
                ok = false;
                continue;
            }
            /* 重定位目标必须在【已加载镜像区间】内: 段判据已放宽到低区 ∪ 传统区, 而这里原只认 PROG_APP_LO..HI,
               于是 0x400000 链接的 ELF 每一条 RELA 都被判越界 → 整包被拒(放宽收益被完全抵消)。
               现与段判据同一组区间; 仍拒绝内核/越界地址 —— 那才是本检查的目的: 防止加载器被畸形包驱使去写内核内存。 */
            if (rel->r_offset > (uint64_t)-1 - lbase ||
                !addr_is_loadable(rel->r_offset + lbase) ||
                rel->r_offset > (uint64_t)-1 - 8) {
                printk("[ELF] 重定位目标越界 off=%lx(运行=%lx lbase=%lx) → 拒绝\n",
                       (unsigned long)rel->r_offset,
                       (unsigned long)(rel->r_offset + lbase),
                       (unsigned long)lbase);
                ok = false;
                continue;
            }
            /* 更严的一层: 目标 [off, off+width) 必须完整落在本镜像某个 PT_LOAD 内。
               只判"在应用地址区间"时, 畸形包可把写入打到别的应用的栈/堆/数据段。 */
            {
                int in_seg = 0;
                for (int k = 0; k < seg_n; k++) {
                    if (rel->r_offset >= seg_lo[k] &&
                        rel->r_offset + wwidth <= seg_hi[k]) { in_seg = 1; break; }
                }
                if (!in_seg) {
                    printk("[ELF] 重定位目标不在已装载段内 off=%lx w=%u → 拒绝\n",
                           (unsigned long)rel->r_offset, (unsigned)wwidth);
                    ok = false;
                    continue;
                }
            }
            /* IRELATIVE 必须在读符号【之前】处理：它无符号(symidx=0 且 shndx=0)，
               而"没有符号表"时下面根本没有 sym 可用。 */
            if (rtype == 37 /* R_X86_64_IRELATIVE */) {
                uint64_t resolver = (uint64_t)rel->r_addend;
                int in_x = 0;
                for (int k = 0; k < seg_n; k++)
                    if (seg_x[k] && resolver >= seg_lo[k] && resolver < seg_hi[k]) { in_x = 1; break; }
                if (resolver < 0x1000UL || !in_x) {
                    /* 解析地址来自文件; 不在本镜像可执行段内就等于让内核跳任意地址 */
                    printk("[ELF] IRELATIVE 解析地址不在可执行段 %lx @%lx → 拒绝\n",
                           (unsigned long)resolver, (unsigned long)rel->r_offset);
                    ok = false;
                } else {
                    uint64_t (*fn)(void) = (uint64_t (*)(void))(uintptr_t)(resolver + lbase);
                    *(uint64_t *)(uintptr_t)(rel->r_offset + lbase) = fn();
                }
                continue;
            }
            /* RELATIVE 也是无符号重定位：把 addend（链接期地址）搬到运行期基址。
               必须在"需要符号表"判定之前处理，否则 strip 过的 PIE 会被误拒。 */
            if (rtype == 8 /* R_X86_64_RELATIVE */) {
                if (rel->r_addend < 0 || (uint64_t)rel->r_addend > (uint64_t)-1 - lbase) {
                    printk("[ELF] RELATIVE addend 溢出 %lx lbase=%lx → 拒绝\n",
                           (unsigned long)rel->r_addend, (unsigned long)lbase);
                    ok = false;
                } else {
                    *(uint64_t *)(uintptr_t)(rel->r_offset + lbase) =
                        (uint64_t)rel->r_addend + lbase;
                }
                continue;
            }
            /* 走到这里说明是"需要读符号"的重定位类型。没有符号表就无法解析 ——
               这才是应该失败的情形（而不是像原来那样整体提前返回 true）。 */
            if (!have_symtab) {
                printk("[ELF] 需要符号表的重定位(rtype=%u)但镜像无 .symtab → 拒绝\n",
                       (unsigned)rtype);
                ok = false;
                continue;
            }
            const Elf64_Sym *sym = (const Elf64_Sym *)(d + symtab->sh_offset + (uint64_t)symidx * symtab->sh_entsize);
            uint64_t S;
            if (sym->st_shndx != 0) {
                /* 应用内部符号：链接期绝对地址 + lbase。
                   SHN_ABS(0xfff1) 是不随基址移动的链接期常量，保持原值。 */
                S = (uint64_t)sym->st_value +
                    (sym->st_shndx == 0xfff1 ? 0 : lbase);
            } else {
            /* st_name 必须落在字符串表内: 原实现直接把 st_name 当偏移用, 畸形包可令
               查找读过文件缓冲末尾(越界读 + 垃圾当符号名打进日志)。 */
            if (sym->st_name >= strtab->sh_size) {
                printk("[ELF] 符号名越界 st_name=%u strtab=%lu → 拒绝\n",
                       (unsigned)sym->st_name, (unsigned long)strtab->sh_size);
                ok = false;
                continue;
            }
            {
                const char *nm = strbase + sym->st_name;
                uint32_t maxn = strtab->sh_size - sym->st_name;
                uint32_t ln = 0;
                while (ln < maxn && nm[ln]) ln++;
                if (ln == maxn) {
                    printk("[ELF] 符号名未在字符串表内终止 st_name=%u → 拒绝\n",
                           (unsigned)sym->st_name);
                    ok = false;
                    continue;
                }
            }
            const char *name = strbase + sym->st_name;
            if (g_trace_on) {                          /* 跟踪模式记录符号绑定 */
                char tb[192];
                int tp = 0;
                const char *pre = "[跟踪] 绑定内核服务: ";
                while (pre[tp]) { tb[tp] = pre[tp]; tp++; }
                for (int k = 0; name[k] && tp < (int)sizeof(tb) - 2; k++) tb[tp++] = name[k];
                tb[tp++] = '\n';
                klog_put(tb, tp);
            }
            /* ring3 层: 绑到用户态蹦床(不把内核地址写进应用); ring0 层保持原语义 */
            void *target;
            if (g_reloc_thunk_depth >= 0) {
                /* 【fail-closed】绑蹦床前先确认内核真的有这个导出。
                   原实现不校验目标是否存在 —— 缺目标也照样绑蹦床，装载"成功"，
                   失败被推迟到调用时刻: 每次调用打印"[RING3] 蹦床目标已消失"并返回
                   -38，高频调用(光标闪烁/面板自愈/性能采样)把屏幕刷爆，真正的
                   错误反而被淹没。
                   现在与 ring0 同口径: 缺目标即判未解析 → 拒绝加载，错误在加载期暴露。 */
                if (!kernel_export_lookup(name) && !ring3_export_special(name)) {
                    printk("[ELF] 未解析符号: %s (类型 %u) @%lx\n", name, rtype,
                           (unsigned long)rel->r_offset);
                    ok = false;
                    if (rtype == R_X86_64_64 || rtype == 6 || rtype == 7)
                        *(uint64_t *)(uintptr_t)(rel->r_offset + lbase) = 0;
                    else if (rtype == R_X86_64_PC32 || rtype == R_X86_64_PLT32 ||
                             rtype == R_X86_64_32 || rtype == R_X86_64_32S)
                        *(uint32_t *)(uintptr_t)(rel->r_offset + lbase) = 0;
                    continue;
                }
                target = (void *)(uintptr_t)thunk_addr(g_reloc_thunk_depth, name);
            } else {
                target = kernel_export_lookup(name);
            }
            if (!target) {
                printk("[ELF] 未解析符号: %s (类型 %u) @%lx\n", name, rtype,
                       (unsigned long)rel->r_offset);
                /* 原策略"统一填零"只是把跳飞点固定到 0 —— 本 OS 0~4GB 恒等映射且无页保护,
                   地址 0 的低内存残留照样会被执行。现改为标记重定位失败, 由调用方【拒绝加载】
                   (明确失败优于静默跳 0); 下方填零仅作"万一被继续执行"的最后兜底。 */
                ok = false;
                if (rtype == R_X86_64_64 || rtype == 6 || rtype == 7)
                    *(uint64_t *)(uintptr_t)(rel->r_offset + lbase) = 0;
                else if (rtype == R_X86_64_PC32 || rtype == R_X86_64_PLT32 ||
                         rtype == R_X86_64_32 || rtype == R_X86_64_32S)
                    *(uint32_t *)(uintptr_t)(rel->r_offset + lbase) = 0;
                continue;
            }
            S = (uint64_t)(uintptr_t)target;            /* 内核导出符号：绝对地址，不加 lbase */
            }
            uint64_t A = (uint64_t)rel->r_addend;
            /* P 是【本次实际装载后】的地址：写目标与 PC 相对基准都必须带 lbase。 */
            uint64_t P = rel->r_offset + lbase;
            if (rtype == R_X86_64_64 || rtype == 6 /*GLOB_DAT*/ ||
                rtype == 7 /*JUMP_SLOT*/) {
                /* 全宽写入, 防高半区符号截断。GOT/PLT 槽同样是 8 字节绝对地址。 */
                *(uint64_t *)(uintptr_t)P = S + A;
            } else if (rtype == R_X86_64_PC64) {
                /* 与 PC32 同式，但结果按 8 字节写（code-model=large 的虚表/函数指针）。 */
                *(uint64_t *)(uintptr_t)P = S + A - P;
            } else if (rtype == R_X86_64_32 || rtype == R_X86_64_32S) {
                /* 32 位绝对地址: 截断(32)或符号扩展(32S)后必须与 S+A 相等。
                   不等说明目标地址超出 32 位 —— 写入就是把调用点/指针改成幻影地址，
                   fail-closed 拒绝并留日志，不静默截断。 */
                uint64_t V;
                int fits;
                if (__builtin_add_overflow(S, A, &V)) {
                    printk("[ELF] R_X86_64_32%s 地址相加溢出 S=%lx A=%lx @%lx → 拒绝\n",
                           rtype == R_X86_64_32S ? "S" : "",
                           (unsigned long)S, (unsigned long)A, (unsigned long)P);
                    ok = false;
                    continue;
                }
                fits = (rtype == R_X86_64_32)
                     ? (V <= 0xFFFFFFFFULL)
                     : ((int64_t)V >= (int64_t)INT32_MIN && (int64_t)V <= (int64_t)INT32_MAX);
                if (!fits) {
                    printk("[ELF] R_X86_64_32%s 地址不能放进 32 位 V=%lx @%lx → 拒绝\n",
                           rtype == R_X86_64_32S ? "S" : "",
                           (unsigned long)V, (unsigned long)P);
                    ok = false;
                    continue;
                }
                *(uint32_t *)(uintptr_t)P = (uint32_t)V;
            } else {                                  /* PC32 / PLT32 */
                /* 位移必须能装进有符号 32 位: 超出时截断会把调用点算错
                   (历史上高半区内核符号就是这么被裁成 16MB 幻影地址的)。fail-closed 而非静默写错值。 */
                int64_t disp = (int64_t)(S + A - P);
                if (disp < (int64_t)INT32_MIN || disp > (int64_t)INT32_MAX) {
                    printk("[ELF] PC32 位移超出 32 位 disp=%lx @%lx → 拒绝\n",
                           (unsigned long)disp, (unsigned long)P);
                    ok = false;
                    continue;
                }
                *(uint32_t *)(uintptr_t)P = (uint32_t)disp;
            }
        }
    }
    /* 原为恒 return true —— 重定位失败/部分失败都不影响"加载成功"的结论, 错误处理形同死代码。
       现如实返回, 调用方据此拒绝加载。 */
    return ok;
}

/* 运行一个已读入内存的静态 ELF（带 argv，同步执行，退出后返回）。返回 0 成功。
   busybox 靠 argv[1] 识别 applet; 栈上必须补 auxv(AT_PHDR/AT_RANDOM/AT_ENTRY)，缺了 glibc 会把栈上垃圾当 auxv 崩溃跳飞。
   execfn: auxv AT_EXECFN/AT_PHDR 用的逻辑路径(.aua 可传内部 elf 路径); elf_run_argv 与 run_aura_app 共用本函数。 */
static int elf_run_buffer(const uint8_t *d, uint32_t size, const char *execfn,
                          int argc, const char **argv,
                          const struct app_load_meta *meta, uint8_t *buf_base) {
    /* 确保 syscall 指令入口(LSTAR)已就绪——幂等, 首次加载时设置 */
    aura_lstar_init();

    /* 段装载必须在内核主页表下进行：本函数会被 ring0 应用(终端 `gui`、桌面启动子应用)嵌套调用,
       此时 CR3 是【父应用的私有表】—— pt_create_app_space 的窄化已把别的应用基址(含桌面引擎 0x2300000)
       摘成未映射, 直接按 p_vaddr 写段即 #PF(实测 CR2=2300000, RIP 在内核 .text, 随后被误判为"应用违规"杀掉父应用)。
       故装载前先回到内核完整视图, 装载/建表完成后再切到子应用空间。 */
    {
        uint64_t k = pt_kernel_pml4_phys();
        if (k) pt_switch(k);
    }

    /* 动态基址：镜像窗由 地址空间.c 的单一分配源给出; 段实际地址 = p_vaddr(链接期) + lbase,
       lbase = 窗内对齐起点 - 最低链接地址; ET_EXEC(.aua) 与 ET_DYN(PIE) 从此走同一条路径。
       不变式: 所有段都落在 [img_lo,img_hi), 窗与窗之间由分配器强制留隔离页。 */
    uint64_t img_lo = 0, img_hi = 0, lbase = 0, img_span = 0;
    uint64_t stk_lo = 0, stk_hi = 0, hpb_lo = 0, hpb_hi = 0;
    uint64_t interp_lo = 0, interp_hi = 0;
    uint64_t thunk_lo = 0, thunk_hi = 0;        /* ring3 蹦床窗（4KB，U=1） */
    int ring3 = ring3_app_eligible(execfn) ? 1 : 0;
    uint64_t saved_brk = g_brk;   /* 父实例堆基址(嵌套返回时恢复) */
    uint64_t saved_heap_base = g_heap_base;
    uint64_t saved_heap_ceil = g_heap_ceil;
/* 失败回滚：资源回收与退出/强杀共用 prog_release_layer；堆记账还原给父实例，
   否则嵌套装载失败后父实例的 malloc 继续在已归还的窗里走。 */
#define ELF_RUN_FAIL(rc) do { \
        struct prog_ctx *c_ = prog_ctx(); \
        int ds_ = g_elf_depth; \
        uint64_t p_ = (ds_ > 0) ? c_->mm_root[ds_ - 1] : pt_kernel_pml4_phys(); \
        prog_release_layer(c_, ds_, \
            (ds_ >= 0 && ds_ < PROG_DEPTH_MAX) ? c_->mm_root[ds_] : 0, p_); \
        interp_lo = 0; interp_hi = 0; \
        g_brk = saved_brk; g_heap_base = saved_heap_base; g_heap_ceil = saved_heap_ceil; \
        return (rc); \
    } while (0)

    if (g_elf_depth >= PROG_DEPTH_MAX) { printk("[ELF] 嵌套过深\n"); ELF_RUN_FAIL(-1); }
    if (argc < 0 || argc > PROG_ARGV_MAX) { printk("[ELF] argv 数量超限\n"); ELF_RUN_FAIL(-1); }

    /* 镜像跨度由程序头算出：不依赖应用名，也不依赖任何"应用只能装在 X"的常量。 */
    {
        const Elf64_Ehdr *eh0 = (const Elf64_Ehdr *)d;
        if (size < sizeof(Elf64_Ehdr) ||
            eh0->e_phentsize < sizeof(Elf64_Phdr) || eh0->e_phnum == 0 ||
            eh0->e_phoff > size ||
            (uint64_t)eh0->e_phnum * eh0->e_phentsize > size - eh0->e_phoff) {
            printk("[ELF] 程序头无效 -> 拒绝\n");
            ELF_RUN_FAIL(-1);
        }
        uint64_t lo = UINT64_MAX, hi = 0;
        for (int i = 0; i < eh0->e_phnum; i++) {
            const Elf64_Phdr *ph = (const Elf64_Phdr *)(d + eh0->e_phoff +
                                          (uint64_t)i * eh0->e_phentsize);
            if (ph->p_type != 1 || ph->p_memsz == 0) continue;
            if (ph->p_memsz > UINT64_MAX - ph->p_vaddr) {
                printk("[ELF] 段跨度回绕 vaddr=%lx memsz=%lx -> 拒绝\n",
                       (unsigned long)ph->p_vaddr, (unsigned long)ph->p_memsz);
                ELF_RUN_FAIL(-1);
            }
            /* exec_w=0：元数据声明"不要求可执行段可写"，出现 W+X 段即拒绝。 */
            if (!meta->exec_w && (ph->p_flags & 3) == 3) {
                printk("[ELF] W+X 段与 exec_w=0 声明冲突 -> 拒绝\n");
                ELF_RUN_FAIL(-1);
            }
            uint64_t e = ph->p_vaddr + ph->p_memsz;
            if (ph->p_vaddr < lo) lo = ph->p_vaddr;
            if (e > hi) hi = e;
        }
        if (lo == UINT64_MAX) { printk("[ELF] 无 PT_LOAD 段 -> 拒绝\n"); ELF_RUN_FAIL(-1); }
        if (lo & 0xFFF) {
            printk("[ELF] 段基址未页对齐 lo=%lx -> 拒绝\n", (unsigned long)lo);
            ELF_RUN_FAIL(-1);
        }
        /* 加法回绕会把跨度变成小值 -> 申请小窗后段越界；显式拒绝，不靠分配器"碰巧"失败 */
        if (hi - lo > UINT64_MAX - 0xFFFULL) {
            printk("[ELF] 镜像跨度回绕 hi=%lx lo=%lx -> 拒绝\n",
                   (unsigned long)hi, (unsigned long)lo);
            ELF_RUN_FAIL(-1);
        }
        img_span = (hi - lo + 0xFFF) & ~0xFFFULL;
        if (img_span < meta->span_min) {
            if (meta->span_min > UINT64_MAX - 0xFFFULL) {
                printk("[ELF] load_span 回绕 span_min=%lx -> 拒绝\n",
                       (unsigned long)meta->span_min);
                ELF_RUN_FAIL(-1);
            }
            img_span = (meta->span_min + 0xFFF) & ~0xFFFULL;
        }
        uint64_t align = meta->align > 0x200000 ? 0x200000 : meta->align;
        if (img_span > UINT64_MAX - align) {
            printk("[ELF] 镜像跨度+对齐回绕 span=%lx align=%lx -> 拒绝\n",
                   (unsigned long)img_span, (unsigned long)align);
            ELF_RUN_FAIL(-1);
        }
        uint32_t tid = sched_current_tid();
        /* 换址重试：第 N 次尝试从镜像区 1/4、1/2、3/4 处起找，避免又落回同一冲突点。 */
        if (mm_dyn_alloc_attempt(img_span + align, 3 /*镜像*/, tid,
                                 meta->place_attempt, &img_lo, &img_hi) != 0) {
            img_lo = 0;
            printk("[ELF] 镜像窗无位(attempt=%u span=%lx) → 换址重试 %s\n",
                   meta->place_attempt, (unsigned long)img_span, execfn ? execfn : "?");
            ELF_RUN_FAIL(ELF_RC_ADDR);
        }
        /* 窗一拿到就登记：后面天花板/对齐判据失败时，统一清理入口才看得到它。 */
        int slot = g_elf_depth;
        if (slot >= 0 && slot < PROG_DEPTH_MAX) {
            prog_ctx()->img_win[slot]    = img_lo;
            prog_ctx()->img_win_hi[slot] = img_hi;
        }
        /* 越过天花板的窗能建成, 但重定位/用户访问判据都会拒绝其段 ⇒ 装上也必崩。
           原地换址, 不把这个毒窗交给应用。 */
        if (img_hi > PROG_APP_HI) {
            printk("[ELF] 镜像窗越过应用天花板 hi=%lx > %lx (attempt=%u) → 换址\n",
                   (unsigned long)img_hi, (unsigned long)PROG_APP_HI,
                   meta->place_attempt);
            ELF_RUN_FAIL(ELF_RC_ADDR);
        }
        uint64_t start = (img_lo + align - 1) & ~(align - 1);
        if (start < img_lo || img_span > img_hi - start) {
            printk("[ELF] 镜像窗内无法对齐到 %lx → 换址重试\n", (unsigned long)align);
            ELF_RUN_FAIL(ELF_RC_ADDR);
        }
        lbase = start - lo;
        if (g_elf_base_verbose)
            printk("[ELF] 动态基址: 窗=[%lx,%lx) 镜像=[%lx,%lx) lbase=%lx span=%lx\n",
                   (unsigned long)img_lo, (unsigned long)img_hi,
                   (unsigned long)start, (unsigned long)(start + img_span),
                   (unsigned long)lbase, (unsigned long)img_span);
    }

    /* auxv 的 ELF 头/phdr 拷贝必须在校验【之后】：原在 elf_validate_load 之前执行, 用的是未校验的 e_phoff ——
       只要 sizeof(Ehdr)+phb <= 4096 就成立, 一个根本不是 ELF 的文件就能让内核越界读,
       并把读到的内容当 AT_PHDR/AT_PHENT/AT_PHNUM 写进应用栈。现移到校验成功后并复用已校验字段。 */
    uint64_t entry = 0;
    long auxv_phdr = 0, auxv_phent = 0, auxv_phnum = 0;
    /* 动态链接: 先探测 PT_INTERP, 再据结果决定重定位策略。
       顺序很重要: elf_find_interp 自己完整校验 phdr 边界, 可安全地对任何格式良好的 ELF 调用;
       返回 -1 时按"无解释器"处理(原路径)。 */
    char interp_path[256];
    int has_interp = 0;
    uint64_t interp_base = 0;
    /* PT_INTERP 是 ELF 标准的一部分, 无条件探测 —— 不由任何开关控制。
       原来这段被 `if (g_linux_elf_enable)` 包着, 等于把标准做成可选项: 内核因此永不验证解释器路径,
       动态链接永远是条未验证的次要路径。 */
    {
        int pr = elf_find_interp(d, size, interp_path, (int)sizeof(interp_path));
        if (pr < 0) { printk("[ELF] PT_INTERP 解析失败 → 拒绝加载\n"); ELF_RUN_FAIL(-1); }
        has_interp = (pr == 1);
    }
    /* 只在 ring3 灰度层打印装载诊断，ring0 应用启动保持干净（不刷屏）。 */
    if (ring3)
        printk("[RING3][ELF] %s depth=%d lbase=0x%lx span=0x%lx\n",
               execfn ? execfn : "?", g_elf_depth, (unsigned long)lbase,
               (unsigned long)img_span);

    /* ring3 层: 先备好蹦床页, 再重定位 —— 重定位期就要把外部符号绑到它上面。
       蹦床页从镜像区分配(一页一窗), 内容在 kernel CR3 下按恒等地址写入,
       之后由 pt_create_app_space 以 U=1 映射进本层私有页表。
       带 PT_INTERP 的动态程序不走 .aua 重定位, 也就不需要蹦床。 */
    g_reloc_thunk_depth = -1;
    if (ring3 && !has_interp) {
        int d = g_elf_depth;
        if (d < 0 || d >= PROG_DEPTH_MAX) ELF_RUN_FAIL(-1);
        if (mm_dyn_alloc(0x1000, 3 /*镜像*/, sched_current_tid(),
                         &thunk_lo, &thunk_hi) != 0) {
            printk("[RING3] 蹦床窗无位 -> 无法进入 ring3: %s\n", execfn ? execfn : "?");
            ELF_RUN_FAIL(ELF_RC_ADDR);
        }
        prog_ctx()->thunk_win_lo[d] = thunk_lo;
        prog_ctx()->thunk_win_hi[d] = thunk_hi;
        g_thunk_page[d] = thunk_lo;
        g_thunk[d].n = 0;
        memset((void *)(uintptr_t)thunk_lo, 0xC3, 0x1000);   /* 未用槽 = ret */
        g_reloc_thunk_depth = d;
    }
    entry = elf_validate_load(d, size, lbase, has_interp, img_lo, img_hi);
    g_reloc_thunk_depth = -1;
    if (!entry) ELF_RUN_FAIL(-1);
    /* prog_entry 恒为主程序入口。动态链接时 AT_ENTRY 必须填它（Linux 约定：
       ld.so 完成自身重定位后自行跳转到 AT_ENTRY），而 entry 被改写为解释器入口
       作为【跳转起点】。两者混用会让 ld.so 跳到自身而非程序。 */
    const uint64_t prog_entry = entry;

    /* 【linuxelf】有解释器: 载入 ld.so 并改跳它的入口（Linux 约定）。
       失败时【明确拒绝】而不是回退到直接跳主程序入口 ——
       那样会跳进一段没有做过任何动态重定位的代码里，行为不可预测。
       解释器基址下限 = 主程序段末尾(转成绝对地址)，天然不重叠。 */
    if (has_interp) {
        uint64_t ie = 0;
        int ir = elf_load_interp(interp_path, meta->place_attempt,
                                 &interp_base, &ie, &interp_lo, &interp_hi);
        if (ir != 0) ELF_RUN_FAIL(ir == ELF_RC_ADDR ? ELF_RC_ADDR : -1);
        entry = ie;
        /* 解释器窗登记到本任务本层：强杀/退出时由 prog_release_layer 按记录归还。 */
        int is = g_elf_depth;
        if (is >= 0 && is < PROG_DEPTH_MAX) {
            prog_ctx()->interp_win_lo[is] = interp_lo;
            prog_ctx()->interp_win_hi[is] = interp_hi;
        }
    }

    /* AT_PHDR 必须指向【程序映像内】的 phdr(lbase + e_phoff), 不能给内核 .bss 里的副本(内容同、地址语义错):
       glibc 靠 "AT_PHDR == 各 link_map 的 l_phdr" 识别主程序, 副本地址永远匹配不上 ⇒ 主程序不进 link_map 链,
       之后所有"主程序相关指针"都是未重定位垃圾(实测 ld.so 发出 brk 正常返回后崩在 add %rax,0x8(%rdx), 非规范地址 → #GP)。
       副本仍保留作兜底: phdr 区间不落在任何已加载 PT_LOAD 内(畸形但不算太坏的 ELF)时, 退回副本以保证内容可读。 */
    if (size >= sizeof(Elf64_Ehdr)) {
        const Elf64_Ehdr *eh0 = (const Elf64_Ehdr *)d;
        size_t phb = (size_t)eh0->e_phnum * eh0->e_phentsize;
        /* 此处 e_phoff/e_phnum/e_phentsize 已由 elf_validate_load 校验过；
           仍保留长度判断作为第二道保险（防将来校验逻辑被改动）。 */
        if (eh0->e_phoff <= size &&
            phb <= size - eh0->e_phoff &&
            sizeof(Elf64_Ehdr) + phb <= sizeof(g_auxv_hdr)) {
            /* 先无条件把内容备进副本（兜底用） */
            memcpy(g_auxv_hdr, d, sizeof(Elf64_Ehdr));
            memcpy(g_auxv_hdr + sizeof(Elf64_Ehdr), d + eh0->e_phoff, phb);
            auxv_phdr = (long)(uintptr_t)(g_auxv_hdr + sizeof(Elf64_Ehdr));
            /* 再判断 phdr 区间是否真的落在某个 PT_LOAD 内；是则改用真实地址 */
            uint64_t ph_lo = lbase + eh0->e_phoff;
            uint64_t ph_hi = ph_lo + phb;          /* phb 已在上面被乘法算出, 溢出由 validate 把关 */
            if (ph_lo < ph_hi) {
                for (int i = 0; i < eh0->e_phnum; i++) {
                    const Elf64_Phdr *ph = (const Elf64_Phdr *)(d + eh0->e_phoff +
                                                  (uint64_t)i * eh0->e_phentsize);
                    if (ph->p_type != 1) continue;          /* PT_LOAD */
                    uint64_t s_lo = lbase + ph->p_vaddr;
                    uint64_t s_hi = s_lo + ph->p_filesz;
                    if (ph_lo >= s_lo && ph_hi <= s_hi) {
                        auxv_phdr = (long)(uintptr_t)ph_lo;
                        break;
                    }
                }
            }
            auxv_phent = eh0->e_phentsize;
            auxv_phnum = eh0->e_phnum;
        }
    }
    snprintf(g_auxv_execfn, sizeof(g_auxv_execfn), "%s", execfn);
    for (int i = 0; i < 16; i++) g_auxv_random[i] = (uint8_t)(i * 7 + 1);

    /* 栈窗/堆窗由单一分配源(地址空间.c)分配: 窗间强制留隔离页, 两进程的窗在构造上不可能相交
       (旧实现按 base+固定偏移算, 必然重叠)。换址重试: attempt 同时作用于镜像/栈/堆, 整组窗一起换位置。 */
    {
        uint32_t tid = sched_current_tid();
        if (mm_dyn_alloc_attempt(meta->stack_size, 1 /*栈*/, tid,
                                 meta->place_attempt, &stk_lo, &stk_hi) != 0) {
            stk_lo = 0;
            printk("[ELF] 栈窗无位(attempt=%u) → 换址重试 %s\n",
                   meta->place_attempt, execfn ? execfn : "?");
            ELF_RUN_FAIL(ELF_RC_ADDR);
        }
        /* 栈窗一拿到就登记：后面堆窗失败时统一清理入口才看得到它，否则漏回收。 */
        int ws = g_elf_depth;
        if (ws >= 0 && ws < PROG_DEPTH_MAX) {
            prog_ctx()->stk_win_lo[ws] = stk_lo;
            prog_ctx()->stk_win_hi[ws] = stk_hi;
        }
        /* 堆窗：优先元数据声明的 heap_size，动态区不够就逐级降档；
           一档都拿不到则换址重试（不静默缩水，也不直接判死）。 */
        uint64_t hsz[5] = { meta->heap_size, meta->heap_size / 2,
                            meta->heap_size / 4, 0x00400000ULL, 0x00200000ULL };
        for (unsigned wi = 0; wi < sizeof(hsz) / sizeof(hsz[0]); wi++) {
            if (hsz[wi] < 0x200000ULL) hsz[wi] = 0x200000ULL;
            if (mm_dyn_alloc_attempt(hsz[wi], 2 /*堆*/, tid, meta->place_attempt,
                                     &hpb_lo, &hpb_hi) == 0) break;
            hpb_lo = 0;
        }
        if (!hpb_lo) {
            printk("[ELF] 堆窗无位(attempt=%u 动态区已满) → 换址重试 %s\n",
                   meta->place_attempt, execfn ? execfn : "?");
            ELF_RUN_FAIL(ELF_RC_ADDR);
        }
        if (ws >= 0 && ws < PROG_DEPTH_MAX) {
            prog_ctx()->hpb_win_lo[ws] = hpb_lo;
            prog_ctx()->hpb_win_hi[ws] = hpb_hi;
        }
    }
    char *stack = (char *)stk_hi;
    /* 清应用实际使用的栈顶段 [stk_hi-stack_size, stk_hi)：窗可能被分配器向上取整，
       旧写法清的是窗底，真正当栈用的高段反而留着上一个窗的残留。 */
    memset((void *)(uintptr_t)(stk_hi - meta->stack_size), 0, meta->stack_size);
    char *sp = stack;
    /* 允许 argc==0：自动补 argv[0]=execfn, 让 crt0 始终拿到有效程序名 */
    int real_argc = argc;
    const char *real_argv[PROG_ARGV_MAX];
    if (argc == 0 || !argv) {
        real_argc = 1;
        real_argv[0] = execfn ? execfn : "";
    } else {
        /* argv 条目允许为 NULL（任务化调用方会传），按空串处理，避免 strlen(NULL) */
        for (int i = 0; i < argc; i++) real_argv[i] = argv[i] ? argv[i] : "";
    }
    /* 把 argv 字符串拷贝到用户栈，argv[] 必须指向用户可访问地址 */
    size_t argv_str_len[PROG_ARGV_MAX] = {0};
    size_t total_argv_len = 0;
    for (int i = 0; i < real_argc; i++) {
        argv_str_len[i] = strlen(real_argv[i]) + 1;
        total_argv_len += argv_str_len[i];
    }
    /* 栈窗只有 1MB: argv 字符串 + argv[] 指针 + auxv 必须在窗内。
       原实现直接 sp -= total_argv_len, 超长 argv 会把栈指针推到窗外, 随后向别的应用/内核低地址写入。 */
    {
        size_t need = total_argv_len + (size_t)(real_argc + 48) * sizeof(long);
        if (need > (size_t)meta->stack_size) {
            printk("[ELF] argv 过大(%lu 字节, 栈窗 %lu) → 拒绝\n",
                   (unsigned long)need, (unsigned long)meta->stack_size);
            ELF_RUN_FAIL(-1);
        }
    }
    sp -= total_argv_len;
    /* 应用栈错位 1 字节: argv 字符串总长可能是奇数("as/桌面.aua" = 15 字节), 令 sp 相对 16 字节边界错位,
       之后每次减 8 仍是错位 ⇒ 应用栈上每个对象地址都偏移奇数字节(实测 GC 结构体 0x9fffce9, 随后 #PF CR2=0x100000000)。
       gcc 按 ABI 假设对齐, 可能生成 movaps 对齐访存。故拷完字符串后向下对齐到 16 字节(字符串在其上方, 不受影响)。 */
    sp = (char *)((uintptr_t)sp & ~(uintptr_t)0xF);
    char *str_p = sp;
    const char *argv_ptrs[PROG_ARGV_MAX];
    for (int i = 0; i < real_argc; i++) {
        memcpy(str_p, real_argv[i], argv_str_len[i]);
        argv_ptrs[i] = str_p;
        str_p += argv_str_len[i];
    }

    /* 入口栈对齐必须是【常量】, 不能随 argc 变化(SysV AMD64: 入口 rsp 指向 argc 且 16 字节对齐)。
       从 16 对齐的 sp 起压 auxv(20 对)+envp NULL+argv NULL+argv[argc]+argc ⇒ N=43+argc 个字,
       N 为奇即错位 ⇒ real_argc 为偶数时错位 8 字节(带参启动 real_argc=2 必然踩中, 之后任何 movaps 都 #GP)。
       根治: 偶 argc 时补 1 个字, 放在 AT_NULL 之上(glibc 自 argc 向上读到 AT_NULL 即停, 不会读到补位槽)。 */
    if ((real_argc % 2) == 0) {
        sp -= sizeof(long);
        *(long *)sp = 0;          /* 对齐补位(位于 AT_NULL 之上, 语义上不可达) */
    }
    /* auxv（从高到低压入，glibc 从低往高读）——AT_NULL 结尾在最底 */
    snprintf(g_auxv_platform, sizeof(g_auxv_platform), "x86_64");
    sp -= sizeof(long); *(long *)sp = 0;                      /* AT_NULL */
    sp -= sizeof(long); *(long *)sp = 0;
    sp -= sizeof(long); *(long *)sp = 0;                      /* AT_HWCAP2=26 */
    sp -= sizeof(long); *(long *)sp = 26;
    sp -= sizeof(long); *(long *)sp = (long)g_auxv_execfn;    /* AT_EXECFN=31 */
    sp -= sizeof(long); *(long *)sp = 31;
    sp -= sizeof(long); *(long *)sp = (long)g_auxv_random;    /* AT_RANDOM=25 */
    sp -= sizeof(long); *(long *)sp = 25;
    sp -= sizeof(long); *(long *)sp = 0;                      /* AT_SECURE=23 */
    sp -= sizeof(long); *(long *)sp = 23;
    sp -= sizeof(long); *(long *)sp = 0;                      /* AT_EGID=14 */
    sp -= sizeof(long); *(long *)sp = 14;
    sp -= sizeof(long); *(long *)sp = 0;                      /* AT_GID=13 */
    sp -= sizeof(long); *(long *)sp = 13;
    sp -= sizeof(long); *(long *)sp = 0;                      /* AT_EUID=12 */
    sp -= sizeof(long); *(long *)sp = 12;
    sp -= sizeof(long); *(long *)sp = 0;                      /* AT_UID=11 */
    sp -= sizeof(long); *(long *)sp = 11;
    sp -= sizeof(long); *(long *)sp = (long)g_auxv_platform;  /* AT_PLATFORM=15(原误写 17) */
    sp -= sizeof(long); *(long *)sp = 15;
    sp -= sizeof(long); *(long *)sp = 100;                    /* AT_CLKTCK=17 = USER_HZ(100) */
    sp -= sizeof(long); *(long *)sp = 17;
    sp -= sizeof(long); *(long *)sp = 0;                      /* AT_HWCAP=16（无特性→glibc 用基础实现） */
    sp -= sizeof(long); *(long *)sp = 16;
    sp -= sizeof(long); *(long *)sp = 0;                      /* AT_FPUCW=18 */
    sp -= sizeof(long); *(long *)sp = 18;
    sp -= sizeof(long); *(long *)sp = 0;                      /* AT_FLAGS=8 */
    sp -= sizeof(long); *(long *)sp = 8;
    /* AT_BASE=7 解释器(ld.so)加载基址。
       【linuxelf】静态 .aua 为 0(无解释器)；动态链接时填 interp_base ——
       ld.so 用它与自己反推出的 l_addr 交叉校验，填错会直接 abort。 */
    sp -= sizeof(long); *(long *)sp = (long)interp_base;
    sp -= sizeof(long); *(long *)sp = 7;
    /* AT_ENTRY=9 【linuxelf】必须填【主程序】入口(prog_entry)，不是解释器入口。
       Linux 约定：AT_ENTRY 是"程序自己的入口"，ld.so 初始化完成后跳它；
       解释器入口只是内核的跳转起点。 */
    sp -= sizeof(long); *(long *)sp = (long)prog_entry;
    sp -= sizeof(long); *(long *)sp = 9;
    sp -= sizeof(long); *(long *)sp = 4096;                   /* AT_PAGESZ=6 */
    sp -= sizeof(long); *(long *)sp = 6;
    sp -= sizeof(long); *(long *)sp = auxv_phnum;             /* AT_PHNUM=5 */
    sp -= sizeof(long); *(long *)sp = 5;
    sp -= sizeof(long); *(long *)sp = auxv_phent;             /* AT_PHENT=4 */
    sp -= sizeof(long); *(long *)sp = 4;
    sp -= sizeof(long); *(long *)sp = auxv_phdr;              /* AT_PHDR=3 */
    sp -= sizeof(long); *(long *)sp = 3;
    /* envp 空 */
    sp -= sizeof(char *); *(char **)sp = NULL;
    /* argv */
    sp -= sizeof(char *); *(char **)sp = NULL;               /* argv 结束 */
    for (int i = real_argc - 1; i >= 0; i--) {
        sp -= sizeof(char *); *(char **)sp = (char *)argv_ptrs[i];
    }
    sp -= sizeof(long); *(long *)sp = real_argc;             /* argc */

    /* 最外层进入前保存内核 TLS 基址(退出/异常时由 prog_on_exit_cleanup 恢复) */
    if (g_elf_depth == 0) prog_save_kernel_tls();
    g_brk = hpb_lo;                           /* 堆窗下界 = 分配器给出的起点 */
    /* 堆窗上下界成对保存：brk/mmap 只在这对界内工作，退出时按同一对界归还 */
    prog_ctx()->heap_base = hpb_lo;
    prog_ctx()->heap_ceil_set = hpb_hi;

    /* 本实例的私有页表: 建表放在"进入本层记账"之前 —— 失败时只需归还两个动态窗,
       不必回滚深度/返回点(回滚漏一步就会让父层跳到别人的返回点)。
       keep/attr 逐段登记各镜像段 + 栈窗 + 堆窗(取"外包区间"会把别的应用的段一起圈进来, 窄化失效);
       attr 位见 Aura内核唯一总契约头.h: 1=对 ring3 开放, 2=来自用户动态区; 建表失败 = 放弃装载(绝不退回内核主页表跑)。 */
    uint64_t app_pml4 = 0;
    {
        extern uint64_t pt_create_app_space(const uint64_t *keep, const uint64_t *attr,
                                            int keep_cnt, uint64_t drop_lo, uint64_t drop_hi);
        uint64_t keep[ELF_SEG_MAX * 2 + 4];  /* 段 + 解释器 + 栈 + 堆 + 蹦床 的区间表 */
        uint64_t attr[ELF_SEG_MAX + 2];
        int keep_cnt = 0;

        const Elf64_Ehdr *eh = (const Elf64_Ehdr *)d;
        /* 段数必须在登记前判：旧上限 12 把第 13 段起静默丢在 keep 外,
           窄化摘页后"装载成功"却在执行到该段时 #PF。 */
        int seg_cap = ELF_SEG_MAX - (interp_lo ? 1 : 0) - 2 - (thunk_lo ? 1 : 0);
        int nload = elf_count_load(d, size);
        if (nload > seg_cap) {
            printk("[ELF] PT_LOAD 段数 %d 超过可登记上限 %d → 拒绝 %s\n",
                   nload, seg_cap, execfn ? execfn : "?");
            ELF_RUN_FAIL(-1);
        }
        for (int i = 0; i < eh->e_phnum; i++) {
            const Elf64_Phdr *ph = (const Elf64_Phdr *)(d + eh->e_phoff +
                                          (uint64_t)i * eh->e_phentsize);
            if (ph->p_type != 1) continue;          /* PT_LOAD */
            uint64_t s = lbase + ph->p_vaddr;
            uint64_t e = s + ph->p_memsz;
            if (e <= s) continue;
            /* keep 窗口必须按【4KB 页】向外取整：消费端(pt_narrow_range / pt_map_4k_into)
               以页为粒度判定"这一页属不属于本进程"，传未对齐的 [s,e) 会让包含段首/段尾的
               那一页被判成别人的页 —— 窄化时被摘成未映射、4K 映射时又被 `v < k_lo` 跳过，
               两条路都不覆盖 ⇒ ring3 一访段头就 #PF（装载日志却完全正常）。
               页内多映射的余量无害：段本身的界仍由 ELF 的 p_memsz 表达。 */
            uint64_t ps = s & ~0xFFFULL;
            uint64_t pe = (e + 0xFFFULL) & ~0xFFFULL;
            if (pe <= ps) continue;                 /* 回绕(理论上已被 e<=s 挡住) */
            keep[keep_cnt * 2]     = ps;
            keep[keep_cnt * 2 + 1] = pe;
            /* 镜像段来自镜像区（不是用户动态区）：只带 USER 位，
               否则页表会按动态区边界校验并拒绝建表。 */
            attr[keep_cnt] = (uint64_t)(ring3 ? 1 : 0);
            keep_cnt++;
        }
        if (interp_lo) {
            /* 解释器独占窗必须登记：否则它的页会被"窄化"摘掉（执行 ld.so 即 #PF）。 */
            keep[keep_cnt * 2]     = interp_lo;
            keep[keep_cnt * 2 + 1] = interp_hi;
            attr[keep_cnt] = (uint64_t)(ring3 ? 1 : 0);
            keep_cnt++;
        }
        {
            keep[keep_cnt * 2]     = stk_lo;
            keep[keep_cnt * 2 + 1] = stk_hi;
            /* PT_KEEP_DYN = 用户动态区；PT_KEEP_STACK = 栈窗。
               dynmap=1 时栈窗必须保持 VA=PA：内核在应用栈上执行且装载子应用
               会切 CR3，解耦栈会让切表前后的同一 VA 指向不同物理页。 */
            attr[keep_cnt] = PT_KEEP_DYN | PT_KEEP_STACK | (uint64_t)(ring3 ? 1 : 0);
            keep_cnt++;
        }
        {
            keep[keep_cnt * 2]     = hpb_lo;
            keep[keep_cnt * 2 + 1] = hpb_hi;
            attr[keep_cnt] = 2 | (uint64_t)(ring3 ? 1 : 0);
            keep_cnt++;
        }
        if (thunk_lo) {
            /* 蹦床页: 镜像区身份映射, 必须 U=1(CPL3 要取指执行) */
            keep[keep_cnt * 2]     = thunk_lo;
            keep[keep_cnt * 2 + 1] = thunk_hi;
            attr[keep_cnt] = (uint64_t)(ring3 ? 1 : 0);
            keep_cnt++;
        }

        extern uint64_t pt_app_arena_lo(void);
        extern uint64_t user_dyn_arena_hi(void);
        app_pml4 = pt_create_app_space(keep, attr, keep_cnt,
                                       pt_app_arena_lo(), user_dyn_arena_hi());
        if (app_pml4 == PT_CREATE_ABORT) {
            printk("[ELF] 私有地址空间建立失败(页表资源/映射, attempt=%u) → 重试无用 %s\n",
                   meta->place_attempt, execfn ? execfn : "?");
            ELF_RUN_FAIL(ELF_RC_PT);
        }
        if (!app_pml4) {
            printk("[ELF] 私有地址空间建立失败(地址窗冲突, attempt=%u) → 换址重试 %s\n",
                   meta->place_attempt, execfn ? execfn : "?");
            ELF_RUN_FAIL(ELF_RC_ADDR);
        }
        int slot = g_elf_depth;                    /* 本层（尚未递增） */
        if (slot >= 0 && slot < PROG_DEPTH_MAX) {
            prog_ctx()->mm_root[slot] = app_pml4;
            prog_ctx()->ring3_plan[slot] = (uint32_t)ring3;
            prog_ctx()->entered_ok[slot] = 0;
        }
    }
    g_elf_depth++;
    g_app_entry_sp = sp;                       /* 诊断用 */
    /* 继承父层 cwd(顶层用默认值) —— 独立命令包据此解析相对路径 */
    {
        int d = g_elf_depth - 1;
        if (d >= 0 && d < PROG_DEPTH_MAX) {
            const char *src = (d > 0 && g_prog_cwd[d - 1][0])
                              ? g_prog_cwd[d - 1] : PROG_CWD_DEFAULT;
            strncpy(g_prog_cwd[d], src, PROG_CWD_MAX - 1);
            g_prog_cwd[d][PROG_CWD_MAX - 1] = '\0';
            /* 登记本层应用 —— 保留完整路径(如 cm/Aura终端tty.aua, ps 可显示模块所在位置),
               并记录启动时刻(用于真实运行时间)。原实现只存 execfn 末段。 */
            {
                int n = 0;
                while (execfn && execfn[n] && n < APP_NAME_MAX - 1) { g_app_name[d][n] = execfn[n]; n++; }
                g_app_name[d][n] = '\0';
                prog_ctx()->start_ms[d] = sys_uptime_ms();
                g_app_active[d] = 1;
            }
        }
    }
    /* 保存本层返回点/堆基址(嵌套时父层值入栈, 退出或异常隔离后恢复) */
    if (g_state_sp < PROG_DEPTH_MAX) {
        struct prog_ctx *c = prog_ctx();
        g_brk_stack[g_state_sp]     = saved_brk;
        /* 父层堆窗也要入栈：否则内层应用退出后父层拿到的是内层的堆窗（越界误报） */
        c->heap_base_stack[g_state_sp] = saved_heap_base;
        c->heap_ceil_stack[g_state_sp] = saved_heap_ceil;
        /* 父层返回点取【本任务 ctx】而非全局 —— 全局可能已被其它任务覆盖 */
        g_ret_rsp_stack[g_state_sp] = c->top_ret_rsp;
        g_ret_rip_stack[g_state_sp] = c->top_ret_rip;
        g_ret_rbp_stack[g_state_sp] = c->top_ret_rbp;
        g_state_sp++;
    }


    /* ring3 分叉: 路径匹配 filter 的已迁移应用经 iretq 以 CPL3 进入;
       其余应用(含未迁移的终端模块)走下面的 ring0 jmp 路径, 行为不变。 */
    /* 首次切走前记下真正的内核 CR3(见下方 g_kern_pml4_phys 的定义) */

    /* 进入应用的 CR3 切换必须【原子】：父层栈在自己子表的窄化区域里已被摘掉，
       先切 CR3 再换栈，中间任何一次压栈都会 #PF→#DF。实际切换在下方入口块内完成。 */

    /* 进入应用前归还包缓冲: 段已拷贝、argv 在用户栈、AT_PHDR 指向镜像窗或 ctx 副本,
       运行期不再引用包缓冲。保留到退出会让后续大块分配无法复用(实测桌面帧缓冲踩踏)。 */
    loader_buf_release_at_entry(buf_base);

    /* 返回点记录: exit 长跳回 1:（本段汇编末尾）。首次入口紧随其后, 用 per-层标记守卫 ——
       返回点与首次入口共用同一段 C, 没有标记的话应用退出后会把入口再执行一遍。 */
    __asm__ __volatile__(
        "mov %%rsp, g_prog_ret_rsp(%%rip)\n"
        "mov %%rbp, g_prog_ret_rbp(%%rip)\n"
        "lea 1f(%%rip), %%rax\n"
        "mov %%rax, g_prog_ret_rip(%%rip)\n"
        "call prog_ret_capture\n"               /* 把本层返回点存入本任务 ctx(并发防覆盖) */
        "1:\n"
        :
        :
        : "rax", "memory");

    {
        int d = g_elf_depth - 1;
        if (d >= 0 && d < PROG_DEPTH_MAX && !prog_ctx()->entered_ok[d]) {
            prog_ctx()->entered_ok[d] = 1;
            if (prog_ctx()->ring3_plan[d]) {
                /* TSS.rsp0 必须在进入 CPL3 之前设好，否则首次中断会在无效 rsp0 上压栈 */
                extern void tss_set_rsp0(uint64_t rsp0);
                extern uint64_t ring3_kstack_top(void);
                extern void arch_enter_user(uint64_t entry, uint64_t sp);
                tss_set_rsp0(ring3_kstack_top());
                /* syscall 入口用它区分 CPL3/CPL0 来源（见 aura_syscall_entry 注释） */
                g_ring3_stk_lo = stk_lo;
                g_ring3_stk_hi = stk_hi;
                printk("[RING3] 私有页表 CR3=%lx entry=%lx sp=%lx\n",
                       (unsigned long)app_pml4, (unsigned long)entry, (unsigned long)sp);
                /* 关中断 → 过渡栈 → 子 CR3 → 子栈 → 开中断；之后才允许压栈/C 调用 */
                __asm__ __volatile__(
                    "cli\n"
                    "mov %1, %%rsp\n"
                    "mov %0, %%cr3\n"
                    "mov %2, %%rsp\n"
                    "sti\n"
                    :
                    : "r"(app_pml4), "r"((void *)(uintptr_t)((uint64_t)g_xstack + sizeof(g_xstack))),
                      "r"(sp)
                    : "memory");
                g_ring3_active = 1;               /* syscall 入口据此切换内核栈 */
                arch_enter_user((uint64_t)entry, (uint64_t)sp);
                /* 不会返回 */
            } else {
                /* ring0 路径：同一原子切换后 jmp；sti 的延迟槽正好落在 jmp 之后，
                   应用第一条指令执行时中断才真正打开。 */
                if (g_boot_clear_pending) {           /* 同 ring3 分支: 开机首帧清屏 */
                    extern void fbcon_clear(void);
                    g_boot_clear_pending = 0;
                    fbcon_clear();
                }
                __asm__ __volatile__(
                    "cli\n"
                    "mov %3, %%rsp\n"
                    "mov %0, %%cr3\n"
                    "mov %2, %%rsp\n"
                    "xor %%ebp, %%ebp\n"
                    "sti\n"
                    "jmp *%1\n"
                    :
                    : "r"(app_pml4), "r"((void *)(uintptr_t)entry), "r"(sp),
                      "r"((void *)(uintptr_t)((uint64_t)g_xstack + sizeof(g_xstack)))
                    : "memory");
            }
        }
    }

    /* 统一清理——正常 exit、异常隔离、Ctrl+Alt+Q 终止都汇聚到这里 */
    g_elf_depth--;
    /* 退出本层: 切回父层地址空间 + 回收页表页 + 归还四窗，全部经 prog_release_layer。
       ★ 必须【先切回、再回收】: 回收后若 CR3 还指着那张表, 下一次访存即 #PF。
       ★ 切回目标是【父层】的表(嵌套时父层应用也有私有表), 不是内核主页表 —— 否则内层退出后外层突然失去地址空间。
       ★ 用 pt_kernel_pml4_phys()(启动早期记下), 不用 pt_kernel_root() —— 后者返回当前 CR3, 此刻已是应用私有表。 */
    {
        struct prog_ctx *c = prog_ctx();
        int slot = g_elf_depth;                       /* 本层（g_elf_depth 已递减） */
        uint64_t mine = (slot >= 0 && slot < PROG_DEPTH_MAX) ? c->mm_root[slot] : 0;
        uint64_t parent = (slot > 0) ? c->mm_root[slot - 1] : 0;
        if (!parent) parent = pt_kernel_pml4_phys();
        if (mine) pt_switch(parent);                  /* 嵌套时恢复父层私有表 */
        /* 退出的是 ring3 层 ⇒ 清栈窗标记，否则此后任何 CPL0 任务的 syscall
           只要 RSP 恰好落在这段（已释放的）地址上就会被误判成 CPL3。 */
        if (slot >= 0 && slot < PROG_DEPTH_MAX && c->ring3_plan[slot]) {
            g_ring3_stk_lo = g_ring3_stk_hi = 0;
            g_ring3_active = 0;
        }
        prog_release_layer(c, slot, mine, parent);
        interp_lo = 0; interp_hi = 0;
    }
    if (g_elf_depth >= 0 && g_elf_depth < PROG_DEPTH_MAX)
        g_app_active[g_elf_depth] = 0;     /* 注销本层应用(ps 真实视图) */
    if (g_state_sp > 0) {
        g_state_sp--;
        g_brk = g_brk_stack[g_state_sp];                    /* 恢复父实例堆基址 */
        prog_ctx()->heap_base = prog_ctx()->heap_base_stack[g_state_sp];
        prog_ctx()->heap_ceil_set = prog_ctx()->heap_ceil_stack[g_state_sp];
        g_prog_ret_rsp = g_ret_rsp_stack[g_state_sp];       /* 恢复父层返回点(嵌套防串层) */
        g_prog_ret_rip = g_ret_rip_stack[g_state_sp];
        g_prog_ret_rbp = g_ret_rbp_stack[g_state_sp];
        prog_ret_capture();      /* 阶段①: 本任务"最内层"此刻变为父层, 同步 per-task 副本 */
    }
    if (g_app_crashed) {                       /* 应用异常/Ctrl+Alt+Q 终止: 返回失败码 */
        g_app_crashed = 0;
        return -2;
    }
    return 0;
}

/* 运行一个静态 ELF 文件（从路径读入内存后执行）。见 elf_run_buffer。 */
int elf_run_argv(const char *path, int argc, const char **argv) {
    uint32_t size = 0;
    uint8_t *d = elf_read_all(path, &size);
    if (!d) { printk("[ELF] 读取失败: %s\n", path); return -1; }
    /* 裸 ELF 路径同样要登记在途缓冲: 崩溃长跳时才能被 release 回收。 */
    loader_buf_track(d);
    struct app_load_meta meta;
    app_meta_defaults(&meta);                  /* 裸 ELF 无元数据：全默认 */
    int rc = -1;
    /* 地址窗冲突不是"这个应用坏了"：4 个不同起点(0/¼/½/¾)重装，都无位才判失败。 */
    for (uint32_t 试 = 0; 试 < 4; 试++) {
        meta.place_attempt = 试;
        rc = elf_run_buffer(d, size, path, argc, argv, &meta, d);
        if (rc != ELF_RC_ADDR) break;
        printk("[ELF] 地址窗冲突: 换址重试(%u/4) %s\n", 试 + 1, path);
    }
    if (rc == ELF_RC_ADDR || rc == ELF_RC_PT) rc = -1;
    if (loader_buf_untrack_own(d)) kfree(d);   /* release 已释放过则不再二次释放 */
    return rc;
}

/* ==================== .aua 自描述执行包 ====================
   格式: 12B 头部(魔数 "AURA"(4) | ver(u8) | meta_len(u32 LE) | reserved(3)) + 元数据文本(key=value\n...) + 内嵌 ELF64。
   加载时剥壳、定位内嵌 ELF 交给 elf_run_buffer, 无需硬编码路径; 元数据: name/display/icon/color/version/deps。 */

/* .aua 包头部 (12 字节): "AURA"(4) | ver(u8) | meta_len(u32 LE) | reserved(3) */
#define AURA_MAGIC    "AURA"
#define AURA_HDR_SIZE 12

typedef struct __attribute__((packed)) {
    char   magic[4];      /* "AURA" */
    uint8_t  ver;         /* 版本, 当前 1 */
    uint32_t meta_len;    /* 元数据文本字节数 (小端) */
    uint8_t  reserved[3];
} aura_header_t;

/* 解析 .aua 元数据文本, 把需要展示的字段拷出。
 * out_display: 中文显示名 (调用方约定 >=32B); out_icon: 内置图标 type; out_color: ARGB。
 * 返回: 0=解析成功并至少拿到 display, <0=包无效或读取失败 */
int aura_read_meta(const char *path, char *out_display, int *out_icon, uint32_t *out_color) {
    uint32_t size = 0;
    uint8_t *d = elf_read_all(path, &size);
    if (!d) { printk("[AURA] 读取失败: %s\n", path); return -1; }
    if (size == 0) {
        printk("[AURA] 读取内容为空(0 字节): %s\n", path);
        kfree(d);
        return -1;
    }
    if (size < AURA_HDR_SIZE) {
        printk("[AURA] 读取内容过短(%u 字节): %s\n", (unsigned)size, path);
        kfree(d);
        return -1;
    }
    if (memcmp(d, AURA_MAGIC, 4) != 0) {
        printk("[AURA] 非 .aua 包(魔数不符): %s\n", path);
        kfree(d);
        return -1;
    }
    const aura_header_t *h = (const aura_header_t *)d;
    uint32_t meta_len = h->meta_len;
    /* 减法形式: meta_len 可接近 2^32, 原判据 AURA_HDR_SIZE + meta_len
       会回绕成小值而放行, 随后 d[12+p] 一路越界读。 */
    if (meta_len > size - AURA_HDR_SIZE) {
        printk("[AURA] 元数据越界 meta_len=%u size=%u: %s\n",
               (unsigned)meta_len, (unsigned)size, path);
        kfree(d);
        return -1;
    }
    /* 逐行解析 key=value */
    char line[256];
    uint32_t p = 0;
    if (out_display) out_display[0] = '\0';
    if (out_icon) *out_icon = -1;
    if (out_color) *out_color = 0;
    while (p < meta_len) {
        uint32_t lp = 0;
        /* 行分隔符支持 '\n' 与 ';' (封包时两者皆可) */
        while (p < meta_len &&
               d[AURA_HDR_SIZE + p] != '\n' &&
               d[AURA_HDR_SIZE + p] != ';' &&
               lp < sizeof(line) - 1) {
            line[lp++] = (char)d[AURA_HDR_SIZE + p];
            p++;
        }
        line[lp] = '\0';
        if (p < meta_len) p++; /* 跳过 '\n' 或 ';' */
        char *eq = strchr(line, '=');
        if (!eq) continue;
        *eq = '\0';
        const char *key = line;
        const char *val = eq + 1;
        if (out_display && strcmp(key, "display") == 0) {
            /* 调用方缓冲区按注释约定为 >=32B(任务栏 disp[32]), 最多拷 31 字节 + NUL,
               否则 strncpy(255) 会栈溢出破坏返回地址(实测崩溃 RIP=0x10006)。 */
            strncpy(out_display, val, 31);
            out_display[31] = '\0';
        } else if (out_icon && strcmp(key, "icon") == 0) {
            *out_icon = (int)strtoul(val, NULL, 10);
        } else if (out_color && strcmp(key, "color") == 0) {
            *out_color = (uint32_t)strtoul(val, NULL, 16);
        }
    }
    kfree(d);
    return out_display && out_display[0] ? 0 : -1;
}

/* 运行一个 .aua 自描述执行包: 剥壳 → 定位内嵌 ELF → 执行。
   同时支持裸 .elf 路径(魔数不符则回退到 elf_run_argv, 平滑迁移)。返回: 0=成功, <0=失败 */
int run_aura_app(const char *path, int argc, char **argv) {
    uint32_t size = 0;
    uint8_t *d = elf_read_all(path, &size);
    if (!d) { printk("[AURA] 读取失败: %s\n", path); return -1; }
    /* 防泄漏: 登记在途缓冲, 应用异常走长跳时由 loader_buf_release() 释放。
       缺此一步每崩溃一次就永久泄漏一份镜像(busybox 达 2.1MB), 几次后 kmalloc 全失败 ⇒ 任何应用都"读取失败"(已实测复现)。 */
    loader_buf_track(d);
    if (size == 0) {
        printk("[AURA] 读取内容为空(0 字节): %s\n", path);
        loader_buf_untrack_own(d); kfree(d);
        return -1;
    }
    /* 非 .aua 包: 回退到裸 ELF 加载(兼容旧 .elf) */
    if (size < AURA_HDR_SIZE || memcmp(d, AURA_MAGIC, 4) != 0) {
        /* 诊断必须能区分"读 0 字节 / 过短 / 魔数不符 / 脏缓冲"，否则偶发失败
           只能看到同一句话，无法判断坏在读取、转拷还是 VFS 副本。 */
        if (size < 4) {
            printk("[AURA] 读取内容过短(%u 字节, 既非 .aua 也非 ELF): %s\n",
                   (unsigned)size, path);
            loader_buf_untrack_own(d); kfree(d);
            return -1;
        }
        if (memcmp(d, "\x7f" "ELF", 4) != 0) {
            uint32_t m = (uint32_t)d[0] | ((uint32_t)d[1] << 8) |
                         ((uint32_t)d[2] << 16) | ((uint32_t)d[3] << 24);
            printk("[AURA] 魔数不符(既非 .aua 也非 ELF): %s\n", path);
            printk("[AURA] 现场: magic=%x size=%u\n", m, (unsigned)size);
            loader_buf_untrack_own(d); kfree(d);
            return -1;
        }
        struct app_load_meta meta;
        app_meta_defaults(&meta);              /* 裸 ELF 回退：全默认 */
        int rc = -1;
        for (uint32_t 试 = 0; 试 < 4; 试++) {
            meta.place_attempt = 试;
            rc = elf_run_buffer(d, size, path, argc, argv, &meta, d);
            if (rc != ELF_RC_ADDR) break;
            printk("[AURA] 地址窗冲突: 换址重试(%u/4) %s\n", 试 + 1, path);
        }
        if (rc == ELF_RC_ADDR || rc == ELF_RC_PT) rc = -1;
        /* 成功时缓冲已在进入前释放(见 elf_run_buffer), untrack 返回 0; 失败才在此释放。 */
        if (rc != 0) {
            if (loader_buf_untrack_own(d)) kfree(d);
        } else {
            loader_buf_untrack_own(d);
        }
        return rc;
    }
    const aura_header_t *h = (const aura_header_t *)d;
    uint32_t meta_len = h->meta_len;
    /* 减法形式避免 12 + meta_len 回绕; 且必须至少留 4 字节给内嵌 ELF 魔数 ——
       原判据 `elf_off > size` 在 elf_off == size 时放行, 随后 memcmp 读 4 字节越界。 */
    if (meta_len > size - AURA_HDR_SIZE ||
        size - AURA_HDR_SIZE - meta_len < 4) {
        printk("[AURA] 内嵌 ELF 偏移越界 meta_len=%u size=%u: %s\n",
               (unsigned)meta_len, (unsigned)size, path);
        loader_buf_untrack_own(d); kfree(d);
        return -1;
    }
    uint32_t elf_off = AURA_HDR_SIZE + meta_len;
    if (memcmp(d + elf_off, "\x7f" "ELF", 4) != 0) {
        printk("[AURA] 内嵌 ELF 魔数无效 elf_off=%u: %s\n",
               (unsigned)elf_off, path);
        loader_buf_untrack_own(d); kfree(d);
        return -1;
    }
    uint32_t elf_size = size - elf_off;
    struct app_load_meta meta;
    app_meta_parse(d, meta_len, &meta);        /* .aua 元数据：key 驱动，缺省即旧行为 */
    int rc = -1;
    for (uint32_t 试 = 0; 试 < 4; 试++) {
        meta.place_attempt = 试;
        rc = elf_run_buffer(d + elf_off, elf_size, path, argc, argv, &meta, d);
        if (rc != ELF_RC_ADDR) break;
        printk("[AURA] 地址窗冲突: 换址重试(%u/4) %s\n", 试 + 1, path);
    }
    if (rc == ELF_RC_ADDR || rc == ELF_RC_PT) rc = -1;
    if (rc != 0) {
        if (loader_buf_untrack_own(d)) kfree(d);   /* 失败路径只释放一次 */
    } else {
        loader_buf_untrack_own(d);                 /* 成功: 已在进入前释放, 此处仅清栈 */
    }
    return rc;
}

/* run_user_app —— 内核侧便捷入口: 以独立 .aua 用户态应用方式加载运行 as/ 下的软件。
   "应用软件不编译进内核"的运行时桥梁: 桌面/任务栏 launcher 调本函数, 即可把原本静态链入的 app_xxx_main() 换成独立包。
   path: 应用路径(如 "as/LLQYG.aua"); 优先 run_aura_app(自描述包), 裸 .elf 保留回退; 返回 0=成功, <0=失败 */
/* 【第一性原理·根治】用户态程序必须【始终】由调度器调度: 原来在调用者执行流里跑 ⇒ 无 TCB、不受时间片、
   崩溃连带宿主任务。在【入口处】消除这个自由度, 判据只看程序自身运行态:
     · 用户态应用(ring3) → run_app_as_task 建独立任务, launcher 调用即返回;
     · 内核态模块(ring0, 需内核上下文与内核栈) → 宿主内执行(任务化会 #PF)。
   任务体自身跑程序走 run_user_app_body(), 它不任务化, 故不会递归建任务。 */
uint32_t run_app_as_task(const char *path, int argc, const char **argv, int pri);
int      app_task_alive(uint32_t tid);
int      app_task_result(uint32_t tid);
uint32_t 平台_当前核(void);

/* 每核"同步宿主执行流"计数: >0 ⇒ 本核正以非调度任务的执行流跑程序, tick 不得切走。 */
static volatile int g_sync_host_cpu[64];

/* 供时钟 tick 门查询: 本核是否处于同步宿主执行流(与具体程序/路径无关)。 */
int sched_sync_host_active(uint32_t cpu) {
    return (cpu < 64) ? (g_sync_host_cpu[cpu] > 0) : 0;
}

/* 供引导期使用：把本核当前是非调度任务执行流这件事显式告诉
   tick。引导主线在 sched_add_task 之后、进入调度循环之前，本核->当前 为空，
   tick 里的 调度_运行 会直接挑一个任务切走，主线栈就此丢失（实测
   [形态] 创建完成 永远打不出来）。用这对函数把该窗口合上。 */
void sched_sync_host_enter(uint32_t cpu) {
    if (cpu < 64) g_sync_host_cpu[cpu]++;
}
void sched_sync_host_leave(uint32_t cpu) {
    if (cpu < 64 && g_sync_host_cpu[cpu] > 0) g_sync_host_cpu[cpu]--;
}

/* 应用档位：调度器 pri 只影响蓝手内权重与相位，不决定颜色。
   契约：应用任务只落蓝手(FAIR)；颜色只能由 Aura调度引擎.c 的实时准入接口显式改变，加载器永不调用实时准入。 */
enum app_pri_band {
    APP_PRI_DESKTOP = 0,   /* 桌面/init 档 */
    APP_PRI_APP     = 1,   /* 普通应用档 */
};
/* 档位须落在调度器 pri 合法区间 [0,40) */
_Static_assert(APP_PRI_DESKTOP >= 0 && APP_PRI_APP < 40, "应用档位越界");
_Static_assert(APP_PRI_DESKTOP != APP_PRI_APP, "应用档位必须不同");

/* 若此前有应用切到 per-app 窄页表, 先恢复内核完整视图。
   内核必须在完整页表下才能安全读写(段拷贝目标、VFS 里的 .aua 副本、kmalloc 的物理页都不一定在那张窄表里)。
   "加载任何应用前先回内核视图"无条件正确(CR3 已等于目标值时该 mov 是空操作)。 */
static void loader_kernel_pml4(void) {
    if (g_kern_pml4_phys) {
        extern void pt_switch(uint64_t pml4_phys);
        pt_switch(g_kern_pml4_phys);
    }
}

/* 同步宿主执行流：本核 tick 不得切走（见 sched_sync_host_active）。
 *
 * 【Desktop 直启修复】`init=` 指定的程序是"宿主线程"程序，必须走
 * 这里，不能用 run_user_app：后者对 .aua 会任务化并【立即返回 0】，而内核入口
 * 的 init 重载循环把 0 当成"已退出"，于是无间隔地反复启动同一个桌面包，
 * 开机即卡死。抽出来给内核入口专用，与终端 `gui` 的 term_run_sync
 * （run_aura_app）是同一条已被实测可用的路径。 */
int run_user_app_sync(const char *path, int argc, char **argv) {
    uint32_t cpu = 平台_当前核();
    loader_kernel_pml4();
    if (cpu < 64) g_sync_host_cpu[cpu]++;
    int rc = run_aura_app(path, argc, argv);
    if (cpu < 64) g_sync_host_cpu[cpu]--;
    return rc;
}

/* 自检与安全权限 能力分配：系统组件要给 FULL，第三方应用保持受限集。
   系统组件需要的能力：MODULE（加载子应用/命令包）、DEBUG（strace）、
   SVC_REG 等；这些位已从 AURA_CAP_USER 移除，若这里不给 FULL，
   终端执行命令、桌面启动应用、sudo/strace 会立刻被 sec_cap_check 拒绝。
   判定用路径前缀（strstr 返回起点即前缀），避免另造字符串工具。 */
static uint64_t app_caps_for_path(const char *path) {
    if (!path) return AURA_CAP_USER;
    if (strstr(path, "cm/") == path || strstr(path, "as/") == path ||
        strstr(path, "run/") == path || strstr(path, "系统/") == path)
        return AURA_CAP_FULL;
    if (strstr(path, "Aura") || strstr(path, "软件包服务"))
        return AURA_CAP_FULL;
    return AURA_CAP_USER;
}

int run_user_app(const char *path, int argc, char **argv) {
    /* 自检与安全权限 闸门：加载模块需要 AURA_CAP_MODULE。
       返回 -13(EACCES) 而不是 -1：调用方（终端/桌面）用 rc==-1 判定"文件不存在"
       并回退到 BusyBox，用 -1 会把"权限拒绝"误当成"文件缺失"。 */
    {
        TaskTCB *cur = sched_current_task();
        if (cur && sec_cap_check(cur, AURA_CAP_MODULE) != 0) {
            sec_cap_audit(sched_current_tid(), AURA_CAP_MODULE, sec_task_caps(cur));
            return -13;
        }
    }
    loader_kernel_pml4();
    /* 300ms 冷却已彻底移除: 它只是"同一应用被启动 26 次"的止血措施, 根因(事件穿透 + 双击语义)
       已在源头修掉(窗口管理模块.c 的 was_dragging、桌面.c 的 icon_last_click)。
       冷却会误伤合法操作(300ms 内重复启动被静默拒绝, 且返回码与"加载失败"混淆);
       若将来出现新的重复启动路径, 应在【触发源】(事件路由)处修, 不要在此加时间窗。 */
    /* 统一入口: 用户态应用必须先成为调度任务(见上方注释)。 */
    /* 判据只看程序自身运行态:
         用户态应用(ring3) → 需要独立执行环境 ⇒ 任务化;
         内核态模块(ring0) → 需要内核上下文 ⇒ 宿主内执行(任务化会 #PF, 实测 CR2=0x1000001c0)。 */
    int is_kernel_module = (strstr(path, "Aura终端tty.aua") != NULL);
    int is_user_app = !is_kernel_module;
    /* 强制同步加载测试开关(FORCE_TERM): 任务化传的是内核 argv, CPL3 下读不了。 */
    if (is_user_app && !ring3_force_sync_active()) {
        uint32_t atid = run_app_as_task(path, argc, (const char **)argv, APP_PRI_APP);  /* 应用档：只落蓝手 */
        /* 启动即返回: launcher 不等应用结束(同步等待会停摆事件循环, 实测双击即卡死)。
           需要等待的调用方自己等(终端 term_run_app_as_task / 内核入口的 init 任务)。 */
        if (atid) return 0;
        /* 任务化不可用(任务表满/内存不足) → 落回宿主内执行, 可用性不降级 */
    }
    return run_user_app_sync(path, argc, argv);
}

/* 任务体内加载: 本执行流就是该任务的执行体, 直接运行, 不再建新任务
   (app_task_entry / 内核入口的 init 任务用; 程序内部再启动应用仍走 run_user_app)。 */
int run_user_app_body(const char *path, int argc, char **argv) {
    loader_kernel_pml4();
    return run_aura_app(path, argc, argv);
}

/* 兼容旧接口：仅 argv[0] */
int elf_run_file(const char *path) {
    const char *av[1] = { path };
    return run_aura_app(path, 1, (char **)av);
}

/* ==================== 阶段②: 以调度任务方式运行 .aua 应用 ====================
   把"启动应用"变成真正的调度实体: 分配 TID → sched_add_task(任务体调 run_user_app_body)
   → 应用返回后由调度器自动终结回收(bare_trampoline: 入口返回置 任务空)。
   参数在【调用者上下文】立即深拷贝(用户态指针不能跨任务生命周期); 需要等待结束的场景(终端命令)用 app_task_alive(tid) 轮询。 */
#define APP_TASK_SLOTS 16
static uint32_t g_app_task_tid[APP_TASK_SLOTS];
static volatile int g_app_task_alive_f[APP_TASK_SLOTS];
static volatile int g_app_task_rc[APP_TASK_SLOTS];
static uint32_t g_app_tid_next = 2000;      /* 应用任务 TID 段(避开内核固定 TID 1003/1008) */

static int app_task_slot(uint32_t tid) {
    for (int i = 0; i < APP_TASK_SLOTS; i++)
        if (g_app_task_tid[i] == tid) return i;
    return -1;
}
/* 任务是否仍在运行(终端等待命令结束用)。
   完成标记由任务体自己写; 任务被内核强杀(崩溃)时收不到, 故再查一次台账。 */
int app_task_alive(uint32_t tid) {
    int s = app_task_slot(tid);
    if (s < 0 || !g_app_task_alive_f[s]) return 0;
    extern int sched_task_exists(uint32_t tid);
    if (!sched_task_exists(tid)) {
        g_app_task_alive_f[s] = 0;            /* 任务已不在台账: 视为结束 */
        return 0;
    }
    return 1;
}
/* 已结束任务的返回码(run_user_app 的 rc) */
int app_task_result(uint32_t tid) {
    int s = app_task_slot(tid);
    return (s >= 0) ? g_app_task_rc[s] : -1;
}

struct app_task_arg {
    uint32_t tid;
    int      slot;
    int      argc;
    char    *argv[PROG_ARGV_MAX];
    char     path[160];
    char     strs[1];                        /* argv 字符串区(变长) */
};

static void app_task_entry(void *arg) {
    struct app_task_arg *a = (struct app_task_arg *)arg;
    /* 本执行流【就是】该任务的执行体: 直接加载, 不再建新任务(否则无限递归)。
       应用内部再启动应用走 run_user_app, 仍会任务化。 */
    int rc = run_user_app_body(a->path, a->argc, a->argv);
    if (a->slot >= 0 && a->slot < APP_TASK_SLOTS) {
        g_app_task_rc[a->slot] = rc;
        g_app_task_alive_f[a->slot] = 0;      /* 标记结束(调度器随后自动回收任务) */
    }
    kfree(a);                                 /* 参数包由任务自己释放 */
    /* 入口返回 → 调度器自动终结并回收该任务 */
}

/* 把 .aua 应用作为独立调度任务启动。返回 TID(>0); 失败返回 0。
   pri: 应用档位(APP_PRI_*)。颜色契约见 enum app_pri_band。 */
uint32_t run_app_as_task(const char *path, int argc, const char **argv, int pri) {
    if (!path || !*path) return 0;
    /* 越界档位收敛为应用档：颜色不受 pri 影响，这里只防调用方笔误抬高蓝手内权重 */
    if (pri < APP_PRI_DESKTOP || pri > APP_PRI_APP) {
        printk("[TASK] pri=%d 非应用档 → 收敛为 %d\n", pri, (int)APP_PRI_APP);
        pri = APP_PRI_APP;
    }
    if (argc < 0) argc = 0;
    if (argc > PROG_ARGV_MAX) argc = PROG_ARGV_MAX;
    int slot = -1;
    for (int i = 0; i < APP_TASK_SLOTS; i++) if (g_app_task_tid[i] == 0) { slot = i; break; }
    if (slot < 0)                              /* 复用已结束的槽 */
        for (int i = 0; i < APP_TASK_SLOTS; i++) if (!g_app_task_alive_f[i]) { slot = i; break; }
    if (slot < 0) { printk("[TASK] 应用任务表满(%d), 拒绝启动 %s\n", APP_TASK_SLOTS, path); return 0; }

    size_t strs = 0;
    for (int i = 0; i < argc; i++) if (argv && argv[i]) strs += strlen(argv[i]) + 1;
    struct app_task_arg *a = (struct app_task_arg *)kmalloc(sizeof(struct app_task_arg) + strs + 1, GFP_KERNEL);
    if (!a) { printk("[TASK] 参数包分配失败: %s\n", path); return 0; }
    memset(a, 0, sizeof(*a));
    a->slot = slot;
    snprintf(a->path, sizeof(a->path), "%s", path);
    a->argc = argc;
    char *p = a->strs;
    for (int i = 0; i < argc; i++) {
        if (argv && argv[i]) {
            size_t n = strlen(argv[i]) + 1;
            memcpy(p, argv[i], n);
            a->argv[i] = p;
            p += n;
        } else a->argv[i] = NULL;
    }
    for (int tries = 0; tries < 256; tries++) {
        uint32_t tid = g_app_tid_next++;
        if (g_app_tid_next >= 0x80000000U || g_app_tid_next < 2000) g_app_tid_next = 2000;
        a->tid = tid;
        /* 只按应用档入队：调度器建成即蓝手(FAIR)，加载器不做实时准入也不改色 */
        if (sched_add_task_caps(tid, pri, app_task_entry, a,
                                app_caps_for_path(path)) == 调度成功) {
            g_app_task_tid[slot] = tid;
            g_app_task_rc[slot] = -1;
            g_app_task_alive_f[slot] = 1;
            printk("[TASK] 应用已作为调度任务启动: %s tid=%u pri=%d\n", path, (unsigned)tid, pri);
            return tid;
        }
    }
    kfree(a);
    printk("[TASK] 无可用 TID, 启动失败: %s\n", path);
    return 0;
}

/* 模块信息 */
const char* elf_get_version(void) {
    return "AuraOS aura加载器 v1.0 (静态ELF64 + int0x80 ABI, .aua 自描述包)";
}
