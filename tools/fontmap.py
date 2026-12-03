"""检查 QuantaIcons.ttf 里有哪些码点，和 workspace.cpp 用的是否对得上。"""
import struct

path = "assets/fonts/QuantaIcons.ttf"
data = open(path, "rb").read()
print("font size", len(data), "bytes")

num_tables = struct.unpack(">H", data[4:6])[0]
tables = {}
for i in range(num_tables):
    off = 12 + i * 16
    tag = data[off:off + 4].decode("latin-1")
    toff, tlen = struct.unpack(">II", data[off + 8:off + 16])
    tables[tag] = (toff, tlen)
print("tables:", sorted(tables))

coff, _ = tables["cmap"]
n = struct.unpack(">H", data[coff + 2:coff + 4])[0]
sub = fmt = None
for i in range(n):
    rec = coff + 4 + i * 8
    pid, eid, so = struct.unpack(">HHI", data[rec:rec + 8])
    s = coff + so
    f = struct.unpack(">H", data[s:s + 2])[0]
    if f == 4 and sub is None:
        sub, fmt = s, 4
    if f == 12:
        sub, fmt = s, 12

codepoints = set()
if fmt == 4:
    segx2 = struct.unpack(">H", data[sub + 6:sub + 8])[0]
    seg = segx2 // 2
    endo = sub + 14
    starto = endo + segx2 + 2
    deltao = starto + segx2
    rangeo = deltao + segx2
    for i in range(seg):
        end = struct.unpack(">H", data[endo + i * 2:endo + i * 2 + 2])[0]
        start = struct.unpack(">H", data[starto + i * 2:starto + i * 2 + 2])[0]
        ro = struct.unpack(">H", data[rangeo + i * 2:rangeo + i * 2 + 2])[0]
        for c in range(start, min(end, 0xFFFF) + 1):
            if ro == 0:
                codepoints.add(c)
            else:
                gi = rangeo + i * 2 + ro + (c - start) * 2
                if gi + 2 <= len(data):
                    if struct.unpack(">H", data[gi:gi + 2])[0] != 0:
                        codepoints.add(c)

print(f"\ncmap format {fmt}, {len(codepoints)} codepoints")
if codepoints:
    print("range:", hex(min(codepoints)), "-", hex(max(codepoints)))

used = [0xF3D8, 0xF52A, 0xF69D, 0xF1DC, 0xF3E5]
print("\nworkspace.cpp 用到的码点:")
for u in used:
    print(f"  U+{u:04X}  " + ("在字体里 OK" if u in codepoints else "*** 字体里没有 -> 豆腐块 ***"))

print("\n字体实际包含(前 40):", " ".join(f"{c:04X}" for c in sorted(codepoints)[:40]))
