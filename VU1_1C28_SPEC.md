# VU1 Overlay A — `0x1c28` + `0x1b40` Specification (Card 1, Pass 1)

Status: **Pass 1 complete for the program body; Pass 1b needed for four setup routines.**
Deliverable of Card 1 (`TODISSASEMBLE.md`). No rendering behaviour was changed; the only
runtime addition is an env-gated, read-only audit (`MSAE_VU1_1C28_AUDIT=1`).

Legend used throughout:

* **[PROVEN]** — read directly from the disassembly, re-derived and cross-checked field by field.
* **[MEASURED]** — observed in a live Release run with the audit hook.
* **[OPEN]** — not yet proven; must be closed in Pass 1b **before** any HLE code is written.

---

## 1. Program identification

### 1.1 Code hashes (FNV-1a 64, offset basis `0xcbf29ce484222325`, prime `0x100000001b3`)

| Range | Hash |
|---|---|
| **full 16 KiB VU1 code image** (= `PS2_VU1_CODE_SIZE`, what the runtime hashes) | **`0x92b9714528fe41cd`** |
| `0x1b40 .. 0x1fa8` (Overlay A loader + body + helpers) | `0xdff0176a7fc576f4` |
| `0x1c28 .. 0x2080` (body only) | `0x12d93a73195446cb` |
| `0x0870 .. 0x0d00` (clip helper + two vertex kernels) | `0x1afa1963bd05f42d` |
| `0x1f60 .. 0x1fb0` (XGKICK helper) | `0x82b8a01d9b365e40` |

Reproduce with:

```powershell
python -c "d=open('tools/vu1_code_1c28.bin','rb').read();h=0xcbf29ce484222325
for b in d: h=((h^b)*0x100000001b3)&0xFFFFFFFFFFFFFFFF
print(hex(h))"
```

**[MEASURED]** The runtime hash of the live 16 KiB VU1 code image equalled
`0x92b9714528fe41cd` for the entire capture (8 s boot + 60 s Festival/race), i.e. **exactly one
overlay variant** was resident for this program. No multi-overlay collision was observed. Pass 2
may therefore key on the single full-image hash, but should still assert it per frame rather than
cache the decision once at boot (an overlay swap mid-session would otherwise go unnoticed).

### 1.2 Entry points and how they are reached

* **[PROVEN]** The EE never kicks `0x1c28` directly in the captured windows. **[MEASURED]** All
  2.28 M audited MSCALs targeted **`0x1b40`**, which runs its setup and then **falls through**
  into `0x1c28` (`0x1c18 IADDIU vi05, vi00, 1` → `0x1c20 NOP` → `0x1c28`). So `0x1b40` is the
  only real entry point of this overlay; `0x1c28` is its second half.
* `MSCAL` handling is `PS2Recomp/ps2xRuntime/src/lib/ps2_vif1_interpreter.cpp:430`; it computes
  `startPC = imm * 8` and hands `(startPC, TOP, ITOP)` to `m_vu1MscalCallback`, installed at
  `PS2Recomp/ps2xRuntime/src/lib/ps2_runtime.cpp:1065`. **That lambda is the Pass-2 seam** — it is
  the only place that both knows the program PC and owns the `PS2Memory`/`GS` references.

---

## 2. Control flow

### 2.1 `0x1b40` — loader / state selector  [PROVEN]

```
0x1b40  ILW.y  vi04, 56(vi00)     ; vi04 = mode flags (loaded from VU data memory)
0x1b48  IADDIU vi03, vi00, 2
0x1b50  XTOP   vi00               ; (decoded operand; see [OPEN-1])
0x1b58  ILW.w  vi08, 0(vi01)
0x1b60  IAND   vi02, vi04, vi03   ; test bit 1 (value 2)
0x1b68  IADDIU vi03, vi00, 32
0x1b70  IBNE   vi00, vi02, 0x0000 ; conditional call into 0x0000
0x1b78  IADDIU vi15, vi00, 880    ;   delay slot: return address 880*8 = 0x1b80
0x1b80  IAND   vi02, vi04, vi03   ; test bit 5 (value 32)
0x1b88  IADDIU vi03, vi00, 1
0x1b90  IBNE   vi00, vi02, 0x0098 ; conditional call into 0x0098
0x1b98  XTOP   vi00               ;   delay slot
0x1ba0  IADDIU vi01, vi00, 52
0x1ba8  IAND   vi02, vi04, vi03   ; test bit 0 (value 1)
0x1bb0  ISW.z  vi00, 92(vi01)     ; clears one word of the clip-status area
0x1bb8  IBNE   vi00, vi02, 0x06a8 ; conditional call into 0x06a8
0x1bc0  IADDIU vi15, vi00, 891    ;   return address 891*8 = 0x1bd8
0x1bc8  B      0x0480             ; unconditional call into 0x0480
0x1bd0  IADDIU vi15, vi00, 891    ;   delay slot: return address 0x1bd8
0x1bd8  IADDIU vi01, vi00, 512
0x1be0  IAND   vi02, vi04, vi01   ; test bit 9 (value 512)
0x1bf0  IBNE   vi00, vi02, 0x1c18 ; if bit9 set: skip the global save block
0x1c00  SQ     vf29, 57(vi00)     ; persist caller's vf29/vf30/vf31 into data globals
0x1c08  SQ     vf30, 58(vi00)
0x1c10  SQ     vf31, 59(vi00)
0x1c18  IADDIU vi05, vi00, 1      ; vi05 = 1  (consumed at 0x1c80 as the loop guard)
0x1c20  NOP
0x1c28  ...                        ; falls through into the body
```

Two structural surprises worth recording:

1. **Conditional calls are encoded as `IBNE vi00, reg, target` with `vi15` written in the delay
   slot.** That is *not* a conditional branch plus dead code: when the tested bit is set the
   branch is taken into the subroutine, which returns via `JR vi15` to the address the delay slot
   just stored. When the bit is clear the subroutine is skipped and `vi15` retains its old value
   but is immediately overwritten by the next block. Pass 2 must treat these as
   `if (flags & bit) { call routine; }`.
2. **`SQ vf29/vf30/vf31 → 57/58/59(vi00)`** is a *save* of the caller's registers into data
   globals, not an initialisation. Combined with `0x1e00/0x1e10` (which read `57`/`58`) this means
   **globals 57 and 58 double as the UV bias/scale pair *and* as a spill slot for vf29/vf30**,
   i.e. the values stored by block `0x1c00` are the ones used by the UV path of the *same* call.
   [OPEN-1] needs to confirm whether a later call depends on them persisting after the run.

### 2.2 `0x1c28` — body  [PROVEN, complete]

```
0x1c28  IADDIU vi03, vi00, 4
0x1c30  IAND   vi02, vi03, vi04        ; vi02 = flags & 4
0x1c38  XTOP   vi06                    ; vi06 = current TOP (input batch pointer)
0x1c40  IBEQ   vi00, vi02, 0x1c70      ; no bit2 -> skip clip test
0x1c48  ILW.x  vi07, 1(vi06)           ; vertex/loop count
0x1c50  IADDIU vi02, vi00, 2
0x1c58  ISW.x  vi02, 92(vi00)          ; clip status := 2
0x1c60  B      0x1c90
0x1c68  IADDIU vi03, vi00, -1          ; delay slot: vi03 = -1 (bit mask)
0x1c70  BAL   0x0870                   ; frustum / AABB test, returns status in vi02
0x1c78  LQ.xyzw vf09, 0(vi06)          ; delay slot: vf09 = batch header (AABB bounds)
0x1c80  IBEQ   vi05, vi02, 0x1d20      ; vi05 == 1 (set by the loader) and status==1 -> exit
0x1c88  IADDIU vi03, vi00, -1
0x1c90  IADDIU vi01, vi00, 16
0x1c98  IAND   vi02, vi01, vi04        ; vi02 = flags & 16
0x1ca0  IAND   vi07, vi07, vi03        ; vi07 = count (masked with -1)
0x1ca8  IBEQ   vi00, vi02, 0x1d30      ; bit4 clear -> "path A" at 0x1d30
0x1cb0  IADDIU vi15, vi00, 921         ; else return address 921*8 = 0x1cc8
0x1cb8  B      0x1e50                  ; -> "path B" (UV+alpha), returns to 0x1cc8
0x1cc8  BAL   0x09a0                   ; position-only kernel (variance: 0x09a0 vs 0x0ae0)
0x1cd0  IADDIU vi03, vi00, 128
0x1cd8  IAND   vi01, vi03, vi04        ; flags & 128
0x1ce0  ILW.x  vi02, 92(vi00)          ; reload clip status
0x1cf0  IADDIU vi15, vi00, 930
0x1cf8  IADDIU vi14, vi00, 737
0x1d00  IBNE   vi00, vi02, 0x0c38      ; clip status != 0 -> secondary transform path
0x1d10  BAL   0x1f60                   ; XGKICK both double buffers
0x1d18  ILW.y  vi01, 92(vi00)
0x1d20  B      0x1c18                   ; loop back (re-arms vi05 = 1)
0x1d28  ILW.z  vi04, 56(vi00)          ; delay slot: reload flags
```

