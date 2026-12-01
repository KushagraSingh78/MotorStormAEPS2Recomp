# MotorStorm: Arctic Edge (PS2) Static Recompilation

Native Windows x64 static recompilation project for **MotorStorm: Arctic Edge (PAL, `SCES_555.73`)**, built on a heavily customized `PS2Recomp` runtime and host layer (`msae_recomp/`).

> **Legal Notice:** This repository contains **clean source code, build configuration, tooling scripts, and documentation only**. No copyrighted game ISO, extracted disc assets (`game_data/`), or machine-generated recompiled game C++ (`msae_recomp/src/recompiled/`) are included. You must supply your own legal copy of *MotorStorm: Arctic Edge* (`SCES_555.73`) to generate the recompiled code and run it.

## Key Features

- **Hardware-Accelerated OpenGL 3.3 Core GS Backend (`GSGlBackend`)**:
  - Async producer-consumer ring buffers + raw-GIF offload (`MSAE_ASYNC_GIF`)
  - `1x`–`4x` internal resolution scaling (`MSAE_RES_SCALE=1|2|3|4`)
  - Native Hor+ `16:9` widescreen (`MSAE_ASPECT=16:9|4:3`) via PS2 OSD config
  - Accurate PS2 `ALPHA_1` hardware + shader blending, progressive output by default, and CPU fallback (`MSAE_GS_BACKEND=cpu`)
- **60 / 120 FPS Unlock & Async VIF1**:
  - Frame-rate target unlocking (`MSAE_TARGET_FPS`, `MSAE_MAX_FPS`) with real-time 147.456 MHz BUSCLK timer hook (`MSAE_REALTIME_TIMER`) so physics stay at 1:1 game speed
  - Optional worker-thread VIF1 DMA/VU1 execution (`MSAE_ASYNC_VIF1=1`)
- **x64 VU0/VU1 JIT + SSE2 HLE & Native Skinning**:
  - x64 JIT for both VU1 and VU0 with dynamic VF/VI register pinning and inline MAC/status flags
  - Differential-verified SSE2 VU1 Overlay A leg HLE (`ps2_vu1_hle.cpp`, `MSAE_VU1_HLE_KERNEL=1`)
  - Native SSE2 vehicle skinning/morph hooks (`0x286078`/`0x288718`, `MSAE_SKIN_NATIVE=1`) and `ipum` FMV decoding via FFmpeg `AV_CODEC_ID_IPU`
- **Live 48-Voice SPU2 Audio & Universal Controller Support**:
  - 48 kHz 16-bit stereo SPU2 ADPCM synthesis streamed over Raylib `AudioStream`
  - Dynamic `SDL2.dll` GameController + HIDAPI, XInput, and Raylib fallbacks with DualShock 2 analog trigger pressure and dual-motor rumble

## Repository Layout

- `PS2Recomp/` — Customized PS2Recomp toolchain (`ps2xRecomp`, `ps2xAnalyzer`, `ps2xRuntime`, `ps2xIOP`)
- `msae_recomp/` — Host wrapper (`src/runtime/`), `CMakeLists.txt`, and `recomp.toml` configuration
- `tools/` — Analysis, disassembly, and capture scripts (`*.py`, `*.ps1`)
- `play_msae_2x_60fps.bat`, `play_msae_2x_120fps.bat` — Launchers for manual play with controller + keyboard
- Documentation: [STATUS.md](STATUS.md), [handoff.md](handoff.md), [CREDITS-PCSX2.md](CREDITS-PCSX2.md), [VU1_1C28_SPEC.md](VU1_1C28_SPEC.md), [TODISSASEMBLE.md](TODISSASEMBLE.md)

## Build & Run (Windows x64 / VS 2022)

1. **Build `PS2Recomp` toolchain & runtime (Release):**
   ```powershell
   cmake -S PS2Recomp -B PS2Recomp/out/build -G "Visual Studio 17 2022" -A x64
   cmake --build PS2Recomp/out/build --config Release -j 16
   ```
2. **Extract your PAL disc (`SCES_555.73`):**
   - Place the unmodified `.iso` in the repository root and extract its disc contents (`SCES_555.73`, `SYSTEM.CNF`, `IRX/`, `FE.PAK`, `MAIN.PAK`) into `game_data/`.
3. **Generate the recompiled guest C++ (must run from `msae_recomp/`):**
   ```powershell
   Push-Location msae_recomp
   ..\PS2Recomp\out\build\ps2xRecomp\Release\ps2_recomp.exe recomp.toml
   Pop-Location
   ```
4. **Build `msae_recomp`:**
   ```powershell
   cmake -S msae_recomp -B msae_recomp/build -G "Visual Studio 17 2022" -A x64
   cmake --build msae_recomp/build --config Release --target msae_recomp -j 16
   ```
5. **Run:**
   - Launch `play_msae_2x_60fps.bat` or `play_msae_2x_120fps.bat`, or run:
     ```powershell
     .\msae_recomp\build\Release\msae_recomp.exe .\game_data\SCES_555.73
     ```

See [STATUS.md](STATUS.md) and [handoff.md](handoff.md) for full architecture notes, environment variables, and milestone history.
