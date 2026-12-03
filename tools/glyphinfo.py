import struct

d = open('assets/fonts/QuantaIcons.ttf', 'rb').read()
nt = struct.unpack('>H', d[4:6])[0]
tab = {}
for i in range(nt):
    o = 12 + i * 16
    tag = d[o:o + 4].decode('latin-1')
    off, ln = struct.unpack('>II', d[o + 8:o + 16])
    tab[tag] = (off, ln)

ho = tab['head'][0]
upem = struct.unpack('>H', d[ho + 18:ho + 20])[0]
xmin, ymin, xmax, ymax = struct.unpack('>hhhh', d[ho + 36:ho + 44])
print(f'unitsPerEm={upem} bbox=({xmin},{ymin})-({xmax},{ymax})')
print(f'  若按 1000 upem 折算: 字形高约 {(ymax - ymin) / upem * 1.0:.2f} em')

oo = tab['hhea'][0]
asc, desc, gap = struct.unpack('>hhh', d[oo + 4:oo + 10])
print(f'hhea asc={asc} desc={desc} gap={gap}  -> asc/upem={asc / upem:.3f}')

mo = tab['maxp'][0]
ng = struct.unpack('>H', d[mo + 4:mo + 6])[0]
lo, ll = tab['loca']
iltf = struct.unpack('>h', d[ho + 50:ho + 52])[0]
loca = ([struct.unpack('>H', d[lo + i * 2:lo + i * 2 + 2])[0] * 2 for i in range(ng + 1)]
        if iltf == 0 else [struct.unpack('>I', d[lo + i * 4:lo + i * 4 + 4])[0] for i in range(ng + 1)])
sizes = [loca[i + 1] - loca[i] for i in range(ng)]
print(f'\n{ng} glyphs, loca格式={iltf}')
print('glyph 字节数[1..12]:', sizes[1:13])
print('空字形数:', sum(1 for s in sizes[1:] if s <= 0))
