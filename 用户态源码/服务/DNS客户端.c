// ============================================================================
// DNS 客户端 v1.0  —— AuraOS 域名解析
//   · UDP 53 A 记录查询（☴ sys_socket/sys_bind/sys_connect/
//     sys_send/sys_recv，异步状态机：dns_start() 发起 → dns_poll() 轮询，
//     绝不阻塞调度器（run-to-completion 铁律））
//   · 解析：响应头校验(ID/QR/RCODE) → 跳过问题区 → 遍历回答区取 A 记录
//     （支持压缩指针 0xC0 名称跳跃）
//   · DNS 服务器默认 10.0.2.3（QEMU slirp 内建转发），可 dns_set_server 改
// ============================================================================

#include <stdint.h>
#include <stdbool.h>
#include <string.h>
#include "Aura内核唯一总契约头.h"

/* 常量 */
#define DNS_AF_INET        2
#define DNS_SOCK_DGRAM     2
#define DNS_PORT           53
#define DNS_QUERY_MAX      128
#define DNS_RESP_MAX       512
#define DNS_TIMEOUT_US     3000000ULL

/* 默认 DNS：10.0.2.3（VirtualBox/Slirp NAT 内建）——sin_addr 按网络序(大端)存储 */
static uint32_t g_dns_server = 0x0302000AUL;   /* 网络序: 内存 0A 00 02 03 = 10.0.2.3 */

/* 查询状态 */
static int      g_dns_fd = -1;
static uint16_t g_dns_id = 0x4A21;
static char     g_dns_host[64] = "";
static uint64_t g_dns_tick = 0;
static bool     g_dns_pending = false;

/* 字节序助手（网络栈 htons 未导出到 Aura内核唯一总契约头.h，自备） */
static uint16_t dn_htons(uint16_t v) { return (uint16_t)((v << 8) | (v >> 8)); }

/* 设置 DNS 服务器（点分十进制，如 "10.0.2.3"）——返回 0 成功 */
int dns_set_server(const char *ip) {
    uint32_t a = 0, oct = 0;
    int dots = 0;
    if (!ip) return -1;
    for (const char *q = ip; ; q++) {
        if (*q >= '0' && *q <= '9') oct = oct * 10 + (uint32_t)(*q - '0');
        else {
            if (oct > 255) return -1;
            a = (a << 8) | (oct & 0xFF); oct = 0; dots++;
            if (!*q) break;
        }
    }
    if (dots != 4) return -1;
    g_dns_server = a;   /* 网络序大端 */
    return 0;
}

/* 名字编码：www.example.com → \x03www\x07example\x03com\x00 */
static int dn_encode_name(const char *host, uint8_t *out) {
    int n = 0;
    while (*host) {
        const char *dot = strchr(host, '.');
        int len = dot ? (int)(dot - host) : (int)strlen(host);
        if (len <= 0 || len > 63 || n + len + 2 >= DNS_QUERY_MAX - 5) return -1;
        out[n++] = (uint8_t)len;
        memcpy(out + n, host, (size_t)len);
        n += len;
        host = dot ? dot + 1 : host + len;
    }
    out[n++] = 0;
    return n;
}

/* 发起查询（返回 0 成功 / -1 失败；结果经 dns_poll 异步取得） */
int dns_start(const char *host) {
    if (!host || !host[0]) return -1;

    /* 清理旧 fd */
    if (g_dns_fd >= 0) { sys_close_socket(g_dns_fd); g_dns_fd = -1; }
    g_dns_pending = false;

    g_dns_fd = sys_socket(DNS_AF_INET, DNS_SOCK_DGRAM, 0);
    if (g_dns_fd < 0) return -1;

    /* 绑定随机本地端口 */
    struct { uint16_t sin_family; uint16_t sin_port; uint32_t sin_addr; char sin_zero[8]; } lsin;
    memset(&lsin, 0, sizeof(lsin));
    lsin.sin_family = DNS_AF_INET;
    g_dns_id = (uint16_t)(g_dns_id + 0x6D2B);
    lsin.sin_port = dn_htons((uint16_t)(20000 + (g_dns_id % 10000)));
    sys_bind(g_dns_fd, (const void *)&lsin, sizeof(lsin));

    /* connect 到 DNS 服务器:53 */
    struct { uint16_t sin_family; uint16_t sin_port; uint32_t sin_addr; char sin_zero[8]; } sin;
    memset(&sin, 0, sizeof(sin));
    sin.sin_family = DNS_AF_INET;
    sin.sin_port = dn_htons(DNS_PORT);
    sin.sin_addr = g_dns_server;
    sys_connect(g_dns_fd, (const void *)&sin, sizeof(sin));

    /* 构造查询包 */
    uint8_t q[DNS_QUERY_MAX];
    memset(q, 0, sizeof(q));
    uint16_t id = g_dns_id;
    q[0] = (uint8_t)(id >> 8); q[1] = (uint8_t)(id & 0xFF);
    q[2] = 0x01; q[3] = 0x00;              /* RD=1 */
    q[4] = 0; q[5] = 1;                     /* QDCOUNT=1 */
    int nl = dn_encode_name(host, q + 12);
    if (nl < 0) { sys_close_socket(g_dns_fd); g_dns_fd = -1; return -1; }
    q[12 + nl]     = 0;                     /* QTYPE=A */
    q[12 + nl + 1] = 1;
    q[12 + nl + 2] = 0;                     /* QCLASS=IN */
    q[12 + nl + 3] = 1;
    int qlen = 12 + nl + 4;

    if (sys_send(g_dns_fd, q, qlen, 0) < 0) {
        sys_close_socket(g_dns_fd); g_dns_fd = -1;
        return -1;
    }
    snprintf(g_dns_host, sizeof(g_dns_host), "%s", host);
    g_dns_tick = platform_get_time_us();
    g_dns_pending = true;
    return 0;
}

