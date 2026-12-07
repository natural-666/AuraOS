/* Aura调度引擎 · 核核隔离，全局无锁；钩子注入，零依外部；错峰防饥，双态同源。 */

/* ==================== 01 文件头、类型与内存原语 ==================== */

#include <stdint.h>
#include <stdbool.h>
#include <stdatomic.h>
#include <stddef.h>
#include <stdio.h>
#ifdef USERLAND_TEST
#include <stdlib.h>
#endif
#ifdef USERLAND_TEST
#include <ucontext.h>
#ifndef 任务栈容量
#define 任务栈容量 (128 * 1024)
#endif
#endif
#ifndef _SIZE_T_DEFINED
#ifndef _SIZE_T
#ifdef __SIZE_TYPE__
typedef __SIZE_TYPE__ size_t;
#else
typedef uint64_t size_t;
#endif
#define _SIZE_T_DEFINED 1
#endif
#endif
typedef enum {
    任务空 = 0,
    任务就绪,
    任务运行,
    任务睡眠,
    任务让出,
    任务阻塞
} 任务状态;
typedef enum {
    调度成功 = 0,
    调度错_无内存 = -1,
    调度错_参数 = -2,
    调度错_未找到 = -3,
    调度错_已存在 = -4,
    调度错_准入 = -5
} 调度结果;
typedef _Atomic uint64_t 原子64;
void    *平台_调度分配(size_t 大小);
void     平台_调度释放(void *指针);
uint32_t 平台_探测核(void);
void     平台_发核间(uint32_t 目标核);
uint32_t 平台_当前核(void);
uint64_t 平台_取微秒(void);
typedef uint32_t 中断态型;
中断态型 平台_取中断(void);
void     平台_复中断(中断态型 中断态);
void     平台_切页表(uint64_t 页表根);
uint64_t 平台_内存总(void);
uint64_t 平台_内存余(void);
uint64_t 平台_默认能力(void);
static inline void 调度置字节(void *目标, int 填充值, size_t 字节数) {
    uint8_t *游标 = (uint8_t *)目标;
    while (字节数--) *游标++ = (uint8_t)填充值;
}
static inline void *调度清零(void *目标, size_t 字节数) {
    调度置字节(目标, 0, 字节数);
    return 目标;
}
#ifndef 调度核数上限
#define 调度核数上限          1024
#endif
#ifndef 静态任务数
#define 静态任务数      512
#endif
#ifndef 静态档位数
#define 静态档位数 16
#endif
#define 后端未建      0
#define 后端平台  1
#define 后端推进堆      2
static int 调度后端 = 后端未建;
static inline void *推进堆分配(size_t 大小);
static inline void *调度分配(size_t 大小) {
    void *内存;
    switch (调度后端) {
    case 后端平台: 内存 = 平台_调度分配(大小); break;
    case 后端推进堆:     内存 = 推进堆分配(大小);     break;
    default:                     return NULL;
    }
    if (内存) 调度清零(内存, 大小);
    return 内存;
}
static inline void 调度释放(void *指针) {
    if (!指针 || 调度后端 != 后端平台) return;
    平台_调度释放(指针);
}
#define 默认档位数 40
#define 档位上限 128
#define 最小片长 10
#define 最大片长 50
#ifndef 目标周期微秒
#define 目标周期微秒 6000u
#endif
#ifndef 最小粒度微秒
#define 最小粒度微秒 750u
#endif
#ifndef 周期放大任务数
#define 周期放大任务数 8u
#endif
#ifndef 唤醒迟滞微秒
#define 唤醒迟滞微秒 1000u
#endif
#define 每核哈希桶数 32U
#define 哈希桶上限 8192U
#define 位图字数 4
#define 唤醒堆块容量 64
#define 调度旗_截止      0x1
#define 调度旗_省电 0x2
#define 调度旗_表盘     0x4
#define 调度旗_旧虚轮      0x8
#define 调度旗_三色 0x10
#define 调度_公平   0
#define 调度_软实时   1
#define 调度_硬实时   2
#define 三色红   调度_硬实时
#define 三色绿 调度_软实时
#define 三色蓝  调度_公平
#ifndef 三色槽数
#define 三色槽数 1024u
#endif
#define 硬实时Q15一         (1u << 15)
#define 硬实时利用率上限  29491u
#define 硬实时利用率饱和    0xFFFFu

/* ==================== 02 实时利用率与相位环 ==================== */

static inline uint32_t 硬实时利用率(uint64_t 执行微秒, uint64_t 周期微秒) {
    if (周期微秒 == 0) return 0;
    uint64_t 整数倍 = 执行微秒 / 周期微秒;
    if (整数倍 >= 2) return 硬实时利用率饱和;
    uint64_t 余量 = 执行微秒 - 整数倍 * 周期微秒;
    return (uint32_t)(整数倍 * 硬实时Q15一 + (余量 << 15) / 周期微秒);
}
#define 实时违约上限       5
#define 黄金角Q15    25057
#ifndef 初相抖动Q15
#define 初相抖动Q15 0
#endif
#ifndef 相位耦合系数
#define 相位耦合系数   0
#endif
#define 任意核        0xFFFFFFFFU
#define 老化起点微秒       20000u
#define 老化步长微秒       10000u
#define 老化上限微秒        100000u
#define 老化虚拟上限         (16u * 虚拟轮粒度)
#define 饥饿阈值微秒         100000u
#define 饥饿告警微秒    1000000u
#define 饥饿扫描拍数 32u
#define 蓝补量子上限 1u
#define 延迟桶数       5u
#define 延迟桶百微秒       100u
#define 延迟桶五百微秒       500u
#define 延迟桶两千微秒      2000u
#define 延迟桶一万微秒     10000u
#define 相位环容量 64
#define 相位环掩码 (相位环容量 - 1)
typedef struct {
    uint32_t 数据[相位环容量];
    uint64_t 头;
    uint64_t 尾;
} 调度环;
static inline uint16_t 环角(const 调度环 *环) {
    return (uint16_t)(uint32_t)环->头;
}
static inline void 环写(调度环 *环, uint32_t 步长, uint32_t 值) {
    环->数据[环->头 & 相位环掩码] = 值;
    环->头 += 步长;
}
static inline uint32_t 环读(调度环 *环) {
    if (环->尾 == 环->头) return 0;
    uint32_t 值 = 环->数据[环->尾 & 相位环掩码];
    环->尾++;
    return 值;
}
typedef struct {
    uint64_t 截止;
    uint64_t 周期;
    uint64_t 执行时;
} 虚拟截止;
struct 任务控制块;
typedef struct 任务控制块 任务控制块;
struct 调度互斥;
struct 调度条件;
struct 可等实体;
struct 任务控制块 {
    uint32_t            任务号;
    uint32_t            组号;
    int                 静态级;
    int                 调制级;
    int                 入队级;
    _Atomic int         入队核;
    _Atomic int         引用数;
    atomic_int          状态;
    uint32_t            片长;
    uint32_t            基础片长;
    /* 【片长请求】1 = 该任务显式声明过片长（见 调度_设片长请求），
       激活时不得再用 片长计算() 覆盖它。 */
    uint8_t             片长已请求;
    /* 【唤醒信用封顶】1 = 该任务刚被唤醒，入队时需要做一次
       "虚时下界封顶"（见 公平放置）。普通让出重排不清零、也不封顶。 */
    uint8_t             唤醒需放置;
    uint32_t            核亲和;
    uint32_t            运行核;
    uint32_t            放置核;
    调度环           相位环;
    uint32_t            相位步长;
    uint64_t            累计运行;
    uint64_t            醒时;
    bool                在唤醒堆;
    bool                曾运行;
    uint32_t            继承升;
    uint32_t            入队拍;
    uint32_t            旧入队核;
    uint32_t            旧计龄窗;
    uint32_t            旧计龄闩;
    uint64_t            入队微秒;
    uint64_t            旧窗微秒;
    任务控制块            *桶链;
    任务控制块            *盘链;
    uint16_t            盘槽;
    uint8_t             盘圆;
    uint8_t             在盘;
    uint8_t             所在容器;      /* 容器_* ：当前所在容器（影子字段） */
    任务控制块            *就绪链;
    任务控制块            *就绪前;
    虚拟截止     截止点;
    uint64_t            虚时;
    uint32_t            权重;
    uint64_t            开跑微秒;
    /* 【任务统计】借鉴 LiteOS 的 schedStat 思路（自研字段）：
       切换次数 / 累计运行微秒 / 累计等待微秒。用于回答这个任务为什么没跑，
       也是自检与压测的取证依据。 */
    uint32_t            切换次数;
    uint64_t            累计运行微秒;
    uint64_t            累计等待微秒;
    uint64_t            公平截止;
    uint64_t            结算水印;
    int64_t             虚滞后;
    uint32_t            公平堆位;
    uint8_t             公平归属;
    uint8_t             策略;
    uint8_t             违约数;
    uint8_t             超时标;
    uint64_t            本作业执行;
    void               (*入口)(void*);
    void               *入口参数;
#ifdef USERLAND_TEST
    ucontext_t          协程上下文;
    void               *栈内存;
    bool                已起;
#else
    void               *上下文栈针;
    void               *返还栈针;
    uint8_t            *任务栈;
    bool                已起;
    bool                待返中断;
#endif
    任务控制块            *等待链后;
    struct 可等实体 *等待体;
    struct 调度互斥  *等待锁;
    uint64_t            唤醒令牌;
    uint64_t            等待锁句;
    uint32_t            等待锁深;
    uint32_t            唤醒提权拍;
    uint8_t             等待归属;
    /* 【模块身份】身份跟随任务；调度器切入时写入总线当前模块。 */
    uint16_t            模块身份;
    /* 【粘性唤醒】唤醒在任务"还没真正阻塞"时到达，原先会直接失败，
       于是任务睡死、消息永远没人取（内核模块任务实测就是这条）。
       现在把唤醒记在这里，任务下一次调用 阻塞自身 时先消费它、不再睡。 */
    uint8_t             唤醒挂起;
    int                 继承快照级;
    uint64_t            运行延迟;
    uint32_t            抢占数;
    uint64_t            阻塞累计;
    uint64_t            阻塞起点;
    uint32_t            调度组号;
    uint16_t            节点提示;
    uint64_t            能力位;
    uint64_t            页表根;
    uint32_t            归属核;
    uint32_t            饥饿次数;
    uint64_t            饥饿起点;
};
typedef uint8_t 等待位;
#define 等待无   0
#define 等待互斥  1
#define 等待条件   2
#define 同步句柄池       256
#define 互斥魔数 0x4D555458U
#define 条件魔数 0x434E4454U
typedef struct 可等实体 {
    uint32_t             魔数;
    uint32_t             引用数;
    任务控制块             *等待头;
    任务控制块             *等待尾;
    uint32_t             等待数;
} 可等实体;
typedef struct 调度互斥 {
    可等实体       等体;
    atomic_int           已锁;
    uint32_t             持有者;
    int                  持有基线;
    uint32_t             持有计数;
    uint8_t              可递归;
} 调度互斥;
typedef struct 调度条件 {
    可等实体       等体;
    uint32_t             序号;
} 调度条件;
#define 调度域上限       8
#define 默认调度域   0
typedef struct {
    uint32_t            域号;
    uint32_t             核数;
    uint64_t             核位图;
    uint16_t             节点号;
} 调度域;
typedef struct {
    atomic_flag      标志;
    中断态型 存态;
} 调度锁;
#define 调度组上限          64
#define 组预算周期拍 100
typedef struct {
    uint32_t 组权重;
    /* 【组层级】组也持有自己的虚拟时间：组内任务跑得越多，
       组虚时越高，该组成员的有效截止就越晚 —— 从而在"组与组之间"实现
       按配额/权重分配 CPU，而不是只在"任务与任务之间"公平。
       这是自研的层级公平：任务基准虚时 = max(任务虚时, 所属组虚时)。 */
    uint64_t 组虚时;
    uint32_t 配额百分比;
    uint32_t 周期已用;
    int32_t  剩余额度;
    调度锁 锁;
    uint32_t 蓝服务;
} 调度组;
typedef struct {
    atomic_uint_least64_t 字[位图字数];
} 档位位图;
typedef struct {
    任务控制块            *头;
    任务控制块            *尾;
    任务控制块            *新尾;
    atomic_int          计数;
    调度锁           锁;
    char 填充[64 - (sizeof(void*)*3 + sizeof(atomic_int) + sizeof(调度锁))];
} __attribute__((aligned(64))) 就绪队列;
typedef struct 延迟释放节点 {
    struct 延迟释放节点 *后继;
    void *指针;
} 延迟释放节点;
typedef struct {
    任务控制块    *任务;
    uint64_t    唤醒时刻;
} 唤醒堆项;
typedef struct 唤醒堆块 {
    唤醒堆项       项表[唤醒堆块容量];
    uint32_t            数量;
    uint32_t            魔数;
    struct 唤醒堆块 *后继;
} 唤醒堆块;
#define 唤醒堆魔数 0xC0FFEE11u
typedef struct {
    唤醒堆块       主块;
    唤醒堆块      *溢出链;
    唤醒堆块      *空闲链;
    uint32_t            总计数;
} 唤醒堆;

/* ==================== 03 睡眠唤醒堆（定时器） ==================== */

static inline void 唤醒堆初始化(唤醒堆 *堆) {
    调度清零(&堆->主块, sizeof(唤醒堆块));
    堆->溢出链 = NULL;
    堆->空闲链 = NULL;
    堆->总计数 = 0;
}
static inline void 唤醒堆上浮(唤醒堆块 *块, uint32_t 位置) {
    while (位置 > 0) {
        uint32_t 父节点 = (位置 - 1) / 2;
        if (块->项表[父节点].唤醒时刻 <= 块->项表[位置].唤醒时刻) break;
        唤醒堆项 暂 = 块->项表[父节点];
        块->项表[父节点] = 块->项表[位置];
        块->项表[位置] = 暂;
        位置 = 父节点;
    }
}
static inline void 唤醒堆下沉(唤醒堆块 *块, uint32_t 位置) {
    while (1) {
        uint32_t 最小 = 位置, 左子 = 2 * 位置 + 1, 右子 = 2 * 位置 + 2;
        if (左子 < 块->数量 && 块->项表[左子].唤醒时刻 < 块->项表[最小].唤醒时刻) 最小 = 左子;
        if (右子 < 块->数量 && 块->项表[右子].唤醒时刻 < 块->项表[最小].唤醒时刻) 最小 = 右子;
        if (最小 == 位置) break;
        唤醒堆项 暂 = 块->项表[最小];
        块->项表[最小] = 块->项表[位置];
        块->项表[位置] = 暂;
        位置 = 最小;
    }
}
static void 诊断等发(void) {
    unsigned 自旋 = 0;
    while (!((*(volatile uint8_t *)0x3FD) & 0x20) && ++自旋 < 200000u) { }
}
static void 诊断单字(char 字符) {
#ifdef USERLAND_TEST
    putchar(字符);
#else
    if (字符 == '\n') { 诊断等发(); (*(volatile uint8_t*)0x3F8) = '\r'; }
    诊断等发();
    (*(volatile uint8_t*)0x3F8) = (uint8_t)字符;
#endif
}
static void 诊断串(const char *文本) {
    for (; 文本 && *文本; 文本++) 诊断单字(*文本);
}
static void 诊断十六进制(unsigned long 数值) {
    char 暂[20]; int 位数 = 0;
    if (数值 == 0) { 诊断串("0"); return; }
    while (数值 && 位数 < 18) { 暂[位数++] = "0123456789ABCDEF"[数值 & 0xF]; 数值 >>= 4; }
    while (位数 > 0) 诊断单字(暂[--位数]);
}
static void 诊断坏块(唤醒堆块 *块, uint32_t 得魔数, void *下一) {
    诊断串("\n[K114] 核"); 诊断十六进制(平台_当前核());
    诊断串(" 坏块="); 诊断十六进制((uintptr_t)块);
    诊断串(" 魔数="); 诊断十六进制(得魔数);
    诊断串(" 下一="); 诊断十六进制((uintptr_t)下一);
    诊断串("\n");
}
static inline bool 野指针判定(void *指针) {
    return 指针 != NULL && (((uintptr_t)指针) >> 47) != 0;
}
static inline bool 唤醒堆插入(唤醒堆 *堆, 任务控制块 *任务, uint64_t 唤醒时刻) {
    中断态型 中断态;
    唤醒堆块 *目标 = &堆->主块;
    唤醒堆块 *新鲜 = NULL;
    bool 成功 = true;

    if (堆->主块.数量 >= 唤醒堆块容量) {
        新鲜 = (唤醒堆块 *)调度分配(sizeof(唤醒堆块));
        if (新鲜) {
            调度清零(新鲜, sizeof(唤醒堆块));
            新鲜->魔数 = 唤醒堆魔数;
        }
    }

    中断态 = 平台_取中断();
    if (堆->主块.数量 >= 唤醒堆块容量) {
        if (堆->溢出链 && 堆->溢出链->数量 < 唤醒堆块容量) {
            目标 = 堆->溢出链;
        } else {
            唤醒堆块 *新块 = 堆->空闲链;
            if (新块) {
                堆->空闲链 = 新块->后继;
                新块->数量 = 0;
                新块->魔数 = 唤醒堆魔数;
            } else {
                新块 = 新鲜;
                新鲜 = NULL;
            }
            if (!新块) { 成功 = false; goto 出口; }
            新块->后继 = 堆->溢出链;
            堆->溢出链 = 新块;
            目标 = 新块;
        }
    }
    if (新鲜) {
        新鲜->数量 = 0;
        新鲜->魔数 = 唤醒堆魔数;
        新鲜->后继 = 堆->空闲链;
        堆->空闲链 = 新鲜;
    }
    目标->项表[目标->数量].任务 = 任务;
    目标->项表[目标->数量].唤醒时刻 = 唤醒时刻;
    唤醒堆上浮(目标, 目标->数量);
#ifdef AURA_TEST_HOOK_WAKE_INSERT
    AURA_TEST_HOOK_WAKE_INSERT();
#endif
    目标->数量++;
    堆->总计数++;
出口:
    平台_复中断(中断态);
    return 成功;
}
static inline 任务控制块* 唤醒堆弹出(唤醒堆 *堆, uint64_t *出醒时) {
    if (堆->总计数 == 0) return NULL;
    中断态型 中断态 = 平台_取中断();
    唤醒堆块 *目标 = NULL;
    uint64_t 最短时刻 = UINT64_MAX;
    if (堆->主块.数量 > 0) { 最短时刻 = 堆->主块.项表[0].唤醒时刻; 目标 = &堆->主块; }
    唤醒堆块 *前块 = NULL, *前目标 = NULL;
    for (唤醒堆块 *块 = 堆->溢出链; 块; 块 = 块->后继) {
        if (野指针判定(块) || 块->魔数 != 唤醒堆魔数) {
            诊断坏块(块, 块 ? 块->魔数 : 0, 块 ? 块->后继 : NULL);
            break;
        }
        if (野指针判定(块->后继)) {
            诊断坏块(块, 块->魔数, 块->后继);
            break;
        }
        if (块->数量 > 0 && 块->项表[0].唤醒时刻 < 最短时刻) {
            最短时刻 = 块->项表[0].唤醒时刻; 目标 = 块; 前目标 = 前块;
        }
        前块 = 块;
    }
    if (!目标) { 平台_复中断(中断态); return NULL; }
    任务控制块 *堆顶任务 = 目标->项表[0].任务;
    if (出醒时) *出醒时 = 目标->项表[0].唤醒时刻;
    目标->数量--;
    if (目标->数量 > 0) {
        目标->项表[0] = 目标->项表[目标->数量];
        唤醒堆下沉(目标, 0);
    }
    堆->总计数--;
    if (目标 != &堆->主块 && 目标->数量 == 0) {
        if (前目标) 前目标->后继 = 目标->后继;
        else 堆->溢出链 = 目标->后继;
        目标->后继 = 堆->空闲链;
        堆->空闲链 = 目标;
    }
    平台_复中断(中断态);
    return 堆顶任务;
}
static volatile uint8_t 坏块已报[16];
static inline uint64_t 唤醒堆窥时(唤醒堆 *堆) {
    uint64_t 最短时刻 = 堆->主块.数量 > 0 ? 堆->主块.项表[0].唤醒时刻 : UINT64_MAX;
    for (唤醒堆块 *块 = 堆->溢出链; 块; 块 = 块->后继) {
        if (野指针判定(块) || 块->魔数 != 唤醒堆魔数 || 野指针判定(块->后继)) {
            unsigned 核号 = 平台_当前核();
            if (核号 < 16 && !坏块已报[核号]) {
                坏块已报[核号] = 1;
                诊断坏块(块, 块 ? 块->魔数 : 0, 块 ? 块->后继 : NULL);
            }
            break;
        }
        if (块->数量 > 0 && 块->项表[0].唤醒时刻 < 最短时刻)
            最短时刻 = 块->项表[0].唤醒时刻;
    }
    return 最短时刻;
}
typedef struct 截止节点 {
    任务控制块            *任务;
    uint64_t            截止;
    struct 截止节点     *后继;
} 截止节点;
typedef struct {
    截止节点            *头;
    调度锁           锁;
} 每核截止;
#ifndef 公平堆初始容量
#define 公平堆初始容量 64u
#endif
#define 公平位无     0u
#define 公平位就绪    1u
#define 公平位超额 2u
#define 公平位预算   3u
/* 所在容器：任务"当前在哪个容器里"的单一真相源。
   目前是影子字段（只写不判），由自洽校验与 入队核/公平归属/在盘 交叉核对；
   待校验长期零违规后再切换为判定依据，取代三份冗余状态。 */
#define 容器_无       0u
#define 容器_就绪队    1u
#define 容器_截止队    2u
#define 容器_三色轮    3u
#define 容器_表盘      4u
#define 容器_公平堆    5u
typedef struct {
    任务控制块          **项;
    uint32_t          数量;
    uint32_t          容量;
    uint8_t            按虚时;
} 公平堆;
#ifndef 虚拟轮槽数
#define 虚拟轮槽数 4096u
#endif
#ifndef 虚拟轮粒度
#define 虚拟轮粒度  750u
#endif
#ifndef 实时粒度
#define 实时粒度   100u
#endif
#ifndef 硬实时槽数
#define 硬实时槽数  32u
#endif
#ifndef 软实时槽数
#define 软实时槽数  64u
#endif
#ifndef 重分派上限
#define 重分派上限 8u
#endif
typedef struct {
    任务控制块  **槽;
    uint64_t  *位图;
    uint32_t   计数;
    uint32_t   槽数;
    uint8_t    实时;
    uint32_t   最长链;
    uint64_t   最早等待[3];
} 虚轮;
static bool     虚轮初始化(虚轮 *轮, uint8_t 实时标记, uint32_t 槽数);
static bool     虚轮插入(虚轮 *轮, 任务控制块 *任务, uint64_t 钟, uint32_t 粒度, int 方向);
static bool     虚轮移除(虚轮 *轮, 任务控制块 *任务);
static void     虚轮重分派(虚轮 *轮, uint64_t 钟, uint32_t 粒度, int 方向, uint32_t 上限);
static 任务控制块 *三手摘取(虚轮 *轮, uint64_t 钟, uint32_t 粒度, int 方向, uint8_t 色);
static 任务控制块 *三手窥视(虚轮 *轮, uint64_t 钟, uint32_t 粒度, int 方向, uint8_t 色);
typedef struct {
    公平堆            就绪;
    公平堆            超额;
    公平堆            预算;
    调度锁           锁;
    uint64_t            时基;
    uint8_t             时基脏;
    uint64_t            虚拟钟;
    uint64_t            虚钟微秒;
    uint32_t            权重和;
} 每核公平;
typedef struct {
    任务控制块            *头;
    调度锁           锁;
} 每核哈希桶;
#ifndef 表盘硬槽数
#define 表盘硬槽数   8u
#endif
#ifndef 表盘软槽数
#define 表盘软槽数   16u
#endif
#ifndef 表盘公平槽数
#define 表盘公平槽数   32u
#endif
#ifndef 表盘每类圆数
#define 表盘每类圆数 4u
#endif
#ifndef 表盘承载倍数
#define 表盘承载倍数 2u
#endif
#ifndef 表盘指针步进
#define 表盘指针步进    256u
#endif
#ifndef 表盘量子硬
#define 表盘量子硬 1u
#endif
#ifndef 表盘量子软
#define 表盘量子软 2u
#endif
#ifndef 表盘量子公平
#define 表盘量子公平 3u
#endif
typedef struct {
    任务控制块  **槽;
    uint32_t   槽数;
    uint32_t   计数;
} 表盘;
typedef struct {
    表盘  表盘[表盘每类圆数];
    uint32_t   圆数;
    uint32_t   槽数;
    uint32_t   量子;
    uint32_t   游标;
    uint16_t   指针角;
    调度锁  锁;
} 表盘集;
typedef struct {
    uint32_t            核号;
    任务控制块            *当前;
    _Atomic(任务控制块 *)  空闲任务;
    uint64_t            切换计数;
    uint32_t            拍间隔微秒;
    调度锁           锁;
    就绪队列         *队列;
    int                 档位数;
    档位位图           档位位图;
    int                 调度深度;
    延迟释放节点   *延迟释放链;
    bool                省电中;
    唤醒堆           唤醒堆;
    每核截止           截止队;
    每核公平           公平队;
    每核哈希桶   *哈希表;
    _Atomic uint32_t    随机态;
    _Atomic uint32_t    调度拍;
    _Atomic uint64_t    平均运行微秒;
    atomic_int          就绪数;
    atomic_int          运行数;
    atomic_int          静档计数[64];
    atomic_int          静档种数;
    uint32_t            硬实时利用率;
    uint32_t            硬实时数;
    _Atomic int32_t     相位正弦均;
    _Atomic int32_t     相位余弦均;
    int16_t             相点q;
    int16_t             相点p;
    表盘集        表盘[3];
    虚轮           三色轮;
    uint32_t            三色粒度[3];
    uint32_t            延迟直方[3][延迟桶数];
    uint64_t            告警时刻微秒;
    uint64_t            饥饿扫描微秒;
    uint32_t            饥饿事件任务;
    uint8_t             饥饿事件策略;
    uint64_t            饥饿事件等待微秒;
#ifdef USERLAND_TEST
    ucontext_t          调度上下文;
#endif
    void               *切换栈针;
} __attribute__((aligned(64))) 每核状态;
typedef struct {
    每核状态        *核表;
    uint32_t            核数;
    uint32_t            哈希桶数;
    int                 档位数;
    _Atomic uint32_t    有效档位数;
    atomic_int          任务数;
    bool                用截止;
    bool                用省电;
    bool                用表盘;
    bool                用三色;
    调度锁           同步锁;
    调度锁           创建锁;
    调度互斥          互斥表[同步句柄池];
    调度条件           条件表[同步句柄池];
    uint32_t            互斥位图[(同步句柄池 + 31) / 32];
    uint32_t            条件位图[(同步句柄池 + 31) / 32];
    调度域         域表[调度域上限];
    uint32_t            核域[调度核数上限];
    调度锁           域锁;
    uint32_t            负载均[调度核数上限];
    bool                隔离[调度核数上限];
    调度组          调度组表[调度组上限];
    uint32_t            组下一个;
    _Atomic uint32_t    组拍;
    uint32_t            抢占模式;
} 调度器;
static 调度器 全局调度器 = {0};
static volatile bool 调度已就绪 = false;

/* ==================== 04 不变量与平台适配 ==================== */

static _Atomic uint32_t 不变量违规数;
/* 【违规定位】记录最近一次违规的【源码行号】。用返回地址反解会被
   内联干扰（不变量违规 被内联进调用者，地址指向的是外层函数），行号是编译期
   常量，内联也不会错。永久诊断能力，不是临时打印。 */
static volatile uint16_t 不变量违规行;
static volatile uint32_t 不变量违规次数_按行;
uint16_t 调度_违规行(void) { return 不变量违规行; }
static inline void 不变量违规_于(uint16_t 行) {
    atomic_fetch_add_explicit(&不变量违规数, 1, memory_order_relaxed);
    不变量违规行 = 行;
    不变量违规次数_按行 = 行;
}
#define 不变量违规() 不变量违规_于((uint16_t)(__LINE__ & 0xFFFFu))
uint32_t 调度_不变量数(void) {
    return atomic_load_explicit(&不变量违规数, memory_order_relaxed);
}
static inline bool 核号有效(uint32_t 核号) {
    return 全局调度器.核表 != NULL && 核号 < 全局调度器.核数;
}
/* 越界核号落 0：所有"钳位后继续"的路径统一走这里 */
static inline uint32_t 钳核号(uint32_t 核号) {
    return (核号 < 全局调度器.核数) ? 核号 : 0u;
}
__attribute__((weak)) uint32_t 平台_探测核(void) { return 1; }
static uint8_t *堆基址 = NULL;
static size_t   堆容量  = 0;
static _Atomic size_t 推进偏移 = 0;
static inline bool 调度堆建立(size_t 字节) {
    if (字节 == 0) return false;
#ifdef USERLAND_TEST
    void *内存 = malloc(字节);
    if (!内存) return false;
    堆基址 = (uint8_t *)内存;
    堆容量  = 字节;
    调度后端 = 后端推进堆;
#else
    void *探 = 平台_调度分配(1);
    if (!探) return false;
    平台_调度释放(探);
    堆基址 = NULL;
    堆容量  = 0;
    调度后端 = 后端平台;
#endif
    atomic_store_explicit(&推进偏移, 0, memory_order_relaxed);
    return true;
}
__attribute__((weak)) void *平台_调度分配(size_t 大小) {
    (void)大小;
    (void)堆容量;
    return NULL;
}
static inline void *推进堆分配(size_t 大小) {
    if (!堆基址) return NULL;
    if (大小 > (size_t)-1 - 15) return NULL;
    大小 = (大小 + 15) & ~15;
    if (大小 == 0 || 大小 > 堆容量) return NULL;
    size_t 旧 = atomic_load_explicit(&推进偏移, memory_order_relaxed);
    for (;;) {
        if (旧 > 堆容量 - 大小) return NULL;
        if (atomic_compare_exchange_weak_explicit(&推进偏移,
                &旧, 旧 + 大小,
                memory_order_relaxed, memory_order_relaxed)) break;
    }
    void *指针 = &堆基址[旧];
    调度清零(指针, 大小);
    return 指针;
}
__attribute__((weak)) void 平台_调度释放(void *指针) { (void)指针; }
__attribute__((weak)) 中断态型 平台_取中断(void) {
#if !defined(USERLAND_TEST) && defined(ARCH_X86_64)
    unsigned long 标志;
    __asm__ __volatile__("pushfq\n\tpopq %0\n\tcli" : "=r"(标志) :: "memory");
    return (中断态型)标志;
#elif !defined(USERLAND_TEST) && defined(ARCH_ARM64)
    unsigned long 标志;
    __asm__ __volatile__("mrs %0, daif\n\tmsr daifset, #2" : "=r"(标志) :: "memory");
    return (中断态型)标志;
#else
    return 0;
#endif
}
__attribute__((weak)) void 平台_复中断(中断态型 中断态) {
#if !defined(USERLAND_TEST) && defined(ARCH_X86_64)
    if (中断态 & 0x200u) __asm__ __volatile__("sti" ::: "memory");
#elif !defined(USERLAND_TEST) && defined(ARCH_ARM64)
    __asm__ __volatile__("msr daif, %0" :: "r"((unsigned long)中断态) : "memory");
#else
    (void)中断态;
#endif
}
__attribute__((weak)) void 平台_发核间(uint32_t 目标核) { (void)目标核; }
__attribute__((weak)) uint32_t 平台_当前核(void) { return 0; }
__attribute__((weak)) uint64_t 平台_取微秒(void) {
    static _Atomic uint64_t 微秒计数 = 0;
    return atomic_fetch_add_explicit(&微秒计数, 1, memory_order_relaxed) + 1;
}
__attribute__((weak)) int 平台_时基为真(void) { return 0; }
__attribute__((weak)) void 平台_切页表(uint64_t 页表根) { (void)页表根; }
__attribute__((weak)) uint64_t 平台_内存总(void) { return 0; }
__attribute__((weak)) uint64_t 平台_内存余(void) { return 0; }
__attribute__((weak)) uint64_t 平台_默认能力(void) { return 0; }
__attribute__((weak)) void 平台_省电睡(uint64_t 下次唤醒微秒) { (void)下次唤醒微秒; }
__attribute__((weak)) void 平台_省电醒(void) { }
__attribute__((weak)) uint32_t 平台_拍间隔(void) { return 0; }
static inline uint64_t 取当前微秒(void) { return 平台_取微秒(); }
typedef int16_t 定点15;
#define Q15一     32767
#define Q15二派  51472

/* ==================== 05 定点数学与档位位图 ==================== */

static inline 定点15 Q15转换(float 实数值) {
    if (实数值 >= 1.0f) return Q15一;
    if (实数值 <= -1.0f) return -Q15一;
    return (定点15)(实数值 * Q15一);
}
static const 定点15 Q15正弦表[256] = {
    0,402,804,1206,1608,2009,2410,2811,3212,3612,4011,4410,4808,5205,5602,5998,
    6392,6786,7179,7571,7962,8351,8740,9127,9512,9896,10279,10660,11039,11417,11793,12167,
    12539,12910,13279,13645,14010,14372,14732,15090,15446,15800,16151,16500,16846,17189,17530,17869,
    18204,18537,18868,19195,19519,19841,20159,20475,20787,21097,21403,21706,22005,22301,22594,22884,
    23170,23453,23732,24008,24279,24547,24812,25073,25330,25583,25832,26077,26319,26557,26790,27020,
    27245,27467,27684,27897,28106,28311,28511,28707,28899,29086,29269,29447,29621,29791,29956,30117,
    30273,30425,30572,30714,30852,30985,31114,31237,31356,31471,31581,31685,31785,31881,31971,32057,
    32138,32214,32285,32351,32413,32469,32521,32568,32610,32647,32679,32706,32728,32745,32758,32765,
    32767,32765,32758,32745,32728,32706,32679,32647,32610,32568,32521,32469,32413,32351,32285,32214,
    32138,32057,31971,31881,31785,31685,31581,31471,31356,31237,31114,30985,30852,30714,30572,30425,
    30273,30117,29956,29791,29621,29447,29269,29086,28899,28707,28511,28311,28106,27897,27684,27467,
    27245,27020,26790,26557,26319,26077,25832,25583,25330,25073,24812,24547,24279,24008,23732,23453,
    23170,22884,22594,22301,22005,21706,21403,21097,20787,20475,20159,19841,19519,19195,18868,18537,
    18204,17869,17530,17189,16846,16500,16151,15800,15446,15090,14732,14372,14010,13645,13279,12910,
    12539,12167,11793,11417,11039,10660,10279,9896,9512,9127,8740,8351,7962,7571,7179,6786,
    6392,5998,5602,5205,4808,4410,4011,3612,3212,2811,2410,2009,1608,1206,804,402
};
static inline 定点15 Q15正弦(定点15 相位角) {
    uint16_t 角值 = (uint16_t)相位角;
    int 负 = 0;
    if (角值 >= 32768u) { 角值 = (uint16_t)(角值 - 32768u); 负 = 1; }
    int32_t 值 = (int32_t)Q15正弦表[(角值 >> 7) & 255];
    return (定点15)(负 ? -值 : 值);
}
static inline 定点15 Q15余弦(定点15 相位角) {
    return Q15正弦((定点15)(uint16_t)((uint16_t)相位角 + 16384u));
}
static inline uint32_t 前导零数(uint64_t 数值) {
    if (数值 == 0) return 64;
#if defined(ARCH_X86_64)
    #ifdef _MSC_VER
        return __lzcnt64(数值);
    #else
        return __builtin_clzll(数值);
    #endif
#elif defined(ARCH_ARM64)
    return __builtin_clzll(数值);
#elif defined(ARCH_ARM32)
    uint32_t 高字 = (uint32_t)(数值 >> 32), 低字 = (uint32_t)数值, 零数;
    if (高字) { __asm__ volatile("clz %0,%1" : "=r"(零数) : "r"(高字)); return 零数; }
    __asm__ volatile("clz %0,%1" : "=r"(零数) : "r"(低字)); return 零数 + 32;
#else
    uint32_t 累计 = 0;
    if ((数值 >> 32) == 0) { 累计 += 32; 数值 <<= 32; }
    if ((数值 >> 48) == 0) { 累计 += 16; 数值 <<= 16; }
    if ((数值 >> 56) == 0) { 累计 += 8;  数值 <<= 8; }
    if ((数值 >> 60) == 0) { 累计 += 4;  数值 <<= 4; }
    if ((数值 >> 62) == 0) { 累计 += 2;  数值 <<= 2; }
    return 累计 + ((数值 >> 63) ? 0 : 1);
#endif
}
static int 位图档字数 = 位图字数;
static inline int 最高档位(档位位图 *位图) {
    int 档字数 = 位图档字数;
    for (int 字序 = 0; 字序 < 档字数; 字序++) {
        uint64_t 字值 = atomic_load_explicit(&位图->字[字序], memory_order_acquire);
        if (字值) return 字序 * 64 + (int)前导零数(字值);
    }
    return -1;
}
static inline void 档位置位(档位位图 *位图, int 位号) {
    atomic_fetch_or_explicit(&位图->字[位号 >> 6], 1ULL << (63 - (位号 & 63)), memory_order_release);
}
static inline void 档位清位(档位位图 *位图, int 位号) {
    atomic_fetch_and_explicit(&位图->字[位号 >> 6], ~(1ULL << (63 - (位号 & 63))), memory_order_release);
}

/* ==================== 06 空转退避、自旋锁与锁调试 ==================== */

#if defined(ARCH_X86_64)
#define 处理器松弛()  __asm__ volatile("pause")
#elif defined(ARCH_ARM64) || defined(ARCH_ARM32)
#define 处理器松弛()  __asm__ volatile("yield")
#else
#define 处理器松弛()  __asm__ volatile("" ::: "memory")
#endif
#define 处理器松弛阵发() do { for (int 轮次 = 0; 轮次 < 16; 轮次++) 处理器松弛(); } while (0)
#ifdef AURA_LOCK_DEBUG
#ifdef USERLAND_TEST
#define 锁调试栈深 8
static _Thread_local const void *锁调试栈[锁调试栈深];
static _Thread_local int         锁调试深度;
static void 锁调试终止(const char *因由, const void *锁指针, const void *栈顶锁) {
#ifdef USERLAND_TEST
    fprintf(stderr, "\n[LOCKDBG] %s  锁=%p 堆顶=%p 深度=%d\n",
            因由, 锁指针, 栈顶锁, 锁调试深度);
    fflush(stderr);
    abort();
#else
    (void)因由; (void)锁指针; (void)栈顶锁;
    for (;;) { __asm__ __volatile__("cli; hlt"); }
#endif
}
static inline void 锁调试获取(const void *锁指针) {
    for (int 层序 = 0; 层序 < 锁调试深度; 层序++)
        if (锁调试栈[层序] == 锁指针)
            锁调试终止("重复抢锁", 锁指针, NULL);
    if (锁调试深度 >= 锁调试栈深)
        锁调试终止("层数超限", 锁指针, NULL);
    锁调试栈[锁调试深度++] = 锁指针;
}
static inline void 锁调试释放(const void *锁指针) {
    if (锁调试深度 <= 0)
        锁调试终止("释放未持锁", 锁指针, NULL);
    if (锁调试栈[锁调试深度 - 1] != 锁指针)
        锁调试终止("非后进先出",
                    锁指针, 锁调试栈[锁调试深度 - 1]);
    锁调试深度--;
}
int  调度_锁调试深度(void) { return 锁调试深度; }
#endif
#else
#define 锁调试获取(锁指针) ((void)0)
#define 锁调试释放(锁指针) ((void)0)
#endif
static inline void 自旋获取(调度锁 *锁) {
    锁调试获取(锁);
    中断态型 中断状态 = 平台_取中断();
    while (atomic_flag_test_and_set_explicit(&锁->标志, memory_order_acquire)) {
#if defined(ARCH_X86_64)
        __asm__ volatile("pause");
#elif defined(ARCH_ARM64) || defined(ARCH_ARM32)
        __asm__ volatile("yield");
#endif
    }
    锁->存态 = 中断状态;
}
static inline void 自旋释放(调度锁 *锁) {
    锁调试释放(锁);
    中断态型 中断状态 = 锁->存态;
    atomic_flag_clear_explicit(&锁->标志, memory_order_release);
    平台_复中断(中断状态);
}
static inline void 调度锁初始化(调度锁 *锁) {
    atomic_flag_clear(&锁->标志);
    锁->存态 = 0;
}

