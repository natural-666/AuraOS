// ============================================================================
/* 注释规则：二字词语，四字成语，五字短语，极简明了，只述所为，不作解释。 */
// AuraOS 网络协议栈模块 v12.5：Ethernet/ARP/IP/ICMP/UDP/TCP + Socket
// ============================================================================

#include <stdint.h>
#include <stdbool.h>
#include <string.h>
#include <stdarg.h>

// ==================== 网络协议栈模块核心类型定义 ====================
// 须在 Aura内核唯一总契约头.h 之前定义：其 extern 声明需完整类型（按值传 struct in_addr）

// IPv4地址
struct in_addr {
    uint32_t s_addr;
};

// IP头
struct __attribute__((packed)) iphdr {
    uint8_t ihl:4;              // 头长度
    uint8_t version:4;          // 版本
    uint8_t tos;                // 服务类型
    uint16_t tot_len;           // 总长度
    uint16_t id;                // 标识
    uint16_t frag_off;          // 分片偏移
    uint8_t ttl;                // 生存时间
    uint8_t protocol;           // 协议
    uint16_t check;             // 校验和
    struct in_addr saddr;       // 源地址
    struct in_addr daddr;       // 目的地址
};

// ICMP头
struct __attribute__((packed)) icmphdr {
    uint8_t type;               // 类型
    uint8_t code;               // 代码
    uint16_t checksum;          // 校验和
    union {
        /* d/sequence 须在同一子结构内：原并列为 union 成员，写入互相覆盖。 */
        struct {
            uint16_t id;
            uint16_t sequence;
        } echo;
        uint32_t gateway;
        struct {
            uint16_t __unused;
            uint16_t mtu;
        } frag;
    } un;
};

// UDP头
struct __attribute__((packed)) udphdr {
    uint16_t source;
    uint16_t dest;
    uint16_t len;
    uint16_t check;
};

// TCP头
struct __attribute__((packed)) tcphdr {
    uint16_t source;
    uint16_t dest;
    uint32_t seq;
    uint32_t ack_seq;
    uint16_t res1:4;
    uint16_t doff:4;
    uint16_t fin:1;
    uint16_t syn:1;
    uint16_t rst:1;
    uint16_t psh:1;
    uint16_t ack:1;
    uint16_t urg:1;
    uint16_t ece:1;
    uint16_t cwr:1;
    uint16_t window;
    uint16_t check;
    uint16_t urg_ptr;
};

// sk_buff/sk_buff_head 唯一定义处：网络核心.h（两份布局不一致曾致收包全失败）
#include "网络核心.h"

#include "Aura内核唯一总契约头.h"
#include "用户态访问.h"      /* access_ok_any：socket 接口的用户缓冲区校验 */

// ============================================================================
// 缺失的定义（裸机环境需要）
// ============================================================================

/* vsnprintf 定义在 运行库桩.c；裸机无 <stdio.h>，缺失即触发隐式声明。 */
#ifndef vsnprintf
extern int vsnprintf(char *buf, size_t size, const char *fmt, va_list ap);
#endif

// net_device 前向声明
struct net_device;

// 网络字节序转换
static inline uint16_t htons(uint16_t v) { return (v >> 8) | (v << 8); }
static inline uint16_t ntohs(uint16_t v) { return htons(v); }
static inline uint32_t htonl(uint32_t v) { return ((v>>24)&0xFF)|((v>>8)&0xFF00)|((v<<8)&0xFF0000)|((v<<24)&0xFF000000); }
static inline uint32_t ntohl(uint32_t v) { return htonl(v); }

// min/max
#define min(a, b)   ((a) < (b) ? (a) : (b))
#define max(a, b)   ((a) > (b) ? (a) : (b))

// sk_buff 队列操作（ 真实现——原为空实现导致 UDP/TCP 接收队列完全失效）
static inline void skb_queue_head_init(struct sk_buff_head *list) {
    list->next = list->prev = (struct sk_buff *)list;
    list->qlen = 0;
}
static inline void skb_queue_tail(struct sk_buff_head *list, struct sk_buff *skb) {
    if (!list || !skb) return;
    skb->prev = list->prev;
    skb->next = list;
    list->prev->next = skb;
    list->prev = skb;
    list->qlen++;
}
static inline void skb_queue_head(struct sk_buff_head *list, struct sk_buff *skb) {
    if (!list || !skb) return;
    skb->next = list->next;
    skb->prev = list;
    list->next->prev = skb;
    list->next = skb;
    list->qlen++;
}
static inline struct sk_buff *skb_dequeue(struct sk_buff_head *list) {
    if (!list || list->next == (struct sk_buff *)list) return NULL;
    struct sk_buff *skb = list->next;
    list->next = skb->next;
    skb->next->prev = list;
    list->qlen--;
    return skb;
}
static inline void skb_queue_purge(struct sk_buff_head *list) {
    if (!list) return;
    struct sk_buff *skb;
    while ((skb = skb_dequeue(list)) != NULL) kfree_skb(skb);
}

// GFP_ATOMIC
#ifndef GFP_ATOMIC
/* GFP_* 唯一权威定义在 Aura内核唯一总契约头.h；此处曾定义 0x20，与 GFP_NOWAIT 撞值。 */
#endif


// ============================================================================
// 网络协议栈模块核心定义
// ============================================================================

// 以太网帧头
#define ETH_ALEN        6       // MAC地址长度
#define ETH_HLEN        14      // 以太网头长度
#define ETH_ZLEN        60      // 最小帧长度
#define ETH_DATA_LEN    1500    // 最大数据长度
#define ETH_FRAME_LEN   1514    // 最大帧长度

// 协议类型
#define ETH_P_IP        0x0800  // IP协议
#define ETH_P_ARP       0x0806  // ARP协议
#define ETH_P_RARP      0x8035  // RARP协议
#define ETH_P_IPV6      0x86DD  // IPv6协议

// IP协议号
#define IPPROTO_ICMP    1       // ICMP
#define IPPROTO_IGMP    2       // IGMP
#define IPPROTO_TCP     6       // TCP
#define IPPROTO_UDP     17      // UDP

// ARP操作码
#define ARPOP_REQUEST   1       // ARP请求
#define ARPOP_REPLY     2       // ARP应答

// ICMP类型
#define ICMP_ECHOREPLY  0       // Echo Reply
#define ICMP_DEST_UNREACH 3     // Destination Unreachable
#define ICMP_SOURCE_QUENCH 4    // Source Quench
#define ICMP_REDIRECT   5       // Redirect
#define ICMP_ECHO       8       // Echo Request
#define ICMP_TIME_EXCEEDED 11   // Time Exceeded
#define ICMP_PARAMETERPROB 12   // Parameter Problem
#define ICMP_TIMESTAMP  13      // Timestamp Request
#define ICMP_TIMESTAMPREPLY 14  // Timestamp Reply

// TCP标志
#define TCP_FIN         0x01
#define TCP_SYN         0x02
#define TCP_RST         0x04
#define TCP_PSH         0x08
#define TCP_ACK         0x10
#define TCP_URG         0x20

// Socket类型
#define SOCK_STREAM     1       // TCP
#define SOCK_DGRAM      2       // UDP
#define SOCK_RAW        3       // 原始套接字

// Socket域
#define AF_UNSPEC       0
#define AF_UNIX         1
#define AF_INET         2       // IPv4
#define AF_INET6        10      // IPv6

// 地址族
#define PF_UNSPEC       AF_UNSPEC
#define PF_UNIX         AF_UNIX
#define PF_INET         AF_INET
#define PF_INET6        AF_INET6

// ============================================================================
// 数据结构定义
// ============================================================================

// MAC地址
struct eth_addr {
    uint8_t addr[ETH_ALEN];
};

// Socket地址
struct sockaddr {
    uint16_t sa_family;
    char sa_data[14];
};

// IPv4 Socket地址
struct __attribute__((packed)) sockaddr_in {
    uint16_t sin_family;
    uint16_t sin_port;
    struct in_addr sin_addr;
    char sin_zero[8];
};

// 以太网帧头
struct __attribute__((packed)) ethhdr {
    struct eth_addr h_dest;     // 目的MAC
    struct eth_addr h_source;   // 源MAC
    uint16_t h_proto;           // 协议类型
};

// ARP包
struct __attribute__((packed)) arphdr {
    uint16_t ar_hrd;            // 硬件类型
    uint16_t ar_pro;            // 协议类型
    uint8_t ar_hln;             // 硬件地址长度
    uint8_t ar_pln;             // 协议地址长度
    uint16_t ar_op;             // 操作码
};

// ARP IPv4
struct __attribute__((packed)) arp_ipv4 {
    struct arphdr arp_hdr;
    struct eth_addr arp_sha;    // 发送方MAC
    struct in_addr arp_spa;     // 发送方IP
    struct eth_addr arp_tha;    // 目标MAC
    struct in_addr arp_tpa;     // 目标IP
};

// ============================================================================
// 网络缓冲区 (sk_buff扩展)
// ============================================================================

// 网络包结构
struct net_packet {
    struct sk_buff *skb;
    struct net_device *dev;
    struct ethhdr *eth_hdr;
    struct iphdr *ip_hdr;
    union {
        struct tcphdr *tcp_hdr;
        struct udphdr *udp_hdr;
        struct icmphdr *icmp_hdr;
    };
    uint16_t protocol;
    uint32_t len;
};

// ============================================================================
// ARP表
// ============================================================================

#define ARP_TABLE_SIZE  64
#define ARP_TIMEOUT     600     // 10分钟

struct arp_entry {
    struct in_addr ip_addr;
    struct eth_addr mac_addr;
    uint32_t timestamp;
    bool valid;
};

static struct arp_entry arp_table[ARP_TABLE_SIZE];
static int arp_entry_count = 0;

// 本地网络配置
static struct in_addr local_ip = {0};
static struct in_addr gateway_ip = {0};
static struct in_addr subnet_mask = {0};
static struct eth_addr local_mac = {{0x00, 0x11, 0x22, 0x33, 0x44, 0x55}};

/* 网卡驱动注入真实 MAC（ne2k_init 成功后调用） */
void net_set_mac(const uint8_t *mac) {
    if (!mac) return;
    for (int i = 0; i < 6; i++) local_mac.addr[i] = mac[i];
}

/* ARP 未解析时缓存 payload，学习到 MAC 后补发（原丢包致首个 SYN 必失）。 */
#define ARP_WAIT_MAX 8
struct arp_wait_entry {
    struct sk_buff *skb;
    struct in_addr saddr;
    struct in_addr daddr;
    /* 实际等待解析的下一跳(同网段=目的主机, 异网段=网关)。它是匹配键；
       daddr 只是补发时 IP 头要填的最终目的地址，两者异网段时并不相同。 */
    struct in_addr next_hop;
    uint8_t protocol;
};
static struct arp_wait_entry g_arp_wait[ARP_WAIT_MAX];
static void arp_flush_wait(struct in_addr next_hop);

extern void net_stats_bump(uint32_t kind);   /* 提前声明(下方多处在用) */

