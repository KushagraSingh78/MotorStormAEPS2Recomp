import struct, sys
CODE = open('C:/Users/Admin/Documents/MotorStormAEPS2Recomp/tools/vu1_code_1c28.bin','rb').read()
import math
def f32(x):
    if math.isnan(x): return float('nan')
    if x > 3.4028234663852886e38: return math.inf
    if x < -3.4028234663852886e38: return -math.inf
    return struct.unpack('<f', struct.pack('<f', x))[0]

# round-toward-zero f32 (VU FMAC truncation, matching MXCSR 0x6000 in run())
def f32t(x):
    if math.isnan(x) or math.isinf(x): return x
    if x == 0.0: return x
    neg = x < 0
    a = abs(x)
    if a < 2.0 ** -140:  # rounds to zero (denormal trunc)
        if a < 2.0 ** -149: return -0.0 if neg else 0.0
        q = 2.0 ** -149
        t = math.floor(a / q) * q
        return -t if neg else t
    m, e = math.frexp(a)  # a = m * 2^e, m in [0.5,1)
    ebits = e - 1
    if ebits > 127:
        return math.inf
    if ebits >= -126:
        q = 2.0 ** (ebits - 23)
        frac = a / q
        t = math.floor(frac)
        if t >= 2.0 ** 24:
            t = t / 2.0
            q *= 2.0
        r = t * q
        if r >= 2.0 ** 128:
            return math.inf
        return -r if neg else r
    # denormal range
    q = 2.0 ** -149
    t = math.floor(a / q)
    if t >= 2.0 ** 23:
        # crossed into normal: exponent -126, mantissa overflow handled
        m2 = t / 2.0  # 24-bit mantissa -> normal
        r = m2 * (2.0 ** -126)
        # re-truncate
        q2 = 2.0 ** -149
        t2 = math.floor(a / q2)
        r = t2 * q2
        if r >= 2.0 ** -126:
            # normalize
            m3, e3 = math.frexp(r)
            q3 = 2.0 ** (e3 - 1 - 23)
            t3 = math.floor(r / q3)
            r = t3 * q3
        return -r if neg else r
    r = t * q
    return -r if neg else r
def bits2f(b): return struct.unpack('<f', struct.pack('<I', b & 0xFFFFFFFF))[0]
def f2bits(f): return struct.unpack('<I', struct.pack('<f', f))[0]
def fastNormBits(bits):
    exp = (bits >> 23) & 0xFF
    if exp != 0 and exp != 0xFF: return bits & 0xFFFFFFFF
    if exp == 0: return bits & 0x80000000
    return (bits & 0x80000000) | 0x7F7FFFFF
def norm(f): return bits2f(fastNormBits(f2bits(f)))
def s16(x):
    x &= 0xFFFF
    return x - 0x10000 if x & 0x8000 else x
