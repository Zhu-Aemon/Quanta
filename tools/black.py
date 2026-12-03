import numpy as np
from PIL import Image

w = np.array(Image.open("build/window.png").convert("RGB")).astype(int)
black = w.sum(axis=2) < 12
print("shape", w.shape, "black px", int(black.sum()))

rows = np.where(black.any(axis=1))[0]
cols = np.where(black.any(axis=0))[0]
print("black rows", int(rows.min()), int(rows.max()), "cols", int(cols.min()), int(cols.max()))

rs = black.sum(axis=1)
cs = black.sum(axis=0)
print("rows with black>100:", [(i, int(v)) for i, v in enumerate(rs) if v > 100][:6])
print("cols with black>100:", [(i, int(v)) for i, v in enumerate(cs) if v > 100][:6])

print("top-left 8x8 mean:", w[:8, :8].mean(axis=(0, 1)).round(1).tolist())
print("px(100,100):", w[100, 100].tolist(), " px(400,600):", w[400, 600].tolist())
print("px(850,600):", w[850, 600].tolist(), " px(859,600):", w[859, 600].tolist())