/* 补三个 errno，与"重试即可(-EAGAIN)"区分；取值对齐 Linux。 */
#ifndef EADDRNOTAVAIL
#define EADDRNOTAVAIL 99
#endif
#ifndef EMSGSIZE
#define EMSGSIZE      90
#endif
#ifndef ENOBUFS
#define ENOBUFS       105
#endif
#ifndef EFAULT
#define EFAULT        14
#endif

/* 主动 ping 状态 */
static struct in_addr g_ping_target = {0};
static bool g_ping_pending = false;
static bool g_ping_reply = false;
static uint32_t g_ping_rtt = 0;
static uint32_t g_ping_t0 = 0;

// ============================================================================
// Socket管理
// ============================================================================

#define MAX_SOCKETS     256

// Socket状态
enum socket_state {
    SS_FREE = 0,
    SS_UNCONNECTED,
    SS_CONNECTING,
    SS_CONNECTED,
    SS_DISCONNECTING
};

// TCP连接状态
enum tcp_state {
    TCP_CLOSE = 0,
    TCP_LISTEN,
    TCP_SYN_SENT,
    TCP_SYN_RECV,
    TCP_ESTABLISHED,
    TCP_FIN_WAIT1,
    TCP_FIN_WAIT2,
    TCP_CLOSE_WAIT,
    TCP_CLOSING,
    TCP_LAST_ACK,
    TCP_TIME_WAIT
};

// Socket结构
struct socket {
    int fd;
    int domain;
    int type;
    int protocol;
    enum socket_state state;
    struct sockaddr_in local_addr;
    struct sockaddr_in remote_addr;
    struct net_device *dev;
    int backlog;                /* listen 未完成连接上限（原参数被忽略） */
    
    // TCP专用
    enum tcp_state tcp_state;
    uint32_t snd_seq;
    uint32_t rcv_seq;
    uint32_t snd_wnd;
    uint32_t rcv_wnd;
    
    // 接收缓冲区
    struct sk_buff_head receive_queue;
    
    // 回调
    void (*recv_callback)(struct socket *sock, void *data, int len);
};

static struct socket *socket_table[MAX_SOCKETS];

/* 协议栈全局锁。
   收包在时钟 tick(IF=0) 里执行，而 sys_socket/recv/send/close 跑在任意核的
   syscall 上下文；两边并发读写 socket_table、tcp_conns、udp_sockets、
   receive_queue、ARP 缓存，原实现零同步。统一用一把 irqsave 锁串行化：
   同核 syscall 持锁期间被 tick 抢占会自旋死锁，故锁内必须同时关中断。
   内部函数（*_locked）假定调用方已持锁，禁止再嵌套获取。 */
static aura_spinlock_t g_net_lock = {0};
static int socket_count = 0;

/* 套接字号与 VFS fd 分离编号：fd = SOCKET_FD_BASE | 索引，
   所有入口统一经 sock_from_fd() 解码（原与 VFS fd 同号空间，同号可指两个对象）。 */
#define SOCKET_FD_BASE  0x4000
#define SOCKET_FD_LAST  (SOCKET_FD_BASE + MAX_SOCKETS - 1)
static struct socket *sock_from_fd(int fd) {
    if (fd < SOCKET_FD_BASE || fd > SOCKET_FD_LAST) return NULL;
    return socket_table[fd - SOCKET_FD_BASE];
}

// ============================================================================
// 校验和计算
// ============================================================================

// IP校验和
/* 逐字节拼装：调用点常传 packed 头字段地址（可能奇数地址），
   按 uint16_t 解引用属 UB 且违反严格别名。 */
uint16_t ip_checksum(void *data, int len) {
    uint32_t sum = 0;
    const uint8_t *p = (const uint8_t *)data;

    while (len > 1) {
        sum += (uint32_t)p[0] | ((uint32_t)p[1] << 8);   /* 小端序拼装 */
        p += 2;
        len -= 2;
    }
    if (len == 1) {
        sum += (uint32_t)p[0];
    }

    while (sum >> 16) {
        sum = (sum & 0xFFFF) + (sum >> 16);
    }

    return (uint16_t)~sum;
}

// TCP/UDP校验和
uint16_t tcp_udp_checksum(struct iphdr *ip_hdr, void *data, int len) {
    struct {
        struct in_addr saddr;
        struct in_addr daddr;
        uint8_t zero;
        uint8_t protocol;
        uint16_t len;
    } pseudo_hdr;
    
    pseudo_hdr.saddr = ip_hdr->saddr;
    pseudo_hdr.daddr = ip_hdr->daddr;
    pseudo_hdr.zero = 0;
    pseudo_hdr.protocol = ip_hdr->protocol;
    pseudo_hdr.len = htons(len);
    
    uint32_t sum = 0;
    
    /* 逐字节拼 16 位：原实现把 packed 头/任意 payload 强转
       uint16_t* 解引用，既可能非对齐，又违反 strict-aliasing（-O2 下不可靠）。 */
    const uint8_t *p = (const uint8_t *)&pseudo_hdr;
    for (unsigned i = 0; i < sizeof(pseudo_hdr); i += 2)
        sum += (uint32_t)p[i] | ((uint32_t)p[i + 1] << 8);
    
    // 数据
    p = (const uint8_t *)data;
    while (len > 1) {
        sum += (uint32_t)p[0] | ((uint32_t)p[1] << 8);
        p += 2;
        len -= 2;
    }
    if (len) {
        sum += (uint32_t)p[0];
    }
    
    while (sum >> 16) {
        sum = (sum & 0xFFFF) + (sum >> 16);
    }
    
    return ~sum;
}

// ============================================================================
// ARP协议实现
// ============================================================================

/* ARP 应答后补发缓存包。参数是本函数刚学到 MAC 的那一跳——
   arp_add_entry 传进来的是应答方 IP，即下一跳(异网段为网关)，
   所以匹配键必须是 next_hop；按 IP 头最终 daddr 匹配会导致异网段
   等待项永远命不中、8 个槽占满后所有外网发送恒 -ENOBUFS。 */
static void arp_flush_wait(struct in_addr next_hop) {
    for (int i = 0; i < ARP_WAIT_MAX; i++) {
        if (g_arp_wait[i].skb && g_arp_wait[i].next_hop.s_addr == next_hop.s_addr) {
            struct sk_buff *skb = g_arp_wait[i].skb;
            struct in_addr sa = g_arp_wait[i].saddr;
            struct in_addr da = g_arp_wait[i].daddr;
            uint8_t proto = g_arp_wait[i].protocol;
            g_arp_wait[i].skb = NULL;
            ip_send(skb, sa, da, proto, NULL);   /* 本次 MAC 已命中，真正发出 */
        }
    }
}

/* 按真实秒数惰性老化（查询/插入时清理，无需定时器）；
   原 timestamp 恒 0、条目只增不减。 */
static void arp_age(void) {
    uint64_t now_s = 平台_取微秒() / 1000000ULL;
    for (int i = 0; i < ARP_TABLE_SIZE; i++) {
        if (arp_table[i].valid && now_s >= (uint64_t)arp_table[i].timestamp &&
            (now_s - (uint64_t)arp_table[i].timestamp) > (uint64_t)ARP_TIMEOUT) {
            arp_table[i].valid = false;
            if (arp_entry_count > 0) arp_entry_count--;
        }
    }
}

// 查找ARP表（调用方须已持 g_net_lock）
struct eth_addr *arp_lookup(struct in_addr ip_addr) {
    arp_age();
    for (int i = 0; i < ARP_TABLE_SIZE; i++) {
        if (arp_table[i].valid && arp_table[i].ip_addr.s_addr == ip_addr.s_addr) {
            return &arp_table[i].mac_addr;
        }
    }
    return NULL;
}

// 添加ARP条目（调用方须已持 g_net_lock）
void arp_add_entry(struct in_addr ip_addr, struct eth_addr *mac_addr) {
    uint32_t now_s = (uint32_t)(平台_取微秒() / 1000000ULL);
    arp_age();
    // 查找现有条目
    for (int i = 0; i < ARP_TABLE_SIZE; i++) {
        if (arp_table[i].valid && arp_table[i].ip_addr.s_addr == ip_addr.s_addr) {
            arp_table[i].mac_addr = *mac_addr;
            arp_table[i].timestamp = now_s;   /* 真实时间(秒), 可老化 */
            arp_flush_wait(ip_addr);   /* 学习后补发缓存包 */
            return;
        }
    }
    
    // 添加新条目
    for (int i = 0; i < ARP_TABLE_SIZE; i++) {
        if (!arp_table[i].valid) {
            arp_table[i].ip_addr = ip_addr;
            arp_table[i].mac_addr = *mac_addr;
            arp_table[i].timestamp = now_s;
            arp_table[i].valid = true;
            arp_entry_count++;
            arp_flush_wait(ip_addr);   /* 学习后补发缓存包 */
            return;
        }
    }
    /* 表满淘汰最旧一条（原静默 return，新目标永远解析不出）。 */
    {
        int oldest = -1; uint32_t ot = 0xFFFFFFFFu;
        for (int i = 0; i < ARP_TABLE_SIZE; i++)
            if (arp_table[i].valid && arp_table[i].timestamp < ot) { ot = arp_table[i].timestamp; oldest = i; }
        if (oldest >= 0) {
            printk("ARP: 表满, 淘汰最旧条目 %d.%d.%d.%d\n",
                   (arp_table[oldest].ip_addr.s_addr & 0xFF),
                   (arp_table[oldest].ip_addr.s_addr >> 8) & 0xFF,
                   (arp_table[oldest].ip_addr.s_addr >> 16) & 0xFF,
                   (arp_table[oldest].ip_addr.s_addr >> 24) & 0xFF);
            arp_table[oldest].ip_addr = ip_addr;
            arp_table[oldest].mac_addr = *mac_addr;
            arp_table[oldest].timestamp = now_s;
            arp_flush_wait(ip_addr);
        }
    }
}

// 发送ARP请求（调用方须已持 g_net_lock）
void arp_send_request(struct in_addr target_ip) {
    struct sk_buff *skb = alloc_skb(sizeof(struct arp_ipv4) + ETH_HLEN, GFP_ATOMIC);
    if (!skb) return;
    
    skb_reserve(skb, ETH_HLEN);
    
    struct arp_ipv4 *arp = (struct arp_ipv4 *)skb_put(skb, sizeof(struct arp_ipv4));
    /* skb_put 越界会返回 NULL：下面要逐字段写 ARP 头，不判空就是写 NULL。
       预留 ETH_HLEN 后空间正好，属防御性判空；取不到就丢包不发。 */
    if (!arp) {
        kfree_skb(skb);
        return;
    }
    
    arp->arp_hdr.ar_hrd = htons(1);     // Ethernet
    arp->arp_hdr.ar_pro = htons(ETH_P_IP);
    arp->arp_hdr.ar_hln = ETH_ALEN;
    arp->arp_hdr.ar_pln = 4;
    arp->arp_hdr.ar_op = htons(ARPOP_REQUEST);
    
    arp->arp_sha = local_mac;
    arp->arp_spa = local_ip;
    memset(&arp->arp_tha, 0, ETH_ALEN);
    arp->arp_tpa = target_ip;
    
    // 以太网头（ 原 (arp-1) 按 struct arp_ipv4 大小前移 28B，应为 ETH_HLEN=14B）
    struct ethhdr *eth = (struct ethhdr *)((uint8_t *)arp - ETH_HLEN);
    memset(&eth->h_dest, 0xFF, ETH_ALEN);  // 广播
    eth->h_source = local_mac;
    eth->h_proto = htons(ETH_P_ARP);
    
    // 发送（走统一发送出口 aura_net_xmit）
    extern int aura_net_xmit(struct sk_buff *skb, struct net_device *dev);
    aura_net_xmit(skb, NULL);
    net_stats_bump(7);                    /* ARP 发计数(原只有收) */
    /* 包路径不 printk：COM1 一行约 7ms 且全程关中断。 */
}

