import struct
p = r'game_data/SCES_555.73'
d = open(p, 'rb').read()
e_phoff = struct.unpack_from('<I', d, 0x1c)[0]
e_phnum = struct.unpack_from('<H', d, 0x2c)[0]
e_phentsize = struct.unpack_from('<H', d, 0x2a)[0]
for i in range(e_phnum):
    t, off, va, pa, fs, ms, fl, al = struct.unpack_from('<IIIIIIII', d, e_phoff + i * e_phentsize)
    if t == 1:
        print(hex(va), hex(off), hex(fs), hex(ms))
        def rd(v, n=16):
            if va <= v < va + fs:
                fo = off + (v - va)
                return d[fo:fo + n]
            return None
        for addr in (0x32bd40, 0x32bd3c, 0x32bd44, 0x32da84, 0x32e5f0):
            b = rd(addr)
            print(hex(addr), b.hex() if b else None)
