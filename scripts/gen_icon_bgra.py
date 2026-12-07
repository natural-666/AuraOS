"""把 Aura桌面2.0 下的应用图标 PNG 转成 .bgra 原始像素文件。

用法：
    py -3 scripts/gen_icon_bgra.py [--边长 96] [--预览]

输出：用户态源码/icons/<应用名>.bgra（B,G,R,A，边长×边长×4 字节）

这些文件只是**构建期素材**：pack_aura.sh 把它们追加到各自 .aua 的包尾，
元数据写 icon=宽,高。桌面/窗口管理器运行期按通用规则从包内取图标，
不认识任何具体应用名 —— 应用因此是自包含的。
依赖：Pillow（py -3 -m pip install pillow）
"""

from pathlib import Path
import argparse

try:
    from PIL import Image
except ImportError:  # pragma: no cover
    raise SystemExit("缺少 Pillow：py -3 -m pip install pillow")

根 = Path(__file__).resolve().parents[2]
素材 = 根 / "用户态源码" / "Aura桌面2.0"
出目录 = 根 / "用户态源码" / "icons"

# (源 PNG, 输出名)
图标表 = [
    ("任务管理器.png", "任务管理器"),
    ("文件管理器.png", "文件管理器"),
    ("设置.png", "设置"),
]


def main() -> None:
    ap = argparse.ArgumentParser()
    ap.add_argument("--边长", type=int, default=96)
    ap.add_argument("--预览", action="store_true")
    a = ap.parse_args()

    边 = a.边长
    if 边 <= 0 or 边 > 256:
        raise SystemExit("边长必须在 1..256")

    if not a.预览:
        出目录.mkdir(parents=True, exist_ok=True)

    for 文件, 名 in 图标表:
        源 = 素材 / 文件
        if not 源.exists():
            raise SystemExit(f"找不到图标：{源}")
        img = Image.open(源).convert("RGBA").resize((边, 边), Image.LANCZOS)
        px = img.tobytes()
        n = 边 * 边
        # RGBA -> BGRA：内核 fbcon_draw_color_scaled 的输入字节序。
        out = bytearray(n * 4)
        for i in range(n):
            out[i * 4 + 0] = px[i * 4 + 2]
            out[i * 4 + 1] = px[i * 4 + 1]
            out[i * 4 + 2] = px[i * 4 + 0]
            out[i * 4 + 3] = px[i * 4 + 3]
        目标 = 出目录 / f"{名}.bgra"
        if a.预览:
            print(f"{文件} -> {目标} ({边}x{边}, {len(out)} 字节)")
        else:
            目标.write_bytes(bytes(out))
            print(f"OK {目标} ({len(out)} 字节)")


if __name__ == "__main__":
    main()
