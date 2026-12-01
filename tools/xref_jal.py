import struct
import sys

p = r'game_data/SCES_555.73'
d = open(p, 'rb').read()
e_phoff = struct.unpack_from('<I', d, 0x1c)[0]
e_phnum = struct.unpack_from('<H', d, 0x2c)[0]
e_phentsize = struct.unpack_from('<H', d, 0x2a)[0]
segs = []
for i in range(e_phnum):
    t, off, va, pa, fs, ms, fl, al = struct.unpack_from('<IIIIIIII', d, e_phoff + i * e_phentsize)
    if t == 1:
        segs.append((va, off, fs))

target = int(sys.argv[1], 0)
if len(sys.argv) > 2:
    p = sys.argv[2]
    d = open(p, 'rb').read()

word = 0x0C000000 | ((target >> 2) & 0x03FFFFFF)
pat = struct.pack('<I', word)
for va, off, fs in segs:
    blob = d[off:off + fs]
    start = 0
    while True:
        i = blob.find(pat, start)
        if i < 0:
            break
        if i % 4 == 0:
            print(hex(va + i))
        start = i + 1
