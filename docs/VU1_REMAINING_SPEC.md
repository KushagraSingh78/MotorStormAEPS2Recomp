# VU1 Remaining Microprogram Inventory & Clean-Room Specification

This document inventories all 16 VU microprograms present in the `.vutext` segment (`0x002BCB80`) and 48 `.DVP.overlay*` ELF sections of MotorStorm: Arctic Edge (`SCES_555.73`), documents the host HLE architecture implemented in `PS2Recomp/ps2xRuntime/src/lib/ps2_vu1_hle_world.cpp`, and explains which overlays intentionally remain on the VU1 JIT fallback.

---

## 1. Complete VU Microprogram Inventory (16 Programs)

### 1.1 VU0 Microprograms (9 Programs, DMA END `0x700000xx`, 0 `XGKICK`)
These run exclusively on VU0 macro/micro mode (not VU1) and are handled by EE decompilation (`msae_vehicle_skin.cpp`, `msae_audio_3d.cpp`, `msae_camera_ctrl.cpp`, `msae_collision.cpp`) or VU0 execution:

| # | Base VA | Purpose | EE Reference |
|---|---------|---------|--------------|
| 0–3 | `0x002BCB80..0x002BD1F0` | Vehicle mesh skinning VU0 kernels | `0x28843C..0x2886A0` |
| 4 | `0x002BD1F0` (`0xC8` B) | 4-lane VU0 `SinCos` degree-9 polynomial (`vcallms 0x0`) | `0x109ABC`, `0x126908`, `0x138A24`, `0x152E90` |
| 5–8 | `0x002BD2D0..0x002BEB68` | Physics & collision VU0 helpers | `.rodata` `0x32370C..0x323778` |

### 1.2 VU1 Microprograms (7 Overlays, DMA RET `0x60000xxx`)
All 7 VU1 overlays are registered during startup (`0x2803F4..0x280640`) into the slot descriptor table at `gsCtx + 0x560 + slot * 0x20` and dispatched through the jump table at `0x3234D0` (`0x282FB8`).

> **Prefix Hashing Rule**: Switching from a larger VU1 overlay to a smaller overlay leaves stale bytes in the upper tail of the 16 KiB VU1 micromemory. All host HLE matchers therefore compute FNV-1a 64-bit hashes over only the active prefix `[0 .. overlaySize)`.

| Slot | Name | DMA Tag VA | Size (B) | Loader PC | Batch Entry PC(s) | Active Prefix Hash | VIF Builder | Host Status |
|------|------|------------|----------|-----------|-------------------|--------------------|-------------|-------------|
| **0** | Overlay A (Primary 3D World) | `0x002C5C90` | `0x1FB0` | `0x1B40` | `0x1C28` | `0x70858bd5ba50998d` | `0x282168` | **HLE** (`ps2_vu1_hle.cpp`, `MSAE_VU1_HLE_KERNEL`) |
| **1** | Overlay B (Vehicle Lit/Env Suite) | `0x002BEB70` | `0x3488` | `0x24C0` | `0x2860`, `0x2928`, `0x2B40`, `0x2CB8`, `0x31B0` | `0x22f130cf314ae9f2` | `0x2822E0` | **HLE** (`ps2_vu1_hle_veh.cpp`, `MSAE_VU1_HLE_CARD2`) |
| **2** | Overlay C (5-Mode Multi-Pass Lit Props) | `0x002C20A0` | `0x3B40` | `0x2758` | `0x2BF8`, `0x2D68`, `0x2EF0`, `0x3080`, `0x32A8` | `0xdc2953e2c12c1ffb` | `0x282750` | **JIT Fallback** (complex 5-mode dynamic point+dir lighting) |
| **3** | **Overlay D (Two-Pass Terrain/World Detail)** | `0x002C7CD0` | `0x2370` | `0x1DD8` | `0x1F08` | `0xf4e9419be162c927` | `0x282D30` | **HLE** (`ps2_vu1_hle_world.cpp`, `MSAE_VU1_HLE_WORLD`) |
| **4** | Overlay E (EFU `ELENG` Tessellated Ribbon) | `0x002CDB20` | `0x2488` | `0x1290` | `0x1310` | `0x4f50978f33d18efb` | — | **JIT Fallback** (13 `XGKICK`s, EFU `ELENG` distance LOD) |
| **5** | **Overlay F (2-Mode 3D World/Foliage/Prop)** | `0x002CBC00` | `0x1E90` | `0x1340` | `0x1440`, `0x14E0` | `0x9b049c27e8531a19` | — | **HLE** (`ps2_vu1_hle_world.cpp`, `MSAE_VU1_HLE_WORLD`) |
| **6** | Overlay G (Billboard/Particle Quad Expander) | `0x002CA0D0` | `0x1A98` | `0x1040` | `0x10C8` | `0x4c685807759a8fb0` | `0x282F80` | **JIT Fallback** (2D/billboard particle quad expander) |

---

## 2. Decompiled World Overlays (`ps2_vu1_hle_world.cpp`)

Both overlays are gated behind `MSAE_VU1_HLE_WORLD=1` (default `0`, enabled by `MSAE_DECOMP_ALL=1` unless overridden by `MSAE_VU1_HLE_WORLD=0`) and diff-verified via `MSAE_VU1_HLE_DIFF=1`. All arithmetic executes under an RAII MXCSR RTZ rounding guard with PS2 `fastNorm` denormal-flush / infinity-clamp semantics.