/* ==================== 07 域、任务状态与每核哈希 ==================== */

static inline bool 状态交换(任务控制块 *任务, int 旧状态, int 新状态) {
    int 期望值 = 旧状态;
    return atomic_compare_exchange_strong_explicit(
        &任务->状态, &期望值, 新状态, memory_order_acq_rel, memory_order_acquire);
}
static inline bool 同域判定(uint32_t 核一, uint32_t 核二) {
    if (核一 >= 全局调度器.核数 || 核二 >= 全局调度器.核数) return true;
    return 全局调度器.核域[核一] == 全局调度器.核域[核二];
}
调度结果 调度_域分配(uint32_t 核, uint32_t 域码) {
    if (核 >= 全局调度器.核数) return 调度错_参数;
    if (域码 >= 调度域上限) 域码 = 默认调度域;
    自旋获取(&全局调度器.域锁);
    uint32_t 旧域 = 全局调度器.核域[核];
    if (旧域 < 调度域上限 && 全局调度器.域表[旧域].核数 > 0)
        全局调度器.域表[旧域].核数--;
    if (域码 < 调度域上限) {
        全局调度器.核域[核] = 域码;
        全局调度器.域表[域码].域号 = 域码;
        全局调度器.域表[域码].核数++;
        if (核 < 64) 全局调度器.域表[域码].核位图 |= (1ULL << 核);
    } else {
        全局调度器.核域[核] = 默认调度域;
    }
    自旋释放(&全局调度器.域锁);
    return 调度成功;
}
static void 唤醒提权(任务控制块 *任务, uint64_t 睡过微秒) {
    if (!任务 || 任务->任务号 >= 0x80000000U) return;
    uint32_t 拍微秒 = 1000;
    if (任务->放置核 < 全局调度器.核数) {
        uint32_t 拍微 = 全局调度器.核表[任务->放置核].拍间隔微秒;
        if (拍微) 拍微秒 = 拍微;
    }
    if (睡过微秒 >= (uint64_t)拍微秒 * 2u) 任务->唤醒提权拍 = 2;
}
static inline uint32_t 每核哈希号(uint32_t 任务号, uint32_t 桶数) {
    uint32_t 哈希值 = 2166136261U;
    哈希值 ^= 任务号; 哈希值 *= 16777619U;
    return 哈希值 & (桶数 - 1);
}
static inline uint32_t 移位随机(每核状态 *本核) {
    uint32_t 随机态 = atomic_load_explicit(&本核->随机态, memory_order_relaxed);
    if (随机态 == 0) 随机态 = 本核->核号 * 2654435761U + 1;
    随机态 ^= 随机态 << 13; 随机态 ^= 随机态 >> 17; 随机态 ^= 随机态 << 5;
    atomic_store_explicit(&本核->随机态, 随机态, memory_order_relaxed);
    return 随机态;
}
typedef struct { uint32_t 核; 任务控制块 *任务; 任务控制块 **链位; } 哈希结果;
static void 任务引用(任务控制块 *任务);
static inline 哈希结果 哈希查找(uint32_t 任务号) {
    哈希结果 未找到结果 = { .核 = 0xFFFFFFFF, .任务 = NULL, .链位 = NULL };
    uint32_t 核数 = 全局调度器.核数;
    if (核数 == 0) return 未找到结果;
    uint32_t 当前核号 = 平台_当前核();
    if (当前核号 >= 核数) 当前核号 = 0;
    uint32_t 桶下标 = 每核哈希号(任务号, 全局调度器.哈希桶数);
    for (uint32_t 扫描序 = 0; 扫描序 < 核数; 扫描序++) {
        uint32_t 核号 = 当前核号 + 扫描序;
        if (核号 >= 核数) 核号 -= 核数;
        每核状态 *本核 = &全局调度器.核表[核号];
        自旋获取(&本核->哈希表[桶下标].锁);
        任务控制块 *任务 = 本核->哈希表[桶下标].头;
        while (任务 && 任务->任务号 != 任务号) 任务 = 任务->桶链;
        if (任务) {
            任务引用(任务);
            自旋释放(&本核->哈希表[桶下标].锁);
            未找到结果.核 = 核号; 未找到结果.任务 = 任务; return 未找到结果;
        }
        自旋释放(&本核->哈希表[桶下标].锁);
    }
    return 未找到结果;
}
static bool 就绪移除(任务控制块 *任务, uint32_t 核号);
#ifdef USERLAND_TEST
void 调度_哈希扩容(uint32_t 核号) {
    (void)核号;
    return;
}
uint32_t 调度_哈希桶数(void) { return 全局调度器.哈希桶数; }
int 调度_测_哈希命中(uint32_t 任务号) { return 哈希查找(任务号).任务 ? 1 : 0; }
#endif
static void 任务释放(任务控制块 *任务);
static inline uint32_t 老化窗口(每核状态 *本核);
static void 任务入队_原(任务控制块 *任务, uint32_t 目标);
/* 统一入队（带"必须在容器里"的契约，见函数定义处） */
static bool 任务入队(任务控制块 *任务, uint32_t 目标);
static void 任务移除(任务控制块 *任务, uint32_t 核号);
static inline void 虚时累计(任务控制块 *任务, uint32_t 核号);
static void 等待链摘除(struct 可等实体 *实体, 任务控制块 *任务);
static void 截止队移除(任务控制块 *任务, uint32_t 核号);
static void 从核摘除(任务控制块 *任务, uint32_t 核号);
static void 均衡轮询(uint32_t 核号);
uint32_t 调度_互斥_建(void);
uint32_t 调度_互斥_建递归(void);
int      调度_互斥_销(uint32_t 句柄);
int      调度_互斥_加锁(uint32_t 句柄);
int      调度_互斥_解锁(uint32_t 句柄);
uint32_t 调度_条件_建(void);
int      调度_条件_销(uint32_t 句柄);
int      调度_条件_等待(uint32_t 条件句柄, uint32_t 互斥句柄);
int      调度_条件_发(uint32_t 条件句柄);
int      调度_条件_广播(uint32_t 条件句柄);
void     调度_唤醒事件(uint32_t 任务号, uint64_t 令牌);
static void 公平堆摘除(公平堆 *堆, 任务控制块 *任务);
static void 公平时基更新(每核状态 *本核);
static void 公平账增(每核状态 *本核, 任务控制块 *任务);
static void 公平账减(每核状态 *本核, 任务控制块 *任务);
static inline void 公平重锚(任务控制块 *任务, uint32_t 源核, uint32_t 至核);

/* ==================== 08 负载 EMA 与优先级调制 ==================== */

static inline void 负载更新(每核状态 *核) {
    if (!全局调度器.核表 || 核->核号 >= 全局调度器.核数) return;
    uint64_t 数目 = (uint64_t)atomic_load_explicit(&核->就绪数, memory_order_relaxed)
                + (uint64_t)atomic_load_explicit(&核->运行数,   memory_order_relaxed);
    uint64_t 新值 = 数目 << 8;
    uint32_t 旧  = __atomic_load_n(&全局调度器.负载均[核->核号], __ATOMIC_RELAXED);
    __atomic_store_n(&全局调度器.负载均[核->核号],
                     (uint32_t)((旧 * 7u + 新值) >> 3), __ATOMIC_RELAXED);
}
static inline void 负载增号(每核状态 *核, uint32_t 任务号, int 级) {
    if (任务号 >= 0x80000000U) return;
    atomic_fetch_add_explicit(&核->就绪数, 1, memory_order_relaxed);
    if (atomic_fetch_add_explicit(&核->静档计数[级 & 63], 1, memory_order_relaxed) == 0)
        atomic_fetch_add_explicit(&核->静档种数, 1, memory_order_relaxed);
    负载更新(核);
}
static inline void 负载增(每核状态 *本核, 任务控制块 *任务) {
    负载增号(本核, 任务->任务号, 任务->静态级);
}
static inline void 负载减(每核状态 *本核, 任务控制块 *任务) {
    if (任务->任务号 >= 0x80000000U) return;
    atomic_fetch_sub_explicit(&本核->就绪数, 1, memory_order_relaxed);
    if (atomic_fetch_sub_explicit(&本核->静档计数[任务->静态级 & 63], 1, memory_order_relaxed) == 1)
        atomic_fetch_sub_explicit(&本核->静档种数, 1, memory_order_relaxed);
    负载更新(本核);
}
static inline int 核负载读(uint32_t 核号) {
    return (int)(__atomic_load_n(&全局调度器.负载均[核号], __ATOMIC_RELAXED) >> 8);
}
static inline uint32_t 有效档位(void) {
    return atomic_load_explicit(&全局调度器.有效档位数, memory_order_relaxed);
}
static inline int 档位映射(int 级, uint32_t 活跃) {
    if (活跃 <= 1) return 0;
    if (级 <= 0) return 0;
    if (级 >= 默认档位数 - 1) return (int)活跃 - 1;
    return (int)(((uint64_t)级 * (活跃 - 1)) / (默认档位数 - 1));
}
static inline void 档位自适应(void) {
    uint32_t 任务总数 = (uint32_t)atomic_load(&全局调度器.任务数);
    uint32_t 目标档数 = 任务总数 + 1;
    if (目标档数 < (uint32_t)默认档位数) 目标档数 = 默认档位数;
    if (目标档数 > (uint32_t)档位上限) 目标档数 = 档位上限;
    atomic_store(&全局调度器.有效档位数, 目标档数);
}
static inline uint32_t 相位步长(uint32_t 任务号, int 级) {
    uint32_t 基础步长 = (uint32_t)Q15转换(0.1f + 0.02f * (默认档位数 - 级));
#if 初相抖动Q15 > 0
    uint32_t 哈希值 = 每核哈希号(任务号, 1024);
    int32_t  抖动偏移 = (int32_t)((哈希值 * (2u * (uint32_t)初相抖动Q15)) / 1024u)
               - (int32_t)初相抖动Q15;
    int32_t  抖动后步长 = (int32_t)基础步长 + (int32_t)(((int64_t)基础步长 * 抖动偏移) >> 15);
    基础步长 = (抖动后步长 > 1) ? (uint32_t)抖动后步长 : 1u;
#else
    (void)任务号;
#endif
    return 基础步长;
}
static inline int 动态档位(const 任务控制块 *任务, uint32_t 活跃) {
    if (任务->任务号 >= 0x80000000U) return 任务->静态级;
    int 新档 = 档位映射(任务->静态级, 活跃);
    if (任务->唤醒提权拍 > 0) 新档--;
    if (任务->继承升) { int 继承级 = (int)任务->继承升 - 1; if (继承级 < 新档) 新档 = 继承级; }
    if (新档 < 0) 新档 = 0;
    if (新档 >= (int)活跃) 新档 = (int)活跃 - 1;
    return 新档;
}
static inline void 调制演化(任务控制块 *任务, 每核状态 *本核) {
    if (任务->任务号 >= 0x80000000U) { 任务->调制级 = 任务->静态级; return; }
    uint32_t 活跃 = 有效档位();
    任务->调制级 = 动态档位(任务, 活跃);
    if (任务->唤醒提权拍 > 0) 任务->唤醒提权拍--;
    uint32_t 步长 = 任务->相位步长;
#if 相位耦合系数 != 0
    if (本核) {
        uint16_t 角 = 环角(&任务->相位环);
        int32_t  正弦值 = (int32_t)Q15正弦((定点15)角);
        int32_t  余弦值 = (int32_t)Q15余弦((定点15)角);
        int32_t  正均   = atomic_load_explicit(&本核->相位正弦均, memory_order_relaxed);
        int32_t  余均   = atomic_load_explicit(&本核->相位余弦均, memory_order_relaxed);
        int64_t  叉积值 = (((int64_t)余均 * 正弦值 - (int64_t)正均 * 余弦值) >> 15);
        int64_t  相对量 = ((int64_t)相位耦合系数 * 叉积值) >> 15;
        int32_t  修正量 = (int32_t)(((int64_t)步长 * 相对量) >> 15);
        if ((int32_t)步长 + 修正量 > 0) 步长 = (uint32_t)((int32_t)步长 + 修正量);
        atomic_store_explicit(&本核->相位正弦均, 正均 + ((正弦值 - 正均) >> 3), memory_order_relaxed);
        atomic_store_explicit(&本核->相位余弦均, 余均 + ((余弦值 - 余均) >> 3), memory_order_relaxed);
    }
#else
    (void)本核;
#endif
    环写(&任务->相位环, 步长, (uint32_t)任务->调制级);
    if (本核) {
        本核->相点q = (int16_t)环角(&任务->相位环);
        本核->相点p = (int16_t)任务->相位步长;
    }
}
static inline uint32_t 公平拍微秒(uint32_t 核号);
static inline uint64_t 公平片微秒(const 任务控制块 *任务, const 每核状态 *本核);
static inline uint32_t 片长计算(const 任务控制块 *任务, uint32_t 核号) {
    uint64_t 量微秒 = (核号 < 全局调度器.核数)
                  ? 公平片微秒(任务, &全局调度器.核表[核号]) : (uint64_t)最小粒度微秒;
    int32_t 正弦原 = (int32_t)Q15正弦((定点15)环角(&任务->相位环));
    int64_t 抖动后量 = (int64_t)量微秒 + (int64_t)(((int64_t)正弦原 * (int64_t)量微秒) >> 17);
    if (抖动后量 < 1) 抖动后量 = 1;
    uint32_t 拍微秒 = 公平拍微秒(核号);
    uint32_t 拍数 = (uint32_t)((抖动后量 + 拍微秒 - 1) / 拍微秒);
    return 拍数 ? 拍数 : 1u;
}
#ifndef 负载采样除
#define 负载采样除 4
#endif
#ifndef 负载差阈
#define 负载差阈    2
#endif
#ifndef 负载触发阈
#define 负载触发阈  4
#endif

/* ==================== 09 选核放置（亲和 / NUMA / 隔离） ==================== */

static inline void 归属设置(任务控制块 *任务, uint32_t 目标核) {
    任务->放置核 = (任务->策略 == 调度_硬实时) ? 任务->归属核 : 目标核;
}
static inline void 归属初始化(任务控制块 *任务, uint32_t 目标核) {
    任务->归属核 = 目标核;
    归属设置(任务, 目标核);
}
static uint32_t 选目标核(任务控制块 *任务, uint32_t 提示) {
    uint32_t 核数 = 全局调度器.核数;
    if (核数 <= 1) return 0;
    if (提示 >= 核数) 提示 = 0;
#ifdef AURA_LB_OFF
    (void)任务; return 提示;
#else
    if (任务->核亲和 != 任意核) return 提示;
    if (全局调度器.隔离[提示]) {
        uint32_t 备选 = 提示; int 最低载 = -1;
        for (uint32_t 候选核号 = 0; 候选核号 < 核数; 候选核号++) {
            if (全局调度器.隔离[候选核号]) continue;
            int 负载值 = 核负载读(候选核号);
            if (最低载 < 0 || 负载值 < 最低载) { 最低载 = 负载值; 备选 = 候选核号; }
        }
        if (备选 != 提示) return 备选;
    }
    int 热点载 = 核负载读(提示);
    if (热点载 < 负载触发阈) return 提示;
    uint32_t 当前核号 = 平台_当前核();
    if (当前核号 >= 核数) 当前核号 = 0;
    每核状态 *随机源 = &全局调度器.核表[当前核号];
    uint32_t 最优 = 提示;
    int      最优载 = 热点载;
    for (int 采样序 = 0; 采样序 < 负载采样除; 采样序++) {
        uint32_t 候选核号 = 移位随机(随机源) % 核数;
        if (全局调度器.隔离[候选核号]) continue;
        int 负载值 = 核负载读(候选核号);
        if (负载值 < 最优载) { 最优载 = 负载值; 最优 = 候选核号; }
    }
    return (热点载 - 最优载 >= 负载差阈) ? 最优 : 提示;
#endif
}
int 调度_隔离核(uint32_t 核, bool 隔离) {
    if (核 >= 全局调度器.核数 || 核 >= 调度核数上限) return 调度错_参数;
    全局调度器.隔离[核] = 隔离;
    return 调度成功;
}
#ifndef USERLAND_TEST
#define 调度_测_选核(提示, 亲和) ((uint32_t)(提示))
#else
uint32_t 调度_测_选核(uint32_t 提示, uint32_t 核亲和值) {
    任务控制块 假任务; 调度清零(&假任务, sizeof(假任务));
    假任务.核亲和 = 核亲和值;
    return 选目标核(&假任务, 提示);
}
#endif
int 调度_设节点提示(uint32_t 任务号, uint16_t 节点) {
    哈希结果 查果 = 哈希查找(任务号);
    if (!查果.任务) return 调度错_未找到;
    查果.任务->节点提示 = 节点;
    任务释放(查果.任务);
    return 调度成功;
}
int 调度_设抢占模式(uint32_t 模式) {
    if (模式 > 2) return 调度错_参数;
    全局调度器.抢占模式 = 模式;
    return 调度成功;
}
static inline void 饥饿标记(虚轮 *轮, 任务控制块 *任务, uint64_t 此刻);

/* ==================== 10 优先就绪队列（多档 FIFO） ==================== */

static void 就绪入队(任务控制块 *任务, uint32_t 核号) {
    每核状态 *本核 = &全局调度器.核表[核号];
    int 所在核 = atomic_load_explicit(&任务->入队核, memory_order_acquire);
    if (所在核 >= 0 || 任务->就绪前 || 任务->就绪链) {
        uint32_t 原核 = (所在核 >= 0 && (uint32_t)所在核 < 全局调度器.核数) ? (uint32_t)所在核 : 核号;
        从核摘除(任务, 原核);
    }
    调制演化(任务, 本核);
    if (任务->旧入队核 != 核号 + 1u) {
        任务->入队拍 = atomic_load_explicit(&本核->调度拍, memory_order_relaxed);
        任务->旧入队核 = 核号 + 1u;
        任务->旧计龄窗 = 老化窗口(本核);
    }
    饥饿标记(&本核->三色轮, 任务, 取当前微秒());
    int 档位 = 任务->调制级;
    if (档位 < 0 || 档位 >= 本核->档位数) { 档位 = 本核->档位数 - 1; 不变量违规(); }
    任务->入队级 = 档位;
    就绪队列 *队 = &本核->队列[档位];
    自旋获取(&队->锁);
#ifdef AURA_TEST_HOOK_RQ_LOCKED
    AURA_TEST_HOOK_RQ_LOCKED();
#endif
#ifndef 首跑插队开关
#define 首跑插队开关 0
#endif
#if 首跑插队开关 == 1
    if (!任务->曾运行 && 队->头) {
        任务->就绪前 = NULL;
        任务->就绪链 = 队->头;
        队->头->就绪前 = 任务;
        队->头 = 任务;
    } else
#elif 首跑插队开关 == 2
    if (!任务->曾运行) {
        任务控制块 *首任 = 队->新尾;
        if (首任) {
            任务->就绪前 = 首任;
            任务->就绪链 = 首任->就绪链;
            if (首任->就绪链) 首任->就绪链->就绪前 = 任务;
            else 队->尾 = 任务;
            首任->就绪链 = 任务;
        } else {
            任务->就绪前 = NULL;
            任务->就绪链 = 队->头;
            if (队->头) 队->头->就绪前 = 任务;
            else 队->尾 = 任务;
            队->头 = 任务;
        }
        队->新尾 = 任务;
    } else
#endif
    {
        任务->就绪链 = NULL;
        任务->就绪前 = 队->尾;
        if (队->尾) 队->尾->就绪链 = 任务;
        else 队->头 = 任务;
        队->尾 = 任务;
    }
    任务->所在容器 = 容器_就绪队;
    atomic_store_explicit(&任务->入队核, (int)核号, memory_order_release);
    任务->入队微秒 = 取当前微秒();
    atomic_fetch_add(&队->计数, 1);
    档位置位(&本核->档位位图, 档位);
    uint32_t 快照号 = 任务->任务号;
    int      快照级 = 任务->静态级;
    自旋释放(&队->锁);
#ifdef AURA_TEST_HOOK_ENQ_PUBLISHED
    AURA_TEST_HOOK_ENQ_PUBLISHED(任务);
#endif
    负载增号(本核, 快照号, 快照级);
}
static 任务控制块* 就绪出队(uint32_t 核号) {
    每核状态 *本核 = &全局调度器.核表[核号];
    int 档位 = 最高档位(&本核->档位位图);
    if (档位 < 0) return NULL;
    就绪队列 *队 = &本核->队列[档位];
    自旋获取(&队->锁);
    任务控制块 *任务 = 队->头;
    if (任务) {
        if (队->新尾 == 任务) 队->新尾 = NULL;
        队->头 = 任务->就绪链;
        if (!队->头) 队->尾 = NULL;
        else 队->头->就绪前 = NULL;
        任务->就绪链 = 任务->就绪前 = NULL;
        任务->所在容器 = 容器_无;
        atomic_store_explicit(&任务->入队核, -1, memory_order_release);
        if (atomic_fetch_sub(&队->计数, 1) == 1) 档位清位(&本核->档位位图, 档位);
    }
    自旋释放(&队->锁);
    if (任务) {
        负载减(本核, 任务);
        任务引用(任务);
    }
    return 任务;
}
static bool 就绪摘链(每核状态 *本核, int 档位, 任务控制块 *任务) {
    就绪队列 *队 = &本核->队列[档位];
    if (队->头 != 任务 && !任务->就绪前 && !任务->就绪链) return false;
    if (队->新尾 == 任务) 队->新尾 = 任务->就绪前;
    if (任务->就绪前) 任务->就绪前->就绪链 = 任务->就绪链;
    else 队->头 = 任务->就绪链;
    if (任务->就绪链) 任务->就绪链->就绪前 = 任务->就绪前;
    else 队->尾 = 任务->就绪前;
    if (atomic_fetch_sub(&队->计数, 1) == 1) 档位清位(&本核->档位位图, 档位);
    任务->就绪链 = 任务->就绪前 = NULL;
    任务->所在容器 = 容器_无;
    atomic_store_explicit(&任务->入队核, -1, memory_order_release);
    return true;
}
static bool 就绪移除(任务控制块 *任务, uint32_t 核号) {
    (void)核号;
    for (int 自旋次 = 0; 自旋次 < 64; 自旋次++) {
        int 所在核 = atomic_load_explicit(&任务->入队核, memory_order_acquire);
        if (所在核 < 0 || (uint32_t)所在核 >= 全局调度器.核数) return false;
        每核状态 *本核 = &全局调度器.核表[(uint32_t)所在核];
        int 档位 = 任务->入队级;
        if (档位 < 0 || 档位 >= 本核->档位数) {
            不变量违规();
            atomic_store_explicit(&任务->入队核, -1, memory_order_release);
            return false;
        }
        就绪队列 *队 = &本核->队列[档位];
        自旋获取(&队->锁);
        if (atomic_load_explicit(&任务->入队核, memory_order_relaxed) != 所在核 ||
            任务->入队级 != 档位) {
            自旋释放(&队->锁);
            处理器松弛();
            continue;
        }
        bool 已摘 = 就绪摘链(本核, 档位, 任务);
        自旋释放(&队->锁);
        if (已摘) 负载减(本核, 任务);
        else atomic_store_explicit(&任务->入队核, -1, memory_order_release);
        return 已摘;
    }
    {
        int 所在核 = atomic_load_explicit(&任务->入队核, memory_order_acquire);
        if (所在核 < 0 || (uint32_t)所在核 >= 全局调度器.核数) return false;
        每核状态 *本核 = &全局调度器.核表[(uint32_t)所在核];
        int 档位 = 任务->入队级;
        if (档位 < 0 || 档位 >= 本核->档位数) {
            不变量违规();
            atomic_store_explicit(&任务->入队核, -1, memory_order_release);
            return false;
        }
        就绪队列 *队 = &本核->队列[档位];
        自旋获取(&队->锁);
        bool 已摘 = 就绪摘链(本核, 档位, 任务);
        自旋释放(&队->锁);
        if (已摘) 负载减(本核, 任务);
        else atomic_store_explicit(&任务->入队核, -1, memory_order_release);
        return 已摘;
    }
}
static void 就绪移除或记账(任务控制块 *任务, uint32_t 核号) {
    bool 在队 = (atomic_load_explicit(&任务->入队核, memory_order_acquire) >= 0);
    bool 已摘 = 就绪移除(任务, 核号);
    if (在队 && !已摘 && 核号 < 全局调度器.核数) {
        负载减(&全局调度器.核表[核号], 任务);
        atomic_store_explicit(&任务->入队核, -1, memory_order_release);
    }
}
#ifndef 老化拍数
#define 老化拍数 16u
#endif
#ifndef 老化最小
#define 老化最小   1u
#endif
#ifndef 老化最大
#define 老化最大   256u
#endif
static inline uint32_t 老化窗口(每核状态 *本核) {
#ifdef AURA_AGE_FIXED
    (void)本核; return 老化拍数;
#else
    int 就绪数 = atomic_load_explicit(&本核->就绪数, memory_order_relaxed);
    uint32_t 窗口 = 就绪数 > 0 ? (uint32_t)就绪数 : 1u;
    if (窗口 < 老化最小) 窗口 = 老化最小;
    if (窗口 > 老化最大) 窗口 = 老化最大;
    return 窗口;
#endif
}

/* ==================== 11 唤醒目标解析与工作窃取 ==================== */

static inline uint32_t 选节点核(uint16_t 节点, uint32_t 缺省核) {
    for (uint32_t 核号 = 0; 核号 < 全局调度器.核数; 核号++) {
        uint32_t 域号 = 全局调度器.核域[核号];
        if (域号 >= 调度域上限) continue;
        if (全局调度器.域表[域号].节点号 == 节点) return 核号;
    }
    return 缺省核;
}
static uint32_t 亲和异常数;
static inline uint32_t 解析目标核唤醒(任务控制块 *任务, bool 优先本核) {
    if (任务->核亲和 != 任意核) {
        if (任务->核亲和 < 全局调度器.核数) return 任务->核亲和;
        __atomic_fetch_add(&亲和异常数, 1u, __ATOMIC_RELAXED);
    }
    uint32_t 当前核 = 平台_当前核();
    if (当前核 >= 全局调度器.核数) 当前核 = 0;
    /* 本核优先：只取决于本核负载与隔离状态（此处尚未选出目标核，无可比对象） */
    if (优先本核
        && (核负载读(当前核) < (int)(负载触发阈 * 2))
        && !全局调度器.隔离[当前核]) {
        return 当前核;
    }
    uint32_t 提示核 = (任务->放置核 != 0xFFFFFFFF && 任务->放置核 < 全局调度器.核数)
                    ? 任务->放置核 : 当前核;
    uint32_t 目标核 = 选目标核(任务, 提示核);
    if (!同域判定(当前核, 目标核)) 目标核 = 提示核;
    if (任务->节点提示 != 0) {
        uint32_t 候选节点核 = 选节点核(任务->节点提示, 目标核);
        if (候选节点核 != 0xFFFFFFFF && !全局调度器.隔离[候选节点核])
            目标核 = 候选节点核;
    }
    if (目标核 != 提示核) 归属设置(任务, 目标核);
    return 目标核;
}
static inline uint32_t 解析目标核(任务控制块 *任务) { return 解析目标核唤醒(任务, false); }
static inline uint32_t 唤醒目标核(任务控制块 *任务, bool 优先本核) {
#ifndef USERLAND_TEST
    if (任务->待返中断 && 任务->运行核 < 全局调度器.核数)
        return 任务->运行核;
#endif
    return 优先本核 ? 解析目标核唤醒(任务, true) : 解析目标核(任务);
}
static 任务控制块 *表盘摘取(表盘集 *盘集);
static 任务控制块* 窃取任务(uint32_t 窃取核) {
    每核状态 *窃者核状态 = &全局调度器.核表[窃取核];
    uint32_t 核数 = 全局调度器.核数;
    if (核数 <= 1) return NULL;
    if (全局调度器.隔离[窃取核]) return NULL;
    if (全局调度器.用表盘) {
        uint32_t 尝试数 = (核数 < 4) ? 核数 : 4u;
        for (uint32_t 尝试序 = 0; 尝试序 < 尝试数; 尝试序++) {
            uint32_t 被窃核号 = 移位随机(窃者核状态) % 核数;
            if (被窃核号 == 窃取核) continue;
            if (!同域判定(窃取核, 被窃核号)) continue;
            每核状态 *窃源核 = &全局调度器.核表[被窃核号];
            for (int 档位 = 调度_公平; 档位 <= 调度_硬实时; 档位++) {
                任务控制块 *任务 = 表盘摘取(&窃源核->表盘[档位]);
                if (任务) {
                    负载减(窃源核, 任务);
                    归属设置(任务, 窃取核);
                    return 任务;
                }
            }
        }
        return NULL;
    }
    int 有就绪 = 0;
    for (uint32_t 核号 = 0; 核号 < 核数; 核号++) {
        if (核号 == 窃取核) continue;
        if (atomic_load_explicit(&全局调度器.核表[核号].就绪数, memory_order_relaxed) > 0) { 有就绪 = 1; break; }
    }
    if (!有就绪) return NULL;
    uint32_t 尝试数 = (核数 < 4) ? 核数 : 4;
    for (uint32_t 尝试序 = 0; 尝试序 < 尝试数; 尝试序++) {
        uint32_t 被窃核号 = 移位随机(窃者核状态) % 核数;
        if (尝试序 == 0) {
            int 最高载 = 核负载读(被窃核号);
            for (int 候选序 = 0; 候选序 < 2; 候选序++) {
                uint32_t 候选核 = 移位随机(窃者核状态) % 核数;
                if (候选核 == 窃取核) continue;
                int 候选载 = 核负载读(候选核);
                if (候选载 > 最高载) { 最高载 = 候选载; 被窃核号 = 候选核; }
            }
        }
        if (被窃核号 == 窃取核) continue;
        if (!同域判定(窃取核, 被窃核号)) continue;
        每核状态 *被窃核 = &全局调度器.核表[被窃核号];
        if (核负载读(被窃核号) <= 0) continue;
        int 档位 = 最高档位(&被窃核->档位位图);
        if (档位 < 0) continue;
        就绪队列 *队 = &被窃核->队列[档位];
        if (atomic_load_explicit(&队->计数, memory_order_relaxed) <= 0) continue;
        自旋获取(&队->锁);
        任务控制块 *任务 = 队->尾;
#ifdef USERLAND_TEST
        while (任务 && 任务->核亲和 != 任意核) 任务 = 任务->就绪前;
#else
        while (任务 && (任务->核亲和 != 任意核 || 任务->待返中断))
            任务 = 任务->就绪前;
#endif
        if (任务) {
            if (队->新尾 == 任务) 队->新尾 = 任务->就绪前;
            if (任务->就绪前) 任务->就绪前->就绪链 = 任务->就绪链;
            else 队->头 = 任务->就绪链;
            if (任务->就绪链) 任务->就绪链->就绪前 = 任务->就绪前;
            else 队->尾 = 任务->就绪前;
            if (atomic_fetch_sub(&队->计数, 1) == 1) 档位清位(&被窃核->档位位图, 档位);
            任务->就绪链 = 任务->就绪前 = NULL;
            atomic_store_explicit(&任务->入队核, -1, memory_order_release);
            自旋释放(&队->锁);
            负载减(被窃核, 任务);
            归属设置(任务, 窃取核);
            从核摘除(任务, 被窃核->核号);
            任务引用(任务);
            return 任务;
        }
        自旋释放(&队->锁);
    }
    for (uint32_t 尝试序 = 0; 尝试序 < 尝试数; 尝试序++) {
        uint32_t 被窃核号 = 移位随机(窃者核状态) % 核数;
        if (被窃核号 == 窃取核) continue;
        if (!同域判定(窃取核, 被窃核号)) continue;
        每核状态 *被窃核 = &全局调度器.核表[被窃核号];
        if (atomic_load_explicit(&被窃核->就绪数, memory_order_relaxed) <= 0) continue;
        自旋获取(&被窃核->公平队.锁);
        任务控制块 *公平选 = NULL;
        bool     取自三色轮 = false;
        if (全局调度器.用三色) {
            虚轮 *轮 = &被窃核->三色轮;
            任务控制块 *最优 = NULL;
            uint32_t 最优槽 = 0;
            if (轮->槽 && 轮->计数 > 0) {
                for (uint32_t 槽号 = 0; 槽号 < 轮->槽数; 槽号++) {
                    if (!轮->槽[槽号]) continue;
                    for (任务控制块 *任务 = 轮->槽[槽号]; 任务; 任务 = 任务->盘链) {
                        if (任务->策略 != 调度_公平) continue;
                        bool 可迁移 = (任务->核亲和 == 任意核);
#ifndef USERLAND_TEST
                        if (可迁移) 可迁移 = !任务->待返中断;
#endif
                        if (可迁移 && (!最优 || 任务->公平截止 > 最优->公平截止)) {
                            最优 = 任务; 最优槽 = 槽号;
                        }
                    }
                }
            }
            if (最优) {
                任务控制块 **链位 = &轮->槽[最优槽];
                while (*链位 && *链位 != 最优) 链位 = &(*链位)->盘链;
                if (*链位 == 最优) {
                    *链位 = 最优->盘链;
                    最优->盘链 = NULL;
                    最优->在盘 = 0;
                    if (轮->计数 > 0) 轮->计数--;   /* 饱和：记账失配时不得下溢 */
                    if (!轮->槽[最优槽]) 轮->位图[最优槽 >> 6] &= ~(1ULL << (最优槽 & 63));
                    任务引用(最优);
                    公平选 = 最优;
                    取自三色轮 = true;
                }
            }
        } else {
        for (uint32_t 候选序 = 0; 候选序 < 被窃核->公平队.就绪.数量; 候选序++) {
            任务控制块 *候选 = 被窃核->公平队.就绪.项[候选序];
            bool 可迁移 = (候选->核亲和 == 任意核);
#ifndef USERLAND_TEST
            if (可迁移) 可迁移 = !候选->待返中断;
#endif
            if (可迁移 && (!公平选 || 候选->公平截止 > 公平选->公平截止)) 公平选 = 候选;
        }
        }
        if (公平选) {
            if (!取自三色轮) {
                公平堆摘除(&被窃核->公平队.就绪, 公平选);
                任务引用(公平选);
            }
            公平账减(被窃核, 公平选);
            自旋释放(&被窃核->公平队.锁);
            任务控制块 *任务 = 公平选;
            负载减(被窃核, 任务);
            从核摘除(任务, 被窃核->核号);
            公平重锚(任务, 被窃核号, 窃取核);
            atomic_store_explicit(&任务->入队核, -1, memory_order_release);
            归属设置(任务, 窃取核);
            return 任务;
        }
        自旋释放(&被窃核->公平队.锁);
    }
    return NULL;
}

/* ==================== 12 截止队（EDF） ==================== */

static void 截止队初始化(uint32_t 核号) {
    每核状态 *本核 = &全局调度器.核表[核号];
    本核->截止队.头 = NULL;
    调度锁初始化(&本核->截止队.锁);
}
static void 截止队入队(任务控制块 *任务, uint32_t 核号) {
    if (!全局调度器.用截止 || 任务->截止点.截止 == 0) return;
    if (!核号有效(核号)) return;
    每核状态 *本核 = &全局调度器.核表[核号];
    截止节点 *新节点 = 调度分配(sizeof(截止节点));
    if (!新节点) return;
    新节点->任务 = 任务; 新节点->截止 = 任务->截止点.截止;
    自旋获取(&本核->截止队.锁);
    截止节点 **链位 = &本核->截止队.头;
    while (*链位 && (*链位)->截止 <= 新节点->截止) 链位 = &(*链位)->后继;
    新节点->后继 = *链位; *链位 = 新节点;
    自旋释放(&本核->截止队.锁);
}
static void 截止队移除(任务控制块 *任务, uint32_t 核号) {
    if (!全局调度器.用截止) return;
    if (!核号有效(核号)) return;
    每核状态 *本核 = &全局调度器.核表[核号];
    自旋获取(&本核->截止队.锁);
    截止节点 **链位 = &本核->截止队.头;
    while (*链位) {
        if ((*链位)->任务 == 任务) {
            截止节点 *待删节点 = *链位; *链位 = 待删节点->后继;
            自旋释放(&本核->截止队.锁); 调度释放(待删节点); return;
        }
        链位 = &(*链位)->后继;
    }
    自旋释放(&本核->截止队.锁);
}
#ifndef 实时仅EDF
#define 实时仅EDF 1
#endif
#if 实时仅EDF
static bool 截止队就绪入(任务控制块 *任务, uint32_t 核号) {
    if (!任务 || !全局调度器.用截止 || 任务->截止点.截止 == 0) return false;
    if (!核号有效(核号)) return false;
    int 所在核 = atomic_load_explicit(&任务->入队核, memory_order_acquire);
    if (所在核 >= 0) 从核摘除(任务, (uint32_t)所在核);
    截止节点 *新节点 = 调度分配(sizeof(截止节点));
    if (!新节点) return false;
    每核状态 *本核 = &全局调度器.核表[核号];
    调制演化(任务, 本核);
    新节点->任务 = 任务;
    新节点->截止 = 任务->截止点.截止;
    自旋获取(&本核->截止队.锁);
    截止节点 **链位 = &本核->截止队.头;
    while (*链位 && (*链位)->截止 <= 新节点->截止) 链位 = &(*链位)->后继;
    新节点->后继 = *链位; *链位 = 新节点;
    自旋释放(&本核->截止队.锁);
    任务->入队微秒 = 取当前微秒();
    任务->所在容器 = 容器_截止队;
    atomic_store_explicit(&任务->入队核, (int)核号, memory_order_release);
    负载增(本核, 任务);
    return true;
}
#endif
调度结果 调度_删任务(uint32_t 任务号);
static 任务控制块* 截止队出队(uint32_t 核号) {
    if (!全局调度器.用截止) return NULL;
    每核状态 *本核 = &全局调度器.核表[核号];
    uint64_t 此刻 = 取当前微秒();
    while (1) {
        自旋获取(&本核->截止队.锁);
        截止节点 *头节点 = 本核->截止队.头;
        if (!头节点) {
            自旋释放(&本核->截止队.锁);
            return NULL;
        }
        截止节点 *选中节点 = 本核->截止队.头;
        for (截止节点 *节点游标 = 本核->截止队.头; 节点游标; 节点游标 = 节点游标->后继) {
            if (节点游标->任务->策略 == 调度_硬实时) { 选中节点 = 节点游标; break; }
        }
        if (选中节点->截止 < 此刻) {
            任务控制块 *过期任务 = 选中节点->任务;
            截止节点 **链位 = &本核->截止队.头;
            while (*链位 != 选中节点) 链位 = &(*链位)->后继;
            *链位 = 选中节点->后继;
            自旋释放(&本核->截止队.锁); 调度释放(选中节点);
            if (过期任务->策略 == 调度_软实时) {
                uint8_t 新违约数 = (uint8_t)(过期任务->违约数 + 1);
                if (新违约数 >= 实时违约上限) {
                    过期任务->策略 = 调度_公平;
                    过期任务->违约数 = 0;
                    任务引用(过期任务);
                    int 所在核 = atomic_load_explicit(&过期任务->入队核, memory_order_acquire);
                    if (所在核 >= 0) 任务移除(过期任务, (uint32_t)所在核);
                    任务入队(过期任务, 过期任务->放置核);
                    任务释放(过期任务);
                } else {
                    过期任务->违约数 = 新违约数;
                    过期任务->截止点.截止 = 取当前微秒() + 过期任务->截止点.周期;
                    截止队入队(过期任务, 过期任务->放置核);
                }
                continue;
            }
            if (过期任务->策略 == 调度_硬实时) {
                过期任务->违约数++;
                过期任务->截止点.截止 = 取当前微秒() + 过期任务->截止点.周期;
                截止队入队(过期任务, 过期任务->放置核);
                continue;
            }
            调度_删任务(过期任务->任务号);
            continue;
        }
        截止节点 **链位 = &本核->截止队.头;
        while (*链位 != 选中节点) 链位 = &(*链位)->后继;
        *链位 = 选中节点->后继;
        任务控制块 *任务 = 选中节点->任务;
        自旋释放(&本核->截止队.锁); 调度释放(选中节点);
        任务移除(任务, 核号);
        任务引用(任务);
        return 任务;
    }
}