extern void net_stats_bump(uint32_t proto);   /* 补声明(原隐式) */
// 处理ARP包
void arp_rcv(struct sk_buff *skb) {
    /* 入口长度校验：按 struct arp_ipv4(28B) 解包，入口只查了 14B。 */
    if (!skb || skb->len < sizeof(struct arp_ipv4)) { kfree_skb(skb); return; }
    struct arp_ipv4 *arp = (struct arp_ipv4 *)skb->data;
    
    net_stats_bump(3);  /* ARP 收 */
    if (arp->arp_hdr.ar_op == htons(ARPOP_REQUEST)) {
        // ARP请求：若是发给本机，学习发送方并构建真实 ARP 应答
        if (arp->arp_tpa.s_addr == local_ip.s_addr) {
            arp_add_entry(arp->arp_spa, &arp->arp_sha);
            /* 原实现只打印"发送应答"却从不构建应答包——补齐 */
            struct sk_buff *rep = alloc_skb(sizeof(struct arp_ipv4) + ETH_HLEN, GFP_ATOMIC);
            if (rep) {
                skb_reserve(rep, ETH_HLEN);
                struct arp_ipv4 *a = (struct arp_ipv4 *)skb_put(rep, sizeof(struct arp_ipv4));
                if (!a) {
                    /* 头空间不足：丢弃应答帧；请求帧已处理完，走统一出口释放 */
                    kfree_skb(rep);
                    kfree_skb(skb);
                    return;
                }
                a->arp_hdr.ar_hrd = htons(1);
                a->arp_hdr.ar_pro = htons(ETH_P_IP);
                a->arp_hdr.ar_hln = ETH_ALEN;
                a->arp_hdr.ar_pln = 4;
                a->arp_hdr.ar_op = htons(ARPOP_REPLY);
                a->arp_sha = local_mac;                 /* 应答者=本机 */
                a->arp_spa = local_ip;                  /* 本机 IP */
                a->arp_tha = arp->arp_sha;              /* 目标=请求者 */
                a->arp_tpa = arp->arp_spa;
                struct ethhdr *eth = (struct ethhdr *)((uint8_t *)a - ETH_HLEN);
                eth->h_dest = arp->arp_sha;             /* 单播回请求者 */
                eth->h_source = local_mac;
                eth->h_proto = htons(ETH_P_ARP);
                extern int aura_net_xmit(struct sk_buff *skb, struct net_device *dev);
                aura_net_xmit(rep, NULL);
                net_stats_bump(7);            /* ARP 应答也算发 */
                /* 包路径不 printk。 */
            }
        }
    } else if (arp->arp_hdr.ar_op == htons(ARPOP_REPLY)) {
        // ARP应答
        arp_add_entry(arp->arp_spa, &arp->arp_sha);
    }
    
    kfree_skb(skb);
}

// ============================================================================
// IP层实现
// ============================================================================

/* 路由决策在 ip_send 里算下一跳，没有独立的 ip_route() 接口。 */

// 发送IP包（调用方须已持 g_net_lock）
int ip_send(struct sk_buff *skb, struct in_addr saddr, struct in_addr daddr,
            uint8_t protocol, struct net_device *dev) {
    struct iphdr *ip_hdr = (struct iphdr *)skb_push(skb, sizeof(struct iphdr));
    /* skb_push 越过 head 会返回 NULL：下面全是 ip_hdr-> 字段写，必须先判空 */
    if (!ip_hdr) {
        kfree_skb(skb);
        return -ENOMEM;
    }
    
    ip_hdr->version = 4;
    ip_hdr->ihl = 5;
    ip_hdr->tos = 0;
    ip_hdr->tot_len = htons(skb->len);
    ip_hdr->id = 0;  // 简化
    ip_hdr->frag_off = 0;
    ip_hdr->ttl = 64;
    ip_hdr->protocol = protocol;
    ip_hdr->check = 0;
    ip_hdr->saddr = saddr;
    ip_hdr->daddr = daddr;
    
    ip_hdr->check = ip_checksum(ip_hdr, sizeof(struct iphdr));
    
    /* 同网段 ARP 目的主机，异网段 ARP 网关（IP 头目的地址不变）。 */
    struct in_addr next_hop = daddr;
    if (subnet_mask.s_addr &&
        (daddr.s_addr & subnet_mask.s_addr) != (saddr.s_addr & subnet_mask.s_addr))
        next_hop = gateway_ip;

    // 查找MAC地址(下一跳)
    struct eth_addr *dst_mac = arp_lookup(next_hop);
    if (!dst_mac) {
        // 发送ARP请求
        arp_send_request(next_hop);
        /* 缓存 payload 等 ARP 应答补发（原 kfree_skb 丢包 → 首个 SYN 必丢） */
        /* pull 失败说明头部不够长：此时缓存的是仍带 IP 头的整包，补发会错，直接丢 */
        if (!skb_pull(skb, sizeof(struct iphdr))) {   /* 还原为纯 payload */
            kfree_skb(skb);
            return -ENOMEM;
        }
        for (int i = 0; i < ARP_WAIT_MAX; i++) {
            if (!g_arp_wait[i].skb) {
                g_arp_wait[i].skb = skb;
                g_arp_wait[i].saddr = saddr;
                g_arp_wait[i].daddr = daddr;      /* 补发时的 IP 头目的地址 */
                g_arp_wait[i].next_hop = next_hop;/* 匹配键：本次等待解析的那一跳 */
                g_arp_wait[i].protocol = protocol;
                return -EAGAIN;
            }
        }
        /* 队列满=已丢弃，须与"已缓存待发(-EAGAIN)"分开编码。 */
        kfree_skb(skb);
        return -ENOBUFS;
    }
    
    // 添加以太网头
    struct ethhdr *eth = (struct ethhdr *)skb_push(skb, ETH_HLEN);
    /* 同上：push 失败返回 NULL，逐字段写以太头就是写 NULL */
    if (!eth) {
        kfree_skb(skb);
        return -ENOMEM;
    }
    eth->h_dest = *dst_mac;
    eth->h_source = local_mac;
    eth->h_proto = htons(ETH_P_IP);
    
    // 发送（ 原 if(dev) 条件——调用方全传 NULL 导致 IP 包永不发出；dev 可为 NULL，由驱动层决定）
    extern int aura_net_xmit(struct sk_buff *skb, struct net_device *dev);
    /* 原实现忽略驱动返回值恒报成功：网卡未就绪/环满时应用
       以为已发出，连接静默丢包。aura_net_xmit 0=已提交, -1=驱动拒绝/超时。 */
    int tx = aura_net_xmit(skb, dev);
    return tx < 0 ? -EIO : 0;
}

// 接收IP包
void ip_rcv(struct sk_buff *skb) {
    if (!skb || skb->len < sizeof(struct iphdr)) { kfree_skb(skb); return; }
    struct iphdr *ip_hdr = (struct iphdr *)skb->data;
    
    /* 入口校验：版本/头长/总长 + 首部校验和。原只看版本。 */
    int ihl = (int)ip_hdr->ihl * 4;
    if (ip_hdr->version != 4 || ip_hdr->ihl < 5 || ihl > (int)skb->len) {
        kfree_skb(skb);
        return;
    }
    if (ip_checksum(ip_hdr, ihl) != 0) {          /* 合法首部的一补数和为 0 */
        kfree_skb(skb);
        return;
    }
    int tot_len = ntohs(ip_hdr->tot_len);
    if (tot_len < ihl || tot_len > (int)skb->len) {
        kfree_skb(skb);
        return;
    }
    /* 【稳定性】不支持 IP 分片, 必须显式丢弃: 带 MF 或 offset≠0 的包若交给
       tcp_rcv/udp_rcv, 首片会被当作完整报文, rcv_seq 推进过量 → 整条流
       静默错乱(偶发但必现于大包/分片环境)。 */
    if (ntohs(ip_hdr->frag_off) & 0x3FFFu) {     /* MF(0x2000) + offset(0x1FFF) */
        kfree_skb(skb);
        return;
    }
    
    // 检查目的地址
    if (ip_hdr->daddr.s_addr != local_ip.s_addr &&
        ip_hdr->daddr.s_addr != 0xFFFFFFFF) {  // 广播
        kfree_skb(skb);
        return;
    }
    
    /* 必须按 tot_len 裁剪：最小帧填充/对端多余尾部会被上层当作有效数据，
       致 TCP 校验和误判、接收序列号推进过量（大包必丢或首段后收不到数）。 */
    {
        unsigned payload_len = (unsigned)(tot_len - ihl);
        if (payload_len < skb->len)
            skb->len = payload_len;              /* 裁掉不属于本报文的尾部 */
    }
    /* pull 失败说明头长超出帧长：上面已校验 ihl <= skb->len，属防御性判空 */
    if (!skb_pull(skb, ihl)) {
        kfree_skb(skb);
        return;
    }
    
    /* 收包为帧级计数（见 netif_receive_packet），此处不重复计数。 */
    switch (ip_hdr->protocol) {
        case IPPROTO_ICMP:
            net_stats_bump(4);
            icmp_rcv(skb, ip_hdr);
            break;
        case IPPROTO_TCP:
            net_stats_bump(6);
            tcp_rcv(skb, ip_hdr);
            break;
        case IPPROTO_UDP:
            net_stats_bump(5);
            udp_rcv(skb, ip_hdr);
            break;
        default:
            /* 未知协议静默丢弃，不在包路径 printk。 */
            kfree_skb(skb);
            break;
    }
}

// ============================================================================
// ICMP协议实现
// ============================================================================

// 发送ICMP Echo Reply
void icmp_send_echo_reply(struct sk_buff *skb, struct iphdr *ip_hdr) {
    struct icmphdr *icmp_hdr = (struct icmphdr *)skb->data;
    int len = skb->len;
    
    struct sk_buff *reply = alloc_skb(len + sizeof(struct iphdr) + ETH_HLEN, GFP_ATOMIC);
    if (!reply) return;
    
    skb_reserve(reply, ETH_HLEN + sizeof(struct iphdr));
    
    // 复制数据
    uint8_t *data = skb_put(reply, len);
    /* skb_put 越界返回 NULL：不判空就 memcpy 到 NULL。失败丢弃应答帧 */
    if (!data) {
        kfree_skb(reply);
        return;
    }
    memcpy(data, icmp_hdr, len);
    
    struct icmphdr *reply_icmp = (struct icmphdr *)data;
    reply_icmp->type = ICMP_ECHOREPLY;
    reply_icmp->checksum = 0;
    reply_icmp->checksum = ip_checksum(reply_icmp, len);
    
    ip_send(reply, ip_hdr->daddr, ip_hdr->saddr, IPPROTO_ICMP, NULL);
    net_stats_bump(8);                    /* ICMP 发计数(原只有收) */
}

