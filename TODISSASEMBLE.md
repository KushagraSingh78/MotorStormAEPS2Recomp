# TODISSASEMBLE — High-ROI HLE & Native Replacement Roadmap (`SCES_555.73`)

This roadmap prioritizes VU1 microprograms and lifted EE functions in **MotorStorm: Arctic Edge (PAL, `SCES_555.73`)** for native C++ `PS2Runtime::replaceFunction` hooks and GPU vertex-shader High-Level Emulation (HLE), aiming to push dense 10-car pack performance from **`54.71–59.18 FPS` (`16.90–18.28 ms/f`)** toward **120+ FPS (`<= 8.33 ms/f`)** on desktop and achieve comfortable `60 FPS` headroom on **Android / ARM64** without an x64-only VU1 JIT.

---

## 1. Executive Summary

### Current Dense 10-Car Pack Frame-Time Budget (`2x 16:9`, `MSAE_TARGET_FPS=60`)
- **Unprofiled Dense Pack (`tools/tracy_opt_noprof_err.txt` / `tools/bfix_noprof_err.txt`):**
  - `54.71–59.18 FPS` (`16.90–18.28 ms/f`) across the 3 densest starting-pack windows, then **`59.99–61.21 FPS`** on open track.
- **Profiled Densest Window Breakdown (`tools/tracy_opt_prof_err.txt`, `win=26` at `51.58 FPS` / `19.39 ms/f` avg, and peak VU1 windows):**
  - **VU1 Microprogram Execution (`vu1`):** `8.38 ms/f` avg in `win=26` (peak VU1 windows hit `767.8–868.6 ms / 2s` = `~7.6–8.6 ms/f` at `~1.19–1.30 ns/cyc`, zero C++ fallbacks):
    - `pc=0x1c28` (+ `0x1b40` helper): **`67.5% – 84.4%`** of VU1 time (`524.4–688.0 ms / 2s`, ~`5.2–6.9 ms/f`)
    - `pc=0x2cb8`: **`8.2% – 18.9%`** (`67.3–162.5 ms / 2s`, ~`0.7–1.5 ms/f`)
    - `pc=0x2860` (+ `0x24c0` setup): **`4.8% – 11.7%`** combined (`36.9–98.1 ms / 2s`, ~`0.4–1.0 ms/f`)
  - **Lifted EE + Runtime / Scheduler Overhead:** **`~5.33 ms/f`** (EE sampler `tools/tracy_ee_after2_err.txt` over `44..60s`: `LiftedEE 31.02%`, `JIT/DynamicCode 30.15%`, `OS/ExternalDLL 20.48%`, `Runtime/Scheduler 6.45%`, `DMA/VIF1/Mem 2.34%`, `GS_Frontend 2.59%`).
  - **VIF1 Unpack & Command Decode (`vif1 - vu1`):** `1.87 ms/f`
  - **Async Raw-GIF Enqueue (`gif`):** `1.53 ms/f` (`path3=0.15 ms/f`)
  - **DMAC / Scratchpad Chain Transfers (`dma`):** `1.19 ms/f`
  - **VU0 Macro/Micro Execution (`vu0`):** `1.13 ms/f`
  - **GS Upload + Present (`gs_up + pres`):** `0.87 ms/f`
  - **IOP + SPU2 Mixing (`iop`):** `0.46 ms/f`

### Realistic Recovery Potential
| Phase | Targets Replaced | Est. Frame Time Recovered | Key Architectural Benefit |
| :--- | :--- | :--- | :--- |
| **Tier 1** | VU1 Shader HLE (`0x1c28`/`0x1b40`, `0x2cb8`/`0x2860`/`0x24c0`), `qsort` (`0x00299E38` + `0x0023E0A8`), Scratchpad Skinning/DMA (`0x002865A8`/`0x00288C38`) | **`~8.5 – 11.0 ms/f`** | Eliminates VU1 JIT execution, most of `vif1-vu1` scalar unpack & `PATH1` GIF ring serialization, plus `fromSPR`/`toSPR` vehicle skinning DMA; removes x64 VU1 JIT dependency for ARM64/Android. |
| **Tier 2** | Top Sampled EE Math, Spatial Lookup & VIF1/DMA Builders (`0x00264B30`, `0x0026C480`, `0x00253448`, `0x00282168`/`0x00281830`, `0x00289E88`/`0x00289FF0`, `0x00202E08`) | **`~1.8 – 2.6 ms/f`** | Replaces scalarized VU0 macro loops (`2,455` + `866` ops), uncached `0xF000xxxx` ring copies, and packet construction with native SIMD (`SSE2`/`NEON`) + `memcpy`. |
| **Projected Total** | Tier 1 + Tier 2 Complete | **`~10.3 – 13.6 ms/f` saved** | Dense-pack frame time drops from **`~17.0–19.4 ms/f`** to **`~5.5–8.0 ms/f` (`125–180+ FPS` desktop)**, putting **Android/ARM64** well inside a `16.67 ms/f` (`60 FPS`) budget. |

---

## 2. Tiered Priority Table

