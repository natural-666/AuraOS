/* ============================================================================
 * tls12.h —— AuraOS 自研 TLS 1.2 客户端（全自研，零第三方代码）
 * 支持套件：TLS_RSA_WITH_AES_128_CBC_SHA256 (0x003C)
 * 依赖：crypto.c（SHA256/HMAC/AES128/RSA/X.509）
 * 网络：复用内核 TCP（sys_socket/sys_connect/sys_send/sys_recv）与 DNS。
 * 说明：实现完整握手 + 记录层（CBC + HMAC-SHA256）。证书不做 CA 链校验
 *       （缺内置 CA 根，仅提取服务器公钥完成密钥交换），后续可补信任锚。
 * ==========================================================================*/
#ifndef AURA_TLS12_H
#define AURA_TLS12_H

#include <stddef.h>
#include <stdint.h>

typedef struct tls_ctx tls_ctx_t;

/* 完成一次 TLS 握手并连接。host 用于 SNI 与 DNS 解析；port 通常 443。
   成功返回非 NULL 上下文，失败返回 NULL。 */
tls_ctx_t *tls_connect(const char *host, int port);

/* 发送应用数据（明文），内部加密封装为 TLS 记录。返回发送的字节数或 <0。 */
int tls_write(tls_ctx_t *c, const uint8_t *data, int len);

/* 读取应用数据（解密后）。返回解密字节数，0=对端关闭，<0=错误。 */
int tls_read(tls_ctx_t *c, uint8_t *buf, int len);

/* 发送 CloseNotify 并释放。 */
void tls_close(tls_ctx_t *c);

#endif /* AURA_TLS12_H */