// 接收ICMP包
void icmp_rcv(struct sk_buff *skb, struct iphdr *ip_hdr) {
    if (!skb || skb->len < sizeof(struct icmphdr)) { kfree_skb(skb); return; }
    struct icmphdr *icmp_hdr = (struct icmphdr *)skb->data;
    /* ICMP 校验和验证(原实现从不校验) */
    if (ip_checksum(icmp_hdr, (int)skb->len) != 0) { kfree_skb(skb); return; }
    
    switch (icmp_hdr->type) {
        case ICMP_ECHO:
            icmp_send_echo_reply(skb, ip_hdr);
            break;
        case ICMP_ECHOREPLY:
            if (g_ping_pending && ip_hdr->saddr.s_addr == g_ping_target.s_addr) {
                g_ping_reply = true;
                g_ping_rtt = (uint32_t)(平台_取微秒() - g_ping_t0);
            }
            break;
        default:
            /* 包路径不 printk（含未知类型）。 */
            break;
    }
    
    kfree_skb(skb);
}

// ============================================================================
// UDP协议实现
// ============================================================================

// UDP端口管理
#define UDP_MAX_PORTS   65536
static struct socket *udp_sockets[UDP_MAX_PORTS] = {NULL};

// 绑定UDP端口（调用方须已持 g_net_lock）
static int udp_bind_locked(struct socket *sock, uint16_t port) {
    if (!sock) return -EINVAL;
    /* ort 为 uint16_t，原上限判断恒假；现拒绝端口占用，port==0 为自动分配。 */
    if (port == 0) { sock->local_addr.sin_port = 0; return 0; }
    if (udp_sockets[port] && udp_sockets[port] != sock) return -EADDRINUSE;
    udp_sockets[port] = sock;
    sock->local_addr.sin_port = htons(port);
    return 0;
}

int udp_bind(struct socket *sock, uint16_t port) {
    unsigned long flags = aura_spin_lock_irqsave(&g_net_lock);
    int rc = udp_bind_locked(sock, port);
    aura_spin_unlock_irqrestore(&g_net_lock, flags);
    return rc;
}

// 发送UDP包（调用方须已持 g_net_lock）
static int udp_send_locked(struct socket *sock, void *data, int len) {
    /* UDP 载荷上限 1472（1500 - IP20 - UDP8），超长会生成非法帧。 */
    if (len < 0 || len > 1472) return -EMSGSIZE;
    /* 未 bind 时源端口为 0（不可路由），自动分配 49152 起的临时端口。 */
    if (sock->local_addr.sin_port == 0) {
        static uint16_t s_ephem = 49152;
        for (int k = 0; k < 4096; k++) {
            uint16_t cand = (uint16_t)(49152 + (s_ephem++ & 0x3FFF));
            if (!udp_sockets[cand]) { sock->local_addr.sin_port = htons(cand); udp_sockets[cand] = sock; break; }
        }
        if (sock->local_addr.sin_port == 0) return -EADDRNOTAVAIL;
    }
    struct sk_buff *skb = alloc_skb(len + sizeof(struct udphdr) + 
                                    sizeof(struct iphdr) + ETH_HLEN, GFP_ATOMIC);
    if (!skb) return -ENOMEM;
    
    skb_reserve(skb, ETH_HLEN + sizeof(struct iphdr));
    
    // UDP头
    struct udphdr *udp_hdr = (struct udphdr *)skb_put(skb, sizeof(struct udphdr));
    /* skb_put 越界返回 NULL：下面的头字段写会写 NULL，失败释放并报错 */
    if (!udp_hdr) {
        kfree_skb(skb);
        return -ENOMEM;
    }
    udp_hdr->source = sock->local_addr.sin_port;
    udp_hdr->dest = sock->remote_addr.sin_port;
    udp_hdr->len = htons(sizeof(struct udphdr) + len);
    udp_hdr->check = 0;
    
    // 数据
    uint8_t *payload = skb_put(skb, len);
    /* 同上：判空后再拷贝，空间不足整包丢弃并返回错误 */
    if (!payload) {
        kfree_skb(skb);
        return -ENOMEM;
    }
    memcpy(payload, data, len);
    
    /* 栈上 iphdr 先整体清零再赋三字段：否则其余字节的栈垃圾会参与校验和。 */
    struct iphdr ip_hdr;
    memset(&ip_hdr, 0, sizeof(ip_hdr));
    ip_hdr.saddr = sock->local_addr.sin_addr;
    ip_hdr.daddr = sock->remote_addr.sin_addr;
    ip_hdr.protocol = IPPROTO_UDP;
    
    udp_hdr->check = tcp_udp_checksum(&ip_hdr, udp_hdr, sizeof(struct udphdr) + len);
    
    int ur = ip_send(skb, sock->local_addr.sin_addr, sock->remote_addr.sin_addr,
                     IPPROTO_UDP, sock->dev);
    if (ur == 0) net_stats_bump(9);       /* UDP 发计数(原只有收) */
    return ur;
}

int udp_send(struct socket *sock, void *data, int len) {
    unsigned long flags = aura_spin_lock_irqsave(&g_net_lock);
    int rc = udp_send_locked(sock, data, len);
    aura_spin_unlock_irqrestore(&g_net_lock, flags);
    return rc;
}

// 接收UDP包
void udp_rcv(struct sk_buff *skb, struct iphdr *ip_hdr) {
    if (!skb || skb->len < sizeof(struct udphdr)) { kfree_skb(skb); return; }
    struct udphdr *udp_hdr = (struct udphdr *)skb->data;
    /* en 须 ≥ 8 且不谎报；check==0 表示未计算（RFC768 允许），非 0 必须验过。 */
    int ulen = ntohs(udp_hdr->len);
    if (ulen < (int)sizeof(struct udphdr) || ulen > (int)skb->len) { kfree_skb(skb); return; }
    if (udp_hdr->check != 0 && tcp_udp_checksum(ip_hdr, udp_hdr, ulen) != 0) { kfree_skb(skb); return; }
    uint16_t dst_port = ntohs(udp_hdr->dest);
    
    struct socket *sock = udp_sockets[dst_port];
    if (sock) {
        /* pull 掉 UDP 头后仅入队（sys_recv 出队返回纯载荷）；原入队+回调双消费。 */
        /* pull 失败说明长度记录与帧不符（上面已按 ulen 校验过），丢弃而不是入队 */
        if (!skb_pull(skb, sizeof(struct udphdr))) {
            kfree_skb(skb);
            return;
        }
        /* 按 UDP length 裁剪：IP 层补的尾部填充不属于本报文，
           原实现按 skb->len 入队会把填充当应用数据返回。 */
        unsigned payload = (unsigned)(ulen - (int)sizeof(struct udphdr));
        if (skb->len > payload) {
            skb->len = payload;
            skb->tail = skb->data + payload;
        }
        /* 【稳定性】接收队列原本没有任何容量上限: 洪泛 UDP 或应用长期不 recv
           会把内核堆吃到耗尽(最终所有分配失败, 整机功能退化)。超过 64 个未读
           报文直接丢, 与主流栈的 rmem 默认量级一致。 */
        if (sock->receive_queue.qlen >= 64) {
            kfree_skb(skb);
            return;
        }
        skb_queue_tail(&sock->receive_queue, skb);
    } else {
        /* 无监听端口静默丢弃，不在包路径 printk。 */
        kfree_skb(skb);
    }
}

// ============================================================================
// TCP协议实现 (简化版)
// ============================================================================

// TCP连接表
#define TCP_MAX_CONNECTIONS 256

struct tcp_connection {
    struct socket *sock;
    enum tcp_state state;
    uint32_t snd_seq;
    uint32_t rcv_seq;
    uint32_t snd_wnd;
    uint32_t rcv_wnd;
    uint32_t iss;             /* 本端初始发送序号：SYN/SYN+ACK 重传必须复用 */
    struct in_addr local_addr;
    struct in_addr remote_addr;
    uint16_t local_port;
    uint16_t remote_port;
    bool active;
    bool accepted;            /* 已被 accept 认领(防同一连接被反复 accept) */
    uint64_t syn_sent_us;     /* 最近一次 SYN 发出的时刻（超时重传用） */
    uint8_t syn_retries;      /* SYN 已重传次数 */
};

static struct tcp_connection tcp_conns[TCP_MAX_CONNECTIONS];

/* 临时端口轮转 + 活动连接查重（原固定 10000+i，槽位复用会撞端口）。 */
static uint16_t tcp_alloc_port(void) {
    static uint16_t next = 40000;
    for (int k = 0; k < 2000; k++) {
        uint16_t p = next++;
        if (next < 40000) next = 40000;
        bool used = false;
        for (int i = 0; i < TCP_MAX_CONNECTIONS; i++)
            if (tcp_conns[i].active && tcp_conns[i].local_port == p) { used = true; break; }
        if (!used) return p;
    }
    return 40000;
}

// 查找或创建TCP连接
struct tcp_connection *tcp_find_connection(struct in_addr src, uint16_t src_port,
                                           struct in_addr dst, uint16_t dst_port) {
    for (int i = 0; i < TCP_MAX_CONNECTIONS; i++) {
        if (tcp_conns[i].active &&
            tcp_conns[i].local_addr.s_addr == dst.s_addr &&
            tcp_conns[i].local_port == dst_port &&
            tcp_conns[i].remote_addr.s_addr == src.s_addr &&
            tcp_conns[i].remote_port == src_port) {
            return &tcp_conns[i];
        }
    }
    return NULL;
}

