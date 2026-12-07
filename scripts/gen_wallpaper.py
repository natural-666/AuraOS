"""把 壁纸.png 转成 Rust 静态 ARGB 数组（1920x1080）。

用法：
    py -3 scripts/gen_wallpaper.py [--宽 1920] [--高 1080] [--预览]

输出：用户态源码/Aura桌面2.0/Aura桌面主程序2.0/src/壁纸数据.rs
依赖：Pillow（py -3 -m pip install pillow）
"""

from pathlib import Path
import argparse

try:
    from PIL import Image
except ImportError:  # pragma: no cover
    raise SystemExit("缺少 Pillow：py -3 -m pip install pillow")

根 = Path(__file__).resolve().parents[2]
源 = 根 / "用户态源码" / "Aura桌面2.0" / "壁纸.png"
出 = 根 / "用户态源码" / "Aura桌面2.0" / "Aura桌面主程序2.0" / "src" / "壁纸数据.rs"


def main() -> None:
    ap = argparse.ArgumentParser()
    ap.add_argument("--宽", type=int, default=1920)
    ap.add_argument("--高", type=int, default=1080)
    ap.add_argument("--每行", type=int, default=8)
    ap.add_argument("--预览", action="store_true")
    a = ap.parse_args()

    if not 源.exists():
        raise SystemExit(f"找不到壁纸：{源}")

    img = Image.open(源).convert("RGBA").resize((a.宽, a.高), Image.LANCZOS)
    px = img.tobytes()  # RGBA8
    n = a.宽 * a.高

    if a.预览:
        print(f"{源.name} {img.size} -> {a.宽}x{a.高}, {n} px")
        return

    行 = []
    for i in range(n):
        r, g, b, al = px[i * 4], px[i * 4 + 1], px[i * 4 + 2], px[i * 4 + 3]
        行.append(f"0x{al:02X}{r:02X}{g:02X}{b:02X},")
        行.append("\n" if (i + 1) % a.每行 == 0 else "")

    头 = [
        "// 由 壁纸.png 自动生成：1920x1080 ARGB，勿手改。",
        "// 生成：py -3 scripts/gen_wallpaper.py",
        "",
        f"pub const 壁纸宽: u32 = {a.宽};",
        f"pub const 壁纸高: u32 = {a.高};",
        "",
        f"pub static 壁纸像素: [u32; {n}] = [",
    ]
    出.write_text("\n".join(头) + "\n" + "".join(行) + "\n];\n", encoding="utf-8")

    print(f"OK {n} px -> {出} ({出.stat().st_size / 1024 / 1024:.1f} MB)")


if __name__ == "__main__":
    main()
