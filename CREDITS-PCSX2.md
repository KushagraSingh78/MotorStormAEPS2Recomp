# Third-party credits

## PCSX2 — reference for VU1 arithmetic semantics (no code copied)

- **Project:** PCSX2 (PlayStation 2 emulator) — https://github.com/PCSX2/pcsx2
- **Local checkout consulted:** `pcsx2/` in this workspace
- **Revision:** `b5eec33a96f00e6c2d4709a28d054c2fceba5623`
- **License:** GNU General Public License v3 (`pcsx2/COPYING.GPLv3`)

### What was taken

**Semantics only — no source code was copied into this repository.**

While decoding the VU1 microprogram `0x1c28` (Card 1), the exact behaviour of the FMAC
conversion instructions was needed for byte-exact vertex output. The following was read as a
reference and re-implemented independently from the description:

| Consulted in PCSX2 | Fact established | Used in this repo as |
|---|---|---|
| `pcsx2/x86/microVU_Upper.inl` → `mVU_FTOIx()` | `FTOI0/4/12/15` multiply by a scale (`4 → 16.0`, `12 → 4096.0`, `15 → 32768.0`), truncate toward zero (`cvttps2dq` semantics), and clamp unrepresentable values to `INT32_MAX` (positive) / `INT32_MIN` (negative) | the `FTOI4`/`FTOI12` specification in `VU1_1C28_SPEC.md` and any host-side reimplementation |
| `pcsx2/x86/microVU_Upper.inl` → `mVU_ITOFx()` | `ITOF0/4/12/15` are the inverse integer→float conversions with the same scale factors | same |

No files, functions, macros, tables or comments from PCSX2 exist in this repository. The
implementation notes above are a factual description of hardware behaviour (the EE/VU1 ISA), which
is not itself copyrightable expression.

### If PCSX2 code is ever copied into this repository

PCSX2 is **GPLv3**. Copying any of its source into this tree makes the combined work a derivative
of GPLv3 code, which means:

1. `pcsx2/COPYING.GPLv3` must be copied to the repository root as `COPYING.GPLv3`, and
2. the combined work must be distributed under GPLv3 (source availability on distribution,
   copyleft on the whole), and
3. each file containing or derived from PCSX2 code must carry a header stating the origin,
   the upstream revision above, and the GPLv3 terms.

**Recording this now so nobody has to guess later: as of this revision, nothing in this repo is
GPL-derived, and the notes above are the only PCSX2 input.**

### Other references credited in this repo

- **raylib** (zlib) — windowing/GL host layer, consumed as a CMake dependency under `PS2Recomp/out/build/_deps/raylib-src`.
- **RenderDoc** (`renderdoccmd`) — used as an external tool for frame capture and thumbnails; not linked.
- PS2 hardware behaviour described in `VU1_1C28_SPEC.md` was derived from this project's own
  disassembly of `game_data/SCES_555.73` (`tools/vu1_disasm_local.py`, `tools/vu1_code_1c28.bin`).