/* ==================== 13 公平调度（虚钟 / 公平堆 / 组预算） ==================== */

static inline uint32_t 公平权重(uint32_t 基准片) {
    uint32_t 权重值 = 基准片 * 64u;
    return 权重值 ? 权重值 : 640u;
}
static inline uint32_t 公平拍微秒(uint32_t 核号) {
    uint32_t 拍间隔 = (核号 < 全局调度器.核数) ? 全局调度器.核表[核号].拍间隔微秒 : 0u;
    return 拍间隔 ? 拍间隔 : 1000u;
}
static inline uint64_t 公平虚片(const 任务控制块 *任务, uint32_t 核号, uint32_t 请求拍) {
    uint32_t 权重值 = 任务->权重 ? 任务->权重 : 1024u;
    uint64_t 微秒 = (uint64_t)请求拍 * 公平拍微秒(核号);
    return 微秒 * 1024ull / (uint64_t)权重值;
}
static inline uint32_t 公平在队数(const 每核状态 *本核) {
    return 本核->公平队.就绪.数量 + 本核->公平队.超额.数量 + 本核->公平队.预算.数量 + 1u;
}
static inline uint64_t 公平周期微秒(const 每核状态 *本核) {
    uint32_t 数目 = 公平在队数(本核);
    if (数目 <= 周期放大任务数) return (uint64_t)目标周期微秒;
    uint32_t 位宽 = 0;
    while (位宽 < 31u && (1u << 位宽) <= 数目) 位宽++;
    return (uint64_t)目标周期微秒 * 位宽;
}
static inline uint64_t 公平片微秒(const 任务控制块 *任务, const 每核状态 *本核) {
    uint32_t 权重值 = 任务->权重 ? 任务->权重 : 1024u;
    uint32_t 权重总 = 本核->公平队.权重和 + 权重值;
    if (!权重总) 权重总 = 权重值;
    uint64_t 片微秒 = 公平周期微秒(本核) * (uint64_t)权重值 / (uint64_t)权重总;
    return (片微秒 < (uint64_t)最小粒度微秒) ? (uint64_t)最小粒度微秒 : 片微秒;
}
static inline uint64_t 公平唤醒粒度(const 任务控制块 *任务) {
    uint32_t 权重值 = 任务->权重 ? 任务->权重 : 1024u;
    return (uint64_t)唤醒迟滞微秒 * 1024ull / (uint64_t)权重值;
}
static inline uint64_t 公平键(const 任务控制块 *任务) {
    return 任务->公平截止;
}
typedef struct { uint8_t 类; uint64_t 截止; } 排序键;

static inline uint8_t 键分类(const 任务控制块 *任务) {
    switch (任务->策略) {
    case 调度_硬实时: return 0;
    case 调度_软实时: return 1;
    default:                return 2;
    }
}
static inline 排序键 取键(const 任务控制块 *任务) {
    排序键 键;
    键.类 = 键分类(任务);
    键.截止 = (任务->策略 == 调度_公平) ? 公平键(任务)
                                        : 任务->截止点.截止;
    if (键.截止 == 0) 键.截止 = UINT64_MAX;
    return 键;
}
static inline int 键比较(排序键 左键, 排序键 右键) {
    if (左键.类 != 右键.类) return (左键.类 < 右键.类) ? -1 : 1;
    if (左键.截止 < 右键.截止) return -1;
    if (左键.截止 > 右键.截止) return 1;
    return 0;
}
static inline bool 公平抢占判定(uint64_t 现截, uint64_t 候选截,
                                       const 任务控制块 *候选) {
    if (候选截 == 0 || 现截 <= 候选截) return false;
    return (现截 - 候选截) > 公平唤醒粒度(候选);
}
#ifdef USERLAND_TEST
int 调度_测_键类(uint32_t 任务号) {
    哈希结果 查果 = 哈希查找(任务号);
    if (!查果.任务) return -1;
    int 类别 = (int)键分类(查果.任务);
    任务释放(查果.任务);
    return 类别;
}
int 调度_测_键比较(uint32_t 任务号一, uint32_t 任务号二) {
    哈希结果 查果一 = 哈希查找(任务号一), 查果二 = 哈希查找(任务号二);
    if (!查果一.任务 || !查果二.任务) {
        if (查果一.任务) 任务释放(查果一.任务);
        if (查果二.任务) 任务释放(查果二.任务);
        return (-2147483647 - 1);
    }
    int 比较结果 = 键比较(取键(查果一.任务), 取键(查果二.任务));
    任务释放(查果一.任务);
    任务释放(查果二.任务);
    return 比较结果;
}
int 调度_测_就绪数(uint32_t 核号) {
    if (核号 >= 全局调度器.核数) return -1;
    return (int)atomic_load_explicit(&全局调度器.核表[核号].就绪数, memory_order_relaxed);
}
#endif
static inline uint64_t 公平截止(const 任务控制块 *任务, uint32_t 核号) {
    uint32_t 请求片长 = 任务->片长 ? 任务->片长 : 片长计算(任务, 核号);
    /* 【组层级】基准虚时取"任务虚时"与"所属组虚时"的较大者：
       组内成员不会因为自身虚时低就越过整个组的进度，
       组与组之间因此按各自组虚时公平推进（等价于一层层级公平队列）。 */
    uint64_t 基准虚时 = 任务->虚时;
    uint32_t 组号 = 任务->调度组号;
    if (组号 > 0 && 组号 <= 调度组上限) {
        uint64_t 组钟 = 全局调度器.调度组表[组号 - 1].组虚时;
        if (组钟 > 基准虚时) 基准虚时 = 组钟;
    }
    return 基准虚时 + 公平虚片(任务, 核号, 请求片长);
}
static inline void 虚钟推进(每核状态 *本核, uint64_t 增微秒, uint32_t 额外权) {
    uint32_t 权重和 = 本核->公平队.权重和 + 额外权;
    if (!权重和 || 增微秒 == 0) return;
    本核->公平队.虚拟钟 += 增微秒 * 1024ull / (uint64_t)权重和;
}
static inline void 虚钟同步于(每核状态 *本核, uint32_t 额外权, uint64_t 此刻) {
    uint64_t 上次同步时刻 = 本核->公平队.虚钟微秒;
    if (!上次同步时刻) { 本核->公平队.虚钟微秒 = 此刻; return; }
    if (此刻 <= 上次同步时刻) return;
    虚钟推进(本核, 此刻 - 上次同步时刻, 额外权);
    本核->公平队.虚钟微秒 = 此刻;
}
static inline void 虚钟同步(每核状态 *本核, uint32_t 额外权) {
    虚钟同步于(本核, 额外权, 取当前微秒());
}
static inline int64_t 公平滞后(const 每核状态 *本核, const 任务控制块 *任务) {
    return (int64_t)任务->虚时 - (int64_t)本核->公平队.虚拟钟;
}
static inline bool 公平可运行(const 每核状态 *本核, const 任务控制块 *任务) {
    return 公平滞后(本核, 任务) <= 0;
}
static inline void 虚时结算于(任务控制块 *任务, uint64_t 此刻) {
    if (!任务 || 任务->任务号 >= 0x80000000U) return;
    if (任务->策略 != 调度_公平) return;
    if (任务->开跑微秒 == 0) { 任务->结算水印 = 此刻; return; }
    if (此刻 > 任务->结算水印) {
        uint32_t 权重值 = 任务->权重 ? 任务->权重 : 1024u;
        任务->虚时 += (此刻 - 任务->结算水印) * 1024ull / (uint64_t)权重值;
    }
    任务->结算水印 = 此刻;
}
static inline void 虚时结算(任务控制块 *任务) {
    虚时结算于(任务, 取当前微秒());
}
static inline void 虚时挂起(任务控制块 *任务) {
    if (!任务) return;
    虚时结算(任务);
    任务->结算水印 = 取当前微秒();
    任务->开跑微秒 = 0;
}
static inline void 公平放置(任务控制块 *任务, 每核状态 *本核, uint32_t 核号) {
    uint64_t 额度 = 公平虚片(任务, 核号, 片长计算(任务, 核号))
                    * (uint64_t)蓝补量子上限;
    uint64_t 基础 = (本核->公平队.时基 > 额度) ? (本核->公平队.时基 - 额度) : 0;
    if (任务->虚时 < 基础) 任务->虚时 = 基础;
}
static inline void 公平重锚(任务控制块 *任务, uint32_t 源核, uint32_t 至核) {
    if (源核 == 至核 || 源核 >= 全局调度器.核数 || 至核 >= 全局调度器.核数) return;
    int64_t 滞后值 = (int64_t)任务->虚时 - (int64_t)全局调度器.核表[源核].公平队.虚拟钟;
    int64_t 新虚时 = (int64_t)全局调度器.核表[至核].公平队.虚拟钟 + 滞后值;
    任务->虚时 = (新虚时 > 0) ? (uint64_t)新虚时 : 0;
    任务->虚滞后 = 滞后值;
}
static inline uint64_t 公平堆键(const 公平堆 *堆, const 任务控制块 *任务) {
    return 堆->按虚时 ? 任务->虚时 : 公平键(任务);
}
static inline bool 公平堆比较(const 公平堆 *堆, const 任务控制块 *左任务, const 任务控制块 *右任务) {
    uint64_t 左键 = 公平堆键(堆, 左任务), 右键 = 公平堆键(堆, 右任务);
    if (左键 != 右键) return 左键 < 右键;
    return 左任务->任务号 < 右任务->任务号;
}
static void 公平堆交换(公平堆 *堆, uint32_t 下标一, uint32_t 下标二) {
    任务控制块 *任务一 = 堆->项[下标一], *任务二 = 堆->项[下标二];
    堆->项[下标一] = 任务二; 堆->项[下标二] = 任务一;
    任务二->公平堆位 = 下标一; 任务一->公平堆位 = 下标二;
}
static void 公平堆上浮(公平堆 *堆, uint32_t 下标) {
    while (下标 > 0) {
        uint32_t 父下标 = (下标 - 1) / 2;
        if (!公平堆比较(堆, 堆->项[下标], 堆->项[父下标])) break;
        公平堆交换(堆, 下标, 父下标);
        下标 = 父下标;
    }
}
static void 公平堆下沉(公平堆 *堆, uint32_t 下标) {
    for (;;) {
        uint32_t 左子下标 = 2 * 下标 + 1, 右子下标 = 2 * 下标 + 2, 最小下标 = 下标;
        if (左子下标 < 堆->数量 && 公平堆比较(堆, 堆->项[左子下标], 堆->项[最小下标])) 最小下标 = 左子下标;
        if (右子下标 < 堆->数量 && 公平堆比较(堆, 堆->项[右子下标], 堆->项[最小下标])) 最小下标 = 右子下标;
        if (最小下标 == 下标) break;
        公平堆交换(堆, 下标, 最小下标);
        下标 = 最小下标;
    }
}
static bool 公平堆扩容(公平堆 *堆) {
    uint32_t 新容量 = 堆->容量 ? 堆->容量 * 2u : 公平堆初始容量;
    任务控制块 **新项表 = (任务控制块 **)调度分配((size_t)新容量 * sizeof(任务控制块 *));
    if (!新项表) return false;
    for (uint32_t 下标 = 0; 下标 < 堆->数量; 下标++) 新项表[下标] = 堆->项[下标];
    if (堆->项) 调度释放(堆->项);
    堆->项 = 新项表; 堆->容量 = 新容量;
    return true;
}
static bool 公平堆压入(公平堆 *堆, 任务控制块 *任务, uint8_t 归属) {
    if (堆->数量 >= 堆->容量 && !公平堆扩容(堆)) return false;
    堆->项[堆->数量] = 任务;
    任务->公平堆位 = 堆->数量;
    任务->公平归属 = 归属;
    任务->所在容器 = 容器_公平堆;
    堆->数量++;
    公平堆上浮(堆, 堆->数量 - 1);
    return true;
}
static 任务控制块 *公平堆弹出(公平堆 *堆) {
    if (堆->数量 == 0) return NULL;
    任务控制块 *堆顶 = 堆->项[0];
    堆->数量--;
    if (堆->数量 > 0) {
        堆->项[0] = 堆->项[堆->数量];
        堆->项[0]->公平堆位 = 0;
        公平堆下沉(堆, 0);
    }
    堆顶->公平归属 = 公平位无;
    堆顶->所在容器 = 容器_无;
    return 堆顶;
}
/* 堆位不符时线性定位；仍找不到就保留归属，交上层判是否收敛 */
static void 公平堆摘除(公平堆 *堆, 任务控制块 *任务) {
    if (!任务 || 任务->公平归属 == 公平位无) return;
    uint32_t 位置 = 任务->公平堆位;
    if (!堆->项 || 位置 >= 堆->数量 || 堆->项[位置] != 任务) {
        位置 = 堆->数量;
        for (uint32_t 下标 = 0; 堆->项 && 下标 < 堆->数量; 下标++)
            if (堆->项[下标] == 任务) { 位置 = 下标; break; }
        if (位置 >= 堆->数量) return;
    }
    堆->数量--;
    if (位置 < 堆->数量) {
        堆->项[位置] = 堆->项[堆->数量];
        堆->项[位置]->公平堆位 = 位置;
        公平堆下沉(堆, 位置);
        公平堆上浮(堆, 位置);
    }
    任务->公平归属 = 公平位无;
    任务->所在容器 = 容器_无;
}
static void 公平时基更新(每核状态 *本核) {
    if (!本核->公平队.时基脏) return;
    uint64_t 最小时基 = UINT64_MAX;
    for (uint32_t 下标 = 0; 下标 < 本核->公平队.就绪.数量; 下标++) {
        uint64_t 候选虚时 = 本核->公平队.就绪.项[下标]->虚时;
        if (候选虚时 < 最小时基) 最小时基 = 候选虚时;
    }
    for (uint32_t 下标 = 0; 下标 < 本核->公平队.超额.数量; 下标++) {
        uint64_t 候选虚时 = 本核->公平队.超额.项[下标]->虚时;
        if (候选虚时 < 最小时基) 最小时基 = 候选虚时;
    }
    for (uint32_t 下标 = 0; 下标 < 本核->公平队.预算.数量; 下标++) {
        uint64_t 候选虚时 = 本核->公平队.预算.项[下标]->虚时;
        if (候选虚时 < 最小时基) 最小时基 = 候选虚时;
    }
    if (最小时基 != UINT64_MAX && 最小时基 > 本核->公平队.时基) 本核->公平队.时基 = 最小时基;
    本核->公平队.时基脏 = 0;
}
static inline void 饥饿标记(虚轮 *轮, 任务控制块 *任务, uint64_t 此刻) {
    if (任务->任务号 >= 0x80000000U) return;
    if (!任务->饥饿起点) 任务->饥饿起点 = 此刻;
    uint8_t 类号 = (任务->策略 <= 调度_硬实时) ? 任务->策略 : 调度_公平;
    uint64_t 起点 = 任务->饥饿起点;
    if (起点 && (!轮->最早等待[类号] || 起点 < 轮->最早等待[类号])) 轮->最早等待[类号] = 起点;
}
static void 公平账增(每核状态 *本核, 任务控制块 *任务) {
    本核->公平队.权重和 += 任务->权重 ? 任务->权重 : 1024u;
}
static void 公平账减(每核状态 *本核, 任务控制块 *任务) {
    uint32_t 权重值 = 任务->权重 ? 任务->权重 : 1024u;
    本核->公平队.权重和 = (本核->公平队.权重和 > 权重值) ? (本核->公平队.权重和 - 权重值) : 0;
    if (任务->虚时 <= 本核->公平队.时基) 本核->公平队.时基脏 = 1;
    公平时基更新(本核);
}
static void 公平初始化(uint32_t 核号) {
    if (!核号有效(核号)) return;
    每核状态 *本核 = &全局调度器.核表[核号];
    本核->公平队.就绪.项 = NULL;    本核->公平队.就绪.数量 = 0;
    本核->公平队.就绪.容量 = 0;         本核->公平队.就绪.按虚时 = 0;
    本核->公平队.超额.项 = NULL; 本核->公平队.超额.数量 = 0;
    本核->公平队.超额.容量 = 0;      本核->公平队.超额.按虚时 = 1;
    本核->公平队.预算.项 = NULL;   本核->公平队.预算.数量 = 0;
    本核->公平队.预算.容量 = 0;        本核->公平队.预算.按虚时 = 0;
    本核->公平队.时基 = 0;
    本核->公平队.时基脏 = 0;
    本核->公平队.虚拟钟 = 0;
    本核->公平队.虚钟微秒 = 0;
    本核->公平队.权重和 = 0;
    调度锁初始化(&本核->公平队.锁);
}
static bool 公平入队(任务控制块 *任务, uint32_t 核号) {
    if (!任务 || 核号 >= 全局调度器.核数) return false;
    每核状态 *本核 = &全局调度器.核表[核号];
    自旋获取(&本核->公平队.锁);
    任务->权重 = 公平权重(任务->基础片长);
    虚时结算(任务);
    if (任务->公平归属 != 公平位无) {
        自旋释放(&本核->公平队.锁);
        return true;
    }
    调制演化(任务, 本核);
    公平放置(任务, 本核, 核号);
    任务->公平截止 = 公平截止(任务, 核号);
    任务->虚滞后 = 公平滞后(本核, 任务);
    bool 可投 = 公平可运行(本核, 任务);
    if (全局调度器.用三色) {
        bool 入队成功 = 可投 ? 虚轮插入(&本核->三色轮, 任务, 本核->公平队.虚拟钟,
                                    本核->三色粒度[三色蓝], +1)
                       : 公平堆压入(&本核->公平队.超额, 任务, 公平位超额);
        if (!入队成功) { 自旋释放(&本核->公平队.锁); return 任务->在盘 != 0; }
    } else {
        公平堆 *堆 = 可投 ? &本核->公平队.就绪 : &本核->公平队.超额;
        if (!公平堆压入(堆, 任务, 可投 ? 公平位就绪 : 公平位超额)) {
            自旋释放(&本核->公平队.锁);
            return false;
        }
    }
    公平账增(本核, 任务);
    饥饿标记(&本核->三色轮, 任务, 取当前微秒());
    自旋释放(&本核->公平队.锁);
    atomic_store_explicit(&任务->入队核, (int)核号, memory_order_release);
    负载增(本核, 任务);
    return true;
}
/* 三堆逐个尝试摘除；摘到才记账，全找不到则收敛影子归属并回报失败 */
static bool 公平移除(任务控制块 *任务, uint32_t 核号) {
    if (!任务 || 核号 >= 全局调度器.核数) return false;
    每核状态 *本核 = &全局调度器.核表[核号];
    自旋获取(&本核->公平队.锁);
    if (任务->公平归属 == 公平位无) { 自旋释放(&本核->公平队.锁); return false; }
    公平堆 *各堆[3] = { &本核->公平队.就绪, &本核->公平队.超额, &本核->公平队.预算 };
    公平堆 *首选 = (任务->公平归属 == 公平位超额) ? 各堆[1]
                : (任务->公平归属 == 公平位预算)   ? 各堆[2]
                :                                         各堆[0];
    公平堆摘除(首选, 任务);
    for (int 序 = 0; 任务->公平归属 != 公平位无 && 序 < 3; 序++)
        if (各堆[序] != 首选) 公平堆摘除(各堆[序], 任务);
    if (任务->公平归属 != 公平位无) {
        不变量违规();
        任务->公平归属 = 公平位无;
        if (任务->所在容器 == 容器_公平堆) 任务->所在容器 = 容器_无;
        自旋释放(&本核->公平队.锁);
        return false;
    }
    公平账减(本核, 任务);
    自旋释放(&本核->公平队.锁);
    负载减(本核, 任务);
    return true;
}
static int 组预算可支(任务控制块 *任务) {
    if (任务->调度组号 == 0 || 任务->调度组号 > 调度组上限) return 1;
    调度组 *组 = &全局调度器.调度组表[任务->调度组号 - 1];
    自旋获取(&组->锁);
    /* 配额百分比为 0 视为未设限：只分配了组号、没调用 组设限 的组
       不应被拦住。原判据在这种情况下返回不可支，任务会被压在预算堆里。 */
    int 可支 = (组->配额百分比 == 0)
            || (组->剩余额度 > 0)
            || (组->配额百分比 > 0 && !组->蓝服务);
    自旋释放(&组->锁);
    return 可支;
}
static void 组耗预算(任务控制块 *任务) {
    if (任务->调度组号 == 0 || 任务->调度组号 > 调度组上限) return;
    调度组 *组 = &全局调度器.调度组表[任务->调度组号 - 1];
    自旋获取(&组->锁);
    if (组->剩余额度 > 0) 组->剩余额度--;
    组->蓝服务 = 1;
    自旋释放(&组->锁);
}
static void 组预算重置(void) {
    for (uint32_t 组号 = 0; 组号 < 调度组上限; 组号++) {
        调度组 *组 = &全局调度器.调度组表[组号];
        自旋获取(&组->锁);
        组->剩余额度 = (int32_t)(组->配额百分比 * 组预算周期拍 / 100);
        组->蓝服务 = 0;
        自旋释放(&组->锁);
    }
}
static 任务控制块* 公平出队(uint32_t 核号) {
    if (!核号有效(核号)) return NULL;
    每核状态 *本核 = &全局调度器.核表[核号];
    自旋获取(&本核->公平队.锁);
    while (本核->公平队.超额.数量 > 0 &&
           本核->公平队.超额.项[0]->虚时 <= 本核->公平队.虚拟钟) {
        任务控制块 *任务 = 公平堆弹出(&本核->公平队.超额);
        if (!公平堆压入(&本核->公平队.就绪, 任务, 公平位就绪)) {
            公平堆压入(&本核->公平队.超额, 任务, 公平位超额);
            break;
        }
    }
    if (本核->公平队.就绪.数量 == 0 && 本核->公平队.超额.数量 > 0) {
        uint64_t 最小虚时 = 本核->公平队.超额.项[0]->虚时;
        if (最小虚时 > 本核->公平队.虚拟钟) 本核->公平队.虚拟钟 = 最小虚时;
    }
    while (本核->公平队.超额.数量 > 0 &&
           本核->公平队.超额.项[0]->虚时 <= 本核->公平队.虚拟钟) {
        任务控制块 *任务 = 公平堆弹出(&本核->公平队.超额);
        if (!公平堆压入(&本核->公平队.就绪, 任务, 公平位就绪)) {
            公平堆压入(&本核->公平队.超额, 任务, 公平位超额);
            break;
        }
    }
    任务控制块 *选中任务 = NULL;
    while (本核->公平队.就绪.数量 > 0) {
        任务控制块 *候选 = 公平堆弹出(&本核->公平队.就绪);
        if (!组预算可支(候选)) {
            if (!公平堆压入(&本核->公平队.预算, 候选, 公平位预算)) { 选中任务 = 候选; break; }
            continue;
        }
        if (公平可运行(本核, 候选)) { 选中任务 = 候选; break; }
        if (!公平堆压入(&本核->公平队.超额, 候选, 公平位超额)) { 选中任务 = 候选; break; }
    }
    if (选中任务) {
        选中任务->虚滞后 = 公平滞后(本核, 选中任务);
        组耗预算(选中任务);
        公平账减(本核, 选中任务);
    }
    自旋释放(&本核->公平队.锁);
    if (!选中任务) return NULL;
    atomic_store_explicit(&选中任务->入队核, -1, memory_order_release);
    负载减(本核, 选中任务);
    任务引用(选中任务);
    return 选中任务;
}
static void 公平超额回流(uint32_t 核号, uint32_t 上限) {
    if (!核号有效(核号)) return;
    每核状态 *本核 = &全局调度器.核表[核号];
    自旋获取(&本核->公平队.锁);
    while (上限-- > 0 && 本核->公平队.超额.数量 > 0 &&
           本核->公平队.超额.项[0]->虚时 <= 本核->公平队.虚拟钟) {
        任务控制块 *任务 = 公平堆弹出(&本核->公平队.超额);
        bool 回流成功;
        if (全局调度器.用三色) {
            任务->公平截止 = 公平截止(任务, 核号);
            回流成功 = 虚轮插入(&本核->三色轮, 任务, 本核->公平队.虚拟钟,
                            本核->三色粒度[三色蓝], +1);
        } else {
            回流成功 = 公平堆压入(&本核->公平队.就绪, 任务, 公平位就绪);
        }
        if (!回流成功) {
            公平堆压入(&本核->公平队.超额, 任务, 公平位超额);
            break;
        }
    }
    自旋释放(&本核->公平队.锁);
}

/* ==================== 14 表盘轮转 ==================== */

static inline uint32_t 表盘位移(uint32_t 槽数) {
    uint32_t 位宽 = 0;
    while ((1u << 位宽) < 槽数) 位宽++;
    return 16u - 位宽;
}
static bool 表盘集初始化(表盘集 *盘集, uint32_t 槽数, uint32_t 量子值) {
    调度清零(盘集, sizeof(*盘集));
    盘集->槽数  = 槽数;
    盘集->量子 = 量子值;
    调度锁初始化(&盘集->锁);
    盘集->表盘[0].槽 = (任务控制块 **)调度分配((size_t)槽数 * sizeof(任务控制块 *));
    if (!盘集->表盘[0].槽) { 盘集->圆数 = 0; return false; }
    盘集->表盘[0].槽数 = 槽数;
    盘集->圆数 = 1;
    return true;
}
static bool 表盘插入(表盘集 *盘集, 任务控制块 *任务) {
    if (!盘集 || !任务 || 盘集->圆数 == 0 || 任务->在盘) return false;
    自旋获取(&盘集->锁);
    uint32_t 合计 = 0;
    for (uint32_t 圆下标 = 0; 圆下标 < 盘集->圆数; 圆下标++) 合计 += 盘集->表盘[圆下标].计数;
    if (合计 >= 盘集->槽数 * 表盘承载倍数 && 盘集->圆数 < 表盘每类圆数) {
        uint32_t 新圆下标 = 盘集->圆数;
        盘集->表盘[新圆下标].槽 = (任务控制块 **)调度分配((size_t)盘集->槽数 * sizeof(任务控制块 *));
        if (盘集->表盘[新圆下标].槽) { 盘集->表盘[新圆下标].槽数 = 盘集->槽数; 盘集->圆数 = 新圆下标 + 1; }
    }
    uint32_t 目标圆 = 任务->任务号 % 盘集->圆数;
    表盘 *盘 = &盘集->表盘[目标圆];
    if (!盘->槽) { 自旋释放(&盘集->锁); return false; }
    uint32_t 槽位 = (uint32_t)环角(&任务->相位环) >> 表盘位移(盘集->槽数);
    任务->盘链 = 盘->槽[槽位];
    盘->槽[槽位] = 任务;
    任务->盘槽 = (uint16_t)槽位;
    任务->盘圆 = (uint8_t)目标圆;
    任务->在盘 = 1;
    任务->所在容器 = 容器_表盘;
    盘->计数++;
    自旋释放(&盘集->锁);
    return true;
}
static bool 表盘移除(表盘集 *盘集, 任务控制块 *任务) {
    if (!盘集 || !任务 || !任务->在盘) return false;
    自旋获取(&盘集->锁);
    if (!任务->在盘) { 自旋释放(&盘集->锁); return false; }
    uint32_t 圆下标 = 任务->盘圆;
    if (圆下标 >= 盘集->圆数 || !盘集->表盘[圆下标].槽) { 自旋释放(&盘集->锁); return false; }
    表盘 *盘 = &盘集->表盘[圆下标];
    uint32_t 槽位 = 任务->盘槽;
    if (槽位 >= 盘->槽数) { 任务->在盘 = 0; 任务->所在容器 = 容器_无; 自旋释放(&盘集->锁); return false; }
    任务控制块 **链位 = &盘->槽[槽位];
    while (*链位 && *链位 != 任务) 链位 = &(*链位)->盘链;
    bool 摘除成功 = false;
    if (*链位 == 任务) { *链位 = 任务->盘链; 盘->计数--; 摘除成功 = true; }
    任务->盘链 = NULL;
    任务->在盘 = 0;
    任务->所在容器 = 容器_无;
    while (盘集->圆数 > 1 && 盘集->表盘[盘集->圆数 - 1].计数 == 0) {
        表盘 *末盘 = &盘集->表盘[盘集->圆数 - 1];
        if (末盘->槽) { 调度释放(末盘->槽); 末盘->槽 = NULL; }
        末盘->计数 = 0;
        盘集->圆数--;
        if (盘集->游标 >= 盘集->圆数) 盘集->游标 = 0;
    }
    自旋释放(&盘集->锁);
    return 摘除成功;
}
static 任务控制块 *表盘摘取(表盘集 *盘集) {
    if (!盘集 || 盘集->圆数 == 0) return NULL;
    自旋获取(&盘集->锁);
    uint32_t 移位数 = 表盘位移(盘集->槽数);
    for (uint32_t 圆偏移 = 0; 圆偏移 < 盘集->圆数; 圆偏移++) {
        uint32_t 圆下标 = (盘集->游标 + 圆偏移) % 盘集->圆数;
        表盘 *盘 = &盘集->表盘[圆下标];
        if (!盘->槽 || 盘->计数 == 0) continue;
        for (uint32_t 槽偏移 = 0; 槽偏移 < 盘集->槽数; 槽偏移++) {
            uint32_t 槽位 = (((uint32_t)盘集->指针角 >> 移位数) + 槽偏移) & (盘集->槽数 - 1);
            任务控制块 *任务 = 盘->槽[槽位];
            if (!任务) continue;
            盘->槽[槽位] = 任务->盘链;
            任务->盘链 = NULL;
            任务->在盘 = 0;
            任务->所在容器 = 容器_无;
            盘->计数--;
            盘集->游标 = (圆下标 + 1) % 盘集->圆数;
            自旋释放(&盘集->锁);
            任务引用(任务);
            return 任务;
        }
    }
    自旋释放(&盘集->锁);
    return NULL;
}
static inline void 表盘推针(表盘集 *盘集) {
    盘集->指针角 = (uint16_t)(盘集->指针角 + (uint16_t)表盘指针步进);
}
static inline uint32_t 表盘量子(uint8_t 策略) {
    switch (策略) {
        case 调度_硬实时: return 表盘量子硬;
        case 调度_软实时: return 表盘量子软;
        default:                return 表盘量子公平;
    }
}

/* ==================== 15 三色虚轮与老化 ==================== */

static inline uint32_t 虚轮尾零(uint64_t 键值) {
    if (!键值) return 64;
    return 63u - 前导零数(键值 & (~键值 + 1ULL));
}
static inline uint64_t 虚轮键(const 虚轮 *轮, const 任务控制块 *任务) {
    (void)轮;
    return (任务->策略 == 调度_公平) ? 任务->公平截止
                                     : 任务->截止点.截止;
}
static inline uint32_t 虚轮指针(uint64_t 钟, uint32_t 粒度, uint32_t 槽数) {
    return (uint32_t)((钟 / 粒度) & (槽数 - 1));
}
static inline uint32_t 虚轮偏移(uint64_t 钟, uint64_t 截止时刻, uint32_t 粒度, uint32_t 槽数) {
    if (粒度 == 0 || 槽数 == 0) return 0;
    uint64_t 间隔 = (截止时刻 > 钟) ? (截止时刻 - 钟) : 0;
    uint64_t 偏移槽数 = 间隔 / 粒度;
    if (偏移槽数 >= 槽数) 偏移槽数 = 槽数 - 1;
    return (uint32_t)偏移槽数;
}
static bool 虚轮初始化(虚轮 *轮, uint8_t 实时标记, uint32_t 槽数) {
    调度清零(轮, sizeof(*轮));
    轮->实时 = 实时标记;
    轮->槽数 = 槽数;
    轮->槽  = (任务控制块 **)调度分配((size_t)槽数 * sizeof(任务控制块 *));
    轮->位图 = (uint64_t *)调度分配((size_t)((槽数 + 63) / 64) * sizeof(uint64_t));
    if (!轮->槽 || !轮->位图) return false;
    return true;
}
static bool 虚轮插入(虚轮 *轮, 任务控制块 *任务, uint64_t 钟, uint32_t 粒度, int 方向) {
    if (!轮->槽 || 任务->在盘) return false;
    uint64_t 键 = 虚轮键(轮, 任务);
    uint32_t 偏移槽数 = 虚轮偏移(钟, 键, 粒度, 轮->槽数);
    uint32_t 当前指针 = 虚轮指针(钟, 粒度, 轮->槽数);
    uint32_t 槽位 = (uint32_t)((int32_t)当前指针 + 方向 * (int32_t)偏移槽数) & (轮->槽数 - 1);
    任务控制块 **链位 = &轮->槽[槽位];
    uint32_t 链长 = 1;
    while (*链位 && 虚轮键(轮, *链位) <= 键) { 链位 = &(*链位)->盘链; 链长++; }
    任务->盘链 = *链位;
    *链位 = 任务;
    任务->盘槽 = (uint16_t)槽位;
    任务->在盘 = 1;
    任务->所在容器 = 容器_三色轮;
    if (链长 > 轮->最长链) 轮->最长链 = 链长;
    轮->位图[槽位 >> 6] |= (1ULL << (槽位 & 63));
    轮->计数++;
    return true;
}
static bool 虚轮移除(虚轮 *轮, 任务控制块 *任务) {
    if (!任务->在盘) return false;
    if (!轮->槽) { 任务->在盘 = 0; return false; }
    uint32_t 槽位 = 任务->盘槽;
    if (槽位 >= 轮->槽数) { 任务->在盘 = 0; return false; }
    任务控制块 **链位 = &轮->槽[槽位];
    while (*链位 && *链位 != 任务) 链位 = &(*链位)->盘链;
    bool 移除成功 = false;
    if (*链位 == 任务) { *链位 = 任务->盘链; if (轮->计数 > 0) 轮->计数--;   /* 饱和：记账失配时不得下溢 */ 移除成功 = true; }
    任务->盘链 = NULL;
    任务->在盘 = 0;
    任务->所在容器 = 容器_无;
    if (!轮->槽[槽位]) 轮->位图[槽位 >> 6] &= ~(1ULL << (槽位 & 63));
    return 移除成功;
}
static 任务控制块 *虚轮摘取(虚轮 *轮, uint64_t 钟, uint32_t 粒度, int 方向) {
    if (!轮->槽 || 轮->计数 == 0) return NULL;
    uint32_t 字数 = (轮->槽数 + 63) / 64;
    uint32_t 指针位置 = 虚轮指针(钟, 粒度, 轮->槽数);
    uint32_t 起始字 = 指针位置 >> 6, 起始位 = 指针位置 & 63;
    for (uint32_t 字扫描序号 = 0; 字扫描序号 <= 字数; 字扫描序号++) {
        uint32_t 字序 = (字扫描序号 < 字数)
                    ? ((方向 > 0) ? ((起始字 + 字扫描序号) & (字数 - 1)) : ((起始字 - 字扫描序号) & (字数 - 1)))
                    : 起始字;
        uint64_t 当前字 = 轮->位图[字序];
        int 位号;
        if (字扫描序号 == 字数) {
            uint64_t 位字 = (方向 > 0) ? ((起始位 == 0) ? 0ULL : (当前字 & ((1ULL << 起始位) - 1)))
                                    : ((起始位 >= 63) ? 0ULL : (当前字 & ~((1ULL << (起始位 + 1)) - 1)));
            if (!位字) continue;
            位号 = (方向 > 0) ? (int)虚轮尾零(位字) : (63 - (int)前导零数(位字));
        } else if (方向 > 0) {
            uint64_t 位字 = 当前字 >> ((字扫描序号 == 0) ? 起始位 : 0);
            if (!位字) continue;
            位号 = ((字扫描序号 == 0) ? (int)起始位 : 0) + (int)虚轮尾零(位字);
        } else {
            int 最高位 = (字扫描序号 == 0) ? (int)起始位 : 63;
            uint64_t 掩码 = (最高位 >= 63) ? ~0ULL : ((1ULL << (最高位 + 1)) - 1);
            uint64_t 位字 = 当前字 & 掩码;
            if (!位字) continue;
            位号 = 63 - (int)前导零数(位字);
        }
        if (位号 < 0 || 位号 >= 64) continue;
        uint32_t 槽号 = (字序 << 6) + (uint32_t)位号;
        if (槽号 >= 轮->槽数) continue;
        任务控制块 *任务 = 轮->槽[槽号];
        if (!任务) continue;
        轮->槽[槽号] = 任务->盘链;
        任务->盘链 = NULL;
        任务->在盘 = 0;
        任务->所在容器 = 容器_无;
        if (轮->计数 > 0) 轮->计数--;   /* 饱和：记账失配时不得下溢 */
        if (!轮->槽[槽号]) 轮->位图[字序] &= ~(1ULL << (槽号 & 63));
        任务引用(任务);
        return 任务;
    }
    return NULL;
}
static 任务控制块 *虚轮窥视(虚轮 *轮, uint64_t 钟, uint32_t 粒度, int 方向) {
    if (!轮->槽 || 轮->计数 == 0) return NULL;
    uint32_t 字数 = (轮->槽数 + 63) / 64;
    uint32_t 指针位置 = 虚轮指针(钟, 粒度, 轮->槽数);
    uint32_t 起始字 = 指针位置 >> 6, 起始位 = 指针位置 & 63;
    for (uint32_t 字扫描序号 = 0; 字扫描序号 <= 字数; 字扫描序号++) {
        uint32_t 字序 = (字扫描序号 < 字数)
                    ? ((方向 > 0) ? ((起始字 + 字扫描序号) & (字数 - 1)) : ((起始字 - 字扫描序号) & (字数 - 1)))
                    : 起始字;
        uint64_t 当前字 = 轮->位图[字序];
        int 位号;
        if (字扫描序号 == 字数) {
            uint64_t 位字 = (方向 > 0) ? ((起始位 == 0) ? 0ULL : (当前字 & ((1ULL << 起始位) - 1)))
                                    : ((起始位 >= 63) ? 0ULL : (当前字 & ~((1ULL << (起始位 + 1)) - 1)));
            if (!位字) continue;
            位号 = (方向 > 0) ? (int)虚轮尾零(位字) : (63 - (int)前导零数(位字));
        } else if (方向 > 0) {
            uint64_t 位字 = 当前字 >> ((字扫描序号 == 0) ? 起始位 : 0);
            if (!位字) continue;
            位号 = ((字扫描序号 == 0) ? (int)起始位 : 0) + (int)虚轮尾零(位字);
        } else {
            int 最高位 = (字扫描序号 == 0) ? (int)起始位 : 63;
            uint64_t 掩码 = (最高位 >= 63) ? ~0ULL : ((1ULL << (最高位 + 1)) - 1);
            uint64_t 位字 = 当前字 & 掩码;
            if (!位字) continue;
            位号 = 63 - (int)前导零数(位字);
        }
        if (位号 < 0 || 位号 >= 64) continue;
        uint32_t 槽号 = (字序 << 6) + (uint32_t)位号;
        if (槽号 >= 轮->槽数) continue;
        if (轮->槽[槽号]) return 轮->槽[槽号];
    }
    return NULL;
}
static void 虚轮重分派(虚轮 *轮, uint64_t 钟, uint32_t 粒度, int 方向, uint32_t 上限) {
    if (!轮->槽 || 轮->计数 == 0) return;
    uint32_t 掩码   = 轮->槽数 - 1;
    uint32_t 指针   = 虚轮指针(钟, 粒度, 轮->槽数);
    uint32_t 起点槽 = (uint32_t)((int32_t)指针 + 方向 * (int32_t)掩码) & 掩码;
    任务控制块 **链位 = &轮->槽[起点槽];
    while (*链位 && 上限-- > 0) {
        任务控制块 *任务 = *链位;
        if (任务->策略 != 调度_公平) { 链位 = &任务->盘链; continue; }
        uint64_t 键 = 虚轮键(轮, 任务);
        uint32_t 偏移槽数 = 虚轮偏移(钟, 键, 粒度, 轮->槽数);
        if (偏移槽数 < 掩码) {
            *链位 = 任务->盘链;
            uint32_t 落位槽 = (uint32_t)((int32_t)指针 + 方向 * (int32_t)偏移槽数) & 掩码;
            任务控制块 **落位链 = &轮->槽[落位槽];
            while (*落位链 && 虚轮键(轮, *落位链) <= 键) 落位链 = &(*落位链)->盘链;
            任务->盘链 = *落位链;
            *落位链 = 任务;
            任务->盘槽 = (uint16_t)落位槽;
            轮->位图[落位槽 >> 6] |= (1ULL << (落位槽 & 63));
        } else {
            链位 = &任务->盘链;
        }
    }
    if (!轮->槽[起点槽]) 轮->位图[起点槽 >> 6] &= ~(1ULL << (起点槽 & 63));
}
static inline uint64_t 老化键(const 任务控制块 *任务, uint64_t 今微秒) {
    uint64_t 基础键 = (任务->策略 == 调度_公平) ? 任务->公平截止 : 任务->截止点.截止;
    if (!任务->饥饿起点 || 今微秒 <= 任务->饥饿起点) return 基础键;
    uint64_t 已等 = 今微秒 - 任务->饥饿起点;
    if (已等 < 老化起点微秒) return 基础键;
    uint64_t 步数 = 1u + (已等 - 老化起点微秒) / 老化步长微秒;
    uint64_t 额度 = (任务->策略 == 调度_公平)
                    ? 步数 * (uint64_t)虚拟轮粒度
                    : 步数 * (uint64_t)老化步长微秒;
    uint64_t 上限 = (任务->策略 == 调度_公平)
                 ? (uint64_t)老化虚拟上限 : (uint64_t)老化上限微秒;
    if (额度 > 上限) 额度 = 上限;
    return (基础键 > 额度) ? (基础键 - 额度) : 0;
}
/* 重算某色最早饥饿起点：无饥饿者即清零 */
static void 重算最早等待(虚轮 *轮, uint8_t 色) {
    uint64_t 最早 = 0;
    for (uint32_t 槽号 = 0; 槽号 < 轮->槽数; 槽号++)
        for (任务控制块 *候选 = 轮->槽[槽号]; 候选; 候选 = 候选->盘链)
            if (候选->策略 == 色 && 候选->饥饿起点
                && (!最早 || 候选->饥饿起点 < 最早)) 最早 = 候选->饥饿起点;
    轮->最早等待[色] = 最早;
}
/* 老化优先：全轮取"等待最久"者（按饥饿起点，而不是按截止键）。
   可顺带摘链。
   【无饥饿保证】原实现按 老化键 挑人 —— 而 老化键 = 截止键 - 有限补偿，
   补偿上限只有 老化虚拟上限。于是两个任务的截止键差距大于该上限时，即使一方
   已等了几十毫秒，仍然永远排不到前面：实测两个只睡一次后反复让出的任务，其中
   一个一次都没被调度（截止 2240 对 960）。
   等待时间超过老化起点后，正确的语义是"等得最久的先跑"——这本身就有界、可证明，
   不依赖补偿额度与键值差距的大小关系。故此处改为直接取最小饥饿起点。 */
