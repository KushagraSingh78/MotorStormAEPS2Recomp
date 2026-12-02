# BUG-Notes — MotorStorm: Arctic Edge (PS2 Static Recompilation)

Comprehensive knowledge base of **active bugs**, **latent/architectural issues**, **unsafe flags & workarounds**, **resolved regression traps**, and **debugging pitfalls** in `MotorStormAEPS2Recomp`.

---

## 1. Active Bugs (Open)

### 1.1 White / Grey Rectangular / Triangular Terrain Artifact (Launcher Build) — **RESOLVED**

- **Symptom & Visual Proof**:
  - A sharp-edged grey/white triangle or 2-triangle quad appeared on foreground terrain (snowbank / mud road / cliff) near the camera near-plane (`nearZ = 0.5m`), exposing the flat medium-grey lower-hemisphere skybox while Pass 2 (alpha-blended snow/tire-tracks) and deferred dynamic shadows still rendered over it.
- **Root Cause**:
  - In `PS2Recomp/ps2xRuntime/src/lib/ps2_vu1_hle.cpp` (`runBodyLeg1c28`, Overlay A `0x0e60` polygon-clipper JIT handoff at `L2278–2328`), when `gpuMode` (`MSAE_GPU_VU1_HLE=1`) was active and a near-plane triangle triggered the `0x0e60` clipper fallback:
    1. `cVi02` (`st->vi[2]`) only held `rawPosW` instead of `fog12 | posW | adc15` from `transformAndPack(true, true)`.
    2. `st->vi[8]`, `st->vi[9]`, `st->vi[11]`, `st->vi[12]`, and `st->vi[13]` were not persisted into `st->vi[]` before returning `false` to the VU1 JIT.
- **Fix**:
  - After `transformAndPack(true, true)` in `ps2_vu1_hle.cpp:2280–2287`, reload `cVi02 = s16(readU16(vuData, static_cast<uint32_t>(cVi07 - 3), 3u))` under `gpuMode`, and persist `st->vi[8,9,11,12,13]` before handing off to `st->pc = 0x0e60u`.
  - Added regression test `Card 2 Overlay A guards null/non-matching fallback and GPU VU1 ADC-restart strip` in `PS2Recomp/ps2xTest/src/ps2_vu1_tests.cpp`.
  - Verified clean (`0` terrain artifacts) on `D:\Games\MSAE\msae_recomp.exe` with both `b2` and full launcher config (`MSAE_RES_SCALE=3`, SMAA 2x, FSR, 16x Aniso, dynamic shadows, HQ reflections, GFX enhance, and all VU1 HLE / GPU VU1 / DirectVBO / DirectStrip flags ON).

---

### 1.2 Latent VU1 HLE State-Save & JIT-Handoff Gaps

- **Overlay A `0x0e60` Polygon-Clipper Handoff (`PS2Recomp/ps2xRuntime/src/lib/ps2_vu1_hle.cpp:2278–2328`)**: **FIXED** (see 1.1 above).
- **Overlay F `gpuVu1Chunk` Early Return (`PS2Recomp/ps2xRuntime/src/lib/ps2_vu1_hle_world.cpp:1163–1172`) & Clipper Exit (`L1264`)**:
  - Returning early after `ctx.gpuVu1Chunk(...)` skips persisting `st->vi[1,4,8,9,10,13,14,15]`.
  - Also verify `st->vi[4] = s16(0x8000u)` at `L1264` against Overlay F disassembly.
  - **Potential Solution**: Unify post-leg `st->vi[]` and `st->clip` state commit across both `gpuVu1Chunk` and ring-materialized paths.
- **Overlay B (`0x2860`) Minor `MSAE_VU1_HLE_DIFF=1` Mismatches**:
  - Across `3,531,016` checked legs, `kickMis=0` and `pcMis=0`, but `qOff=48` shows upper-16-bit padding diffs (`00008ff0` vs. `3f7f8ff0`) and a rare `viMis=1`.
  - **Potential Solution**: Inspect the single `viMis` entry in `PS2Recomp/ps2xRuntime/src/lib/ps2_vu1_hle_veh.cpp` and align padding/VI writeback with JIT.

---

## 2. Known Unsafe Flags, Workarounds & Missing Features

