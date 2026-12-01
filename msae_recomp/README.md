# msae_recomp — MotorStorm: Arctic Edge (PS2) static recompilation

Host project for the PS2Recomp-based static recompilation of
`SCES_555.73` (MotorStorm: Arctic Edge, PAL).

## Layout

| Path                  | Contents                                   | Origin        |
| --------------------- | ------------------------------------------ | ------------- |
| `src/recompiled/`     | Generated C++ for every guest function      | `ps2xRecomp`  |
| `src/runtime/`        | Hand-written host layer (entry, config)    | manual        |
| `recomp.toml`         | ps2xRecomp configuration                    | `ps2_analyzer` + manual edits |

`src/recompiled/` is **machine-generated**: never edit it by hand. Regenerate
with the pipeline below.

## Pipeline

```pwsh
# 1. Build the PS2Recomp toolchain (once)
cmake -S ../PS2Recomp -B ../PS2Recomp/out/build -G "Visual Studio 17 2022" -A x64
cmake --build ../PS2Recomp/out/build --config Release

# 2. Analyze the guest ELF (writes recomp.toml)
../PS2Recomp/out/build/ps2xAnalyzer/Release/ps2_analyzer ../game_data/SCES_555.73 recomp.toml

# 3. Recompile (writes src/recompiled/)
../PS2Recomp/out/build/ps2xRecomp/Release/ps2_recomp recomp.toml

# 4. Build & run this project
cmake -S . -B build -G "Visual Studio 17 2022" -A x64
cmake --build build --config Release
./build/Release/msae_recomp.exe [path-to-game_data/SCES_555.73]
```

The original ISO is never modified; game data lives in `../game_data/`.
Progress and current state are tracked in `../STATUS.md`.