static 任务控制块 *三手老化优先(虚轮 *轮, uint8_t 色, bool 须移除) {
    任务控制块 *最优任务 = NULL;
    任务控制块 **最优链位 = NULL;
    uint32_t 最优槽 = 0;
    uint64_t 最早起点 = 0;
    for (uint32_t 槽号 = 0; 槽号 < 轮->槽数; 槽号++) {
        任务控制块 **链位 = &轮->槽[槽号];
        while (*链位) {
            任务控制块 *候选 = *链位;
            if (候选->策略 == 色 && 候选->饥饿起点
                && (!最早起点 || 候选->饥饿起点 < 最早起点)) {
                最优任务 = 候选; 最优链位 = 链位; 最优槽 = 槽号;
                最早起点 = 候选->饥饿起点;
            }
            链位 = &候选->盘链;
        }
    }
    if (!最优任务) return NULL;
    if (须移除) {
        *最优链位 = 最优任务->盘链;
        最优任务->盘链 = NULL;
        最优任务->在盘 = 0;
        最优任务->所在容器 = 容器_无;
        if (轮->计数 > 0) 轮->计数--;   /* 饱和：记账失配时不得下溢 */
        if (!轮->槽[最优槽]) 轮->位图[最优槽 >> 6] &= ~(1ULL << (最优槽 & 63));
        重算最早等待(轮, 色);
    }
    /* 【引用契约】摘出/窥视都必须持一份引用再返回：调用方
       （三色公平出队 → 提交切换 → 上下文切换）在切换返回后会统一 任务释放
       一次。这里不取引用就等于"多释放一次"，引用计数归零后任务被 任务销毁
       直接抹掉 —— 表现为"任务状态还是就绪，却从环里消失"。
       实测：40 个睡眠者场景第 21 轮，tid102 的引用序列
         调度_睡眠(+1) → 上下文切换(-1) → 检查到期唤醒(-1) → 销毁，
       正是这条老化路径（三手摘取 有 任务引用，三手老化优先 当初漏了）。 */
    任务引用(最优任务);
    return 最优任务;
}
static 任务控制块 *三手摘取(虚轮 *轮, uint64_t 钟, uint32_t 粒度,
                              int 方向, uint8_t 色) {
    if (!轮->槽) return NULL;
    /* 【无蒸发保证】原实现只凭 轮->计数 == 0 就整轮返回。
       `计数` 是记账值，一旦与真实链表失配（实测：计数=0 而最长链=40），
       环里满满 40 个就绪任务却永远摘不到 —— 表现为"任务就绪、但再也不运行"，
       而自检也发现不了。这里改为：计数为 0 时再看最长链，只要链上有人就继续扫。 */
    if (轮->计数 == 0 && 轮->最长链 == 0) return NULL;
    if (轮->最早等待[色]) {
        uint64_t 今微秒 = 取当前微秒();
        if (今微秒 > 轮->最早等待[色] && 今微秒 - 轮->最早等待[色] >= 老化起点微秒)
            return 三手老化优先(轮, 色, true);
    }
    uint32_t 槽数 = 轮->槽数, 字数 = (槽数 + 63) / 64;
    uint32_t 指针位置 = 虚轮指针(钟, 粒度, 槽数);
    uint32_t 起始字 = 指针位置 >> 6, 起始位 = 指针位置 & 63;
    for (uint32_t 字扫描序号 = 0; 字扫描序号 <= 字数; 字扫描序号++) {
        uint32_t 字序 = (字扫描序号 < 字数)
                    ? ((方向 > 0) ? ((起始字 + 字扫描序号) & (字数 - 1)) : ((起始字 - 字扫描序号) & (字数 - 1)))
                    : 起始字;
        uint64_t 当前字 = 轮->位图[字序];
        int 位号;
        if (字扫描序号 == 字数) {
            uint64_t 位字 = (方向 > 0) ? ((起始位 == 0) ? 0ULL : (当前字 & ((1ULL << 起始位) - 1)))
                                    : ((起始位 >= 63) ? 0ULL : (当前字 & ~((1ULL << (起始位 + 1)) - 1)));
            if (!位字) continue;
            位号 = (方向 > 0) ? (int)虚轮尾零(位字) : (63 - (int)前导零数(位字));
        } else if (方向 > 0) { uint64_t 位字 = 当前字 >> ((字扫描序号 == 0) ? 起始位 : 0); if (!位字) continue;
                      位号 = ((字扫描序号 == 0) ? (int)起始位 : 0) + (int)虚轮尾零(位字); }
        else { int 最高位 = (字扫描序号 == 0) ? (int)起始位 : 63; uint64_t 掩码 = (最高位 >= 63) ? ~0ULL : ((1ULL << (最高位 + 1)) - 1);
               uint64_t 位字 = 当前字 & 掩码; if (!位字) continue;
               位号 = 63 - (int)前导零数(位字); }
        if (位号 < 0 || 位号 >= 64) continue;
        uint32_t 槽号 = (字序 << 6) + (uint32_t)位号;
        if (槽号 >= 槽数) continue;
        任务控制块 **链位 = &轮->槽[槽号];
        while (*链位) {
            任务控制块 *任务 = *链位;
            if (任务->策略 == 色) {
                *链位 = 任务->盘链;
                任务->盘链 = NULL;
                任务->在盘 = 0;
                任务->所在容器 = 容器_无;
                if (轮->计数 > 0) 轮->计数--;   /* 饱和：记账失配时不得下溢 */
                if (!轮->槽[槽号]) 轮->位图[槽号 >> 6] &= ~(1ULL << (槽号 & 63));
                if (任务->饥饿起点 && 任务->饥饿起点 == 轮->最早等待[色]) {
                    /* 【无饥饿保证】原实现直接清零。清零之后，
                       新入队者会用"自己的入队时刻"重新填满它 —— 于是环里若还有
                       更老的等待者（比如刚被唤醒、已等了几十毫秒的任务），它的
                       起点被永久掩盖，老化扫描再也不会触发，任务被自家兄弟饿死。
                       实测：两个只睡一次后反复让出的任务，第二个一次都没被调度；
                       手动调一次 重算最早等待 就立刻恢复。
                       改法：清零后立即重算全轮的最小起点（有更老者就保留它）。
                       代价是摘取时一次 O(槽数) 扫描；相对"就绪任务可能永不运行"
                       这个后果，这点代价必须付。 */
                    重算最早等待(轮, 色);
                }
                任务引用(任务);
                return 任务;
            }
            链位 = &任务->盘链;
        }
    }
    return NULL;
}
static 任务控制块 *三手窥视(虚轮 *轮, uint64_t 钟, uint32_t 粒度,
                              int 方向, uint8_t 色) {
    if (!轮->槽 || 轮->计数 == 0) return NULL;
    if (轮->最早等待[色]) {
        uint64_t 今微秒 = 取当前微秒();
        if (今微秒 > 轮->最早等待[色] && 今微秒 - 轮->最早等待[色] >= 老化起点微秒)
            return 三手老化优先(轮, 色, false);
    }
    uint32_t 槽数 = 轮->槽数, 字数 = (槽数 + 63) / 64;
    uint32_t 指针位置 = 虚轮指针(钟, 粒度, 槽数);
    uint32_t 起始字 = 指针位置 >> 6, 起始位 = 指针位置 & 63;
    for (uint32_t 字扫描序号 = 0; 字扫描序号 <= 字数; 字扫描序号++) {
        uint32_t 字序 = (字扫描序号 < 字数)
                    ? ((方向 > 0) ? ((起始字 + 字扫描序号) & (字数 - 1)) : ((起始字 - 字扫描序号) & (字数 - 1)))
                    : 起始字;
        uint64_t 当前字 = 轮->位图[字序];
        int 位号;
        if (字扫描序号 == 字数) {
            uint64_t 位字 = (方向 > 0) ? ((起始位 == 0) ? 0ULL : (当前字 & ((1ULL << 起始位) - 1)))
                                    : ((起始位 >= 63) ? 0ULL : (当前字 & ~((1ULL << (起始位 + 1)) - 1)));
            if (!位字) continue;
            位号 = (方向 > 0) ? (int)虚轮尾零(位字) : (63 - (int)前导零数(位字));
        } else if (方向 > 0) { uint64_t 位字 = 当前字 >> ((字扫描序号 == 0) ? 起始位 : 0); if (!位字) continue;
                      位号 = ((字扫描序号 == 0) ? (int)起始位 : 0) + (int)虚轮尾零(位字); }
        else { int 最高位 = (字扫描序号 == 0) ? (int)起始位 : 63; uint64_t 掩码 = (最高位 >= 63) ? ~0ULL : ((1ULL << (最高位 + 1)) - 1);
               uint64_t 位字 = 当前字 & 掩码; if (!位字) continue;
               位号 = 63 - (int)前导零数(位字); }
        if (位号 < 0 || 位号 >= 64) continue;
        uint32_t 槽号 = (字序 << 6) + (uint32_t)位号;
        if (槽号 >= 槽数) continue;
        for (任务控制块 *任务 = 轮->槽[槽号]; 任务; 任务 = 任务->盘链)
            if (任务->策略 == 色) return 任务;
    }
    return NULL;
}
static 任务控制块 *三色公平出队(uint32_t 核号) {
    if (!核号有效(核号)) return NULL;
    每核状态 *本核 = &全局调度器.核表[核号];
    自旋获取(&本核->公平队.锁);
    /* 【组预算回流 + V 闭环】被组预算扣下的任务原先只有等到
       "组预算周期拍"到点、由 预算耗尽排空 放回。但只要配额小（如 20%），
       它们就会在预算堆里长期停着；而虚拟钟只在有任务运行时前进，于是
       "没人跑 → 钟不动 → 永远不合格 → 更没人跑"形成停摆。
       实测：组 20%/80% 配置下，两个任务各只跑 1 次，200 轮后仍在原处。
       修法：① 若本核已无任何可运行任务、预算堆非空，就把虚拟钟推进到
               预算堆头的虚时（等价 EEVDF 的 min_vruntime 兜底推进）；
             ② 每次出队时顺带把"虚时不晚于虚拟钟"的预算任务放回环里。
       这样组配额只限制"同时可跑的量"，不会让任务永久滞留。 */
    /* 【V 闭环】对齐 EEVDF 的 min_vruntime 推进思路（自研实现）：
       `时基` 已经维护为本核队列任务的【最小虚时】（单调下界），但 `虚拟钟`
       原先只在有任务真正消耗 CPU 时才前进。于是出现停摆：
       任务被扣在超额/预算堆里 → 没人跑 → 钟不动 → 它永远不合格 → 更没人跑。
       实测：组预算 20%/80% 配比下，任务会滞留；修好测试体后配比是对的，
       但"环里只剩被扣任务"时仍会卡住。
       现在让虚拟钟随时跟上时基：只要队列里还有任务，钟就不会停在它们身后。 */
    公平时基更新(本核);
    if (本核->公平队.时基 > 本核->公平队.虚拟钟)
        本核->公平队.虚拟钟 = 本核->公平队.时基;
    if (本核->三色轮.计数 == 0 && 本核->公平队.超额.数量 == 0
        && 本核->公平队.就绪.数量 == 0
        && 本核->公平队.预算.数量 > 0 && 本核->公平队.预算.项[0]) {
        uint64_t 预算头虚时 = 本核->公平队.预算.项[0]->虚时;
        if (预算头虚时 > 本核->公平队.虚拟钟)
            本核->公平队.虚拟钟 = 预算头虚时;
    }
    while (本核->公平队.预算.数量 > 0 && 本核->公平队.预算.项[0]
           && 本核->公平队.预算.项[0]->虚时 <= 本核->公平队.虚拟钟) {
        任务控制块 *任务 = 公平堆弹出(&本核->公平队.预算);
        任务->公平截止 = 公平截止(任务, 核号);
        任务->虚滞后 = 公平滞后(本核, 任务);
        if (!虚轮插入(&本核->三色轮, 任务, 本核->公平队.虚拟钟,
                      本核->三色粒度[三色蓝], +1)) {
            公平堆压入(&本核->公平队.预算, 任务, 公平位预算);
            break;
        }
        if (任务->在盘) 任务->公平归属 = 公平位无;
    }
    /* 【无饥饿保证】超额堆的迁移原实现只在【环空】时兜底推进虚拟钟
       （见下方 已重试 分支），因此只要环里还有别的公平任务——哪怕它只是不停地
       让出、实际不消耗虚拟时间——超额里的任务就永远得不到迁移。
       实测：两个只睡一次后反复让出的任务，第二个被永久饿死（12 一次都没被调度）；
       把第一个任务改成"睡完再睡很久"（环会空）后两个都正常。内核侧的"任务醒来
       再也不运行"正是这个机制。
       修法：把触发条件从"环空"扩展为"超额头等待超过老化起点"。虚拟钟推进量与
       原兜底完全相同（直接对齐到超额头虚时），因此不改变原有排序语义，只给
       等待时间设了上界：任何停在超额堆的任务最多等 老化起点微秒 就会被迁回。 */
    if (本核->公平队.超额.数量 > 0) {
        任务控制块 *超额头 = 本核->公平队.超额.项[0];
        if (超额头 && 超额头->饥饿起点) {
            uint64_t 今微秒 = 取当前微秒();
            if (今微秒 > 超额头->饥饿起点
                && 今微秒 - 超额头->饥饿起点 >= 老化起点微秒
                && 超额头->虚时 > 本核->公平队.虚拟钟) {
                本核->公平队.虚拟钟 = 超额头->虚时;
            }
        }
    }
    while (本核->公平队.超额.数量 > 0 &&
           本核->公平队.超额.项[0]->虚时 <= 本核->公平队.虚拟钟) {
        任务控制块 *任务 = 公平堆弹出(&本核->公平队.超额);
        任务->公平截止 = 公平截止(任务, 核号);
        if (!虚轮插入(&本核->三色轮, 任务, 本核->公平队.虚拟钟, 本核->三色粒度[三色蓝], +1)) {
            公平堆压入(&本核->公平队.超额, 任务, 公平位超额);
            break;
        }
    }
    任务控制块 *选中任务 = NULL;
    bool 取自三色轮 = false, 已重试 = false;
    while (1) {
        选中任务 = 三手摘取(&本核->三色轮, 本核->公平队.虚拟钟, 本核->三色粒度[三色蓝], +1, 调度_公平);
        取自三色轮 = (选中任务 != NULL);
        if (!选中任务) {
            if (已重试 || 本核->公平队.超额.数量 == 0) break;
            已重试 = true;
            uint64_t 最小虚时 = 本核->公平队.超额.项[0]->虚时;
            if (最小虚时 > 本核->公平队.虚拟钟) 本核->公平队.虚拟钟 = 最小虚时;
            while (本核->公平队.超额.数量 > 0 &&
                   本核->公平队.超额.项[0]->虚时 <= 本核->公平队.虚拟钟) {
                任务控制块 *任务 = 公平堆弹出(&本核->公平队.超额);
                任务->公平截止 = 公平截止(任务, 核号);
                if (!虚轮插入(&本核->三色轮, 任务, 本核->公平队.虚拟钟,
                                本核->三色粒度[三色蓝], +1)) {
                    公平堆压入(&本核->公平队.超额, 任务, 公平位超额);
                    break;
                }
            }
            continue;
        }
        if (组预算可支(选中任务)) break;
        if (取自三色轮) 任务释放(选中任务);
        if (!公平堆压入(&本核->公平队.预算, 选中任务, 公平位预算)) {
            if (取自三色轮) 任务引用(选中任务);
            break;
        }
        选中任务 = NULL;
    }
    if (选中任务) {
        选中任务->虚滞后 = 公平滞后(本核, 选中任务);
        组耗预算(选中任务);
        公平账减(本核, 选中任务);
    }
    自旋释放(&本核->公平队.锁);
    if (!选中任务) return NULL;
    atomic_store_explicit(&选中任务->入队核, -1, memory_order_release);
    负载减(本核, 选中任务);
    if (!取自三色轮) 任务引用(选中任务);
    return 选中任务;
}

static void 预算耗尽排空(uint32_t 核号) {
    if (!核号有效(核号)) return;
    每核状态 *核 = &全局调度器.核表[核号];
    自旋获取(&核->公平队.锁);
    while (核->公平队.预算.数量 > 0) {
        任务控制块 *任务 = 公平堆弹出(&核->公平队.预算);
        bool 成功;
        if (全局调度器.用三色 && 任务->策略 == 调度_公平) {
            任务->公平截止 = 公平截止(任务, 核号);
            任务->虚滞后 = 公平滞后(核, 任务);
            成功 = 公平可运行(核, 任务)
               ? 虚轮插入(&核->三色轮, 任务, 核->公平队.虚拟钟,
                            核->三色粒度[三色蓝], +1)
               : 公平堆压入(&核->公平队.超额, 任务, 公平位超额);
            if (成功 && 任务->在盘) 任务->公平归属 = 公平位无;
        } else {
            成功 = 公平堆压入(&核->公平队.就绪, 任务, 公平位就绪);
        }
        if (!成功) {
            公平堆压入(&核->公平队.预算, 任务, 公平位预算);
            break;
        }
    }
    自旋释放(&核->公平队.锁);
}

typedef struct {
    uint32_t 就绪数, 超额数, 预算数;
    uint32_t 几何数;
    排序键 顶就绪, 顶超额, 顶预算;
} 公平剖视;

static inline 排序键 公平堆顶键(const 公平堆 *堆) {
    排序键 顶键 = { 2u, UINT64_MAX };
    if (堆->数量 > 0) {
        顶键.截止 = 公平键(堆->项[0]);
        if (顶键.截止 == 0) 顶键.截止 = UINT64_MAX;
    }
    return 顶键;
}
static 公平剖视 公平视图(const 每核状态 *核) {
    公平剖视 剖视;
    剖视.就绪数 = 核->公平队.就绪.数量;
    剖视.超额数 = 核->公平队.超额.数量;
    剖视.预算数 = 核->公平队.预算.数量;
    剖视.几何数 = 0;
    if (全局调度器.用三色) {
        剖视.几何数 = 核->三色轮.计数;
    } else if (全局调度器.用表盘) {
        const 表盘集 *盘集 = &核->表盘[调度_公平];
        for (uint32_t 圆下标 = 0; 圆下标 < 盘集->圆数; 圆下标++) 剖视.几何数 += 盘集->表盘[圆下标].计数;
    }
    剖视.顶就绪 = 公平堆顶键(&核->公平队.就绪);
    剖视.顶超额 = 公平堆顶键(&核->公平队.超额);
    剖视.顶预算 = 公平堆顶键(&核->公平队.预算);
    return 剖视;
}
static 任务控制块 *摘公平(uint32_t 核号) {
    每核状态 *核 = &全局调度器.核表[核号];
    公平剖视 剖视 = 公平视图(核);
    if ((剖视.就绪数    && 公平键(核->公平队.就绪.项[0]) == 0) ||
        (剖视.超额数 && 公平键(核->公平队.超额.项[0]) == 0) ||
        (剖视.预算数   && 公平键(核->公平队.预算.项[0]) == 0))
        不变量违规();
    任务控制块 *选中;
    if (全局调度器.用三色) {
        选中 = 三色公平出队(核号);
    } else if (全局调度器.用表盘) {
        选中 = 表盘摘取(&核->表盘[调度_公平]);
        if (选中) 负载减(核, 选中);
    } else {
        选中 = 公平出队(核号);
    }
    if (选中 && 取键(选中).类 != 2u)
        不变量违规();
    return 选中;
}
#ifdef USERLAND_TEST
void 调度_测_公平视图(uint32_t 核号, uint32_t 计数[4], uint64_t 截止量[3]) {
    if (核号 >= 全局调度器.核数) { if (计数) 计数[0] = 计数[1] = 计数[2] = 计数[3] = 0; return; }
    公平剖视 剖视 = 公平视图(&全局调度器.核表[核号]);
    if (计数)  { 计数[0] = 剖视.就绪数; 计数[1] = 剖视.超额数; 计数[2] = 剖视.预算数; 计数[3] = 剖视.几何数; }
    if (截止量) { 截止量[0] = 剖视.顶就绪.截止; 截止量[1] = 剖视.顶超额.截止; 截止量[2] = 剖视.顶预算.截止; }
}
#endif

/* ==================== 16 统一入队与移除 ==================== */

static uint32_t 入队溢出数;

static void 任务入队_原(任务控制块 *任务, uint32_t 目标核号) {
    if (全局调度器.用三色) {
        目标核号 = 钳核号(目标核号);
        每核状态 *目标核状态 = &全局调度器.核表[目标核号];
        调制演化(任务, 目标核状态);
        uint64_t 此刻 = 取当前微秒();
        自旋获取(&目标核状态->公平队.锁);
        if (任务->策略 == 调度_公平 && 任务->所在容器 != 容器_无) {
            /* 【无蒸发保证】`所在容器` 是影子字段。它若变脏
               （任务其实已不在容器里，字段却没清），原先这里直接 return —
               于是这个任务此后【永远入不了队】：状态还写着"就绪"，却不在任何
               容器、就绪数也不计，而自检同样看不出来。实测 40 个睡眠者的场景里
               38 个任务正是这样消失的（全部"就绪"，三色环与三个公平堆全空）。
               这里做一次代价很小的复核：真在某容器里（盘上/公平堆里/就绪链上）
               才按重复入队丢弃；否则判影子脏、计数、修正后继续入队。 */
            int 真在容器 = 任务->在盘 || 任务->公平归属 != 公平位无 || 任务->就绪链 != NULL;
            if (真在容器) { 自旋释放(&目标核状态->公平队.锁); return; }
            不变量违规();
            任务->所在容器 = 容器_无;
        }
        uint64_t 钟; uint32_t 粒度;
        if (任务->策略 == 调度_公平) {
            钟 = 目标核状态->公平队.虚拟钟; 粒度 = 目标核状态->三色粒度[三色蓝];
        } else {
            钟 = 此刻;
            粒度 = 目标核状态->三色粒度[任务->策略 == 调度_硬实时 ? 三色红 : 三色绿];
        }
        bool 入队成功;
        if (任务->策略 == 调度_公平) {
            任务->权重 = 公平权重(任务->基础片长);
            /* 【唤醒信用封顶只用于真唤醒】公平放置 会把虚时抬到
               "时基 − 额度"，额度正比于请求片长。若每次让出重排都做这件事，
               请求短片长的任务额度小、被抬得更靠近时基，反而显得"领先"而
               更少被选中（实测：请求 10 拍跑 65 次，请求 50 拍跑 235 次，
               方向与 EEVDF 相反）。因此只在"从睡眠醒来"时封顶；让出重排
               沿用原虚时，让小的请求片长通过更早的虚拟截止自然获得更高频次。 */
            if (任务->唤醒需放置) {
                公平放置(任务, 目标核状态, 目标核号);
                任务->唤醒需放置 = 0;
            }
            任务->公平截止 = 公平截止(任务, 目标核号);
            任务->虚滞后 = 公平滞后(目标核状态, 任务);
            bool 可投 = 公平可运行(目标核状态, 任务);
            入队成功 = 可投 ? 虚轮插入(&目标核状态->三色轮, 任务, 钟, 粒度, +1)
                            : 公平堆压入(&目标核状态->公平队.超额, 任务, 公平位超额);
            if (入队成功) 公平账增(目标核状态, 任务);
        } else {
            入队成功 = 虚轮插入(&目标核状态->三色轮, 任务, 钟, 粒度, +1);
        }
        if (入队成功) 饥饿标记(&目标核状态->三色轮, 任务, 此刻);
        if (入队成功) {
            自旋释放(&目标核状态->公平队.锁);
            任务->入队微秒 = 此刻;
            atomic_store_explicit(&任务->入队核, (int)目标核号, memory_order_release);
            负载增(目标核状态, 任务);
            return;
        }
        自旋释放(&目标核状态->公平队.锁);
        if (任务->所在容器 != 容器_无) return;
    }
    if (全局调度器.用表盘) {
        目标核号 = 钳核号(目标核号);
        每核状态 *目标核 = &全局调度器.核表[目标核号];
        调制演化(任务, 目标核);
        if (表盘插入(&目标核->表盘[任务->策略], 任务)) {
            任务->入队微秒 = 取当前微秒();
            atomic_store_explicit(&任务->入队核, (int)目标核号, memory_order_release);
            负载增(目标核, 任务);
            if (全局调度器.用截止 && 任务->策略 != 调度_公平
                && 任务->截止点.截止 > 0) 截止队入队(任务, 目标核号);
            return;
        }
        if (任务->所在容器 != 容器_无) return;
    }
    if (任务->策略 == 调度_公平) {
        if (公平入队(任务, 目标核号)) {
            任务->入队微秒 = 取当前微秒();
        } else {
            目标核号 = 钳核号(目标核号);
            入队溢出数++;
            就绪入队(任务, 目标核号);
        }
    } else {
#if 实时仅EDF
        if (!截止队就绪入(任务, 目标核号))
            就绪入队(任务, 目标核号);
#else
        就绪入队(任务, 目标核号);
        if (全局调度器.用截止 && !全局调度器.用三色 && 任务->截止点.截止 > 0)
            截止队入队(任务, 目标核号);
#endif
    }
}
/* ==================== 入队契约（无蒸发保证·根治） ====================
   为什么必须包一层：`任务入队_原` 的签名是 void，内部有多条【静默放弃】的
   早退路径（重复入队、插入失败、影子字段不一致……）。调用方（源让位、
   切回结算、调度_唤醒、调度_建任务）都已经把任务状态改成"就绪"，却无从
   知道任务到底有没有进容器。于是最坏组合可以稳定出现：

       状态 = 就绪（调用方改的）
       容器 = 无  （入队静默放弃）
       就绪数 = 0（入队失败自然没加）

   这时任务既不会被选中、也不会被任何遍历发现，自检同样看不出来 ——
   实测 40 个睡眠者的场景里 38 个任务就是这样消失的（全部"就绪"、三个公平堆
   与三色环全空、唤醒堆为空），内核侧表现为"任务醒了再也不运行"。

   根治办法不是逐个去补那些分支（它们各有各的语义，不能一律改成入队），
   而是把【契约】钉在唯一出口上：入队返回时，任务必须在某个容器里。
   兜底容器选多档 FIFO（就绪入队）——它对任何档位都放得下，是最稳的落点。
   ==================================================================== */
static uint64_t 入队兜底数;
static uint64_t 入队拒绝数;
uint64_t 调度_入队兜底数(void) { return 入队兜底数; }
uint64_t 调度_入队拒绝数(void) { return 入队拒绝数; }

/* 任务是否确实在某个可调度容器里。
   刻意【不看】状态字段：状态由调用方写，正是"就绪但无容器"的来源。 */
static inline bool 在容器内(const 任务控制块 *任务) {
    if (!任务) return false;
    if (任务->在盘) return true;                             /* 三色轮 / 表盘槽链 */
    if (任务->公平归属 != 公平位无) return true;             /* 公平堆：就绪 / 超额 / 预算 */
    if (任务->所在容器 == 容器_就绪队) return true;          /* 多档 FIFO（单元素时链为空） */
    if (任务->就绪链 || 任务->就绪前) return true;
    if (任务->在唤醒堆) return true;                          /* 睡眠唤醒堆 */
    return false;
}

/* 统一入队：返回时任务必须在某个容器里 */
static bool 任务入队(任务控制块 *任务, uint32_t 目标核号) {
    {
        extern _Atomic uint32_t 入队_按核[8];
        if (目标核号 < 8) atomic_fetch_add_explicit(&入队_按核[目标核号], 1, memory_order_relaxed);
    }
    if (!任务) return false;
    /* 【状态不变量】只有"就绪/运行(在途)"的任务可以进入可调度
       容器。睡眠/阻塞/已删的任务一旦被入队，就会以错误状态卡在容器里：
       三手摘取每轮先摘到它、派发 CAS 失败，同槽的就绪任务被一起饿死。
       实测：互斥量阻塞的 B 留在三色轮里，导致就绪的 A 120 轮没被调度、
       互斥调用方表现为"永久卡死"。 */
    {
        int 状态值 = atomic_load_explicit(&任务->状态, memory_order_acquire);
        if (状态值 != 任务就绪 && 状态值 != 任务运行) {
            入队拒绝数++;
            不变量违规();
            return 在容器内(任务);
        }
    }
    任务入队_原(任务, 目标核号);
    if (!在容器内(任务)) {
        入队兜底数++;
        不变量违规();
        就绪入队(任务, 钳核号(目标核号));
    }
    return 在容器内(任务);
}

static void 从核摘除(任务控制块 *任务, uint32_t 核号) {
    if (!任务 || 核号 >= 全局调度器.核数) return;
    每核状态 *本核 = &全局调度器.核表[核号];
    if (!全局调度器.用三色 && !全局调度器.用表盘 && 任务->策略 != 调度_公平)
        就绪移除或记账(任务, 核号);
    else
        就绪移除(任务, 核号);
    截止队移除(任务, 核号);
    公平移除(任务, 核号);
    if (全局调度器.用三色) {
        自旋获取(&本核->公平队.锁);
        (void)虚轮移除(&本核->三色轮, 任务);
        自旋释放(&本核->公平队.锁);
    }
    if (全局调度器.用表盘 && 任务->所在容器 == 容器_表盘) {
        自旋获取(&本核->公平队.锁);
        (void)表盘移除(&本核->表盘[任务->策略], 任务);
        自旋释放(&本核->公平队.锁);
    }
    atomic_store_explicit(&任务->入队核, -1, memory_order_release);
    任务->所在容器 = 容器_无;
    任务->就绪链 = 任务->就绪前 = NULL;
}

static void 任务移除(任务控制块 *任务, uint32_t 核号) {
    int 队核 = atomic_load_explicit(&任务->入队核, memory_order_acquire);
    uint32_t 所在核 = (队核 >= 0 && (uint32_t)队核 < 全局调度器.核数) ? (uint32_t)队核 : 核号;
    if (所在核 >= 全局调度器.核数) return;
    /* 【按容器精确摘除】原先对"就绪队或截止队"同时调两个移除器。
       对截止队里的任务（典型：软实时），就绪移除 会因"入队级越界"记一次违规
       并把 入队核 清成 -1，随后 截止队移除 已找不到它 —— 任务从两个容器里
       都消失，同时还挂在某个链上。测试台 10 秒内即可复现（软实时周期睡眠
       任务 + 公平任务，公平任务停在 998/2000）。
       一个任务只可能在一个容器里，按容器分派即可。 */
    if (任务->所在容器 == 容器_就绪队 || 任务->所在容器 == 容器_截止队) {
        就绪移除或记账(任务, 所在核);
        截止队移除(任务, 所在核);
        return;
    }
    if (任务->所在容器 == 容器_三色轮 || 任务->所在容器 == 容器_表盘) {
        每核状态 *本核 = &全局调度器.核表[所在核];
        if (全局调度器.用表盘) {
            自旋获取(&本核->公平队.锁);
            if (表盘移除(&本核->表盘[任务->策略], 任务)) {
                负载减(本核, 任务);
                atomic_store_explicit(&任务->入队核, -1, memory_order_release);
            }
            自旋释放(&本核->公平队.锁);
        } else if (全局调度器.用三色) {
            自旋获取(&本核->公平队.锁);
            if (虚轮移除(&本核->三色轮, 任务)) {
                负载减(本核, 任务);
                atomic_store_explicit(&任务->入队核, -1, memory_order_release);
                if (任务->策略 == 调度_公平) 公平账减(本核, 任务);
            }
            自旋释放(&本核->公平队.锁);
        } else {
            就绪移除或记账(任务, 所在核);
            任务->在盘 = 0;
        }
        截止队移除(任务, 所在核);
        return;
    }
    if (任务->策略 == 调度_公平) {
        if (!公平移除(任务, 所在核) && !就绪移除(任务, 所在核)) {
            /* 三堆与就绪队都没有：清残留入队核，避免影子状态把后续入队挡掉 */
            atomic_store_explicit(&任务->入队核, -1, memory_order_release);
            任务->所在容器 = 容器_无;
        }
    } else {
        就绪移除或记账(任务, 所在核);
        截止队移除(任务, 所在核);
    }
}
static inline void 虚时累计于(任务控制块 *任务, uint32_t 核号, uint64_t 此刻) {
    if (!任务 || 任务->开跑微秒 == 0) return;
    uint64_t 时长 = (此刻 > 任务->开跑微秒) ? (此刻 - 任务->开跑微秒) : 0;
    uint32_t 权重值 = 任务->权重 ? 任务->权重 : 1024u;
    if (任务->策略 == 调度_公平) {
        虚时结算于(任务, 此刻);
    } else {
        任务->虚时 += 时长 * 1024ull / (uint64_t)权重值;
        任务->结算水印 = 此刻;
    }
    /* 【组层级】成员跑完一段后，把组虚时推进到该成员的虚时，
       使同组其他成员与组本身保持同一进度基准。 */
    if (任务->调度组号 > 0 && 任务->调度组号 <= 调度组上限) {
        调度组 *组 = &全局调度器.调度组表[任务->调度组号 - 1];
        /* 【组层级·按累计服务量推进】组虚时与任务虚时同一套公式：
           组里跑过的每一段都记到组头上。两个任务的组因此比单任务的组
           前进快一倍，其成员的有效截止被推后，组间自然回到均分。
           （原先取成员虚时最大值，两组推进速度相同，组间公平被抹平，
             实测组1 只拿到 34.5%。） */
        组->组虚时 += 时长 * 1024ull / (uint64_t)权重值;
    }
    if (任务->策略 != 调度_公平 && 任务->截止点.执行时 > 0) {
        任务->本作业执行 += 时长;
        if (!任务->超时标 && 任务->本作业执行 > 任务->截止点.执行时)
            任务->超时标 = 1;
    }
    if (任务->策略 == 调度_公平 && 任务->任务号 < 0x80000000U && 核号 < 全局调度器.核数) {
        每核状态 *本核 = &全局调度器.核表[核号];
        自旋获取(&本核->公平队.锁);
        虚钟同步于(本核, 权重值, 此刻);
        任务->虚滞后 = 公平滞后(本核, 任务);
        自旋释放(&本核->公平队.锁);
    }
    任务->开跑微秒 = 0;
}

