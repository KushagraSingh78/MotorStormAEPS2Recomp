# MotorStorm: Arctic Edge — Windows Launcher

Native WPF (.NET 8) launcher for **MotorStorm: Arctic Edge (PAL / `SCES_555.73`)** static recompilation.

## Features
- **Embedded Artwork**: `Assets/background.jpg` is compiled into the binary as a WPF resource (`pack://application:,,,/Assets/background.jpg`), with no hardcoded machine paths.
- **Zero-Prerequisite Setup & Local Build**:
  - Detects when `msae_recomp.exe` or `game_data/SCES_555.73` is missing beside the launcher.
  - Automatically checks for MSVC C++ Build Tools, CMake, and Git—installing any missing tools (portable CMake fallback + official Visual Studio Build Tools installer) and cloning/downloading the latest `MotorStormAEPS2Recomp` source code into `source/` if not already inside the repo.
  - Validates the user's PAL ISO (`SCES_555.73`) in read-only mode without modifying the original ISO.
  - Extracts `SCES_555.73`, `SYSTEM.CNF`, `IRX/`, `FE.PAK`, and `MAIN.PAK` into `game_data/` beside the launcher.
  - Runs static recompilation (`ps2_recomp.exe recomp.toml`) and builds `msae_recomp` in **Release** mode (`/O2 /Ob2 /Oi /arch:AVX2` + `/GL /LTCG`) with a live progress bar and collapsible build log.
- **Play Mode & Settings (`launcher_config.json`)**:
  - Persists graphics/performance choices to `launcher_config.json` beside the launcher and applies `MSAE_*` environment variables when starting `msae_recomp.exe`.
  - Defaults: `60 FPS`, `2x` Internal Resolution, `16:9` Aspect Ratio, `Borderless` Window Mode, `OpenGL` Backend, Visual Enhancements ON, Async VIF1 ON, Controller Rumble ON, plus the verified safe decomp/HLE flags.

## Build & Run
```powershell
dotnet build launcher\MotorStormLauncher.csproj -c Release
```
Run `launcher\bin\Release\net8.0-windows\MotorStormLauncher.exe` (or publish/copy the Release output beside your workspace root or standalone folder).
