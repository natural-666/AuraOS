/* ============================================================================
 * as/服务/软件包服务.c — AuraOS 软件包管理服务(用户态 .aua)
 * ----------------------------------------------------------------------------
 * [瘦身架构] 软件包管理模块已移出内核(实现源码现位于本目录: 服务/软件包管理.c、
 * 服务/deb_payload.c), 改由本服务以用户态 .aua 常驻运行: 启动后把软件包相关
 * 符号的 handler 注册进内核"服务注册表"(kapi_svc_register), 内核导出表的同名
 * 薄壳据此转发到本服务的实现。
 *
 * 本版(P1)接入真实实现: 服务/软件包管理.c 的 deb_* 与 pkg_* 全部注册, 使命令行
 *   `软件包 install-deb / pkg ...` 能力在【用户态】恢复, 内核不再内置。
 * 服务主循环【绝不 exit】——退出会触发内核 svc_purge_tasks 清除所有注册槽。
 * ==========================================================================*/

#include "../libc/ulib.h"

/* 真实实现来自 服务/软件包管理.c(与本站同一 ELF 链接)。
 * 声明签名与定义在 x86-64 上 ABI 一致(uint8_t=unsigned char, size_t=unsigned long,
 * bool=int)。注册名必须与 内核导出符号.c 的 svc_lookup 名字逐字一致。 */
extern int deb_install_from_mem(const unsigned char *deb, unsigned long size, bool force);
extern int deb_install_embedded(bool force);
extern int pkg_install(const char *name);
extern int pkg_install_aura(const char *src_path);
extern int pkg_remove(const char *name, bool purge);
extern int pkg_list_installed(void);
extern int pkg_show(const char *name);
extern int pkg_source_list(void);
extern int pkg_search(const char *keyword);

/* ---- 用户态服务入口: 由 crt0._start 调用 ---- */
int main(int argc, char **argv) {
    (void)argc; (void)argv;
    printk("[SVC] 软件包服务启动: 注册 deb_*/pkg_* 转发口...\n");
    /* 注册名 == 内核导出表 svc_lookup 的名字(见 内核导出符号.c 薄壳) */
    kapi_svc_register("pkg_list_installed",   (void *)pkg_list_installed);
    kapi_svc_register("pkg_install",          (void *)pkg_install);
    kapi_svc_register("pkg_install_aura",     (void *)pkg_install_aura);
    kapi_svc_register("pkg_remove",           (void *)pkg_remove);
    kapi_svc_register("pkg_show",             (void *)pkg_show);
    kapi_svc_register("pkg_source_list",      (void *)pkg_source_list);
    kapi_svc_register("pkg_search",           (void *)pkg_search);
    kapi_svc_register("deb_install_embedded", (void *)deb_install_embedded);
    kapi_svc_register("deb_install_from_mem", (void *)deb_install_from_mem);
    printk("[SVC] 软件包服务已注册 9 个符号, 驻留运行中\n");
    /* 常驻循环: 绝不可 exit(否则内核 purge 掉全部注册) */
    for (;;) {
        task_yield();
    }
    return 0;
}