| Rank | Address / Name | Type (EE / VU1) | Est. Frame-Time Impact | Replacement Strategy (C++ Hook / GLSL Shader) | Difficulty |
| :---: | :--- | :---: | :--- | :--- | :---: |
| **1** | `0x1c28` (+ `0x1b40` header loader) — World, Terrain, Static Props, UI, Particles | `VU1` | **`~5.2–6.9 ms/f`** (`67.5–84.4%` VU1) + `~1.0 ms/f` VIF1/GIF | GLSL Vertex Shader HLE (intercept `MSCAL` in `ps2_vif1_interpreter.cpp`, bind VU1 `vuMem` data chunk to SSBO/VBO) | Medium-High |
| **2** | `0x2cb8` & `0x2860` (+ `0x24c0` setup) — Vehicle Chassis, EnvMap, Wheels, Riders | `VU1` | **`~1.5–2.5 ms/f`** (`16–30%` VU1) + `~0.5 ms/f` VIF1/GIF | GLSL Vertex Shader HLE (unified vehicle transform + fog/lit/envmap vertex shader for `0x2860` 1-pass & `0x2cb8` 2-pass) | Medium-High |
| **3** | `0x00299E38` (`qsort`) + `0x0023E0A8` (render-bucket comparator) | `EE` | **`~0.4–0.8 ms/f`** (`1.08–1.20%` sampled + indirect `dispatchGuestBranch`) | Native C++ `std::sort` hook via `replaceFunction` with direct C++ comparator fast path for `a3 == 0x0023E0A8` | **Low** |
| **4** | `0x002865A8` & `0x00288C38` (siblings `0x00286120`, `0x00288830`) — Vehicle Scratchpad Skinning & DMA | `EE` | **`~1.0–1.8 ms/f`** (eliminates `vu0` `1.13 ms/f` + `dma` `1.19 ms/f` shares) | Native C++ SIMD (`SSE2`/`NEON`) hook replacing Scratchpad `fromSPR`/`toSPR`/`VIF0` roundtrip (or GPU skinning) | Medium |
| **5** | `0x00264B30` (`sub_00264B30_0x264b30.cpp`) — Heavy VU0 Matrix/Mesh Transform | `EE` | **`~0.35–0.55 ms/f`** (`1.70–2.03%` total EE CPU, 2,455 VU0 ops) | Native C++ SIMD (`SSE2`/`NEON`) 4x4 matrix/vector transform hook via `replaceFunction` | Medium-High |
| **6** | `0x0026C480` (`sub_0026C480_0x26c480.cpp`) — Spatial Grid / Track Cell Lookup | `EE` | **`~0.22–0.35 ms/f`** (`1.15–1.21%` total EE CPU, 238 MIPS insns) | Native C++ hook via `replaceFunction` | Low-Medium |
| **7** | `0x00253448` (`sub_00253448_0x253448.cpp`) — Leaf VU0/FPU Frustum/Matrix Helper | `EE` | **`~0.18–0.30 ms/f`** (`0.89–0.95%` total EE CPU, 225 MIPS insns, 0 callees) | Native C++ SIMD (`SSE2`/`NEON`) hook via `replaceFunction` | **Low** |
| **8** | `0x00282168` & `0x00281830` — VIF1/GIFtag & Material State Packet Builders | `EE` | **`~0.20–0.35 ms/f`** (`1.09%` combined sampled, 94 + 280 MIPS insns) | Native C++ SIMD/qword packet writer via `replaceFunction` | Low-Medium |
| **9** | `0x00289E88` & `0x00289FF0` — Render-Batch Dispatch & `0xF000xxxx` DMA Ring Copy | `EE` | **`~0.18–0.30 ms/f`** (`0.97%` combined sampled, 89 + 166 MIPS insns) | Native C++ `memcpy`/fast ring writer via `replaceFunction` | Low-Medium |
| **10** | `0x00202E08` (`sub_00202E08_0x202e08.cpp`) — Leaf VU0 Vector/AABB/Culling Kernel | `EE` | **`~0.10–0.18 ms/f`** (`0.39%` sampled, 866 VU0 ops, 0 callees) | Native C++ SIMD (`SSE2`/`NEON`) hook via `replaceFunction` | Low-Medium |
| **11** | `0x002719E8` (1,895 VU0 ops) & `0x0027C4D8` (1,388 VU0 ops) | `EE` | `~0.10–0.25 ms/f` (Tier 3) | Native C++ SIMD physics/collision kernels | High |
| **12** | `0x0017AA88` (621 VU0 ops, 135 FPU ops) & `0x00175470` (245 VU0 ops) | `EE` | `~0.08–0.15 ms/f` (Tier 3) | Native C++ SIMD world/particle/effect loops (uses Scratchpad) | Medium |
| **13** | `0x00288088` (41 Scratchpad refs, 477 MIPS insns) | `EE` | `~0.05–0.10 ms/f` (Tier 3) | Native C++ Scratchpad DMA chain initializer (obsolete once #4 is replaced) | Low-Medium |
| **14** | `0x00250030` (`0.59%`, 12 insns) & `0x00238E30` (`0.51%`, 610 insns) | `EE` | `~0.10–0.20 ms/f` (Tier 3) | Native C++ render-list traversal wrapper | Low-Medium |

---

## 3. Detailed DeepSeek-Ready Cards (Tier 1 & Tier 2)

---

### Card 1 (Rank 1 — Tier 1): VU1 Microprogram `0x1c28` (+ `0x1b40` Loader)
- **Address & Lifted File:**
  - `vu1_pc = 0x1c28` (code body `0x1c28..0x2080`, calls helpers at `0x0870`, `0x09a0`, `0x0c38`, `0x1f60`) and `vu1_pc = 0x1b40` (shares Overlay A `0x0000..0x1fb0`, dumped in `tools/vu1_code_1c28.bin`, disassembled in `tools/vu1_disasm.txt` and `tools/vu1_disasm_subs.txt`).
  - Lifted runtime dispatch: `PS2Recomp/ps2xRuntime/src/lib/vu/ps2_vu1_jit.cpp` (`tryRunVu1Jit`) and `ps2_vif1_interpreter.cpp` (`MSCAL`/`MSCNT`).
- **Role / Suspected Purpose:**
  - World terrain chunks, trackside static geometry, billboards, UI/Festival cards, and particles.
  - `0x1b40` initializes double-buffer/global transform state (`LQ`/`SQ` globals `55, 57, 58, 59`) and calls subroutine chains (`0x0000`, `0x0098`, `0x06a8`, `0x0480`).
  - `0x1c28` reads `XTOP vi06` (double-buffered GIF/mesh chunk), tests `vi04` mode flags (`& 4`, `& 16`, `& 128`):
    - Calls `0x0870` (bounding-box / frustum check: loads 4x4 matrix from VU data `88..91`, clip planes `22..27`, executes 4x `CLIPw.xyz` + `FCAND 0xaa9000` / `FCOR 0xfffaa9`, writes clip status to `92(vi00)`).
    - Scales fixed-point UVs (`ITOF12` + `MULA/MADD` against `57(vi00)`/`58(vi00)`) and alpha (`MULi.w` by `0.0078125 = 1/128`).
    - Calls `0x09a0` (position-only or `0x0ae0` color+pos path: 4x4 MVP transform using `vf01..vf04`, `DIV` perspective divide, depth-fog factor `SUBw/MULz/MAXx/MINIi -> FTOI12`, `FTOI4.xyz`, packs GIF XYZF2/RGBAQ/ST output buffer) and `0x1f60` (`XGKICK` double-buffered base in `32(vi00)`).
- **Why It's Slow When Lifted:**
  - Invoked `~94k–122k` times/sec (`~188k–245k` calls per 2s) in dense 10-car pack windows, executing `~177M–230M` VU1 cycles/sec at `1.47–1.49 ns/cyc` (`524.4–688.0 ms / 2s`), plus `~1.0 ms/f` of `VIF1 UNPACK` scalar conversion and `PATH1` raw-GIF ring building, only to produce triangle strips that OpenGL re-uploads to a VBO (`vtxRing`).
- **Callers / Callees & Known Context:**
  - **ELF Section:** `.DVP.overlay..0x0.3951304851.*` / `.DVP.overlay..0x0.1545668771.*` (uploaded via `VIF1 MPG`).
  - **VU1 Data Memory Globals:** Matrix/viewport constants at `0(vi00)..92(vi00)` (`22..28` = frustum/fog, `32(vi00)` = double-buffer XGKICK bases, `55..59` = alpha/UV bias, `80..91` = secondary matrix/AABB). Per-batch input at `XTOP (vi06)`: `[vi06+0]` vertex/AABB header, `[vi06+1]` flags/GIFtag count, `[vi06+2..]` packed positions, `[vi06+66..]` RGBA colors, `[vi06+130..]` UVs.
  - **Side Effects:** `0x0870` updates clip flags (`92(vi00)`); `0x1f60` kicks GS packet via `XGKICK`. No EE RAM writes.
- **Recommended Replacement Strategy:**
  - **GPU Vertex Shader HLE (Best for 120+ FPS & Android/ARM64):** Intercept `MSCAL 0x1c28` (identifying program via 64-bit hash of VU1 code mem) inside `PS2Memory::processVIF1Data` / `ps2_vif1_interpreter.cpp`. Upload raw VU1 data memory chunk (`vuMem[xtop..]`) + matrix uniforms (`vf01..vf04`, fog `28(vi00)`, `vu0_consts`) straight to an OpenGL 3.3 / GLES 3.0 VBO/SSBO, skip VU1 JIT + XGKICK + GS CPU vertex expansion, and evaluate the MVP transform, perspective divide, `FTOI4` quantization, UV bias, and vertex fog directly in GLSL.
  - **Differential Testing:** Add an `MSAE_VU1_HLE=1` toggle; capture RenderDoc XML and frame screenshots against `MSAE_GS_BACKEND=cpu` and existing VU1 JIT (`MSAE_VU1_HLE=0`) on sunny ridge & Festival UI, asserting identical draw counts, FBO textures, and pixel diffs `< 1` LSB.
- **Extraction Command:**
  ```powershell
  Get-Content tools\vu1_disasm.txt | Select-String -Pattern "=== 0x1c28" -Context 0,115
  Get-Content tools\vu1_disasm_subs.txt
  # Or capture fresh VU1 data memory for 0x1c28 with:
  $env:MSAE_VU1_DUMP='1'; $env:MSAE_AUTOPAD='1'; $p = Start-Process .\msae_recomp\build\Release\msae_recomp.exe .\game_data\SCES_555.73 -PassThru; Start-Sleep 55; $p.Kill()
  ```

---

### Card 2 (Rank 2 — Tier 1): VU1 Microprograms `0x2cb8`, `0x2860` (+ `0x24c0` Setup)
- **Address & Lifted File:**
  - `vu1_pc = 0x2cb8`, `vu1_pc = 0x2860`, and `vu1_pc = 0x24c0` (Overlay B `0x0000..0x3488`, dumped in `tools/vu1_code_2860.bin` and paired with `tools/vu1_data_2860.bin`).
  - Executed via `tryRunVu1Jit` (`PS2Recomp/ps2xRuntime/src/lib/vu/ps2_vu1_jit.cpp`).
- **Role / Suspected Purpose:**
  - **Vehicle shader suite** rendering all 10 vehicle chassis (body paint, chrome/glass environment mapping, roll cages, damage deformation), wheels/tires, and ATV/bike riders:
    - `0x24c0` runs once per vehicle/part setup (`xtop=3`, `ebits=1`): populates shared VU1 data slots `66..68`, `74..76` (lighting/env-map matrices/material constants) and `97..98` (XGKICK buffer pointers) before branching into `0x06a8`/`0x0820`/`0x0798`.
    - `0x2860` renders single-pass vehicle geometry (`xtop=3`, `ebits=2`): calls `0x26b8` / `0x1208` / `0x1368` / `0x3120` using data globals `61, 65, 72, 73` and outputs transformed/lit strips to `97, 98`.
    - `0x2cb8` renders multi-pass/environment-mapped or specular vehicle batches (`xtop=1`, consumes `66, 67, 72, 73` populated by `0x24c0`/`0x2860`), executing heavy inner-loop directional/specular lighting dot products + spherical/planar UV generation.
- **Why It's Slow When Lifted:**
  - Accounts for `~16%–30%` of total VU1 time (`148.4 ms` in `0x2cb8` + `83.0 ms` in `0x2860` + `8.9 ms` in `0x24c0` per 2s window in `tools/opt2_passC_prof_err.txt`), peaking whenever multiple buggies/trucks/bikes cluster on screen at race start (`50+` cars/wheels/parts * multiple materials/frame), plus heavy `V4-16` / `V3-32` `VIF1 UNPACK` feeding `0x2860`/`0x2cb8`.
- **Callers / Callees & Known Context:**
  - **ELF Sections:** Multi-part `.DVP.overlay..0x0.1545668771.*` / `.DVP.overlay..0x0.2920318115.*` / `.DVP.overlay..0x0.1887814499.*`.
  - **Upstream EE DMA Feeders:** `sub_002865A8` and `sub_00288C38` (Card 4) write skinned car vertex positions (`op=0x6d`) and normals (`op=0x6e`) into EE/Scratchpad chain buffers unpacked into VU1 `XTOP` before `MSCAL 0x24c0`/`0x2860`/`0x2cb8`.
  - **VU1 Data Slots:** Globals `61, 65` (matrices/material setup), `66..68, 72..76` (lighting/envmap vectors written by `0x24c0`), `97..98` (output XGKICK pointers). Note earlier Bug 1B proved `vf00` integrity is critical here: invalid coords trigger `cull[scissor]`.
- **Recommended Replacement Strategy:**
  - **GPU Vertex Shader HLE (GLSL):** Decode `tools/vu1_code_2860.bin` ranges `0x24c0..0x3488` and shared subroutines (`0x1208`, `0x1368`, `0x26b8`, `0x3120`, `0x2270`). Map `0x24c0` to uniform extraction (storing matrices/light vectors from VU1 DataMem into a per-batch HLE state struct) and replace `0x2860` + `0x2cb8` with an instanced/batched GLSL vertex shader computing MVP transform, normal transformation, directional/ambient lighting, and env-map UV generation on the GPU.
  - **Differential Testing:** Compare vehicle chassis silhouettes, wheel alignment, reflections, and damage deformation at `t=52s` and `t=72s` against `MSAE_GS_BACKEND=cpu` and `MSAE_VU1_HLE=0`; verify `kept` vs `cull[scissor]` counts match.
- **Extraction Command:**
  ```powershell
  @'
  # Disassemble or hex-inspect 0x24c0..0x3488 from tools/vu1_code_2860.bin alongside vu1_data_2860.bin
  python -c "
  import struct
  d = open('tools/vu1_code_2860.bin','rb').read()
  for pc in range(0x24c0, 0x2a00, 8):
      lo, hi = struct.unpack_from('<II', d, pc)
      print(f'0x{pc:04x}: hi=0x{hi:08x} lo=0x{lo:08x}')
  "
  '@
  ```

---

### Card 3 (Rank 3 — Tier 1): `sub_00299E38` (`qsort`) + `sub_0023E0A8` (Render-Bucket Comparator)
- **Address & Lifted File:**
  - `0x00299E38` -> `msae_recomp/src/recompiled/sub_00299E38_0x299e38.cpp` (`752` MIPS insns, `12` direct `JAL` callers, `25` indirect `jalr $s7` calls)
  - `0x0023E0A8` -> `msae_recomp/src/recompiled/sub_0023E0A8_0x23e0a8.cpp` (`11` MIPS insns, pure comparator callback)
- **Role / Suspected Purpose:**
  - `sub_00299E38` is the game's C library `qsort(void* base, size_t nmemb, size_t size, int (*compar)(const void*, const void*))`.
  - `sub_0023E0A8` is its primary in-race comparator callback: loads `a = *(uint32_t*)(*(*(uint32_t*)a0 + 0x40) + 0x1C)` and `b = *(uint32_t*)(*(*(uint32_t*)a1 + 0x40) + 0x1C)` and returns `(a < b) ? -1 : (b < a) ? 1 : 0` (draw-call / depth / shader-bucket sort key).
- **Why It's Slow When Lifted:**
  - Every element swap inside `0x00299E38` runs lifted byte/qword copy loops (`176 daddu`, `38 sd`, `38 lw`, `35 ld`), and every comparison performs an indirect `jalr $s7` -> `PS2Runtime::dispatchGuestBranch` -> `dispatchGuestBranch` back-and-forth into `sub_0023E0A8` (which itself is only 11 MIPS instructions, yet consumes **`0.38–0.41%`** of all EE samples on top of **`0.69–0.79%`** in `sub_00299E38` plus **`~0.5%+`** inside `dispatchGuestBranch`!).
- **Callers / Callees & Known Context:**
  - **Callers (`12` JALs in ELF):** `0x1a3eb4`, `0x1a3ed0`, `0x1fc504`, `0x207cc0`, `0x2123c4`, `0x21240c`, `0x23cec4`, `0x23e6f8`, etc.
  - **Signature:** `$a0 = base`, `$a1 = nmemb`, `$a2 = elemSize`, `$a3 = comparGuestPc`.
  - **Comparator `0x0023E0A8` Dereference Chain:** `elem` (4-byte guest ptr) -> `*(uint32_t*)(ptr)` -> `+0x40` -> `+0x1C` (`uint32_t` sort key).
  - **Side Effects:** Sorts `[base, base + nmemb * elemSize)` in-place in guest RDRAM. Wait: check stability expectations (some renderers rely on `std::stable_sort` vs `std::sort` when keys tie, or exact tie-breaking).
- **Recommended Replacement Strategy:**
  - **Native C++ Hook (`PS2Runtime::replaceFunction(0x00299E38, ...)`):** Dispatch on `elemSize` (`4`, `8`, `12`, `16`, generic fallback) using native `std::sort` / `std::stable_sort` over host pointer `rdram + guestPtr`:
    - When `comparGuestPc == 0x0023E0A8u && elemSize == 4u`: inline the `rdram` key lookup in C++ with **zero guest re-entry**.
    - For other comparator PCs: call `runtime->dispatchGuestBranch(...)` inside a C++ lambda (or special-case additional hot comparators as discovered).
  - **Differential Testing:** Log input array + comparator PC for 1 frame, run both guest `sub_00299E38` and host `std::sort` on a scratch copy, and assert identical output keys (and verify zero Z-fighting/sorting glitches in-race).
- **Extraction Command:**
  ```powershell
  python tools\mips_dump.py game_data\SCES_555.73 0x0023E0A8 0x40; Get-Content msae_recomp\src\recompiled\sub_0023E0A8_0x23e0a8.cpp; python tools\mips_dump.py game_data\SCES_555.73 0x00299E38 0x300
  ```

---

### Card 4 (Rank 4 — Tier 1): `sub_002865A8` & `sub_00288C38` (+ `0x00286120`, `0x00288830`) — Scratchpad Vehicle Skinning & DMA
- **Address & Lifted File:**
  - `0x002865A8` -> `msae_recomp/src/recompiled/sub_002865A8_0x2865a8.cpp` (`541` MIPS insns, `66` VU0 ops, `11` DMA reg refs)
  - `0x00288C38` -> `msae_recomp/src/recompiled/sub_00288C38_0x288c38.cpp` (`409` MIPS insns, `16` DMA reg refs)
  - Sibling variants: `0x00286120` (`283` insns, `20` DMA refs) & `0x00288830` (`277` insns, `20` DMA refs)
- **Role / Suspected Purpose:**
  - Double-buffered Scratchpad (`0x70000000`) + `VIF0` (`0x10008000`) + `toSPR`/`fromSPR` (`0x1000D400`/`0x1000D000`) **vehicle mesh skinning / chassis deformation** pipeline (proven in `handoff.md` Step 2 when missing `fromSPR` Chain Mode left car positions `op=0x6d` and normals `op=0x6e` zeroed).
  - Feeds bone/damage transforms and source vertex chunks into Scratchpad/VU0, runs `VIF0` VU0 micro-routines, and kicks `fromSPR` DMAC chains (`CHCR=0x104`, chain mode) to scatter skinned positions and normals back into EE RAM buffers for VU1 (`0x2860`/`0x2cb8`).
- **Why It's Slow When Lifted:**
  - Combines the two most expensive non-VU1 costs in the dense-pack budget: **`vu0` (`1.13 ms/f`)** + **`dma` (`1.19 ms/f`)** plus lifted EE orchestration and Scratchpad `0x1000D0xx`/`D4xx` register polling loops per vehicle batch. On ARM64/Android, replacing this with NEON C++ removes both the VU0 micro-emulator overhead and per-batch DMAC chain emulation.
- **Callers / Callees & Known Context:**
  - **Callers:** `0x002865A8` <- `0x28655c`, `0x286594`; `0x00288C38` <- `0x288818`; `0x00286120` <- `0x2860d8`; `0x00288830` <- `0x2887f0`.
  - **Callees:** `3` indirect `jalr` dispatches per function (buffer alloc / VIF0 tag hooks).
  - **Hardware / Memory:** Reads/writes DMAC `0x1000D000/D010/D020/D080` (`fromSPR`), `0x1000D400/D410/D420/D480` (`toSPR`), `0x10008000` (`VIF0`), plus `0x2C00` VIF constants; uses `$a0` as mesh/skinning job descriptor (`0x3C($a0)` / `0x78($a0)` / `0x80($a0)`).
- **Recommended Replacement Strategy:**
  - **Native C++ SIMD (`SSE2`/`NEON`) Hook:** Disassemble `sub_002865A8`, `sub_00288C38`, and the small VU0 micro-routine uploaded to `VIF0` (`0x2c00`/VU0 mem). Implement the 2-buffer ping-pong vertex transform/skinning directly in C++ from input EE mesh pointers to destination `op=0x6d`/`0x6e` vertex buffers via `replaceFunction`, bypassing `toSPR`, `VIF0`, `VU0`, and `fromSPR` completely.
  - **Differential Testing:** Snapshot destination vertex buffers produced by original guest `0x002865A8`/`0x00288C38` on 10 calls; run the C++ SSE2 replacement on identical inputs and verify float tolerance `<= 1e-4` (exact for `FTOI`-quantized packed outputs).
- **Extraction Command:**
  ```powershell
  python tools\mips_dump.py game_data\SCES_555.73 0x002865A8 0x880; Get-Content msae_recomp\src\recompiled\sub_002865A8_0x2865a8.cpp | Select-Object -First 220
  python tools\mips_dump.py game_data\SCES_555.73 0x00288C38 0x680
  ```

---

### Card 5 (Rank 5 — Tier 2): `sub_00264B30` — #1 Hottest Lifted EE Function
- **Address & Lifted File:**
  - `0x00264B30` -> `msae_recomp/src/recompiled/sub_00264B30_0x264b30.cpp` (`2,636` MIPS insns, **`2,455` VU0 macro ops**, largest VU0-macro hot leaf/semi-leaf in the binary)
- **Role / Suspected Purpose:**
  - Top sampled lifted EE function across both `tracy_ee_after_err.txt` (**`2.03%` total CPU, rank #6 overall / #1 lifted EE**) and `tracy_ee_after2_err.txt` (**`1.70%` total CPU, rank #10 overall / #1 lifted EE**).
  - Performs heavy unrolled VU0 COP2 (`qmtc2.ni` x230, `qmfc2.ni` x113, `lqc2` x115) + EE `lq`/`sq` (`224`/`191`) + FPU (`lwc1` x156, `swc1` x172) transform/matrix/clip/lighting math over object or terrain/particle arrays. Constants (`0x38D1`, `0xB717` -> `~1e-5` tolerances, `0x3F80` = `1.0f`).
- **Why It's Slow When Lifted:**
  - Every `qmtc2`/`qmfc2`/`lqc2`/`sqc2` macro operation executes via C++ `R5900Context` `uint8_t vu0_vf[32][16]` wrappers, stack frame spills (`-0x460($sp)`), and repeated `Ps2FastRead`/`Write` RDRAM address masking instead of staying in 4–8 native SIMD `XMM` (or ARM64 `V` NEON) registers.
- **Callers / Callees & Known Context:**
  - **Callers (`1` JAL in ELF):** `0x267a28` (and check indirect callers if any).
  - **Callees (`2` JALs):** `0x297B4C`, `0x2628F8`.
  - **Registers:** Takes `$a0` (overwritten immediately with `0x10`?), `$a1` (`$t2` -> ptr), `$a2` (`$s7`), `$a3` (`$s3`), plus `$t2` saved as `$t7`! Inspect `0x267a28` callsite carefully — it uses non-standard caller register setup (`$t2` live at entry!).
- **Recommended Replacement Strategy:**
  - **Native C++ SIMD (`SSE2`/`NEON`) Hook:** Inspect caller `0x267a28` + `sub_00264B30` to determine exact struct layout and `$a1/$a2/$a3/$t2` contract; replace with clean C++ using `<immintrin.h>` (and ARM NEON `#ifdef __aarch64__` equivalent).
  - **Differential Testing:** Clone `$a1/$a2/$a3` output buffers, run original `sub_00264B30_0x264b30` vs C++ SIMD version, assert float error `< 1e-5`.
- **Extraction Command:**
  ```powershell
  python tools\mips_dump.py game_data\SCES_555.73 0x002679C0 0x100; python tools\mips_dump.py game_data\SCES_555.73 0x00264B30 0xA00
  ```

---

### Card 6 (Rank 6 — Tier 2): `sub_0026C480` — Hot Spatial / Track Cell Lookup
- **Address & Lifted File:**
  - `0x0026C480` -> `msae_recomp/src/recompiled/sub_0026C480_0x26c480.cpp` (`238` MIPS insns, `16` VU0 ops, compact & self-contained)
- **Role / Suspected Purpose:**
  - Ranked **#14/#15 overall** (**#3 lifted EE function**, `1.15%–1.21%` of total CPU in both EE sampler logs).
  - Compact grid / spatial hash / octree lookup or spline evaluation helper (`lw` x49, `sw` x23, `lwc1` x10, `0x4E80` scale constant) invoked at very high frequency per object/wheel/ray.
- **Why It's Slow When Lifted:**
  - Tight `238`-instruction function called thousands of times/frame pays full lifted prologue/epilogue (`-0x100($sp)`, 6x `sd` saved regs), `dispatchGuestBranch` indirect overhead, and `jal sub_0026BC18` call overhead on every invocation.
- **Callers / Callees & Known Context:**
  - **Callers (`1` JAL in ELF + likely vtable/indirect):** `0x26d754`.
  - **Callees (`2` calls to same helper):** `0x26BC18`.
  - **Registers:** Reads `$a0` (`$s2`), `$a3` (`$s0`), `$t0` (`$s1`), `$t1` (`$s3`) — **important:** `$t0` and `$t1` are register arguments (more than 4 args, MIPS O32/EABI8 register passing!). Notice `addiu $t4, $s2, 0x80` (`$a0 + 0x80` struct base).
- **Recommended Replacement Strategy:**
  - **Native C++ Hook (`replaceFunction(0x0026C480, ...)`):** Small (`238` insns) and uses only one callee (`0x26BC18`, which should also be inspected/inlined). Clean candidate for single-shot DeepSeek C++ translation with direct `rdram` struct pointers.
  - **Differential Testing:** Hook-compare return value `$v0` and mutated struct fields against guest `sub_0026C480_0x26c480` for 1,000 live calls.
- **Extraction Command:**
  ```powershell
  python tools\mips_dump.py game_data\SCES_555.73 0x0026C480 0x3C0; python tools\mips_dump.py game_data\SCES_555.73 0x0026BC18 0x200; Get-Content msae_recomp\src\recompiled\sub_0026C480_0x26c480.cpp
  ```

---

### Card 7 (Rank 7 — Tier 2): `sub_00253448` — Pure-Leaf VU0/FPU Camera/Frustum/Matrix Kernel
- **Address & Lifted File:**
  - `0x00253448` -> `msae_recomp/src/recompiled/sub_00253448_0x253448.cpp` (`225` MIPS insns, `147` VU0 ops, `17` FPU ops, **`0` callees**)
- **Role / Suspected Purpose:**
  - **#4 lifted EE function** (`0.89%–0.95%` of total CPU in `tracy_ee_after_err.txt` / `tracy_ee_after2_err.txt`).
  - Pure leaf math routine reading global camera/view/projection state via `$gp` (`lw $v1, -0x2118($gp)`, `0x331CC0` / `0x331C40` globals, `lwc1` x37, `lqc2` x13, `sq` x12), computing bounding/projection/transform results (likely per-mesh visibility / screen projection / LOD distance).
- **Why It's Slow When Lifted:**
  - Pure leaf called on every scene item: suffers scalarized `lqc2`/`sq`/`lwc1` load-store forwarding stalls and stack spill (`-0xD0($sp)`) per call. Zero callees makes it trivial to replace cleanly.
- **Callers / Callees & Known Context:**
  - **Callers (`2` JALs in ELF):** `0x238df8`, `0x253884` (plus indirect callers).
  - **Callees:** **None (`0` calls)**.
  - **Registers:** Reads `$a2`, `$gp` (`ctx->r[28]`), float regs `$f9/$f10` initialized from `0xC4($v1)`/`0xC8($v1)`, constants `0x3F00` (`0.5f`), `0x3F80` (`1.0f`).
- **Recommended Replacement Strategy:**
  - **Native C++ SIMD Hook (`replaceFunction(0x00253448, ...)`):** Pure leaf with no external calls — easiest Tier 2 DeepSeek target for instant win on both x64 and ARM64.
  - **Differential Testing:** Verify exact `$v0` + output struct/float match over 10,000 invocations in-race.
- **Extraction Command:**
  ```powershell
  python tools\mips_dump.py game_data\SCES_555.73 0x00253448 0x390; Get-Content msae_recomp\src\recompiled\sub_00253448_0x253448.cpp
  ```

---

### Card 8 (Rank 8 — Tier 2): `sub_00282168` & `sub_00281830` — VIF1 `STCYCL` & Material/GIF Packet Builders
- **Address & Lifted File:**
  - `0x00282168` -> `msae_recomp/src/recompiled/sub_00282168_0x282168.cpp` (`94` MIPS insns, **`0` callees**, pure leaf)
  - `0x00281830` -> `msae_recomp/src/recompiled/sub_00281830_0x281830.cpp` (`280` MIPS insns)
- **Role / Suspected Purpose:**
  - Combined **`1.01%–1.09%`** of total CPU (`0.53–0.58%` in `0x281830` + `0.48–0.51%` in `0x282168`).
  - `sub_00282168` constructs aligned `VIF1` packet headers (`0x01000404` = `STCYCL cl=4 wl=4`, `0x6C00xxxx` = `UNPACK V4-32`, `0x8002`, `0xBEFF`, `0xFFCF`) using `11` `lq` and `8` `sq` qword operations.
  - `sub_00281830` indexes material/texture descriptors (stride `0x48` * `t3` + `0x380` at `$a0`, `$a2 + 0x40 + idx*4`), encoding GS texture/alpha register bitfields (`0x3820`, `0x4000`, `0x8100`, `0x9FFF`, `0xC000`).
- **Why It's Slow When Lifted:**
  - Runs once per sub-mesh / material batch during display-list construction; `lq`/`sq` alignment checks and bitfield `dsll`/`or` operations compile to verbose MSVC sequences instead of clean `uint64_t` / `__m128i` stores.
- **Callers / Callees & Known Context:**
  - **Callers:** `0x00282168` <- `0x283284`, `0x283624`, `0x2839c8`; inspect `0x00281830` indirect/vtable callers via `xref_word.py`.
  - **Callees:** `0x00282168` has **0 callees**; `$a0`, `$a1`, `$a3` inputs (`$a3` aligned to 16 bytes via `andi $v0, $a3, 0xF`).
- **Recommended Replacement Strategy:**
  - **Native C++ Packet Writer (`replaceFunction`):** Reimplement `0x00282168` as direct `__m128i` / `memcpy` packet emission in < 40 lines of C++, then translate `0x00281830` material lookup/packing cleanly.
  - **Differential Testing:** Byte-for-byte `memcmp` on the generated VIF1/GIF packet buffer against guest output.
- **Extraction Command:**
  ```powershell
  python tools\mips_dump.py game_data\SCES_555.73 0x00282168 0x180; Get-Content msae_recomp\src\recompiled\sub_00282168_0x282168.cpp
  python tools\mips_dump.py game_data\SCES_555.73 0x00281830 0x460; Get-Content msae_recomp\src\recompiled\sub_00281830_0x281830.cpp
  ```

---

### Card 9 (Rank 9 — Tier 2): `sub_00289E88` & `sub_00289FF0` — Render-Batch Dispatch & `0xF000xxxx` DMA Copier
- **Address & Lifted File:**
  - `0x00289E88` -> `msae_recomp/src/recompiled/sub_00289E88_0x289e88.cpp` (`89` MIPS insns)
  - `0x00289FF0` -> `msae_recomp/src/recompiled/sub_00289FF0_0x289ff0.cpp` (`166` MIPS insns, **`19` `lq` + `18` `sq`**)
- **Role / Suspected Purpose:**
  - Combined **`0.97%`** of total CPU in `tracy_ee_after2_err.txt` (`0.57%` + `0.40%`).
  - `0x00289E88` dispatches batches across scene render nodes and delegates ring-buffer packet submission to `0x00289FF0` (plus `0x28A288`).
  - `0x00289FF0` sets `$a0 = 0xF0000000` (uncached accelerated EE Scratchpad/ring base? Wait: `lui $a0, 0xF000` -> check `0xF000xxxx` aliasing or DMA buffer writes), reads descriptor fields `0x24($s2) -> (+0x04, +0x14)`, and blasts qwords (`19 lq` / `18 sq`).
- **Why It's Slow When Lifted:**
  - `0xF000xxxx` addresses can hit `Ps2IsSpecialAddress` / Scratchpad translation repeatedly per qword inside `0x00289FF0`, and the tight `0x289E88` outer loop pays lifted prologue/epilogue + `jal` overhead on every draw packet.
- **Callers / Callees & Known Context:**
  - **Callers:** `0x00289E88` <- `0x24940c`, `0x2494b8`, `0x249550`; `0x00289FF0` <- `0x289f90` (plus `0x289e88`?).
  - **Callees:** `0x00289E88` -> `0x28A288`, `0x289FF0`; `0x00289FF0` -> `0x2BAAD0`, `0x2A4AE0`, `0x2987C8`.
  - **Registers:** `0x00289E88`: `$a0..$a3`; `0x00289FF0`: `$a0`, `$a1` (`$t9`), `$a3`.
- **Recommended Replacement Strategy:**
  - **Native C++ Hook (`replaceFunction`):** Hook `0x00289E88` + `0x00289FF0` together as C++ DMA-chain append + `memcpy` over host memory pointers (avoiding special-address translation per qword when targeting RDRAM/SPR).
  - **Differential Testing:** Verify identical DMA ring tail pointers and packet bytes (`memcmp`) before `VIF1`/`GIF` kick.
- **Extraction Command:**
  ```powershell
  python tools\mips_dump.py game_data\SCES_555.73 0x00289E88 0x170; python tools\mips_dump.py game_data\SCES_555.73 0x00289FF0 0x2A0; Get-Content msae_recomp\src\recompiled\sub_00289FF0_0x289ff0.cpp
  ```

---

### Card 10 (Rank 10 — Tier 2): `sub_00202E08` — Pure-Leaf VU0 Vector / AABB / Culling Kernel
- **Address & Lifted File:**
  - `0x00202E08` -> `msae_recomp/src/recompiled/sub_00202E08_0x202e08.cpp` (`476` MIPS insns, **`866` VU0 ops**, **`0` callees**)
- **Role / Suspected Purpose:**
  - Pure leaf math kernel (`0.39%` sampled directly in `tracy_ee_after2_err.txt`) packing **`866` VU0 macro ops** (`lqc2` x47, `vmul.xyz` x25, `sqc2` x21, `lwc1` x52, `swc1` x53, `neg.s` x24) with float clamping/constants `0x3F800000` (`1.0f`), `0x461Cxxxx` / `0xC61Cxxxx` (`±10000.0f` bounding limits). Likely bounding-box transform / collision or frustum test.
- **Why It's Slow When Lifted:**
  - Highest VU0-density pure leaf (`866` VU0 ops in `476` MIPS insns — nearly `2x` COP2 ops per MIPS word via emitter expansion) with stack frame `-0x180($sp)` and `53` `swc1` spills.
- **Callers / Callees & Known Context:**
  - **Callers (`1` JAL in ELF):** `0x203974`.
  - **Callees:** **None (`0` calls)**.
  - **Registers:** Reads `$a1`, `$a2` (`$t7`), `$a3` (`$t2`), `$t0` (`$t9`) — note `$t0` is a 5th register argument!
- **Recommended Replacement Strategy:**
  - **Native C++ SIMD (`SSE2`/`NEON`) Hook:** Ideal compact DeepSeek -> C++ SIMD translation (0 callees, pure math, ~30-50 lines of clean `<immintrin.h>` vector math).
  - **Differential Testing:** Verify `$v0` and output vector/AABB buffers against guest `sub_00202E08_0x202e08` within `1e-5`.
- **Extraction Command:**
  ```powershell
  python tools\mips_dump.py game_data\SCES_555.73 0x00202E08 0x780; Get-Content msae_recomp\src\recompiled\sub_00202E08_0x202e08.cpp | Select-Object -First 220
  ```

---

## 4. Explicit "Do Not Decompile" List

Leave the following cold or high-churn subsystems as lifted EE C++ / existing shims:
- **Menu, Festival, Driver Select, Profile & Save-Data UI State Machines (`FE.PAK` screens, `sceMc*` flows):** Execute at low/idle cost on menu screens only; zero impact on in-race frame time.
- **Asset Streaming, PAK Decompression & One-Time Boot Init (`FE.PAK` / `MAIN.PAK` loaders, `sub_00100008`):** Run during loading transitions or once at startup.
- **Top-Level Virtual Scene/Entity Dispatcher `sub_0022A4A8` (`4,581` MIPS insns, `114` calls incl. `jalr`) & VSync Orchestrator `sub_00249B80` (`21` calls incl. `sceGsSyncV`):** Massive control-flow graphs with many virtual `jalr` dispatches (`~1.27%` / `0.52%` self-time spread thin); high risk of breaking object lifetimes for low marginal gain compared to leaf math and VU1 shaders.
- **AI Driver Pathfinding, Rubber-Banding & Race Logic:** Cold relative to rendering; rewriting risks subtle gameplay behavior drift.
- **IOP Modules & Already-Replaced Host Shims:** `LIBSD.IRX`, `STREAM.IRX`, `PADMAN.IRX`, `MCMAN.IRX` (`iop` totals only `0.46 ms/f` incl. SPU2 mixing), `0x25E5E0` (`hostDecodeIpuFrame` FFmpeg), `0x233010`/`0x233348`/`0x233880` (`hostHeapAlloc`/`Free`), and `0x2A7870`/`0x2A78E8` (`hostSifFreeIopHeap`).
