# AI Agent Handoff — MotorStorm: Arctic Edge (PS2) Static Recompilation

> **Read [STATUS.md](STATUS.md) alongside this file** for the detailed chronological log of past bugs, fixes, and measurements.

---

## 1. Project Overview & Environment

- **Workspace Root**: `c:\Users\Admin\Documents\MotorStormAEPS2Recomp`
- **Target Game**: MotorStorm: Arctic Edge (PAL), `SCES_555.73`, VMODE PAL, entry point `0x00100008`
  - Stripped retail ELF (`game_data/SCES_555.73`, single `PT_LOAD` @ `0x00100000`, 63 sections, no `.symtab`; analyzed via `ps2_analyzer` JAL scanner).
  - Contains `.vutext` (`0x13530` @ `0x002BCB80`) and 48 `.DVP.overlay*` VU1 overlay sections.
- **Host Toolchain**:
  - OS: Windows x64 (`NVIDIA GeForce RTX 5060 Laptop GPU`, OpenGL `3.3.0 NVIDIA 621.01`)
  - Compiler: Visual Studio 2022 Community 17 (MSVC 14.44.35207)
  - Build System: CMake 4.4.2
  - Shell: PowerShell 5.1 (**do NOT use `&&`**; chain commands with `; if ($LASTEXITCODE -eq 0) { ... }`).
  - RenderDoc CLI: `C:\Program Files\RenderDoc\renderdoccmd.exe`.
- **Workspace Layout**:
  - `game_data/` — Extracted disc contents (`SCES_555.73`, `SYSTEM.CNF`, `IRX/`, `FE.PAK`, `MAIN.PAK`).
  - `MotorStorm - Arctic Edge (Europe, Australia) (...).iso` — Original unmodified ISO in workspace root (**NEVER modify**).
  - `PS2Recomp/` — Recompiler & runtime repository (`ps2xRecomp`, `ps2xAnalyzer`, `ps2xRuntime`, `ps2xIOP`), built under `PS2Recomp/out/build` (Release config).
  - `msae_recomp/` — Output project:
    - `msae_recomp/recomp.toml` — Recompiler config, stubs, jump tables, and recovered `entry_points`.
    - `msae_recomp/src/recompiled/` — **GENERATED C++** from `ps2_recomp.exe` (**NEVER hand-edit**).
    - `msae_recomp/src/runtime/` — Hand-written host layer (`main.cpp`, `ee_sampler.cpp`, and `decomp/` with 15 native C++ decompiled EE modules).
    - `msae_recomp/CMakeLists.txt` — Builds `msae_recompiled` (generated static lib, `/W3`, unity 16-batch, PCH) and `msae_recomp` (exe, `/W4 /permissive-`), consuming `PS2Recomp` as prebuilt imported libs.
    - Executable: `msae_recomp/build/Release/msae_recomp.exe`.
  - `launcher/` — .NET 8 WPF launcher (`MotorStormLauncher.csproj`, `Models/`, `Services/`, `tests/MotorStormLauncher.Tests/` **46/46** passing, standalone single-file `publish/MotorStormLauncher.exe`) with config persistence (including `16:9`, `21:9`, `32:9`, `4:3`, and `auto` aspect ratios + fullscreen/DPI scaling), Save File Management (`.zip`/folder export/import, backup/restore/delete), HQ Reflections toggle, auto-updater + launcher self-update, and toolchain bootstrapper.
  - `saves/mc0/`, `saves/backups/` — Unified Memory Card 1 save directory (`MSAE_MC_DIR`) and automatic pre-import/pre-delete/manual `.zip` backups.
  - `tools/` — Bring-up scripts (`capture_window.ps1`, `capture_and_exit.ps1`, `smoke_boot.ps1`, `elf_section_at.py`), baselines (`phase27_52.png`, `phase27_58.png`), RenderDoc captures (`gl_race_capture_capture.rdc`, `gl_race_capture.xml`), and diagnostic logs (`step1_detail_err.txt`, `step2_gl_err.txt`, `step2_gl_run4_err.txt`).
  - `STATUS.md` — Chronological milestone log (update after completing major milestones).

---

## 2. Current Working State (Verified)

- **Build**: Clean Release build (`msae_recomp/build/Release/msae_recomp.exe`).
- **Boot & Gameplay Reachability**: Boots stably through Language Select, Memory Card check, SCE Presents / Intro, Title Screen (`ipum` FMV + audio), Driver Select / Profile Create / Save, Main Menu (`FESTIVAL / WRECKREATION / GARAGE / OPTIONS` with Aurora Borealis `ipum` FMV + SPU2 music/SFX), and 3D VU1/GS race execution.
- **Hardware-Accelerated OpenGL 3.3 Core GS Backend (Step 2 — DONE & VERIFIED)**:
  - Implemented `GSGlBackend` (`PS2Recomp/ps2xRuntime/src/lib/gs/gs_gl_backend.cpp` + `gs_gl_backend.h`), selected by default via `MSAE_GS_BACKEND=gl|cpu` (`gs_cpu_backend.cpp` preserved intact as ground-truth CPU reference).
  - Async producer-consumer SPSC ring buffers keep OpenGL calls off `GameThread`; all GL draws, texture/CLUT uploads, FBO management, and host presentation execute on the Raylib `RenderThread`.
  - Authoritative GPU FBO tracking (`MirrorVramWriteToFramebuffers` + `ResolveDisplayTexture`), content-hash LRU CLUT cache, `GL_TEXTURE4` upload unit isolation, and `GL_TEXTURE3` `dateCopyTex` fixed the stale Festival backdrop and cut RenderThread texture upload churn.
  - **DMAC Scratchpad Chain Mode Fix (`ps2_memory.cpp`, `tryProcessScratchpadDma`)**: Implemented Chain Mode (`mode == 1`) for `fromSPR` (`0x1000D000`) and `toSPR` (`0x1000D400`) after diagnosing that `sub_002865A8`/`sub_00288C38` skin/deform vehicle vertices in Scratchpad RAM and kick `fromSPR` with `CHCR=0x104`, which previously dropped every car position (`op=0x6d`) and normal (`op=0x6e`) transfer.
  - Verified clean Release 60s GL benchmark (`MSAE_AUTOPAD=1 MSAE_FPS_LOG=1 MSAE_PERF_DETAIL=1 MSAE_GS_BACKEND=gl`, `tools/gl_cars_err.txt`):
    - **FPS (10-car starting pack)**: **`29.19–30.47 FPS`** locked to the game's 30 Hz `sceGsSwapDBuffDc` vsync cadence (`frame_ms avg=32.82–34.26`, `wait=0.0ms`).
    - **Triangle Throughput**: `kept=1,461,421–1,541,498 / 2s` (~2.6× increase with full car geometry), `degen=294,812–307,443 / 2s` (~10× drop to ~16% normal strip stitching).
    - **GameThread GS**: `gs_draw=115.9–121.2 ms / 60 frames` (`1.93–2.02 ms/frame` vs `~9.21 ms/frame` in Phase 27 CPU), `gs_up=14.7–15.8 ms / 60 frames` (`0.25–0.26 ms/frame`).
    - **RenderThread GL**: `draw=164.9–186.9 ms / 60 frames` (`2.75–3.12 ms/frame`, incl. `texUp=109.2–130.8 ms`, `clut=6.6–7.2 ms`), `pres=282.5–307.4 ms / 120` (`2.35–2.56 ms/present`), `draws=49,886–55,954 / 2s`, `pvbo=1`.
    - **Remaining CPU hot paths**: `vif1=867.1–898.7 ms / 60f` (`14.45–14.98 ms/f`, incl. `vu1=692.7–714.6 ms` = `11.55–11.91 ms/f`) and `gif=696.6–753.5 ms / 60f` (`11.61–12.56 ms/f`).
  - Verified RenderDoc 54s capture (`MSAE_RDOC_CAPTURE_SEC=54`, `tools/gl_race4_capture.rdc` = 103.0 MB → `tools/gl_race4.xml`, 3,042 in-frame chunks):
    - `glDrawArrays: 200` (`total_verts=30,708`, `max=2,493`, final present fullscreen triangle `count=3` bound directly to GPU FBO texture `70` with zero CPU fallback uploads)
    - `glBindFramebuffer: 27`, `Internal::Coherent Mapped Memory Write: 167`, `glTexSubImage2D: 184`, `glReadPixels: 0`.
  - Verified clean in-race screenshots (`tools/gl_cars_52.png` and `tools/gl_cars_58.png`) render all 10 vehicles (player `#6` buggy chassis/roll cage/wheels/tail lights plus all 9 AI buggies/ATVs/motorcycles with riders), terrain, helicopter, jumbotron, and HUD; also verified `MSAE_GS_BACKEND=cpu` fallback (`tools/cpu_check_err.txt` + `tools/cpu_check_53.png`).
- **Menu/Intro FMV Video Lag — FIXED & VERIFIED (always-on, no env flag)**:
  - **Root cause**: the background video streams as ~123,000 tiny GIF image transfers per 2 s window (~2,000 per frame); each one immediately ran `MirrorVramWriteToFramebuffers` -> `UploadVramRectToColorTarget` (per-pixel `ReadVramPixel` unswizzle + one `glTexSubImage2D`). The ~123 K tiny GL uploads saturated the driver queue so every `glBindFramebuffer` stalled: `fboBind=1834 ms/2 s` (232 binds x ~8 ms) and the render thread presented only 10-12 frames/window -> intro ran at 84-100 FPS with `drop=165-191` per window.
  - **Fix** (all in `PS2Recomp/ps2xRuntime/src/lib/gs/gs_gl_backend.cpp`): deferred + coalesced VRAM->GL mirror. `FboEntry` now carries a `pendingMirror` rect; page-aligned CT32->CT32 transfers matching a live color target *accumulate* into it (bumping `lastVramWriteGen`) instead of uploading per transfer. `flushPendingMirror()` uploads the accumulated rect once (row-hoisted CT32 unswizzle via the `GSPSMCT32` block/column tables, ~10x faster than the per-pixel path) at the flush points: `BindFbo` (before rendering into the target) and `resyncFboFromVram` (covers texture sampling + presentation). Non-CT32 and non-matching transfers keep the old immediate path; target (re)creation clears the rect (the seed reads VRAM).
  - **Result**: intro/menu windows hold 120.00 FPS with `drop=0`; the canonical 88 s AUTOPAD run shows **3 dropped frames total** (was hundreds); race windows unchanged (still bounded by dense-pack VU1). Logs: `logs/intro_fix1.log`, `logs/baseline_video_fix.log`.
  - **Diagnostics added** (default-off, `MSAE_PERF_DETAIL=1`): `[gs_gl.blend]` line with `dateDraws/shBlendDraws/dateCopy` and `texBinds/texBind/fboBinds/fboBind` timings (this is how the bug was found); plus VU1 leg probes from the Card 1 session: `MSAE_VU1_RUNLOG`, `MSAE_VU1_LEGPROBE`, `MSAE_VU1_LEGDUMP`, `MSAE_VU1_LEGTRACE`.