/* 跳过 DNS 名称（支持压缩指针） */
static int dn_skip_name(const uint8_t *buf, int pos, int buflen) {
    while (pos < buflen) {
        uint8_t b = buf[pos];
        if (b == 0) return pos + 1;          /* 名称结束 */
        if ((b & 0xC0) == 0xC0) return pos + 2;  /* 压缩指针 */
        pos += 1 + b;
    }
    return -1;
}

/* 轮询解析结果：返回 1 成功(ip_out 网络序大端) / 0 进行中 / -1 失败 */
int dns_poll(uint32_t *ip_out) {
    if (!g_dns_pending || g_dns_fd < 0) return -1;

    uint8_t buf[DNS_RESP_MAX];
    int n = sys_recv(g_dns_fd, buf, sizeof(buf), 0);
    if (n > 0) {
        if (n < 12) { g_dns_pending = false; return -1; }
        uint16_t rid = (uint16_t)((buf[0] << 8) | buf[1]);
        if (rid != g_dns_id) return 0;       /* 他人响应，忽略 */
        if ((buf[2] & 0x80) == 0) return 0;  /* 非响应 */
        if ((buf[3] & 0x0F) != 0) {          /* RCODE != 0 */
            g_dns_pending = false;
            return -1;
        }
        uint16_t qd = (uint16_t)((buf[4] << 8) | buf[5]);
        uint16_t an = (uint16_t)((buf[6] << 8) | buf[7]);
        int pos = 12;
        /* 跳过问题区 */
        for (int i = 0; i < qd; i++) {
            pos = dn_skip_name(buf, pos, n);
            if (pos < 0 || pos + 4 > n) { g_dns_pending = false; return -1; }
            pos += 4;                        /* TYPE + CLASS */
        }
        /* 回答区找 A 记录 */
        for (int i = 0; i < an; i++) {
            pos = dn_skip_name(buf, pos, n);
            if (pos < 0 || pos + 10 > n) { g_dns_pending = false; return -1; }
            uint16_t rtype = (uint16_t)((buf[pos] << 8) | buf[pos + 1]);
            uint16_t rdlen = (uint16_t)((buf[pos + 8] << 8) | buf[pos + 9]);
            pos += 10;
            if (rtype == 1 && rdlen == 4 && pos + 4 <= n) {   /* A 记录 */
                uint32_t ip = ((uint32_t)buf[pos] << 24) | ((uint32_t)buf[pos + 1] << 16) |
                              ((uint32_t)buf[pos + 2] << 8) | (uint32_t)buf[pos + 3];
                if (ip_out) *ip_out = ip;
                g_dns_pending = false;
                return 1;
            }
            pos += rdlen;
            if (pos > n) { g_dns_pending = false; return -1; }
        }
        g_dns_pending = false;
        return -1;                           /* 无 A 记录 */
    }
    /* 超时 */
    if (platform_get_time_us() - g_dns_tick > DNS_TIMEOUT_US) {
        g_dns_pending = false;
        return -1;
    }
    return 0;
}

/* 便捷：同步式查询（阻塞轮询 ≤3s，调用方需确认可在主循环外使用）。
   返回 1 成功(ip_out 网络序) / 0 超时 / -1 失败 */
int dns_query_sync(const char *host, uint32_t *ip_out) {
    if (dns_start(host) != 0) return -1;
    for (int i = 0; i < 300; i++) {          /* 10ms×300 = 3s */
        int r = dns_poll(ip_out);
        if (r == 1) return 1;
        if (r == -1) return -1;
        /* 轻量忙等（一次查询期间，调用方通常处于网络状态机） */
        volatile uint32_t z = 0;
        for (volatile uint32_t k = 0; k < 40000; k++) z += k;
        (void)z;
    }
    return 0;
}
