#!/usr/bin/env python3
"""VU1 micro-mode disassembler for Overlay A (tools/vu1_code_1c28.bin).

Decoding mirrors the runtime itself (the reference implementation), not a fitted
training set:

  upper word @ pc+4 : bit31 = I flag; op = word & 0x3F; for op >= 0x3C the real
                      selector is (word & 3) | ((word >> 4) & 0x7C)
                      (PS2Recomp/ps2xRuntime/src/lib/vu/ps2_vu1_upper.cpp)
  lower word @ pc+0 : op = word >> 25 & 0x7F; op == 0x40 is the lower1 space whose
                      selector is (word & 3) | ((word >> 4) & 0x7C)
                      (PS2Recomp/ps2xRuntime/src/lib/vu/ps2_vu1_lower.cpp)

Usage:
    python tools/vu1_disasm_local.py --range 0x09a0 0x0ae0
    python tools/vu1_disasm_local.py --verify      # every slot decodes, no RAW
"""
import argparse
import struct
import sys

CODE = open('tools/vu1_code_1c28.bin', 'rb').read()


def sext(value, bits):
    return value - (1 << bits) if value & (1 << (bits - 1)) else value


def mask_text(bits):
    # field bit3 -> x, bit2 -> y, bit1 -> z, bit0 -> w
    out = ''.join(c for c, bit in (('x', 8), ('y', 4), ('z', 2), ('w', 1)) if bits & bit)
    return '.' + out if out else '.xyzw'


# ---------------------------------------------------------------- lower pipe ---
LOWER_PRIMARY = {
    0x00: 'LQ', 0x01: 'SQ', 0x04: 'ILW', 0x05: 'ISW',
    0x08: 'IADDIU', 0x09: 'ISUBIU',
    0x10: 'FCEQ', 0x11: 'FCSET', 0x12: 'FCAND', 0x13: 'FCOR',
    0x14: 'FSEQ', 0x15: 'FSSET', 0x16: 'FSAND', 0x17: 'FSOR',
    0x18: 'FMEQ', 0x1A: 'FMAND', 0x1B: 'FMOR', 0x1C: 'FCGET',
    0x20: 'B', 0x21: 'BAL', 0x24: 'JR', 0x25: 'JALR',
    0x28: 'IBEQ', 0x29: 'IBNE', 0x2C: 'IBLTZ', 0x2D: 'IBGTZ',
    0x2E: 'IBLEZ', 0x2F: 'IBGEZ',
}
LOWER1_FUNCT = {0x30: 'IADD', 0x31: 'ISUB', 0x32: 'IADDI', 0x34: 'IAND', 0x35: 'IOR'}
LOWER1_SPECIAL = {
    0x30: 'MOVE', 0x31: 'MR32',
    0x34: 'LQI', 0x35: 'SQI', 0x36: 'LQD', 0x37: 'SQD',
    0x38: 'DIV', 0x39: 'SQRT', 0x3A: 'RSQRT', 0x3B: 'WAITQ',
    0x3C: 'MTIR', 0x3D: 'MFIR', 0x3E: 'ILWR', 0x3F: 'ISWR',
    0x40: 'RNEXT', 0x41: 'RGET', 0x42: 'RINIT', 0x43: 'RXOR',
    0x64: 'MFP', 0x68: 'XTOP', 0x69: 'XITOP', 0x6A: 'XGKICK', 0x6C: 'XGKICK',
}


def imm11(w):
    return sext(w & 0x7FF, 11)


