#!/usr/bin/env bash
# ============================================================================
# pack_aura.sh — AuraOS 应用软件 .aua 自描述包封包脚本
# ----------------------------------------------------------------------------
# 把一个标准 ELF 用户态应用包成 .aua 执行包：
#   头部(12B) = 魔数 "AURA" | ver(u8) | meta_len(u32 LE) | reserved(3B)
#   元数据     = key=value\n... (显示名/图标/颜色等, 文本)
#   内嵌体     = 标准 ELF64 (内核 ELF加载器 直接校验 e_magic=0x464C457F)
#   图标块     = 可选，包尾 BGRA 原始像素（宽×高×4），元数据里写 icon=宽,高
#
# 用法: ./pack_aura.sh <输入.elf> <输出.aua> "<元数据文本>" [图标.png]
#   元数据文本示例:
#     "name=WJGLQ\ndisplay=文件管理器\nicon=0\ncolor=0xFFFFC94A\nversion=1.0"
#   传图标时脚本会自动把 icon 改写成 "宽,高"，并把像素追加到包尾。
#   桌面/窗口管理器按通用规则读取：icon=宽,高 + 包尾最后 宽*高*4 字节，
#   应用因此是自包含的（图标随包走，不接受任何外部硬编码表）。
# ============================================================================
set -e

if [ $# -lt 3 ]; then
    echo "用法: $0 <输入.elf> <输出.aua> \"<元数据文本>\" [图标.png]" >&2
    exit 1
fi

IN_ELF="$1"
OUT_AURA="$2"
META="$3"
ICON_PNG="${4:-}"
ICON_SIZE="${AURA_ICON_SIZE:-96}"

if [ ! -f "$IN_ELF" ]; then
    echo "错误: 输入 ELF 不存在: $IN_ELF" >&2
    exit 1
fi

# 动态基址自检：产物不得含 32 位绝对寻址（R_X86_64_32/32S）。
# 这两类重定位把地址截成 32 位，装载到任意基址后必然错；不看应用名，一律拒绝。
BAD32=$(readelf -rW "$IN_ELF" 2>/dev/null | grep -cE 'R_X86_64_(32|32S)') || BAD32=0
if [ "$BAD32" -ne 0 ]; then
    echo "错误: $IN_ELF 含 $BAD32 处 R_X86_64_32/32S，无法在任意基址装载" >&2
    readelf -rW "$IN_ELF" | grep -E 'R_X86_64_(32|32S)' | head -5 >&2
    exit 1
fi

# 计算元数据长度
META_LEN=${#META}

# 构造 12 字节头部(魔数"AURA"4B + ver u8 + meta_len u32 LE + 保留 3B)
# AURA = 0x48 0x44 0x55 0x4E ; ver=1
HEADER=$(printf 'AURA')
# meta_len 拆 4 字节小端
B0=$(( META_LEN & 0xFF ))
B1=$(( (META_LEN >> 8) & 0xFF ))
B2=$(( (META_LEN >> 16) & 0xFF ))
B3=$(( (META_LEN >> 24) & 0xFF ))

# 用 python3 (WSL 自带) 精确拼装头部 + 元数据 + ELF (+ 图标块), 避免 printf 多字节/字节序坑
python3 - "$IN_ELF" "$OUT_AURA" "$META" "$ICON_PNG" "$ICON_SIZE" <<'PYEOF'
import sys, struct, re
inp, outp, meta, icon_png, icon_size = sys.argv[1], sys.argv[2], sys.argv[3], sys.argv[4], int(sys.argv[5])

blob = b''
if icon_png:
    if icon_png.endswith('.bgra'):
        # 预转换好的原始像素（gen_icon_bgra.py 产出）：B,G,R,A，边长由文件长度反推。
        blob = open(icon_png, 'rb').read()
        sz = icon_size
        if sz <= 0 or sz > 256 or len(blob) != sz * sz * 4:
            raise SystemExit("图标文件长度不是 %d*%d*4: %s" % (sz, sz, icon_png))
    else:
        try:
            from PIL import Image
        except ImportError:
            raise SystemExit("缺少 Pillow（直接传 .png 需要）：py -3 -m pip install pillow\n"
                             "或先跑 scripts/gen_icon_bgra.py 生成 .bgra 再打包")
        sz = icon_size
        if sz <= 0 or sz > 256:
            raise SystemExit("AURA_ICON_SIZE 必须在 1..256")
        img = Image.open(icon_png).convert('RGBA').resize((sz, sz), Image.LANCZOS)
        px = img.tobytes()
        # RGBA -> BGRA：内核 fbcon_draw_color_scaled 的输入字节序。
        out = bytearray(sz * sz * 4)
        for i in range(sz * sz):
            out[i * 4 + 0] = px[i * 4 + 2]
            out[i * 4 + 1] = px[i * 4 + 1]
            out[i * 4 + 2] = px[i * 4 + 0]
            out[i * 4 + 3] = px[i * 4 + 3]
        blob = bytes(out)
    # 删掉旧 icon= 行，再追加资源规格（值含逗号 = 包尾图标块）。
    meta = re.sub(r'(?:^|[;\n])\s*icon\s*=[^;\n]*', '', meta)
    meta = meta.strip(';\n ')
    meta = (meta + ';' if meta else '') + 'icon=%d,%d' % (sz, sz)

meta_b = meta.encode('utf-8')
with open(inp, 'rb') as f:
    elf = f.read()
assert elf[:4] == b'\x7fELF', "输入不是标准 ELF 文件"
header = b'AURA' + struct.pack('<B', 1) + struct.pack('<I', len(meta_b)) + b'\x00\x00\x00'
with open(outp, 'wb') as f:
    f.write(header)
    f.write(meta_b)
    f.write(elf)
    if blob:
        f.write(blob)
print("[pack_aura] %s -> %s (meta_len=%d icon=%d total=%d)" % (
    inp, outp, len(meta_b), len(blob), len(header) + len(meta_b) + len(elf) + len(blob)))
PYEOF