class Sim:
    def __init__(self, mem):
        self.mem = bytearray(mem)
        self.vf = [[0.0]*4 for _ in range(32)]
        self.vi = [0]*16
        self.acc = [0.0]*4
        self.q = 0.0; self.i = 0.0; self.p = 0.0
        self.pc = 0; self.top = 0
        self.branchPending = False; self.branchTarget = 0; self.branchDelay = 0
        self.kicks = []
        self.clip = 0
        self.vf[0] = [0.0, 0.0, 0.0, 1.0]
    def ldq(self, q):
        a = (q*16) & 0x3FFF
        return list(struct.unpack_from('<4I', self.mem, a))
    def applyDestMem(self, addr, words, laneMask):
        a = addr & 0x3FFF
        if 340*16 <= a <= 420*16+15:
            print(f"  store q{a//16} lane={laneMask:x} words={[hex(w) for w in words]}")
        if laneMask == 0xF:
            struct.pack_into('<4I', self.mem, a, *[w & 0xFFFFFFFF for w in words])
        elif laneMask:
            old = list(struct.unpack_from('<4I', self.mem, a))
            for c in range(4):
                if laneMask & (8 >> c): old[c] = words[c]
            struct.pack_into('<4I', self.mem, a, *old)
    def applyDestVf(self, reg, result, dest):
        if reg == 0: return
        d = self.vf[reg]
        if dest & 8: d[0] = result[0]
        if dest & 4: d[1] = result[1]
        if dest & 2: d[2] = result[2]
        if dest & 1: d[3] = result[3]
    def applyDestAcc(self, result, dest):
        d = self.acc
        if dest & 8: d[0] = result[0]
        if dest & 4: d[1] = result[1]
        if dest & 2: d[2] = result[2]
        if dest & 1: d[3] = result[3]
    def ftoi(self, v, scale):
        s = float(v) * float(scale)
        if s >= 2147483647.0: return 0x7FFFFFFF
        if s <= -2147483648.0: return 0x80000000
        return int(s) & 0xFFFFFFFF
    def execUpper(self, up):
        op = up & 0x3F
        dest = (up >> 21) & 0xF
        ft = (up >> 16) & 0x1F
        fs = (up >> 11) & 0x1F
        fd = (up >> 6) & 0x1F
        vs = [norm(x) for x in self.vf[fs]]
        vt = [norm(x) for x in self.vf[ft]]
        def bc(c): return vt[c & 3]
        def fmac(r): return [norm(x) for x in r]
        if op >= 0x3C:
            sp = (up & 3) | ((up >> 4) & 0x7C)
            if 0x08 <= sp <= 0x0B:
                b = bc(sp)
                self.applyDestAcc(fmac([f32t(norm(self.acc[c]) + f32t(vs[c]*b)) for c in range(4)]), dest); return
            if 0x18 <= sp <= 0x1B:
                b = bc(sp)
                self.applyDestAcc(fmac([f32t(vs[c]*b) for c in range(4)]), dest); return
            if sp == 0x14: self.applyDestVf(ft, [bits2f(self.ftoi(vs[c],1.0)) for c in range(4)], dest); return
            if sp == 0x15: self.applyDestVf(ft, [bits2f(self.ftoi(vs[c],16.0)) for c in range(4)], dest); return
            if sp == 0x16: self.applyDestVf(ft, [bits2f(self.ftoi(vs[c],4096.0)) for c in range(4)], dest); return
            if sp == 0x10:  # ITOF0: raw 32-bit int of the register bits -> float
                def i0(c):
                    b = f2bits(self.vf[fs][c]) & 0xFFFFFFFF
                    v = b - 0x100000000 if b & 0x80000000 else b
                    return float(v)
                self.applyDestVf(ft, [i0(c) for c in range(4)], dest); return
            if sp == 0x11:
                def i4(c):
                    b = f2bits(self.vf[fs][c]) & 0xFFFFFFFF
                    v = b - 0x100000000 if b & 0x80000000 else b
                    return f32(float(v) / 16.0)
                self.applyDestVf(ft, [i4(c) for c in range(4)], dest); return
            if sp == 0x12:  # ITOF12: raw int32 / 4096
                def i12f(c):
                    b = f2bits(self.vf[fs][c]) & 0xFFFFFFFF
                    v = b - 0x100000000 if b & 0x80000000 else b
                    return f32(float(v) / 4096.0)
                self.applyDestVf(ft, [i12f(c) for c in range(4)], dest); return
            if sp == 0x13:
                def i15(c):
                    b = f2bits(self.vf[fs][c]) & 0xFFFFFFFF
                    v = b - 0x100000000 if b & 0x80000000 else b
                    return f32(float(v) / 32768.0)
                self.applyDestVf(ft, [i15(c) for c in range(4)], dest); return
            if sp == 0x29:  # MADDA (register)
                self.applyDestAcc(fmac([f32t(norm(self.acc[c]) + f32(vs[c]*vt[c])) for c in range(4)]), dest); return
            if sp == 0x2A:  # MULA (register)
                self.applyDestAcc(fmac([f32t(vs[c]*vt[c]) for c in range(4)]), dest); return
            if sp == 0x1F:  # CLIP -- raw register bits, no fastNorm
                raws = list(self.vf[fs]); rawt = list(self.vf[ft])
                wb = f2bits(rawt[3])
                limit = (wb & 0x7FFFFFFF) if (wb & 0x7F800000) else 0x007FFFFF
                def exceeds(v, signMask):
                    b = f2bits(v) ^ signMask
                    return b if b & 0x80000000 == 0 or True else b  # need signed compare
                def ex(v, sm):
                    b = (f2bits(v) ^ sm) & 0xFFFFFFFF
                    # ordered bits compare: as signed int32 > limit
                    return 1 if (b if b < 0x80000000 else b - 0x100000000) > (limit if limit < 0x80000000 else limit) else 0
                lim = limit if limit < 0x80000000 else limit
                flags = 0
                if ex(raws[0], 0): flags |= 1
                if ex(raws[0], 0x80000000): flags |= 2
                if ex(raws[1], 0): flags |= 4
                if ex(raws[1], 0x80000000): flags |= 8
                if ex(raws[2], 0): flags |= 0x10
                if ex(raws[2], 0x80000000): flags |= 0x20
                self.clip = ((self.clip << 6) | (flags & 0x3F)) & 0xFFFFFF
                return
            if sp in (0x2F, 0x30): return
            raise Exception(f"upper sp=0x{sp:02x} pc=0x{self.pc:04x}")
        if op == 0x28: self.applyDestVf(fd, fmac([f32t(vs[c]+vt[c]) for c in range(4)]), dest); return
        if op == 0x29: self.applyDestVf(fd, fmac([f32t(norm(self.acc[c]) + f32(vs[c]*vt[c])) for c in range(4)]), dest); return
        if op == 0x2A: self.applyDestVf(fd, fmac([f32t(vs[c]*vt[c]) for c in range(4)]), dest); return
        if op == 0x2B: self.applyDestVf(fd, [vs[c] if vs[c]>vt[c] else vt[c] for c in range(4)], dest); return
        if op == 0x2C: self.applyDestVf(fd, fmac([f32t(vs[c]-vt[c]) for c in range(4)]), dest); return
        if op == 0x2D: self.applyDestVf(fd, fmac([f32t(norm(self.acc[c]) - f32(vs[c]*vt[c])) for c in range(4)]), dest); return
        if op == 0x2F: self.applyDestVf(fd, [vs[c] if vs[c]<vt[c] else vt[c] for c in range(4)], dest); return
        if op == 0x1C: self.applyDestVf(fd, fmac([f32t(vs[c]*norm(self.q)) for c in range(4)]), dest); return
        if op == 0x03: self.applyDestVf(fd, fmac([f32t(vs[c]+bc(op)) for c in range(4)]), dest); return
        if op == 0x07: self.applyDestVf(fd, fmac([f32t(vs[c]-bc(op)) for c in range(4)]), dest); return
        if op == 0x0A: self.applyDestVf(fd, fmac([f32t(norm(self.acc[c]) + f32(vs[c]*bc(op))) for c in range(4)]), dest); return
        if op == 0x0B: self.applyDestVf(fd, fmac([f32t(norm(self.acc[c]) + f32(vs[c]*bc(op))) for c in range(4)]), dest); return
        if op == 0x1A: self.applyDestVf(fd, fmac([f32t(vs[c]*bc(op)) for c in range(4)]), dest); return
        if op == 0x10: self.applyDestVf(fd, [vs[c] if vs[c]>bc(op) else bc(op) for c in range(4)], dest); return
        if op == 0x1E: self.applyDestVf(fd, fmac([f32t(vs[c]*norm(self.i)) for c in range(4)]), dest); return
        if op == 0x1F: self.applyDestVf(fd, [vs[c] if vs[c]<norm(self.i) else norm(self.i) for c in range(4)], dest); return
        if op == 0x00: return
        raise Exception(f"upper op=0x{op:02x} pc=0x{self.pc:04x}")
    def execLower(self, lo):
        op = (lo >> 25) & 0x7F
        dest = (lo >> 21) & 0xF
        lit = (lo >> 16) & 0x1F
        lis = (lo >> 11) & 0x1F
        vit = (lo >> 16) & 0xF
        vis = (lo >> 11) & 0xF
        vid = (lo >> 6) & 0xF
        imm = lo & 0x7FF
        imm = imm - 0x800 if imm & 0x400 else imm
        def comp(d):
            if d & 8: return 0
            if d & 4: return 1
            if d & 2: return 2
            return 3
        if op == 0x40:
            funct = lo & 0x3F
            if funct >= 0x3C:
                sp = (lo & 3) | ((lo >> 4) & 0x7C)
                if sp == 0x30:
                    self.applyDestVf(lit, list(self.vf[lis]), dest); return
                if sp == 0x31:
                    self.applyDestVf(lit, [self.vf[lis][1], self.vf[lis][2], self.vf[lis][3], self.vf[lis][0]], dest); return
                if sp == 0x34:
                    a = (self.vi[vis] * 16) & 0x3FFF
                    if a + 16 <= 0x4000:
                        self.applyDestVf(lit, [bits2f(b) for b in self.ldq(a//16)], dest)
                    if vis != 0: self.vi[vis] = s16(self.vi[vis] + 1)
                    return
                if sp == 0x35:
                    a = (self.vi[vit] * 16) & 0x3FFF
                    if a + 16 <= 0x4000:
                        self.applyDestMem(a, [f2bits(x) for x in self.vf[lis]], dest)
                    if vit != 0: self.vi[vit] = s16(self.vi[vit] + 1)
                    return
                if sp == 0x38:
                    fsf = dest & 3; ftf = (lo >> 23) & 3
                    num = norm(self.vf[lis][fsf]); den = norm(self.vf[lit][ftf])
                    if den == 0.0:
                        sn = f2bits(num) >> 31; sd = f2bits(den) >> 31
                        self.q = norm(-3.4028234663852886e38 if sn != sd else 3.4028234663852886e38)
                    else:
                        self.q = f32t(num/den)
                    return
                if sp == 0x3C:
                    c = (lo >> 21) & 3
                    if vit != 0: self.vi[vit] = s16(f2bits(self.vf[lis][c]) & 0xFFFF)
                    return
                if sp == 0x3D:
                    val = s16(self.vi[vis] & 0xFFFF)
                    self.applyDestVf(lit, [bits2f(val & 0xFFFFFFFF)]*4, dest)
                    return
                if sp == 0x68:
                    if vit != 0: self.vi[vit] = s16(self.top & 0x3FF)
                    return
                if sp == 0x6C:
                    self.kicks.append(self.vi[vis] & 0x3FF)
                    return
                if sp == 0x3E:  # ILWR
                    a = (self.vi[vis] * 16) & 0x3FFF
                    c = comp(dest)
                    if a + 16 <= 0x4000 and vit != 0:
                        v = struct.unpack_from('<I', self.mem, a + c*4)[0]
                        self.vi[vit] = s16(v & 0xFFFF)
                    return
                if sp == 0x3F:  # ISWR
                    a = (self.vi[vis] * 16) & 0x3FFF
                    c = comp(dest)
                    if a + 16 <= 0x4000:
                        val = self.vi[vit] & 0xFFFF
                        old = list(struct.unpack_from('<4I', self.mem, a))
                        old[c] = val
                        struct.pack_into('<4I', self.mem, a, *old)
                    return
                if sp in (0x2F, 0x30): return
                raise Exception(f"lower sp=0x{sp:02x} pc=0x{self.pc:04x}")
            if funct == 0x30:
                if vid != 0: self.vi[vid] = s16(self.vi[vis] + self.vi[vit])
                return
            if funct == 0x31:
                if vid != 0: self.vi[vid] = s16(self.vi[vis] - self.vi[vit])
                return
            if funct == 0x34:
                if vid != 0: self.vi[vid] = self.vi[vis] & self.vi[vit]
                return
            if funct == 0x35:
                if vid != 0: self.vi[vid] = self.vi[vis] | self.vi[vit]
                return
            raise Exception(f"lower funct=0x{funct:02x} pc=0x{self.pc:04x}")
        if op == 0x00:
            a = ((self.vi[vis] + imm) * 16) & 0x3FFF
            if a + 16 <= 0x4000:
                self.applyDestVf(lit, [bits2f(b) for b in self.ldq(a//16)], dest)
            return
        if op == 0x01:
            a = ((self.vi[vit] + imm) * 16) & 0x3FFF
            if a + 16 <= 0x4000:
                self.applyDestMem(a, [f2bits(x) for x in self.vf[lis]], dest)
            return
        if op == 0x04:
            a = ((self.vi[vis] + imm) * 16) & 0x3FFF
            c = comp(dest)
            if a + 16 <= 0x4000 and vit != 0:
                v = struct.unpack_from('<I', self.mem, a + c*4)[0]
                self.vi[vit] = s16(v & 0xFFFF)
            return
        if op == 0x05:
            # JIT stores only 16 bits per lane (movStore16BaseR12); the upper
            # 16 bits of each 32-bit word survive. Interpreter writes 32.
            a = ((self.vi[vis] + imm) * 16) & 0x3FFF
            if a + 16 <= 0x4000:
                val = self.vi[vit] & 0xFFFF
                for c in range(4):
                    if dest & (8 >> c):
                        old = struct.unpack_from('<I', self.mem, a + c*4)[0]
                        struct.pack_into('<I', self.mem, a + c*4, (old & 0xFFFF0000) | val)
            return
        if op == 0x08:
            imm15 = (lo & 0x7FF) | ((lo >> 10) & 0x7800)
            if vit != 0: self.vi[vit] = s16(self.vi[vis] + imm15)
            return
        if op == 0x09:
            imm15 = (lo & 0x7FF) | ((lo >> 10) & 0x7800)
            if vit != 0: self.vi[vit] = s16(self.vi[vis] - imm15)
            return
        if op == 0x24:  # JR uses the IS field
            self.branchPending = True; self.branchTarget = (self.vi[vis] * 8) & 0x3FFF; self.branchDelay = 1
            return
        if op == 0x20:
            self.branchPending = True; self.branchTarget = (self.pc + 8 + imm*8) & 0x3FFF; self.branchDelay = 1
            return
        if op == 0x21:  # BAL
            if vit != 0: self.vi[vit] = (self.pc + 16) // 8
            self.branchPending = True; self.branchTarget = (self.pc + 8 + imm*8) & 0x3FFF; self.branchDelay = 1
            return
        if op == 0x10:  # FCEQ
            self.vi[1] = 1 if (self.clip & 0xFFFFFF) == (lo & 0xFFFFFF) else 0
            return
        if op == 0x11:  # FCSET
            self.clip = lo & 0xFFFFFF
            return
        if op == 0x12:  # FCAND
            self.vi[1] = 1 if (self.clip & (lo & 0xFFFFFF)) != 0 else 0
            return
        if op == 0x13:  # FCOR
            self.vi[1] = 1 if (self.clip | (lo & 0xFFFFFF)) == 0xFFFFFF else 0
            return
        if op == 0x28:
            if s16(self.vi[vis]) == s16(self.vi[vit]):
                self.branchPending = True; self.branchTarget = (self.pc + 8 + imm*8) & 0x3FFF; self.branchDelay = 1
            return
        if op == 0x29:
            if s16(self.vi[vis]) != s16(self.vi[vit]):
                self.branchPending = True; self.branchTarget = (self.pc + 8 + imm*8) & 0x3FFF; self.branchDelay = 1
            return
        if op == 0x2D:
            if s16(self.vi[vis]) > 0:
                self.branchPending = True; self.branchTarget = (self.pc + 8 + imm*8) & 0x3FFF; self.branchDelay = 1
            return
        if op == 0x2F:
            if s16(self.vi[vis]) >= 0:
                self.branchPending = True; self.branchTarget = (self.pc + 8 + imm*8) & 0x3FFF; self.branchDelay = 1
            return
        raise Exception(f"lower op=0x{op:02x} pc=0x{self.pc:04x}")
    def run(self, entryPc, maxPairs=200000):
        self.pc = entryPc
        n = 0
        self.pcs = []
        while n < maxPairs:
            n += 1
            pc = self.pc
            self.pcs.append(pc)
            if pc in (0x0e48, 0x0e60, 0x0ea0, 0x0e70, 0x1708):
                print(f"  [sim] hit pc=0x{pc:04x} clip=0x{self.clip:06x}")
            if False: pass
            if pc + 8 > 0x4000: break
            lo, up = struct.unpack_from('<II', CODE, pc)
            ibit = (up >> 31) & 1
            ebit = (up >> 30) & 1
            if ibit:
                self.execUpper(up)
                self.i = norm(bits2f(lo))
            else:
                v15a = self.vi[15]
                self.execUpper(up)
                self.execLower(lo)
                if self.vi[15] != v15a:
                    print(f"  vi15 {v15a} -> {self.vi[15]} at pc=0x{pc:04x}")
            self.vf[0] = [0.0, 0.0, 0.0, 1.0]
            self.vi[0] = 0
            self.pc = (self.pc + 8) & 0x3FFF
            if self.branchPending:
                if self.branchDelay == 0:
                    self.pc = self.branchTarget & 0x3FFF
                    self.branchPending = False
                else:
                    self.branchDelay -= 1
            if ebit:
                # E-bit ends the run after one more (delay-slot) pair
                lo2, up2 = struct.unpack_from('<II', CODE, self.pc)
                ib2 = (up2 >> 31) & 1
                if ib2:
                    self.execUpper(up2); self.i = norm(bits2f(lo2))
                else:
                    self.execUpper(up2); self.execLower(lo2)
                self.vf[0] = [0.0, 0.0, 0.0, 1.0]
                self.vi[0] = 0
                self.pc = (self.pc + 8) & 0x3FFF
                n += 1
                break
        return n
def main():
    n = int(sys.argv[1]) if len(sys.argv) > 1 else 1
    base = 'C:/Users/Admin/Documents/MotorStormAEPS2Recomp/tools/'
    pre = open(f'{base}legdump_{n}_pre.bin','rb').read()
    post = open(f'{base}legdump_{n}_post.bin','rb').read()
    meta = open(f'{base}legdump_{n}.txt').read().splitlines()
    sim = Sim(pre)
    top = int(meta[0].split('top=')[1].split()[0])
    sim.top = top
    def line(prefix):
        for l in meta:
            if l.startswith(prefix): return l
        raise Exception('no '+prefix)
    viPre = [int(x) for x in line('viPre').split()[1:]]
    for i in range(16): sim.vi[i] = viPre[i]
    vfPre = line('vfPre').split()[1:]
    for r in range(32):
        sim.vf[r] = [bits2f(int(vfPre[r*4+c],16)) for c in range(4)]
    sim.run(0x1c28, maxPairs=int(sys.argv[2]) if len(sys.argv) > 2 else 200000)
    print(f"pairs={len(sim.pcs)} pc=0x{sim.pc:04x} kicks={sim.kicks}")
    idx=next((i for i,q in enumerate(sim.pcs) if q < 0x100), None)
    if idx is not None:
        print("first low-pc idx:", idx, "context:", [hex(x) for x in sim.pcs[max(0,idx-14):idx+4]])
    else:
        print("no low pc; last:", [hex(x) for x in sim.pcs[-14:]])
    diff = [q for q in range(1024) if sim.mem[q*16:(q+1)*16] != post[q*16:(q+1)*16]]
    print(f"mem diff qwords: {len(diff)}")
    for q in diff[:9999]:
        a = sim.mem[q*16:(q+1)*16]; b = post[q*16:(q+1)*16]
        print(f" q{q}: sim={a.hex()} post={b.hex()}")
    viPost = [int(x) for x in line('viPost').split()[1:]]
    print("vi sim:", sim.vi)
    print("vi post:", viPost)
main()