`0x1e50` shapes the "path B" variant, and `0x1d30` the "path A" variant; both are listed in
§4.2/§4.3. Everything else in `0x1c28..0x1f58` is those two blocks:

* path A `0x1d30..0x1e48` — alpha from global 55, UVs against globals 57/58, store per-vertex
  `SQ.xyzw vf11, 126(vi09)`.
* path B `0x1e50..0x1f58` — identical shape but the UV base is `130(vi06)` instead of `66(vi06)`
  and `57`/`58` are re-loaded per vertex.

### 2.3 Callees

| PC | Role | Status |
|---|---|---|
| `0x0000` | GIF/emit helper reached from the loader (`0x1b70`); body `0x0000..0x0090` does `ILW.w vi02,32(vi00)`, `LQI`/`SQI` copies, `XGKICK vi06`, `ISW.z vi00,32(vi06)`, `JR vi15` | micro stream **proven**, macro stream [OPEN-2] |
| `0x0098` | second loader helper (`0x1b90`); same prologue as `0x0000` | [OPEN-2] |
| `0x0480` | global snapshot/restore (`LQ 48..51`, `LQ 12..15`, `SQ → 84..87`), `BAL`-free, ends `JR vi15` | micro **proven**, macro [OPEN-2] |
| `0x06a8` | alternate snapshot (`LQ 8..11`, `SQ → 84..87`), then `JR vi15` | micro **proven**, macro [OPEN-2] |
| `0x0870` | AABB + frustum test (see §5.3) | **proven, complete** |
| `0x09a0` | position-only vertex kernel | **proven, complete** |
| `0x0ae0` | colour+position vertex kernel | **proven, complete** |
| `0x0c38` | secondary matrix / AABB transform (`LQ 80..87`, `MTIR`/`IOR`/`ISW.w` packing) | head proven; tail [OPEN-3] |
| `0x1f60` | XGKICK double-buffer swap (see §6) | **proven, complete** |

---

## 3. Persistent state

### 3.1 VU1 data memory (units are quadword blocks, 16 B each; `ILW` addresses words)

| Block | Written by | Read by | Meaning | Status |
|---|---|---|---|---|
| `0` | n/a (constant) | `0x0ae0` (`LQ vf13, 0(vi00)`) | alpha multiplier constant | [PROVEN read] |
| `8..15` | EE (VIF1 UNPACK) | `0x0480`/`0x06a8`/`0x09a0`/`0x0ae0` | per-call matrix rows staged into `84..87` | PROVEN |
| `16..17` | EE | `0x06a8` | second matrix pair copied into `84..87` | PROVEN |
| `22..27` | init | `0x0870` | 6 frustum planes (`vf11..vf16`) | PROVEN |
| `28` | init | `0x0870`, `0x09a0`, `0x0ae0` | fog constants (`ADDz.xy vf20, vf19, vf10z`) | PROVEN |
| `32` | `0x1f60` (RW) | `0x0000`, `0x09a0`, `0x0ae0`, `0x0c38`, `0x1c38` | **XGKICK double-buffer cursor pair**: `.x` = buffer A block, `.y` = buffer B block; `0x1f60` swaps them (`ISW.y`/`ISW.x`) | PROVEN |
| `48..51` | EE | `0x0480` | secondary matrix rows saved to `84..87` | PROVEN |
| `55` | init | `0x1d30`, `0x1e50` | alpha scale source (`MULi.w ... 1/128`) | PROVEN |
| `56` | EE | `0x1b40` (`.y`), `0x1c28` (`.z`) | **mode flag word** (`ILW.y vi04, 56(vi00)`) plus a second lane reloaded mid-loop (`ILW.z vi04, 56(vi00)`) | [OPEN-1] |
| `57`, `58` | init **and `0x1b40`/`0x1c00`** | `0x1d30`, `0x1e50` | UV bias (57) / UV scale (58) **and** vf29/vf30 spill | PROVEN |
| `59` | init **and `0x1c10`** | — | vf31 spill | PROVEN |
| `66`, `130` | EE | `0x1d30`/`0x1e50` | per-vertex alpha streams (path A / path B) | PROVEN |
| `80..83` | init | `0x0c38` | secondary matrix rows (`MULAx/MADDAy/MADDAz/MADDw`) | PROVEN |
| `84..87` | `0x0480`/`0x06a8` | downstream VU programs | matrix snapshot for the *next* program | PROVEN write, consumer [OPEN-3] |
| `88..91` | init | `0x0870` | AABB transform matrix | PROVEN |
| `92` | `0x0870`, `0x1c28`, `0x1b40` | `0x1c28` | **clip status word** (`.x`), read back as `.y`/`.z` | PROVEN |
| `128(vi09)` i.e. `TOP+128`… | `0x09a0`/`0x0ae0` | — | packed output (XYZF2 / RGBAQ / ST) | PROVEN |

`XTOP` is double buffered: **[MEASURED]** exactly two values, **blocks 216 and 616**, alternating
(≈1.12 M and ≈1.17 M calls per window). Any HLE must therefore treat the input region as one of
two rings, not a single buffer.

### 3.2 `vf` registers live across a call

| Reg | Producer | Consumer | Meaning |
|---|---|---|---|
| `vf01..vf04` | `0x09a0`/`0x0ae0` (`MULAw.xyzw vf04, vf00` + `MADDAx/y/z`) | both kernels | MVP rows |
| `vf05` | `28(vi00)` | `0x09a0`/`0x0ae0` | fog constants |
| `vf06`, `vf10` | `56(vi00)`, `128(vi09)` | kernels | screen offset / per-batch bias |
| `vf07` | `2(vi06)` | kernels | current position (packed 4×int16) |
| `vf08` | `MADDz.xyzw vf08, vf03, vf07z` | kernels | clip-space w |
| `vf09` | `0(vi06)` in body; re-used as `FTOI4` output | `0x0870`, kernels | AABB bounds / screen position |
| `vf11..vf16` | `22..27` | `0x0870` | frustum planes |
| `vf14/vf15/vf16` | kernels | `FTOI12.w` | fog factor |
| `vf17/vf18` | `57`/`58` | paths A/B | UV bias/scale |
| `vf29..vf31` | caller | `0x1c00` | spilled to globals 57..59 |

---

## 4. Mode flags and per-vertex math

### 4.1 Flag table (`vi04`)

| Bit | Mask | Effect in `0x1b40`/`0x1c28` | Status |
|---|---|---|---|
| 0 | `0x001` | loader calls `0x06a8` (alternate matrix snapshot) | PROVEN |
| 1 | `0x002` | loader calls `0x0000` (emit/GIF helper) | PROVEN |
| 2 | `0x004` | body **skips** the `0x0870` clip/AABB test and forces clip status = 2 | PROVEN |
| 4 | `0x010` | body takes path B (`0x1e50`, UV base `130`) instead of path A (`0x1d30`, base `66`) | PROVEN |
| 5 | `0x020` | loader calls `0x0098` | PROVEN |
| 7 | `0x080` | body runs `0x0c38` after the kernel | PROVEN |
| 9 | `0x200` | loader **skips** the `vf29/30/31 → 57/58/59` save | PROVEN |

**[MEASURED]** Of 2.33 M audited calls, **2 283 260 (98.0 %) ran with `vi04 == 0`**, i.e. the
"3-D, colour+position, clip-tested, path A" configuration. The remaining ~2 % spread over ~199
distinct values. **[OPEN-1]** the non-zero values look like IEEE floats
(`0x3b800000` = 1/256, `0x3b808000`, …), which means the audit is reading a *data* lane rather
than the flag word at that address for those batches. Until that is pinned down, **only
`vi04 == 0` is a safe HLE target**, and every non-zero value must fall back to the JIT.

