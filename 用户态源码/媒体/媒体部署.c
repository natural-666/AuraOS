/* ============================================================================
 * 媒体/媒体部署.c —— 内嵌演示素材落盘 + 解码器自检
 * 从 媒体/视频解码器.c 拆出: 解码库只负责解码, 素材数据由本模块落盘。
 * 依赖: 内核导出 kmalloc/kfree/sys_mkdir/sys_create_file/sys_open/sys_write/
 *       sys_close + 媒体素材.c 的 g_media_* 数据。
 * ==========================================================================*/
#include <stdint.h>
#include <stddef.h>
#include <string.h>
#include "Aura内核唯一总契约头.h"
#include "视频解码器.h"     /* AviInfo / avi_open / avi_frame_decode / jpeg_decode */

/* ==================== 媒体素材落盘（ 启动部署测试素材） ==================== */

extern int sys_mkdir(const char *path);   /* sys_create_file/sys_open/sys_write/sys_close 在 Aura内核唯一总契约头.h */

static int media_write_file(const char *path, const void *data, uint32_t size) {
    if (sys_create_file(path) < 0 && sys_create_file(path) != -2) return -1;
    int fd = sys_open(path, 0x1 /*O_WRONLY*/, 0644);
    if (fd < 0) return -1;
    uint32_t off = 0;
    while (off < size) {
        ssize_t n = sys_write(fd, (const char *)data + off, size - off);
        if (n <= 0) { sys_close(fd); return -1; }
        off += (uint32_t)n;
    }
    sys_close(fd);
    return 0;
}

/* 部署内嵌媒体素材到内存 FS：
     /as/SPBFQ/demo.avi   （视频播放器演示）
     /as/HHLLQ/pic.jpg    （浏览器图片渲染演示） */
int media_deploy(void) {
    extern const unsigned char g_media_demo_avi[];
    extern const unsigned char g_media_pic_jpg[];
    extern const unsigned int g_media_demo_avi_len;
    extern const unsigned int g_media_pic_jpg_len;
    sys_mkdir("/as");
    sys_mkdir("/as/SPBFQ");
    sys_mkdir("/as/HHLLQ");
    int r1 = media_write_file("/as/SPBFQ/demo.avi",
                              g_media_demo_avi, g_media_demo_avi_len);
    int r2 = media_write_file("/as/HHLLQ/pic.jpg",
                              g_media_pic_jpg, g_media_pic_jpg_len);
    /* CSS 测试页（验证浏览器 CSS 子集） */
    static const char style_html[] =
        "<!DOCTYPE html>\n<html><head><title>CSS 样式测试</title>\n"
        "<style>\n"
        "h1 { color: #ffcc00; text-align: center; }\n"
        "p { color: #8ae2ff; }\n"
        ".note { color: #ff88aa; background-color: #333333; padding-left: 24px; }\n"
        "#footer { color: #909090; text-align: right; }\n"
        ".hidden { display: none; }\n"
        "a { color: #6ab8ff; }\n"
        "</style>\n</head><body>\n"
        "<h1>CSS 样式测试</h1>\n"
        "<p>默认蓝色段落文字。</p>\n"
        "<p class=\"note\">带灰色背景和缩进的注释块。</p>\n"
        "<p style=\"color:#ff4444\">内联样式红色文字。</p>\n"
        "<p class=\"hidden\">这条会被 display:none 隐藏。</p>\n"
        "<p id=\"footer\">右对齐页脚文字。</p>\n"
        "<a href=\"#\">这是链接。</a>\n"
        "</body></html>\n";
    int r3 = media_write_file("/as/HHLLQ/style.html",
                              (const uint8_t *)style_html, (uint32_t)strlen(style_html));
    /* 自检：解码 pic.jpg + demo.avi 首帧，验证解码器真实工作 */
    {
        uint32_t *img = NULL; int iw = 0, ih = 0;
        if (jpeg_decode(g_media_pic_jpg, g_media_pic_jpg_len, &img, &iw, &ih) == 0) {
            printk("媒体: JPEG 自检 OK — %dx%d 像素解码成功\n", iw, ih);
            kfree(img);
        } else {
            printk("媒体: JPEG 自检失败\n");
        }
        AviInfo avi;
        if (avi_open(g_media_demo_avi, g_media_demo_avi_len, &avi) == 0) {
            printk("媒体: AVI 自检 OK — %dx%d · %d 帧\n", avi.width, avi.height, avi.frames);
            uint32_t *f0 = NULL; int fw = 0, fh = 0;
            if (avi_frame_decode(&avi, 0, &f0, &fw, &fh) == 0) {
                printk("媒体: AVI 首帧解码 OK — %dx%d\n", fw, fh);
                kfree(f0);
            }
            avi_close(&avi);
        } else {
            printk("媒体: AVI 自检失败\n");
        }
    }
    printk("媒体: demo.avi 落盘 %s, pic.jpg 落盘 %s, style.html 落盘 %s\n",
           r1 == 0 ? "OK" : "FAIL", r2 == 0 ? "OK" : "FAIL", r3 == 0 ? "OK" : "FAIL");
    return (r1 == 0 && r2 == 0 && r3 == 0) ? 0 : -1;
}