static inline void 虚时累计(任务控制块 *任务, uint32_t 核号) {
    虚时累计于(任务, 核号, 取当前微秒());
}
static inline void 唤醒抢占(任务控制块 *被醒, uint32_t 目标);
/* 【睡眠/唤醒统计】定位"睡下不醒"用：
   插入成功/失败、唤醒弹出/丢弃(快照不匹配)/成功 各计一次。 */
static _Atomic uint32_t 睡眠_插入数, 睡眠_插入失败数;
static _Atomic uint32_t 唤醒_弹出数, 唤醒_丢弃数, 唤醒_成功数, 唤醒_CAS失败数;
void 调度_睡眠统计(uint32_t *插, uint32_t *插败,
                    uint32_t *弹, uint32_t *丢, uint32_t *成, uint32_t *cas败)
{
    if (插)   *插   = atomic_load_explicit(&睡眠_插入数, memory_order_relaxed);
    if (插败) *插败 = atomic_load_explicit(&睡眠_插入失败数, memory_order_relaxed);
    if (弹)   *弹   = atomic_load_explicit(&唤醒_弹出数, memory_order_relaxed);
    if (丢)   *丢   = atomic_load_explicit(&唤醒_丢弃数, memory_order_relaxed);
    if (成)   *成   = atomic_load_explicit(&唤醒_成功数, memory_order_relaxed);
    if (cas败) *cas败 = atomic_load_explicit(&唤醒_CAS失败数, memory_order_relaxed);
}

/* 【中断态审计】唤醒路径上的每个关键函数都做"进入保存 IF、
   退出恢复 IF"的守卫。目的有两个：
     1) 找出"带锁切换"：若某函数退出时 IF 与进入时不一致，记一次泄漏；
     2) 直接补偿：即使内部某处漏了 自旋释放/st'，退出时也会恢复中断，
        避免 CPU 停死在 IF=0 的自旋里（实测症状：唤醒后时钟中断消失）。 */
static _Atomic uint32_t 审计_唤醒泄漏, 审计_入队泄漏, 审计_进入时已关;
void 调度_中断态审计(uint32_t *唤醒泄漏, uint32_t *入队泄漏, uint32_t *进入已关)
{
    if (唤醒泄漏) *唤醒泄漏 = atomic_load_explicit(&审计_唤醒泄漏, memory_order_relaxed);
    if (入队泄漏) *入队泄漏 = atomic_load_explicit(&审计_入队泄漏, memory_order_relaxed);
    if (进入已关) *进入已关 = atomic_load_explicit(&审计_进入时已关, memory_order_relaxed);
}

static void 检查到期唤醒(uint32_t 核号) {
    中断态型 审计_进入态 = 平台_取中断();
    if (!(审计_进入态 & 0x200u))
        atomic_fetch_add_explicit(&审计_进入时已关, 1, memory_order_relaxed);
    每核状态 *本核 = &全局调度器.核表[核号];
    if (本核->唤醒堆.总计数 == 0) { 平台_复中断(审计_进入态); return; }
    uint64_t 此刻 = 取当前微秒();
    while (本核->唤醒堆.总计数 > 0) {
        uint64_t 堆顶时刻 = 唤醒堆窥时(&本核->唤醒堆);
        if (堆顶时刻 > 此刻) break;
        uint64_t 快照时刻 = 0;
        任务控制块 *堆顶任务 = 唤醒堆弹出(&本核->唤醒堆, &快照时刻);
        if (!堆顶任务) break;
        atomic_fetch_add_explicit(&唤醒_弹出数, 1, memory_order_relaxed);
        堆顶任务->在唤醒堆 = false;
        if (快照时刻 != 堆顶任务->醒时) {
            atomic_fetch_add_explicit(&唤醒_丢弃数, 1, memory_order_relaxed);
            任务释放(堆顶任务); continue;
        }
        if (状态交换(堆顶任务, 任务睡眠, 任务就绪)) {
            堆顶任务->唤醒需放置 = 1;
            uint32_t 目标核 = 唤醒目标核(堆顶任务, true);
            唤醒提权(堆顶任务, 此刻 - 堆顶任务->醒时);
            if ((全局调度器.用截止 || 全局调度器.用三色) && 堆顶任务->策略 != 调度_公平
                && 堆顶任务->截止点.周期 > 0) {
                堆顶任务->截止点.截止 = 取当前微秒() + 堆顶任务->截止点.周期;
                堆顶任务->本作业执行 = 0;
                堆顶任务->超时标 = 0;
            }
            任务入队(堆顶任务, 目标核);
            atomic_fetch_add_explicit(&唤醒_成功数, 1, memory_order_relaxed);
            if (目标核 != 核号) {
                唤醒抢占(堆顶任务, 目标核);
            } else {
                /* 【唤醒即催派】被唤醒的任务落在本核：给本核发一次
                   自我 IPI，让时钟的抢占点立刻走一遍派发。实测"唤醒成功但
                   任务不再运行"，说明主线此刻没有继续调用 调度_运行；这条
                   IPI 不依赖主线，能从定时器路径把任务真正跑起来。 */
                extern void 平台_发核间(uint32_t 目标核);
                平台_发核间(核号);
            }
        } else {
            atomic_fetch_add_explicit(&唤醒_CAS失败数, 1, memory_order_relaxed);
        }
        任务释放(堆顶任务);
    }
    /* 退出守卫：恢复进入时的中断态；若不一致记一次泄漏。 */
    {
        中断态型 审计_退出态 = 平台_取中断();
        if ((审计_退出态 & 0x200u) != (审计_进入态 & 0x200u))
            atomic_fetch_add_explicit(&审计_唤醒泄漏, 1, memory_order_relaxed);
        平台_复中断(审计_进入态);
    }
}

/* 【只唤醒不调度】检查到期唤醒 原先只在 调度_运行 里被调用。
   而内核在"应用走同步宿主"时会跳过 tick 里的 sched_run（那道闸门是必要的：
   从同步宿主切走就回不来），于是睡到期的任务永远等不到唤醒。
   把"唤醒扫描"单独导出：它只把到期任务放回就绪集合，不做任何切换，
   因此可以在中断里无条件调用。 */
void 调度_检查到期唤醒(void)
{
    uint32_t 核号 = 平台_当前核();
    if (!核号有效(核号)) return;
    检查到期唤醒(核号);
}

/* 【全核唤醒扫描】唤醒堆是每核独立的：任务在哪个核上睡下，就只有那个核的
   扫描能把它放回就绪集合。内核的 tick 只在 BSP 上跑这段逻辑时，睡在 AP 上
   的模块任务就永远醒不来（实测：巡检任务跨核睡眠后只执行一次）。
   这里把所有核的到期任务都扫一遍；入队目标由 任务入队/唤醒目标核 决定。 */
/* 【任务快照】只读查询：状态/唤醒堆/醒时/容器/入队级。
   排查"睡下不醒"必须能看到任务停在哪一步。 */
int 调度_任务快照(uint32_t 任务号, uint32_t *状态, uint32_t *在堆,
                  uint64_t *醒时, uint32_t *容器, int *入队级)
{
    哈希结果 查询 = 哈希查找(任务号);
    if (!查询.任务) return -1;
    任务控制块 *任务 = 查询.任务;
    if (状态) *状态 = (uint32_t)atomic_load_explicit(&任务->状态, memory_order_acquire);
    if (在堆) *在堆 = 任务->在唤醒堆 ? 1u : 0u;
    if (醒时) *醒时 = 任务->醒时;
    if (容器) *容器 = (uint32_t)任务->所在容器;
    if (入队级) *入队级 = 任务->入队级;
    任务释放(任务);
    return 0;
}

void 调度_检查到期唤醒_全部(void)
{
    for (uint32_t 核 = 0; 核 < 全局调度器.核数; 核++)
        检查到期唤醒(核);
}

/* ==================== 17 空闲省电、生命周期与上下文切换 ==================== */

static void 无拍省电进(uint32_t 核号) {
    if (!全局调度器.用省电) return;
    每核状态 *本核 = &全局调度器.核表[核号];
    uint64_t 最早醒 = 唤醒堆窥时(&本核->唤醒堆);
    uint64_t 此刻 = 取当前微秒();
    if (最早醒 == UINT64_MAX || 最早醒 <= 此刻 || 最早醒 - 此刻 < 100) return;
    本核->省电中 = true;
    平台_省电睡(最早醒);
}
static void 无拍省电出(uint32_t 核号) {
    每核状态 *本核 = &全局调度器.核表[核号];
    if (本核->省电中) {
        本核->省电中 = false;
        平台_省电醒();
    }
}
static inline void 置当前空闲(每核状态 *本核) {
    本核->当前 = atomic_load_explicit(&本核->空闲任务, memory_order_acquire);
}
static void 空闲任务入口(void *参数) {
    (void)参数;
#ifdef USERLAND_TEST
    return;
#else
    while (1) {
        uint32_t 当前核号 = 平台_当前核();
        无拍省电进(当前核号);
#if defined(ARCH_X86_64)
        __asm__ volatile("hlt");
#elif defined(ARCH_ARM64) || defined(ARCH_ARM32)
        __asm__ volatile("wfi");
#endif
    }
#endif
}

static void 延迟释放冲刷(uint32_t 核号) {
    每核状态 *本核 = &全局调度器.核表[核号];
    中断态型 中断态 = 平台_取中断();
    延迟释放节点 *首节点 = 本核->延迟释放链;
    本核->延迟释放链 = NULL;
    while (首节点) {
        延迟释放节点 *下一节点 = 首节点->后继;
        if (本核->当前 == 首节点->指针) 置当前空闲(本核);
        任务控制块 *任务 = (任务控制块 *)首节点->指针;
#ifdef USERLAND_TEST
        if (任务 && 任务->栈内存) 调度释放(任务->栈内存);
#else
        if (任务 && 任务->任务栈) 调度释放(任务->任务栈);
#endif
        调度释放(任务);
        调度释放(首节点);
        首节点 = 下一节点;
    }
    平台_复中断(中断态);
}
static void 任务引用(任务控制块 *任务) {
    if (任务) {
        int 新值 = atomic_fetch_add_explicit(&任务->引用数, 1, memory_order_relaxed) + 1;
    }
}
#if !defined(USERLAND_TEST) && defined(ARCH_X86_64)
static void 栈守卫报告(任务控制块 *任务);
#endif
static void 任务销毁(任务控制块 *任务) {
#if !defined(USERLAND_TEST) && defined(ARCH_X86_64)
    栈守卫报告(任务);
#endif
    任务移除(任务, 0);
    uint32_t 当前核号 = 平台_当前核();
    if (!核号有效(当前核号)) {
#ifdef USERLAND_TEST
        if (任务->栈内存) 调度释放(任务->栈内存);
#else
        if (任务->任务栈) { 调度释放(任务->任务栈); 任务->任务栈 = NULL; }
#endif
        调度释放(任务);
        return;
    }
    每核状态 *当前核状态 = &全局调度器.核表[当前核号];
    if (当前核状态->当前 == 任务) 置当前空闲(当前核状态);
    if (当前核状态->调度深度 > 0) {
        中断态型 中断态 = 平台_取中断();
        延迟释放节点 *新节点 = (延迟释放节点 *)调度分配(sizeof(延迟释放节点));
        if (新节点) { 新节点->指针 = 任务; 新节点->后继 = 当前核状态->延迟释放链;
                    当前核状态->延迟释放链 = 新节点; 平台_复中断(中断态); return; }
        平台_复中断(中断态);
    }
#ifdef USERLAND_TEST
    if (任务->栈内存) 调度释放(任务->栈内存);
#else
    if (任务->任务栈) { 调度释放(任务->任务栈); 任务->任务栈 = NULL; }
#endif
    调度释放(任务);
}
#if !defined(USERLAND_TEST) && defined(ARCH_X86_64)
static void 串口输出(const char *文本);
#endif
static void 任务释放(任务控制块 *任务) {
    if (!任务) return;
    int 原引用数 = atomic_fetch_sub_explicit(&任务->引用数, 1, memory_order_acq_rel);
    if (原引用数 <= 0) {
#if !defined(USERLAND_TEST) && defined(ARCH_X86_64)
        char 消息缓冲[128];
        snprintf(消息缓冲, sizeof(消息缓冲), "\n[SCHED-损坏] 任务释放 引用下溢 任务号=%u 引用数=%d\n",
                 (unsigned)任务->任务号, 原引用数 - 1);
        串口输出(消息缓冲);
#else
        printf("[SCHED-损坏] 任务释放 引用下溢 任务号=%u 引用数=%d\n",
               (unsigned)任务->任务号, 原引用数 - 1);
#endif
        return;
    }
    if (原引用数 == 1) 任务销毁(任务);
}
调度结果 调度_删任务(uint32_t 任务号);
static 任务控制块* 确保空闲任务(uint32_t 核号) {
    每核状态 *本核 = &全局调度器.核表[核号];
    任务控制块 *已有空闲 = atomic_load_explicit(&本核->空闲任务, memory_order_acquire);
    if (已有空闲) return 已有空闲;
    uint32_t 空闲任务号 = 0x80000000U + (uint32_t)核号;
    任务控制块 *任务 = 调度分配(sizeof(任务控制块));
    if (!任务) return NULL;
    调度清零(任务, sizeof(任务控制块));
    任务->能力位 = 平台_默认能力();
    任务->任务号 = 空闲任务号; 任务->组号 = 空闲任务号; 任务->静态级 = 全局调度器.档位数 - 1; 任务->调制级 = 全局调度器.档位数 - 1;
    任务->入口 = 空闲任务入口; 任务->入口参数 = NULL;
    任务->基础片长 = 最小片长;
    任务->片长 = 任务->基础片长;
    任务->核亲和 = 核号;
    任务->运行核 = 0xFFFFFFFF; 归属初始化(任务, 核号);
    任务->入队级 = -1;
    atomic_init(&任务->入队核, -1);
    atomic_init(&任务->引用数, 1);
    任务->相位环.头 = (uint64_t)(空闲任务号 % 65536) * 黄金角Q15;
    任务->相位环.尾 = 任务->相位环.头;
    任务->相位步长 = Q15转换(0.1f);
    uint32_t 哈希下标 = 每核哈希号(空闲任务号, 全局调度器.哈希桶数);
    自旋获取(&本核->哈希表[哈希下标].锁);
    任务->桶链 = 本核->哈希表[哈希下标].头;
    本核->哈希表[哈希下标].头 = 任务;
    自旋释放(&本核->哈希表[哈希下标].锁);
    atomic_store(&任务->状态, 任务就绪);
    atomic_store_explicit(&本核->空闲任务, 任务, memory_order_release);
    return 任务;
}
#ifndef 裸机栈容量
#define 裸机栈容量 32768u
#endif
#if !defined(USERLAND_TEST) && defined(ARCH_X86_64)
static void 裸跳板(void);
#define 保存浮点字节 512
#define 栈指针槽位       496
static __attribute__((naked, used)) void 架构上下文切换(void **源栈针 __attribute__((unused)), void *至栈针 __attribute__((unused))) {
    __asm__ __volatile__(
        "pushq %rbp\n\t"
        "pushq %rbx\n\t"
        "pushq %r12\n\t"
        "pushq %r13\n\t"
        "pushq %r14\n\t"
        "pushq %r15\n\t"
        "movq %rsp, %rax\n\t"
        "andq $-16, %rsp\n\t"
        "subq $512, %rsp\n\t"
        "movq %rsp, %r8\n\t"
        "fxsave64 (%r8)\n\t"
        "movq %rdi, 480(%r8)\n\t"
        "movq %rax, 496(%r8)\n\t"
        "movq 480(%r8), %r10\n\t"
        "movq %r8, (%r10)\n\t"
        "movq %rsi, %rsp\n\t"
        "movq 496(%rsp), %r9\n\t"
        "fxrstor64 (%rsp)\n\t"
        "movq %r9, %rsp\n\t"
        "popq %r15\n\t"
        "popq %r14\n\t"
        "popq %r13\n\t"
        "popq %r12\n\t"
        "popq %rbx\n\t"
        "popq %rbp\n\t"
        "ret\n\t");
}
static void *裸任务初始帧(uint8_t *栈) {
    for (uint32_t 字节下标 = 0; 字节下标 < 裸机栈容量; 字节下标++) 栈[字节下标] = 0xCC;
    uintptr_t 堆顶 = (uintptr_t)栈 + 裸机栈容量;
    uintptr_t 顶对齐 = 堆顶 & ~(uintptr_t)15;
    uintptr_t 基础  = 顶对齐 - 576;
    uint64_t *栈基 = (uint64_t *)基础;
    for (int 槽下标 = 0; 槽下标 < 72; 槽下标++) 栈基[槽下标] = 0;

    ((uint16_t *)栈基)[0] = 0x037F;
    *((uint32_t *)((uint8_t *)栈基 + 24)) = 0x1F80;

    栈基[62] = 基础 + 512;
    栈基[64] = 0; 栈基[65] = 0; 栈基[66] = 0;
    栈基[67] = 0; 栈基[68] = 0; 栈基[69] = 0;
    栈基[70] = (uint64_t)裸跳板;
    栈基[71] = 0;
    return (void *)基础;
}
static inline unsigned char 串口读入(unsigned short 端口) {
    unsigned char 字节值;
    __asm__ __volatile__("inb %1, %0" : "=a"(字节值) : "Nd"(端口));
    return 字节值;
}
static inline void 串口写出(unsigned short 端口, unsigned char 字节值) {
    __asm__ __volatile__("outb %0, %1" :: "a"(字节值), "Nd"(端口));
}
static void 串口输出(const char *文本) {
    while (*文本) {
        unsigned 自旋 = 0;
        while (!(串口读入(0x3FD) & 0x20) && ++自旋 < 200000u) { }
        串口写出(0x3F8, (unsigned char)*文本);
        文本++;
    }
}
static int 栈溢出已报;
static void 栈守卫报告(任务控制块 *任务) {
    const uint8_t *栈底 = (const uint8_t *)任务->任务栈;
    if (!栈底) return;
    uint32_t 探测位置 = 裸机栈容量 - 640;
    if (栈底[探测位置] != 0xCC || 栈底[探测位置 + 1] != 0xCC) return;

    uint32_t 已用字节 = 裸机栈容量;
    for (uint32_t 字节下标 = 0; 字节下标 < 裸机栈容量; 字节下标++) {
        if (栈底[字节下标] != 0xCC) { 已用字节 = 裸机栈容量 - 字节下标; break; }
    }
    int 已溢出 = 0;
    for (int 字节下标 = 0; 字节下标 < 64; 字节下标++) if (栈底[字节下标] != 0xCC) { 已溢出 = 1; break; }

    char 消息缓冲[128];
    if (已溢出) {
        snprintf(消息缓冲, sizeof(消息缓冲),
                 "\n[STACK-OVERFLOW] 任务号=%u 栈底被写穿 用量=%u/%u\n",
                 (unsigned)任务->任务号, (unsigned)已用字节, (unsigned)裸机栈容量);
    } else if (已用字节 > (裸机栈容量 / 8u) * 7u) {
        snprintf(消息缓冲, sizeof(消息缓冲), "\n[STACK-HIGH] 任务号=%u 用量=%u/%u (>=87%%)\n",
                 (unsigned)任务->任务号, (unsigned)已用字节, (unsigned)裸机栈容量);
    } else {
        return;
    }
    串口输出(消息缓冲);
}
static void 裸跳板(void) {
    uint32_t 核号 = 平台_当前核();
    if (!核号有效(核号)) for (;;) { __asm__ __volatile__("cli; hlt"); }
    每核状态 *本核 = &全局调度器.核表[核号];
    任务控制块 *当前任务 = 本核->当前;
    if (当前任务 && 当前任务->入口) 当前任务->入口(当前任务->入口参数);
    if (当前任务) {
        void *调度栈针 = 当前任务->返还栈针 ? *(void **)当前任务->返还栈针 : NULL;
        if (调度栈针) 架构上下文切换(&当前任务->上下文栈针, 调度栈针);
    }
    for (;;) { __asm__ __volatile__("cli; hlt"); }
}
#endif
#ifdef USERLAND_TEST
static void 任务跳板(unsigned int 高, unsigned int 低) {
    uintptr_t 地址 = ((uintptr_t)高 << 32) | (uintptr_t)低;
    任务控制块 *任务 = (任务控制块 *)地址;
    if (任务 && 任务->入口) 任务->入口(任务->入口参数);
    uint32_t 核号 = 平台_当前核();
    if (核号 < 全局调度器.核数) {
        setcontext(&全局调度器.核表[核号].调度上下文);
    }
    while (1) ;
}
#endif
/* 源任务让位：结算虚时后置就绪并入队；在途者只标待返，避免重复入队 */
static void 源让位(任务控制块 *源任务, uint32_t 核号, uint64_t 今微秒) {
    if (!源任务) return;
    源任务->累计运行++;
    if (源任务->开跑微秒 && 今微秒 > 源任务->开跑微秒)
        源任务->累计运行微秒 += 今微秒 - 源任务->开跑微秒;
    虚时累计于(源任务, 核号, 今微秒);
    任务状态 状态值 = atomic_load(&源任务->状态);
    if (状态值 == 任务睡眠 || 状态值 == 任务阻塞) return;   /* 睡/阻塞本来就不在就绪集 */
    if (状态值 != 任务运行 && 状态值 != 任务让出) {
        /* 【无蒸发保证】原实现到此直接 return。可如果源任务的状态
           既不是运行/让出、也不是睡/阻塞（典型是被别处置成了"就绪"），它其实
           已经不在任何容器里了 —— 这一 return 就把它永久丢掉。
           实测 40 个睡眠者场景第 21 轮即出现：tid102 状态=就绪、四个容器全空，
           而派发口的兜底计数为 0（说明不是从派发口漏的，正是从这条早退漏的）。
           现在：只要不在容器里就放回，睡眠/阻塞才允许真的不管。 */
        if (!在容器内(源任务)) {
            入队兜底数++;
            /* 【误判修正】源任务状态是"就绪"时不算蒸发：
               这是"刚被唤醒、还没轮到运行就被当成切换源"的正常状态
               （实测：唤醒后 1 次运行 = 1 次违规，违规行正是本检查点）。
               蒸发指的是"状态异常且丢失容器"，就绪只是需要放回。
               仍放回，但不计违规——否则自检会天天报假警，真蒸发反而被淹没。 */
            bool 本就就绪 = (atomic_load(&源任务->状态) == 任务就绪);
            if (!本就就绪) 不变量违规();
            atomic_store(&源任务->状态, 任务就绪);
            任务入队(源任务, 核号);
        }
        return;
    }
#ifndef USERLAND_TEST
    if (源任务->待返中断) return;
    源任务->待返中断 = true;
#endif
    atomic_store(&源任务->状态, 任务就绪);
    任务入队(源任务, 核号);
}
/* 激活目标任务：定片长、清饥饿、重锚计时、记一拍 */
static void 激活至(任务控制块 *目标任务, 每核状态 *本核, uint32_t 核号, uint64_t 今微秒) {
    {
        /* 弱引用：独立测试台（USERLAND_TEST）没有模块总线，不能因此链不上。 */
        extern void 模块总线_设当前模块(uint16_t) __attribute__((weak));
        /* 空闲任务（任务号 >= 0x80000000）代表"内核主线/无任务"，身份必须归零，
           否则主线会继承上一个模块任务的身份（实测 0x200 导致自检调用被拒）。 */
        uint16_t 身份 = (目标任务 && 目标任务->任务号 < 0x80000000U) ? 目标任务->模块身份 : 0u;
        if (模块总线_设当前模块) 模块总线_设当前模块(身份);
    }
    /* 空闲复位身份：见上 */
    目标任务->运行核 = 核号;
    if (全局调度器.用表盘 && 目标任务->策略 != 调度_公平)
        目标任务->片长 = 表盘量子(目标任务->策略);
    else if (目标任务->片长已请求)
        /* 【片长请求】显式声明过片长的任务，激活时保持其请求值。
           否则每次激活都会被 片长计算() 覆盖，"请求低延迟"就形同虚设。 */
        目标任务->片长 = 目标任务->基础片长;
    else
        目标任务->片长 = 片长计算(目标任务, 核号);
    目标任务->饥饿起点 = 0;
    本核->当前 = 目标任务;
    目标任务->开跑微秒 = 今微秒;
    目标任务->结算水印 = 今微秒;
    目标任务->切换次数++;
    if (目标任务->入队微秒 && 今微秒 > 目标任务->入队微秒) {
        目标任务->累计等待微秒 += 今微秒 - 目标任务->入队微秒;
        目标任务->入队微秒 = 0;
    }
    目标任务->曾运行  = true;
    目标任务->旧入队核 = 0;
    目标任务->旧计龄窗 = 0;
    目标任务->旧计龄闩 = 0;
    目标任务->旧窗微秒 = 0;
    atomic_fetch_add_explicit(&本核->调度拍, 1, memory_order_relaxed);
    atomic_store_explicit(&本核->运行数, 1, memory_order_relaxed);
}
/* 栈底巡检：64B 哨兵被写穿即报一次 */
static void 栈底巡检(任务控制块 *目标任务) {
#ifdef USERLAND_TEST
    (void)目标任务;
#else
    if (栈溢出已报 || !目标任务->任务栈) return;
    /* 【内核 PANIC 修复】应用页表只保留内核高半区映射，低半区的
       内核堆地址在其 CR3 下【未映射】。任务释放 可能在应用页表生效期间执行
       （例如应用崩溃后的清理），此时去读 任务栈[0..63] 会直接 #GP，把一次
       应用故障升级成内核 PANIC（实测 RIP=任务释放内联的 cmpb $0xcc,0x7d80(%rdx)，
       rsp=0x12e900 属于低半区）。
       巡检只是诊断手段，绝不该让内核崩：只在内核高半区地址上做；低半区跳过。 */
    if ((uintptr_t)目标任务->任务栈 < 0xFFFF800000000000ULL) return;
    const uint8_t *栈底 = (const uint8_t *)目标任务->任务栈;
    for (int 字节下标 = 0; 字节下标 < 64; 字节下标++) {
        if (栈底[字节下标] != 0xCC) {
            栈溢出已报 = 1;
            串口输出("\n[STACK-OVERFLOW] 任务栈底 64B 被写穿（栈溢出），相邻内存可能已损坏\n");
            return;
        }
    }
#endif
}
/* 【无蒸发保证】"被摘出容器却没被接手"的目标任务回收计数。
   正常应恒为 0；非 0 说明曾经发生过"就绪任务被丢弃"（旧实现会永久丢任务）。 */
static uint64_t 蒸发回收数;
uint64_t 调度_蒸发回收数(void) { return 蒸发回收数; }

/* 切回结算：按目标态决定去向 */
static void 切回结算(任务控制块 *目标任务, 每核状态 *本核, uint32_t 核号) {
    (void)本核;
    任务状态 状态值 = atomic_load(&目标任务->状态);
    if (状态值 == 任务让出) {
        if (状态交换(目标任务, 任务让出, 任务就绪)) {
            uint32_t 目标核 = 解析目标核(目标任务);
            虚时累计(目标任务, 核号);
            /* 【运行计时】必须放在 虚时累计 之后：
               虚时累计于 依赖 开跑微秒 计算本次时长，先清零会让它直接返回
               （实测：清零放在前面时，任务虚时与组虚时都停止前进，
                 400 轮里两组配比完全不变）。 */
            if (目标任务->开跑微秒) {
                uint64_t 收尾微秒 = 取当前微秒();
                if (收尾微秒 > 目标任务->开跑微秒)
                    目标任务->累计运行微秒 += 收尾微秒 - 目标任务->开跑微秒;
                目标任务->开跑微秒 = 0;
            }
            任务入队(目标任务, 目标核);
        }
        return;
    }
    if (状态值 == 任务睡眠 || 状态值 == 任务阻塞) return;
    if (状态值 == 任务空) return;                 /* 已被删除：不复活 */
    if (目标任务->任务号 >= 0x80000000U) {       /* 空闲任务：复位为就绪，不入队 */
        atomic_store(&目标任务->状态, 任务就绪);
        return;
    }
#ifdef USERLAND_TEST
    if (目标任务 == atomic_load_explicit(&本核->空闲任务, memory_order_acquire)) {
        atomic_store(&目标任务->状态, 任务就绪);
        目标任务->已起 = false;
        return;
    }
#endif
    /* 【无蒸发保证】原实现走到这里就 `调度_删任务`。这只有在
       "任务入口真正返回（从未让出、也没睡）"时才是对的；其余任何状态都可能是
       并发改写的中间态，删掉等于把一个仍在世的任务从哈希表抹去 —— 调用方
       从此再也找不到它（内核侧表现为"任务莫名消失"）。
       现在只在【状态仍为运行 且 是普通任务】时回收，否则放回就绪集合并记账。 */
    if (状态值 == 任务运行 && 目标任务->任务号 < 0x80000000U) {
        调度_删任务(目标任务->任务号);
        return;
    }
    蒸发回收数++;
    atomic_store(&目标任务->状态, 任务就绪);
    任务入队(目标任务, 核号);
}
/* 无蒸发保证：回收计数与访问器已在 切回结算 之前定义。 */
static void 上下文切换(uint32_t 核号, 任务控制块 *源任务, 任务控制块 *目标任务) {
    if (源任务 == 目标任务) {
        if (目标任务 && 目标任务 != atomic_load_explicit(&全局调度器.核表[核号].空闲任务, memory_order_acquire)) 任务释放(目标任务);
        return;
    }
    每核状态 *本核 = &全局调度器.核表[核号];
    本核->切换计数++;
    uint64_t 当前微秒 = 取当前微秒();
    {
        int 期望状态 = 任务就绪;
        if (!atomic_compare_exchange_strong_explicit(&目标任务->状态, &期望状态, 任务运行,
                memory_order_acq_rel, memory_order_acquire)) {
            /* CAS 失败时 `期望状态` 已被写入实际值。
               【无蒸发保证】原实现无条件 任务释放 后返回 —— 而目标
               任务此刻已被从容器摘出。若它其实仍是"就绪"（没有人接手），这一放
               就让它永久消失：状态还是就绪、不在任何容器、就绪数也不计，自检同样
               发现不了。实测 40 个睡眠者里 38 个就是这样蒸发的（全部"就绪"，而
               三色环与三个公平堆全空）；内核侧"任务醒了再也不运行"同源。
               现在：仍为就绪 → 放回本核就绪集合并记账；其余态（运行/睡眠/阻塞/
               让出）说明已被别人接管，按原逻辑放行。 */
            if (目标任务 != atomic_load_explicit(&本核->空闲任务, memory_order_acquire)) {
                if ((任务状态)期望状态 == 任务就绪) {
                    蒸发回收数++;
                    任务入队(目标任务, 核号);
                }
                任务释放(目标任务);
            }
            return;
        }
    }
    源让位(源任务, 核号, 当前微秒);
    激活至(目标任务, 本核, 核号, 当前微秒);
#ifndef AURA_TIME_AGE_OFF
    uint64_t 段起微秒 = 当前微秒;
#endif
#ifdef USERLAND_TEST
    if (目标任务->入口) {
        if (!目标任务->已起) {
            if (!目标任务->栈内存) {
                目标任务->栈内存 = 调度分配(任务栈容量);
                if (!目标任务->栈内存) {
                    atomic_store(&目标任务->状态, 任务就绪);
                    任务入队(目标任务, 核号);
                    置当前空闲(本核);
                    atomic_store_explicit(&本核->运行数, 0, memory_order_relaxed);
                    if (目标任务 != atomic_load_explicit(&本核->空闲任务, memory_order_acquire)) 任务释放(目标任务);
                    return;
                }
            }
            目标任务->已起 = true;
            getcontext(&目标任务->协程上下文);
            目标任务->协程上下文.uc_stack.ss_sp = 目标任务->栈内存;
            目标任务->协程上下文.uc_stack.ss_size = 任务栈容量;
            目标任务->协程上下文.uc_link = NULL;
            makecontext(&目标任务->协程上下文, (void(*)(void))任务跳板, 2,
                        (unsigned int)((uintptr_t)目标任务 >> 32),
                        (unsigned int)((uintptr_t)目标任务 & 0xFFFFFFFF));
        }
        swapcontext(&本核->调度上下文, &目标任务->协程上下文);
#ifdef AURA_TEST_HOOK_YIELD_TAIL
        AURA_TEST_HOOK_YIELD_TAIL(目标任务);
#endif
        切回结算(目标任务, 本核, 核号);
    }
#else
    if (!目标任务->已起) {
        目标任务->任务栈 = 调度分配(裸机栈容量);
        if (!目标任务->任务栈) {
            atomic_store(&目标任务->状态, 任务就绪);
            任务入队(目标任务, 核号);
            置当前空闲(本核);
            atomic_store_explicit(&本核->运行数, 0, memory_order_relaxed);
            goto 裸切换尾;
        }
        目标任务->已起 = true;
        目标任务->上下文栈针 = 裸任务初始帧(目标任务->任务栈);
    }
    栈底巡检(目标任务);
    void **切换栈槽 = &本核->切换栈针;
    目标任务->返还栈针 = 切换栈槽;
    平台_切页表(目标任务->页表根);
    架构上下文切换(切换栈槽, 目标任务->上下文栈针);
    切回结算(目标任务, 本核, 核号);
裸切换尾:
#endif
#ifndef AURA_TIME_AGE_OFF
    if (目标任务->任务号 < 0x80000000U) {
        uint64_t 段长微秒 = 取当前微秒() - 段起微秒;
        uint64_t 旧均值 = atomic_load_explicit(&本核->平均运行微秒, memory_order_relaxed);
        atomic_store_explicit(&本核->平均运行微秒,
                              旧均值 ? (旧均值 * 7u + 段长微秒) / 8u : 段长微秒,
                              memory_order_relaxed);
    }
#endif
    atomic_store_explicit(&本核->运行数, 0, memory_order_relaxed);
#ifdef USERLAND_TEST
    置当前空闲(本核);
#else
    if (源任务) 本核->当前 = 源任务; else 置当前空闲(本核);
#endif
    if (目标任务 != atomic_load_explicit(&本核->空闲任务, memory_order_acquire)) 任务释放(目标任务);
}
static int 就绪计数(uint32_t 核号) {
    return 核负载读(核号);
}
static bool 实时过期处理(uint32_t 核号, 任务控制块 *任务) {
    (void)核号;
    uint64_t 此刻 = 取当前微秒();
    if (任务->超时标) {
        if (任务->策略 == 调度_硬实时) {
            uint32_t 归属核号 = 任务->归属核;
            if (归属核号 < 全局调度器.核数 && 任务->截止点.周期 > 0) {
                每核状态 *账本核 = &全局调度器.核表[归属核号];
                uint32_t 利用率额度 = 硬实时利用率(任务->截止点.执行时, 任务->截止点.周期);
                if (账本核->硬实时利用率 >= 利用率额度) 账本核->硬实时利用率 -= 利用率额度;
                if (账本核->硬实时数 > 0) 账本核->硬实时数--;
            }
            任务->策略 = 调度_软实时;
        } else {
            任务->策略 = 调度_公平;
        }
        任务->违约数 = 0;
        任务->本作业执行 = 0;
        任务->超时标 = 0;
        任务入队(任务, 解析目标核(任务));
        return true;
    }
    if (任务->截止点.截止 >= 此刻) return false;
    if (任务->策略 == 调度_软实时) {
        uint8_t 新违约数 = (uint8_t)(任务->违约数 + 1);
        if (新违约数 >= 实时违约上限) {
            任务->策略 = 调度_公平;
            任务->违约数 = 0;
        } else {
            任务->违约数 = 新违约数;
            任务->截止点.截止 = 此刻 + 任务->截止点.周期;
        }
        任务->本作业执行 = 0;
        任务->超时标 = 0;
        任务入队(任务, 解析目标核(任务));
        return true;
    }
    if (任务->策略 == 调度_硬实时) {
        任务->违约数++;
        任务->截止点.截止 = 此刻 + 任务->截止点.周期;
        任务->本作业执行 = 0;
        任务->超时标 = 0;
        任务入队(任务, 解析目标核(任务));
        return true;
    }
    调度_删任务(任务->任务号);
    return true;
}
static void 延迟记账(每核状态 *本核, uint8_t 策略, uint64_t 延迟微秒) {
    uint32_t 桶号;
    if (延迟微秒 < 延迟桶百微秒)       桶号 = 0;
    else if (延迟微秒 < 延迟桶五百微秒)  桶号 = 1;
    else if (延迟微秒 < 延迟桶两千微秒) 桶号 = 2;
    else if (延迟微秒 < 延迟桶一万微秒)桶号 = 3;
    else                                  桶号 = 4;
    uint8_t 策略序号 = (策略 == 调度_硬实时) ? 0u
              : (策略 == 调度_软实时) ? 1u : 2u;
    if (本核->延迟直方[策略序号][桶号] < UINT32_MAX) 本核->延迟直方[策略序号][桶号]++;
}
static void 饥饿扫描(uint32_t 核号, uint64_t 今微秒) {
    每核状态 *本核 = &全局调度器.核表[核号];
    uint32_t 最久任务号 = 0, 最久策略 = 0; uint64_t 最长等待 = 0;
    if (全局调度器.用三色) {
        自旋获取(&本核->公平队.锁);
        虚轮 *轮 = &本核->三色轮;
        for (uint32_t 槽号 = 0; 槽号 < 轮->槽数; 槽号++)
            for (任务控制块 *任务 = 轮->槽[槽号]; 任务; 任务 = 任务->盘链) {
                if (任务->任务号 >= 0x80000000U || !任务->饥饿起点) continue;
                if (今微秒 <= 任务->饥饿起点) continue;
                uint64_t 已等微秒 = 今微秒 - 任务->饥饿起点;
                if (已等微秒 < 饥饿阈值微秒) continue;
                if (任务->饥饿次数 < UINT32_MAX) 任务->饥饿次数++;
                if (已等微秒 > 最长等待) { 最长等待 = 已等微秒; 最久任务号 = 任务->任务号; 最久策略 = 任务->策略; }
            }
        公平堆 *堆组[2] = { &本核->公平队.超额, &本核->公平队.预算 };
        for (int 组序 = 0; 组序 < 2; 组序++)
            for (uint32_t 下标 = 0; 下标 < 堆组[组序]->数量; 下标++) {
                任务控制块 *任务 = 堆组[组序]->项[下标];
                if (任务->任务号 >= 0x80000000U || !任务->饥饿起点) continue;
                if (今微秒 <= 任务->饥饿起点) continue;
                uint64_t 已等微秒 = 今微秒 - 任务->饥饿起点;
                if (已等微秒 < 饥饿阈值微秒) continue;
                if (任务->饥饿次数 < UINT32_MAX) 任务->饥饿次数++;
                if (已等微秒 > 最长等待) { 最长等待 = 已等微秒; 最久任务号 = 任务->任务号; 最久策略 = 任务->策略; }
            }
        自旋释放(&本核->公平队.锁);
    } else {
        for (int 档位 = 0; 档位 < (int)本核->档位数; 档位++) {
            就绪队列 *队 = &本核->队列[档位];
            自旋获取(&队->锁);
            for (任务控制块 *任务 = 队->头; 任务; 任务 = 任务->就绪链) {
                if (任务->任务号 >= 0x80000000U || !任务->饥饿起点) continue;
                if (今微秒 <= 任务->饥饿起点) continue;
                uint64_t 已等微秒 = 今微秒 - 任务->饥饿起点;
                if (已等微秒 < 饥饿阈值微秒) continue;
                if (任务->饥饿次数 < UINT32_MAX) 任务->饥饿次数++;
                if (已等微秒 > 最长等待) { 最长等待 = 已等微秒; 最久任务号 = 任务->任务号; 最久策略 = 任务->策略; }
            }
            自旋释放(&队->锁);
        }
    }
    if (最久任务号 && (今微秒 - 本核->告警时刻微秒 >= 饥饿告警微秒 || !本核->告警时刻微秒)) {
        本核->告警时刻微秒 = 今微秒;
        本核->饥饿事件任务 = 最久任务号;
        本核->饥饿事件策略 = (uint8_t)最久策略;
        本核->饥饿事件等待微秒 = 最长等待;
    }
}