// 发送单个TCP段（调用方须已持 g_net_lock；seq 由调用方给出，用于重传原序号）
static int tcp_send_segment_locked(struct tcp_connection *conn, uint8_t flags,
                                   void *data, int len, uint32_t seq) {
    struct sk_buff *skb = alloc_skb(len + sizeof(struct tcphdr) + 
                                    sizeof(struct iphdr) + ETH_HLEN, GFP_ATOMIC);
    if (!skb) return -ENOMEM;
    
    skb_reserve(skb, ETH_HLEN + sizeof(struct iphdr));
    
    // TCP头
    struct tcphdr *tcp_hdr = (struct tcphdr *)skb_put(skb, sizeof(struct tcphdr));
    /* skb_put 越界返回 NULL：不判空就 memset/逐字段写 NULL。整段丢弃并报错 */
    if (!tcp_hdr) {
        kfree_skb(skb);
        return -ENOMEM;
    }
    memset(tcp_hdr, 0, sizeof(struct tcphdr));
    
    tcp_hdr->source = htons(conn->local_port);
    tcp_hdr->dest = htons(conn->remote_port);
    tcp_hdr->seq = htonl(seq);
    tcp_hdr->ack_seq = htonl(conn->rcv_seq);
    tcp_hdr->doff = 5;  // 20字节头
    tcp_hdr->fin = (flags & TCP_FIN) ? 1 : 0;
    tcp_hdr->syn = (flags & TCP_SYN) ? 1 : 0;
    tcp_hdr->rst = (flags & TCP_RST) ? 1 : 0;
    tcp_hdr->psh = (flags & TCP_PSH) ? 1 : 0;
    tcp_hdr->ack = (flags & TCP_ACK) ? 1 : 0;
    tcp_hdr->window = htons(conn->rcv_wnd);
    tcp_hdr->check = 0;
    tcp_hdr->urg_ptr = 0;
    
    // 数据
    if (data && len > 0) {
        uint8_t *payload = skb_put(skb, len);
        /* 空间不够就整段丢弃：带着不完整载荷发出去会让对端校验失败 */
        if (!payload) {
            kfree_skb(skb);
            return -ENOMEM;
        }
        memcpy(payload, data, len);
    }
    
    // 计算校验和
    /* 同 udp_send：整体清零，避免栈垃圾参与校验和。 */
    struct iphdr ip_hdr;
    memset(&ip_hdr, 0, sizeof(ip_hdr));
    ip_hdr.saddr = conn->local_addr;
    ip_hdr.daddr = conn->remote_addr;
    ip_hdr.protocol = IPPROTO_TCP;
    
    tcp_hdr->check = tcp_udp_checksum(&ip_hdr, tcp_hdr, sizeof(struct tcphdr) + len);
    
    int tr = ip_send(skb, conn->local_addr, conn->remote_addr, IPPROTO_TCP, NULL);
    if (tr == 0) net_stats_bump(10);      /* TCP 发计数(原只有收) */
    return tr;
}

// 发送TCP包（调用方须已持 g_net_lock）
static int tcp_send_packet_locked(struct tcp_connection *conn, uint8_t flags, void *data, int len) {
    /* 单段 ≤ 1400（帧不超 1514）；简化实现，无窗口/无重传。 */
    if (len > 1400) {
        int sent = 0;
        while (sent < len) {
            int chunk = (len - sent > 1400) ? 1400 : (len - sent);
            int r = tcp_send_packet_locked(conn, flags, (uint8_t *)data + sent, chunk);
            if (r != 0) return r;
            sent += chunk;
        }
        return 0;
    }
    
    uint32_t seq = conn->snd_seq;
    int tr = tcp_send_segment_locked(conn, flags, data, len, seq);
    /* 只有真正提交(0)或已缓存待 ARP 重发(-EAGAIN)才推进序号；
       驱动拒绝/队列满(-EIO/-ENOBUFS)保持 snd_seq，应用重试可复用同一序号。 */
    if (tr == 0 || tr == -EAGAIN) {
        // 更新序列号
        if (flags & TCP_SYN) conn->snd_seq++;
        if (flags & TCP_FIN) conn->snd_seq++;
        conn->snd_seq += len;
    }
    return tr;
}

int tcp_send_packet(struct tcp_connection *conn, uint8_t flags, void *data, int len) {
    unsigned long lf = aura_spin_lock_irqsave(&g_net_lock);
    int rc = tcp_send_packet_locked(conn, flags, data, len);
    aura_spin_unlock_irqrestore(&g_net_lock, lf);
    return rc;
}

// 接收TCP包
void tcp_rcv(struct sk_buff *skb, struct iphdr *ip_hdr) {
    if (!skb || skb->len < sizeof(struct tcphdr)) { kfree_skb(skb); return; }
    struct tcphdr *tcp_hdr = (struct tcphdr *)skb->data;
    /* TCP 校验和验证(原实现从不校验) */
    if (tcp_udp_checksum(ip_hdr, tcp_hdr, (int)skb->len) != 0) { kfree_skb(skb); return; }
    
    uint16_t src_port = ntohs(tcp_hdr->source);
    uint16_t dst_port = ntohs(tcp_hdr->dest);
    
    struct tcp_connection *conn = tcp_find_connection(ip_hdr->saddr, src_port,
                                                      ip_hdr->daddr, dst_port);
    
    uint32_t seq = ntohl(tcp_hdr->seq);
    uint32_t ack = ntohl(tcp_hdr->ack_seq);
    
    if (!conn) {
        // 新连接
        if (tcp_hdr->syn && !tcp_hdr->ack) {
            // 查找监听socket
            for (int i = 0; i < MAX_SOCKETS; i++) {
                if (socket_table[i] && 
                    socket_table[i]->type == SOCK_STREAM &&
                    socket_table[i]->tcp_state == TCP_LISTEN &&
                    ntohs(socket_table[i]->local_addr.sin_port) == dst_port) {
                    struct socket *ls = socket_table[i];
                    /* acklog 上限：未认领的 SYN_RECV/ESTABLISHED
                       都计入未完成队列；满则丢新 SYN，防半开连接耗尽连接槽。 */
                    int pending = 0;
                    for (int c = 0; c < TCP_MAX_CONNECTIONS; c++)
                        if (tcp_conns[c].active && tcp_conns[c].sock == ls &&
                            !tcp_conns[c].accepted) pending++;
                    int limit = ls->backlog > 0 ? ls->backlog : 1;
                    if (pending >= limit) break;
                    
                    // 创建新连接
                    for (int j = 0; j < TCP_MAX_CONNECTIONS; j++) {
                        if (!tcp_conns[j].active) {
                            conn = &tcp_conns[j];
                            conn->active = true;
                            conn->sock = ls;
                            conn->local_addr = ip_hdr->daddr;
                            conn->local_port = dst_port;
                            conn->remote_addr = ip_hdr->saddr;
                            conn->remote_port = src_port;
                            conn->state = TCP_SYN_RECV;
                            conn->rcv_seq = seq + 1;
                            conn->iss = 1000;              // 本端初始发送序号
                            conn->snd_seq = conn->iss;
                            conn->rcv_wnd = 65535;
                            conn->snd_wnd = ntohs(tcp_hdr->window);
                            
                            // 发送SYN+ACK
                            tcp_send_packet_locked(conn, TCP_SYN | TCP_ACK, NULL, 0);
                            /* SYN 固定占一个序号；即便本次发送失败，客户端重传 SYN 时
                               我们仍按 iss 重发 SYN+ACK，状态与序号保持一致。 */
                            conn->snd_seq = conn->iss + 1;
                            break;
                        }
                    }
                    break;
                }
            }
        }
    } else {
        /* RST：对端拒绝/异常关闭，立即回收连接槽；
           仅本端发起/已认领的连接改 socket 状态——SYN_RECV 的 sock 是监听
           socket，把它置成 DISCONNECTING 会破坏后续 accept。 */
        if (tcp_hdr->rst) {
            if (conn->sock && conn->accepted) conn->sock->state = SS_DISCONNECTING;
            conn->sock = NULL;
            conn->active = false;
            conn->accepted = false;
            conn->state = TCP_CLOSE;
            kfree_skb(skb);
            return;
        }
        
        /* ACK 合法性：确认号不得越过我方已发序号，
           否则伪造 ACK 可推进状态机。 */
        if (tcp_hdr->ack && ack > conn->snd_seq) { kfree_skb(skb); return; }
        
        switch (conn->state) {
            case TCP_SYN_SENT:
                /* 原缺客户端状态——connect 发出 SYN 后永远等不到 SYN+ACK 建立 */
                if (tcp_hdr->syn && tcp_hdr->ack && ack == conn->snd_seq) {
                    conn->rcv_seq = seq + 1;
                    /* nd_seq 已在 tcp_send_packet 发 SYN 时自增过一次，
                       此处再增会让握手后序号比对端期望多 1，后续数据全被判乱序。 */
                    conn->state = TCP_ESTABLISHED;
                    if (conn->sock) {
                        conn->sock->tcp_state = TCP_ESTABLISHED;
                        conn->sock->state = SS_CONNECTED;
                    }
                    /* 回 ACK 完成三次握手 */
                    tcp_send_packet_locked(conn, TCP_ACK, NULL, 0);
                }
                break;
            case TCP_SYN_RECV:
                /* 客户端没收到 SYN+ACK 会重传 SYN：按最初 iss 重发，不重复占序号。 */
                if (tcp_hdr->syn && !tcp_hdr->ack && seq + 1 == conn->rcv_seq) {
                    tcp_send_segment_locked(conn, TCP_SYN | TCP_ACK, NULL, 0, conn->iss);
                    break;
                }
                if (tcp_hdr->ack && ack == conn->snd_seq) {
                    conn->state = TCP_ESTABLISHED;
                    /* 此处不改 socket 状态：conn->sock 是监听 socket，
                       置成 ESTABLISHED 后它不再是 LISTEN，后续连接建立不起来。
                       第三 ACK 若捎带数据也不入队：连接尚未 accept，无处交付；
                       不推进 rcv_seq，对端会重传，accept 后按正常数据接收。 */
                }
                break;
                
            case TCP_ESTABLISHED:
                if (tcp_hdr->fin) {
                    /* FIN 同样占用一个序号：只接受期望中的那一个。 */
                    if (seq == conn->rcv_seq) {
                        conn->rcv_seq = seq + 1;
                        tcp_send_packet_locked(conn, TCP_FIN | TCP_ACK, NULL, 0);
                        conn->state = TCP_CLOSE_WAIT;
                        if (conn->sock) conn->sock->state = SS_DISCONNECTING; /* 通知应用层对端已关闭 */
                    } else {
                        tcp_send_packet_locked(conn, TCP_ACK, NULL, 0);
                    }
                } else if (skb->len > sizeof(struct tcphdr)) {
                    /* 尚未 accept 的连接数据无处交付。此时 conn->sock 仍
                       是监听 socket：原实现直接入队并推进 rcv_seq + 回 ACK，数据
                       既到不了 accept 出的新 socket，也不会再重传（已确认），短请求
                       /HTTP 首包静默丢失，多条未认领连接的数据还混进同一队列。
                       故未认领时只回 ACK、不推进 rcv_seq：对端按重传处理，accept
                       后段序号仍与 rcv_seq 对齐，走正常收包路径。 */
                    if (!conn->accepted) {
                        tcp_send_packet_locked(conn, TCP_ACK, NULL, 0);
                        break;
                    }
                    int hdr_len = (int)tcp_hdr->doff * 4;
                    /* off 须合法：doff<5 时 data_len 越界（甚至为负）。 */
                    if (hdr_len < (int)sizeof(struct tcphdr) || hdr_len > (int)skb->len)
                        hdr_len = (int)sizeof(struct tcphdr);
                    int data_len = (int)skb->len - hdr_len;
                    /* 只接受期望中的下一段，乱序/重复段只回 ACK 不改状态。 */
                    if (seq == conn->rcv_seq) {
                        conn->rcv_seq = seq + (uint32_t)data_len;
                        tcp_send_packet_locked(conn, TCP_ACK, NULL, 0);      /* 先回 ACK */
                        /* 数据必须入队（与 UDP 同径）：原只调 recv_callback
                           再释放，而全仓无人注册回调，收到的数据全丢。 */
                        if (conn->sock) {
                            /* pull 失败说明头长超出身位：整段丢弃，不把畸形数据入队 */
                            if (!skb_pull(skb, (unsigned)hdr_len)) {
                                kfree_skb(skb);
                            } else if (conn->sock->receive_queue.qlen >= 64) {
                                kfree_skb(skb);              /* 队列满: 丢弃, 不无限吃堆 */
                            } else {
                                skb_queue_tail(&conn->sock->receive_queue, skb);
                            }
                            skb = NULL;                  /* 所有权已移交/已释放 */
                        }
                    } else {
                        tcp_send_packet_locked(conn, TCP_ACK, NULL, 0);      /* 非期望段: 只回 ACK */
                    }
                }
                break;
                
            case TCP_CLOSE_WAIT:
                conn->state = TCP_CLOSE;
                conn->sock = NULL;
                conn->active = false;      /* 连接槽回收(原实现要等 ACK, 缺失时永久占用) */
                conn->accepted = false;
                break;
                
            default:
                /* LISTEN 及各中间态本简化栈不实现，忽略。 */
                break;
        }
    }
    
    if (skb) kfree_skb(skb);   /* 数据已入队时 skb 已置 NULL, 不能二次释放 */
}

