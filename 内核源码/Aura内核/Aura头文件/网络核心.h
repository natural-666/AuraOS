/* ============================================================================
 * 网络核心.h — 网络核心数据契约（唯一定义处）
 * ----------------------------------------------------------------------------
 * 【原理·契约唯一】
 *
 * 为什么要有这个头文件：
 *   `struct sk_buff` 原先在 `网络协议栈模块.c` 与 `驱动文件/驱动接口与管理.c` 里
 *   【各定义了一份】。两份必须逐字节相同，否则同一块内存会被两种布局解析。
 *   而驱动接口与管理.c 自己的注释就记录了这次事故：
 *     "必须与网络协议栈模块.c 定义一致——原缺 next/prev 导致两边按不同布局解析
 *      同一 skb，协议栈读 data/len 全部错位（收包永远失败）"
 *   即：靠"两边抄一样"维持的一致性，已经真实地崩过一次，而修法只是
 *   "把第二份抄成一致" —— 下次改一处仍会静默回归。
 *
 * 借用 Linux 式原理（非代码）：跨模块共享的结构体应有【唯一】的定义点，
 *   且布局稳定性应由编译期断言守护，而不是靠注释约定。
 *   此处为自研实现：把 sk_buff / sk_buff_head 移到本头文件，
 *   两个消费者 include 它；并在文件末尾用 _Static_assert 钉死关键偏移。
 *
 * 注意：本头文件只放"两边都必须认同"的布局；函数实现仍在各自 .c
 *   （alloc_skb/kfree_skb 在 驱动接口与管理.c，协议逻辑在 网络协议栈模块.c）。
 * ==========================================================================*/
#ifndef AURA_NET_CORE_H
#define AURA_NET_CORE_H

struct net_device;   /* 前向声明：sk_buff 只需要指针 */

/* 网络缓冲区。
 * 布局一经确定不得随意调整 —— 见文件末尾的 _Static_assert。 */
struct sk_buff {
    struct sk_buff *next;       /* 队列链（skb_queue_* 使用） */
    struct sk_buff *prev;
    unsigned char *head;        /* 缓冲基址（释放用） */
    unsigned char *data;        /* 当前数据起点（随 put/pull 移动） */
    unsigned char *tail;
    unsigned char *end;         /* 缓冲末尾 */
    unsigned int len;           /* 当前有效数据长度 */
    unsigned int truesize;      /* 实际分配大小 */
    struct net_device *dev;
};

/* 队列头（环形双链表哨兵） */
struct sk_buff_head {
    struct sk_buff *next;
    struct sk_buff *prev;
    unsigned int qlen;
};

/* ---------------------------------------------------------------------------
 * 布局钉死：任何人改动 sk_buff 字段顺序/类型都会在【构建期】失败，
 * 而不是在运行期表现为"收包永远失败"。
 * 这些偏移是在 x86-64（8 字节指针、4 字节 int）下的确定值。
 * ------------------------------------------------------------------------- */
_Static_assert(sizeof(void *) == 8, "本内核假定 64 位指针");
_Static_assert(__builtin_offsetof(struct sk_buff, head)  == 16, "sk_buff.head 偏移变了");
_Static_assert(__builtin_offsetof(struct sk_buff, data)  == 24, "sk_buff.data 偏移变了");
_Static_assert(__builtin_offsetof(struct sk_buff, len)   == 48, "sk_buff.len 偏移变了");
_Static_assert(__builtin_offsetof(struct sk_buff, dev)   == 56, "sk_buff.dev 偏移变了");
_Static_assert(sizeof(struct sk_buff) == 64, "sk_buff 大小变了");

#endif /* AURA_NET_CORE_H */