/* ==================== 18 调度主干（选择下一 / 调度_运行） ==================== */

static inline bool 核有候选(每核状态 *本核) {
    return atomic_load_explicit(&本核->就绪数, memory_order_relaxed) > 0
        || 本核->公平队.超额.数量 > 0;
}
/* ---- 容器优先级顺序：唯一权威定义 ----
   判抢占（窥视）与 选择下一（摘取）都必须按这张表的顺序走，
   否则"抢占了却没有更优任务"或"有更优任务却不抢占"会成对出现。 */
#define 源_无        0
#define 源_三色红    1
#define 源_三色绿    2
#define 源_就绪队    3
#define 源_公平      4
#define 源_表盘硬    5
#define 源_表盘软    6
#define 源_截止队    7

static int 候选顺序表(uint8_t *出) {
    int 数 = 0;
    if (全局调度器.用三色) {
        出[数++] = 源_三色红;
        出[数++] = 源_三色绿;
        出[数++] = 源_就绪队;
        出[数++] = 源_公平;
    } else if (全局调度器.用表盘) {
        出[数++] = 源_截止队;
        出[数++] = 源_表盘硬;
        出[数++] = 源_表盘软;
        出[数++] = 源_公平;
        出[数++] = 源_就绪队;
    } else {
        出[数++] = 源_截止队;
        出[数++] = 源_就绪队;
        出[数++] = 源_公平;
    }
    return 数;
}
/* 截止队窥视：与 截止队出队 同语义——优先硬实时，其次队首 */
static 任务控制块 *截止队窥视(uint32_t 核号) {
    任务控制块 *候选 = NULL;
    每核状态 *本核 = &全局调度器.核表[核号];
    自旋获取(&本核->截止队.锁);
    截止节点 *选中 = 本核->截止队.头;
    for (截止节点 *游标 = 选中; 游标; 游标 = 游标->后继)
        if (游标->任务->策略 == 调度_硬实时) { 选中 = 游标; break; }
    候选 = 选中 ? 选中->任务 : NULL;
    自旋释放(&本核->截止队.锁);
    return 候选;
}
/* 表盘窥视：与 表盘摘取 同语义——从指针角起找第一个非空槽（不摘下、不推游标） */
static 任务控制块 *表盘窥视(表盘集 *盘集) {
    任务控制块 *候选 = NULL;
    if (!盘集 || 盘集->圆数 == 0) return NULL;
    自旋获取(&盘集->锁);
    uint32_t 移位数 = 表盘位移(盘集->槽数);
    for (uint32_t 圆偏移 = 0; 圆偏移 < 盘集->圆数 && !候选; 圆偏移++) {
        uint32_t 圆下标 = (盘集->游标 + 圆偏移) % 盘集->圆数;
        表盘 *盘 = &盘集->表盘[圆下标];
        if (!盘->槽 || 盘->计数 == 0) continue;
        for (uint32_t 槽偏移 = 0; 槽偏移 < 盘集->槽数; 槽偏移++) {
            uint32_t 槽位 = (((uint32_t)盘集->指针角 >> 移位数) + 槽偏移) & (盘集->槽数 - 1);
            if (盘->槽[槽位]) { 候选 = 盘->槽[槽位]; break; }
        }
    }
    自旋释放(&盘集->锁);
    return 候选;
}
/* 就绪队窥视：最高档位队列的队首（就绪出队 的读取侧） */
static 任务控制块 *就绪队窥视(uint32_t 核号) {
    任务控制块 *候选 = NULL;
    每核状态 *本核 = &全局调度器.核表[核号];
    int 档位 = 最高档位(&本核->档位位图);
    if (档位 < 0) return NULL;
    就绪队列 *队 = &本核->队列[档位];
    自旋获取(&队->锁);
    候选 = 队->头;
    自旋释放(&队->锁);
    return 候选;
}
/* 公平窥视：三色蓝轮 或 公平堆顶（摘公平 的读取侧） */
static 任务控制块 *公平窥视(uint32_t 核号) {
    任务控制块 *候选 = NULL;
    每核状态 *本核 = &全局调度器.核表[核号];
    /* 表盘模式下公平任务只进 表盘[公平]，与 摘公平 的分派保持一致 */
    if (全局调度器.用表盘) return 表盘窥视(&本核->表盘[调度_公平]);
    自旋获取(&本核->公平队.锁);
    if (全局调度器.用三色) {
        候选 = 三手窥视(&本核->三色轮, 本核->公平队.虚拟钟,
                        本核->三色粒度[三色蓝], +1, 调度_公平);
    } else if (本核->公平队.就绪.数量 > 0) {
        候选 = 本核->公平队.就绪.项[0];
    } else if (本核->公平队.超额.数量 > 0) {
        候选 = 本核->公平队.超额.项[0];
    }
    自旋释放(&本核->公平队.锁);
    return 候选;
}
static 任务控制块 *窥视步裸(uint32_t 核号, uint64_t 今微秒, uint8_t 源) {
    每核状态 *本核 = &全局调度器.核表[核号];
    switch (源) {
    case 源_三色红: {
        任务控制块 *候选;
        自旋获取(&本核->公平队.锁);
        候选 = 三手窥视(&本核->三色轮, 今微秒, 本核->三色粒度[三色红], +1, 调度_硬实时);
        自旋释放(&本核->公平队.锁);
        return 候选;
    }
    case 源_三色绿: {
        任务控制块 *候选;
        自旋获取(&本核->公平队.锁);
        候选 = 三手窥视(&本核->三色轮, 今微秒, 本核->三色粒度[三色绿], +1, 调度_软实时);
        自旋释放(&本核->公平队.锁);
        return 候选;
    }
    case 源_就绪队: return 就绪队窥视(核号);
    case 源_公平:   return 公平窥视(核号);
    case 源_表盘硬: return 表盘窥视(&本核->表盘[调度_硬实时]);
    case 源_表盘软: return 表盘窥视(&本核->表盘[调度_软实时]);
    case 源_截止队: return 截止队窥视(核号);
    default:        return NULL;
    }
}
/* 窥视步：与 摘取步 对称。返回值已持引用，调用方用完必须 任务释放，
   避免"窥视到指针 → 被别的核摘走并销毁 → 悬空读"的窗口。 */
static 任务控制块 *窥视步(uint32_t 核号, uint64_t 今微秒, uint8_t 源) {
    任务控制块 *候选 = 窥视步裸(核号, 今微秒, 源);
    if (候选) 任务引用(候选);
    return 候选;
}

/* ==================== 自洽校验（只报不动） ====================
   目标是抓"静默走偏"：计数漂移、堆序破坏、状态与容器不符。
   命中只累加计数，不修复 —— 修复该由知道怎么修的路径负责，
   校验只负责让问题可见。热路径每 1024 拍轮一个核做一次。 */
#define 自洽项数  8u
static uint32_t 自洽违规[自洽项数];
/* 最近一次命中的现场，供测试/诊断打印 */
static uint32_t 自洽现场核, 自洽现场号, 自洽现场态;
static int      自洽现场队核;
static const char *const 自洽项名[自洽项数] = {
    "档位位图与队列计数不符",
    "公平堆堆序破坏",
    "公平归属与三堆长度不符",
    "就绪数>0 却无可运行候选",
    "就绪数==0 但容器非空",
    "当前任务状态非法或就绪却不在队",
    "所在容器标记与实际容器不符",
    "任务状态为就绪却不在任何容器（蒸发）",
};

static bool 校验档位位图(每核状态 *本核) {
    uint32_t 档位数 = (本核->档位数 > 0) ? (uint32_t)本核->档位数 : 0u;
    for (uint32_t 档 = 0; 档 < 档位数; 档++) {
        uint32_t 计数 = atomic_load_explicit(&本核->队列[档].计数, memory_order_acquire);
        uint64_t 字值 = atomic_load_explicit(&本核->档位位图.字[档 >> 6], memory_order_acquire);
        bool 位 = ((字值 >> (63u - (档 & 63u))) & 1ULL) != 0;
        if (位 != (计数 > 0)) return false;
    }
    return true;
}
static bool 校验堆序(const 公平堆 *堆) {
    if (!堆->项) return true;
    for (uint32_t 序 = 0; 序 < 堆->数量; 序++) {
        uint32_t 左子 = 2u * 序 + 1u, 右子 = 2u * 序 + 2u;
        if (左子 < 堆->数量 && 公平堆比较(堆, 堆->项[左子], 堆->项[序])) return false;
        if (右子 < 堆->数量 && 公平堆比较(堆, 堆->项[右子], 堆->项[序])) return false;
    }
    return true;
}
static bool 校验归属(const 公平堆 *堆, uint8_t 位) {
    if (!堆->项) return true;
    for (uint32_t 序 = 0; 序 < 堆->数量; 序++)
        if (堆->项[序]->公平归属 != 位) return false;
    return true;
}
static uint32_t 表盘总计数(每核状态 *本核) {
    uint32_t 合计 = 0;
    for (int 类 = 0; 类 < 3; 类++)
        for (uint32_t 圆 = 0; 圆 < 本核->表盘[类].圆数; 圆++)
            合计 += 本核->表盘[类].表盘[圆].计数;
    return 合计;
}
/* 影子字段交叉核对：实际容器里的每个任务，其 所在容器 必须声明对应容器 */
static bool 校验容器标记(每核状态 *本核) {
    uint32_t 档位数 = (本核->档位数 > 0) ? (uint32_t)本核->档位数 : 0u;
    for (uint32_t 档 = 0; 档 < 档位数; 档++)
        for (任务控制块 *任务 = 本核->队列[档].头; 任务; 任务 = 任务->就绪链)
            if (任务->所在容器 != 容器_就绪队) return false;

    const 公平堆 *各堆[3] = { &本核->公平队.就绪, &本核->公平队.超额, &本核->公平队.预算 };
    for (int 堆号 = 0; 堆号 < 3; 堆号++)
        for (uint32_t 序 = 0; 序 < 各堆[堆号]->数量; 序++)
            if (各堆[堆号]->项[序]->所在容器 != 容器_公平堆) return false;

    if (全局调度器.用三色)
        for (uint32_t 槽 = 0; 槽 < 本核->三色轮.槽数; 槽++)
            for (任务控制块 *任务 = 本核->三色轮.槽[槽]; 任务; 任务 = 任务->盘链)
                if (任务->所在容器 != 容器_三色轮) return false;

    if (全局调度器.用表盘)
        for (int 类 = 0; 类 < 3; 类++)
            for (uint32_t 圆 = 0; 圆 < 本核->表盘[类].圆数; 圆++) {
                表盘 *盘 = &本核->表盘[类].表盘[圆];
                if (!盘->槽) continue;
                for (uint32_t 槽 = 0; 槽 < 盘->槽数; 槽++)
                    for (任务控制块 *任务 = 盘->槽[槽]; 任务; 任务 = 任务->盘链)
                        if (任务->所在容器 != 容器_表盘) return false;
            }

    /* 表盘/三色模式下截止队只是影子索引，主容器不是截止队，跳过 */
    if (!全局调度器.用三色 && !全局调度器.用表盘)
        for (截止节点 *节点 = 本核->截止队.头; 节点; 节点 = 节点->后继)
            if (节点->任务->所在容器 != 容器_截止队) return false;

    return true;
}
static bool 有可运行候选(uint32_t 核号, uint64_t 此刻) {
    uint8_t 顺序[8];
    int 步数 = 候选顺序表(顺序);
    for (int 序 = 0; 序 < 步数; 序++)
        if (窥视步裸(核号, 此刻, 顺序[序])) return true;
    return false;
}
static uint32_t 自洽校验核(uint32_t 核号, uint64_t 此刻) {
    if (!核号有效(核号)) return 0;
    每核状态 *本核 = &全局调度器.核表[核号];
    自旋获取(&本核->公平队.锁);
    bool 位图坏 = !校验档位位图(本核);
    bool 堆序坏 = !校验堆序(&本核->公平队.就绪)
               || !校验堆序(&本核->公平队.超额)
               || !校验堆序(&本核->公平队.预算);
    bool 归属坏 = !校验归属(&本核->公平队.就绪, 公平位就绪)
               || !校验归属(&本核->公平队.超额, 公平位超额)
               || !校验归属(&本核->公平队.预算, 公平位预算);
    bool 标记坏 = !校验容器标记(本核);
    uint32_t 超额数 = 本核->公平队.超额.数量, 预算数 = 本核->公平队.预算.数量;
    uint32_t 就绪堆数 = 本核->公平队.就绪.数量;
    uint32_t 几何数 = 本核->三色轮.计数 + 表盘总计数(本核);
    自旋释放(&本核->公平队.锁);

    uint32_t 就绪数 = atomic_load_explicit(&本核->就绪数, memory_order_acquire);
    bool 空而应有 = (就绪数 > 超额数 + 预算数);

    uint32_t 本轮 = 0;
    if (位图坏) { 本轮++; 自洽违规[0]++; }
    if (堆序坏) { 本轮++; 自洽违规[1]++; }
    if (归属坏) { 本轮++; 自洽违规[2]++; }
    if (标记坏) { 本轮++; 自洽违规[6]++; }
    /* 可运行容器非空时，按调度器自己的优先级顺序必须能拿出候选 */
    if (空而应有 && !有可运行候选(核号, 此刻)) { 本轮++; 自洽违规[3]++; }
    if (就绪数 == 0 && (超额数 || 预算数 || 就绪堆数 || 几何数)) { 本轮++; 自洽违规[4]++; }
    任务控制块 *当前 = 本核->当前;   /* 当前字段非原子，受调度深度与单核归属保护 */
    if (当前 && 当前->任务号 < 0x80000000U) {   /* 空闲任务按设计永不入队 */
        uint32_t 状态值 = atomic_load_explicit(&当前->状态, memory_order_acquire);
        /* 本核->当前 允许非运行态（下一拍会重新判定），但状态必须合法；
           若已是就绪/让出，则必须已经重新入队，否则就是孤儿任务。 */
        bool 合法 = (状态值 >= 任务就绪 && 状态值 <= 任务阻塞);
        bool 孤儿 = false;
        if (合法 && 状态值 != 任务运行 && 状态值 != 任务睡眠 && 状态值 != 任务阻塞) {
            int 队核 = atomic_load_explicit(&当前->入队核, memory_order_acquire);
            孤儿 = (队核 < 0);
        }
        if (!合法 || 孤儿) {
            本轮++; 自洽违规[5]++;
            自洽现场核 = 核号; 自洽现场号 = 当前->任务号;
            自洽现场态 = 状态值;
            自洽现场队核 = atomic_load_explicit(&当前->入队核, memory_order_acquire);
        }
    }
    /* 【不变量·根治】状态==就绪 ⇒ 必在某个容器里。
       这是"任务蒸发"的唯一可判定形式：状态由调用方改成就绪，而容器里没有它，
       于是既不运行、也不被任何遍历发现，就绪数也不计 —— 之前所有自检项都
       发现不了这种情况（它们只在"容器非空但没有候选"这类反方向失配上检查）。
       这里直接扫本核任务表逐个体检，代价 O(任务数)，只在自检时付费。 */
    {
        uint32_t 蒸发 = 0;
        uint32_t 桶数 = 全局调度器.哈希桶数;
        for (uint32_t 桶 = 0; 桶 < 桶数; 桶++) {
            自旋获取(&本核->哈希表[桶].锁);
            for (任务控制块 *任务 = 本核->哈希表[桶].头; 任务; 任务 = 任务->桶链) {
                if (任务->任务号 >= 0x80000000U) continue;      /* 空闲任务不入队 */
                uint32_t 状态值 = atomic_load_explicit(&任务->状态, memory_order_acquire);
                if (状态值 != 任务就绪) continue;
                if (在容器内(任务)) continue;
                蒸发++;
                自洽现场核 = 核号; 自洽现场号 = 任务->任务号;
                自洽现场态 = (uint32_t)状态值;
                自洽现场队核 = atomic_load_explicit(&任务->入队核, memory_order_acquire);
            }
            自旋释放(&本核->哈希表[桶].锁);
        }
        if (蒸发) {
            本轮++; 自洽违规[7]++;
        }
    }
    return 本轮;
}
/* 全量校验所有核（供测试/自检主动调用），返回本轮违规总数 */
uint32_t 调度_自检(void) {
    if (!调度已就绪) return 0;
    uint64_t 此刻 = 取当前微秒();
    uint32_t 合计 = 0;
    for (uint32_t 核号 = 0; 核号 < 全局调度器.核数; 核号++) 合计 += 自洽校验核(核号, 此刻);
    return 合计;
}
uint32_t 调度_自检_计数(uint32_t 项) {
    return (项 < 自洽项数) ? 自洽违规[项] : 0u;
}
uint32_t 调度_自检_项数(void) { return 自洽项数; }
const char *调度_自检_项名(uint32_t 项) {
    return (项 < 自洽项数) ? 自洽项名[项] : "";
}
/* 最近一次命中的现场：核号 / 任务号 / 状态值 / 入队核 */
void 调度_自检_现场(uint32_t *核, uint32_t *号, uint32_t *态, int *队核) {
    if (核) *核 = 自洽现场核;
    if (号) *号 = 自洽现场号;
    if (态) *态 = 自洽现场态;
    if (队核) *队核 = 自洽现场队核;
}
/* 候选是否比当前更急：策略类更高，或同类但承诺更早。
   公平类沿用 公平抢占判定 的唤醒粒度阈值，避免同类频繁抖动。 */
static inline bool 更急(const 任务控制块 *候选, const 任务控制块 *当前, uint32_t 核号) {
    if (!候选) return false;
    if (!当前) return true;
    uint8_t 候选类 = (候选->策略 <= 调度_硬实时) ? 候选->策略 : 调度_公平;
    uint8_t 当前类 = (当前->策略 <= 调度_硬实时) ? 当前->策略 : 调度_公平;
    if (候选类 != 当前类) return 候选类 < 当前类;
    if (候选类 == 调度_公平) {
        uint64_t 当前限 = 公平截止(当前, 核号);
        uint64_t 候选限 = 候选->公平截止 ? 候选->公平截止 : 公平截止(候选, 核号);
        return 公平抢占判定(当前限, 候选限, 候选);
    }
    uint64_t 当前截止 = 当前->截止点.截止;
    if (当前截止 == 0) return true;
    return 候选->截止点.截止 != 0 && 候选->截止点.截止 < 当前截止;
}
/* 摘取步：与 窥视步 一一对应的取走侧 */
static 任务控制块 *摘取步(uint32_t 核号, uint64_t 今微秒, uint8_t 源) {
    每核状态 *本核 = &全局调度器.核表[核号];
    任务控制块 *任务 = NULL;
    switch (源) {
    case 源_三色红:
        自旋获取(&本核->公平队.锁);
        任务 = 三手摘取(&本核->三色轮, 今微秒, 本核->三色粒度[三色红], +1, 调度_硬实时);
        自旋释放(&本核->公平队.锁);
        if (任务) {
            负载减(本核, 任务);
            if (实时过期处理(核号, 任务)) { 任务释放(任务); 任务 = NULL; }
        }
        return 任务;
    case 源_三色绿:
        自旋获取(&本核->公平队.锁);
        任务 = 三手摘取(&本核->三色轮, 今微秒, 本核->三色粒度[三色绿], +1, 调度_软实时);
        自旋释放(&本核->公平队.锁);
        if (任务) {
            负载减(本核, 任务);
            if (实时过期处理(核号, 任务)) { 任务释放(任务); 任务 = NULL; }
        }
        return 任务;
    case 源_就绪队: return 就绪出队(核号);
    case 源_公平:   return 摘公平(核号);
    case 源_表盘硬:
        任务 = 表盘摘取(&本核->表盘[调度_硬实时]);
        if (任务) 负载减(本核, 任务);
        return 任务;
    case 源_表盘软:
        任务 = 表盘摘取(&本核->表盘[调度_软实时]);
        if (任务) 负载减(本核, 任务);
        return 任务;
    case 源_截止队: return 截止队出队(核号);
    default:        return NULL;
    }
}
static 任务控制块 *选择下一(uint32_t 核号, uint64_t 今微秒) {
    uint8_t 顺序[8];
    int 步数 = 候选顺序表(顺序);
    for (int 序 = 0; 序 < 步数; 序++) {
        任务控制块 *任务 = 摘取步(核号, 今微秒, 顺序[序]);
        if (任务) return 任务;
    }
    任务控制块 *任务 = 窃取任务(核号);
    if (!任务) 任务 = 确保空闲任务(核号);
    return 任务;
}
/* 每拍推进：表盘指针 + 组预算周期 */
static inline void 推进拍位(每核状态 *本核) {
    if (全局调度器.用表盘) {
        for (int 策略序 = 0; 策略序 < 3; 策略序++) 表盘推针(&本核->表盘[策略序]);
    }
    uint32_t 旧组拍值 = atomic_fetch_add_explicit(&全局调度器.组拍, 1u, memory_order_acq_rel);
    if (旧组拍值 + 1u < 组预算周期拍) return;
    uint32_t 期望组拍值 = 旧组拍值 + 1u;
    if (atomic_compare_exchange_strong_explicit(&全局调度器.组拍, &期望组拍值, 0u,
                                                memory_order_acq_rel, memory_order_relaxed)) {
        组预算重置();
        for (uint32_t 核号 = 0; 核号 < 全局调度器.核数; 核号++) 预算耗尽排空(核号);
    }
}
/* 饥饿扫描按拍摊薄 */
static inline void 摊薄饥饿扫描(每核状态 *本核, uint32_t 核号, uint64_t 今微秒) {
    uint64_t 扫描隔 = (uint64_t)(本核->拍间隔微秒 ? 本核->拍间隔微秒 : 1000) * 饥饿扫描拍数;
    if (今微秒 - 本核->饥饿扫描微秒 < 扫描隔) return;
    本核->饥饿扫描微秒 = 今微秒;
    饥饿扫描(核号, 今微秒);
}
/* 抢占判定：片尽 → 高优先 → 公平窥顶 → 实时红绿 → 截止队首，最后按抢占模式门控 */
static bool 判抢占(uint32_t 核号, 每核状态 *本核, 任务控制块 *生效当前, uint64_t 今微秒) {
    bool 需抢占 = false;
    任务控制块 *空闲任务 = atomic_load_explicit(&本核->空闲任务, memory_order_acquire);
    if (生效当前 && 生效当前 != 空闲任务) {
        if (生效当前->片长 == 0 && 生效当前->策略 != 调度_硬实时) {
            需抢占 = true;
        } else if (核有候选(本核)) {
            if (生效当前->策略 == 调度_公平) 虚时结算于(生效当前, 今微秒);
            /* 与 选择下一 同源：按唯一顺序表取最高候选，再判是否更急 */
            uint8_t 顺序[8];
            int 步数 = 候选顺序表(顺序);
            for (int 序 = 0; 序 < 步数; 序++) {
                任务控制块 *候选 = 窥视步(核号, 今微秒, 顺序[序]);
                if (!候选) continue;
                bool 是当前 = (候选 == 生效当前);
                bool 该抢 = 是当前 ? false : 更急(候选, 生效当前, 核号);
                任务释放(候选);
                if (是当前) continue;
                if (该抢) 需抢占 = true;
                break;
            }
        }
    } else if (生效当前 && 核有候选(本核)) {
        需抢占 = true;          /* 当前是本核空闲任务：只要有候选就该切走 */
    }
    if (!需抢占) return false;
    if (全局调度器.抢占模式 == 2) return false;
    if (全局调度器.抢占模式 != 1) return true;
    /* 模式 1：只有确实存在"更急"的任务才真正切换 */
    uint8_t 顺序[8];
    int 步数 = 候选顺序表(顺序);
    for (int 序 = 0; 序 < 步数; 序++) {
        任务控制块 *候选 = 窥视步(核号, 今微秒, 顺序[序]);
        if (!候选) continue;
        bool 是当前 = (候选 == 生效当前);
        bool 该抢 = 是当前 ? false : 更急(候选, 生效当前, 核号);
        任务释放(候选);
        if (是当前) continue;
        return 该抢;
    }
    return false;
}
/* 提交切换：记延迟 → 计抢占 → 切上下文；无可切则退还引用并扣片 */
/* 【派发统计】切换路径里【只做原子自增】，绝不打印：
   切换路径里 printk 会破坏调度器状态（实测 调度_建任务 直接返回无内存）。
   数据由调用方在安全上下文（tick）里取走打印。 */
static _Atomic uint32_t 派发_应用数, 派发_软实时数, 派发_公平数, 派发_硬实时数;
void 调度_派发统计(uint32_t *应用, uint32_t *软, uint32_t *公, uint32_t *硬)
{
    if (应用) *应用 = atomic_load_explicit(&派发_应用数, memory_order_relaxed);
    if (软)   *软   = atomic_load_explicit(&派发_软实时数, memory_order_relaxed);
    if (公)   *公   = atomic_load_explicit(&派发_公平数, memory_order_relaxed);
    if (硬)   *硬   = atomic_load_explicit(&派发_硬实时数, memory_order_relaxed);
}
static void 提交切换(uint32_t 核号, 每核状态 *本核, 任务控制块 *现任务, 任务控制块 *下一,
                      uint64_t 今微秒, bool *已处理) {
    /* 【契约判据修正】"已处理"= 本次提交对 下一 的归宿已给出结论：
       · 尝试切换 → 上下文切换 内部会处理 CAS 失败（放回或放行）；
       · 下一 == 现任务 → 下面会检查并放回容器。
       调用方据此决定是否还要跑"无蒸发契约"。原先契约在提交返回后按【事后状态】
       判断，而此时被派发的任务往往已经跑了一段又阻塞了，"既不是当前、也不在
       容器"属于正常状态，于是每次唤醒都被误判成违规（实测 1 次唤醒 = 1 次违规）。 */
    if (已处理) *已处理 = true;
    if (下一 && 下一 != 现任务) {
        if (下一->任务号 < 0x80000000U)
            延迟记账(本核, 下一->策略,
                     (下一->入队微秒 && 今微秒 > 下一->入队微秒) ? 今微秒 - 下一->入队微秒 : 0);
        if (现任务 && 现任务->任务号 < 0x80000000U
            && 现任务 != atomic_load_explicit(&本核->空闲任务, memory_order_acquire))
            现任务->抢占数++;
        if (下一->任务号 < 0x80000000U) {
            if (下一->入队微秒) {
                uint64_t 间隔微秒 = (今微秒 > 下一->入队微秒) ? (今微秒 - 下一->入队微秒) : 0;
                下一->运行延迟 += 间隔微秒;
                /* 【等待计时】这里清零 入队微秒 之前先把等待时长记进
                   任务统计。原实现清零后 激活至 再去读只剩 0，等待时间永远统计不到
                   （实测：切换数/运行时间有值，等待恒为 0）。 */
                下一->累计等待微秒 += 间隔微秒;
                下一->入队微秒 = 0;
            }
            if (下一->阻塞起点) {
                uint64_t 间隔微秒 = (今微秒 > 下一->阻塞起点) ? (今微秒 - 下一->阻塞起点) : 0;
                下一->阻塞累计 += 间隔微秒;
                下一->阻塞起点 = 0;
            }
        }
        if (下一->任务号 == 2000u)      atomic_fetch_add_explicit(&派发_应用数,   1, memory_order_relaxed);
        else if (下一->策略 == 调度_硬实时) atomic_fetch_add_explicit(&派发_硬实时数, 1, memory_order_relaxed);
        else if (下一->策略 == 调度_软实时) atomic_fetch_add_explicit(&派发_软实时数, 1, memory_order_relaxed);
        else                             atomic_fetch_add_explicit(&派发_公平数,   1, memory_order_relaxed);
        上下文切换(核号, 现任务, 下一);
        return;
    }
    if (下一 && 下一 != atomic_load_explicit(&本核->空闲任务, memory_order_acquire)) {
        /* 【无蒸发保证】走到这里说明"选中的任务就是当前任务"（不必切换）。
           但 选择下一 已经把它从容器里摘出来了 —— 原先只做 任务释放 就结束，于是
           这个任务：状态仍是就绪、容器里没有它、就绪数已减 1，从此再也选不到。
           实测两任务场景第 23 轮就复现（tid12 就绪 / 在盘=0 / 入队核=-1 / 四个容器全空），
           批量睡眠场景里 38 个任务消失同源。
           修法：摘出来就必须放回——确保它在某个容器里，再释放本次引用。 */
        if (!在容器内(下一)) {
            入队兜底数++;
            任务入队(下一, 核号);
        }
        任务释放(下一);
    }
    if (现任务 && 现任务->片长 > 0) 现任务->片长--;
}
/* 回收在途：上一个被抢占任务若尚未真正切走，先下链再复态 */
static inline void 回收在途(每核状态 *本核, uint32_t 核号) {
#ifndef USERLAND_TEST
    任务控制块 *当前快照 = atomic_load_explicit((_Atomic(任务控制块 *) *)&本核->当前, memory_order_relaxed);
    if (当前快照 && 当前快照->待返中断) {
        当前快照->待返中断 = false;
        任务移除(当前快照, 核号);
        if (atomic_load(&当前快照->状态) == 任务就绪)
            atomic_store(&当前快照->状态, 任务运行);
    }
#else
    (void)本核; (void)核号;
#endif
}
/* 推虚钟：按当前权重结算，回迁远槽，超额回流 */
static inline void 推虚钟(每核状态 *本核, uint32_t 核号, 任务控制块 *现任务, uint64_t 今微秒) {
    uint32_t 当前权重 = 0;
    if (现任务 && 现任务->策略 == 调度_公平 && 现任务->任务号 < 0x80000000U)
        当前权重 = 现任务->权重 ? 现任务->权重 : 1024u;
    自旋获取(&本核->公平队.锁);
    虚钟同步于(本核, 当前权重, 今微秒);
    if (全局调度器.用三色)
        虚轮重分派(&本核->三色轮, 本核->公平队.虚拟钟, 本核->三色粒度[三色蓝], +1, 重分派上限);
    自旋释放(&本核->公平队.锁);
    公平超额回流(核号, 2);
}
/* 空闲并入：选中的是空闲任务则不切换，按需 hlt */
static void 并入空闲(每核状态 *本核, 任务控制块 *生效当前,
                     任务控制块 *现任务, 任务控制块 **下一) {
    if (!*下一 || *下一 != atomic_load_explicit(&本核->空闲任务, memory_order_acquire)) return;
    if (生效当前) { *下一 = NULL; return; }
    本核->当前 = *下一;
    *下一 = NULL;
#ifdef USERLAND_TEST
    处理器松弛阵发();
#else
    if (本核->调度深度 <= 1 && 现任务 != NULL) {
        unsigned long 标志;
        __asm__ __volatile__("pushfq\n\tpopq %0" : "=r"(标志));
        if (标志 & 0x200u) __asm__ __volatile__("hlt");
    }
#endif
}
/* 无活早退：本核「无任务 + 无就绪 + 无唤醒 + 无超额」时收尾返回 */
static bool 无活早退(每核状态 *本核, uint32_t 核号, 任务控制块 **现任务) {
    任务控制块 *当前空闲 = atomic_load_explicit(&本核->空闲任务, memory_order_acquire);
    if (*现任务 && *现任务 != 当前空闲) return false;
    if (atomic_load_explicit(&本核->就绪数, memory_order_relaxed) != 0) return false;
    if (本核->唤醒堆.总计数 != 0 || 本核->公平队.超额.数量 != 0) return false;
    if (!*现任务) {
        *现任务 = 确保空闲任务(核号);
        本核->当前 = *现任务;
    }
    if (全局调度器.用省电) 无拍省电进(核号);
    /* 主线恢复执行（本核无当前任务）时，能力身份必须是"内核核心"。 */
    if (!本核->当前) {
        extern void 模块总线_设当前模块(uint16_t) __attribute__((weak));
        if (模块总线_设当前模块) 模块总线_设当前模块(0);
    }
    本核->调度深度--;
    if (本核->调度深度 == 0) 延迟释放冲刷(核号);
    /* 【注意】这里不加 sti。实测 检查到期唤醒 有 895 次是在 IF=0 下被调用
       （来自时钟中断），在中断上下文里无条件 sti 会导致嵌套中断——正是
       内核入口注释里警告过的 triple fault 风险。中断态的恢复由各函数自己
       的 平台_复中断 负责。 */
    return true;
}
static _Atomic uint32_t 运行_进入数, 运行_挡回数, 运行_选择数;
_Atomic uint32_t 入队_按核[8];
void 调度_运行计数(uint32_t *进入, uint32_t *挡回, uint32_t *选择)
{
    if (进入) *进入 = atomic_load_explicit(&运行_进入数, memory_order_relaxed);
    if (挡回) *挡回 = atomic_load_explicit(&运行_挡回数, memory_order_relaxed);
    if (选择) *选择 = atomic_load_explicit(&运行_选择数, memory_order_relaxed);
}
void 调度_运行(void) {
    atomic_fetch_add_explicit(&运行_进入数, 1, memory_order_relaxed);
    uint32_t 核号 = 平台_当前核();
    if (!调度已就绪) return;
    if (!核号有效(核号)) return;
    每核状态 *本核 = &全局调度器.核表[核号];
    if (本核->调度深度 > 0) {
        atomic_fetch_add_explicit(&运行_挡回数, 1, memory_order_relaxed);
        return;
    }
    本核->调度深度++;
    推进拍位(本核);
    无拍省电出(核号);
    检查到期唤醒(核号);
    uint64_t 今微秒 = 取当前微秒();
    摊薄饥饿扫描(本核, 核号, 今微秒);
    回收在途(本核, 核号);
    任务控制块 *现任务 = 本核->当前;
    if (无活早退(本核, 核号, &现任务)) return;
    推虚钟(本核, 核号, 现任务, 今微秒);
    任务控制块 *下一 = NULL;
    任务控制块 *生效当前 = 现任务;
    if (生效当前 && atomic_load(&生效当前->状态) != 任务运行)
        生效当前 = NULL;
    /* 【空闲任务 = 无当前任务】空闲任务（任务号 ≥ 0x80000000）代表
       "本核没有可运行任务"。若不把它当作空，判抢占(空闲任务) 永远为假，
       选择下一 就永远不被调用 —— 实测 1382 次调度、picked=0，只有中断里的
       抢占点偶尔能派发一次（所以每个任务恰好只跑一次，睡眠任务永远醒不来）。 */
    if (生效当前 && 生效当前->任务号 >= 0x80000000U)
        生效当前 = NULL;
    bool 需抢占 = 判抢占(核号, 本核, 生效当前, 今微秒);
    if (!生效当前 || 需抢占) {
        下一 = 选择下一(核号, 今微秒);
        if (下一) atomic_fetch_add_explicit(&运行_选择数, 1, memory_order_relaxed);
    }
    并入空闲(本核, 生效当前, 现任务, &下一);
    bool 已交切 = false;
    提交切换(核号, 本核, 现任务, 下一, 今微秒, &已交切);
    /* 【无蒸发保证·契约点】派发之后，被选中的任务只有两种合法归宿：
       ① 成为本核当前任务（准备运行）；② 仍在某个容器里（本次放弃切换）。
       两者都不满足，说明它在"选择→提交"之间被摘出容器后即被放弃 —— 这类分支
       在引擎里不止一处（超额/预算压入失败、源任务即目标、并入空闲等），逐个补
       既容易漏也不稳。契约钉在这里：只要不满足，就放回就绪集合。
       实证：两任务场景第 23 轮，tid12 状态=就绪、在盘=0、入队核=-1、四个容器全空，
       正是这条链上被放弃的结果；批量睡眠场景 38 个任务消失同源。 */
    if (!已交切
        && 下一 && 下一 != atomic_load_explicit(&本核->空闲任务, memory_order_acquire)
        && !(下一 == 本核->当前 && atomic_load_explicit(&下一->状态, memory_order_acquire) == 任务运行)
        && !在容器内(下一)) {
        /* 豁免条件必须是"确实在运行"，而不是"等于本核->当前"。
           实测 40 任务场景第 21 轮：tid102 被 激活至 设成了当前任务，但切换没有
           真正发生（仍在就绪态），旧的豁免把它放了过去 —— 它就永久停在那里，
           既不在容器、也不再被选中。 */
        入队兜底数++;
        不变量违规();
        任务入队(下一, 核号);
    }
    if (全局调度器.用省电 && !本核->当前) 无拍省电进(核号);
    if ((atomic_load_explicit(&本核->调度拍, memory_order_relaxed) & 0xFFu) == 0)
        均衡轮询(核号);
    /* 每 1024 拍做一次自洽校验（只报不动）；0x3FF 与上面的 0xFF 不同拍，避免叠加 */
    if ((atomic_load_explicit(&本核->调度拍, memory_order_relaxed) & 0x3FFu) == 0x3FFu)
        (void)自洽校验核(核号, 今微秒);
    本核->调度深度--;
    if (本核->调度深度 == 0) 延迟释放冲刷(核号);
}

/* ==================== 19 任务管理 API 与初始化 ==================== */

/* 【抢占点】从"调度器已在栈上"的上下文（典型：时钟中断）里
   强行把当前任务切走。

   为什么必须有它：`调度_运行` 入口有一道"调度深度 > 0 就直接返回"的防嵌套门。
   当 BSP 主线调用过一次 `调度_运行` 并切进 ring3 应用后，那次调用永远停在栈上，
   调度深度恒为 1；此后每次时钟中断再调 `调度_运行` 都被这道门挡回，什么也不做。
   于是"不让出的应用"永远无法被抢占，被它挡住的就绪任务（含睡醒的）永远跑不到。
   实测：14 秒内上下文切换恒为 2 次、就绪恒为 0。

   本函数不经过那道门：它自己窥视候选 → 判断是否更急 → 直接 上下文切换。
   在中断栈帧上保存的"当前上下文"是指向中断处理内部的 RSP，任务被重新调度时
   会从这里继续、走完中断返回路径，语义与普通的让出/抢占一致。 */
