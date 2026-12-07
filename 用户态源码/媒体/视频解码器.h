/* ============================================================================
 * 媒体/视频解码器.h —— baseline JPEG + MJPEG AVI 解码接口
 * 实现见 媒体/视频解码器.c(用户态: 定点整数 IDCT, 无浮点/无 SIMD 依赖)
 * ==========================================================================*/
#ifndef MEDIA_VIDEO_DECODER_H
#define MEDIA_VIDEO_DECODER_H

#include <stdint.h>
#include <stddef.h>

#define AVI_MAX_FRAMES 512

/* MJPEG AVI 容器解析结果(与 视频播放器.c 本地 AviInfo 布局一致) */
typedef struct {
    int      width, height;      /* 视频帧尺寸 */
    int      fps_num, fps_den;   /* 帧率 */
    uint8_t  *data;              /* 整个文件缓冲(调用方所有) */
    uint32_t size;
    int      frames;
    uint32_t *frame_off;         /* 每帧 JPEG 数据偏移(avi_open 分配 / avi_close 释放) */
    uint32_t *frame_len;
} AviInfo;

/* 解码 JPEG → ARGB 缓冲(0xAARRGGBB, 调用方负责 kfree)。返回 0 成功。 */
int jpeg_decode(const uint8_t *data, uint32_t size, uint32_t **out, int *out_w, int *out_h);

/* 解析 AVI(MJPEG)。返回 0 成功。 */
int avi_open(const uint8_t *data, uint32_t size, AviInfo *avi);

/* 解码第 idx 帧 → ARGB(调用方负责 kfree)。返回 0 成功。 */
int avi_frame_decode(const AviInfo *avi, int idx, uint32_t **out, int *w, int *h);

/* 释放 avi_open 分配的帧索引表。 */
void avi_close(AviInfo *avi);

/* 版本串 */
const char *codec_get_version(void);

#endif /* MEDIA_VIDEO_DECODER_H */