- **Step 3 — CPU Optimization, Internal Resolution Scaling & 60 FPS Unlock (DONE & VERIFIED)**:
  - **Phase 3A (Async Raw-GIF Offload + Fast Strip/A+D Path + No-Op `TextureFlush`)**:
    - Added lock-free `32 MiB` byte ring + `131,072`-entry descriptor ring (`TryEnqueueRawGif` / `DrainRawGifOnRenderThread` in `gs_gl_backend.cpp`), moving PATH1/PATH3 GIF parsing (`gs_frontend.cpp`) and `TRXDIR==0` image uploads onto `RenderThread`, plus `glTrySubmitPackedTriStrip` and no-op `TextureFlush()`.
    - Cut `GameThread` `gif` cost from `~12.0–12.9 ms/frame` down to **`1.38–1.43 ms/frame`** (`82.9–87.5 ms / 2s`, `tools/phase3a_final_err.txt`).
  - **Phase 3B (x64 VU1 JIT Acceleration — `ps2_vu1_jit.cpp` / `ps2_vu1_core.cpp`)**:
    - Profiled per-PC VU1 execution (`MSAE_VU1_PROF=1`, `tools/phase3b_prof_err.txt`): identified `pc=0x1c28` (~58–60%), `pc=0x2cb8` (~25%), `pc=0x2860` (~12.5%), `pc=0x1b40`, and `pc=0x24c0`.
    - Pinned `ACC` in `XMM5`, elided redundant straight-line cycle-budget checks, pinned `VF01..VF10` in callee-saved `XMM6..XMM15` (with `REX.R`/`REX.B` SSE emitter support), and routed `XGKICK` directly through `Vu1JitContext::fastXgkick`.
    - Reduced total VU1 cost from `503.8–515.5 ms / 2s` (`8.40–8.59 ms/f`) down to **`429.1–444.9 ms / 2s` (`7.15–7.42 ms/f`, `1.16–1.17 ns/cyc`)** and eliminated all `lo:0x40` fallbacks inside `0x1c28` (`tools/phase3b_final_err.txt`, `tools/phase3b_final_52.png`, `tools/phase3b_final_58.png`).
  - **Phase 3C (60 FPS Unlock, Cooperative RenderThread Draining & Internal Resolution Scaling)**:
    - Enqueued `GS::uploadImageNative` into the async ring (`TryEnqueueRawGifNativeUpload`, `kind=3`) and added cooperative RenderThread draining between presents (`glDrainActiveOnRenderThread` + `SetTargetFPS(0)` loop in `ps2_runtime.cpp`) to avoid 10–12 ms uninterruptible Raylib sleep stalls during `consumeLocalToHostBytes`, cutting `drainWait` from `648–814 ms` to `81.2–129.5 ms / 2s`.
    - Added `MSAE_TARGET_FPS=30|60` in `EeScheduler.cpp` (`setAlarm` clamps the game's `0x2841e0` 30 FPS frame-limiter alarm to 1 tick when `>= 60`, keeping `COP0.Count` at real-time 294.912 MHz for 1:1 simulation speed).
    - Added `MSAE_RES_SCALE=1|2|3|4` in `gs_gl_backend.cpp` scaling GPU color textures, depth RBOs, `glViewport`, `glScissor`, `dateCopyTex`, VRAM mirror blits (`mirrorUploadTex`), and `uRttScale` post-process sampling (disabling interlaced field-line quantization when `resScale > 1`).
    - Verified in 10-car pack benchmarks:
      - `MSAE_TARGET_FPS=60`, `1x` (`tools/phase3c_60fps_err.txt`, `phase3c_60fps_52.png`, `phase3c_60fps_58.png`): **`51.50 FPS`** (`19.42 ms/f`) at launch, **`40.94–46.47 FPS`** (`21.52–24.43 ms/f`) in the dense 10-car pack, verified **1:1 game speed** (`00:07` -> `00:11` race clock over 6s wall time).
      - `MSAE_TARGET_FPS=60`, `2x` (`MSAE_RES_SCALE=2`, `tools/phase3c_2x_err.txt`, `phase3c_2x_52.png`, `phase3c_2x_58.png`): **`52.75 FPS`** (`18.96 ms/f`) at launch, **`42.36–48.12 FPS`** (`20.78–23.61 ms/f`) in pack, `[gs_gl] resScale=2x`, zero GPU penalty (`draw=225–281 ms / 2s`), crisp 2x vehicles/terrain/HUD with zero visual glitches.
- **Step 4 — Phase 4 Optimization & Native True 16:9 Widescreen Scaling (DONE & VERIFIED)**:
  - **True 16:9 Widescreen (`MSAE_ASPECT=16:9|4:3`, default `16:9`)**: Wired PS2 OSD config (`ensureOsdConfigInitialized()` in `Kernel/Syscalls/Helpers/Runtime.h`) so `sceScfGetAspect` / `GetOsdConfigParam` returns widescreen (`screenType=2`) by default (`0` for `4:3`), unlocking native Hor+ 16:9 rendering in MotorStorm without guest binary patches; updated GL and CPU `kTargetAspect` and default host window dimensions (`1280x720` for `16:9`, `640x448` for `4:3`) in `gs_gl_backend.cpp` and `ps2_runtime.cpp`.
  - **Eliminated `siteId=6` (`sceGsExecStoreImage`) Synchronous Drain Stall**: Replaced per-frame blocking drain in `GS::consumeLocalToHostBytes` (`gs_frontend.cpp` + `glTryConsumeLocalToHostAsync` in `gs_gl_backend.cpp`) with 1-frame-latency GPU readback buffer reuse (`MSAE_SYNC_STOREIMG=1` opt-out), cutting `drainWait` in race to `0.0ms(0)` (`sites=[0,0,0,0,0,0,0,0,0]`).
  - **Vectorized `VIF1 unpack` (`ps2_vif1_interpreter.cpp`)**: Generalized `cl == wl` fast paths and added SSE2 batch loops for `V2-16`, `V4-8`, and `V4-16` (`slow=0`), cutting `vif1 - vu1` unpack/cmd time from `~2.85 ms/f` to `~1.51–1.62 ms/f`.
  - **VU1 JIT, Async-GIF Lock Path & DMA/Memory Hot Paths**: Inlined flag instructions (`FSEQ`/`FSSET`/`FSAND`/`FSOR`/`FMEQ`/`FMAND`/`FMOR`), skipped non-FMAC ops in flag lookback, pinned top 2 hot `VI` regs (`RSI`/`RDI`) with `possibleDelaySlotBackupViMask` elision, used direct `pinnedVfXmm(ft)` operands, and elided `R10`/`R11` branch delay-slot stack spills via `X64Emitter::hostCallCount` probe (`ps2_vu1_jit.cpp`); moved `m_stateMutex` acquisition past the lock-free `glTryEnqueueRawGif` fast path (`gs_frontend.cpp`); added GameThread consumer cursor caching + RenderThread 64-packet batched cursor publishing (`gs_gl_backend.cpp`); and swapped/recycled a thread-local DMA chain buffer without per-tag C++ EH or unnecessary `markModified` calls (`ps2_memory.cpp`).
  - **Verified Benchmark Results (`MSAE_TARGET_FPS=60`, `MSAE_RES_SCALE=2`, `MSAE_ASPECT=16:9`)**:
    - **Before vs After Subsystem Breakdown (`MSAE_PERF_DETAIL=1`, 10-car pack)**: `vif1` `10.3 -> 9.0–9.3 ms/f` (`vif1-vu1` `~2.85 -> ~1.55–1.62 ms/f`, `slow=0`), `gif` `1.5 -> 1.37–1.43 ms/f`, `dma` `1.4 -> 0.96–1.00 ms/f`, `drainWait(siteId=6)` `1.0 -> 0.00 ms/f (0)`, `vu0` `0.7–0.85 ms/f`, `iop` `0.52–0.53 ms/f`.
    - **Profiled (`tools/phase4_2x_16x9_err.txt`)**: `58.32 FPS` (`17.15 ms/f`) launch / `47.61–52.46 FPS` (`19.06–21.01 ms/f`) densest pack -> `53.83 FPS`.
    - **Unprofiled (`tools/phase4_2x_16x9_noprof_err.txt`, `MSAE_FPS_LOG=1` only)**: **`56.57–57.49 FPS` (`17.39–17.68 ms/f`)** launch / **`51.81–55.29 FPS` (`18.09–19.30 ms/f`)** densest 10-car pack -> **`57.87–61.15 FPS` (`16.35–17.28 ms/f`)** as pack spreads; 1:1 race clock verified (`00:09.61` -> `00:14.96` in `tools/phase4_2x_16x9_52.png` / `58.png`).
    - **Regression & Fallback**: `MSAE_ASPECT=4:3 MSAE_RES_SCALE=1` (`tools/phase4_1x_4x3_err.txt`, `tools/phase4_1x_4x3_52.png`), `MSAE_RES_SCALE=3 MSAE_ASPECT=16:9` (`tools/phase4_3x_16x9_52.png`), and `MSAE_GS_BACKEND=cpu` (`tools/phase4_cpu_err.txt`, `tools/phase4_cpu_52.png`) all verified clean.
- **Input & Rumble (Universal Controller Support — DONE & VERIFIED)**:
  - Implemented `ps2_pad_host` (`PS2Recomp/ps2xRuntime/src/lib/ps2_pad_host.h/cpp`) dynamically loading `SDL2.dll` (GameController + HIDAPI for Xbox, DualShock 4, DualSense, Nintendo Switch Pro/Joy-Con, and generic DirectInput/HID controllers, plus optional `gamecontrollerdb.txt`) with automatic Windows XInput (`xinput1_4`/`1_3`/`9_1_0`) and Raylib fallbacks, hot-plug Ports 1–2, physical button-position mapping, radial stick deadzones, analog L2/R2 pressure, and always-on keyboard merging on Port 1 (`ps2_pad.cpp`).
  - Wired PS2 DualShock 2 dual-motor actuator protocol in `Kernel/Stubs/Pad.cpp` (`scePadInfoAct` `PAD_ACTFUNC`/`PAD_ACTSUB`/`PAD_ACTSIZE`/`PAD_ACTCURR`, `scePadSetActAlign`, `scePadSetActDirect`) driving `SDL_GameControllerRumble` / `XInputSetState` (3s keep-alive for sustained rumble) and hooked `ps2_pad_host::init/poll/shutdown` in `ps2_runtime.cpp`.
  - Verified in 70s run (`tools/pad_rumble_test_err.txt`, `tools/pad_rumble_test_68.png`): `[pad] SDL2 GameController subsystem active`, `SetActAlign port=0/1 align=[00 01 ff ff ff ff]`, and live `SetActDirect` rumble commands (`large=140 -> 0`) during gameplay at 50–61 FPS.
- **Step 5 — Gameplay Bug Fixes (Physics, Vanishing Cars, Ghosting/Splitting, FMV Flicker, Audio Looping — DONE & VERIFIED)**:
  - **Bug 1A (Vehicle Physics "Butter on Ice")**: Fixed `COP1_S_SQRT` (`SQRT.S fd, ft`) in `PS2Recomp/ps2xRecomp/src/lib/fpu_translator.cpp` (used `fs`/`$f0` instead of `ft` across 974 sites in 95 files) and `COP1_S_CVT_W` (`FPU_TRUNC_W_S`), fixed `translateVU_VRSQRT` numerator (`vu_translation_helpers.cpp`), `scePadInfoMode` `0x79` pressure mode + `data[16..19]` byte order (`Pad.cpp`/`ps2_pad.cpp`), and secondary thread `vu0_vf[0]` init (`EeScheduler.cpp`). Regenerated all 7,572 guest files.
  - **Bug 1B (Vanishing Vehicle Chassis & VU0/Loading Stability)**: Added `if (dst == m_state.vf[0]) return;` in `VU1Interpreter::applyDest` (`PS2Recomp/ps2xRuntime/src/lib/vu/ps2_vu1_core.cpp`) so x64 VU1 JIT `execUpper` fallbacks targeting `vf0` cannot corrupt hardwired `(0,0,0,1)` into invalid coordinates (`0x80000000`); restricted x64 JIT in `VU1Interpreter::run` to `m_unit == Unit::VU1` (eliminating the loading small-block `host heap OOM` cascade seen with VU0 JIT active + `vf[0]` guarded); added rate-limited OOM diagnostics to first-fit `hostHeapAlloc` (`main.cpp`).
  - **Bugs 2 & 3 (Ghosting, 2× Splits/Streaking, White Triangles, FMV Flicker)**: Fixed five root causes in `PS2Recomp/ps2xRuntime/src/lib/gs/gs_gl_backend.cpp`:
    - `GetOrUploadTexture`: return `bestFbo->scaledWidth`/`scaledHeight` for `outActualW`/`H` so `uActualTexSize` matches `resScale >= 2` RTT textures (fixes 2× horizontal split & vertical barcode streaking on transitions/cards).
    - `UploadVramRectToColorTarget` & `ExecuteLocalToLocal`: save/enable/restore `glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE)` around `glBlitFramebuffer` (prevents `fbmsk` from blanking `ipum` FMV or `LocalToLocal` blits).
    - `canonicalColorPsm` (`CT24->CT32`, `CT16S->CT16`) in `GetOrCreateColorTarget`, `BindFbo`, and `ExecuteLocalToLocal` (plus creating missing `dst` color FBOs in `LocalToLocal`).
    - `ResolveDisplayTexture`: match FBOs by `freshGen = max(lastGpuWriteGen, lastVramWriteGen) >= dispDirtyGen`, and gate `lastWrittenMainFbp` fallback on `dispDirtyGen == 0ull` so VRAM-only frames (`ipum`/loading) use `UploadFallbackDisplayFrame`.
    - `FboEntry::needsVramResync` + `pageSpansOverlap` in `MirrorVramWriteToFramebuffers` + `resyncFboFromVram` before consuming/drawing/displaying overlapped FBOs.
    - Verified clean across `t=14s..42s` transitions at `2x` (`tools/fix23_2x_t*.png`) and `1x` (`tools/fix23_1x_t*.png`).
  - **Bug 4 (1s SPU2 Music Looping)**: Added SPU2 `IRQA`, `IRQINFO`, `ENDX` clear, IOP IRQ `0x09` dispatch, and `Spu2Voice::lsaxWritten` guard in `PS2Recomp/ps2xIOP/src/emulator/core/iop_memory.cpp` and `iop_emulator.cpp`.
  - **Festival Race-Selection White Overlay & Progressive Output (`ps2_vu1_jit.h`, `ps2_vu1_jit.cpp`, `gs_gl_backend.cpp`, `gs_cpu_backend.cpp`)**:
    - Added `fltMax`/`negFltMax` constants in `Vu1JitConsts` (`ps2_vu1_jit.h`), pre-input and post-add `[-FLT_MAX, +FLT_MAX]` SSE clamping around `MADDAbc` (`sp <= 0x0Bu`) in `ps2_vu1_jit.cpp` so padding `0xFFFFFFFF` (`-NaN`) qwords behave like `fastNorm()` (`±FLT_MAX * 0.0f = 0.0f`) instead of reaching `FTOI4` (`0x80000000`), and extended `forceUpperFallback` lookback (`k <= i` + branch `target..target+3`).
    - Disabled interlacing by default in both `gs_gl_backend.cpp` (`RenderPresent`) and `gs_cpu_backend.cpp` (`Present`/`PresentFromLocalMemory`), keeping optional `MSAE_INTERLACE=1` opt-in.
  - **Verified Release Suites**:
    - `30 FPS / 1x / 16:9` (`tools/final_30_err.txt`, `final_30_t44/56/68/76.png`): `CRASH=0`, `OOM=1` (benign `0x1a3ef0`), `cull[scissor]=181–4,328`, all cars visible & gripping cleanly.
    - `60 FPS / 2x / 16:9` + Audio (`tools/final_60_err.txt`, `final_60_t20/52/72.png`): `CRASH=0`, `OOM=1`, **`47.23–61.20 FPS`** in race, crisp `ipum` title & 2× boost race visuals, Core 1 music streaming (`[spu2:c1:dma] #176`, `dmaBytes=3,626,880`, alternating `loop=0x02808 <-> 0x04808`).
    - Post-fix Festival + 80s Race + CPU checks: clean `PACK IT UP, PACK IT IN` progressive rendering at `2x` (`tools/final_fest_2x_37.png`) and `1x` (`tools/final_fest_1x_35.png`, `final_fest_1x_36.png`), 80s race (`tools/final_fix_err.txt`, `final_fix_52.png`, `final_fix_72.png`: `35.01–41.88 FPS` start / `45.97–61.24 FPS` open track, `raceEc=0`), and `MSAE_GS_BACKEND=cpu` (`tools/final_fix_cpu_err.txt`, `final_fix_cpu_12.png`: `29.98–30.35 FPS`, `cpuEc=0`).
- **Step 6 — 60 FPS Optimization Pass (VU1/VU0 JIT & OpenGL/RenderThread — DONE & VERIFIED)**:
  - **VU1 JIT Inline Flags & Narrowed `MADDAbc` Clamp (`ps2_vu1_jit.cpp`)**: Narrowed `MADDAbc` `[-FLT_MAX, +FLT_MAX]` clamp to non-`vf0` inputs (`XMM0`/`XMM1`), excluded `MAX`/`MINI` from `isFmacFlagProducingUpper`, restricted fast-mode MAC-only reader lookback to the single most recent FMAC producer, and added `emitUpdateMacStatusFlags` inline (`fbUp`: `2.30–2.73M/2s -> 0`).
  - **VU0 JIT Re-Enabled (`ps2_vu1_jit.cpp`, `ps2_vu1_core.cpp`)**: Added 32-pair `eBit` sticky `status` lookback and `emitSanitizeXmm` operand sanitization for `codeSize == 0x1000u` VU0 microcode, dropping `vu0` from `393.2–429.3 ms / 2s` (`~5.04 ms/f`) to **`74.4–97.8 ms / 2s` (`~0.83–0.98 ms/f`)** with `OOM_COUNT=1`, `CRASH_COUNT=0`.
  - **Host Allocator (`main.cpp`)**: Profiled `hostHeapAlloc`/`hostHeapFree` under `MSAE_PERF_DETAIL=1` (`0.00–0.54 ms` over `2.1–15.5s` windows, `< 0.01 ms/f`, ~0 calls in-race); left first-fit `std::map` intact and reverted instrumentation.
  - **RenderThread & OpenGL (`gs_gl_backend.cpp`)**: Bumped `clutCache` LRU (`64 -> 512`) with `O(1)` `clutCacheIndex`, promoted `RtStateCache` to persistent `Impl` member (skipping false invalidation on non-local `BeginTransfer` and duplicate `glBindFramebuffer`/`glViewport` after `BindFbo`), reused `mirrorReadFbo`/`mirrorDrawFbo` in `ExecuteLocalToLocal`, removed blocking `glGet*`/`glIsEnabled` queries, and added exact `ALPHA_1` blend parity (`isHardwareBlendSupported` + extra `ApplyBlendState` hardware equations + `uShaderBlend`/`uAlphaParams`/`uAlphaFix`/`uFpsmisCt24` shader fallback reusing `dateCopyTex` for `c == 1` `Ad / 128.0`, `fix > 128` like `(1,2,2,2 fix=195)` and `(0,2,2,1 fix=255)`, `PABE` non-lerp, and non-hardware `(a,b,d)` combinations). Verified zero FPS regression (`tools/bfix_noprof_err.txt`: `60.18 FPS` launch, `54.71–59.18 FPS` 3 dense pack windows, 18 consecutive `59.99–60.89 FPS`) and CPU A/B visual parity (`tools/bfix_gl54.png` vs `bfix_cpu54.png`, `tools/bfix_gl68.png` vs `bfix_cpu80.png`, `tools/bfix_gl31.png`). RenderDoc (`tools/opt_after_rdoc.xml` vs `tools/opt_base_rdoc.xml`): in-frame chunks `18,377 -> 11,607`, `glBindFramebuffer` `45 -> 18`, `glTexSubImage2D` `9,260 -> 4,462` (`256x1` CLUT `3,981 -> 138`), `glPixelStorei` `326 -> 78`, `glReadPixels=0`.
  - **VU1 JIT Dynamic Pinning & Loop Branch Layout (`ps2_vu1_jit.cpp`)**: Added backward-loop-weighted dynamic top-10 `VF` (`XMM6..XMM15`) + top-2 `VI` (`RSI`/`RDI`) pinning and out-of-line `ColdBudgetExit`/`ColdCondBudgetExit` stubs (`pc=0x1c28` `1.62–1.68 -> 1.46–1.47 ns/cyc`, total VU1 `1.21–1.23 ns/cyc`).
  - **Final Verified Benchmarks (`MSAE_TARGET_FPS=60 MSAE_RES_SCALE=2 MSAE_ASPECT=16:9`)**: Unprofiled (`tools/opt_pass4_noprof_err.txt` vs baseline `tools/opt_base_noprof_err.txt`) improved Launch `50.42 -> 57.93 FPS` (`19.83 -> 17.26 ms/f`), dense 10-car pack **`33.42–41.41 -> 47.74–55.16 FPS` (`24.15–29.92 -> 18.13–20.95 ms/f`)**, open track `59.07–60.86 FPS` (`16.43–16.93 ms/f`), clean `2x 16:9` screenshots (`tools/opt_final_fest30.png`, `opt_final_fest.png`, `opt_final_race52.png`, `opt_final_race70.png`, `opt_final_race73.png`), and `MSAE_GS_BACKEND=cpu` sanity check (`29.90–30.02 FPS`, `0` crashes).
- **Audio**:
  - Live 48 kHz 16-bit stereo SPU2 synthesis streamed through Raylib `AudioStream` (`48` ADPCM voices: 2 cores × 24 voices via `LIBSD.IRX` + `STREAM.IRX`, `2048`-frame stream buffer) with atomic 32-bit MMIO, one-shot `IRQA`/`IRQINFO`/`ENDX` IRQ `0x09`, `SSA`/`LSAX` `lsaxWritten` protection, 48 kHz hardware `ADSR1`/`ADSR2` envelopes (with `adsr1 == 0u` -> `0x00FFu` fallback and immediate `KON` `ENVX` step) + `0..0x7FFF` `ENVX`/`VOLXL`/`VOLXR` readback, fixed & sweep `VOL`/`MVOL` (`Spu2VolState`), `VMIXL`/`VMIXR`/`MMIX` dry-mix gating, hardware `Core 0 -> Core 1` routing via `C1_MMIX`/`C1_AVOL`/`C1_MVOL`, `0.40f` linear bus headroom + smooth stereo-linked envelope-following peak limiter (fixing in-race 10–30 Hz Core 1 music chopping: `spikes_16k` `23 -> 0`, `spikes_8k` `8,632 -> 3`, 10–40 Hz `mod_10_40_pow` `-81.1%` in 120 FPS Async), deferred final-block playback, 2-point linear pitch interpolation, and voice-steal de-clicking (`iop_memory.cpp`, `ps2_runtime.cpp`).
  - *Simplifications*: SPU2 hardware reverb effects are not implemented yet.
- **Step 11 — Pacer Deadlock Fix, Real-Time Timer Hook, Native `qsort` & Native SSE2 Vehicle Skinning (DONE & VERIFIED)**:
  - Fixed RenderThread/GameThread pacer deadlock in `ps2_runtime.cpp` (moved `glDrainActiveOnRenderThread()` check ahead of `!capElapsed`), eliminating 200 ms `4.78 FPS` stalls (`sync(dup=0 drop=0 to=0)` in race).
  - Replaced `0x2A8DD8` (`GetTimerSystemTime`) with real-time 147.456 MHz BUSCLK `hostGetTimerSystemTime` (`MSAE_REALTIME_TIMER=0` opt-out) so physics `dt` stays 1:1 below `MSAE_MAX_FPS`; fixed `play_msae_2x_60fps.bat` (`MSAE_RES_SCALE=2`).
  - Added Card 3 native `qsort` (`0x299E38` -> `hostQsort`) and Card 4 native SSE2 vehicle skinning (`0x286078`/`0x288718` -> `skinHookA`/`skinHookB` with `nativeSkinA_2870D0`, `nativeSkinB_2893B0`, `nativeSkinB_289770`, default-ON with `MSAE_SKIN_NATIVE=0` kill switch).
  - Verified (`MSAE_AUTOPAD=1 MSAE_MAX_FPS=120 MSAE_RES_SCALE=2 MSAE_ASPECT=16:9`, 85s runs, `strayCount=0`):
    - `MSAE_SKIN_DIFF=1` (`logs/skin_diff4_err.log`): `A=50,724`, `B1=18,306`, `B2=20,131` calls (`16,430,938` verts), `gt1(pos=0 norm=0)`, `maxPosD=1`, `maxNormD=1`, `wBad=0`, `b3Bad=0`.
    - `MSAE_SKIN_AUDIT=1` (`logs/skin_native_audit.log` vs `logs/skin_audit.log`): skinning time dropped from `61.80–161.77 ms / 2s` (avg `115.55`) to **`5.53–12.38 ms / 2s`** (avg **`9.26`**, ~12.5x speedup).
    - Clean 120 FPS race benchmark (`logs/skin_native_120fps.log` vs `logs/fix_verify_120fps.log`, last 16 race windows): `min=63.07 avg=76.62 max=102.17 FPS` (`13.27 ms/f`) -> **`min=68.24 avg=81.65 max=111.45 FPS`** (`12.42 ms/f`, `-0.85 ms/frame`).
- **Step 12 — Card 2 VU1 Overlay B HLE, Direct VBO / GPU VS HLE / Native Strips / UBO Batching, Decomp EE Modules & MSVC PGO (DONE & VERIFIED, 2026-12-02)**:
  - **Card 2 Overlay B Vehicle VU1 HLE (`PS2Recomp/ps2xRuntime/src/lib/ps2_vu1_hle_veh.cpp`, `MSAE_VU1_HLE_CARD2=1`)**: Replaced Overlay B vehicle shaders (`0x2cb8`, `0x2860`) with SIMD/native C++ HLE alongside Overlay A (`ps2_vu1_hle.cpp`, `MSAE_VU1_HLE_KERNEL=1`).
  - **Direct VBO (`MSAE_DIRECT_VBO=1`) -> Native `GL_TRIANGLE_STRIP` (`MSAE_DIRECT_STRIP=1`) -> True GPU Vertex-Shader HLE (`MSAE_GPU_VU1_HLE=1`)**:
    - Skips VU1 RAM GIF packing/unpacking (`glSubmitDirectVbo` -> `glSubmitDirectTriStrip` -> `glSubmitGpuVu1Chunk` in `gs_gl_backend.cpp`/`.h`).
    - Added persistent 8 MiB EBO (`buildPs2TriStripIndices` with primitive restart `0xFFFFFFFFu`), 16 MiB raw VU1 VBO + 8 MiB `Vu1BatchBlock` UBO (`binding 1`, 128 batches/block), persistent `GsStateBlock` UBO (`binding 0`, `MSAE_GL_UBO_STATE=1`), `kGsVu1VertexShader` / `gsVu1Program` moving MVP + divide-by-W + STQ + clipW fog onto the GPU, and `glMultiDrawArrays` / `glMultiDrawElements` batching (`MSAE_GL_MULTIDRAW=1`). Fixed persistent VBO half-buffer wrap alignment (`if (needBytes <= half) vboCursor = half;`) and `0x0c38`/`0x1368` ADC annotation onto `GpuVu1RawVertex`.
    - Verified via Tracy (`3,960,976` `gs_SubmitGpuVu1Chunk` calls, `128.12–142.47 FPS`) and RenderDoc (`0` GL/API errors, `543` `glDrawElements(GL_TRIANGLE_STRIP)` on `gsVu1Program` with `GsStateBlock`/`Vu1BatchBlock` UBO bindings).
  - **Decompiled Native C++ EE Modules (`msae_recomp/src/runtime/decomp/`)**: Added AVX2/wide-SIMD collision (`msae_collision.cpp`, `0x264B30`), `msae_camera.cpp`, `msae_culling.cpp`, `msae_postfx.cpp`, `msae_render_buckets.cpp`, `msae_audio_3d.cpp`, `msae_reverb.cpp`, `msae_voice_mixer.cpp`, `msae_music_stream.cpp`, `msae_frame_pacing.cpp`, `msae_vehicle_skin.cpp`, and `msae_sound_bank.cpp` (12 modules total), plus `MSAE_GFX_ENHANCE=1` visual enhancements (FOV/draw-distance/AF16x/motion-blur-off enhancements) and `play_msae_3x_180fps_optimized.bat`.
    - *(Boot stalls in `BUCKETS`, `VOICES`, and `MUSIC` were subsequently resolved in Step 14 (`d3c127c`); `MSAE_DECOMP_ALL=1` is now default-ON.)*
  - **Profiling Pass & MSVC PGO (`2026-12-02`)**:
    - Added 1024-entry L1 texture/CLUT bind cache (`HwRgbaL1Entry` + `rtClutEpoch` + `hostRgbaCacheEvictGen`) in `GetOrUploadHwRgbaTexture` (`gs_gl_backend.cpp`), cached `FboEntry` page spans (`spanStartPage`/`spanPages`) + deferred `PendingUploadDirty` / `FlushPendingUploadTransferDirty()` in `ExecuteUploadImage`, fast-path `resolveFastScratchOrRdramPtr` for `LoadSpecial`/`StoreSpecial` in `ps2_runtime.cpp`, and 4-wide SSE2 SoA `0x0c38` guard-band clip fast path + SIMD `GpuVu1RawVertex` pack in `ps2_vu1_hle.cpp`.
    - Added `MSAE_PGO_MODE=OFF|GEN|USE` (`/LTCG:PGI` -> `/LTCG:PGO`) in `msae_recomp/CMakeLists.txt`; trained a 90s race (`msae_recomp!1.pgc` = `2,647,504` B) and relinked `msae_recomp.exe` (`18,371/18,371` functions, `104,006,033,527` instructions optimized).
    - **Verified Results (`3x` res, `180 FPS` cap, `MSAE_AUTOPAD=1`, `MSAE_PERF=1`)**: `ps2x_tests.exe` (`MSAE_GS_BACKEND=cpu`) `393` passed / `72` pre-existing failures (`465` total, `0` new failures, all `PS2VU1` HLE/DirectVBO/Card2 & `PS2AsyncVif1` tests passing); pre-PGO `122.75–143.38 FPS` -> **Post-PGO `127.50–143.63 FPS`** (`136.08–143.55 FPS` over the final 10 steady in-race 2s windows, menu/intro `xfer` down to `2.9–3.7 ms`, in-race `[gs_gl.blend]` `texBind=112.4–216.3 ms`).
- **Step 13 — Frame Pacing Half-FPS Fix, GL Post-Processing (SMAA/FSR1) & Self-Updating WPF Launcher (`518deb7`, DONE & VERIFIED)**:
  - Fixed capped FPS delivering ~half frame rate (`ps2_frame_pacing.h/cpp`: `vblankHz = targetFps * MSAE_VBLANKS_PER_FRAME`, default `2`, ceiling `720 Hz`); added `MSAE_VSYNC`, `MSAE_SHOW_FPS`, `MSAE_AUTO_FRAMESKIP`, and `MSAE_MAX_FRAMESKIP`.
  - Added SMAA (`1x..4x`) & FSR 1.0 (`EASU`/`RCAS`) OpenGL post-processing (`gs_gl_postprocess.h/cpp`, `shaders/*.glsl`, `MSAE_AA_MODE`, `MSAE_FSR_MODE`, `MSAE_FSR_SHARPNESS`).
  - Added .NET 8 WPF `MotorStormLauncher` (`launcher/`) with `UpdateTierClassifier`, `AutoUpdaterService` (including `LauncherChanged` + `dotnet publish` + temp `.cmd` swap self-update), `BuildPipelineService`, `ToolchainBootstrapper`, `Iso9660Extractor`, **30/30** passing unit tests, and standalone `launcher/publish/MotorStormLauncher.exe`.
- **Step 14 — Full 12-Module Decomp, 6-Part Optimization Pass, MultiStream HLE Fix, Default-ON Promotions, PGO Retrain & Texture Artifact Fix (`d3c127c`, `0622c93`, `1a2c2d1`, DONE & VERIFIED)**:
  - Fixed `kRdramMask = PS2_RAM_MASK` (`msae_decomp_common.h`, `d3c127c`) so `MSAE_DECOMP_ALL=1` runs all 12 decomp modules end-to-end with `0` `MSAE_DECOMP_DIFF=1` mismatches.
  - Added `UploadContentCacheEntry` + `fboSpanMinPage`/`fboSpanMaxPage` early-exit with `kPageCount` wraparound guards (`gs_gl_backend.cpp`), SSE2 `runEnvMap2270` & `prepareGpuVu1VehiclePass` (`ps2_vu1_hle_veh.cpp`), inlined `0x2BAAD0`/`0x28A288`/`0x289E68`/`0x2BABF8` + insertion/LSD radix sort (`msae_render_buckets.cpp`, `msae_frame_pacing.cpp`), and SSE2 Z16S zero-count (`msae_postfx.cpp`).
  - Fixed `MSAE_MULTISTREAM_HLE=1` (`ps2_multistream_hle.cpp` + `RPC.cpp` `multiStreamBind` gated on `runtime == nullptr`, fixing `0x600000` race-load jump; kept opt-in default-OFF).
  - Promoted `MSAE_DECOMP_ALL=1` and `MSAE_ASYNC_VIF1=1` to default-ON; disabled `MSAE_VRAM_RESIDENCY` cross-ring-half bypass by default (`1a2c2d1`) to fix stale/swapped vehicle & shadow textures; updated `LauncherConfig.cs` to apply all 12 decomp flags.
  - Retrained MSVC PGO (`msae_recomp!1.pgc` = `2,785,232` B, `18,742/18,742` functions optimized) and verified 78s live race (`MSAE_MAX_FPS=180`, `MSAE_RES_SCALE=2`, `16:9`, default flags): **`150.20–162.92 FPS`** (`dup=0`, `drop=0`, zero `[watchdog]`/`0x600000` errors), up from `99.21–120.34 FPS`.
- **Step 15–16 — Camera Enhancements, Dynamic Directional Shadows & HQ Vehicle Reflections (`302a524`, DONE & VERIFIED)**:
  - Added 3 decompiled EE modules (`msae_camera_ctrl.cpp`, `msae_lighting.cpp`, `msae_shadows.cpp` — 15 total): framerate-independent smoothing & shake (`MSAE_CAM_SMOOTH=1`), smooth 360° Right-Stick orbit (`MSAE_CAM_ORBIT=1`), smooth close-range FOV & wall-clearance ramp, live sun direction & ambient color, and blob-shadow isolation (`MSAE_DECOMP_SHADOWS=1`).
  - Added `gs_shadow_bridge.h` 3D GPU geometry streams (`MSAE_VU1_HLE_WORLD=1`), directional shadow-map pass + deferred screen-space shadow receiver pass + PCF filtering (`MSAE_DYNAMIC_SHADOWS=1`) with flicker fix, and toggleable High-Quality Vehicle Reflections (`MSAE_HQ_REFLECTIONS=1|0`: per-pixel clear-coat Fresnel, bicubic envmap filtering, live sun glints + launcher toggle).
- **Step 17 — Working PS2 Save/Load & Launcher Save File Management (`9216257`, DONE & VERIFIED)**:
  - Fixed `sceMcSync(1, 0, 0)` deferral (`g_mcSyncDeferCount=1`) and `O_WRONLY | O_CREAT` `"wb"` overwrite truncation in `MemoryCard.cpp`, hooked unstubbed `0x295760` (`sceMcRead`) in `main.cpp`, and unified `io.mcRoot` (`MSAE_MC_DIR` / `saves/mc0`).
  - Added `SaveManagerService.cs` + Save Files card in `MotorStormLauncher` (list with `icon.sys` Shift-JIS/ASCII title decoding, Export Selected/All `.zip`, Import `.zip` with zip-slip protection or raw PS2/mc0 folder, Backup/Restore/Delete with automatic `pre_import`/`pre_delete` backups in `saves/backups/`, active-game lock).
  - Verified live Boot 1 (`BESCES-555730000` creation: 11,000 B save + 28,744 B `static.ico` + 964 B `icon.sys`) + Boot 2 (clean `sceMcRead` reload), `MSAE_DECOMP_DIFF=1` (0 mismatches), and **42/42** `MotorStormLauncher.Tests`.
- **Step 18 — Native Keyboard & Mouse Menu/UI (`msae_menu_ui`) & RMB Car Camera Orbit (DONE & VERIFIED)**:
  - Added `ps2_mouse_host` (`PS2Recomp/ps2xRuntime/include/runtime/ps2_mouse_host.h`, `src/lib/ps2_mouse_host.cpp`) polling Raylib mouse & cursor modes (`Normal`/`Hidden`/`Locked`) strictly on `RenderThread` with GS viewport coordinate mapping (`gs_gl_backend.cpp`, `ps2_runtime.cpp`).
  - Disabled Raylib's default `KEY_ESCAPE` exit key via `SetExitKey(KEY_NULL)` (`ps2_runtime.cpp`) and added context-aware keyboard bindings in `ps2_pad.cpp`:
    - **Menus**: `W/A/S/D` + Arrows -> D-pad, `Enter`/`KP_Enter`/`Space`/`X` -> Cross/Start, `Backspace`/`C`/latch-guarded `Escape` -> Circle, `PageUp`/`PageDown` -> L1/R1, plus time-based (`65 ms`/`50 ms`) mouse click/wheel pulse merging.
    - **In-Race Car Driving**: `W`/`Up` Throttle (`R2`), `S`/`Down` Brake/Reverse (`L2`), `A`/`D` & `Left`/`Right` smooth analog steering (`lx` + D-pad), `Left Shift`/`X` Boost (`Cross`), `Space`/`Z`/`KP_0` Handbrake (`Square`), `Q`/`E` Ram (`L1`/`R1`), `C`/`V`/`KP_1` Camera (`Triangle`), `B` Look Back, `H`/`F` Horn (`Circle`), `R`/`Tab` Reset (`Select`), `Escape`/`Enter` Pause (`Start`, latch-guarded), and `Left Ctrl`/`Left Alt` Bike/ATV Pitch (`ly`).
  - Added 16th decompiled EE module `msae_menu_ui.h`/`.cpp` (`0x1C57D0`, `0x1CC260`, `0x1CC8F8`, `0x1CC680`, `0x1CD5B8`, `0x1C5338`, `0x1C5018`, `0x1CE490`) capturing per-item GS hitboxes from `$gp - 0x24B4` for mouse hover/click/wheel navigation (`MSAE_DECOMP_MENU_UI=1`, `MSAE_MENU_KM=1`, wired in `LauncherConfig.cs`).
  - Added RMB-hold left-right car camera orbit (`stepMouseOrbitState` in `msae_camera_ctrl.cpp`, `MSAE_MOUSE_ORBIT_SENS`, `MSAE_MOUSE_ORBIT_INVERT`).
  - Verified `MSAE_DECOMP_DIFF=1` (0 `menuui`/`camctrl` mismatches), 55s live run (`119.80–120.63 FPS`, `dup=0 drop=0`), and **45/45** `MotorStormLauncher.Tests`.

---

## 3. Build & Run Commands (Fast Incremental Workflow)

### Incremental Rebuild (~15–20 seconds for GS `.cpp` edits)
As long as headers included by `msae_recompiled` (`ps2_memory.h`, `ps2_runtime.h`, `gs_frontend.h`) are not modified:
```powershell
cmake --build PS2Recomp\out\build --config Release --target ps2_runtime -j 16; if ($LASTEXITCODE -eq 0) { cmake --build msae_recomp\build --config Release --target msae_recomp -j 16 }
```
(Add `ps2_iop` alongside `ps2_runtime` if editing IOP files.)

### Regenerate Recompiled Guest C++
**Only** run this when adding `entry_points`, jump tables, or patches to `msae_recomp/recomp.toml`. **Must run with CWD = `msae_recomp`** so relative paths in `recomp.toml` resolve properly:
```powershell
Push-Location msae_recomp; ..\PS2Recomp\out\build\ps2xRecomp\Release\ps2_recomp.exe recomp.toml; Pop-Location
```

### Run the Game & Launcher
```powershell
.\launcher\publish\MotorStormLauncher.exe
# Or run directly:
.\msae_recomp\build\Release\msae_recomp.exe .\game_data\SCES_555.73
```
Launcher build, tests & single-file publish:
```powershell
dotnet build launcher\MotorStormLauncher.csproj -c Release; if ($LASTEXITCODE -eq 0) { dotnet test launcher\tests\MotorStormLauncher.Tests\MotorStormLauncher.Tests.csproj -c Release }; if ($LASTEXITCODE -eq 0) { dotnet publish launcher\MotorStormLauncher.csproj -c Release -r win-x64 --self-contained true -p:PublishSingleFile=true -o launcher\publish --nologo }
```
Or double-click:
- `play_msae_3x_180fps_optimized.bat` — **Recommended**: 3x internal OpenGL, 180 FPS target, 16:9 Hor+ widescreen, borderless fullscreen, AsyncVIF1 + GPU VU1 HLE (A+B) + Direct Strip/UBO/MultiDraw + safe native decomp modules (`COLLISION`, `CAMERA`, `CULLING`, `POSTFX`, `AUDIO3D`, `REVERB`), all debug logging disabled.
- `play_msae_2x_60fps.bat` / `play_msae_2x_120fps.bat` / `play_msae_3x_120fps_enhanced.bat` — alternative resolution/cap presets.

### Unit Tests & MSVC PGO Build
```powershell
# Run runtime/VU1 unit tests (CPU backend)
Push-Location PS2Recomp; $env:MSAE_GS_BACKEND='cpu'; .\out\build\ps2xTest\Release\ps2x_tests.exe; Pop-Location

# MSVC PGO workflow (instrumented run requires Hostx64\x64\pgort140.dll on PATH, graceful WM_CLOSE to flush .pgc)
cmake -S msae_recomp -B msae_recomp\build -DMSAE_PGO_MODE=GEN -DMSAE_ENABLE_TRACY=OFF
cmake --build msae_recomp\build --config Release --target msae_recomp -j 16
# ... run training session (~90s MSAE_AUTOPAD=1) and close cleanly so Release\msae_recomp!1.pgc is written ...
cmake -S msae_recomp -B msae_recomp\build -DMSAE_PGO_MODE=USE -DMSAE_ENABLE_TRACY=OFF
cmake --build msae_recomp\build --config Release --target msae_recomp -j 16
```

### Environment Variables & Diagnostics
- `MSAE_GS_BACKEND=gl|cpu` — Select GS rasterizer (`gl` default; `cpu` selects `GSCpuBackend` ground-truth fallback).
- `MSAE_ASPECT=16:9|4:3` — Display aspect & PS2 OSD widescreen config (`16:9` default Hor+ widescreen `1280x720`; `4:3` preserves `640x448`).
- `MSAE_RES_SCALE=1|2|3|4` — Internal OpenGL FBO/RBO resolution multiplier (`1` default, clamped to `1..4`).
- `MSAE_WINDOW_MODE=windowed|borderless|fullscreen` — Host window presentation mode (`F11` cycles, `Alt+Enter` toggles).
- `MSAE_INTERLACE=1` — Re-enables interlacing field-line bobbing in `RenderPresent` / `GSCpuBackend` (disabled by default for progressive output across all `MSAE_RES_SCALE` values).
- `MSAE_TARGET_FPS=30|60` — Frame-limiter target (`30` default; `60` unlocks the game's `0x2841e0` 30 FPS alarm while preserving 1:1 `COP0.Count` speed).
- `MSAE_MAX_FPS=<n>` — Host pacer frame-rate cap (e.g., `120` or `180` for high-refresh benchmarks).
- `MSAE_REALTIME_TIMER=1|0` — Real-time 147.456 MHz BUSCLK timer hook (`0x2A8DD8`; default ON, `0` disables).
- `MSAE_SKIN_NATIVE=1|0` — Card 4 native SSE2 vehicle skinning/morph hooks (`0x286078`/`0x288718`; default ON, `0` falls back to guest/VU0).
- `MSAE_SKIN_DIFF=1` / `MSAE_SKIN_AUDIT=1` — In-process differential comparison (`orig` vs SSE2) and per-kernel timing breakdown for `0x286078`/`0x288718`.
- `MSAE_VU1_HLE_KERNEL=1|0` — Card 1A native SSE2 VU1 Overlay A (`0x1b40`/`0x1c28`) leg HLE (`ps2_vu1_hle.cpp`; default ON, `0` disables and falls back to x64 VU1 JIT).
- `MSAE_VU1_HLE_CARD2=1|0` — Card 2 Overlay B vehicle VU1 (`0x2cb8`/`0x2860`) HLE (`ps2_vu1_hle_veh.cpp`; keep unset/clear legacy Pass-2 flags `MSAE_VU1_HLE`, `MSAE_VU1_HLE_CULL`, `MSAE_VU1_HLE_EMPTY` to avoid corrupted strips).
- `MSAE_DIRECT_VBO=1|0` / `MSAE_GPU_VU1_HLE=1|0` / `MSAE_DIRECT_STRIP=1|0` — Persistent mapped GPU VBO bypass (`glSubmitDirectVbo`), GPU VS vertex-shader HLE (`glSubmitGpuVu1Chunk` / `gsVu1Program`), and native `GL_TRIANGLE_STRIP` + primitive restart (`glSubmitDirectTriStrip` / `buildPs2TriStripIndices`).
- `MSAE_GL_UBO_STATE=1|0` / `MSAE_GL_MULTIDRAW=1|0` — Persistent `GsStateBlock` UBO (`binding 0`) and `glMultiDrawArrays`/`glMultiDrawElements` batching in `gs_gl_backend.cpp`.
- `MSAE_DECOMP_ALL=1|0` — Master toggle for all 16 native C++ decompiled EE modules (`msae_recomp/src/runtime/decomp/`, incl. `CAMERA_CTRL`, `LIGHTING`, `SHADOWS`, `MENU_UI`; **default ON**, `0` disables; individual `MSAE_DECOMP_<MODULE>=0|1` overrides). `MSAE_DECOMP_DIFF=1` verifies parity against lifted guest functions.
- `MSAE_MENU_KM=1|0` — Native keyboard & mouse menu hover/click/wheel interaction (`msae_menu_ui.cpp`; default ON, auto-disabled when `MSAE_AUTOPAD=1` or `MSAE_DECOMP_DIFF=1`).
- `MSAE_VU1_HLE_WORLD=1|0` / `MSAE_DYNAMIC_SHADOWS=1|0` / `MSAE_HQ_REFLECTIONS=1|0` — 3D world/vehicle GPU geometry streams, directional shadow-map + deferred receiver pass, and per-pixel vehicle clear-coat Fresnel + sun glints (`LauncherConfig` sets `MSAE_HQ_REFLECTIONS`).
- `MSAE_CAM_SMOOTH=1|0` / `MSAE_CAM_ORBIT=1|0` / `MSAE_MOUSE_ORBIT_SENS=0.0045` / `MSAE_MOUSE_ORBIT_INVERT=0|1` — Framerate-independent chase-camera smoothing/shake, smooth 360° Right-Stick orbit, and RMB-hold mouse orbit (`msae_camera_ctrl.cpp`).
- `MSAE_VRAM_RESIDENCY=1|0` — Cross-ring-half VRAM residency bypass in `msae_render_buckets.cpp` (**default OFF** — enabling it causes stale/swapped textures due to double-buffered `vramRing` overwriting pages before GS draw).
- `MSAE_MULTISTREAM_HLE=1|0` — MultiStream V7.1 RPC command parser/state-shadowing HLE (`ps2_multistream_hle.cpp`; **default OFF**).
- `MSAE_GFX_ENHANCE=1` / `MSAE_FOV_SCALE` / `MSAE_DRAW_DIST_SCALE` / `MSAE_EXPOSURE_BIAS` / `MSAE_BLOOM_SCALE` / `MSAE_ANISO` / `MSAE_MOTION_BLUR=0` — Decomp visual enhancements (16x AF, 1.1x FOV, 1.5x draw distance, radial ghosting disable in `play_msae_3x_180fps_optimized.bat`).
- `MSAE_AA_MODE=off|smaa1x|smaa2x|smaa3x|smaa4x` / `MSAE_FSR_MODE=off|easu|rcas` / `MSAE_FSR_SHARPNESS=<0..1>` — OpenGL post-processing (`gs_gl_postprocess.cpp`).
- `MSAE_VSYNC=1|0` / `MSAE_SHOW_FPS=1|0` / `MSAE_SKIP_INTRO=1` / `MSAE_VBLANKS_PER_FRAME=<1..4>` / `MSAE_AUTO_FRAMESKIP=1|0` / `MSAE_MAX_FRAMESKIP=<0..8>` — Host vsync, FPS overlay, boot intro skip, VBlank-per-frame multiplier (default `2`), and bounded auto-frameskip.
- `MSAE_VU1_HLE_DIFF=1` — In-process differential parity verifier running HLE alongside x64 VU1 JIT and checking kick counts/addresses, GS ring payload bytes, exit PC, and `vi[0..15]`.
- `MSAE_ASYNC_VIF1=1|0` — Run VIF1 DMA chains (unpack + VU1 + GS submit) on a worker thread overlapping the EE (**default ON**, `0` disables). `MSAE_VIF1_STATS=1` prints `[vif1stats]` / `[vif1async]` kick, IRQ and wait breakdowns.
- `MSAE_ASYNC_GIF=1|0` — Async RenderThread raw-GIF packet & upload offload (`1` default when using GL backend).
- `MSAE_FRAME_BACKPRESSURE=1|0` — 1-frame-in-flight guest-to-RenderThread backpressure in `onFrameSwap()` (default ON, `50 ms` timeout, bypassed when `MSAE_AUTO_FRAMESKIP=1`; `0` disables).
- `MSAE_SYNC_STOREIMG=1` — Forces synchronous RenderThread drain inside `GS::consumeLocalToHostBytes` instead of 1-frame-latency async buffer reuse.
- `MSAE_AUTOPAD=1` — Automated controller input to navigate menus into the race (`sec 8..23`: Cross+Start; `sec < 65`: Cross; `sec >= 65`: R2+Cross).
- `MSAE_RUMBLE=1|0` / `MSAE_RUMBLE_GAIN=1.0` / `MSAE_STICK_DEADZONE=0.12` / `MSAE_CONTROLLER_DB=<path>` / `MSAE_PAD_LOG=1` / `MSAE_INPUT_LOG=1` — Universal controller, DualShock 2 dual-motor rumble, and timestamped button/axis transition logging (`+BTN`/`-BTN`/`ANALOG`, sticks, L2/R2 pressures) for issue replay.
- `MSAE_FPS_LOG=1` / `MSAE_PERF_DETAIL=1` / `MSAE_VU1_PROF=1` — Logs per-2s `[fps]`, `[gs_gl]`, and per-PC `[vu1:prof]` breakdowns to stderr.
- `MSAE_VU1_DUMP=1` — Dumps loaded VU1 microcode (`tools/vu1_code_1c28.bin`) and logs `[gs:storeimg]` readbacks.
- `MSAE_RDOC_CAPTURE_SEC=54` — Triggers an in-app RenderDoc frame capture at the given elapsed second (`ps2_runtime.cpp`).
- `MSAE_AUDIO_LOG=1` / `MSAE_AUDIO_DIAG=1` / `MSAE_AUDIO_WAV=<base>` / `MSAE_DEBUG_LOG=1` / `MSAE_PC_HEARTBEAT=1` / `MSAE_DMA_LOG=1` / `MSAE_SHIM=1` / `MSAE_TRACE=1` — Subsystem logs (`MSAE_AUDIO_DIAG`/`WAV` captures SPU2 `[audio-diag]` telemetry and multi-stem 48 kHz WAVs + `_peaks.csv`, analyzed via `tools/analyze_audio_diag.py`).
- `MSAE_CD_IMAGE=<path>` — Overrides the auto-detected `.iso` path.
- `MSAE_MC_DIR=<path>` / `MSAE_MC_LOG=1` — Overrides Memory Card 1 (`mc0`) directory (defaults to `<workspace>/saves/mc0`, passed by launcher) and enables `stderr` `[MC]` operation logging.

### RenderDoc Capture & XML Export
```powershell
& 'C:\Program Files\RenderDoc\renderdoccmd.exe' capture -d c:\Users\Admin\Documents\MotorStormAEPS2Recomp -c c:\Users\Admin\Documents\MotorStormAEPS2Recomp\tools\gl_race_capture -w c:\Users\Admin\Documents\MotorStormAEPS2Recomp\msae_recomp\build\Release\msae_recomp.exe
& 'C:\Program Files\RenderDoc\renderdoccmd.exe' convert -f tools\gl_race_capture_capture.rdc -o tools\gl_race_capture.xml -c xml
```

### Window Capture Note
- `CopyFromScreen` fails in non-interactive/headless sessions (`The handle is invalid`); use `PrintWindow(hWnd, hdc, 2)` (`PW_RENDERFULLCONTENT`) against the `msae_recomp` `MainWindowHandle` for reliable screenshots of the OpenGL window.

---

## 4. Architecture & Modified Files Map

### `PS2Recomp/ps2xRuntime/` — Hardware OpenGL GS Backend (`gs_gl_backend`)
- **`include/runtime/gs/gs_gl_backend.h` & `src/lib/gs/gs_gl_backend.cpp`**:
  - Async producer-consumer SPSC ring buffers (`cmdRing`, `vtxRing`, `stateRing`, `uploadRing`) plus `32 MiB` raw-GIF byte ring + `131,072`-entry descriptor ring (`TryEnqueueRawGif`, `TryEnqueueRawGifNativeUpload`, `TryEnqueueRawGifClear`, `DrainRawGifOnRenderThread` single-pass snapshot drain with `1024`-descriptor cooperative slices in `DrainPendingWorkOnRenderThread` and deferred `ResetGlStateForHostOnRenderThread`); `Sync(Finish/Reset)`, `TextureFlush()`, and `LocalToLocal` remain non-blocking.
  - Producer-side primitive expansion + `glTrySubmitPackedTriStrip`, scissor & degenerate triangle culling, lazy `LoadClut` emission, and cross-packet draw coalescing.
  - Persistent coherent mapped VBO/EBO/UBO rings (`glBufferStorage` + dual-half `glFenceSync` with wrap-alignment fix) and `glMapBufferRange` fallback: 16 MiB `vu1Vbo`, 8 MiB `ebo` (`buildPs2TriStripIndices` with primitive restart `0xFFFFFFFFu`), 8 MiB `vu1BatchUbo` (`Vu1BatchBlock`, binding `1`), and `stateUbo` (`GsStateBlock`, binding `0`, `MSAE_GL_UBO_STATE`), plus `glMultiDrawArrays`/`glMultiDrawElements` (`MSAE_GL_MULTIDRAW`) and `glSubmitDirectVbo`/`glSubmitDirectTriStrip`/`glSubmitGpuVu1Chunk`.
  - 1024-entry direct-mapped L1 texture/CLUT cache (`HwRgbaL1Entry` / `rtClutEpoch` / `hostRgbaCacheEvictGen`) in `GetOrUploadHwRgbaTexture`, 256-entry `UploadContentCacheEntry` payload-hash dedup in `ExecuteUploadImage`, cached `FboEntry::spanStartPage`/`spanPages` + `fboSpanMinPage`/`fboSpanMaxPage` O(1) early-exit with `kPageCount` wraparound guards, and `PendingUploadDirty` / `FlushPendingUploadTransferDirty()` deferring VRAM mirror work until transfer completion.
  - **`include/runtime/gs/gs_gl_postprocess.h`, `src/lib/gs/gs_gl_postprocess.cpp`, `src/lib/gs/shaders/*.glsl`**: SMAA (`1x..4x`) and FidelityFX FSR 1.0 (`EASU`/`RCAS`) OpenGL post-processing passes (`MSAE_AA_MODE`, `MSAE_FSR_MODE`, `MSAE_FSR_SHARPNESS`).
  - **`include/runtime/gs/gs_shadow_bridge.h`**: 3D world/vehicle GPU geometry streams, live sun/ambient state, dynamic directional shadow-map + deferred receiver pass, and HQ vehicle reflection controls.
  - OpenGL 3.3 Core GS ubershader (`gsProgram` + GPU-transform `gsVu1Program` / `kGsVu1VertexShader`) with `MSAE_RES_SCALE=1|2|3|4` scaling across FBO color/depth targets, `glViewport`, `glScissor`, `dateCopyTex`, VRAM mirror blits (`mirrorUploadTex`), and `uRttScale` post-process sampling.
  - GPU FBO + `GL_DEPTH_COMPONENT32F` RBO cache keyed by `FBP`/`ZBP` (`partial-band resyncFboFromVram` so adjacent texture uploads do not overwrite live RTTs), GPU `ExecuteLocalToHost` FBO + depth (`Z32`/`Z24`/`Z16`/`Z16S` via `l2hDepthReadFbo`) downsample, 8-entry keyed `l2hCache` + mutex-protected `glTryConsumeLocalToHostAsync`, raw-GIF cursor drain up to latched `targetWrite` before `RenderPresent`, `RtStateCache::pabe` tracking, full `uAlphaParams`/`uAlphaFix`/`uFpsmisCt24` shadow-cache reset in `RtStateCache::invalidateTarget()` + `wasUniformsValid` tracking in `ExecuteDrawPreloaded` (fixing stale `uAlphaParams` on `alpha=0x58` `Cs*Ad+Cd` fullscreen passes), clamped `fetchTexel` + `TEXA` on RTTs, `uPreScaleSrcMode` (`As`/`FIX > 128` hardware blending) + uncoalesced `uShaderBlend` (`!isHardwareBlendSupported` + non-lerp `pabe`), `GL_R8UI`/`GL_RGBA8` dirty-page texture cache, LRU CLUT cache, `GL_TEXTURE4` upload unit isolation (`GetOrUploadClut`/`GetOrUploadTexture`), and `[gs_gl]` perf logging.
- **`include/runtime/gs/gs_backend.h`, `include/runtime/gs/gs_frontend.h`, `src/lib/gs/gs_frontend.cpp`**:
  - Added `SupportsDirectHostPresent()` / `RenderDirectHostPresent(...)` (latching target + `glGetRawGifWriteCursor()` and calling `glDrainRawGifUpToOnRenderThread()` before present), `createDefaultRasterBackend()` (`MSAE_GS_BACKEND`), `m_presentSourceMutex`, and async PATH1/PATH3 raw-GIF offload + async `uploadImageNative` (`MSAE_ASYNC_GIF`), skipping per-packet `PrivRegWrite privWrites[64]` zero-init in `processGIFPacket`.
- **`src/lib/ps2_runtime.cpp`, `src/lib/Kernel/Syscalls/Helpers/Runtime.h` & `CMakeLists.txt`**:
  - Sets default `InitWindow` dimensions (`1280x720` for `16:9`, `640x448` for `4:3`), CPU fallback aspect, and PS2 OSD `screenType` (`ensureOsdConfigInitialized()` for `MSAE_ASPECT=16:9|4:3`).
  - Flushes Raylib batch (`rlDrawRenderBatchActive()`), calls `m_gs.renderDirectHostPresentation(GetScreenWidth(), GetScreenHeight())`, and runs a bounded cooperative `glDrainActiveOnRenderThread()` check + deferred `glResetStateForHostOnRenderThread()` inside the pacer loop alongside 1-frame-in-flight `onFrameSwap()` backpressure (`noteHostPresentLatch` / `waitForGuestFrameTick`, `MSAE_FRAME_BACKPRESSURE=1|0`) so GameThread cannot flood the raw-GIF ring or starve `SwapBuffers()`/`PollInputEvents()`.
  - Fast `dispatchGuestBranch` path inlining `g_ps2RecompiledFunctionTable[slot]` lookup for calls, gating `pushDispatchPc`, throttling `s_cop0RefreshSeq` (`4095`), fast-filtering timer wait PCs, and relaxing stop flag loads; added RenderDoc `MSAE_RDOC_CAPTURE_SEC` trigger.
  - Fast-path `Load8`/`16`/`32`/`64`/`128` & `Store8`/`16`/`32`/`64`/`128` via `resolveFastScratchOrRdramPtr` for Scratchpad and direct/uncached/KSEG RDRAM aliases before C++ EH / DMAC drain.
- **`src/lib/ps2_pad_host.h`, `ps2_pad_host.cpp`, `ps2_pad.cpp`, `Kernel/Stubs/Pad.cpp`**:
  - Dynamic `SDL2.dll` GameController + HIDAPI backend with Windows XInput & Raylib fallbacks, hot-plug Ports 1–2, analog L2/R2 trigger pressure (`data[17]`/`data[19]`), Port 1 keyboard merge, and DualShock 2 dual-motor rumble (`scePadInfoAct`, `scePadSetActAlign`, `scePadSetActDirect`).
- **`include/runtime/ps2_vu1_hle.h`, `src/lib/ps2_vu1_hle.cpp`, `src/lib/ps2_vu1_hle_veh.cpp`, `src/lib/vu/ps2_vu1_jit.h`, `ps2_vu1_jit.cpp`, `ps2_vu1_core.cpp`**:
  - Card 1A Overlay A (`0x1b40`/`0x1c28`) SSE2/GPU leg HLE (`tryRunOverlayALeg`, hashing `[0x0000..0x1FB0)` to stay immune to leftover Overlay B bytes in `0x2000..0x3488`; 4-wide SSE2 SoA `0x0c38` guard-band clip fast path, SIMD `GpuVu1RawVertex` pack, default ON via `MSAE_VU1_HLE_KERNEL=1|0` with `MSAE_VU1_HLE_DIFF=1` and `0x0e60` / `(vi04 & 0x20)` JIT fallbacks).
  - Card 2 Overlay B (`0x2cb8`/`0x2860`) vehicle VU1 HLE (`ps2_vu1_hle_veh.cpp`, `MSAE_VU1_HLE_CARD2=1`) with SSE2 `runEnvMap2270` & `prepareGpuVu1VehiclePass`, submitting raw GPU VU1 strip chunks directly when `MSAE_GPU_VU1_HLE=1`. Kept out of `ps2_vu1.h` so `ps2_runtime` edits skip rebuilding `msae_recompiled`.
  - **`include/runtime/ps2_frame_pacing.h` & `src/lib/ps2_frame_pacing.cpp`**: `MSAE_MAX_FPS`/`MSAE_TARGET_FPS` pacing with `vblankHz = targetFps * MSAE_VBLANKS_PER_FRAME` (default `2`) and bounded `MSAE_AUTO_FRAMESKIP`.
  - **`include/runtime/ps2_multistream_hle.h`, `src/lib/ps2_multistream_hle.cpp`, `src/lib/Kernel/Syscalls/RPC.cpp`**: MultiStream V7.1 (`0x80000800`) RPC parser/state-shadowing (`MSAE_MULTISTREAM_HLE=1`, `kRdramMask = PS2_RAM_MASK`), with live runtime passthrough to `STREAM.IRX` and `multiStreamBind` in `RPC.cpp` gated on `runtime == nullptr`.
  - x64 JIT enabled for both `VU1` (`0x4000u`) and `VU0` (`0x1000u`, with operand sanitization & 32-pair `eBit` sticky `status` lookback) with unconditional MXCSR Round-Toward-Zero (`0x6000u` / `FE_TOWARDZERO`) across `VU1Interpreter::run()`: pinned `ACC` (`XMM5`), backward-loop-weighted dynamic top-10 `VF` (`XMM6..XMM15`) + top-2 `VI` (`RSI`/`RDI`), out-of-line `ColdBudgetExit`/`ColdCondBudgetExit`/`ColdDivZero` stubs, compile-time `vi == 0` direct `[R12 + disp]` `LQ`/`SQ`/`ILW`/`ISW` fast paths, inline MAC/status flag update (`emitUpdateMacStatusFlags`), narrowed non-`vf0` `MADDAbc` `[-FLT_MAX, +FLT_MAX]` SSE clamp, direct `Vu1JitContext::fastXgkick` dispatch, and `MSAE_VU1_PROF=1` / `MSAE_VU1_DUMP=1` diagnostics.

### `msae_recomp/src/runtime/` & `launcher/` (Host Layer, Decomp Modules, PGO & Launcher)
- **`msae_recomp/CMakeLists.txt` & `play_msae_3x_180fps_optimized.bat`**: Added `MSAE_PGO_MODE=OFF|GEN|USE` (`/LTCG:PGI` / `/LTCG:PGO` with `/PGD:$<TARGET_FILE_DIR:msae_recomp>/msae_recomp.pgd`), Release Tracy markers (`MSAE_ENABLE_TRACY=OFF`), and the optimized 3x 180 FPS launcher preset.
- **`msae_recomp/src/runtime/decomp/`**: 16 native C++ decompiled EE modules registered via `msae_decomp_init.cpp` (all enabled by `MSAE_DECOMP_ALL=1`, default ON): `msae_collision.cpp` (`0x264B30` AVX2/wide-SIMD collision), `msae_camera.cpp` (Hor+ `16:9`/`21:9`/`32:9`/`auto` ultrawide projection, frustum & guard-band planes), `msae_camera_ctrl.cpp` (smoothing, shake, 360° right-stick & RMB-hold mouse orbit, smooth close-range FOV), `msae_lighting.cpp` (live sun/ambient), `msae_shadows.cpp` (blob-shadow isolation), `msae_culling.cpp`, `msae_postfx.cpp` (SSE2 Z16S zero-count), `msae_render_buckets.cpp` (inlined `0x2BAAD0`/`0x28A288` + insertion/LSD radix sort), `msae_frame_pacing.cpp` (inlined `0x289E68`/`0x2BAAD0`/`0x2BABF8`), `msae_vehicle_skin.cpp`, `msae_sound_bank.cpp`, `msae_audio_3d.cpp`, `msae_reverb.cpp`, `msae_voice_mixer.cpp`, `msae_music_stream.cpp` (MultiStream playback, `UMDMusic` track metadata cache, Pause-Menu preview keep-alive, & custom soundtrack FSM integration), `msae_custom_music.cpp` (FFmpeg multi-format streaming decoder + Raylib `AudioStream`), and `msae_menu_ui.cpp` (native keyboard + mouse hover/click/scroll menu UI + native Pause Menu Music Player widget).
- **`launcher/`**: .NET 8 WPF `MotorStormLauncher` (`LauncherConfig.cs`, `SaveManagerService.cs`, `AutoUpdaterService.cs`, `UpdateTierClassifier.cs`, `BuildPipelineService.cs`, `ToolchainBootstrapper.cs`, `Iso9660Extractor.cs`, `WorkspaceLocator.cs`, `MainWindow.xaml.cs`, `tests/MotorStormLauncher.Tests/` incl. `SaveManagerServiceTests.cs`) with Save File Management (`.zip`/folder export/import, backup/restore/delete), HQ Reflections toggle, full optimization flag preset, and automatic launcher self-rebuild + swap restart.
- **`msae_recomp/src/runtime/main.cpp`** (`io.mcRoot` via `MSAE_MC_DIR` / `saves/mc0`, plus active function replacements via `PS2Runtime::replaceFunction`):
  - **`0x233010`, `0x233348`, `0x233880` (`hostHeapAlloc` / `hostHeapFree`)**: Host first-fit free-list allocator over guest region `[0x398890, 0x1F8D570)`.
  - **`0x241EA8` (`boundedStreamWaitCheck`)**: Safety bound (`8` polls) on MultiStream stereo pre-buffer state polling (`0x241778`/`0x12FDB8`).
  - **`0x25E5E0` (`hostDecodeIpuFrame`)**: Replaces guest `ipum` frame decoding using FFmpeg `AV_CODEC_ID_IPU` + `libswscale`.
  - **`0x295760` (`ps2_stubs::sceMcRead`)**: Hooks unstubbed `sceMcRead` called by `sub_0025F760` so save file reads from `mc0` succeed.
  - **`0x2A7870`, `0x2A78E8` (`hostSifFreeIopHeap`)**: Routes unstubbed `sceSifFreeIopHeap` wrapper calls to `ps2_stubs::sceSifFreeIopHeap`.
  - **`0x2A8DD8` (`hostGetTimerSystemTime`)**: Returns real-time 147.456 MHz BUSCLK ticks (`MSAE_REALTIME_TIMER=0` opt-out) so physics `dt` remains 1:1 below `MSAE_MAX_FPS`.
  - **`0x299E38` (`hostQsort`)**: Card 3 native `std::sort` fast path for render buckets (`0x23E0A8`), forwarding other comparators to lifted `qsort`.
  - **`0x286078` (`skinHookA`) & `0x288718` (`skinHookB`)**: Card 4 native SSE2 vehicle skinning/morph hooks (`nativeSkinA_2870D0`, `nativeSkinB_2893B0`, `nativeSkinB_289770`; `MSAE_SKIN_NATIVE=0` kill switch, `MSAE_SKIN_DIFF=1`, `MSAE_SKIN_AUDIT=1`).

### `msae_recomp/recomp.toml`
Custom indirect `JALR` `entry_points`: `sub_00247970`, `sub_002B7908`, `sub_002B7960`, `sub_002B79D0`, `sub_002B7A50`.

### `PS2Recomp/` Other Key Modified Files
- **`ps2xIOP/src/emulator/core/iop_memory.cpp`**: Address-sorted first-fit gap reuse in `IopMemory::allocate()` / `maxFreeMemory()`; 48-voice `Spu2Synth` (atomic `readReg32`/`writeReg32`, one-shot `IRQA`, `SSA`-reset `lsaxWritten`, 48 kHz `ADSR1`/`ADSR2` with `adsr1 == 0u` -> `0x00FFu` fallback and immediate `KON` `ENVX` step, `Spu2VolState` sweep & `0..0x7FFF` `VOLXL`/`VOLXR`/`ENVX` readback, `VMIXL`/`VMIXR`/`MMIX` voice dry-mix gating, hardware `Core 0 -> Core 1` routing via `C1_MMIX`/`C1_AVOL`/`C1_MVOL`, `0.40f` linear bus headroom + smooth stereo-linked envelope-following peak limiter `limiterGain`, `endPending` final block completion, linear pitch interpolation, voice-steal de-click, default-OFF `MSAE_AUDIO_DIAG`/`MSAE_AUDIO_WAV` diagnostics with unlocked disk I/O), conditional `STATX` DREQ bit, and relaxed read guard before `exchange` in `consumeActiveSpu2IrqHelper()`.
- **`ps2xIOP/src/emulator/imports/iop_cdvd.cpp`**: ISO9660 `searchCdImage` LSN resolution matching `readSectors()`.
- **`ps2xRuntime/src/lib/Kernel/EeScheduler.cpp`, `ps2_memory.cpp`, `ps2_vif1_interpreter.cpp`**: Synchronous `INTC_VIF1` immediate dispatch, `EeScheduler::checkpointDue` inlined cycle accounting (`8192`-cycle device flush threshold, relaxed atomics, throttled `cop0Count()` / `publishSnapshot()`, `8192`-cycle `processPendingEvents()` flush guard), `g_gifFqcDirty` guard in `advanceEeTimers`, direct stack-local `VIF1` chain dispatch, `+16u` zero-initialized RDRAM tail pad, `translateMainRamFast` in `tryProcessScratchpadDma()` (`fromSPR`/`toSPR`), and specialized `vl == 0` `UNPACK` (`components == 1|2|3`) + SSE2 `V2-16`/`V4-8`/`V4-16` paths.
- **`ps2xRuntime/include/ps2_runtime_macros.h`, `include/runtime/ps2_address.h`, `include/ps2_runtime.h`, `include/ps2_tracy.h`, `CMakeLists.txt` & `msae_recomp/src/runtime/ee_sampler.cpp`**: `PS2_FORCEINLINE` (`__forceinline`) hot EE helpers, `_mm_cvtsi128_si32`/`si64`, `±0.0f` `ps2_fnormal` fast path, `Ps2Read*Inline`/`Ps2Write*Inline` Scratchpad fast paths, `addr < PS2_IO_BASE` fast guard in `Ps2IsSpecialAddress`, Release `/arch:AVX2 /GS- /Qspectre-` (`msae_recompiled` with `/fp:precise` and without `/GL`) + `/GL /LTCG` (`ps2_runtime`, `msae_recomp`), and opt-in Tracy `0.15.0` (`MSAE_ENABLE_TRACY`, `MSAE_EE_SAMPLE=1`, `MSAE_ENABLE_PDB=ON`).
- **`ps2xRuntime/src/lib/Kernel/Stubs/GS.cpp`, `IPU.cpp`, `MemoryCard.cpp`, `Syscalls/System.cpp`, `ps2xTest/src/ps2_runtime_io_tests.cpp`**: `sceGsExecLoadImage` & `sceGsExecStoreImage` (`sbp = vram_addr`) fixes, `sceIpuInit` cleanup, `sceMcSync(1,0,0)` deferral (`g_mcSyncDeferCount=1`), `O_WRONLY|O_CREAT` `"wb"` truncation, `MSAE_MC_LOG=1` + unit tests, and `0x01FF0000` heap limit.

---

## 5. Critical Constraints & Pitfalls (Read Before Editing!)

1. **NEVER hand-edit files in `msae_recomp/src/recompiled/`**. Always add `entry_points`, jump tables, or patches in `msae_recomp/recomp.toml` and regenerate with `ps2_recomp.exe` from `msae_recomp/`.
2. **NEVER modify the original `.iso`** in the workspace root.
3. **Avoid modifying PCH/shared headers (`ps2_memory.h`, `ps2_runtime.h`, `gs_frontend.h`)** unless necessary — keeping edits inside `gs_gl_backend.cpp` keeps Release rebuilds to ~15–20 seconds.
4. **Never `#include <windows.h>` in files that include `raylib.h`** (Win32 symbol collisions).
5. **Preserve `gs_cpu_backend.cpp` intact** behind `MSAE_GS_BACKEND=cpu` as the ground-truth reference backend.
6. **PowerShell 5.1 syntax**: Do not use `&&`. Use `; if ($LASTEXITCODE -eq 0) { ... }`.
7. **SPU2 `STATX` (`0x1F900344` / `0x1F900744`)**: Only assert `0x80` (`DREQ`) when `ATTR` DMA mode (`0x30`) is active.
8. **`ps2_recomp.exe` CWD**: Always invoke `ps2_recomp.exe` with CWD = `msae_recomp/`.
9. **Do NOT enable `MSAE_VRAM_RESIDENCY=1` by default**: Skipping re-uploads across double-buffered `vramRing` halves lets the next ring flip overwrite VRAM pages before the GS executes the draw, causing stale/swapped vehicle and shadow textures.
10. **`MSAE_MULTISTREAM_HLE=1` bind & reply safety**: Never allow `multiStreamBind` in `RPC.cpp` to bypass `PS2IopTransport::canBindRpc` when `runtime != nullptr`, and never suppress `STREAM.IRX` replies in live runtime (otherwise race-load jumps to `0x600000`).

---

## 6. Next Concrete Steps (In Priority Order)

1. **Reduce remaining `texBind` (`112–216 ms / 2s`, `81k–146k` binds/2s)**:
   - Track `GL_TEXTURE0` bound texture ID in `RtStateCache` (`gs_gl_backend.cpp`) so repeated same-texture draws elide redundant `glBindTexture` / `glActiveTexture` driver calls.
2. **Reduce in-race `upImg` (`279–361 ms / 2s`) & `xfer` (`141–319 ms / 2s`, `mirror[calls=556–795]`)**:
   - Profile which in-race VRAM uploads/copies trigger `MirrorVramWriteToFramebuffers` (`ExecuteLocalToLocal` or single-chunk `UploadImage` writes to FBO targets) and coalesce/elide redundant GPU readback or mirror blits.
3. **Implement SPU2 Hardware Reverb (`iop_memory.cpp`)**:
   - Add `EVOL` / reverb RAM effects alongside the dry stereo SPU2 mixer.
4. **Expose 3D depth buffer to `gs_gl_postprocess.cpp`**:
   - Pass the 3D scene depth buffer + camera projection (`nearZ`, `farZ`, `fovY`) from `msae_camera.cpp` before the HUD ortho pass (`0x2520A8`) to enable SSAO and native HDR bloom/tone mapping.
