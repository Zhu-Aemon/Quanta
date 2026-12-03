"""对比窗口截图和 --png 参考渲染：定位窗口里哪些区域不对。"""
import numpy as np
from PIL import Image

win = np.array(Image.open("build/window.png").convert("RGB")).astype(int)
ref = np.array(Image.open("build/shot.png").convert("RGB")).astype(int)
print("window", win.shape, "reference", ref.shape)

print("\n窗口四角:", win[0, 0].tolist(), win[0, -1].tolist(), win[-1, 0].tolist())
print("参考四角:", ref[0, 0].tolist(), ref[0, -1].tolist(), ref[-1, 0].tolist())

for name, img in (("window", win), ("reference", ref)):
    flat = img.reshape(-1, 3)
    black = int((flat.sum(axis=1) < 12).sum())
    white = int((flat.sum(axis=1) > 750).sum())
    print(f"{name}: 纯黑={black} ({black / len(flat) * 100:.1f}%)  纯白={white} ({white / len(flat) * 100:.1f}%)  唯一色={len(np.unique(flat, axis=0))}")

ink = (win.sum(axis=2) < 700)
rowsum = ink.sum(axis=1)
empty_rows = [i for i, v in enumerate(rowsum) if v == 0]
print(f"\nwindow 全空行数={len(empty_rows)} / {len(rowsum)}")
if empty_rows:
    runs, s, prev = [], empty_rows[0], empty_rows[0]
    for r in empty_rows[1:]:
        if r != prev + 1:
            runs.append((s, prev))
            s = r
        prev = r
    runs.append((s, prev))
    print("  空行区间(前10):", runs[:10])