/* SYN_SENT 超时重传：每秒重试一次，3 次后判连接失败。
   由时钟 tick 调用（无定时器基础设施）；重传必须复用最初 SYN 的序号，
   否则每重传一次 snd_seq 就多占一个序号。 */
#define TCP_SYN_RETRY_MAX  3
#define TCP_SYN_RETRY_US   1000000ULL

void net_poll_timeouts(void) {
    /* CPU 占用优化：重传周期 TCP_SYN_RETRY_US=1s，原先挂在 1ms tick 上每拍
       全表扫 256 项（≥25.6 万次/秒无效迭代）且在网络大锁/关中断内。改为
       100ms 采样，对 1s 重传精度足够；时间读取也移到锁外。 */
    static uint64_t s_last_scan_us = 0;
    uint64_t now = 平台_取微秒();
    if (now - s_last_scan_us < 100000ULL) return;   /* 100ms */
    s_last_scan_us = now;
    unsigned long flags = aura_spin_lock_irqsave(&g_net_lock);
    for (int i = 0; i < TCP_MAX_CONNECTIONS; i++) {
        struct tcp_connection *conn = &tcp_conns[i];
        if (!conn->active || conn->state != TCP_SYN_SENT) continue;
        if (now - conn->syn_sent_us < TCP_SYN_RETRY_US) continue;
        
        if (conn->syn_retries < TCP_SYN_RETRY_MAX) {
            conn->syn_retries++;
            conn->syn_sent_us = now;
            /* 重传复用 iss：不依赖 snd_seq 当前值，首发失败时也能正确重发。 */
            tcp_send_segment_locked(conn, TCP_SYN, NULL, 0, conn->iss);
        } else {
            if (conn->sock) conn->sock->state = SS_DISCONNECTING;
            conn->sock = NULL;
            conn->active = false;
            conn->accepted = false;
            conn->state = TCP_CLOSE;
        }
    }
    aura_spin_unlock_irqrestore(&g_net_lock, flags);
}

// ============================================================================
// Socket接口实现
// ============================================================================