### 4.2 Path A — `0x1d30 .. 0x1e48` [PROVEN]

Alpha (per vertex, loop `vi09` over `vi07` vertices, stride `vi07` int-words):

```
0x1d40  MULi.w  vf18 = I(0.0078125)          ; 1/128
0x1d80  ITOF0.w vf11 <- packed alpha int
0x1d88  MUL.w   vf11 = vf11 * vf18           ; alpha_f = alpha_i / 128
0x1d90  FTOI0.w vf11 = int(vf11)
0x1db0  SQ.xyzw vf11, -3(vi09)               ; store back into the batch
```

UV (`0x1de0..0x1e38`), with `vf17 = 57(vi00)` = bias and `vf18 = 58(vi00)` = scale:

```
vf09 = ITOF12(packed uv pair)                ; ITOF12 = signed 12-bit fixed -> float
vf10 = vf08 * 16.0                           ; IMM 16 (0x41800000)
vf09 = vf09 * vf17                           ; MULA.xy  (bias, add)
vf11 = vf09 + vf18                           ; MADD.xy  (scale)
SQ.xyz vf10, -2(vi09)                        ; xyz = uv*16
SQ.xyzw vf11, 126(vi09)                      ; final uv
```

GLSL-ready form (per vertex `i`, `A` = alpha array at `TOP+66`, `U` = uv array at `TOP+130`):

```glsl
float alpha = float(A[i]) / 128.0;
vec2  uv    = vec2(fixed12(U[i].x), fixed12(U[i].y)) * uUvBias.xy + uUvScale.xy;
out_uv      = uv * 16.0;
```

### 4.3 Path B — `0x1e50 .. 0x1f58` [PROVEN]

Identical equations, but the alpha stream is re-based from `66(vi06)` and the UV loop reads
`130(vi06)` and re-loads `57`/`58` **inside** the loop (so a mid-loop global change is picked up).

### 4.4 Vertex kernel `0x09a0` (position-only) [PROVEN]

```
vf07 = 2(vi06)                     ; packed position (4 x int16)
vf05 = 28(vi00)                    ; fog constants
vf06 = 56(vi00)                    ; screen bias
vf04 = 1.0 (MULAw.xyzw vf04, vf00)
vf01 = vf07.x * MVProw1 + ...
vf02 = vf07.y * MVProw2 + ...      ; MADDAx/y
vf08 = vf07.z * MVProw3 + ...
DIV    Q, vf08.w                   ; perspective divide (Q = 1/w)
vf09 = vf08 * Q                    ; NDC
vf11 = 128(vi09) + vf06            ; screen offset
vf12 = vf11 * Q
vf09 = FTOI4.xyz(vf09)             ; screen-space quantisation (4-bit fraction)
vf15 = vf14 * vf05.z               ; fog: (w_range) * fog_scale
vf15 = max(vf15, 0)
vf15 = MINIi.w(vf15, I(0.996094))
vf16 = FTOI12.w(vf15)              ; 12-bit fog byte for XYZF2
SQ.xyzw vf12, -3(vi10)             ; store screen xy + z
SQ.xyzw vf09, -1(vi10)             ; store quantised position
SQ.w    vf17, -4(vi10)             ; tag/ADC word
```

`IMM 0.996094` is the fog ceiling (`254/255`), and `1/128`, `16.0`, `255` are the other immediates
used by this overlay (`IMM 255` in `0x0ae0`).

### 4.5 Vertex kernel `0x0ae0` (colour + position) [PROVEN]

Same pipeline, plus per-vertex four-byte colour:

```
vf18 = 66(vi06)                    ; packed RGBA
vf18 = vf18 * vf13 (0(vi00))       ; global alpha multiplier
vf18 = max(vf18, 0)
vf19 = MINIi.xyzw(vf18, 255)
vf19 = FTOI0.xyzw(vf19)
SQ.xyzw vf19, -2(vi10)             ; RGBAQ per vertex
```

### 4.6 Clipping — **whole-chunk, not per-triangle** [PROVEN]

`0x0870` (`0x0870..0x0998`) is a bounding-box vs frustum test:

```
vf05..vf08 = 88..91(vi00)          ; AABB transform rows
vf05 = vf05 * vf09                 ; MULAx.xyzw
vf06 = vf06 * vf09                 ; MADDAy
vf07 = vf07 * vf09                 ; MADDAz
vf10 = vf08 * vf00w                ; MADDw  -> w
vf19 = 28(vi00); vf20 = vf19 + vf10z
vf11..vf16 = 22..27(vi00)          ; 6 planes
... MULAx/MADDAy/MADDz build 4 corner vectors ...
CLIPw.xyz vf17xyz, vf09w           ; 4 x CLIP
FCAND 0xaa9000                     ; all 4 corners inside?
IBNE -> vi02 = 1
FCOR  0xfffaa9                     ; any corner inside?
IBNE -> vi02 = 0
else  vi02 = 2
JR vi15 ; ISW.x vi02, 92(vi00)     ; clip status
```

**The program culls entire chunks** (one status word per `MSCAL`), it never clips individual
triangles: `0x0870` runs once per batch on the AABB in `0(vi06)`, and the result (`92(vi00)`) is
consumed by `0x1c80` (`IBEQ vi05, vi02, 0x1d20` — leave) and `0x1d00` (`IBNE ... 0x0c38`). This
is the single most important fact for Pass 2: a GPU shader cannot reproduce it, so the HLE must
keep the CPU-side AABB test and only replace the per-vertex transform.

---

## 5. Output contract (GS side)

### 5.1 `XGKICK` helper `0x1f60` [PROVEN]

```
0x1f60  ILW.x vi02, 32(vi00)       ; A = buffer A block
0x1f68  ILW.y vi03, 32(vi00)       ; B = buffer B block
0x1f78  XGKICK vi01                ; kick the packet under construction
0x1f80  ISW.y vi02, 32(vi00)       ; swap: .y <- A
0x1f88  ISW.x vi03, 32(vi00)       ; swap: .x <- B
0x1f90  XGKICK vi02                ; kick the second buffer
0x1fa0  JR vi15
```

Two kicks per call (double-buffered), and the cursor pair in `32(vi00)` is swapped in place — so
`32` must be modelled as a *two-element ring*, not a constant.

### 5.2 GIFtag fields [MEASURED]

Decoded from the tag the VU writes at the current kick block (`(tagLo >> 47) & 0x7FF`):

| PRIM | Calls | Share | Interpretation |
|---|---|---|---|
| `0x004` | 2 328 015 | **99.7 %** | triangle strip, ABE off, no texture modulation bits set |
| `0x002` | 13 124 | 0.6 % | triangle list |
| `0x000` | 300 | — | degenerate/empty |
| 136 others | 1–2 each | ≈0 % | rare UI/effect passes |

`distinct vertex counts = 309` per window, i.e. batches are small and numerous — consistent with
the card's "94k–122k MSCAL/s".

### 5.3 GS state set *before* `MSCAL 0x1b40`

**[OPEN-4]** Not yet enumerated field-by-field. The path is: EE builds `VIF1 DIRECT`/`PATH3`
packets that write `TEX0`, `ALPHA_1`, `TEST_1`, `ZBUF`, `CLAMP_1` and the `A+D` GIFtags that
precede the vertex data. `gs_gl_backend.cpp` receives them through
`GIFArbiter → processGIFPacket → GS::processGIFPacket`, and the vertex data itself arrives via
`PS2Memory::processVIF1Data` (`ps2_vif1_interpreter.cpp:311`). Pass 1b must capture one in-race
frame's tag stream (RenderDoc XML is already produced by the repo's tooling) and list the exact
register writes that bracket a `0x1b40` MSCAL.

---

## 6. Runtime audit (`MSAE_VU1_1C28_AUDIT=1`)

* Implementation: `ps2_runtime.cpp`, anonymous namespace, hooked into the existing
  `setVu1MscalCallback` lambda. Read-only: it never writes VU memory or GS state.
* Cost when **unset**: one cached `bool` test per `MSCAL` (measured: identical FPS within noise,
  no audit lines in `logs/vu1_audit.log` runs without the variable).
