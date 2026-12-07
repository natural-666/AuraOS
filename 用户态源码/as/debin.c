/* ============================================================================
 * as/本debin的应用.c — 本地 deb 安装器（纯用户态，不改内核）
 * ----------------------------------------------------------------------------
 * 目的：在没有网络的情况下，验证"本地 deb → 目录树 → 动态查找 → 安装"整条链路。
 *
 * 为什么放在用户态而不是内核（用户明确要求）：
 *   · "不允许用户态的给内核加硬编码" —— 本地 deb 的投递不能变成内核里的一条
 *     路径常量或扩展名分支；
 *   · "目录树里任意位置找到文件，然后可以启动加载" —— 应由用户态按路径
 *     sys_open 动态查找，内核只提供通用 syscall。
 *
 * 三段流程（每段都对应一个可独立验证的判据）：
 *   ① 投递：把【编译进本应用】的 deb 载荷写到目录树 /usr/root/wd/ 下
 *          ⇒ 判据：写完后 sys_open 能重新打开该路径，且头部为 "!<arch>\n"
 *   ② 查找：按【路径】动态打开文件、stat 取长度（不是靠内核常量）
 *          ⇒ 判据：长度与载荷一致
 *   ③ 安装：把读到的字节交给既有 deb 安装器 deb_install_from_mem()
 *          ⇒ 判据：返回 0 且 /usr/bin/aura-hello 出现
 *
 * 说明：载荷由 scripts/gen_deb_app_payload.py 从真实 .deb 生成（dpkg-deb 打的
 *   标准 ar 归档，gzip 压缩的 control.tar.gz / data.tar.gz）。
 * ==========================================================================*/
#include "../libc/ulib.h"

/* 由 scripts/gen_deb_app_payload.py 生成（应用侧嵌入，不是内核数据） */
extern const unsigned char g_local_deb_payload[];
extern const unsigned long g_local_deb_payload_len;

/* 安装目标路径：与终端输入保持一致。
   终端的输入路径会被规整为小写，而 VFS 查找区分大小写 —— 故用全小写路径，
   这样"用户在终端里敲的路径"与"VFS 里存在的路径"必然一致。 */
#define DEB_DIR   "/usr/root/wd"
#define DEB_PATH  DEB_DIR "/aura-hello.deb"

/* 系统调用：终端/应用侧既有的 thin wrapper（ulib.h 已声明一部分，这里补全） */
extern int  sys_open(const char *path, int flags, int mode);
extern long sys_read(int fd, void *buf, unsigned long count);
extern long sys_write(int fd, const void *buf, unsigned long count);
extern int  sys_close(int fd);
/* ============================================================================
 * 【动态加载：用服务查找，而不是直接绑内核符号】
 * ----------------------------------------------------------------------------
 * deb_install_from_mem 是【经服务注册表注册的用户态服务】
 *   （见 用户态源码/服务/软件包服务.c: kapi_svc_register("deb_install_from_mem", ...)），
 * 不是内核里的固定函数。所以正确做法是【动态查找】它的函数指针再调用 ——
 * 这样：
 *   · 内核里不需要为它留任何硬编码（符合"不允许用户态的给内核加硬编码"）；
 *   · 服务实现可以整体替换/换版本，应用不必重新链接；
 *   · 与 Linux 的 dlsym/插件模型同构。
 * svc_lookup 本身是内核导出函数（通用查找原语），应用直接调用它即可。
 * ==========================================================================*/
extern void *svc_lookup(const char *name);

typedef int (*deb_install_fn)(const void *deb, unsigned long size, int force);

static int write_payload_to_tree(void) {
    /* 目录可能不存在 —— 先建（已存在会失败，属正常，忽略返回值）。
       sys_mkdir 在 ulib.h 里是单参数签名（无 mode）。 */
    sys_mkdir(DEB_DIR);

    int fd = sys_open(DEB_PATH, 1 /*O_WRONLY*/, 0644);
    if (fd < 0) {
        printf("[debin] 无法创建 %s (fd=%d)\n", DEB_PATH, fd);
        return -1;
    }
    unsigned long off = 0;
    while (off < g_local_deb_payload_len) {
        unsigned long chunk = g_local_deb_payload_len - off;
        if (chunk > 4096) chunk = 4096;
        long n = sys_write(fd, g_local_deb_payload + off, chunk);
        if (n <= 0) { printf("[debin] 写入失败 off=%lu\n", off); sys_close(fd); return -1; }
        off += (unsigned long)n;
    }
    sys_close(fd);
    printf("[debin] ① 已投递到目录树: %s (%lu 字节)\n",
           DEB_PATH, g_local_deb_payload_len);
    return 0;
}

