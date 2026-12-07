/* ============================================================================
 * crypto.h —— AuraOS 自研密码学原语（全自研，零第三方代码）
 *   · SHA-256        (FIPS 180-4)
 *   · HMAC-SHA256
 *   · AES-128-CBC    (加/解密)
 *   · 大整数模幂 bignum (用于 RSA)
 *   · RSA 公钥加密 (PKCS#1 v1.5, 客户端密钥交换)
 *   · X.509/DER 解析 (提取服务器 RSA 公钥)
 *   供 TLS1.2 客户端与后续安全模块复用。
 * ==========================================================================*/
#ifndef AURA_CRYPTO_H
#define AURA_CRYPTO_H

#include <stddef.h>
#include <stdint.h>

/* ---- 基础常量 ---- */
#define SHA256_BLOCK 64
#define SHA256_DIGEST 32

/* ---- SHA-256 ---- */
typedef struct {
    uint32_t h[8];
    uint64_t len;        /* 已处理比特数 */
    uint8_t  buf[64];
    size_t   bufn;
} sha256_ctx_t;

void sha256_init(sha256_ctx_t *c);
void sha256_update(sha256_ctx_t *c, const uint8_t *data, size_t len);
void sha256_final(sha256_ctx_t *c, uint8_t out[SHA256_DIGEST]);
void sha256(const uint8_t *data, size_t len, uint8_t out[SHA256_DIGEST]);

/* ---- HMAC-SHA256 ---- */
void hmac_sha256(const uint8_t *key, size_t klen,
                 const uint8_t *msg, size_t mlen,
                 uint8_t out[SHA256_DIGEST]);

/* ---- AES-128 ---- */
#define AES128_KEY 16
#define AES128_BLOCK 16

void aes128_set_key(const uint8_t key[AES128_KEY]);
/* CBC 加/解密（ivec 为 16 字节，原地或异用皆可，调用方维护 IV 副本） */
void aes128_cbc_encrypt(const uint8_t *in, uint8_t *out, size_t len,
                        const uint8_t iv[AES128_BLOCK]);
void aes128_cbc_decrypt(const uint8_t *in, uint8_t *out, size_t len,
                        const uint8_t iv[AES128_BLOCK]);

/* ---- 大整数（基 2^32，小端：words[0] 为最低位）---- */
#define BN_WORDS 64   /* 最多 2048 bit */
typedef struct {
    uint32_t w[BN_WORDS];
    int n;            /* 有效字数 (n>=1) */
} bn_t;

void bn_init(bn_t *a);
void bn_from_bytes(bn_t *a, const uint8_t *buf, int len);  /* 大端字节 -> bn */
void bn_to_bytes(const bn_t *a, uint8_t *buf, int len);    /* bn -> 大端字节 */
int  bn_cmp(const bn_t *a, const bn_t *b);
void bn_mul(const bn_t *a, const bn_t *b, bn_t *out);
void bn_mod(const bn_t *a, const bn_t *m, bn_t *out);      /* out = a mod m */
void bn_modexp(const bn_t *base, const bn_t *exp, const bn_t *mod, bn_t *out);

/* ---- RSA 公钥（仅加密/验签所需）---- */
typedef struct {
    bn_t n;   /* 模数 */
    bn_t e;   /* 公钥指数 (通常 65537) */
} rsa_pub_t;

/* PKCS#1 v1.5 加密：用 pub 加密 inlen 字节明文，输出到 out（长度=密钥字节数）。
   返回输出字节数，失败返回 <0。 */
int rsa_pkcs1_v15_encrypt(const rsa_pub_t *pub,
                          const uint8_t *in, int inlen,
                          uint8_t *out);

/* ---- X.509 / DER 解析：从证书 DER 提取 RSA 公钥 ---- */
/* 解析 DER 证书，提取 SubjectPublicKey(RSA n,e)。成功返回 0，out 填充。 */
int x509_extract_rsa_pubkey(const uint8_t *der, int derlen, rsa_pub_t *out);

/* ---- 伪随机：基于内核 getrandom + 时间扰动 ---- */
void crypto_rand(uint8_t *buf, size_t len);

#endif /* AURA_CRYPTO_H */