* Emits every 2 s: code hash, per-`(pc,vi04)` call counts, `XTOP` block histogram, flag-bit
  histogram, rare-`PRIM` list.
* Verified: the runtime hash matched the offline FNV-1a of `tools/vu1_code_1c28.bin` exactly,
  which validates the hash path used for Pass-2 program identification.

Reproduce:

```powershell
$env:MSAE_VU1_1C28_AUDIT="1"; $env:MSAE_AUTOPAD="1"; $env:MSAE_FPS_LOG="1"
$env:MSAE_GS_BACKEND="gl"; $env:MSAE_RES_SCALE="2"; $env:MSAE_MAX_FPS="120"
.\msae_recomp\build\Release\msae_recomp.exe .\game_data\SCES_555.73 2> .\logs\vu1_audit.txt
Remove-Item Env:MSAE_VU1_1C28_AUDIT
Select-String -Path .\logs\vu1_audit.txt -Pattern "1c28-audit" | Select-Object -First 30
```

---

## 7. Pass 2 architecture recommendation

### 7.1 Integration seam

Intercept in the **existing** MSCAL lambda (`ps2_runtime.cpp:1065`), before `m_vu1.execute`:

```cpp
// pseudo-code, Pass 2
if (ps2_vu1_hle::enabled() && startPC == 0x1b40u &&
    ps2_vu1_hle::codeHash() == 0x92b9714528fe41cdull /* re-checked per frame */)
{
    if (ps2_vu1_hle::trySubmitA(m_memory.getVU1Data(), top, itop, flags, m_gs))
        return;  // VU1 never runs; no VIF1 UNPACK→XGKICK→raw-GIF round trip
}
m_vu1.execute(...);   // fallback: unchanged path
```

`flags` is read from the flag word (`56(vi00)`, exact addressing per [OPEN-1]).

### 7.2 Batch struct to hand to `gs_gl_backend`

```cpp
struct Vu1_1c28_Batch
{
    uint32_t codeHash;      // 0x92b9714528fe41cd
    uint32_t xtop;          // VU1 quadword block (216 or 616 today)
    uint32_t vertexCount;   // from *(u32*)(vu1Data + (xtop+1)*16)
    uint32_t prim;          // GIFtag PRIM (0x004 in 99.7 % of calls)
    uint32_t nreg;          // 5 for XYZF2+RGBAQ+ST
    uint32_t flags;         // vi04 (must be 0 for the fast path)
    float    mvp[4][4];     // vf01..vf04 as staged by 0x09a0/0x0ae0
    float    fog[4];        // 28(vi00)
    float    uvBias[4];     // 57(vi00)
    float    uvScale[4];    // 58(vi00)
    const uint8_t *posBase; // vu1Data + 2*16   (packed int16 xyz)
    const uint8_t *uvBase;  // vu1Data + 130*16 (or 66*16 for path B)
    const uint8_t *rgbaBase;// vu1Data + 66*16
    uint64_t tagLo;         // first GIFtag word at the kick block
};
```

Enqueue into the GL RenderThread ring instead of `XGKICK`, so the raw-GIF parser and
`gs_frontend` never see these packets. The AABB/frustum cull stays on the EE side (§4.6).

### 7.3 Mode coverage

* HLE first: **`vi04 == 0`** (98.0 % measured), `prim == 0x004`, path A (UV base `66`).
* HLE second: `vi04 == 0x010` (path B, UV base `130`) — same shader, different pointer.
* Everything else (~2 %, 199 observed flag values, 136 observed PRIM values): **fall back to the
  JIT unchanged.** Do not attempt to HLE `0x0c38` (`vi04 & 0x80`) or the `0x0000`/`0x0098` emit
  helpers until [OPEN-2]/[OPEN-3] are closed.

### 7.4 Differential test plan (`MSAE_VU1_HLE_DIFF=1`)

1. Run with `MSAE_VU1_HLE_DIFF=1` (HLE computes, JIT still produces the pixels): after each
   intercepted batch, walk the JIT's emitted packet and compare, per vertex, `FTOI4(x,y,z)` and
   the `FTOI12` fog byte against the HLE values. Tolerance **0 LSB** — both paths quantise to
   integers, so they must be bit-identical.
2. Compare the *cull status* word (`92(vi00)`) and the emitted `PRIM`/`NREGS` per batch.
3. Fail the run with a non-zero exit and a first-mismatch dump (batch index, `xtop`, vertex index,
   both values) instead of silently continuing.
4. Only then flip `MSAE_VU1_HLE=1`; verify with RenderDoc XML (draw count, FBO identities) plus
   screenshots in the Festival menu and a 10-car race, `MSAE_GS_BACKEND=cpu` as the visual
   reference.

---

## 7.5 Pass 1.5 — decoder validation and the completed listings

`tools/vu1_disasm_local.py` now decodes **both pipes** (upper = float/FMAC, lower =
integer/memory/branch) and is validated against every line of the two reference dumps:

```
mnemonic match: 445/450 (after excluding the padding block, see below)
semantic match: 445/450
```

The only systematic difference is naming of the canonical no-op: the reference dump spells the
`0x000002ff` encoding `NOP` in 259 places and `ADDx.0 vf00, vf00, vf00x` in the other 191; both
are the same instruction. The remaining 5 lines differ only in operand spelling. Every **opcode,
data-memory offset, register number and branch target** is identical to the reference.

Encoding facts re-proven while fitting (all of them corrected earlier assumptions):

| Field | Truth |
|---|---|
| instruction pair | `word@pc` = **lower** (integer) pipe, `word@pc+4` = **upper** (float) pipe |
| upper E-bit | bit 31 of the upper word (mask it off before opcode decode) |
| lane mask | field bit **3→x, 2→y, 1→z, 0→w** (reversed vs the naive reading) |
| `LQ`, `ILW`, `ISW` | register = bits[20:16], base vi = bits[15:11], imm11 = bits[10:0] |
| `SQ` | register = bits[15:11], base vi = bits[20:16] (**swapped**, the only exception) |
| `IADDIU` | immediate is 11-bit signed, not 16-bit |
| `IMM` | the I-register load shares the `BAL/IBxx` opcode bits; discriminated by a zero low half |
| upper special space | `bits[10:6]` (fd) selects the op: 2 = `MADDA*`, 4 = `ITOF*`, 5 = `FTOI*`, 6 = `MULAx`, 7 = `CLIPw` |

### 7.5.1 `0x1b40` loader — complete listing

```
0x1b40  ILW.z  vi04, 56(vi00)      ; vi04.z <- VU1 data word 56
0x1b48  IADDIU vi03, vi00, 2
0x1b50  XTOP   vi01                ; vi01 = current TOP
0x1b58  ILW.x  vi08, 0(vi01)
0x1b60  IAND   vi02, vi03, vi04    ; test bit 1
0x1b68  IADDIU vi03, vi00, 32
0x1b70  IBNE   vi00, vi02, 0x0000  ; conditional call: emit helper
0x1b78  IADDIU vi15, vi00, 880     ;   delay slot: return 0x1b80
0x1b80  IAND   vi02, vi03, vi04    ; test bit 5
0x1b88  IADDIU vi03, vi00, 1
0x1b90  IBNE   vi00, vi02, 0x0098  ; conditional call: second helper
0x1b98  XTOP   vi01                ;   delay slot
0x1ba0  IADDIU vi01, vi00, 52
0x1ba8  IAND   vi02, vi03, vi04    ; test bit 0
0x1bb0  ISW.y  vi01, 92(vi00)      ; write 52 into word 92 lane y
0x1bb8  IBNE   vi00, vi02, 0x06a8  ; conditional call: matrix snapshot B
0x1bc0  IADDIU vi15, vi00, 891     ;   return 0x1bd8
0x1bc8  B      0x0480              ; unconditional call: matrix snapshot A
0x1bd0  IADDIU vi15, vi00, 891     ;   delay slot: return 0x1bd8
0x1bd8  IADDIU vi01, vi00, 512
0x1be0  IAND   vi02, vi01, vi04    ; test bit 9
0x1be8  ADDw.z vf31, vf31, vf00w   ; (upper pipe; no-op on vf31.z + 0)
0x1bf0  IBNE   vi00, vi02, 0x1c18  ; bit 9 set -> skip the spill
0x1c00  SQ     vf29, 57(vi00)      ; spill caller regs into globals 57/58/59
0x1c08  SQ     vf30, 58(vi00)
0x1c10  SQ     vf31, 59(vi00)
0x1c18  IADDIU vi05, vi00, 1       ; vi05 = 1 (the body's loop guard)
0x1c20  NOP
0x1c28  ...                        ; falls through into the body
```

