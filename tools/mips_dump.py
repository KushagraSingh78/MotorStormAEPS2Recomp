#!/usr/bin/env python3
"""Minimal MIPS64/EE disassembler for the stripped SCES_555.73 ELF.

Usage:
    python tools/mips_dump.py <elf> <vaddr> [length]

Prints capstone disassembly plus a best-effort annotation of PCs referenced by
direct jal/branch instructions, and ASCII strings found within +/- 0x400 bytes
of any `lui/addiu` address pair that lands in a loaded segment.
"""
import struct
import sys

from capstone import Cs, CS_ARCH_MIPS, CS_MODE_MIPS64, CS_MODE_LITTLE_ENDIAN


def load_elf(path):
    data = open(path, "rb").read()
    assert data[:4] == b"\x7fELF", "not an ELF"
    is64 = data[4] == 2
    assert not is64, "expected ELF32"
    e_phoff = struct.unpack_from("<I", data, 0x1C)[0]
    e_phentsize = struct.unpack_from("<H", data, 0x2A)[0]
    e_phnum = struct.unpack_from("<H", data, 0x2C)[0]
    segs = []
    for i in range(e_phnum):
        off = e_phoff + i * e_phentsize
        p_type, p_offset, p_vaddr, p_paddr, p_filesz, p_memsz, p_flags, p_align = struct.unpack_from(
            "<IIIIIIII", data, off
        )
        if p_type == 1:  # PT_LOAD
            segs.append((p_vaddr, p_offset, p_filesz, p_memsz))
    return data, segs


def read_vaddr(data, segs, vaddr, size):
    for p_vaddr, p_offset, p_filesz, p_memsz in segs:
        if p_vaddr <= vaddr < p_vaddr + p_filesz:
            fo = p_offset + (vaddr - p_vaddr)
            return data[fo:fo + size]
    return b""


def cstring_at(data, segs, vaddr, maxlen=128):
    raw = read_vaddr(data, segs, vaddr, maxlen)
    if not raw:
        return None
    end = raw.find(b"\x00")
    if end < 0:
        end = len(raw)
    try:
        s = raw[:end].decode("ascii")
    except UnicodeDecodeError:
        return None
    if not s:
        return None
    if sum(ch.isprintable() or ch in "\r\n\t" for ch in s) != len(s):
        return None
    return s


def main():
    path = sys.argv[1]
    start = int(sys.argv[2], 0)
    length = int(sys.argv[3], 0) if len(sys.argv) > 3 else 0x200
    data, segs = load_elf(path)
    code = read_vaddr(data, segs, start, length)
    md = Cs(CS_ARCH_MIPS, CS_MODE_MIPS64 | CS_MODE_LITTLE_ENDIAN)
    md.detail = False
    md.skipdata = True
    lui_val = {}
    for insn in md.disasm(code, start):
        note = ""
        m = insn.mnemonic
        ops = insn.op_str
        # Track lui/addiu and lui/ori pairs for string refs.
        if m == "lui":
            reg, imm = ops.split(", ")
            lui_val[reg] = int(imm, 0) << 16
        elif m in ("addiu", "ori") and ", " in ops:
            reg, rest = ops.split(", ", 1)
            if "," in rest:
                base, imm = rest.split(", ")
                imm = int(imm, 0)
                if base in lui_val:
                    addr = (lui_val[base] + imm) & 0xFFFFFFFF
                    s = cstring_at(data, segs, addr)
                    if s:
                        note = f'  ; 0x{addr:08x} "{s[:80]}"'
                    elif 0x100000 <= addr < 0x34d55c:
                        note = f"  ; 0x{addr:08x}"
        print(f"0x{insn.address:08x}: {insn.bytes.hex():8s} {m:10s} {ops}{note}")


if __name__ == "__main__":
    main()
