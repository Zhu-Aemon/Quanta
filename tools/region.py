import numpy as np
from PIL import Image

win = np.array(Image.open("build/window.png").convert("RGB")).astype(int)
ref = np.array(Image.open("build/shot.png").convert("RGB")).astype(int)

# 窗口截图含边框：客户区从 (8,31) 开始，1264x821
ox, oy, cw, ch = 8, 31, 1264, 821
client = win[oy:oy + ch, ox:ox + cw]
print("client crop:", client.shape)

ref_resized = np.array(Image.fromarray(ref.astype(np.uint8)).resize((cw, ch), Image.LANCZOS)).astype(int)
diff = np.abs(client - ref_resized).sum(axis=2)
print("mean abs diff:", round(float(diff.mean()), 2))
print("px diff>60:", int((diff > 60).sum()), f"({(diff > 60).sum() / diff.size * 100:.2f}%)")

print("\n各区域背景色 (client vs ref):")
for name, (y, x) in {
    "菜单栏": (10, 600), "标签栏": (50, 600), "编辑区": (400, 700),
    "侧栏": (400, 100), "状态栏": (810, 600), "活动栏": (400, 20),
}.items():
    print(f"  {name:6s} {client[y, x].tolist()}  vs  {ref_resized[y, x].tolist()}")