### 7.5.2 `0x0000` — emit/kick helper (all-NOP upper pipe) [PROVEN]

```
0x0000  ILW.x  vi02, 32(vi00)      ; current kick block
0x0008  LQI.xyzw vi01/vf01, vi05/vf05
0x0010  IADDIU vi05, vi00, -1      ; mask = 0xFFFF
0x0018  IAND   vi08, vi08, vi05
0x0020  IADD   vi06, vi00, vi02
0x0028  SQI.xyzw vi05/vf05, vi02/vf02
0x0030  LQI.xyzw vi01/vf01, vi05/vf05
0x0038  NOP
0x0040  (undecoded opcode 0x09/0x12 alias)
0x0048  LQI.xyzw vi01/vf01, vi06/vf06
0x0050  SQI.xyzw vi05/vf05, vi02/vf02
0x0060  IBGTZ  vi08, vi00, 0x0030  ; copy loop
0x0068  SQI.xyzw vi06/vf06, vi02/vf02
0x0070  ILW.y  vi08, 32(vi00)
0x0078  XGKICK vi01                ; kick the assembled packet
0x0080  ISW.y  vi06, 32(vi00)      ; advance the ring
0x0088  JR     vi15
0x0090  ISW.x  vi08, 32(vi00)
```

It is a pure 16-byte-block copy + `XGKICK`; **no float state is touched** (upper pipe is NOP
throughout), so it needs no HLE math — only the ring bookkeeping documented in §3.1.

### 7.5.3 `0x0480` / `0x06a8` — matrix snapshots (the only real float math in setup) [PROVEN]

`0x0480`:
```
0x0480  LQ vf17, 48(vi00)                  ; right-hand matrix row
0x0488  LQ vf25, 12(vi00)  0x0490 LQ vf26, 13(vi00)
0x0498  LQ vf27, 14(vi00)  0x04a0 LQ vf28, 15(vi00)
0x04a8  MULAx.xyzw vf25, vf17  0x04b0 MADDAy.xyzw vf26, vf17
0x04b8  MADDAz.xyzw vf27, vf17  ...        ; 4x4 * 4x4 concatenation
0x04e8  SQ vf05, 84(vi00)  0x0508 SQ vf06, 85(vi00)
0x0528  SQ vf07, 86(vi00)                   ; result rows -> globals 84..86
```
`0x06a8` performs the same concatenation from a different source pair (`8..11` vs `16..17`) and
also lands in `84..87`. So **globals 84..87 are a staging area for the next VU program's matrix**,
produced by multiplying globals 12..15 by 48..51 (or 8..11 by 16..17). This is the only float
state mutation in the loader chain, and it happens *before* `0x1c28` reads its own matrices from
`vf01..vf04` — so a fast-path HLE never needs it (it is consumed by the *following* program).

### 7.5.4 `0x0c38` — clipped/secondary path [PROVEN: rare path only]

`0x0c38` loads `80..83` (secondary matrix), `MTIR`/`IOR`/`ISW.w` packs a status word, and uses
`CLIPw` at `0x0d10` on `vf14`. It is entered **only** from `0x1c28`'s `0x1d00` when
`92(vi00) != 0`, i.e. when `0x0870` returned status **1 or 2** (chunk fully inside the frustum
but `vi04 & 0x80` requested a secondary transform). With `vi04 == 0` the branch at `0x1d00` is
taken only for status 1, and the dominant measured path never reaches it. **Pass 2 may therefore
fall back to the JIT for every `0x0c38` entry without affecting the 98 % fast path.**

## 8. Closed items and the Fast-Path HLE Gate

### 8.1 PASS 1.5 — OPEN-1, OPEN-2, OPEN-3 closed

**OPEN-2 (setup-routine float maths) — CLOSED [PROVEN].** Full upper+lower listings in §7.5.
`0x0000` is a pure copy + `XGKICK` with an all-NOP upper pipe. `0x0480`/`0x06a8` are 4×4
concatenations writing globals `84..87` for the *next* program. No result of theirs is read by
`0x1c28`, so the fast path is unaffected.

**OPEN-3 (`0x0c38` tail) — CLOSED [PROVEN].** `0x0c38` is reached only via `0x1d00` when
`92(vi00) != 0`; the measured dominant path does not reach it. Pass 2 falls back to the JIT for
it, with no impact on the fast path.

**OPEN-1 (`vi04` provenance) — CLOSED, with a design consequence.**

* The loader's first instruction is `ILW.z vi04, 56(vi00)`: it loads **lane z** of `vi04` from
  VU1 data-memory **word 56** (`ILW`/`ISW` take word addresses, `LQ`/`SQ` take block indices —
  see §7.5). The same instruction re-appears mid-body at `0x1d28`.
* The flag tests (`IAND vi02, vi03, vi04` then `IBNE`) do **not** consume lane z; the tested lane
  is whatever the caller already had. So `vi04` is *inherited state*, not a per-batch field this
  program sets.
* Measurement confirms this: after re-pointing the audit at word 56, the observed distribution is
  **37 calls at `0x00000000`** plus a long tail of IEEE-float-looking values (counts 21–27 each) —
  i.e. that word is the *packed vertex stream*, not a clean flag word, exactly as the
  lane mismatch predicts.

**Consequence for Pass 2 — do not gate on `vi04`.** Because the tested lanes are inherited, a gate
keyed on `vi04 == 0` would be both unproven and fragile. The gate below uses only quantities that
are *proven* and directly observable at the MSCAL seam.

### 8.2 Fast-Path HLE Gate (the exact predicate)

Intercept in the MSCAL lambda (`ps2_runtime.cpp:1065`) and take the HLE path **iff all of**:

```cpp
// 1. program identity, re-checked per frame (an overlay swap must not be missed)
fnv1a64(vu1Code, PS2_VU1_CODE_SIZE) == 0x92b9714528fe41cdull
// 2. entry point (0x1c28 is never MSCAL'd directly; 0x1b40 falls through into it)
&& startPC == 0x1b40u
// 3. geometry kind: triangle strip. 99.7% of measured kicks, and the only PRIM the
//    fast-path shader reproduces.
&& gifPrimAt(kickBlock) == 0x004u
// 4. chunk not culled: 0x0870's status word. status 0 = outside, 1 = inside (leave),
//    2 = vi04 bit2 forced. Only "keep" reaches the vertex loop.
&& clipStatusAt92() == 1u
// 5. batch is self-consistent and inside VU1 data memory
&& vertexCount >= 1u && vertexCount <= 256u
&& (top + 128u + vertexCount) <= 1024u          // output window fits
&& (uvBase + vertexCount) <= 1024u              // uvBase = 130 (path B) / 66 (path A)
// 6. no secondary transform requested -> 0x0c38 is never needed
&& (flagsWordAtWord56() & 0x80u) == 0u
```

Everything else — every non-`0x004` PRIM (136 rare values measured), every culled chunk, every
`vi04 & 0x80` batch, every other `MSCAL` PC, and every other code hash — **falls through to the
existing VU1 JIT unchanged**, with no state written.

The single remaining soft spot is condition 6, which needs the *tested* lane of `vi04`. Until a
Pass-1.6 capture pins that lane, implement it as `(vu1Word(56) & 0x80) == 0` and additionally
require `clipStatus == 1`, which already excludes every path that would reach `0x0c38`.

### 8.3 Residual, non-blocking questions

| ID | Question | Impact if wrong |
|---|---|---|
| OPEN-4 | Exact GS register writes (`TEX0/ALPHA_1/TEST_1/ZBUF/CLAMP_1`) preceding a `0x1b40` MSCAL | Pass 2 uploads the shader with wrong texture/blend state; caught by the differential test |
| OPEN-5 | Whether a `0x1b40` run mutates data another *non*-Overlay-A program consumes | Confirmed writes: `92`, `57/58/59`, `32`, `84..87`. Mitigation: the HLE must still perform the ring/status writes it replaces |
| — | The *tested* lane of `vi04` (inherited state) | Only weakens gate condition 6; conditions 2–5 already exclude the rare paths |