bool 调度_抢占点(void) {
    if (!调度已就绪) return false;
    uint32_t 核号 = 平台_当前核();
    if (!核号有效(核号)) return false;
    每核状态 *本核 = &全局调度器.核表[核号];
    任务控制块 *当前 = 本核->当前;
    if (!当前) return false;
    if (当前->任务号 >= 0x80000000U) return false;      /* 空闲任务不抢占 */
    if (全局调度器.抢占模式 == 2) return false;         /* 显式关闭抢占 */

    uint64_t 今微秒 = 取当前微秒();
    /* 【必须先扫到期唤醒】本核停在调度器里时，`调度_运行` 永远进不来，
       而 检查到期唤醒 只在 调度_运行 里调用 —— 于是睡着的任务永远不会被唤醒，
       抢占点也就永远没有候选（实测：就绪恒为 0、上下文切换恒为 2）。
       这里先扫一遍唤醒堆，把到期的任务放回就绪集合，再谈抢占。 */
    检查到期唤醒(核号);
    今微秒 = 取当前微秒();
    uint8_t 顺序[8];
    int 步数 = 候选顺序表(顺序);
    任务控制块 *候选 = NULL;
    for (int 序 = 0; 序 < 步数; 序++) {
        候选 = 窥视步(核号, 今微秒, 顺序[序]);
        if (候选) break;
    }
    if (!候选) return false;
    /* 窥视返回值持引用：判断完必须释放。
       注：曾在此加过"跑满片长就强制换人"的时间片判据，实测导致启动卡死
       （日志停在 [形态] 创建完成，init 任务与应用都没起来），已回退。
       真正的时间片抢占需要与 开跑微秒/片长 的单位口径一起核对，不宜在此临时叠加。 */
    bool 该抢 = (候选 != 当前) && 更急(候选, 当前, 核号);
    任务释放(候选);
    if (!该抢) return false;

    任务控制块 *下一 = 选择下一(核号, 今微秒);
    if (!下一 || 下一 == 当前) {
        if (下一) 任务释放(下一);
        return false;
    }
    /* 直接切换：源让位会把当前任务重新挂回就绪集合，激活至会接管 本核->当前 */
    上下文切换(核号, 当前, 下一);
    return true;
}

/* 【执行预算】截止点原先只有"周期/截止"，没有"这个周期里最多
   能跑多久"——于是硬实时的准入检查永远拿不到执行时（恒 0），任何任务都
   升不到硬实时。这里补上预算入口：周期由 调度_设截止 给出，执行时由本函数
   给出，两者齐了才允许设硬实时。 */
调度结果 调度_设预算(uint32_t 任务号, uint64_t 执行微秒) {
    if (!任务号 || 执行微秒 == 0) return 调度错_参数;
    哈希结果 查询结果 = 哈希查找(任务号);
    if (!查询结果.任务) return 调度错_未找到;
    任务控制块 *任务 = 查询结果.任务;
    中断态型 中断 = 平台_取中断();
    任务->截止点.执行时 = 执行微秒;
    if (任务->截止点.周期 && 任务->截止点.执行时 > 任务->截止点.周期)
        任务->截止点.执行时 = 任务->截止点.周期;   /* 预算不得超过周期 */
    平台_复中断(中断);
    任务释放(任务);
    return 调度成功;
}
调度结果 调度_设截止(uint32_t 任务号, uint64_t 截止微秒) {
    if (!任务号 || 截止微秒 == 0) return 调度错_参数;
    哈希结果 查询结果 = 哈希查找(任务号);
    if (!查询结果.任务) return 调度错_未找到;
    任务控制块 *任务 = 查询结果.任务;
    uint32_t 归属核号 = 任务->归属核;
    中断态型 中断 = 平台_取中断();
    int 所在核 = atomic_load_explicit(&任务->入队核, memory_order_acquire);
    if (所在核 >= 0) 任务移除(任务, (uint32_t)所在核);
    if (任务->策略 == 调度_硬实时 && 核号有效(归属核号) && 任务->截止点.周期 > 0) {
        每核状态 *账本核 = &全局调度器.核表[归属核号];
        uint32_t 利用率额度 = 硬实时利用率(任务->截止点.执行时, 任务->截止点.周期);
        if (账本核->硬实时利用率 >= 利用率额度) 账本核->硬实时利用率 -= 利用率额度;
        if (账本核->硬实时数 > 0) 账本核->硬实时数--;
    }
    任务->截止点.截止 = 取当前微秒() + 截止微秒;
    任务->截止点.周期   = 截止微秒;
    任务->策略 = 调度_软实时;
    任务->核亲和 = 任意核;
    if (所在核 >= 0) 任务入队(任务, (uint32_t)所在核);
    平台_复中断(中断);
    任务释放(任务);
    return 调度成功;
}
static 调度结果 加任务加锁(uint32_t 任务号, int 级, void (*入口)(void*), void *参数, uint64_t 能力);
调度结果 调度_建任务(uint32_t 任务号, int 级, void (*入口)(void*), void *参数) {
    中断态型 中断 = 平台_取中断();
    调度结果 结果 = 加任务加锁(任务号, 级, 入口, 参数, 平台_默认能力());
    平台_复中断(中断);
    return 结果;
}

/* 【接管当前执行流】把"正在运行的这段代码"登记成一个调度任务。
   用途：BSP 主线。原先主线不是任务，一旦它调用 调度_运行 切进应用，那次调用
   就永远停在栈上，调度深度恒为 1 —— 之后所有 调度_运行 都被防嵌套门挡回，
   只有 抢占点 还能切。这导致：睡眠任务等不到唤醒、多常驻任务时启动极慢。
   接管之后，主线的上下文保存在自己的 TCB 里，调度器可以切走再切回，
   深度在每次调用后归零，调度恢复正常。
   注意：不分配新栈（就用当前栈），上下文栈针在第一次被切走时由
   架构上下文切换 填入。 */
int 调度_接管当前(uint32_t 任务号, int 级)
{
    if (!任务号 || 级 < 0 || 级 >= 默认档位数) return 调度错_参数;
    uint32_t 核号 = 平台_当前核();
    if (!核号有效(核号)) return 调度错_参数;
    每核状态 *本核 = &全局调度器.核表[核号];
    /* 允许从空闲任务接管：调度初始化后 本核->当前 通常是空闲任务（任务号 ≥
       0x80000000），它代表"内核主线/无任务"，正是要被主线接管的那一个。
       若当前是真正的用户任务则拒绝，避免把别人的执行流顶掉。 */
    if (本核->当前 && 本核->当前->任务号 < 0x80000000U) return 调度错_已存在;

    任务控制块 *任务 = 调度分配(sizeof(任务控制块));
    if (!任务) return 调度错_无内存;
    调度清零(任务, sizeof(任务控制块));
    任务->能力位 = 平台_默认能力();
    任务->入队级 = -1;
    atomic_init(&任务->入队核, -1);
    atomic_init(&任务->引用数, 1);

    uint32_t 哈希下标 = 每核哈希号(任务号, 全局调度器.哈希桶数);
    自旋获取(&全局调度器.创建锁);
    哈希结果 既有 = 哈希查找(任务号);
    if (既有.任务) {
        自旋释放(&全局调度器.创建锁);
        任务释放(既有.任务);
        调度释放(任务);
        return 调度错_已存在;
    }
    自旋获取(&本核->哈希表[哈希下标].锁);
    任务->任务号 = 任务号; 任务->组号 = 任务号;
    任务->静态级 = 级; 任务->调制级 = 级;
    任务->基础片长 = 最小片长 + (最大片长 - 最小片长)
                    * (默认档位数 - 1 - 级) / (默认档位数 - 1);
    任务->片长 = 任务->基础片长;
    任务->策略 = 调度_公平;
    任务->核亲和 = 任意核; 任务->运行核 = 0xFFFFFFFF;
    归属初始化(任务, 核号);
    任务->相位环.头 = (uint64_t)(任务号 % 65536) * 黄金角Q15;
    任务->相位环.尾 = 任务->相位环.头;
    任务->相位步长 = 相位步长(任务号, 级);
    任务->桶链 = 本核->哈希表[哈希下标].头;
    本核->哈希表[哈希下标].头 = 任务;
    自旋释放(&本核->哈希表[哈希下标].锁);
    自旋释放(&全局调度器.创建锁);

    atomic_store(&任务->状态, 任务运行);
    /* 空闲任务若正被当作"当前"，先把它的运行数收回，再让主线接管。 */
    if (本核->当前 && 本核->当前->任务号 >= 0x80000000U
        && atomic_load(&本核->运行数) > 0)
        atomic_fetch_sub(&本核->运行数, 1);
    本核->当前 = 任务;
    atomic_fetch_add(&本核->运行数, 1);
    if (任务号 < 0x80000000U) atomic_fetch_add(&全局调度器.任务数, 1);
    return 调度成功;
}

调度结果 调度_建任务_带能力(uint32_t 任务号, int 级, void (*入口)(void*), void *参数, uint64_t 能力) {
    中断态型 中断 = 平台_取中断();
    调度结果 结果 = 加任务加锁(任务号, 级, 入口, 参数, 能力);
    平台_复中断(中断);
    return 结果;
}

uint64_t 任务能力位(任务控制块 *任务)        { return 任务 ? 任务->能力位 : 0; }
static 调度结果 加任务加锁(uint32_t 任务号, int 级, void (*入口)(void*), void *参数, uint64_t 能力) {
    if (!任务号 || 级 < 0 || 级 >= 默认档位数) return 调度错_参数;
    任务控制块 *任务 = 调度分配(sizeof(任务控制块));
    if (!任务) return 调度错_无内存;
    调度清零(任务, sizeof(任务控制块));
    任务->能力位 = 能力;
    任务->入队级 = -1;
    atomic_init(&任务->入队核, -1);
    atomic_init(&任务->引用数, 1);
    uint32_t 归处 = 平台_当前核();
    if (!核号有效(归处)) { 调度释放(任务); return 调度错_参数; }
    每核状态 *归处核 = &全局调度器.核表[归处];
    uint32_t 哈希下标 = 每核哈希号(任务号, 全局调度器.哈希桶数);
    自旋获取(&全局调度器.创建锁);
    哈希结果 既有 = 哈希查找(任务号);
    if (既有.任务) {
        自旋释放(&全局调度器.创建锁);
        任务释放(既有.任务);
        调度释放(任务);
        return 调度错_已存在;
    }
    自旋获取(&归处核->哈希表[哈希下标].锁);
    任务->任务号 = 任务号; 任务->组号 = 任务号; 任务->静态级 = 级; 任务->调制级 = 级;
    任务->入口 = 入口; 任务->入口参数 = 参数;
    任务->基础片长 = 最小片长 + (最大片长 - 最小片长)
                    * (默认档位数 - 1 - 级) / (默认档位数 - 1);
    任务->片长 = 任务->基础片长;
    任务->虚时 = 0;
    任务->开跑微秒 = 0;
    任务->公平截止 = 0;
    任务->策略 = 调度_公平;
    任务->核亲和 = 任意核; 任务->运行核 = 0xFFFFFFFF; 归属初始化(任务, 归处);
    任务->相位环.头 = (uint64_t)(任务号 % 65536) * 黄金角Q15;
    任务->相位环.尾 = 任务->相位环.头;
    任务->相位步长 = 相位步长(任务号, 级);
    任务->桶链 = 归处核->哈希表[哈希下标].头;
    归处核->哈希表[哈希下标].头 = 任务;
    自旋释放(&归处核->哈希表[哈希下标].锁);
    自旋释放(&全局调度器.创建锁);
    if (任务号 < 0x80000000U) {
        atomic_fetch_add(&全局调度器.任务数, 1);
        档位自适应();
    }
    uint32_t 目标核 = 解析目标核(任务);
    atomic_store(&任务->状态, 任务就绪);
    任务入队(任务, 目标核);
    if (目标核 != 归处) 平台_发核间(目标核);
    return 调度成功;
}
调度结果 调度_实时准入(uint32_t 任务号, int 策略, uint64_t 周期微秒, uint64_t 执行微秒) {
    if (!任务号 || 策略 < 调度_公平 || 策略 > 调度_硬实时)
        return 调度错_参数;
    if (策略 != 调度_公平 && (周期微秒 == 0 || 执行微秒 == 0 || 执行微秒 > 周期微秒))
        return 调度错_参数;
    uint32_t 利用率 = 0;
    if (策略 != 调度_公平) 利用率 = 硬实时利用率(执行微秒, 周期微秒);
    哈希结果 查询结果 = 哈希查找(任务号);
    if (!查询结果.任务) return 调度错_未找到;
    任务控制块 *任务 = 查询结果.任务;
    uint32_t 归属核号 = 任务->归属核;
    if (!核号有效(归属核号)) { 任务释放(任务); return 调度错_参数; }
    每核状态 *本核 = &全局调度器.核表[归属核号];
    中断态型 中断 = 平台_取中断();
    int 原本硬实时 = (任务->策略 == 调度_硬实时);
    uint32_t 旧利用率 = 0;
    int 旧已计入 = 0;
    if (原本硬实时 && 任务->截止点.周期 > 0) {
        旧利用率 = 硬实时利用率(任务->截止点.执行时, 任务->截止点.周期);
        if (本核->硬实时利用率 >= 旧利用率) 本核->硬实时利用率 -= 旧利用率;
        if (本核->硬实时数 > 0) 本核->硬实时数--;
        旧已计入 = 1;
    }
    if (策略 == 调度_硬实时) {
        if (本核->硬实时利用率 + 利用率 > 硬实时利用率上限) {
            本核->硬实时利用率 += 旧利用率;
            if (旧已计入) 本核->硬实时数++;
            平台_复中断(中断); 任务释放(任务);
            return 调度错_准入;
        }
        本核->硬实时利用率 += 利用率; 本核->硬实时数++;
    }
    int 所在核 = atomic_load_explicit(&任务->入队核, memory_order_acquire);
    if (所在核 >= 0) 任务移除(任务, (uint32_t)所在核);
    任务->策略 = (uint8_t)策略;
    if (策略 != 调度_公平) {
        任务->截止点.周期 = 周期微秒;
        任务->截止点.执行时   = 执行微秒;
        任务->截止点.截止 = 取当前微秒() + 周期微秒;
    }
    任务->核亲和 = (策略 == 调度_硬实时) ? 归属核号 : 任意核;
    if (策略 == 调度_硬实时) 归属设置(任务, 归属核号);
    if (所在核 >= 0) 任务入队(任务, (策略 == 调度_硬实时) ? 归属核号 : (uint32_t)所在核);
    平台_复中断(中断);
    任务释放(任务);
    return 调度成功;
}
调度结果 调度_设策略(uint32_t 任务号, int 策略) {
    if (!任务号 || 策略 < 调度_公平 || 策略 > 调度_硬实时)
        return 调度错_参数;
    哈希结果 查询结果 = 哈希查找(任务号);
    if (!查询结果.任务) return 调度错_未找到;
    任务控制块 *任务 = 查询结果.任务;
    uint32_t 归属核号 = 任务->归属核;
    if (!核号有效(归属核号)) { 任务释放(任务); return 调度错_参数; }
    每核状态 *本核 = &全局调度器.核表[归属核号];
    中断态型 中断 = 平台_取中断();
    if (策略 == 调度_硬实时 && 任务->策略 != 调度_硬实时) {
        if (任务->截止点.周期 == 0 || 任务->截止点.执行时 == 0) {
            平台_复中断(中断); 任务释放(任务); return 调度错_参数;
        }
        uint32_t 利用率额度 = 硬实时利用率(任务->截止点.执行时, 任务->截止点.周期);
        if (本核->硬实时利用率 + 利用率额度 > 硬实时利用率上限) { 平台_复中断(中断); 任务释放(任务); return 调度错_准入; }
        本核->硬实时利用率 += 利用率额度; 本核->硬实时数++;
    } else if (任务->策略 == 调度_硬实时 && 策略 != 调度_硬实时) {
        if (任务->截止点.周期 > 0) {
            uint32_t 利用率额度 = 硬实时利用率(任务->截止点.执行时, 任务->截止点.周期);
            if (本核->硬实时利用率 >= 利用率额度) 本核->硬实时利用率 -= 利用率额度;
            if (本核->硬实时数 > 0) 本核->硬实时数--;
        }
    }
    int 所在核 = atomic_load_explicit(&任务->入队核, memory_order_acquire);
    if (所在核 >= 0) 任务移除(任务, (uint32_t)所在核);
    任务->策略 = (uint8_t)策略;
    任务->核亲和 = (策略 == 调度_硬实时) ? 归属核号 : 任意核;
    if (策略 == 调度_硬实时) 归属设置(任务, 归属核号);
    if (所在核 >= 0) 任务入队(任务, (策略 == 调度_硬实时) ? 归属核号 : (uint32_t)所在核);
    平台_复中断(中断);
    任务释放(任务);
    return 调度成功;
}
/* 【片长请求】借鉴 EEVDF 的"片长请求"语义（自研实现，不使用其代码）：
   任务可以声明自己希望每次被调度跑多少拍。公平截止 原本就优先采用
   任务->片长 作为请求值（见 公平截止），这里补上"让任务能声明"的入口。
   短片长 = 更早的虚拟截止 = 更频繁但更短地获得 CPU，适合延迟敏感任务；
   长片长 = 更少被打断，适合吞吐型任务。 */
调度结果 调度_设片长请求(uint32_t 任务号, uint32_t 拍数) {
    if (!任务号 || 拍数 == 0) return 调度错_参数;
    if (拍数 > 最大片长) 拍数 = 最大片长;
    哈希结果 查询结果 = 哈希查找(任务号);
    if (!查询结果.任务) return 调度错_未找到;
    任务控制块 *任务 = 查询结果.任务;
    int 所在核 = atomic_load_explicit(&任务->入队核, memory_order_acquire);
    中断态型 中断 = 平台_取中断();
    任务->基础片长 = 拍数;
    任务->片长 = 拍数;
    任务->片长已请求 = 1;
    /* 已在队则重排，让新的虚拟截止立刻生效 */
    if (所在核 >= 0 && (uint32_t)所在核 < 全局调度器.核数) {
        任务移除(任务, (uint32_t)所在核);
        任务入队(任务, (uint32_t)所在核);
    }
    平台_复中断(中断);
    任务释放(任务);
    return 调度成功;
}
/* 【任务统计】三个只读计数，供诊断与压测使用（借鉴 schedStat 思路） */
uint32_t 调度_任务切换数(uint32_t 任务号) {
    哈希结果 查询结果 = 哈希查找(任务号);
    uint32_t 值 = 查询结果.任务 ? 查询结果.任务->切换次数 : 0;
    if (查询结果.任务) 任务释放(查询结果.任务);
    return 值;
}
uint64_t 调度_任务运行微秒(uint32_t 任务号) {
    哈希结果 查询结果 = 哈希查找(任务号);
    uint64_t 值 = 查询结果.任务 ? 查询结果.任务->累计运行微秒 : 0;
    if (查询结果.任务) 任务释放(查询结果.任务);
    return 值;
}
uint64_t 调度_任务等待微秒(uint32_t 任务号) {
    哈希结果 查询结果 = 哈希查找(任务号);
    uint64_t 值 = 查询结果.任务 ? 查询结果.任务->累计等待微秒 : 0;
    if (查询结果.任务) 任务释放(查询结果.任务);
    return 值;
}
调度结果 调度_实时报违约(uint32_t 任务号) {
    if (!任务号) return 调度错_参数;
    哈希结果 查询结果 = 哈希查找(任务号);
    if (!查询结果.任务) return 调度错_未找到;
    任务控制块 *任务 = 查询结果.任务;
    if (任务->策略 != 调度_软实时) {
        任务释放(任务);
        return 调度错_参数;
    }
    中断态型 中断 = 平台_取中断();
    uint8_t 新违约数 = (uint8_t)(任务->违约数 + 1);
    if (新违约数 >= 实时违约上限) {
        int 所在核 = atomic_load_explicit(&任务->入队核, memory_order_acquire);
        if (所在核 >= 0) 任务移除(任务, (uint32_t)所在核);
        任务->策略 = 调度_公平;
        任务->违约数 = 0;
        if (所在核 >= 0) 任务入队(任务, (uint32_t)所在核);
    } else {
        任务->违约数 = 新违约数;
    }
    平台_复中断(中断);
    任务释放(任务);
    return 调度成功;
}
调度结果 调度_删任务(uint32_t 任务号) {
    uint32_t 归处 = 0xFFFFFFFF;
    哈希结果 查询结果 = { .核 = 0xFFFFFFFF, .任务 = NULL, .链位 = NULL };
    if (任务号 >= 0x80000000U) {
        归处 = 任务号 - 0x80000000U;
        if (归处 >= 全局调度器.核数) return 调度错_未找到;
    } else {
        查询结果 = 哈希查找(任务号);
        if (!查询结果.任务) return 调度错_未找到;
        归处 = 查询结果.核;
    }
    每核状态 *本核 = &全局调度器.核表[归处];
    uint32_t 哈希下标 = 每核哈希号(任务号, 全局调度器.哈希桶数);
    自旋获取(&本核->哈希表[哈希下标].锁);
    任务控制块 *任务 = 本核->哈希表[哈希下标].头;
    任务控制块 **链位 = &本核->哈希表[哈希下标].头;
    while (任务 && 任务->任务号 != 任务号) { 链位 = &任务->桶链; 任务 = 任务->桶链; }
    if (!任务) {
        自旋释放(&本核->哈希表[哈希下标].锁);
        if (查询结果.任务) 任务释放(查询结果.任务);
        return 调度错_未找到;
    }
    if (atomic_load_explicit(&本核->空闲任务, memory_order_acquire) == 任务) {
        自旋释放(&本核->哈希表[哈希下标].锁);
        if (查询结果.任务) 任务释放(查询结果.任务);
        return 调度错_参数;
    }
    中断态型 中断 = 平台_取中断();
    if (atomic_load(&任务->状态) == 任务空) {
        自旋释放(&本核->哈希表[哈希下标].锁);
        平台_复中断(中断);
        if (查询结果.任务) 任务释放(查询结果.任务);
        return 调度错_未找到;
    }
    *链位 = 任务->桶链;
    自旋释放(&本核->哈希表[哈希下标].锁);
    if (任务->等待归属 != 等待无 && 任务->等待体) {
        自旋获取(&全局调度器.同步锁);
        if (任务->等待归属 != 等待无 && 任务->等待体) {
            struct 可等实体 *等待实体 = 任务->等待体;
            任务->等待归属 = 等待无;
            任务->等待体 = NULL;
            等待链摘除(等待实体, 任务);
        }
        自旋释放(&全局调度器.同步锁);
    }
    任务状态 当前状态 = atomic_load(&任务->状态);
    if (当前状态 == 任务空) {
        平台_复中断(中断);
        if (查询结果.任务) 任务释放(任务);
        return 调度错_未找到;
    }
    if (当前状态 == 任务就绪) {
        if (!状态交换(任务, 任务就绪, 任务空)) {
            平台_复中断(中断);
            if (查询结果.任务) 任务释放(任务);
            return 调度错_未找到;
        }
    } else if (!状态交换(任务, 当前状态, 任务空)) {
        平台_复中断(中断);
        if (查询结果.任务) 任务释放(任务);
        return 调度错_未找到;
    }
    任务移除(任务, 归处);
    atomic_fetch_sub(&全局调度器.任务数, 1);
    档位自适应();
    if (任务->策略 == 调度_硬实时 && 任务->截止点.周期 > 0
        && 核号有效(任务->归属核)) {
        每核状态 *账本核 = &全局调度器.核表[任务->归属核];
        uint32_t 利用率额度 = 硬实时利用率(任务->截止点.执行时, 任务->截止点.周期);
        if (账本核->硬实时利用率 >= 利用率额度) 账本核->硬实时利用率 -= 利用率额度;
        if (账本核->硬实时数 > 0) 账本核->硬实时数--;
        任务->策略 = 调度_公平;
    }
    截止队移除(任务, 归处);
    平台_复中断(中断);
    if (查询结果.任务) 任务释放(任务);
    任务释放(任务);
    return 调度成功;
}
void 调度_睡眠(uint32_t 拍数) {
    uint32_t 核号 = 平台_当前核();
    if (!核号有效(核号)) return;
    每核状态 *本核 = &全局调度器.核表[核号];
    任务控制块 *当前任务 = 本核->当前;
    if (!当前任务) return;
    uint32_t 拍微秒 = 本核->拍间隔微秒 ? 本核->拍间隔微秒 : 1000;
    当前任务->醒时 = 取当前微秒() + (uint64_t)拍数 * 拍微秒;
    中断态型 中断 = 平台_取中断();
#ifndef USERLAND_TEST
    当前任务->待返中断 = true;
#endif
    bool 已排 = 唤醒堆插入(&本核->唤醒堆, 当前任务, 当前任务->醒时);
    if (已排) {
        当前任务->在唤醒堆 = true;
        任务引用(当前任务);
        atomic_fetch_add_explicit(&睡眠_插入数, 1, memory_order_relaxed);
    } else {
        atomic_fetch_add_explicit(&睡眠_插入失败数, 1, memory_order_relaxed);
    }
    /* 【入睡即摘队】睡眠任务不应留在任何就绪容器里。
       公平任务被派发时已从队列弹出，所以原先没暴露；软实时任务的容器是
       截止队，睡着后若仍在队伍中，选择下一 会反复选中它、CAS(睡眠→运行)
       失败、走蒸发兜底，把其它任务（含应用启动任务）饿死。
       实测：软实时 + 500ms 睡眠的内存巡检任务会让应用进不了 ring3。 */
    /* 【为什么这里不摘队】曾经加过"入睡前 任务移除"，理由是
       "睡眠任务不该留在容器里"。测试台证伪：运行中的任务 入队核 可能是
       上一次入队的陈旧值（派发时已从队列弹出，但没有清零），硬摘会把它从
       并不存在的容器里移除，入队级被清成 -1、在盘 仍为 1，两个任务同时
       卡在"状态=就绪、容器=三色轮、入队级=-1"，公平任务 10 秒后停在
       998/2000。
       结论：被派发的任务本来就不在容器里，睡眠无需摘队。 */
    (void)0;
    bool 已睡 = 状态交换(当前任务, 任务运行, 已排 ? 任务睡眠 : 任务让出);
#ifndef USERLAND_TEST
    if (!已排) 当前任务->待返中断 = false;
#endif
    平台_复中断(中断);
    if (!已睡) {
#ifndef USERLAND_TEST
        当前任务->待返中断 = false;
#endif
#ifdef USERLAND_TEST
        swapcontext(&当前任务->协程上下文, &本核->调度上下文);
#endif
        return;
    }
    虚时挂起(当前任务);
#ifdef USERLAND_TEST
    swapcontext(&当前任务->协程上下文, &本核->调度上下文);
#else
    void *调度栈针 = 当前任务->返还栈针 ? *(void **)当前任务->返还栈针 : NULL;
    if (调度栈针) 架构上下文切换(&当前任务->上下文栈针, 调度栈针);
    当前任务->待返中断 = false;
#endif
}
void 调度_睡眠毫秒(uint32_t 毫秒) {
    uint32_t 核号 = 平台_当前核();
    if (!核号有效(核号)) return;
    if (毫秒 == 0) return;
    每核状态 *本核 = &全局调度器.核表[核号];
    uint32_t 拍微秒 = 本核->拍间隔微秒 ? 本核->拍间隔微秒 : 1000;
    uint64_t 总微秒 = (uint64_t)毫秒 * 1000ull;
    uint32_t 拍数 = (uint32_t)((总微秒 + 拍微秒 - 1) / 拍微秒);
    调度_睡眠(拍数);
}
static inline void 唤醒抢占(任务控制块 *被醒, uint32_t 目标) {
    if (目标 >= 全局调度器.核数) return;
    每核状态 *目标核 = &全局调度器.核表[目标];
    任务控制块 *在场任务 = atomic_load_explicit((_Atomic(任务控制块 *) *)&目标核->当前, memory_order_relaxed);
    if (!在场任务 || 在场任务->任务号 >= 0x80000000U || 被醒->调制级 < 在场任务->调制级) {
        平台_发核间(目标);
        return;
    }
    if (被醒->策略 == 调度_公平 && 在场任务->策略 == 调度_公平) {
        uint64_t 醒截止 = 被醒->公平截止 ? 被醒->公平截止
                                          : 公平截止(被醒, 目标);
        uint64_t 现截止 = 在场任务->公平截止 ? 在场任务->公平截止
                                        : 公平截止(在场任务, 目标);
        if (公平抢占判定(现截止, 醒截止, 被醒))
            平台_发核间(目标);
    }
}
调度结果 调度_唤醒(uint32_t 任务号) {
    哈希结果 查询结果 = 哈希查找(任务号);
    if (!查询结果.任务) return 调度错_未找到;
    if (!状态交换(查询结果.任务, 任务睡眠, 任务就绪)) {
        任务释放(查询结果.任务);
        return 调度错_参数;
    }
    查询结果.任务->在唤醒堆 = false;
    uint64_t 当前微秒 = 取当前微秒();
    唤醒提权(查询结果.任务, (当前微秒 > 查询结果.任务->醒时) ? (当前微秒 - 查询结果.任务->醒时) : 0);
    uint32_t 目标核 = 唤醒目标核(查询结果.任务, false);
    任务入队(查询结果.任务, 目标核);
    唤醒抢占(查询结果.任务, 目标核);
    任务释放(查询结果.任务);
    return 调度成功;
}
static inline void 让出滚截止(任务控制块 *任务) {
    if (任务->策略 != 调度_公平 && 任务->截止点.周期 > 0)
        任务->截止点.截止 = 取当前微秒() + 任务->截止点.周期;
}
void 调度_让出(void) {
    uint32_t 核号 = 平台_当前核();
    if (!核号有效(核号)) return;
    每核状态 *本核 = &全局调度器.核表[核号];
    任务控制块 *当前任务 = 本核->当前;
    if (!当前任务) return;
#ifndef USERLAND_TEST
    if (当前任务->任务号 < 0x80000000U) {
        检查到期唤醒(核号);
        if (!核有候选(本核)) {
#ifndef AURA_YIELD_STEAL_OFF
            任务控制块 *窃得 = 窃取任务(核号);
            if (窃得) {
                任务入队(窃得, 核号);
                任务释放(窃得);
            } else
#endif
            {
                让出滚截止(当前任务);
                atomic_fetch_add_explicit(&本核->调度拍, 1, memory_order_relaxed);
                return;
            }
        }
    }
#endif
    if (!状态交换(当前任务, 任务运行, 任务让出)) {
#ifdef USERLAND_TEST
        swapcontext(&当前任务->协程上下文, &本核->调度上下文);
#endif
        return;
    }
    让出滚截止(当前任务);
#ifdef USERLAND_TEST
    swapcontext(&当前任务->协程上下文, &本核->调度上下文);
#else
    void *调度栈针 = 当前任务->返还栈针 ? *(void **)当前任务->返还栈针 : NULL;
    if (调度栈针) 架构上下文切换(&当前任务->上下文栈针, 调度栈针);
#endif
}
调度结果 调度_设亲和(uint32_t 任务号, uint32_t 核号) {
    if (核号 >= 全局调度器.核数 && 核号 != 任意核) return 调度错_参数;
    哈希结果 查询结果 = 哈希查找(任务号);
    if (!查询结果.任务) return 调度错_未找到;
    if (查询结果.任务->策略 == 调度_硬实时 && 核号 != 任意核
        && 核号 != 查询结果.任务->归属核) { 任务释放(查询结果.任务); return 调度错_参数; }
    查询结果.任务->核亲和 = (查询结果.任务->策略 == 调度_硬实时 && 核号 == 任意核)
                       ? 查询结果.任务->归属核 : 核号;
    if (atomic_load(&查询结果.任务->状态) == 任务就绪
        && atomic_load_explicit(&查询结果.任务->入队核, memory_order_acquire) >= 0) {
        uint32_t 源核 = (uint32_t)atomic_load_explicit(&查询结果.任务->入队核, memory_order_acquire);
        uint32_t 至核 = (核号 == 任意核) ? 查询结果.任务->放置核 : 核号;
        if (至核 >= 全局调度器.核数) 至核 = 0;
        if (源核 != 至核) {
            任务移除(查询结果.任务, 源核);
            任务入队(查询结果.任务, 至核);
        }
    }
    任务释放(查询结果.任务);
    return 调度成功;
}

int 调度_设模块身份(uint32_t 任务号, uint16_t 模块号)
{
    哈希结果 查询 = 哈希查找(任务号);
    if (!查询.任务) return -1;
    查询.任务->模块身份 = 模块号;
    任务释放(查询.任务);
    return 0;
}

调度结果 调度_设优先级(uint32_t 任务号, int 级) {
    if (级 < 0) 级 = 0;
    if (级 >= 默认档位数) 级 = 默认档位数 - 1;
    哈希结果 查询结果 = 哈希查找(任务号);
    if (!查询结果.任务) return 调度错_未找到;
    if (查询结果.任务->任务号 >= 0x80000000U) {
        任务释放(查询结果.任务);
        return 调度错_参数;
    }
    uint32_t 活跃档位 = 有效档位();
    if (atomic_load(&查询结果.任务->状态) == 任务就绪
        && atomic_load_explicit(&查询结果.任务->入队核, memory_order_acquire) >= 0) {
        uint32_t 所在核 = (uint32_t)atomic_load_explicit(&查询结果.任务->入队核, memory_order_acquire);
        任务移除(查询结果.任务, 所在核);
        查询结果.任务->静态级 = 级;
        查询结果.任务->调制级 = 动态档位(查询结果.任务, 活跃档位);
        任务入队(查询结果.任务, 所在核);
    } else {
        查询结果.任务->静态级 = 级;
        查询结果.任务->调制级 = 动态档位(查询结果.任务, 活跃档位);
    }
    任务释放(查询结果.任务);
    return 调度成功;
}
static void 部分释放(uint32_t 已毕核) {
    for (uint32_t 核号 = 0; 核号 < 已毕核; 核号++) {
        每核状态 *本核 = &全局调度器.核表[核号];
        if (本核->队列) { 调度释放(本核->队列); 本核->队列 = NULL; }
        for (int 策略序 = 调度_公平; 策略序 <= 调度_硬实时; 策略序++) {
            表盘集 *盘集 = &本核->表盘[策略序];
            for (uint32_t 圆下标 = 0; 圆下标 < 盘集->圆数; 圆下标++) {
                if (盘集->表盘[圆下标].槽) {
                    调度释放(盘集->表盘[圆下标].槽);
                    盘集->表盘[圆下标].槽 = NULL;
                }
            }
            盘集->圆数 = 0;
        }
        if (本核->三色轮.槽)  { 调度释放(本核->三色轮.槽);  本核->三色轮.槽  = NULL; }
        if (本核->三色轮.位图) { 调度释放(本核->三色轮.位图); 本核->三色轮.位图 = NULL; }
        if (本核->哈希表) { 调度释放(本核->哈希表); 本核->哈希表 = NULL; }
    }
    if (全局调度器.核表) { 调度释放(全局调度器.核表); 全局调度器.核表 = NULL; }
    全局调度器.核数 = 0;
}
/* 堆预算：核数 × 每核容量 + 静态任务槽 + 16B/对象的碎片余量，一次算定 */
static size_t 规划堆(void) {
    /* 每核对象数：状态 1 + 就绪队列（每档 1）+ 空闲 TCB 1 + 唤醒堆块 2 + 哈希桶 N */
    size_t 每核对象数 = 1 + (size_t)全局调度器.档位数 + 1 + 2 + (size_t)每核哈希桶数;
    size_t 每核字节数 = sizeof(每核状态)
                      + (size_t)全局调度器.档位数 * sizeof(就绪队列)
                      + sizeof(任务控制块)
                      + 2 * sizeof(唤醒堆块)
                      + (size_t)每核哈希桶数 * sizeof(每核哈希桶);
    if (全局调度器.用表盘) {
        每核字节数 += (size_t)(表盘公平槽数 + 表盘软槽数 + 表盘硬槽数)
                    * 表盘每类圆数 * sizeof(任务控制块 *);
        每核对象数 += (size_t)3 * 表盘每类圆数;
    }
    if (全局调度器.用三色) {
        每核字节数 += (size_t)三色槽数 * sizeof(任务控制块 *)
                    + (size_t)((三色槽数 + 63) / 64) * sizeof(uint64_t);
        每核对象数 += 2;
    }
    size_t 对象数 = (size_t)全局调度器.核数 * 每核对象数 + (size_t)静态任务数 * 3 + 1;
    size_t 字节   = (size_t)全局调度器.核数 * 每核字节数
                  + (size_t)静态任务数 * (sizeof(任务控制块)
                       + sizeof(截止节点) + sizeof(延迟释放节点));
#ifdef USERLAND_TEST
    字节   += (size_t)静态任务数 * (size_t)任务栈容量;
    对象数 += (size_t)静态任务数;
#endif
    return 字节 + 16 * 对象数;
}
/* 单核初始化：队列、位图、锁、计数器、唤醒堆、容器、哈希表；任一失败返回 false */
static bool 建核(uint32_t 核号) {
    每核状态 *本核 = &全局调度器.核表[核号];
    本核->核号 = 核号;
    {
        uint32_t 拍隔 = 平台_拍间隔();
        本核->拍间隔微秒 = 拍隔 ? 拍隔 : 1000;
    }
    if (核号 == 0 && 本核->拍间隔微秒 > 1000u)
        fprintf(stderr, "[SCHED WARN] 拍=%uus > 最小粒度微秒=%u：公平粒度被锁死在 1 个 拍，"
                        "达不到 目标周期微秒=%u 的目标。与 Aura公平调度 对齐请把时钟提到 >=1000Hz(<=1000us)。\n",
                本核->拍间隔微秒, (unsigned)最小粒度微秒, (unsigned)目标周期微秒);
    本核->档位数 = 全局调度器.档位数;
    本核->队列 = 调度分配(全局调度器.档位数 * sizeof(就绪队列));
    if (!本核->队列) {
        fprintf(stderr, "[SCHED] CPU%u 就绪队列分配失败，调度_初始化 中止\n", 核号);
        return false;
    }
    for (int 档位 = 0; 档位 < 全局调度器.档位数; 档位++) 调度锁初始化(&本核->队列[档位].锁);
    for (int 字下标 = 0; 字下标 < 位图字数; 字下标++) atomic_init(&本核->档位位图.字[字下标], 0);
    调度锁初始化(&本核->锁);
    atomic_init(&本核->就绪数, 0);
    atomic_init(&本核->运行数, 0);
    atomic_init(&本核->静档种数, 0);
    for (int 档位 = 0; 档位 < 64; 档位++) atomic_init(&本核->静档计数[档位], 0);
    唤醒堆初始化(&本核->唤醒堆);
    截止队初始化(核号);
    公平初始化(核号);
    if (全局调度器.用表盘) {
        bool 表盘可建 = 表盘集初始化(&本核->表盘[调度_公平], 表盘公平槽数, 表盘量子公平);
        表盘可建 &= 表盘集初始化(&本核->表盘[调度_软实时], 表盘软槽数, 表盘量子软);
        表盘可建 &= 表盘集初始化(&本核->表盘[调度_硬实时], 表盘硬槽数, 表盘量子硬);
        if (!表盘可建) {
            fprintf(stderr, "[SCHED] CPU%u 表盘初始化失败，调度_初始化 中止\n", 核号);
            return false;
        }
    }
    if (全局调度器.用三色) {
        if (!虚轮初始化(&本核->三色轮, 0, 三色槽数)) {
            fprintf(stderr, "[SCHED] CPU%u 三色圆初始化失败，调度_初始化 中止\n", 核号);
            return false;
        }
        本核->三色粒度[三色红] = 实时粒度;
        本核->三色粒度[三色绿] = 实时粒度;
        本核->三色粒度[三色蓝] = 虚拟轮粒度;
    }
    本核->哈希表 = 调度分配(全局调度器.哈希桶数 * sizeof(每核哈希桶));
    if (!本核->哈希表) {
        fprintf(stderr, "[SCHED] CPU%u 哈希表分配失败，调度_初始化 中止\n", 核号);
        return false;
    }
    for (uint32_t 桶号 = 0; 桶号 < 全局调度器.哈希桶数; 桶号++) {
        本核->哈希表[桶号].头 = NULL;
        调度锁初始化(&本核->哈希表[桶号].锁);
    }
    return true;
}
void 调度_初始化(uint32_t 核总数, uint16_t 档数, uint32_t 旗标) {
    调度清零(&全局调度器, sizeof(全局调度器));
    调度后端 = 后端未建;
    if (!平台_时基为真())
        fprintf(stderr, "[SCHED WARN] 平台_取微秒 未覆盖为真实时钟(HPET/TSC)，"
                        "正在使用内置计数器时间源——多核语义已加原子保护，但时间非真实，"
                        "实时/延迟相关行为不可信。请在平台层覆盖 平台_取微秒 与 平台_时基为真。\n");
    if (核总数 == 0) 核总数 = 平台_探测核();
    if (核总数 == 0 || 核总数 > (uint32_t)调度核数上限) {
        fprintf(stderr, "[SCHED] 核数非法(核总数=%u, 上限 %u)，调度_初始化 中止\n",
                核总数, (unsigned)调度核数上限);
        return;
    }
    uint32_t 初档 = 档数 > 0 ? 档数 : 默认档位数;
    if (初档 > (uint32_t)档位上限) {
        fprintf(stderr, "[SCHED] 档数 %u 超出上限 %u，调度_初始化 中止\n",
                初档, (unsigned)档位上限);
        return;
    }
    全局调度器.核数 = 核总数;
    全局调度器.哈希桶数 = 每核哈希桶数;
    全局调度器.档位数 = 档位上限;
    atomic_store(&全局调度器.有效档位数, 初档);
    位图档字数 = (档位上限 + 63) / 64;
    if (旗标 & 调度旗_截止)      全局调度器.用截止 = true;
    if (旗标 & 调度旗_省电) 全局调度器.用省电 = true;
    if (旗标 & 调度旗_表盘)     全局调度器.用表盘 = true;
    if (旗标 & (调度旗_旧虚轮 | 调度旗_三色)) 全局调度器.用三色 = true;
    if (!全局调度器.用表盘 && !全局调度器.用三色) 全局调度器.用三色 = true;
    if (全局调度器.用表盘 && 全局调度器.用三色) {
        全局调度器.用三色 = false;
        fprintf(stderr, "[SCHED] 配置同时请求 DIAL 与 TRICOLOR：已归一为"
                        "「表盘唯一容器」(两开关互斥, 表盘开关优先)\n");
    }
    调度锁初始化(&全局调度器.同步锁);
    调度锁初始化(&全局调度器.创建锁);
    调度锁初始化(&全局调度器.域锁);
    for (uint32_t 组序号 = 0; 组序号 < 调度组上限; 组序号++) 调度锁初始化(&全局调度器.调度组表[组序号].锁);
    size_t 堆字节 = 规划堆();
    if (!调度堆建立(堆字节)) {
        fprintf(stderr, "[SCHED] 分配后端建立失败(核数=%u, %zu字节)，调度_初始化 中止\n",
                全局调度器.核数, 堆字节);
        全局调度器.核数 = 0;
        return;
    }
    全局调度器.核表 = 调度分配(全局调度器.核数 * sizeof(每核状态));
    if (!全局调度器.核表) {
        fprintf(stderr, "[SCHED] 每核状态 分配失败(核数=%u)，调度_初始化 中止\n",
                全局调度器.核数);
        全局调度器.核数 = 0;
        return;
    }
    for (uint32_t 核号 = 0; 核号 < 全局调度器.核数; 核号++) {
        if (!建核(核号)) { 部分释放(核号 + 1); return; }
    }
    调度已就绪 = false;
}

