/* 媒体/解压.h —— DEFLATE/gzip 解压接口(实现见 媒体/解压.c) */
#ifndef MEDIA_INFLATE_H
#define MEDIA_INFLATE_H

#include <stddef.h>
#include <stdint.h>

/* 裸 DEFLATE 流(无头); PNG 的 IDAT 跳过 2 字节 zlib 头后调用。返回 0 成功。 */
int inflate_raw(const uint8_t *in, size_t in_len, uint8_t *out, size_t out_cap, size_t *out_len);

/* gzip(RFC1952) 完整流解压。返回 0 成功。 */
int gzip_decompress(const uint8_t *src, size_t src_size, uint8_t *dst, size_t dst_cap, size_t *dst_len);

#endif /* MEDIA_INFLATE_H */