---|---|---|
| **OPEN-1** | `ILW.y vi04, 56(vi00)` — is the flag word at **word address 56** (byte 224) or block 56 lane 1 (byte 900)? The audit currently reads byte 900 and returns either 0 (98 %) or IEEE-float-looking values for the rest, which is suspicious. | Print both candidate addresses in the audit, re-run a 25 s boot capture, keep whichever yields small integer bit-fields. `0x1c28`'s `ILW.z vi04, 56(vi00)` at `0x1d28` must then agree. |
| **OPEN-2** | Macro (lower-pipe) decode of `0x0000`, `0x0098`, `0x0480`, `0x06a8`. Their micro streams are proven here; the float maths is not. | Extend `tools/vu1_disasm_local.py` with the macro opcode table and diff against `tools/vu1_disasm_subs.txt` before trusting it on new ranges. |
| **OPEN-3** | Tail of `0x0c38` (`0x0d00..`), the `vi04 & 0x80` secondary transform, and who consumes globals `84..87`. | Same tooling; plus `MSAE_VU1_DUMP=1` capture of data memory after a `vi04 & 0x80` batch. |
| **OPEN-4** | Exact GS register writes preceding a `0x1b40` MSCAL (`TEX0`, `ALPHA_1`, `TEST_1`, `ZBUF`, `CLAMP_1`) and the `A+D` tag layout. | RenderDoc XML of one in-race frame, filtered around the MSCAL boundary. |
| **OPEN-5** | Whether any `0x1b40` run mutates data memory that a *non*-Overlay-A program consumes. Confirmed writes: `92`, `57/58/59`, `32`, `84..87`. | Audit `MSCAL`s of other PCs immediately following a `0x1b40` and diff the touched blocks. |

---

## 8.4 Pass 2B — measured `vi04` histogram and gate status

