"""抓活动栏图标区域，判断是真字形还是豆腐块。

豆腐块的特征：每个图标的墨量和包围盒几乎一模一样（同一个方框字形）。
真字形：墨量和包围盒各不相同。
"""
import ctypes
from ctypes import wintypes

import numpy as np
from PIL import Image

u = ctypes.windll.user32
g = ctypes.windll.gdi32

hwnd = u.FindWindowW("QuantaWindow", None)
print("hwnd", hwnd)
if not hwnd:
    raise SystemExit("窗口没开")

r = wintypes.RECT()
u.GetWindowRect(hwnd, ctypes.byref(r))
w, h = r.right - r.left, r.bottom - r.top


class BIH(ctypes.Structure):
    _fields_ = [("biSize", wintypes.DWORD), ("biWidth", wintypes.LONG), ("biHeight", wintypes.LONG),
                ("biPlanes", wintypes.WORD), ("biBitCount", wintypes.WORD),
                ("biCompression", wintypes.DWORD), ("biSizeImage", wintypes.DWORD),
                ("biXPelsPerMeter", wintypes.LONG), ("biYPelsPerMeter", wintypes.LONG),
                ("biClrUsed", wintypes.DWORD), ("biClrImportant", wintypes.DWORD)]


hdc = u.GetWindowDC(hwnd)
mem = g.CreateCompatibleDC(hdc)
bmp = g.CreateCompatibleBitmap(hdc, w, h)
g.SelectObject(mem, bmp)
u.PrintWindow(hwnd, mem, 2)
bi = BIH(ctypes.sizeof(BIH), w, -h, 1, 32, 0, 0, 0, 0, 0, 0)
buf = ctypes.create_string_buffer(w * h * 4)
g.GetDIBits(mem, bmp, 0, h, buf, ctypes.byref(bi), 0)
img = Image.frombuffer("RGBA", (w, h), buf, "raw", "BGRA", 0, 1).convert("RGB")
g.DeleteObject(bmp)
g.DeleteDC(mem)
u.ReleaseDC(hwnd, hdc)

# 客户区从 (8,31) 开始
client = np.array(img).astype(int)[31:31 + 821, 8:8 + 1264]
img.save(r"D:\Quanta\build\icons.png")

print("\n活动栏图标（kMenuH=24，图标间隔 46，栏宽 48）:")
fingerprints = []
for i in range(4):
    y0 = 24 + 8 + i * 46
    box = client[y0:y0 + 46, 0:48]
    ink = box.sum(axis=2) < 600
    ys, xs = np.where(ink)
    if len(ys) == 0:
        print(f"  图标{i}: 空白")
        fingerprints.append(None)
        continue
    bw, bh = xs.max() - xs.min() + 1, ys.max() - ys.min() + 1
    print(f"  图标{i}: ink={int(ink.sum()):4d}  bbox={bw}x{bh}")
    fingerprints.append((int(ink.sum()), bw, bh))

# 齿轮（底部）
box = client[821 - 48:821 - 2, 0:48]
ink = box.sum(axis=2) < 600
ys, xs = np.where(ink)
if len(ys):
    print(f"  齿轮: ink={int(ink.sum()):4d}  bbox={xs.max()-xs.min()+1}x{ys.max()-ys.min()+1}")
    fingerprints.append((int(ink.sum()), xs.max()-xs.min()+1, ys.max()-ys.min()+1))

valid = [f for f in fingerprints if f]
unique = set(valid)
print(f"\n{len(valid)} 个图标，{len(unique)} 种不同指纹")
if len(valid) >= 4 and len(unique) == 1:
    print("结论: *** 全部相同 -> 仍是豆腐块 ***")
elif len(unique) >= len(valid) - 1:
    print("结论: 各不相同 -> 图标正常")
else:
    print("结论: 部分相同，需要看截图")