### 2.1 Slot 3 — Overlay D (Two-Pass Terrain / World Detail Mesh)
- **Shared Prefix**: Bytes `0x0000..0x09BF` are identical to Overlay A (shared `0x0000` DMA-to-ring `XGKICK`, `0x0480` full 4x4 matrix concat, `0x06A8` translation-only concat, and `0x0870` AABB frustum cull).
- **Mode Flags (`vi04` at `q55.z`)**:
  - `bit 0 (0x001)`: translation-only concat (`0x06A8`) vs full 4x4 (`0x0480`)
  - `bit 1 (0x002)`: invoke `0x0000` setup packet kick
  - `bit 2 (0x004)`: skip `0x0870` AABB frustum cull (force clip status = 2)
  - `bit 4 (0x010)`: positions already float (`0x2188`) vs fixed-point `ITOF12 * 16` (`0x20B0`)
  - `bit 5 (0x020)`: rare `0x0098` path -> returns `false` (clean VU1 JIT fallback)
  - `bit 7 (0x080)`: skip `0x0ED0` guard-band triangle clipper
  - `bit 9 (0x200)`: preserve Pass 1 UV matrix `q56..58` (otherwise reset to identity)
  - `bit 10 (0x400)`: preserve Pass 2 UV matrix `q63..65` (otherwise reset to identity)
- **Buffer Layout (per `XTOP`, max 56 vertices)**:
  - `top + 0`: AABB bounding sphere/header
  - `top + 1`: Staged GIFtag (`NLOOP` in bits `0..14`)
  - `top + 2..57`: Positions (`xyz`, ADC bit in `.w`)
  - `top + 58..113`: Pre-packed integer RGBA colors
  - `top + 114..169`: Pass 1 UVs (`ITOF12` transformed by `q56..57`, biased by `q55`)
  - `top + 170..225`: Pass 2 UVs (`ITOF12` transformed by `q63..64`, biased by `q62`)
- **Dual-Pass Emission**:
  - Pass 1 binds header `q52` (`g92.y = 52`), transforms + packs STQ/RGBAQ/XYZF2 with **`MFIR.w + SQ.w`** (sign-extended 16-bit fog|ADC word!), runs `0x0ED0` guard-band clip preflight, kicks header `q52` + swaps ring `g32.xy` + kicks ring (or submits via `MSAE_GPU_VU1_HLE=1` / `MSAE_DIRECT_VBO=1`).
  - Pass 2 binds header `q59` (`g92.y = 59`), repeats with UV2 + bias `q62`, kicks header `q59` + swaps ring + kicks ring.
  - Any triangle triggering the rare polygon-splitting clipper causes the preflight check to return `false` **before** mutating `vuData` or issuing `XGKICK`, handing the entire batch cleanly to the VU1 JIT.

### 2.2 Slot 5 — Overlay F (2-Mode 3D World / Foliage / Prop / Shadow Unlit Mesh)
- **Shared Prefix**: Bytes `0x0000..0x086F` are identical to Overlay A (`0x0000` DMA-to-ring kick, `0x0480` full 4x4 matrix concat).
- **Mode Flags (`vi04` at `q54.z`)**:
  - `bit 1 (0x002)`: invoke `0x0000` setup packet kick
  - `bit 3 (0x008)`: selects **Mode 0** (`0x1440`, uniform modulated color `(g52/128) * g53`) vs **Mode 1** (`0x14E0`, per-vertex color `(vtxCol/128) * (g52/128) * g53`)
  - `bit 5 (0x020)`: rare `0x0098` path -> returns `false` (clean VU1 JIT fallback)
  - `bit 7 (0x080)`: skip `0x0870` guard-band clipper (note: in Mode 1 this branches to `0x14B0 -> 0x1430`, advancing PC to `0x1440`)
  - `bit 9 (0x200)`: preserve UV matrix `q55..57` (otherwise reset to identity)
- **Buffer Layout (per `XTOP`, max 64 vertices)**:
  - `top + 1`: Staged GIFtag (`NLOOP` in bits `0..14`)
  - `top + 2..65`: Float positions (`xyz`, ADC bit in `.w`)
  - `top + 66..129`: Per-vertex integer RGBA colors (Mode 1 only; scaled by `1/128`)
  - `top + 130..193`: UVs (`ITOF12` transformed by `q55..56`, biased by `q54`)
- **Emission**: Uses **16-bit zero-extended `ISW.w`** for XYZF2.w, swaps ring `g32.xy`, and issues a single `XGKICK` (compatible with `MSAE_GPU_VU1_HLE=1` on Mode 0 and `MSAE_DIRECT_VBO=1` on both modes).

---

## 3. Overlays Intentionally Left on VU1 JIT Fallback
1. **Slot 2 (Overlay C, `0x002C20A0`)**: 5-mode multi-pass lit prop shader (`vi09` modes `2, 4, 5, 6, 7`) with dynamic point-light + 4-directional lighting and environment mapping. Low call share relative to Overlay A/B/D/F; left on VU1 JIT to avoid unverified partial guesses.
2. **Slot 4 (Overlay E, `0x002CDB20`)**: Distance-LOD tessellated ribbon/surface generator using VU1 EFU `ELENG` and 13 sequential `XGKICK`s. Left on VU1 JIT for exact EFU parity.
3. **Slot 6 (Overlay G, `0x002CA0D0`)**: Camera-facing billboard/particle/foliage quad expander (`ITOF4.xy` + `ITOF12.zw` 4-vertex expansion). Particle-oriented; left on VU1 JIT.