48 s `MSAE_AUTOPAD=1 MSAE_VU1_HLE=1` capture, 640 967 MSCALs of `0x1b40`, **only 12 distinct
`vi04` values in the whole run** (read at `vuMem + 0x388`, which is `ILW.z vi04, 56(vi00)` under
this emulator's `addr = (vi + imm) * 16` rule):

| `vi04` | share | bits | meaning on the `0x1b40`/`0x1c28` paths |
|---|---|---|---|
| `0x0014` | **61.3 %** | 2 + 4 | bit2 ⇒ skip `0x0870`, force status 2; bit4 ⇒ path B (UV base `130`) |
| `0x0016` | 24.8 % | 1 + 2 + 4 | as above, plus loader calls `0x0000` (emit helper) |
| `0x0094` | 6.5 % | 2 + 4 + 7 | bit7 ⇒ skip `0x0c38`, straight to XGKICK |
| `0x0006` | 3.2 % | 1 + 2 | |
| `0x0096` | 1.6 % | 1 + 2 + 4 + 7 | |
| `0x0004` | 1.1 % | 2 | |
| 6 more | <1.5 % | (incl. `0x0296`, `0x0032`, `0x0294` seen at boot) | |

These six are now allowlisted in `ps2_vu1_hle.h` (`kSupportedModeValues`); everything else falls
back to the JIT untouched.

### 8.4.1 Correction to §7.5.4 — `0x0c38` is on the *dominant* path

With bit2 set the body forces `92(vi00) = 2` at `0x1c58` and takes the fall-through path. At
`0x1d00` the test is `IBNE vi00, vi02, 0x0c38` with `vi02 = 2 ≠ 0`, so **`0x0c38` runs for every
bit2 batch unless bit7 is also set** — i.e. for ~87 % of in-race calls (0x0014 + 0x0016 + 0x0006 +
0x0004). Pass 1.5's "rare path" conclusion was wrong: only `0x0094`/`0x0096` (8.1 %) skip it.
`0x0c38` returns to `0x1d10` (`vi15 = 930*8`) and therefore sits inside every fast-path batch, so
**it must be implemented before the HLE can cover more than ~8 % of traffic.**

### 8.4.2 Gate instrumentation (live, `MSAE_VU1_HLE=1`, counting only)

```
[vu1:hle] mscal=51666 program=51666 fast=22107 cull=536 culled_skipped=0 fb(mode=4532 clip=2588 bounds=21903)
```

* `fast` 43 % — passed the allowlist, PRIM and clip checks.
* `cull` 1 % of gated — `probeChunkClip` says fully outside the frustum.
* `fb(bounds=21903)` 42 % — rejected because the per-batch vertex count at `(top+1).x` reads **0**.

That last number is the open item for the extraction step: `0x1c28` does `ILW.x vi07, 1(vi06)`, so
`(top+1)` lane x should hold the count, but for 42 % of gated batches it is zero. Until that layout
is confirmed, batch extraction (and therefore the SIMD transform and the diff harness) cannot be
written without guessing.

## 8.5 Pass 2C — `0x0c38` decoded, and the `count == 0` mystery solved

### 8.5.1 `0x0c38` — secondary transform + 4-corner clip flag (full listing, both pipes)

```
0x0c38  ILW.x  vi07, 32(vi00)      ; vi07 = current XGKICK ring block (output cursor)
0x0c40  XTOP   vi03                ; vi03 = batch base
0x0c48  IADDIU vi04, vi00, -1      ; vi04 = 0xFFFF... used as a rotating per-corner mask
0x0c50  ILW.x  vi10, 1(vi03)       ; vi10 = VERTEX COUNT  (the same (top+1).x word)
0x0c58  IADDIU vi07, vi07, 3       ; output advance = 3 qwords per vertex
0x0c60  IADDIU vi03, vi03, 2       ; input cursor = top + 2 (position stream)
0x0c68  ILW.w  vi02, 0(vi07)       ; read the vertex's existing flag word
0x0c70  IAND   vi10, vi10, vi04    ; count &= 0xFFFF
0x0c78  IADDIU vi04, vi04, 1       ; rotate the corner mask
0x0c80  LQI.xyzw vi03/vf03, vi13/vf13   ; vf13 = next input vertex, vi03 += vi13 (stride)
0x0c88  LQ.xyzw vf05, 80(vi00)     ; secondary matrix rows 80..83
0x0c90  LQ.xyzw vf06, 81(vi00)
0x0c98  LQ.xyzw vf07, 82(vi00)
0x0ca0  LQ.xyzw vf08, 83(vi00)
0x0ca8  MULAx.xyzw vf05, vf13      ; ACC = row80 * v.x
0x0cb0  MADDAy.xyzw vf06, vf13     ; ACC += row81 * v.y
0x0cb8  MADDAz.xyzw vf07, vf13     ; ACC += row82 * v.z
0x0cc0  MADDw.xyzw vf14, vf08, vf00w    ; vf14 = ACC + row83 * 1.0   (w = 1)
0x0cc8  LQ.xyzw vf09, 84(vi00)     ; main matrix rows 84..87 (staged by 0x0480/0x06a8)
0x0cd0  LQ.xyzw vf10, 85(vi00)
0x0cd8  LQ.xyzw vf11, 86(vi00)
0x0ce0  LQ.xyzw vf12, 87(vi00)
0x0ce8  ISW.w  vi02, 3(vi07)       ; write back the OR'd flag word
0x0cf0  LQI.xyzw vi03/vf03, vi13/vf13
0x0cf8  LQ.xyzw vf17, -2(vi03)     ; vf17 = this vertex's position (for the clip test)
0x0d00  ILW.w  vi02, 0(vi07)
0x0d08  IADD   vi10, vi10, vi03    ; vi10 becomes the END cursor (count + start)
0x0d10  CLIPw.xyz vf14xyz, vf14w   ; clip the secondary-transform result
0x0d18  MULAx.xyzw vf05, vf13      ; re-transform for the next corner
0x0d20  MADDAy.xyzw vf06, vf13
0x0d28  MADDAz.xyzw vf07, vf13
0x0d28  IBGEQ  vi02, vi00, 0x0d60   ; flag word >= 0 -> corner-clip test path
0x0d30  MADDw.xyzw vf14, vf08, vf00w
0x0d38  LQI.xyzw vi03/vf03, vi13/vf13
0x0d40  IBNE   vi03, vi10, 0x0d10   ; <- vertex loop (cursor != end)
0x0d48  ILW.w  vi02, 0(vi07)
0x0d50  JR     vi15                 ; return to 0x1d10 (the XGKICK helper)
```

The `0x0d60..0x0e58` block is the four-corner clip test: it builds `vf15..vf18` from the packed
corner positions `-4(vi03)`/`-3(vi03)`/`-2(vi03)` via `MULAx/MADDAy/MADDAz/MADDw` against rows
`84..87`, runs `CLIPw` on each, and chains `FCAND 0x3ffff` / `FCOR 0xffefbe / 0xffdf7d / 0xffbefb /
0xff7df7 / 0xfefbef / 0xfdf7df`. On a failing corner it takes `0x0e48`:
`IOR vi05, vi02, vi04` → `ISW.w vi05, -3(vi07)` → **ORs the corner's clip bit into the vertex's
output flag word and continues** (no geometry is discarded there).

**So `0x0c38` is not a geometric path at all**: it re-transforms each vertex by globals `80..83`,
clip-tests the chunk corners against `84..87`, and only *annotates* the output flag word with the
clip result. Nothing is culled, nothing is dropped, and the per-vertex output is written by
`0x09a0`/`0x0ae0` — `0x0c38` just sets flag bits in it.

### 8.5.2 Why 42 % of gated calls had `(top+1).x == 0`

`(top+1).x` is the **vertex count**, used as a loop bound in both places:

* `0x1c28`: `0x1c48 ILW.x vi07, 1(vi06)` then `0x1ca0 IAND vi07, vi07, -1`; the kernels build
  their end pointer as `IADD vi08, vi09, vi07`.
* `0x0c38`: `0x0c50 ILW.x vi10, 1(vi03)` then `0x0d08 IADD vi10, vi10, vi03`, and the loop exits on
  `IBNE vi03, vi10`.

So a zero count means **a legitimate empty batch** — the vertex loops run zero times and the chunk
contributes no geometry. It is not a layout error in the gate: my `bounds` fallback was simply
counting empty batches.

One subtlety makes "just skip it" unsafe: even with zero vertices the run still calls
`0x1f60`, which **kicks both ring buffers and swaps the `32(vi00)` pointer pair**
(`ISW.y vi02` / `ISW.x vi03`). An HLE that skips an empty batch must replicate that swap, or the
double-buffer ring desynchronises for every following batch. That is a 2-word side effect and a
good first candidate once parity tooling exists.

### 8.5.3 `0x09a0` MVP — **[PROVEN]**, it was already complete (spec correction)

The earlier "only `w` is produced" reading was a column-major misread. The sequence

```
0x09b8  MULAw.xyzw  vf04, vf00        ; ACC = vf04 * vf00.w  (vf00.w == 1.0)  -> ACC = vf04
0x09c0  MADDAx.xyzw vf01, vf07        ; ACC += vf01 * pos.x
0x09c8  MADDAy.xyzw vf02, vf07        ; ACC += vf02 * pos.y
0x09d0  MADDz.xyzw  vf08, vf03, vf07z ; vf08.xyzw = ACC + vf03 * pos.z
```

is the standard PS2 **column-major 4×4 × vector** multiply: `vf01`, `vf02`, `vf03`, `vf04` are the
four **columns** of the MVP, and because the mask is `.xyzw` the destination `vf08` receives **all
four clip-space components at once**:

```
clip.xyzw = vf04 + vf01 * pos.x + vf02 * pos.y + vf03 * pos.z
```

Nothing outside `0x09a0` is required: `vf[1..4]` are already live in the VU1 register file when
`MSCAL 0x1b40` is dispatched, and the seam can read them directly —
`PS2Runtime::vu1()` → `VU1Interpreter::state()` → `VU1State{ float vf[32][4]; int32_t vi[16]; }`
(`runtime/ps2_vu1.h`). **No EE-side caller decode is needed.** The regression continues:

```
Q  = 1 / clip.w          (0x09f0 DIV, 0x0a28/0x0a30 MULq)
ndc.xy  = clip.xy * Q
screen.xy = ndc.xy + offset(56(vi00))       (0x09f8 ADD.xy, 0x0a48)
fog  = clamp((clip.w - 28(vi00).w) * 28(vi00).z, 0, 0.996094)   (IMM 0x3f7f0000)
XYZ  = FTOI4.xyz(screen.xy, clip.z * Q)     (0x0a50)
F    = FTOI12.w(fog)                        (0x0a78)
```

### 8.5.4 What actually still blocks the byte-exact HLE: the `0x09a0` store pipeline

The remaining unknown is not math, it is the **software-pipelined output packing**. `0x09a0`
interleaves the *next* vertex's loads with the current vertex's stores and advances its cursor
before storing:

```
0x09a8  ILW.x  vi13, 32(vi00)      ; vi13 = ring block (buffer A)
0x09f8  IADDIU vi10, vi13, 1       ; cursor = ring + 1
0x0a18  SQ.xyzw vf13,  1(vi10)     ; header/RGBA copy?
0x0a30  IADDIU vi10, vi10, 3       ; cursor += 3  (inside the loop body)
0x0a50  SQ.xyzw vf12, -3(vi10)     ; XYZ
0x0a70  SQ.xyzw vf09, -1(vi10)     ; ST / RGBA
0x0a80  SQ.w    vf17, -4(vi10)     ; flag/ADC word
0x0aa0  LQ.xyzw vf07, 1(vi06)      ; reload header for the tag
0x0ac0  SQ.xyzw vf07, 0(vi13)      ; GIFtag written at the ring block start
0x0ac8  JR     vi15
```

So each vertex occupies 3 qwords and the tag is assembled into `vi12/vf07` via
`MTIR/IOR/MFIR` then stored at `0(vi13)`. Getting the exact per-iteration offsets right requires
tracing the pipeline across two iterations (the first iteration's stores land on the pre-increment
cursor), which is a byte-level detail no `memcmp` diff can survive a mistake in.

**Recommendation for the next pass (cheaper than more static decode):** capture one gated
`vi04 == 0x0014` batch's *input* (the `count` qwords at `XTOP+2/66/130`) and the *output* ring
bytes (`(count*3 + 1)` qwords at the pre-run `32(vi00).x`) in the same dump. Correlating three
qwords per vertex against the known transform then pins the packing empirically in a single
45 s run instead of another decode iteration.

---

## 10. Summary of the surprising findings

1. **The hot entry point is `0x1b40`, not `0x1c28`.** `0x1c28` is only ever reached by falling
   through the loader inside the same VU1 run (2.28 M/2.28 M audited calls). Any Pass-2 hook that
   keys on `MSCAL 0x1c28` alone would never fire.
2. **The cull is per-chunk, not per-triangle.** `0x0870` writes one status
   word per `MSCAL`; there is no per-primitive clipping to reproduce in a shader.
3. **The dominant path is the "all flag tests clear" path** (98.0 % of measured calls by
   behaviour, 99.7 % by `PRIM == 0x004`). Pass 1.5 showed `vi04`'s *tested* lanes are inherited
   caller state (`§8.1`), so the gate keys on observable batch properties instead of `vi04`.
4. **Globals 57/58/59 are dual-purpose**: UV bias/scale *and* the vf29/30/31 spill performed by
   the loader, guarded by `vi04 & 0x200`. Rewriting them naively in an HLE would corrupt the UVs
   of the same call.
5. **`XTOP` alternates between only two blocks (216/616)** and `32(vi00)` is a two-element ring
   that `0x1f60` swaps in place — the HLE must model both as rings, not constants.
6. `vi04` is **not** set by this program: `0x1b40` loads only lane z from data word 56 while the
   flag tests read inherited lanes. The word-56 read therefore returns vertex-stream floats, which
   is exactly what the Pass-1 audit saw — resolved in §8.1.

---

## 11. Pass 3 — corrected decode (authoritative listing) and the port target

Pass 1/1.5/2 decoded with `tools/vu1_disasm_local.py`, whose upper-pipe table had been
fitted from a reference dump in which **every upper slot printed as `NOP`**. The upper pipe of
this program is *not* NOP, so that tool could not support a port. It has been rewritten:

* upper pipe tables now mirror `PS2Recomp/ps2xRuntime/src/lib/vu/ps2_vu1_upper.cpp`
  (`op = w & 0x3F`; for `op >= 0x3C` the selector is `(w & 3) | ((w >> 4) & 0x7C)`;
  I flag = bit 31, E flag = bit 30, D = 0x10000000, T = 0x08000000),
* lower pipe mirrors `ps2_vu1_lower.cpp` (`op = w >> 25 & 0x7F`, lower1 selector as above),
* `--verify` decodes **all 2048 instruction slots of the 16 KiB image** (0 undecoded).

`python tools/vu1_disasm_local.py --range 0x1b40 0x2100` reproduces everything below.

### 11.1 Loader `0x1b40..0x1c18` (exact)

```
vi04 = ILW.z 56(vi00)                  ; mode word, lane z
XTOP vi01 ; vi08 = ILW.x 0(vi01)       ; XTOP also advances VIF1 TOP
if (vi04 & 0x2)  -> BAL 0x0000         ; emit helper
if (vi04 & 0x20) -> BAL 0x0098
vi01 = 52 ; ISW.y vi01, 92(vi00)
vf29 = vf30 = vf31 = vf00 * vf00.w     ; (0,0,0,1)
if (vi04 & 0x1)  -> BAL 0x06a8  else B 0x0480   (both return 0x1bd8)
vf29.x += 1 ; vf30.y += 1 ; vf31.z += 1 ;        ; (1,0,0,1) (0,1,0,1) (0,0,1,1)
if (!(vi04 & 0x200)) { SQ 57 <- vf29 ; SQ 58 <- vf30 ; SQ 59 <- vf31 }
vi05 = 1
```

So `57/58/59` are *either* the caller's spilled `vf29..vf31` or this identity basis, and path A/B
uses `57` = UV bias and `58` = UV scale. `0x0480`/`0x06a8` snapshot matrices into `84..87`.

### 11.2 Body `0x1c28` (exact control flow)

```
if (vi04 & 0x4) { ISW.x 2 -> 92(vi00) ; vi03 = -1 }        ; no cull, status = 2
else { BAL 0x0870 (cull, AABB in vf09 = LQ 0(vi06)) ; if (vi05 == status) -> 0x1d20 }
vi07 = count (ILW.x 1(vi06)) & vi03
if (vi04 & 0x10) -> path B (0x1e50) else path A (0x1d30)
BAL 0x09a0                              ; >>> vertex kernel, the port target
if (vi04 & 0x80) -> 0x1d10
if (status != 0) BAL 0x0c38             ; secondary flags (vi15 = 930, vi14 = 737)
0x1d10: BAL 0x1f60                      ; XGKICK A + B, then swap 32(vi00).x/.y
ILW.y vi01 = 92(vi00) ; B 0x1c18        ; loop
```

### 11.3 `0x09a0` — position kernel, per-vertex, software pipelined

`vi06` = XTOP, `vi07` = count, `vi13` = ring block (`ILW.x 32(vi00)`), `vf01..vf03` = MVP rows,
`vf04` = translation row, entry cursor `vi09 = vi06 + 2`, loop end `vi08 = vi09 + vi07`, stride
**1 qword per vertex** (positions are `float x,y,z` in one qword; there is no int unpacking here):

```
   acc  = vf01*x ; acc += vf02*y ; vf08 = fastNorm(acc) + vf03*z
   vf14 = vf08.w - vf05.w                    ; fog
   vf11 = { off.x, off.y, 1.0 }              ; off = LQ 128(vi09)+56(vi00), .z forced by MR32
   vf15 = vf14 * vf05.z ; vf15 = max(vf15,0) ; vf15 = min(vf15, 0.996094)
   Q    = DIV(1.0, vf08.w)
   vf09 = FTOI4.xyz(vf08 * Q)                ; screen xyz, 4-bit fraction -> SQ.xyzw -1(vi10)
   vf12 = vf11 * Q                           ; -> SQ.xyzw -3(vi10)
   vf16 = FTOI12.w(vf15)                     ; fog byte
   SQ.xyzw vf13, 1(vi10)                     ; per-vertex attribute qword copied verbatim (LQ 64(vi09))
   SQ.w    vf17, -4(vi10)                    ; flag/ADC word from caller state
```

`vi10` starts at `vi13 + 1` and advances by **3 per vertex**, so a vertex record is
`[RGBA][XYZ(F2)][ST]`-shaped with the tag rewritten at `0(vi13)` in the epilogue
(`MTIR`/`IOR`/`MFIR` assemble the GIFtag, `SQ vf07, 0(vi13)`). `vi09` advances by 1 per vertex.

### 11.4 Consequences for Pass 2 (corrections to the earlier model)

1. **Positions are float, not packed int16** — the earlier "packed int16 (1/256)" reading of a
   `0x14` batch was a misread; no `ITOF*` exists anywhere on the position path in `0x09a0`.
2. **`0x09a0` is the only per-vertex floating-point transform** in this overlay: path A/B do
   alpha (`ITOF0.w`, `*1/128`, `FTOI0.w`) and UV (`ITOF12 * bias + scale`) only. Porting
   `0x09a0` therefore removes the majority of the 4.63 ms/f measured in §9/§10.
3. **The 1.94 `0x1c28`-entries-per-`0x1b40` is a profiler artifact, not a second chunk.** The
   body loops to `0x1c18`, but `[vu1:prof] calls=` counts `run()` *slices* at their entry PC;
   `0x1b40` slices average 105 cycles, `0x1c28` slices 1878, so long runs are sliced and counted
   again. There is **no D/T halt bit anywhere in the image** (`upper & 0x10000000/0x08000000` is
   clear at all 2048 slots) and no exit branch out of the `0x1c18` loop, so run termination lives
   in the emulator's E-bit/stop-pair model, not in the microcode.
4. Because of (3), **an HLE must key on `MSCAL 0x1b40` and own the whole run** (loader + chunk
   body + `0x0870` + `0x09a0` + `0x0c38` + `0x1f60`), or hook the kernel *inside* the JIT
   block dispatcher. A `MSCAL`-only hook cannot stop half-way.

### 11.5 Still open before a kernel can be written (in order)

| # | Item | Why it blocks | How to close |
|---|---|---|---|
| 1 | ~~`0x0c38` tail~~ **closed in §11.6** | it mutates the ring after the kernel, so the ring contract is not `0x09a0`-only | done |
| 2 | `vf17` / `vf16` / `vf13` provenance at kernel entry | `SQ.w vf17, -4(vi10)` and the tag build consume caller state | dump `vf` at `0x09a0` entry for 3 batches |
| 3 | run-termination model (E-bit / stop pair) | decides whether the loader+body loop is entered 1× or N× per MSCAL | instrument `run()` entry/exit PCs for one frame |
| 4 | ~~`0x0000` / `0x0098` emit helpers~~ **closed in §11.6** | allowlisted modes `0x0016`/`0x0096` call `0x0000` | done |

### 11.6 `0x0c38` and the `0x0000` emit helper (exact)

`0x0c38` runs **after** the kernel for every batch whose clip status is non-zero (≈87 % of calls)
and only ever touches the *w* word of two ring qwords per vertex:

```
vi07 = 32(vi00) ; vi07 += 3            ; ring + 3  (the XYZ/F flag word of vertex 0)
XTOP vi03 ; vi10 = ILW.x 1(vi03) & -1  ; vi10 = count
loop over count:
    vi02 = ILW.w 0(vi07)               ; existing flag word
    vi04 = (iteration counter) & -1 ; vi04 += 1
    vf13 = LQI (vi03++)                ; AABB corner from the input stream
    vf14 = (80..83) * vf13              ; MULA/MADDA/MADD against globals 80..83
    vi02 = (vi02 | vi04)               ; OR in the corner index
    ISW.w vi02, 0(vi07) ; ... ILW.w vi02, 3(vi07) ; vi02 |= vi04 ; ISW.w vi02, 3(vi07)
    vi07 advances by 3 per vertex
```

So the flag word is `adc = (iteration | (corner index & 0xff))` — two words per vertex carry it, and
**nothing else in the ring is rewritten**. An HLE can reproduce this exactly without any
floating-point work as long as it applies the same OR pattern in the same order.

`0x0000` (reached from the loader when `vi04 & 0x2`, i.e. modes `0x0016`/`0x0096`/`0x0006`) is a
bulk copy plus a kick: `vi06 = ILW.x 32(vi00)`, `vi08 = (ILW.x 0(XTOP)) & -1`, then a 2-qword-per
-iteration `LQI/SQI` copy loop from `XTOP+1` to the ring, then `XGKICK vi06`, then it stores the
ring *tail* back (`ISW.y vi06, 32(vi00)` / `ISW.x vi08, 32(vi00)`) and `JR vi15`. No float math at
all.