| Item | Location | Issue / Risk | Solution / Status |
| :--- | :--- | :--- | :--- |
| **`MSAE_VRAM_RESIDENCY=1`** | `msae_recomp/src/runtime/decomp/msae_render_buckets.cpp` | Cross-ring-half residency bypass skips texture re-uploads; next `vramRing` flip overwrites VRAM pages before GS draw, causing **stale/swapped vehicle & shadow textures**. | Keep **default-OFF** (`1a2c2d1`). To re-enable safely, track residency per ring half synchronized with GS retirement. |
| **`MSAE_MULTISTREAM_HLE=1`** | `ps2_multistream_hle.cpp`, `Kernel/Syscalls/RPC.cpp` | Bypassing `PS2IopTransport::canBindRpc` or suppressing `STREAM.IRX` replies live causes a **`0x600000` jump/crash on race load**. | Keep **default-OFF** (opt-in); always gate `multiStreamBind` on `runtime == nullptr`. |
| **Legacy Pass-2 VU1 HLE flags** | `MSAE_VU1_HLE`, `MSAE_VU1_HLE_CULL`, `MSAE_VU1_HLE_EMPTY` | Corrupt triangle strips when active alongside `MSAE_VU1_HLE_CARD2=1`. | Ensure these are unset/removed (`LauncherConfig.cs` explicitly clears them). |
| **Guest Custom Heap Host Override** | `msae_recomp/src/runtime/main.cpp` (`0x233010`, `0x233348`, `0x233880`) | Workaround replacing the game's allocator over `[0x398890, 0x1F8D570)` because its descriptor table (`0x34D570..0x398890`) gets overwritten by scratch data; logs 1 benign `0x1a3ef0` boot OOM probe. | Investigate why GS/game scratch overwrites `0x34D570..0x398890` and move to a clean separate metadata arena. |
| **SPU2 Hardware Reverb** | `PS2Recomp/ps2xIOP/src/emulator/core/iop_memory.cpp` | `EVOL` / SPU2 reverb RAM effects are not yet implemented (dry stereo mix only). | Implement SPU2 reverb buffer + FIR/comb delay line alongside `Spu2Synth`. |
| **Pre-existing `ps2x_tests.exe` Failures** | `PS2Recomp/ps2xTest` | `72` pre-existing upstream test failures (`393` passing out of `465` under `MSAE_GS_BACKEND=cpu`). | All MSAE-added `PS2VU1`, `PS2AsyncVif1`, and `MemoryCard` tests pass; upstream failures are unrelated. |
| **In-race GL Hot Spots** *(perf, not visual)* | `gs_gl_backend.cpp` | Remaining `texBind` (`112–216 ms / 2s`) and `upImg`/`xfer` (`mirror` calls). | Track `GL_TEXTURE0` in `RtStateCache` to elide redundant binds; coalesce in-race `MirrorVramWriteToFramebuffers`. |

---

## 3. Previously Fixed Major Bugs (Regression Traps)

Keep these root causes in mind so future edits do not reintroduce them:

1. **Borderless + VSync Black Screen Flicker (`44795e8`)**: Fixed presentation/swap handling in borderless windowed mode with VSync enabled.
2. **Vehicle Physics "Butter on Ice" (`fpu_translator.cpp`, `vu_translation_helpers.cpp`, `Pad.cpp`)**:
   - R5900 `SQRT.S fd, ft` reads `ft` (not `fs`, which was `$f0`); fixed `COP1_S_SQRT` across 974 sites, `COP1_S_CVT_W` (`FPU_TRUNC_W_S`), `VRSQRT` numerator, and DualShock 2 `0x79` pressure byte order.
3. **Vanishing Vehicles (`ps2_vu1_core.cpp`, `ps2_memory.cpp`)**:
   - `VU1Interpreter::applyDest` lacked a `vf[0]` write guard, allowing JIT fallback `execUpper` to corrupt hardwired `(0,0,0,1)`.
   - `tryProcessScratchpadDma` ignored DMAC Chain Mode (`mode == 1`) for `fromSPR`/`toSPR`, dropping skinned vehicle positions/normals.
4. **Festival Selection White/Grey Polygon Overlay (`ps2_vu1_jit.cpp`, `ps2_vu1_jit.h`)**:
   - Padding `0xFFFFFFFF` (`-NaN`) qwords entered `MADDAbc` and produced `NaN -> FTOI4 = 0x80000000 -> (0,0)` stretched triangles. Fixed via `[-FLT_MAX, +FLT_MAX]` SSE clamping on non-`vf0` `MADDAbc` inputs/accumulator.