/* 按【路径】动态查找并整体读入内存 —— 不依赖任何内核侧常量 */
static unsigned char *read_by_path(const char *path, unsigned long *out_len) {
    int fd = sys_open(path, 0 /*O_RDONLY*/, 0);
    if (fd < 0) { printf("[debin] 打不开: %s\n", path); return 0; }

    /* 两遍读：第一遍量长度（这样不依赖 stat 接口是否可用） */
    unsigned long sz = 0;
    { char b[4096]; long n; while ((n = sys_read(fd, b, sizeof(b))) > 0) sz += (unsigned long)n; }
    sys_close(fd);
    if (sz == 0) { printf("[debin] 文件为空: %s\n", path); return 0; }

    unsigned char *buf = (unsigned char *)kmalloc(sz, 0);
    if (!buf) { printf("[debin] 内存不足 %lu 字节\n", sz); return 0; }

    fd = sys_open(path, 0, 0);
    if (fd < 0) { kfree(buf); return 0; }
    unsigned long off = 0;
    { char b[4096]; long n;
      while ((n = sys_read(fd, b, sizeof(b))) > 0 && off < sz) {
          unsigned long c = (unsigned long)n;
          if (off + c > sz) c = sz - off;
          memcpy(buf + off, b, c);
          off += c;
      } }
    sys_close(fd);
    *out_len = off;
    return buf;
}

int main(int argc, char **argv) {
    (void)argc; (void)argv;
    printf("[debin] 本地 deb 安装器（纯用户态）\n");

    /* ① 投递 */
    if (write_payload_to_tree() != 0) return 1;

    /* ② 动态查找 —— 按路径打开，并校验头部以证明拿到的确实是 deb */
    unsigned long sz = 0;
    unsigned char *deb = read_by_path(DEB_PATH, &sz);
    if (!deb) return 1;
    int ar_ok = (sz >= 8 && deb[0] == '!' && deb[1] == '<' && deb[2] == 'a' &&
                 deb[3] == 'r' && deb[4] == 'c' && deb[5] == 'h' && deb[6] == '>');
    printf("[debin] ② 动态查找: %s -> %lu 字节, 头部 %s\n",
           DEB_PATH, sz, ar_ok ? "\"!<arch>\" 正确" : "异常");
    printf("[debin]    原始载荷 %lu 字节, %s\n", g_local_deb_payload_len,
           (sz == g_local_deb_payload_len) ? "长度一致" : "长度不一致");
    if (!ar_ok) { kfree(deb); return 1; }

    /* ③ 安装（动态查找服务，不硬绑内核符号） */
    deb_install_fn inst = (deb_install_fn)svc_lookup("deb_install_from_mem");
    if (!inst) {
        printf("[debin] ③ 服务 deb_install_from_mem 未注册（软件包服务未启动？）\n");
        kfree(deb);
        return 1;
    }
    printf("[debin] ③ 动态查到服务 deb_install_from_mem @%p\n", (void *)inst);
    int r = inst(deb, sz, 1 /*force：本地包跳过依赖检查*/);
    printf("[debin] ③ 安装返回 %d (%s)\n", r, r == 0 ? "成功" : "失败");
    if (r != 0) { kfree(deb); return 1; }

    /* 验证安装产物确实落到树上 */
    int vfd = sys_open("/usr/bin/aura-hello", 0, 0);
    if (vfd >= 0) {
        sys_close(vfd);
        printf("[debin] ④ 已安装: /usr/bin/aura-hello (%s)\n", "存在");
    } else {
        printf("[debin] ④ 未找到 /usr/bin/aura-hello（安装可能未落盘）\n");
    }

    kfree(deb);
    printf("[debin] 完成\n");
    return 0;
}