def decode_lower(pc, w, upper):
    if w == 0x00000000 or w == 0x8000033C:
        return 'NOP            '
    if (upper >> 31) & 1 and w not in (0x00000000,):
        # I-format: the lower half is an immediate, the upper half is the op.
        return '                '

    op = (w >> 25) & 0x7F
    dest = (w >> 21) & 0xF
    vft = (w >> 16) & 0x1F
    vfs = (w >> 11) & 0x1F
    vft4 = (w >> 16) & 0xF
    vfs4 = (w >> 11) & 0xF
    vid4 = (w >> 6) & 0xF
    imm = imm11(w)
    target = pc + 8 + 8 * imm
    name = LOWER_PRIMARY.get(op)
    if name:
        if name == 'LQ':
            return 'LQ%s vf%02d, %d(vi%02d)' % (mask_text(dest), vft, imm, vfs4)
        if name == 'SQ':
            return 'SQ%s vf%02d, %d(vi%02d)' % (mask_text(dest), vfs, imm, vft4)
        if name == 'ILW':
            return 'ILW%s vi%02d, %d(vi%02d)' % (mask_text(dest), vft4, imm, vfs4)
        if name == 'ISW':
            return 'ISW%s vi%02d, %d(vi%02d)' % (mask_text(dest), vft4, imm, vfs4)
        if name in ('IADDIU', 'ISUBIU'):
            return '%s vi%02d, vi%02d, %d' % (name, vft4, vfs4, imm)
        if name in ('B', 'BAL'):
            return '@%s 0x%04x' % (name, target)
        if name in ('JR', 'JALR'):
            return '%s vi%02d' % (name, vfs4)
        if name in ('IBEQ', 'IBNE'):
            return '%s vi%02d, vi%02d, 0x%04x' % (name, vfs4, vft4, target)
        if name.startswith('IB'):
            return '%s vi%02d, 0x%04x' % (name, vfs4, target)
        return '%s 0x%06x' % (name, w & 0xFFFFFF)
    if op == 0x40:
        funct = w & 0x3F
        if funct in (0x3C, 0x3D, 0x3E, 0x3F):
            f2 = (w & 3) | ((w >> 4) & 0x7C)
            nm = LOWER1_SPECIAL.get(f2, 'RAW1 0x%02x' % f2)
            if nm in ('MOVE', 'MR32'):
                return '%s%s vf%02d, vf%02d' % (nm, mask_text(dest), vft, vfs)
            if nm in ('LQI',):
                return '%s%s vf%02d, (vi%02d%+d)' % (nm, mask_text(dest), vft, vfs4, 1)
            if nm in ('SQI',):
                return '%s%s vf%02d, (vi%02d%+d)' % (nm, mask_text(dest), vfs, vft4, 1)
            if nm in ('DIV', 'SQRT', 'RSQRT', 'WAITQ', 'MFP'):
                return '%s (q%s, vf%02d.%c, vf%02d.%c)' % (
                    nm, mask_text(dest), vfs, 'xyzw'[(dest >> 1) - 1] if dest in (8, 4, 2, 1) else '?',
                    vft, 'xyzw'[(dest >> 1) - 1] if dest in (8, 4, 2, 1) else '?')
            if nm == 'MTIR':
                return 'MTIR vi%02d, vf%02d.%c' % (vft4, vfs, 'xyzw'[3 - ((dest >> 1).bit_length() - 1) if dest in (8, 4, 2, 1) else 0])
            if nm == 'MFIR':
                return 'MFIR%s vf%02d, vi%02d' % (mask_text(dest), vfs, vft4)
            if nm == 'XTOP':
                return 'XTOP vi%02d' % vft4
            if nm == 'XITOP':
                return 'XITOP vi%02d' % vft4
            if nm == 'XGKICK':
                return 'XGKICK vi%02d' % vfs4
            if nm in ('ILWR', 'ISWR'):
                return '%s%s vi%02d, (vi%02d)' % (nm, mask_text(dest), vft4, vfs4)
            return nm
        nm = LOWER1_FUNCT.get(funct, 'RAW1 0x%02x' % funct)
        if nm == 'IADDI':
            imm5 = sext((w >> 6) & 0x1F, 5)
            return 'IADDI vi%02d, vi%02d, %d' % (vft4, vfs4, imm5)
        if nm.startswith('RAW1'):
            return nm
        return '%s vi%02d, vi%02d, vi%02d' % (nm, vid4, vfs4, vft4)
    return 'RAW 0x%08x' % w