/* 创建 socket 并占编号；调用方须已持 g_net_lock（sys_accept 在锁内复用）。 */
static int socket_create_locked(int domain, int type, int protocol) {
    if (domain != AF_INET) return -EAFNOSUPPORT;
    if (type != SOCK_STREAM && type != SOCK_DGRAM) return -ESOCKTNOSUPPORT;
    
    struct socket *sock = kmalloc(sizeof(*sock), GFP_KERNEL);
    if (!sock) return -ENOMEM;
    memset(sock, 0, sizeof(*sock));
    
    sock->domain = domain;
    sock->type = type;
    sock->protocol = protocol;
    sock->state = SS_UNCONNECTED;
    sock->tcp_state = (type == SOCK_STREAM) ? TCP_CLOSE : 0;
    
    skb_queue_head_init(&sock->receive_queue);
    
    // 分配槽位, 返回【套接字编号】(与 VFS fd 分离编号, 见 sock_from_fd 注释)
    /* 判空+占位合并为一条 CAS：裸两步会让两核同时占同一槽（前者泄漏、同号双对象）。 */
    for (int i = 0; i < MAX_SOCKETS; i++) {
        struct socket *expect = NULL;
        if (__atomic_compare_exchange_n((struct socket **)&socket_table[i],
                                        &expect, sock, false,
                                        __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
            sock->fd = SOCKET_FD_BASE | i;
            __atomic_fetch_add(&socket_count, 1, __ATOMIC_RELAXED);
            return sock->fd;
        }
    }

    kfree(sock);
    return -ENFILE;
}

// 创建socket
int sys_socket(int domain, int type, int protocol) {
    unsigned long flags = aura_spin_lock_irqsave(&g_net_lock);
    int rc = socket_create_locked(domain, type, protocol);
    aura_spin_unlock_irqrestore(&g_net_lock, flags);
    return rc;
}

// 绑定地址
int sys_bind(int fd, const struct sockaddr *addr, int addrlen) {
    (void)addrlen;
    struct socket *sock = sock_from_fd(fd);
    if (!sock || !addr) return -EBADF;      /* 原实现未查 addr 为空 */
    if (!access_ok_any(addr, sizeof(struct sockaddr_in))) return -EFAULT;
    struct sockaddr_in *sin = (struct sockaddr_in *)addr;
    
    unsigned long flags = aura_spin_lock_irqsave(&g_net_lock);
    sock->local_addr = *sin;
    int rc = (sock->type == SOCK_DGRAM)
             ? udp_bind_locked(sock, ntohs(sin->sin_port)) : 0;
    aura_spin_unlock_irqrestore(&g_net_lock, flags);
    return rc;
}

// 监听连接
int sys_listen(int fd, int backlog) {
    struct socket *sock = sock_from_fd(fd);
    if (!sock) return -EBADF;
    if (sock->type != SOCK_STREAM) return -EOPNOTSUPP;
    
    unsigned long flags = aura_spin_lock_irqsave(&g_net_lock);
    /* 原实现丢弃 backlog，SYN 洪泛可无限占用连接槽。 */
    if (backlog <= 0) backlog = 1;
    if (backlog > 128) backlog = 128;
    sock->backlog = backlog;
    sock->tcp_state = TCP_LISTEN;
    aura_spin_unlock_irqrestore(&g_net_lock, flags);
    return 0;
}

// 接受连接
int sys_accept(int fd, struct sockaddr *addr, int *addrlen) {
    /* 注意【不要】在这里加 fd 范围前置判断：合法 fd 均 ≥ 0x4000 > MAX_SOCKETS，
       那样的判断会让 accept 永远返回 -EBADF；且裸索引 socket_table[fd] 与
       sock_from_fd 的解码规则不一致。解码唯一入口就是下面这行。 */
    struct socket *listen_sock = sock_from_fd(fd);
    if (!listen_sock || listen_sock->type != SOCK_STREAM) return -EOPNOTSUPP;
    if (addr && !access_ok_any(addr, sizeof(struct sockaddr_in))) return -EFAULT;
    if (addrlen && !access_ok_any(addrlen, sizeof(int))) return -EFAULT;
    
    struct sockaddr_in peer;
    bool have_peer = false;
    int result = -EAGAIN;
    
    unsigned long flags = aura_spin_lock_irqsave(&g_net_lock);
    // 查找已建立且【尚未被认领】的连接
    for (int i = 0; i < TCP_MAX_CONNECTIONS; i++) {
        if (tcp_conns[i].active && tcp_conns[i].sock == listen_sock &&
            !tcp_conns[i].accepted &&
            tcp_conns[i].state == TCP_ESTABLISHED) {
            
            // 创建新socket（锁内用内部入口，避免递归取同一把锁）
            int new_fd = socket_create_locked(AF_INET, SOCK_STREAM, 0);
            if (new_fd < 0) { result = new_fd; break; }
            
            struct socket *new_sock = sock_from_fd(new_fd);
            if (!new_sock) { result = -EBADF; break; }
            new_sock->state = SS_CONNECTED;
            new_sock->tcp_state = TCP_ESTABLISHED;
            new_sock->local_addr.sin_addr = tcp_conns[i].local_addr;
            new_sock->local_addr.sin_port = htons(tcp_conns[i].local_port);
            new_sock->remote_addr.sin_addr = tcp_conns[i].remote_addr;
            new_sock->remote_addr.sin_port = htons(tcp_conns[i].remote_port);
            peer = new_sock->remote_addr;
            have_peer = true;
            
            /* 连接改绑到新 socket 并标记已认领：否则返回的 fd 收不到数据，
               同一连接还可被反复 accept。 */
            tcp_conns[i].sock = new_sock;
            tcp_conns[i].accepted = true;
            result = new_fd;
            break;
        }
    }
    aura_spin_unlock_irqrestore(&g_net_lock, flags);
    
    /* 用户内存只在锁外写，避免持锁期间触碰应用地址。 */
    if (result >= 0 && have_peer) {
        if (addr) *(struct sockaddr_in *)addr = peer;
        if (addrlen) *addrlen = sizeof(struct sockaddr_in);
    }
    return result;
}

// 连接
int sys_connect(int fd, const struct sockaddr *addr, int addrlen) {
    (void)addrlen;
    struct socket *sock = sock_from_fd(fd);
    if (!sock || !addr) return -EBADF;
    if (!access_ok_any(addr, sizeof(struct sockaddr_in))) return -EFAULT;
    struct sockaddr_in *sin = (struct sockaddr_in *)addr;
    
    unsigned long flags = aura_spin_lock_irqsave(&g_net_lock);
    sock->remote_addr = *sin;
    
    if (sock->type == SOCK_STREAM) {
        // 创建TCP连接
        for (int i = 0; i < TCP_MAX_CONNECTIONS; i++) {
            if (!tcp_conns[i].active) {
                struct tcp_connection *conn = &tcp_conns[i];
                conn->active = true;
                conn->sock = sock;
                conn->local_addr = local_ip;
                conn->local_port = tcp_alloc_port();   /* 轮转+查重(原 10000+i) */
                conn->accepted = true;                 /* 本端发起: 无需 accept 认领 */
                conn->remote_addr = sin->sin_addr;
                conn->remote_port = ntohs(sin->sin_port);
                conn->state = TCP_SYN_SENT;
                conn->iss = 1000;                      /* 本端初始发送序号 */
                conn->snd_seq = conn->iss;
                conn->rcv_wnd = 65535;
                conn->syn_sent_us = 平台_取微秒();   /* 超时重传起点 */
                conn->syn_retries = 0;
                
                sock->local_addr.sin_addr = local_ip;
                sock->local_addr.sin_port = htons(conn->local_port);
                sock->tcp_state = TCP_SYN_SENT;
                sock->state = SS_CONNECTING;
                
                // 发送SYN
                int src = tcp_send_packet_locked(conn, TCP_SYN, NULL, 0);
                if (src != 0 && src != -EAGAIN) {
                    /* 真实发送失败：不留下永久 SYN_SENT 的半开连接，
                       归还槽位并把错误如实返回应用。 */
                    conn->active = false;
                    conn->accepted = false;
                    conn->state = TCP_CLOSE;
                    sock->tcp_state = TCP_CLOSE;
                    sock->state = SS_UNCONNECTED;
                    aura_spin_unlock_irqrestore(&g_net_lock, flags);
                    return src;
                }
                /* SYN 固定占一个序号（-EAGAIN 表示已缓存待 ARP 补发，稍后必发出）。 */
                conn->snd_seq = conn->iss + 1;
                aura_spin_unlock_irqrestore(&g_net_lock, flags);
                return -EINPROGRESS;  // 异步连接
            }
        }
        aura_spin_unlock_irqrestore(&g_net_lock, flags);
        return -ENOMEM;
    }
    
    sock->state = SS_CONNECTED;
    aura_spin_unlock_irqrestore(&g_net_lock, flags);
    return 0;
}

// 发送数据
int sys_send(int fd, const void *buf, int len, int flags) {
    (void)flags;
    struct socket *sock = sock_from_fd(fd);
    if (!sock) return -EBADF;
    if (len < 0) return -EINVAL;
    if (len == 0) return 0;
    if (!buf) return -EFAULT;
    if (!access_ok_any(buf, (size_t)len)) return -EFAULT;
    
    unsigned long lf = aura_spin_lock_irqsave(&g_net_lock);
    int rc;
    if (sock->type == SOCK_DGRAM) {
        rc = udp_send_locked(sock, (void *)buf, len);
    } else if (sock->type == SOCK_STREAM) {
        rc = -ENOTCONN;
        // 查找连接
        for (int i = 0; i < TCP_MAX_CONNECTIONS; i++) {
            if (tcp_conns[i].active && tcp_conns[i].sock == sock &&
                tcp_conns[i].state == TCP_ESTABLISHED) {
                rc = tcp_send_packet_locked(&tcp_conns[i], TCP_PSH | TCP_ACK,
                                            (void *)buf, len);
                break;
            }
        }
    } else {
        rc = -EOPNOTSUPP;
    }
    aura_spin_unlock_irqrestore(&g_net_lock, lf);
    return rc;
}

// 接收数据
int sys_recv(int fd, void *buf, int len, int flags) {
    struct socket *sock = sock_from_fd(fd);
    if (!sock) return -EBADF;
    /* en 为负时 min(len, skb->len) 为负，转入 memcpy 的 size_t
       变成巨值：一次 recv(fd, buf, -1, 0) 即内核越界读 + 向 buf 越界写。 */
    if (len < 0) return -EINVAL;
    if (len == 0) return 0;
    if (!buf) return -EFAULT;
    if (!access_ok_any(buf, (size_t)len)) return -EFAULT;
    
    unsigned long lf = aura_spin_lock_irqsave(&g_net_lock);
    /* 锁内复核：sock_from_fd 只是槽位解码，锁外取到的指针可能已被并发 close
       释放（同一 fd 两次 close / close 与 recv 并发）。 */
    sock = sock_from_fd(fd);
    if (!sock) {
        aura_spin_unlock_irqrestore(&g_net_lock, lf);
        return -EBADF;
    }
    // 从接收队列读取（UDP 与 TCP 现在【同径】入队: 队列元素 = 纯载荷）
    struct sk_buff *skb = skb_dequeue(&sock->receive_queue);
    if (!skb) {
        aura_spin_unlock_irqrestore(&g_net_lock, lf);
        if (flags & MSG_DONTWAIT) return -EAGAIN;
        /* 无阻塞原语：0 = 暂无数据，调用方轮询。0 与"对端已关闭"同值，
           关闭状态用 net_socket_state() 查询。 */
        return 0;
    }
    
    int copy_len = min(len, (int)skb->len);
    if (copy_len <= 0) {                 /* 空载荷段(带选项的纯 ACK): 直接丢弃 */
        kfree_skb(skb);
        aura_spin_unlock_irqrestore(&g_net_lock, lf);
        return 0;
    }
    /* 【稳定性】锁内不能碰用户内存：IF=0 下写用户页一旦触发缺页，内核会带着
       自旋锁进缺页路径 → 该核卡死。但也不能像原来那样放锁后再用 sock/skb：
       并发 close 会释放 sock(写已释放内存)，并发 recv 会让后段先返回(流乱序)。
       故锁内把载荷拷进内核临时块并完成余量回队，放锁后只对 tmp 做一次 memcpy，
       全程不再解引用 sock/skb。 */
    uint8_t *tmp = kmalloc((size_t)copy_len, GFP_ATOMIC);
    if (!tmp) {
        skb_queue_head(&sock->receive_queue, skb);   /* 取不出来就原样放回, 不丢数据 */
        aura_spin_unlock_irqrestore(&g_net_lock, lf);
        return -ENOMEM;
    }
    memcpy(tmp, skb->data, copy_len);
    /* 部分读不丢弃余量：剩余部分前移后放回队首（原小缓冲读取静默丢数据）。 */
    if (copy_len < (int)skb->len) {
        /* pull 失败说明剩余长度不成立：直接丢弃余量，不再放回队首 */
        if (!skb_pull(skb, (unsigned)copy_len)) {
            kfree_skb(skb);
        } else {
            skb_queue_head(&sock->receive_queue, skb);
        }
    } else {
        kfree_skb(skb);
    }
    aura_spin_unlock_irqrestore(&g_net_lock, lf);
    memcpy(buf, tmp, copy_len);
    kfree(tmp);
    return copy_len;
}

// 关闭socket
int sys_close_socket(int fd) {
    if (fd < SOCKET_FD_BASE || fd > SOCKET_FD_LAST) return -EBADF;
    
    unsigned long lf = aura_spin_lock_irqsave(&g_net_lock);
    /* 锁内用原子交换摘走槽位：原实现在锁外先 sock_from_fd 取指针、锁内
       直接释放，两核并发 close 同一 fd 会拿到同一份指针，后到者仍对已释放对象
       执行 purge/kfree（重复释放 + 在已释放内存里摘链 → 堆损坏/随机 panic）。
       xchg 后只有一方得到非 NULL，另一方按关闭已关闭的 fd 返回 -EBADF。 */
    struct socket *sock = __atomic_exchange_n(&socket_table[fd - SOCKET_FD_BASE],
                                              NULL, __ATOMIC_ACQ_REL);
    if (!sock) {
        aura_spin_unlock_irqrestore(&g_net_lock, lf);
        return -EBADF;
    }
    // 关闭TCP连接
    if (sock->type == SOCK_STREAM) {
        for (int i = 0; i < TCP_MAX_CONNECTIONS; i++) {
            if (tcp_conns[i].active && tcp_conns[i].sock == sock) {
                if (tcp_conns[i].state == TCP_ESTABLISHED) {
                    tcp_send_packet_locked(&tcp_conns[i], TCP_FIN | TCP_ACK, NULL, 0);
                    tcp_conns[i].state = TCP_FIN_WAIT1;
                }
                /* 必须立刻解绑：本函数随后 kfree(sock)，留下野指针会 UAF，
                   active 不清零还会泄漏连接槽。取舍：无定时器，不等挥手完成，
                   代价是迟到的 FIN/ACK 找不到连接（静默丢弃，收计数仍记）。 */
                tcp_conns[i].sock = NULL;
                tcp_conns[i].active = false;
                tcp_conns[i].accepted = false;
                tcp_conns[i].state = TCP_CLOSE;
            }
        }
    }
    /* 释放 UDP 端口登记, 否则端口永久占用(原实现从不摘除) */
    for (int p = 0; p < UDP_MAX_PORTS; p++)
        if (udp_sockets[p] == sock) udp_sockets[p] = NULL;
    
    // 释放资源
    skb_queue_purge(&sock->receive_queue);
    kfree(sock);
    __atomic_fetch_sub(&socket_count, 1, __ATOMIC_RELAXED);
    aura_spin_unlock_irqrestore(&g_net_lock, lf);
    
    return 0;
}

// ============================================================================
// 网络协议栈模块统计（ 供终端"网络状态"接真实 API）
// ============================================================================
static uint64_t net_stats_rx = 0, net_stats_tx = 0, net_stats_arp = 0,
                 net_stats_icmp = 0, net_stats_udp = 0, net_stats_tcp = 0,
                 net_stats_arp_tx = 0, net_stats_icmp_tx = 0,
                 net_stats_udp_tx = 0, net_stats_tcp_tx = 0;

/* 计数器语义（互不重叠、收发可辨）：
   1=收帧 2=发帧；3/4/5/6=ARP/ICMP/UDP/TCP 收；7/8/9/10=同协议发。 */
void net_stats_bump(uint32_t kind) {
    switch (kind) {
        case 1: net_stats_rx++; break;
        case 2: net_stats_tx++; break;
        case 3: net_stats_arp++; break;
        case 4: net_stats_icmp++; break;
        case 5: net_stats_udp++; break;
        case 6: net_stats_tcp++; break;
        case 7: net_stats_arp_tx++; break;
        case 8: net_stats_icmp_tx++; break;
        case 9: net_stats_udp_tx++; break;
        case 10: net_stats_tcp_tx++; break;
        default: break;
    }
}

/* 安全追加，返回新的已用长度，绝不越界（原累加 snprintf 返回值会写越界）。 */
static int nq_add(char *out, int cap, int n, const char *fmt, ...) {
    if (!out || cap <= 0 || n < 0) return 0;
    if (n >= cap) return cap;                       /* 已满: 不再写 */
    va_list ap; va_start(ap, fmt);
    int r = vsnprintf(out + n, (size_t)(cap - n), fmt, ap);
    va_end(ap);
    if (r < 0) return n;
    return (n + r >= cap) ? cap : (n + r);          /* 截断则记为"满" */
}

/* 网络状态查询（终端 网络状态 命令真实数据源） */
int net_status_query(char *out, int cap) {
    if (!out || cap < 64) return -1;
    int n = 0;
    n = nq_add(out, cap, n,
        "网络协议栈模块: 已初始化\n"
        "  IP: %d.%d.%d.%d  网关: %d.%d.%d.%d  掩码: %d.%d.%d.%d\n",
        local_ip.s_addr & 0xFF, (local_ip.s_addr >> 8) & 0xFF,
        (local_ip.s_addr >> 16) & 0xFF, (local_ip.s_addr >> 24) & 0xFF,
        gateway_ip.s_addr & 0xFF, (gateway_ip.s_addr >> 8) & 0xFF,
        (gateway_ip.s_addr >> 16) & 0xFF, (gateway_ip.s_addr >> 24) & 0xFF,
        subnet_mask.s_addr & 0xFF, (subnet_mask.s_addr >> 8) & 0xFF,
        (subnet_mask.s_addr >> 16) & 0xFF, (subnet_mask.s_addr >> 24) & 0xFF);
    n = nq_add(out, cap, n,
        "  帧:  收 %llu  发 %llu\n"
        "  ARP  收 %llu / 发 %llu\n"
        "  ICMP 收 %llu / 发 %llu\n"
        "  UDP  收 %llu / 发 %llu\n"
        "  TCP  收 %llu / 发 %llu\n",
        (unsigned long long)net_stats_rx, (unsigned long long)net_stats_tx,
        (unsigned long long)net_stats_arp, (unsigned long long)net_stats_arp_tx,
        (unsigned long long)net_stats_icmp, (unsigned long long)net_stats_icmp_tx,
        (unsigned long long)net_stats_udp, (unsigned long long)net_stats_udp_tx,
        (unsigned long long)net_stats_tcp, (unsigned long long)net_stats_tcp_tx);
    /* 附带网卡寄存器诊断：协议栈计数只说明"打算"收发，硬件状态才说明真的动了。 */
    {
        extern int e1000e_diag(char *out, int cap);
        if (n < cap - 1) {
            int dn = e1000e_diag(out + n, cap - n);
            if (dn > 0) n += dn;
        }
    }
    /* ARP 表由收包 tick 并发改写：持锁快照条目数并在锁内格式化。 */
    unsigned long lf = aura_spin_lock_irqsave(&g_net_lock);
    n = nq_add(out, cap, n, "\n  ARP 表: %d 条(最多显示 8 条)", arp_entry_count);
    for (int i = 0; i < arp_entry_count && i < 8; i++) {
        if (arp_table[i].valid) {
            n = nq_add(out, cap, n, "\n    %d.%d.%d.%d -> %02x:%02x:%02x:%02x:%02x:%02x",
                arp_table[i].ip_addr.s_addr & 0xFF, (arp_table[i].ip_addr.s_addr >> 8) & 0xFF,
                (arp_table[i].ip_addr.s_addr >> 16) & 0xFF, (arp_table[i].ip_addr.s_addr >> 24) & 0xFF,
                arp_table[i].mac_addr.addr[0], arp_table[i].mac_addr.addr[1],
                arp_table[i].mac_addr.addr[2], arp_table[i].mac_addr.addr[3],
                arp_table[i].mac_addr.addr[4], arp_table[i].mac_addr.addr[5]);
        }
    }
    aura_spin_unlock_irqrestore(&g_net_lock, lf);
    return n;
}

// ============================================================================
// 网络协议栈模块初始化
// ============================================================================

/* 严格 IP 解析：恰好 4 段、每段 1..3 位、整串用尽、无空段。
   原实现不看尾部/空段，"1.2.3.4.5" 静默变 1.2.3.4。 */
static int parse_ip(const char *str, uint8_t *out) {
    if (!str || !out) return -1;
    const char *p = str;
    for (int i = 0; i < 4; i++) {
        int digits = 0, val = 0;
        while (*p >= '0' && *p <= '9') {
            val = val * 10 + (*p - '0');
            p++; digits++;
            if (digits > 3) return -1;
        }
        if (digits == 0) return -1;                /* 空段 */
        if (val > 255) return -1;
        out[i] = (uint8_t)val;
        if (i < 3) { if (*p != '.') return -1; p++; }
    }
    return (*p == '\0') ? 0 : -1;                 /* 尾部必须用尽 */
}

// 配置网络
/* s_addr = 帧字节流小端读值（192.168.1.100 → 0x6401A8C0），与收包侧口径一致。 */
static uint32_t ip4_to_u32(const uint8_t *b) {
    return ((uint32_t)b[3] << 24) | ((uint32_t)b[2] << 16) |
           ((uint32_t)b[1] << 8) | (uint32_t)b[0];
}

void net_config(const char *ip, const char *gateway, const char *netmask) {
    /* 每项都校验：非法值保留原值并报错（原忽略返回值，写错即静默变 0.0.0.0）。 */
    uint8_t b[4];
    if (parse_ip(ip, b) == 0) local_ip.s_addr = ip4_to_u32(b);
    else printk("网络配置: IP 地址非法, 保留原值: %s\n", ip ? ip : "(null)");
    if (parse_ip(gateway, b) == 0) gateway_ip.s_addr = ip4_to_u32(b);
    else printk("网络配置: 网关地址非法, 保留原值: %s\n", gateway ? gateway : "(null)");
    if (parse_ip(netmask, b) == 0) subnet_mask.s_addr = ip4_to_u32(b);
    else printk("网络配置: 掩码非法, 保留原值: %s\n", netmask ? netmask : "(null)");
    
    printk("网络配置:\n");
    printk("  IP: %s\n", ip);
    printk("  网关: %s\n", gateway);
    printk("  子网掩码: %s\n", netmask);
}

// 初始化网络协议栈模块
int net_stack_init(void) {
    printk("网络协议栈模块: 初始化...\n");
    
    // 初始化ARP表
    memset(arp_table, 0, sizeof(arp_table));
    arp_entry_count = 0;
    
    // 初始化socket表
    memset(socket_table, 0, sizeof(socket_table));
    socket_count = 0;
    
    // 初始化TCP连接表
    memset(tcp_conns, 0, sizeof(tcp_conns));
    
    // 默认配置
    net_config("10.0.2.15", "10.0.2.2", "255.255.255.0");   /* QEMU user 网络标准 */

    /* 源 MAC 取网卡真实值；硬编码与网卡 PAR 不一致会让 QEMU 丢弃所有回包。 */
    extern int e1000e_get_mac(uint8_t out[6]);
    uint8_t mac[6];
    if (e1000e_get_mac(mac) == 0) {
        net_set_mac(mac);
    } else {
        static const uint8_t def_mac[6] = {0x00, 0x11, 0x22, 0x33, 0x44, 0x55};
        net_set_mac(def_mac);    /* 无网卡（纯内存模式）时用默认 */
    }

    printk("网络协议栈模块: 初始化完成\n");
    return 0;
}

/* 终端联网测试轮询连接状态。1=已连接 / 0=连接中 / -1=无效 */
int net_connect_state(int fd) {
    struct socket *s = sock_from_fd(fd);
    if (!s) return -1;
    if (s->state == SS_CONNECTED) return 1;
    /* 约定保持不变（>0=已连接、<0=失败）；浏览器/播放器/tls12 依赖此语义，
       关闭另编为正值会被当成已连接。精确状态用 net_socket_state()。 */
    if (s->state == SS_DISCONNECTING) return -1;
    return 0;
}

/* 套接字精确状态：-1=编号无效 / 0=连接中 / 1=已连接 / 2=对端已关闭（半关闭）。
   sys_recv 的 0 兼表"无数据"与"已关闭"，此函数补上区分通道。 */
int net_socket_state(int fd) {
    struct socket *s = sock_from_fd(fd);
    if (!s) return -1;
    if (s->state == SS_CONNECTED) return 1;
    if (s->state == SS_DISCONNECTING) return 2;
    return 0;
}

/* 主动 ping——发 ICMP echo request（终端"连通"命令真实实现） */
int net_ping_start(const char *ipstr) {
    /* 返回码区分原因（空参/地址非法/内存不足/发送失败），原四种全返 -1。 */
    if (!ipstr || !*ipstr) return -1;                  /* 未给地址 */
    uint8_t b[4];
    if (parse_ip(ipstr, b) != 0) return -2;            /* 地址格式非法 */
    unsigned long flags = aura_spin_lock_irqsave(&g_net_lock);
    g_ping_target.s_addr = ((uint32_t)b[3] << 24) | ((uint32_t)b[2] << 16) |
                           ((uint32_t)b[1] << 8) | (uint32_t)b[0];
    struct sk_buff *skb = alloc_skb(sizeof(struct icmphdr) + 32 + sizeof(struct iphdr) + ETH_HLEN,
                                    GFP_ATOMIC);
    if (!skb) {
        aura_spin_unlock_irqrestore(&g_net_lock, flags);
        return -3;                                     /* 内存不足 */
    }
    skb_reserve(skb, ETH_HLEN + sizeof(struct iphdr));
    struct icmphdr *ic = (struct icmphdr *)skb_put(skb, sizeof(struct icmphdr) + 32);
    /* skb_put 越界返回 NULL：后面逐字段写 ICMP 头会写 NULL。持锁中，须先放锁再返回 */
    if (!ic) {
        kfree_skb(skb);
        aura_spin_unlock_irqrestore(&g_net_lock, flags);
        return -3;                                     /* 内存不足 */
    }
    ic->type = ICMP_ECHO;
    ic->code = 0;
    ic->checksum = 0;
    /* d/sequence 是独立字段且须网络序（原共用同一块存储，报文里 id≡seq）。 */
    ic->un.echo.id = htons(0x1234);
    ic->un.echo.sequence = htons(1);
    memset((uint8_t *)ic + 8, 0xAB, 32);
    ic->checksum = ip_checksum(ic, sizeof(struct icmphdr) + 32);
    g_ping_pending = true;
    g_ping_reply = false;
    g_ping_rtt = 0;
    g_ping_t0 = (uint32_t)平台_取微秒();
    int rc = ip_send(skb, local_ip, g_ping_target, IPPROTO_ICMP, NULL);
    if (rc != 0 && rc != -EAGAIN) { g_ping_pending = false; }   /* 发送失败(网卡/链路) */
    if (rc == 0 || rc == -EAGAIN) net_stats_bump(8);    /* ICMP 发计数(含"已缓存待 ARP 补发") */
    aura_spin_unlock_irqrestore(&g_net_lock, flags);
    return (rc != 0 && rc != -EAGAIN) ? -4 : 0;
}

/* ping 结果轮询。1=已收到 reply(可带 RTT) / 0=等待中 / -1=未发起 */
int net_ping_result(int *rtt_us) {
    unsigned long flags = aura_spin_lock_irqsave(&g_net_lock);
    int rc_s;
    if (!g_ping_pending) {
        rc_s = -1;
    } else if (g_ping_reply) {
        if (rtt_us) *rtt_us = (int)g_ping_rtt;
        g_ping_pending = false;
        rc_s = 1;
    } else {
        rc_s = 0;
    }
    aura_spin_unlock_irqrestore(&g_net_lock, flags);
    return rc_s;
}

// 网络包接收入口
void netif_receive_packet(struct sk_buff *skb) {
    if (!skb || skb->len < ETH_HLEN) {
        kfree_skb(skb);
        return;
    }
    /* 收包(tick, IF=0)与 syscall 侧共用协议栈状态，整段持锁；
       锁内不再调用任何会取 g_net_lock 的公开入口（只调 *_locked/内部函数）。 */
    unsigned long flags = aura_spin_lock_irqsave(&g_net_lock);
    
    struct ethhdr *eth_hdr = (struct ethhdr *)skb->data;
    uint16_t proto = ntohs(eth_hdr->h_proto);
    net_stats_bump(1);                    /* 帧级收计数(含 ARP, 原只统计 IP) */
    
    // 移除以太网头
    /* pull 失败说明帧长不足（入口已校验 len>=ETH_HLEN），属防御性判空 */
    if (!skb_pull(skb, ETH_HLEN)) {
        kfree_skb(skb);
        aura_spin_unlock_irqrestore(&g_net_lock, flags);
        return;
    }
    
    switch (proto) {
        case ETH_P_ARP:
            arp_rcv(skb);
            break;
        case ETH_P_IP:
            ip_rcv(skb);
            break;
        default:
            /* 未知以太类型静默丢弃(Ipv6/RARP 等会在本系统里刷屏), 帧级收计数已在上方记 */
            kfree_skb(skb);
            break;
    }
    
    aura_spin_unlock_irqrestore(&g_net_lock, flags);
}