5. **Transition Ghosting, 2× Split/Streaking & FMV Flicker (`gs_gl_backend.cpp`)**:
   - Fixed 5 causes: RTT `uActualTexSize` returning unscaled dimensions at `resScale >= 2`; `glColorMask` around `glBlitFramebuffer` letting `fbmsk` blank blits; `canonicalColorPsm` (`CT24->CT32`, `CT16S->CT16`); `ResolveDisplayTexture` `freshGen` matching; and `needsVramResync` for overlapping VRAM writes.
6. **GL `ALPHA_1` Darkened 3D / Exposure Mismatch (`gs_gl_backend.cpp`)**:
   - Hardware `GL_BLEND` clamped `fix > 128` (e.g. `195`, `255`) and scaled `Ad` by `/ 255` instead of PS2 `/ 128`. Fixed via `uShaderBlend` exact PS2 blend path.
7. **Menu/Intro `ipum` FMV Lag (`gs_gl_backend.cpp`)**:
   - ~123k tiny GIF uploads/2s triggered immediate per-transfer `MirrorVramWriteToFramebuffers`. Fixed by coalescing CT32->CT32 transfers into `FboEntry::pendingMirror` and flushing lazily in `BindFbo` / `resyncFboFromVram`.
8. **Half-FPS Capped Pacing & RenderThread Pacer Deadlock (`ps2_frame_pacing.cpp`, `ps2_runtime.cpp`)**:
   - Derived `vblankHz = targetFps * MSAE_VBLANKS_PER_FRAME` (default `2`) for PAL field-flipping; moved `glDrainActiveOnRenderThread()` ahead of `!capElapsed` in the pacer loop.
9. **PS2 Memory Card Save/Load (`MemoryCard.cpp`, `main.cpp`)**:
   - Fixed `sceMcSync(1, 0, 0)` probe consuming pending state (`g_mcSyncDeferCount = 1`), `O_WRONLY | O_CREAT` `"wb"` overwrite truncation, and hooked unstubbed `0x295760` (`sceMcRead`).
10. **SPU2 Init Hang, 1s Music Looping & In-Race Chopping (`iop_memory.cpp`)**:
    - Gated `STATX` `0x80` (`DREQ`) on `ATTR` DMA mode (`0x30`); added `IRQA`/`IRQINFO`/`ENDX` + `lsaxWritten` guard; added `0.40f` headroom + smooth stereo-linked peak limiter.
11. **Boot `SleepThread` Deadlock & Missing Textures (`iop_cdvd.cpp`, `EeScheduler.cpp`, `ps2_memory.cpp`)**:
    - Fixed `IopCdvd::Impl::searchFile()` to traverse the real ISO9660 PVD (`searchCdImage`) instead of virtual `game_data/` LSNs; wired synchronous `INTC_VIF1` (`0x27fa00`) PATH3 upload IRQ dispatch.

---

## 4. Debugging & Verification Pitfalls

- **Non-deterministic `MSAE_AUTOPAD=1` timing**: Slight frame-time variance changes the vehicle's driving line and crash camera angle, causing transient geometry bugs to appear or disappear across runs. **Always** use `MSAE_INPUT_LOG=1` + `MSAE_PAD_REPLAY=<path>` for A/B visual bisects.
- **Window Capture on Windows**:
  - Always call `ctypes.windll.user32.SetProcessDPIAware()` before `GetClientRect` + `PrintWindow(hwnd, hdc, 2)` (`PW_RENDERFULLCONTENT`), otherwise high-DPI scaling crops the bottom-right of captured frames.
  - `CopyFromScreen` fails on locked/non-interactive desktops; `PrintWindow(..., 2)` works reliably.
- **Process Pipes & Save Safety**:
  - Always redirect `stdout`/`stderr` of `msae_recomp.exe` to files (never unread pipes, which can deadlock).
  - Always pass a temporary `MSAE_MC_DIR` in automated tests so `D:\Games\MSAE\mc0` / `saves/mc0` is never modified.
- **Fast Incremental Builds & Shell**:
  - PowerShell 5.1 does not support `&&`; use `; if ($LASTEXITCODE -eq 0) { ... }`.
  - Avoid editing headers included by `msae_recompiled` (`ps2_memory.h`, `ps2_runtime.h`, `gs_frontend.h`) unless necessary — keeping edits in `.cpp` files keeps Release rebuilds to ~15–20s.