# ---------------------------------------------------------------- upper pipe ---
FMAC_NAME = {
    0x00: 'ADD', 0x04: 'SUB', 0x08: 'MADD', 0x0C: 'MSUB',
    0x10: 'MAX', 0x14: 'MINI', 0x18: 'MUL',
}
UPPER_SPECIAL = {
    0x00: 'ADDAbc', 0x01: 'ADDAbc', 0x02: 'ADDAbc', 0x03: 'ADDAbc',
    0x04: 'SUBAbc', 0x05: 'SUBAbc', 0x06: 'SUBAbc', 0x07: 'SUBAbc',
    0x08: 'MADDAbc', 0x09: 'MADDAbc', 0x0A: 'MADDAbc', 0x0B: 'MADDAbc',
    0x0C: 'MSUBAbc', 0x0D: 'MSUBAbc', 0x0E: 'MSUBAbc', 0x0F: 'MSUBAbc',
    0x18: 'MULAbc', 0x19: 'MULAbc', 0x1A: 'MULAbc', 0x1B: 'MULAbc',
    0x10: 'ITOF0', 0x11: 'ITOF4', 0x12: 'ITOF12', 0x13: 'ITOF15',
    0x14: 'FTOI0', 0x15: 'FTOI4', 0x16: 'FTOI12', 0x17: 'FTOI15',
    0x1C: 'MULAq', 0x1D: 'ABS', 0x1E: 'MULAi', 0x1F: 'CLIP',
    0x20: 'ADDAq', 0x21: 'MADDAq', 0x22: 'ADDAi', 0x23: 'MADDAi',
    0x24: 'SUBAq', 0x25: 'MSUBAq', 0x26: 'SUBAi', 0x27: 'MSUBAi',
    0x28: 'ADDA', 0x29: 'MADDA', 0x2A: 'MULA', 0x2C: 'SUBA', 0x2D: 'MSUBA',
    0x2E: 'OPMULA', 0x2F: 'NOP', 0x30: 'NOP',
}
LANE = ('x', 'y', 'z', 'w')


