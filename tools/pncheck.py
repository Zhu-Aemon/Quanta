"""在 --png 无头渲染结果里检查活动栏图标：豆腐块 = 所有图标指纹相同。"""
import numpy as np
from PIL import Image

a = np.array(Image.open(r"D:\Quanta\build\pn-check.png").convert("RGB")).astype(int)
print("shape", a.shape)

fps = []
print("\n活动栏图标:")
for i in range(4):
    y0 = 24 + 8 + i * 46
    box = a[y0:y0 + 46, 0:48]
    ink = box.sum(axis=2) < 600
    ys, xs = np.where(ink)
    if len(ys) == 0:
        print(f"  图标{i}: 空白")
        fps.append(None)
        continue
    bw, bh = xs.max() - xs.min() + 1, ys.max() - ys.min() + 1
    print(f"  图标{i}: ink={int(ink.sum()):4d}  bbox={bw}x{bh}")
    fps.append((int(ink.sum()), bw, bh))

box = a[860 - 48:860 - 2, 0:48]
ink = box.sum(axis=2) < 600
ys, xs = np.where(ink)
if len(ys):
    bw, bh = xs.max() - xs.min() + 1, ys.max() - ys.min() + 1
    print(f"  齿轮: ink={int(ink.sum()):4d}  bbox={bw}x{bh}")
    fps.append((int(ink.sum()), bw, bh))

valid = [f for f in fps if f]
print(f"\n{len(valid)} 个图标, {len(set(valid))} 种不同指纹")
if len(valid) >= 4 and len(set(valid)) == 1:
    print("结论: *** 仍是豆腐块 ***")
else:
    print("结论: 各不相同 -> 图标正常")