void 调度_引导完成(void) {
    调度已就绪 = true;
}
bool 调度_全局就绪(void) {
    return 调度已就绪;
}

/* ==================== 20 统计与查询 ==================== */

uint32_t 调度_任务数(void) { return atomic_load(&全局调度器.任务数); }
typedef struct {
    uint32_t 任务号;
    int      状态值;
    int      静态级;
    int      调制级;
    uint32_t 运行核;
    uint32_t 放置核;
    uint8_t  策略;
    uint64_t 累计运行;
    uint32_t 核亲和;
    char     名字[24];
    int      类别;
    uint64_t 运行延迟;
    uint32_t 抢占数;
    uint64_t 阻塞累计;
} 任务快照;
int 调度_枚举任务(任务快照 *快照表, int 最大) {
    if (!快照表 || 最大 <= 0) return 0;
    int 快照数 = 0;
    for (uint32_t 核号 = 0; 核号 < 全局调度器.核数 && 快照数 < 最大; 核号++) {
        每核状态 *本核 = &全局调度器.核表[核号];
        for (uint32_t 桶号 = 0; 桶号 < 全局调度器.哈希桶数 && 快照数 < 最大; 桶号++) {
            自旋获取(&本核->哈希表[桶号].锁);
            for (任务控制块 *任务 = 本核->哈希表[桶号].头; 任务 && 快照数 < 最大; 任务 = 任务->桶链) {
                if (任务->任务号 >= 0x80000000U) continue;
                任务快照 *快照项 = &快照表[快照数++];
                快照项->任务号   = 任务->任务号;
                快照项->状态值   = atomic_load(&任务->状态);
                快照项->静态级   = 任务->静态级;
                快照项->调制级   = 任务->调制级;
                快照项->运行核   = 任务->运行核;
                快照项->放置核   = 任务->放置核;
                快照项->策略     = 任务->策略;
                快照项->累计运行 = 任务->累计运行;
                快照项->核亲和   = 任务->核亲和;
                snprintf(快照项->名字, sizeof(快照项->名字), "任务#%u", 任务->任务号);
                快照项->类别     = 0;
                快照项->运行延迟 = 任务->运行延迟;
                快照项->抢占数   = 任务->抢占数;
                快照项->阻塞累计 = 任务->阻塞累计;
            }
            自旋释放(&本核->哈希表[桶号].锁);
        }
    }
    return 快照数;
}
void 调度_统计输出(void) {
    for (uint32_t 核号 = 0; 核号 < 全局调度器.核数; 核号++) {
        每核状态 *本核 = &全局调度器.核表[核号];
        printf("[统计] 核%u 上下文切换=%llu 就绪数=%d 运行数=%d\n", 核号,
               (unsigned long long)本核->切换计数,
               atomic_load_explicit(&本核->就绪数, memory_order_relaxed),
               atomic_load_explicit(&本核->运行数, memory_order_relaxed));
        if (全局调度器.用三色)
            printf("[统计]   核%u 三色轮: 计数=%u 最长链=%u 虚拟钟=%llu "
                   "(粒度 红/绿/蓝=%u/%u/%u)\n", 核号,
                   本核->三色轮.计数, 本核->三色轮.最长链,
                   (unsigned long long)本核->公平队.虚拟钟,
                   本核->三色粒度[三色红], 本核->三色粒度[三色绿],
                   本核->三色粒度[三色蓝]);
        printf("[延迟] 核%u 红[%u %u %u %u %u] 绿[%u %u %u %u %u] 蓝[%u %u %u %u %u]\n", 核号,
               本核->延迟直方[0][0], 本核->延迟直方[0][1], 本核->延迟直方[0][2],
               本核->延迟直方[0][3], 本核->延迟直方[0][4],
               本核->延迟直方[1][0], 本核->延迟直方[1][1], 本核->延迟直方[1][2],
               本核->延迟直方[1][3], 本核->延迟直方[1][4],
               本核->延迟直方[2][0], 本核->延迟直方[2][1], 本核->延迟直方[2][2],
               本核->延迟直方[2][3], 本核->延迟直方[2][4]);
        if (本核->饥饿事件任务) {
            printf("[调度] 饥饿 核=%u 任务号=%u 策略=%u 等待=%llums\n", 核号,
                   (unsigned)本核->饥饿事件任务, (unsigned)本核->饥饿事件策略,
                   (unsigned long long)(本核->饥饿事件等待微秒 / 1000u));
            本核->饥饿事件任务 = 0;
        }
    }
    if (入队溢出数)
        printf("[统计] 入队溢出=%u（容器耗尽后落入优先级队列的入队次数）\n", 入队溢出数);
    uint32_t 亲和异常 = __atomic_load_n(&亲和异常数, __ATOMIC_RELAXED);
    if (亲和异常)
        printf("[统计] 绑核越界=%u（越界绑核值被按任意核放置的次数）\n", 亲和异常);
    static 任务快照 快照数组[256];
    int 快照数 = 调度_枚举任务(快照数组, 256);
    for (int 下标 = 0; 下标 < 快照数; 下标++)
        printf("[统计] #%u 运行延迟=%llu 抢占=%u 阻塞=%llu\n", 快照数组[下标].任务号,
               (unsigned long long)快照数组[下标].运行延迟, 快照数组[下标].抢占数,
               (unsigned long long)快照数组[下标].阻塞累计);
}
uint32_t 调度_就绪负载(void) {
    uint32_t 合计 = 0;
    for (uint32_t 核号 = 0; 核号 < 全局调度器.核数; 核号++) 合计 += (uint32_t)就绪计数(核号);
    return 合计;
}
uint64_t 调度_切换计数(void) {
    uint64_t 合计 = 0;
    for (uint32_t 核号 = 0; 核号 < 全局调度器.核数; 核号++) 合计 += 全局调度器.核表[核号].切换计数;
    return 合计;
}
任务控制块* 调度_当前任务(void) {
    uint32_t 核号 = 平台_当前核();
    return 核号有效(核号) ? 全局调度器.核表[核号].当前 : NULL;
}

任务控制块* 调度_查任务(uint32_t 任务号) {
    哈希结果 查询结果 = 哈希查找(任务号);
    return 查询结果.任务;
}

void 调度_还任务(任务控制块 *任务) {
    if (任务) 任务释放(任务);
}

int 调度_任务存在(uint32_t 任务号) {
    哈希结果 查询结果 = 哈希查找(任务号);
    int 存在标志 = 查询结果.任务 ? 1 : 0;
    if (查询结果.任务) 任务释放(查询结果.任务);
    return 存在标志;
}

uint32_t 调度_当前任务号(void) {
    uint32_t 核号 = 平台_当前核();
    if (!核号有效(核号)) return 0;
    任务控制块 *任务 = 全局调度器.核表[核号].当前;
    return 任务 ? 任务->任务号 : 0;
}

uint32_t 调度_当前组号(void) {
    uint32_t 核号 = 平台_当前核();
    if (!核号有效(核号)) return 0;
    任务控制块 *任务 = 全局调度器.核表[核号].当前;
    if (!任务) return 0;
    return 任务->组号 ? 任务->组号 : 任务->任务号;
}
uint32_t 调度_核数(void) { return 全局调度器.核数; }
uint32_t 调度_核就绪数(uint32_t 核号) {
    if (核号 >= 全局调度器.核数) return 0;
    return (uint32_t)就绪计数(核号);
}
void 调度_任务相位(uint32_t 任务号, int *出就绪, int *出相位) {
    int 就绪角, 相位步长;
    哈希结果 查询结果 = 哈希查找(任务号);
    if (查询结果.任务) {
        就绪角 = (int)(int16_t)环角(&查询结果.任务->相位环);
        相位步长 = (int)查询结果.任务->相位步长;
        任务释放(查询结果.任务);
    } else {
        uint32_t 当前核号 = 平台_当前核();
        if (当前核号 < 全局调度器.核数) {
            就绪角 = (int)全局调度器.核表[当前核号].相点q;
            相位步长 = (int)全局调度器.核表[当前核号].相点p;
        } else { 就绪角 = 0; 相位步长 = 0; }
    }
    if (出就绪) *出就绪 = 就绪角;
    if (出相位) *出相位 = 相位步长;
}
/* 【CPU 占用率统计】当前核是否存在"可运行任务"。
   供内核时钟中断判断"这一段 CPU 是不是空闲"，不依赖应用是否调用让出接口
   （实测：终端应用走的是蹦床直调导出，从不执行 syscall 指令，
    所以"应用让出时计空闲"那条路永远统计不到，顶栏恒 100%）。 */
/* 【CPU 空闲判定】当前核此刻跑的是不是空闲任务。
   比"有没有可运行任务"更贴近事实：被扣在环里、状态却是就绪的残留任务
   会让后者恒为真，从而把真正的空闲算成忙。 */
int 调度_当前是空闲(void) {
    uint32_t 核号 = 平台_当前核();
    if (!核号有效(核号)) return 0;
    任务控制块 *当前 = 全局调度器.核表[核号].当前;
    return (当前 == NULL) || (当前->任务号 >= 0x80000000U);
}

int 调度_有可运行任务(void) {
    uint32_t 核号 = 平台_当前核();
    if (!核号有效(核号)) return 1;
    每核状态 *本核 = &全局调度器.核表[核号];
    return (本核->公平队.就绪.数量 + 本核->公平队.超额.数量
            + 本核->三色轮.计数) > 0;
}

uint32_t 调度_下次醒时微秒(void) {
    uint32_t 当前核号 = 平台_当前核();
    uint64_t 此刻 = 取当前微秒();
    /* 【动态节拍】上界分两种：
       · 有可运行任务 → 1000µs（保持时间片抢占的粒度，不能放宽）；
       · 完全空闲 → 50000µs（最长节拍），由 PIT 重编实现"无事件就少打断"。
       这里是"最长可等"的默认值，之后仍会与实时截止/睡眠唤醒取最小值。 */
    uint64_t 下一 = 此刻 + 1000u;
    if (!核号有效(当前核号)) return 1000u;
    每核状态 *本核 = &全局调度器.核表[当前核号];
    {
        uint32_t 在队 = 本核->公平队.就绪.数量 + 本核->公平队.超额.数量
                       + 本核->三色轮.计数;
        if (在队 == 0) 下一 = 此刻 + 50000u;   /* 空闲：允许最长节拍 */
    }
    自旋获取(&本核->公平队.锁);
    if (全局调度器.用三色) {
        任务控制块 *硬实时任务 = 三手窥视(&本核->三色轮, 此刻, 本核->三色粒度[三色红], +1, 调度_硬实时);
        if (硬实时任务 && 硬实时任务->截止点.截止 < 下一) 下一 = 硬实时任务->截止点.截止;
        任务控制块 *软实时任务 = 三手窥视(&本核->三色轮, 此刻, 本核->三色粒度[三色绿], +1, 调度_软实时);
        if (软实时任务 && 软实时任务->截止点.截止 < 下一) 下一 = 软实时任务->截止点.截止;
    }
    自旋释放(&本核->公平队.锁);
    uint64_t 醒时刻 = 唤醒堆窥时(&本核->唤醒堆);
    if (醒时刻 != UINT64_MAX && 醒时刻 < 下一) 下一 = 醒时刻;
    if (下一 <= 此刻) 下一 = 此刻 + 1;
    return (uint32_t)(下一 - 此刻);
}

/* ==================== 21 同步原语（互斥 / 条件变量） ==================== */

static inline bool 同步位测(uint32_t *位图, uint32_t 位号) { return (位图[位号 >> 5] >> (位号 & 31)) & 1u; }
static inline void 同步位置(uint32_t *位图, uint32_t 位号)   { 位图[位号 >> 5] |=  (1u << (位号 & 31)); }
static inline void 同步位清(uint32_t *位图, uint32_t 位号) { 位图[位号 >> 5] &= ~(1u << (位号 & 31)); }
static inline 任务控制块 *取当前任务(void) {
    uint32_t 核号 = 平台_当前核();
    if (!核号有效(核号)) return NULL;
    return 全局调度器.核表[核号].当前;
}
static void 等待链入队(struct 可等实体 *实体, 任务控制块 *任务, uint64_t 令牌) {
    任务->唤醒令牌 = 令牌;
    任务->等待体 = 实体;
    任务->等待链后 = NULL;
    if (实体->等待尾) 实体->等待尾->等待链后 = 任务;
    else 实体->等待头 = 任务;
    实体->等待尾 = 任务;
    实体->等待数++;
    任务引用(任务);
}
static 任务控制块 *等待链出队(struct 可等实体 *实体) {
    任务控制块 *任务 = 实体->等待头;
    if (!任务) return NULL;
    实体->等待头 = 任务->等待链后;
    if (!实体->等待头) 实体->等待尾 = NULL;
    实体->等待数--;
    任务->等待链后 = NULL;
    任务->等待体 = NULL;
    任务释放(任务);
    return 任务;
}
static void 等待链摘除(struct 可等实体 *实体, 任务控制块 *目标任务) {
    if (!实体 || !目标任务) return;
    任务控制块 *前项 = NULL, *游标 = 实体->等待头;
    while (游标 && 游标 != 目标任务) { 前项 = 游标; 游标 = 游标->等待链后; }
    if (!游标) return;
    if (前项) 前项->等待链后 = 游标->等待链后;
    else 实体->等待头 = 游标->等待链后;
    if (实体->等待尾 == 游标) 实体->等待尾 = 前项;
    实体->等待数--;
    游标->等待链后 = NULL;
    游标->等待体 = NULL;
    任务释放(游标);
}
static void 继承转移(struct 调度互斥 *互斥, 任务控制块 *持有方) {
    if (!互斥 || !持有方) return;
    int 最低级 = 0x7FFFFFFF;
    for (任务控制块 *任务 = 互斥->等体.等待头; 任务; 任务 = 任务->等待链后)
        if (任务->继承快照级 < 最低级) 最低级 = 任务->继承快照级;
    if (最低级 == 0x7FFFFFFF) { 持有方->继承升 = 0; return; }
    持有方->继承升 = (最低级 < 持有方->调制级) ? (uint32_t)(最低级 + 1) : 0;
}
/* 继承落地：继承升 只在入队时被 调制演化 消费，所以"已就绪在队"的持有者
   必须按新档重排一次，否则被抢占后仍以旧档位排队，继承等于没做。
   调用者必须已释放 同步锁 —— 本函数会取目标核的容器锁。 */
static void 继承重排(任务控制块 *持有方) {
    if (!持有方 || 持有方->任务号 >= 0x80000000U) return;
    if (atomic_load_explicit(&持有方->状态, memory_order_acquire) != 任务就绪) return;
    int 所在核 = atomic_load_explicit(&持有方->入队核, memory_order_acquire);
    if (所在核 < 0 || (uint32_t)所在核 >= 全局调度器.核数) return;
    uint32_t 核号 = (uint32_t)所在核;
    int 新档 = 动态档位(持有方, 有效档位());
    if (新档 >= 持有方->调制级) return;   /* 只在真正提升时才重排 */
    持有方->调制级 = 新档;
    任务移除(持有方, 核号);
    任务入队(持有方, 核号);
    平台_发核间(核号);
}
static 任务控制块 *查找持有者(uint32_t 任务号) {
    if (!任务号) return NULL;
    return 哈希查找(任务号).任务;
}
static 调度互斥 *取互斥(uint32_t 句柄) {
    if (句柄 == 0) return NULL;
    uint32_t 下标 = 句柄 - 1;
    if (下标 >= 同步句柄池) return NULL;
    if (全局调度器.互斥表[下标].等体.魔数 != 互斥魔数) return NULL;
    return &全局调度器.互斥表[下标];
}
static 调度条件 *取条件(uint32_t 句柄) {
    if (句柄 == 0) return NULL;
    uint32_t 下标 = 句柄 - 1;
    if (下标 >= 同步句柄池) return NULL;
    if (全局调度器.条件表[下标].等体.魔数 != 条件魔数) return NULL;
    return &全局调度器.条件表[下标];
}
static void 唤醒阻塞任务(任务控制块 *任务) {
    任务->等待归属 = 等待无;
    任务->等待体 = NULL;
    if (状态交换(任务, 任务阻塞, 任务就绪)) {
        uint32_t 目标核 = 唤醒目标核(任务, false);
        任务入队(任务, 目标核);
        唤醒抢占(任务, 目标核);
    }
}
static void 互斥释放加锁(调度互斥 *互斥, 任务控制块 *持有方) {
    任务控制块 *任务 = 等待链出队(&互斥->等体);
    if (!任务) {
        互斥->已锁 = 0; 互斥->持有者 = 0; 互斥->持有计数 = 0;
        if (持有方) 持有方->继承升 = 0;
        return;
    }
    互斥->持有者 = 任务->任务号;
    互斥->持有基线 = 任务->调制级;
    互斥->持有计数 = 任务->等待锁深;
    if (持有方) 持有方->继承升 = 0;
    /* 必须先算继承升再入队：入队路径的 调制演化 才会采用提升后的档位 */
    继承转移(互斥, 任务);
    唤醒阻塞任务(任务);
}
static void 条件唤醒重排(任务控制块 *任务) {
    调度互斥 *互斥 = 任务->等待锁;
    if (!互斥) { 唤醒阻塞任务(任务); return; }
    任务->等待锁 = NULL;
    任务->等待归属 = 等待互斥;
    if (!互斥->已锁 || 互斥->持有者 == 0) {
        互斥->已锁 = 1; 互斥->持有者 = 任务->任务号; 互斥->持有基线 = 任务->调制级;
        互斥->持有计数 = 任务->等待锁深 ? 任务->等待锁深 : 1;
        继承转移(互斥, 任务);
        唤醒阻塞任务(任务);
    } else {
        任务->继承快照级 = 任务->调制级;
        等待链入队(&互斥->等体, 任务, 0);
        任务控制块 *持有任务 = 查找持有者(互斥->持有者);
        if (持有任务) { 继承转移(互斥, 持有任务); 任务释放(持有任务); }
    }
}
static void 阻塞当前(void) {
    uint32_t 核号 = 平台_当前核();
    if (!核号有效(核号)) return;
    每核状态 *本核 = &全局调度器.核表[核号];
    任务控制块 *当前任务 = 本核->当前;
    if (!当前任务) return;
    当前任务->阻塞起点 = 取当前微秒();
    虚时挂起(当前任务);
#ifdef USERLAND_TEST
    swapcontext(&当前任务->协程上下文, &本核->调度上下文);
#else
    void *调度栈针 = 当前任务->返还栈针 ? *(void **)当前任务->返还栈针 : NULL;
    if (调度栈针) 架构上下文切换(&当前任务->上下文栈针, 调度栈针);
    当前任务->待返中断 = false;
#endif
}
int 调度_阻塞自身(void) {
    uint32_t 核号 = 平台_当前核();
    if (!核号有效(核号)) return 调度错_参数;
    任务控制块 *当前任务 = 全局调度器.核表[核号].当前;
    if (!当前任务) return 调度错_参数;
    if (当前任务->任务号 >= 0x80000000U) return 调度错_参数;
    /* 已经有一次唤醒在等它：直接返回，不进入阻塞。这样"消息到达"与
       "任务刚要睡"之间的竞态不会丢唤醒。 */
    if (当前任务->唤醒挂起) {
        当前任务->唤醒挂起 = 0;
        return 调度成功;
    }
#ifndef USERLAND_TEST
    当前任务->待返中断 = true;
#endif
    if (!状态交换(当前任务, 任务运行, 任务阻塞)) {
#ifndef USERLAND_TEST
        当前任务->待返中断 = false;
#endif
        return 调度错_参数;
    }
    阻塞当前();
    return 调度成功;
}
/* 【唤醒统计】区分"真的把任务唤醒/记了挂起/失败"，
   用于排查"消息投了但任务不动"这类问题。 */
static _Atomic uint32_t 唤醒成功数, 唤醒挂起数, 唤醒失败数;
void 调度_唤醒统计(uint32_t *成功, uint32_t *挂起, uint32_t *失败)
{
    if (成功) *成功 = atomic_load_explicit(&唤醒成功数, memory_order_relaxed);
    if (挂起) *挂起 = atomic_load_explicit(&唤醒挂起数, memory_order_relaxed);
    if (失败) *失败 = atomic_load_explicit(&唤醒失败数, memory_order_relaxed);
}
int 调度_唤醒阻塞(uint32_t 任务号) {
    if (!任务号 || 任务号 >= 0x80000000U) return 调度错_参数;
    哈希结果 查询结果 = 哈希查找(任务号);
    if (!查询结果.任务) return 调度错_未找到;
    int 结果 = 调度错_参数;
    自旋获取(&全局调度器.同步锁);
    /* 【粘性唤醒】目标尚未阻塞（就绪/运行）时不能丢唤醒：置挂起标志，
       等它下次调用 阻塞自身 时消费。否则"消息到达"与"刚要睡"会撞车。 */
    {
        任务状态 现态 = atomic_load_explicit(&查询结果.任务->状态, memory_order_acquire);
        if (现态 == 任务就绪 || 现态 == 任务运行) {
            查询结果.任务->唤醒挂起 = 1;
            atomic_fetch_add_explicit(&唤醒挂起数, 1, memory_order_relaxed);
            结果 = 调度成功;
            自旋释放(&全局调度器.同步锁);
            任务释放(查询结果.任务);
            return 结果;
        }
    }
    if (查询结果.任务->等待归属 == 等待无
        && 状态交换(查询结果.任务, 任务阻塞, 任务就绪)) {
        uint32_t 目标核 = 唤醒目标核(查询结果.任务, false);
        任务入队(查询结果.任务, 目标核);
        唤醒抢占(查询结果.任务, 目标核);
        atomic_fetch_add_explicit(&唤醒成功数, 1, memory_order_relaxed);
        结果 = 调度成功;
    }
    自旋释放(&全局调度器.同步锁);
    任务释放(查询结果.任务);
    return 结果;
}
static uint32_t 互斥创建实现(int 可递归) {
    uint32_t 句柄 = 0;
    自旋获取(&全局调度器.同步锁);
    for (uint32_t 位号 = 0; 位号 < 同步句柄池; 位号++) {
        if (!同步位测(全局调度器.互斥位图, 位号)) {
            同步位置(全局调度器.互斥位图, 位号);
            调度互斥 *互斥 = &全局调度器.互斥表[位号];
            atomic_init(&互斥->已锁, 0);
            互斥->持有者 = 0; 互斥->持有基线 = 0;
            互斥->持有计数 = 0; 互斥->可递归 = (uint8_t)可递归;
            互斥->等体.魔数 = 互斥魔数;
            互斥->等体.引用数 = 1;
            互斥->等体.等待头 = 互斥->等体.等待尾 = NULL;
            互斥->等体.等待数 = 0;
            句柄 = 位号 + 1;
            break;
        }
    }
    自旋释放(&全局调度器.同步锁);
    return 句柄;
}
uint32_t 调度_互斥_建(void) { return 互斥创建实现(0); }
uint32_t 调度_互斥_建递归(void) { return 互斥创建实现(1); }
int 调度_互斥_销(uint32_t 句柄) {
    自旋获取(&全局调度器.同步锁);
    调度互斥 *互斥 = 取互斥(句柄);
    if (!互斥) { 自旋释放(&全局调度器.同步锁); return 调度错_参数; }
    任务控制块 *任务;
    while ((任务 = 等待链出队(&互斥->等体)) != NULL) {
        任务->等待锁 = NULL; 任务->等待归属 = 等待无;
        唤醒阻塞任务(任务);
    }
    互斥->等体.魔数 = 0;
    同步位清(全局调度器.互斥位图, 句柄 - 1);
    自旋释放(&全局调度器.同步锁);
    return 调度成功;
}
int 调度_互斥_加锁(uint32_t 句柄) {
    任务控制块 *当前任务 = 取当前任务();
    if (!当前任务) return 调度错_参数;
    for (;;) {
        自旋获取(&全局调度器.同步锁);
        调度互斥 *互斥 = 取互斥(句柄);
        if (!互斥) { 自旋释放(&全局调度器.同步锁); return 调度错_参数; }
        if (互斥->已锁 && 互斥->持有者 == 当前任务->任务号) {
            if (互斥->可递归) {
                互斥->持有计数++;
            } else if (互斥->持有计数 == 0) {
                互斥->持有计数 = 1;
            } else {
                自旋释放(&全局调度器.同步锁);
                return 调度错_参数;
            }
        } else if (!互斥->已锁) {
            互斥->已锁 = 1; 互斥->持有者 = 当前任务->任务号; 互斥->持有基线 = 当前任务->调制级;
            互斥->持有计数 = 1;
        } else {
            当前任务->等待归属 = 等待互斥;
            当前任务->等待锁 = 互斥;
            当前任务->唤醒令牌 = 0;
            当前任务->等待锁深 = 0;
            当前任务->继承快照级 = 当前任务->调制级;
#ifndef USERLAND_TEST
            当前任务->待返中断 = true;
#endif
            /* 【互斥阻塞修复】原实现丢弃 状态交换 的返回值：
               若 CAS 失败（任务状态不是"运行"，例如已被置成就绪/让出），
               任务仍会被挂进等待链，但状态不是"阻塞"。解锁侧
               唤醒阻塞任务 做的是 CAS(阻塞→就绪)，必然失败 —— 该任务
               就此永久阻塞。实测：A 持锁、B 加锁阻塞、A 解锁后 B 再没醒。
               修法：CAS 失败就不挂链，让出后重试。 */
            /* 【互斥阻塞修复】进入等待链前必须先把本任务从可调度
               容器里摘除。否则它会以"阻塞"状态留在三色轮里：三手摘取每轮先
               摘到它、派发时 CAS(就绪→运行) 必然失败，同槽的就绪任务被一起
               饿死。实测：B 阻塞后仍留在环里，A 就绪却 120 轮没被调度，
               调用方表现为"互斥量永久卡死"。 */
            {
                uint32_t 本核号 = 平台_当前核();
                if (核号有效(本核号)) 任务移除(当前任务, 本核号);
            }
            if (!状态交换(当前任务, 任务运行, 任务阻塞)) {
                当前任务->等待归属 = 等待无;
                当前任务->等待锁 = NULL;
                当前任务->等待体 = NULL;
                自旋释放(&全局调度器.同步锁);
                调度_让出();
                continue;
            }
            等待链入队(&互斥->等体, 当前任务, 0);
            任务控制块 *持有任务 = 查找持有者(互斥->持有者);
            if (持有任务) 继承转移(互斥, 持有任务);
            自旋释放(&全局调度器.同步锁);
            /* 同步锁外重排：持有者若已就绪在队，按提升后的档位重新排队 */
            if (持有任务) { 继承重排(持有任务); 任务释放(持有任务); }
            阻塞当前();
            continue;
        }
        当前任务->等待归属 = 等待无;
        当前任务->等待锁 = NULL;
        当前任务->等待体 = NULL;
        继承转移(互斥, 当前任务);
        自旋释放(&全局调度器.同步锁);
        return 调度成功;
    }
}
int 调度_互斥_解锁(uint32_t 句柄) {
    任务控制块 *当前任务 = 取当前任务();
    if (!当前任务) return 调度错_参数;
    自旋获取(&全局调度器.同步锁);
    调度互斥 *互斥 = 取互斥(句柄);
    if (!互斥) { 自旋释放(&全局调度器.同步锁); return 调度错_参数; }
    if (!互斥->已锁 || 互斥->持有者 != 当前任务->任务号) { 自旋释放(&全局调度器.同步锁); return 调度错_参数; }
    if (互斥->持有计数 > 1) 互斥->持有计数--;
    else 互斥释放加锁(互斥, 当前任务);
    自旋释放(&全局调度器.同步锁);
    return 调度成功;
}
uint32_t 调度_条件_建(void) {
    uint32_t 句柄 = 0;
    自旋获取(&全局调度器.同步锁);
    for (uint32_t 位号 = 0; 位号 < 同步句柄池; 位号++) {
        if (!同步位测(全局调度器.条件位图, 位号)) {
            同步位置(全局调度器.条件位图, 位号);
            调度条件 *条件 = &全局调度器.条件表[位号];
            条件->等体.魔数 = 条件魔数;
            条件->等体.引用数 = 1;
            条件->等体.等待头 = 条件->等体.等待尾 = NULL;
            条件->等体.等待数 = 0;
            条件->序号 = 0;
            句柄 = 位号 + 1;
            break;
        }
    }
    自旋释放(&全局调度器.同步锁);
    return 句柄;
}
int 调度_条件_销(uint32_t 句柄) {
    自旋获取(&全局调度器.同步锁);
    调度条件 *条件 = 取条件(句柄);
    if (!条件) { 自旋释放(&全局调度器.同步锁); return 调度错_参数; }
    任务控制块 *任务;
    while ((任务 = 等待链出队(&条件->等体)) != NULL) {
        任务->等待锁 = NULL; 任务->等待归属 = 等待无;
        唤醒阻塞任务(任务);
    }
    条件->等体.魔数 = 0;
    同步位清(全局调度器.条件位图, 句柄 - 1);
    自旋释放(&全局调度器.同步锁);
    return 调度成功;
}
int 调度_条件_等待(uint32_t 条件句柄, uint32_t 互斥句柄) {
    任务控制块 *当前任务 = 取当前任务();
    if (!当前任务) return 调度错_参数;
    自旋获取(&全局调度器.同步锁);
    调度条件 *条件 = 取条件(条件句柄);
    调度互斥 *互斥 = 取互斥(互斥句柄);
    if (!条件 || !互斥) { 自旋释放(&全局调度器.同步锁); return 调度错_参数; }
    if (!互斥->已锁 || 互斥->持有者 != 当前任务->任务号) { 自旋释放(&全局调度器.同步锁); return 调度错_参数; }
    当前任务->等待锁 = 互斥;
    当前任务->等待锁句 = 互斥句柄;
    当前任务->等待锁深 = 互斥->持有计数;
    当前任务->唤醒令牌 = 条件->序号;
    互斥释放加锁(互斥, 当前任务);
    当前任务->等待归属 = 等待条件;
    当前任务->继承快照级 = 当前任务->调制级;
#ifndef USERLAND_TEST
    当前任务->待返中断 = true;
#endif
    状态交换(当前任务, 任务运行, 任务阻塞);
    等待链入队(&条件->等体, 当前任务, 当前任务->唤醒令牌);
    自旋释放(&全局调度器.同步锁);
    阻塞当前();
    当前任务->等待锁深 = 0;
    return 调度成功;
}
int 调度_条件_发(uint32_t 条件句柄) {
    自旋获取(&全局调度器.同步锁);
    调度条件 *条件 = 取条件(条件句柄);
    if (!条件) { 自旋释放(&全局调度器.同步锁); return 调度错_参数; }
    条件->序号++;
    任务控制块 *任务 = 等待链出队(&条件->等体);
    if (任务) 条件唤醒重排(任务);
    自旋释放(&全局调度器.同步锁);
    return 调度成功;
}
int 调度_条件_广播(uint32_t 条件句柄) {
    自旋获取(&全局调度器.同步锁);
    调度条件 *条件 = 取条件(条件句柄);
    if (!条件) { 自旋释放(&全局调度器.同步锁); return 调度错_参数; }
    条件->序号++;
    任务控制块 *任务;
    while ((任务 = 等待链出队(&条件->等体)) != NULL) 条件唤醒重排(任务);
    自旋释放(&全局调度器.同步锁);
    return 调度成功;
}
void 调度_唤醒事件(uint32_t 任务号, uint64_t 令牌) {
    if (任务号 >= 0x80000000U) return;
    哈希结果 查询结果 = 哈希查找(任务号);
    if (!查询结果.任务) return;
    自旋获取(&全局调度器.同步锁);
    if (查询结果.任务->等待归属 == 等待条件 && 查询结果.任务->唤醒令牌 == 令牌) {
        struct 可等实体 *等待实体 = 查询结果.任务->等待体;
        if (等待实体) 等待链摘除(等待实体, 查询结果.任务);
        查询结果.任务->唤醒令牌 = 0;
        条件唤醒重排(查询结果.任务);
    }
    自旋释放(&全局调度器.同步锁);
    任务释放(查询结果.任务);
}

/* ==================== 22 组调度 API 与主动均衡 ==================== */

int 调度_组分配(uint32_t 任务号, uint32_t 组号) {
    if (组号 > 调度组上限) return 调度错_参数;
    哈希结果 查询结果 = 哈希查找(任务号);
    if (!查询结果.任务) return 调度错_未找到;
    查询结果.任务->调度组号 = 组号;
    任务释放(查询结果.任务);
    return 调度成功;
}
int 调度_组设限(uint32_t 组号, uint32_t 配额比) {
    if (组号 == 0 || 组号 > 调度组上限) return 调度错_参数;
    if (配额比 > 100) return 调度错_参数;
    调度组 *组 = &全局调度器.调度组表[组号 - 1];
    自旋获取(&组->锁);
    组->配额百分比 = 配额比;
    组->剩余额度 = (int32_t)(组->配额百分比 * 组预算周期拍 / 100);
    自旋释放(&组->锁);
    return 调度成功;
}
static void 均衡轮询(uint32_t 核号) {
    uint32_t 核数 = 全局调度器.核数;
    if (核数 <= 1) return;
    int 热核 = -1, 冷核 = -1, 热载 = 0, 冷载 = 0x7FFFFFFF;
    for (uint32_t 候选核号 = 0; 候选核号 < 核数; 候选核号++) {
        if (候选核号 == 核号 || !同域判定(核号, 候选核号)) continue;
        if (全局调度器.隔离[候选核号]) continue;
        int 负载值 = 核负载读(候选核号);
        if (热核 < 0 || 负载值 > 热载) { 热核 = 候选核号; 热载 = 负载值; }
        if (负载值 < 冷载) { 冷核 = 候选核号; 冷载 = 负载值; }
    }
    if (热核 < 0 || 冷核 < 0) return;
    if (热载 <= 冷载 + 1) return;
    每核状态 *账本核 = &全局调度器.核表[热核];
    自旋获取(&账本核->公平队.锁);
    任务控制块 *选中任务 = NULL;
    if (全局调度器.用三色) {
        虚轮 *轮 = &账本核->三色轮;
        for (uint32_t 槽号 = 0; 轮->槽 && 槽号 < 轮->槽数; 槽号++) {
            for (任务控制块 *候选 = 轮->槽[槽号]; 候选; 候选 = 候选->盘链) {
                if (候选->策略 != 调度_公平) continue;
                bool 可迁移 = (候选->核亲和 == 任意核);
#ifndef USERLAND_TEST
                if (可迁移) 可迁移 = !候选->待返中断;
#endif
                if (可迁移 && (!选中任务 || 候选->公平截止 > 选中任务->公平截止)) 选中任务 = 候选;
            }
        }
        if (选中任务) (void)虚轮移除(轮, 选中任务);
    } else {
        for (uint32_t 下标 = 0; 下标 < 账本核->公平队.就绪.数量; 下标++) {
            任务控制块 *候选 = 账本核->公平队.就绪.项[下标];
            bool 可迁移 = (候选->核亲和 == 任意核);
#ifndef USERLAND_TEST
            if (可迁移) 可迁移 = !候选->待返中断;
#endif
            if (可迁移 && (!选中任务 || 候选->公平截止 > 选中任务->公平截止)) 选中任务 = 候选;
        }
        if (选中任务) 公平堆摘除(&账本核->公平队.就绪, 选中任务);
    }
    if (!选中任务) { 自旋释放(&账本核->公平队.锁); return; }
    公平账减(账本核, 选中任务);
    自旋释放(&账本核->公平队.锁);
    负载减(账本核, 选中任务);
    公平重锚(选中任务, 热核, 冷核);
    atomic_store_explicit(&选中任务->入队核, -1, memory_order_release);
    归属设置(选中任务, 冷核);
    任务入队(选中任务, 冷核);
    if ((uint32_t)冷核 != 平台_当前核())
        平台_发核间((uint32_t)冷核);
}
