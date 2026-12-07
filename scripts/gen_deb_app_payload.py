#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""把真实 .deb 文件转成 C 数组（用户态嵌入用）。

为什么这样做而不是改内核：
  用户明确要求"不允许用户态的给内核加硬编码"、"可以动态加载"。
  所以本地 deb 的投递走【用户态应用自带载荷】这条路：
    deb 文件 → C 数组 → 编进用户态应用 → 应用写进目录树 →
    再从目录树按路径动态找到并安装。
  全程不动内核（内核只提供 sys_open/sys_write 等通用 syscall）。

用法: python3 gen_deb_app_payload.py <in.deb> <out.c> <symbol_prefix>
"""
import sys, os


def main():
    if len(sys.argv) < 4:
        print("用法: gen_deb_app_payload.py <in.deb> <out.c> <sym_prefix>")
        return 1
    src, dst, prefix = sys.argv[1], sys.argv[2], sys.argv[3]
    data = open(src, 'rb').read()

    # 每个字节打成一个十六进制常量，纯 ASCII，避免任何编码问题
    lines = []
    lines.append("/* 自动生成，请勿手改：由 scripts/gen_deb_app_payload.py 从真实 .deb 生成 */")
    lines.append("/* 源文件: %s (%d 字节) */" % (os.path.basename(src), len(data)))
    lines.append("")
    lines.append("const unsigned char %s[] = {" % prefix)
    per = 16
    for i in range(0, len(data), per):
        chunk = data[i:i + per]
        lines.append("    " + " ".join("0x%02x," % b for b in chunk))
    lines.append("};")
    lines.append("const unsigned long %s_len = %dUL;" % (prefix, len(data)))
    lines.append("")

    text = "\n".join(lines)
    # 只在内容变化时重写，避免无谓触发重编译
    old = None
    if os.path.exists(dst):
        old = open(dst, encoding='utf-8').read()
    if old != text:
        open(dst, 'w', encoding='utf-8', newline='\n').write(text)
        print("  生成 %s (%d 字节, %d 个十六进制常量)" % (dst, len(data), len(data)))
    else:
        print("  %s 已是最新" % dst)
    return 0


if __name__ == '__main__':
    sys.exit(main())