def decode_upper(w, imm):
    if (w & 0x7FFFFFFF) == 0:
        return 'NOP'
    if (w >> 31) & 1:
        return 'IMM %g' % imm
    op = w & 0x3F
    fd, fs, ft, dest = (w >> 6) & 0x1F, (w >> 11) & 0x1F, (w >> 16) & 0x1F, (w >> 21) & 0xF
    m = mask_text(dest)
    if op < 0x28:
        base = op & 0xFC
        bc = op & 3
        nm = FMAC_NAME.get(base)
        if nm:
            return '%s%s vf%02d, vf%02d, vf%02d.%s' % (nm, m, fd, fs, ft, LANE[bc])
    if op == 0x1C:
        return 'MULq%s vf%02d, vf%02d, Q' % (m, fd, fs)
    if op == 0x1D:
        return 'MAXi%s vf%02d, vf%02d, I' % (m, fd, fs)
    if op == 0x1E:
        return 'MULi%s vf%02d, vf%02d, I' % (m, fd, fs)
    if op == 0x1F:
        return 'MINIi%s vf%02d, vf%02d, I' % (m, fd, fs)
    if op == 0x20:
        return 'ADDq%s vf%02d, vf%02d, Q' % (m, fd, fs)
    if op == 0x21:
        return 'MADDq%s vf%02d, vf%02d, Q' % (m, fd, fs)
    if op == 0x22:
        return 'ADDi%s vf%02d, vf%02d, I' % (m, fd, fs)
    if op == 0x23:
        return 'MADDi%s vf%02d, vf%02d, I' % (m, fd, fs)
    if op == 0x24:
        return 'SUBq%s vf%02d, vf%02d, Q' % (m, fd, fs)
    if op == 0x25:
        return 'MSUBq%s vf%02d, vf%02d, Q' % (m, fd, fs)
    if op == 0x26:
        return 'SUBi%s vf%02d, vf%02d, I' % (m, fd, fs)
    if op == 0x27:
        return 'MSUBi%s vf%02d, vf%02d, I' % (m, fd, fs)
    if op in (0x28, 0x29, 0x2A, 0x2B, 0x2C, 0x2D, 0x2E, 0x2F):
        nm = {0x28: 'ADD', 0x29: 'MADD', 0x2A: 'MUL', 0x2B: 'MAX',
              0x2C: 'SUB', 0x2D: 'MSUB', 0x2E: 'OPMSUB', 0x2F: 'MINI'}[op]
        if op == 0x2E:
            return '%s%s vf%02d, vf%02d, vf%02d' % (nm, m, fd, fs, ft)
        return '%s%s vf%02d, vf%02d, vf%02d' % (nm, m, fd, fs, ft)
    # special space
    sop = (w & 3) | ((w >> 4) & 0x7C)
    nm = UPPER_SPECIAL.get(sop, 'RAWS 0x%02x' % sop)
    if nm in ('ITOF0', 'ITOF4', 'ITOF12', 'ITOF15'):
        return '%s%s vf%02d, vf%02d' % (nm, m, ft, fs)  # dest is FT
    if nm in ('FTOI0', 'FTOI4', 'FTOI12', 'FTOI15', 'ABS'):
        return '%s%s vf%02d, vf%02d' % (nm, m, ft, fs)
    if nm == 'CLIP':
        return 'CLIP vf%02d.xyz, vf%02d.w' % (fs, ft)
    if nm.endswith('bc'):
        base, bc = nm[:-2], sop & 3
        return '%s vf%02d, vf%02d, vf%02d.%s' % (base, fd, fs, ft, LANE[bc])
    if nm.endswith('q'):
        return '%s vf%02d, vf%02d, Q' % (nm[:-1], fd, fs)
    if nm.endswith('i'):
        return '%s vf%02d, vf%02d, I' % (nm[:-1], fd, fs)
    if nm in ('ADDA', 'MADDA', 'MULA', 'SUBA', 'MSUBA', 'OPMULA'):
        return '%s%s vf%02d, vf%02d, vf%02d' % (nm, m, fd, fs, ft)
    if nm == 'NOP':
        return 'NOP'
    return nm


def decode_pair(pc):
    lower = struct.unpack_from('<I', CODE, pc)[0]
    upper = struct.unpack_from('<I', CODE, pc + 4)[0]
    imm = struct.unpack('<f', struct.pack('<I', lower))[0]
    return decode_upper(upper, imm), decode_lower(pc, lower, upper)


def dump(start, end):
    for pc in range(start, end, 8):
        up, lo = decode_pair(pc)
        flag = 'E' if (struct.unpack_from('<I', CODE, pc + 4)[0] >> 31) & 1 else ' '
        print('0x%04x %s %-42s | %s' % (pc, flag, up, lo))


def verify():
    bad = []
    for pc in range(0, 0x4000, 8):
        up, lo = decode_pair(pc)
        for text in (up, lo):
            if text.startswith('RAW') or text.startswith('IMM') and len(text) > 12:
                bad.append('0x%04x %-40s | %s' % (pc, up, lo))
                break
    print('undecoded slots: %d' % len(bad))
    for line in bad[:24]:
        print('  ' + line)
    return not bad


if __name__ == '__main__':
    ap = argparse.ArgumentParser()
    ap.add_argument('--verify', action='store_true')
    ap.add_argument('--range', nargs=2, type=lambda s: int(s, 0))
    args = ap.parse_args()
    if args.verify:
        sys.exit(0 if verify() else 1)
    if args.range:
        dump(args.range[0], args.range[1])
