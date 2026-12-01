from elftools.elf.elffile import ELFFile
import sys

p = r'game_data/SCES_555.73'
with open(p, 'rb') as f:
    elf = ELFFile(f)
    addr = int(sys.argv[1], 0) if len(sys.argv) > 1 else 0x2db758
    for sec in elf.iter_sections():
        a = sec['sh_addr']
        s = sec['sh_size']
        if a and a <= addr < a + s:
            print(f"section {sec.name} addr=0x{a:x} size=0x{s:x} off=0x{sec['sh_offset']:x} type={sec['sh_type']} flags=0x{sec['sh_flags']:x}")
            data = sec.data()
            rel = addr - a
            print("bytes at addr:", data[rel:rel + 32].hex())
    print("--- loadable segments ---")
    for seg in elf.iter_segments():
        if seg['p_type'] == 'PT_LOAD':
            print(hex(seg['p_vaddr']), hex(seg['p_offset']), hex(seg['p_filesz']), hex(seg['p_memsz']))
