# MotorStorm: Arctic Edge (PAL `SCES_555.73`) — Graphics & Audio Decompilation Roadmap

This document is the master index and prioritized Part 2 implementation queue for clean-room C++ decompilation and modern enhancement of the **Graphics / Renderer** and **Audio / Music** pipelines in **MotorStorm: Arctic Edge (PS2 PAL, `SCES_555.73`)**.

Companion behavioral specifications:
- [`docs/GRAPHICS_PIPELINE_SPEC.md`](GRAPHICS_PIPELINE_SPEC.md) — Camera/FOV, culling/spatial/LOD, render buckets, post-processing/sunflare/auto-exposure, and Card 2 VU1 vehicle shader suite (`0x24c0`, `0x2860`, `0x2cb8`, `0x2b40`, `0x2928`, `0x31b0`).
- [`docs/AUDIO_PIPELINE_SPEC.md`](AUDIO_PIPELINE_SPEC.md) — MultiStream V7.1 SIF RPC (`STREAM.IRX`), music streaming, Core 0 sound banks, 3D positional SFX/Doppler/panning, category mixer, and SPU2 reverb environment zones.
- [`VU1_1C28_SPEC.md`](../VU1_1C28_SPEC.md) — Reference Card 1 specification for VU1 Overlay A (`0x1b40` / `0x1c28`).

> **Clean-Room Policy**: All specifications describe observable contracts (addresses, ABI signatures, struct field offsets, mathematical formulas, state machines, and hardware/RPC protocols) without embedding game binaries or verbatim copyrighted assembly dumps. Every Part 2 native rewrite MUST ship behind an env-gated differential verifier (`MSAE_*_DIFF=1`) and standalone unit tests before being enabled by default.

---

## 1. End-to-End Graphics / Renderer Pipeline

```mermaid
flowchart TD
    A["Frame Tick & 30 FPS Alarm\n0x2841e0 / 0x284208"] --> B["Camera, Aspect & Projection\n0x24A730 -> 0x252160 -> 0x248F70\n0x248E18 / 0x248CD8 / 0x280938"]
    B --> C["Spatial Lookup & Visibility Culling\n0x26C480 (3D Grid) / 0x253448 (OBB Frustum)\n0x264B30 (Collision/Mesh) / 0x202E08 (OBB Proj)"]
    C --> D["Render Bucket Population & Sorting\n0x23E6E0 (Material Key 0x23E0A8)\n0x23E870 (Opaque F2B 0x23E118)\n0x23E710 (Trans B2F 0x23E0D8)"]
    D --> E["Bucket Dispatch & Material State\n0x23E988 -> 0x281830 (GS Stage)\n0x282168 (VIF1 UNPACK) / 0x289E88+0x289FF0 (VRAM Cache)"]
    E --> F["Geometry Submission (VIF1 / DMA1)"]
    F --> G1["VU1 Overlay A (Terrain/World)\n0x1b40 / 0x1c28 (Card 1 HLE)"]
    F --> G2["VU1 Overlay B (Vehicles)\n0x24c0 -> 0x2860 / 0x2b40 / 0x2cb8\n(4-Dir + Point Light + Chrome EnvMap)"]
    F --> G3["Vehicle Rigid & Skinning Prep\n0x286078 (0x2870D0) / 0x288718 (0x2893B0, 0x289770)"]
    G1 --> H["GS Rasterization & PATH3 Tex Upload\n0x27FA00 (INTC_VIF1) -> gs_gl_backend"]
    G2 --> H
    G3 --> H
    H --> I["Post-Processing & Readbacks\n0x21AF80 (16x16 Z16S Sun Occlusion sbp=0x2000)\n0x217F28 (256x128 CT16 RTT sbp=0x2800)\n0x2172F8 (BT.601 Auto-Exposure Meter)\n0x217728 (ALPHA_1 1,2,2,2 Fullscreen Exposure)\n0x218F00 / 0x19F398 (Sun Flares)"]
    I --> J["2D HUD & Boost Overheat Fan\n0x1ADCD0 / 0x1A2190 (VU0 SinCos 0x2BD1F0)"]
    J --> K["VSync & Double-Buffer Present\n0x249B80 -> sceGsSyncV / sceGsSwapDBuffDc"]
```

---

## 2. End-to-End Audio / Music Pipeline

```mermaid
flowchart TD
    A["Per-Frame Audio Update\n0x240528"] --> B["3D Emitter Solver\n0x242730 (Dist, Power Rolloff, Cone,\nVU0 vcallms 0x0000 Equal-Power Pan,\n343.3 m/s Doppler + 2-Tap Smooth)"]
    A --> C["Music Stream State Machine\n0x12FDB8 -> 0x241778 / 0x241848 / 0x241EA8\n(UMDMusic.PS2_MUSICLIST_MAIN + PAK Offset/Size)"]
    A --> D["Voice Pool & Category Mixer\n0x330638 (44 SFX Voices 0..0x2B)\n0x346C78 (10 Categories) + Bus Scales\nVoice Stealing qsort 0x23FCF8 -> 0x242078"]
    A --> E["Environment Reverb Trigger\n0x132C04 (Zone Bit 6) -> 0x240C18\nZone 0 Open Snow (HALL 0x0666)\nZone 1 Tunnel/Ice Cave (ROOM 0x0CCC)"]
    F["Sound Bank Loader\n0x23FAE0..0x23FBC0 (IOP Heap + DMA +\n0x23FB88 sceSifFreeIopHeap)"] --> G
    B --> G["EE MultiStream V7.1 Batch Builder\n0x2554B8 / 0x255648 / 0x2554E0 -> 0x256F70"]
    C --> G
    D --> G
    E --> G
    G --> H["SIF RPC SID 0x00012345\n0x251ED8 -> sceSifCallRpc"]
    H --> I["IOP STREAM.IRX\nrpcFunc 0: 0x9CE0 (118-Cmd Jump Table 0x00..0x75)\nrpcFunc 1: 0x13460 (Async 256 KiB File/PAK Stream)\nReverb Setup: 0xB790 (10 SD_REV_MODE Presets)"]
    I --> J["IOP LIBSD.IRX (16 Imported Exports)\nsceSdSetParam / sceSdSetSwitch / sceSdSetAddr\nsceSdSetEffectAttr / sceSdVoiceTrans"]
    J --> K["SPU2 Hardware / ps2_audio Host Mixer\nCore 0 (24 SFX + Reverb)\nCore 1 (20 SFX + 4 Dry Music Voices 0x2C..0x2F)"]
```

---

## 3. Ranked Decompilation & Enhancement Queue

Integration target taxonomy:
- **`PS2Runtime::replaceFunction`**: Direct C++ replacement of an EE guest function (same MIPS ABI, bit-exact or verified against guest via `MSAE_*_DIFF=1`).
- **`ps2_vu1_hle`**: Native C++ microprogram HLE invoked from `m_vu1MscalCallback` keyed on VU1 code FNV-1a 64 hash + PC.
- **`gs_gl_backend`**: Host OpenGL/GPU backend pass-tagging and native shader/post-FX intercept.
- **`ps2xIOP` / `ps2_audio`**: Host IOP SIF RPC / MultiStream HLE and native host audio engine (`miniaudio` / OpenAL / custom mixer).

### 3.1 Graphics / Renderer Queue

| Priority (PR Order) | Guest Address(es) | Proposed C++ Module | Role | Complexity | Integration Seam | Modern Enhancements Unlocked |
|---:|---|---|---|---|---|---|
| **G1** (PR 1) | `0x24C0`, `0x2860`, `0x2B40`, `0x2CB8`, `0x2928`, `0x31B0` (VU1 Overlay B) | `ps2_vu1_hle_veh.cpp` | Card 2 VU1 Vehicle Shader Suite (4-dir + point lighting, dual-pass chrome/paint spherical env-map) | Large | `ps2_vu1_hle` | Native GLSL/PBR vehicle shaders, dynamic specular/clearcoat, high-precision normals/UVs, 2–4× speedup on vehicle-heavy races |
| **G2** (PR 2) | `0x248F70`, `0x248E18`, `0x248CD8`, `0x280938`, `0x252160` | `msae_camera.cpp` | Camera projection matrix builder, Hor+ aspect & viewport setup, 6-plane + guard-band frustum builder | Small | `PS2Runtime::replaceFunction` | Custom vertical/Hor+ FOV slider, ultrawide (21:9 / 32:9) without clipping, custom near/far Z precision |
| **G3** (PR 3) | `0x253448`, `0x2537D8`, `0x26C480`, `0x26BC18`, `0x202E08`, `0x32C0BC` | `msae_culling.cpp` | Frustum OBB/sphere visibility test (Card 7), 3D uniform spatial grid query (Card 6), OBB basis projection (Card 10), draw-distance clamp | Medium | `PS2Runtime::replaceFunction` | Extended draw distance (remove 300 m / 100 m clamps), forced high-LOD, zero pop-in at wide FOV |
| **G4** (PR 4) | `0x23E6E0`, `0x23E710`, `0x23E870`, `0x23E988`, `0x281830`, `0x282168`, `0x289E88`, `0x289FF0` | `msae_render_buckets.cpp` | Render bucket sorting/dispatch, GS material stage encoding (Card 8a/8b), VRAM texture cache ring (Card 9a/9b) | Medium | `PS2Runtime::replaceFunction` + `gs_gl_backend` | Render pass tagging (`skybox`/`terrain`/`vehicle`/`transparent`/`hud`), unlimited host texture cache (zero VRAM thrashing), high-res texture replacement |
| **G5** (PR 5) | `0x21AF80`, `0x217F28`, `0x2172F8`, `0x217728`, `0x218F00`, `0x1ADCD0` | `msae_postfx.cpp` | Sun Z16S occlusion readback, 256×128 auto-exposure RTT + BT.601 luminance meter, `ALPHA_1 (1,2,2,2)` exposure pass, lens flares, boost overheat | Medium | `PS2Runtime::replaceFunction` + `gs_gl_backend` | Native HDR tonemapping / ACES bloom, GPU occlusion query (eliminating GS-to-EE stalls), custom sun flare & motion blur, MSAA/FXAA |
| **G6** (PR 6) | `0x264B30` (Card 5), `0x286078`/`0x2870D0`, `0x288718`/`0x2893B0`/`0x289770` | `msae_mesh_skin.cpp` | High-density VU0 mesh/collision kernel (`2,455` VU0 ops) + vehicle rigid geometry & driver/suspension skinning | Large | `PS2Runtime::replaceFunction` | SIMD/AVX2 skinning & collision speedup, high-frame-rate (60/120 FPS) interpolation hooks |
| **G7** (PR 7) | `0x2841E0`, `0x284208`, `0x249B80` | `msae_frame_pacing.cpp` | 30 FPS alarm pacing, DMA1/DMA2 sync, VSync & GS double-buffer present | Small | `PS2Runtime::replaceFunction` | Unlocked 60/120 FPS pacing & low-latency frame presentation |

### 3.2 Audio / Music Queue

| Priority (PR Order) | Guest Address(es) | Proposed C++ Module | Role | Complexity | Integration Seam | Modern Enhancements Unlocked |
|---:|---|---|---|---|---|---|
| **A1** (PR 1) | `0x241778`, `0x241848`, `0x241EA8`, `0x12FDB8`, `0x108498` | `msae_music_stream.cpp` | MultiStream music state machine, `UMDMusic.PS2_MUSICLIST_MAIN` lookup, stereo channel pairing (`0x2C..0x2F`), PAK offset/size streaming | Small | `PS2Runtime::replaceFunction` + `ps2_audio` | Native FLAC/OGG/WAV custom soundtrack replacement (bypassing PS2 ADPCM), lossless remix support, seamless looping & crossfades |
| **A2** (PR 2) | `0x242730` | `msae_audio_3d.cpp` | 3D positional emitter solver (distance clamp, power-law rolloff, directional cone, VU0 equal-power pan, 343.3 m/s Doppler) | Small | `PS2Runtime::replaceFunction` + `ps2_audio` | True 3D HRTF / 5.1 / 7.1 surround spatialization using world emitter + listener transforms instead of stereo pan collapse |
| **A3** (PR 3) | `0x240528`, `0x242078`, `0x23FCF8`, `0x346C78[0..9]` | `msae_voice_mixer.cpp` | Per-frame audio tick, 44-voice SFX pool, priority voice stealing, 10-category volume table & bus multipliers | Medium | `PS2Runtime::replaceFunction` + `ps2_audio` | Per-category user mixer (engines, tires, impacts, music, UI, heli), expanded voice count (128+ voices, zero voice stealing), dynamic ducking |
| **A4** (PR 4) | `0x251ED8` (`SID 0x00012345`) + `STREAM.IRX` (`0x9CE0`, `0x13460`, `0xB790`) | `ps2_multistream_hle.cpp` | Full native MultiStream V7.1 IOP SIF RPC HLE (118-command batch parser + async PAK streamer + `LIBSD` bridge) | Large | `ps2xIOP` + `ps2_audio` | Eliminates IOP emulation overhead for audio, unlocks 48 kHz float32 native mixing, fixes PS2 streaming stalls |
| **A5** (PR 5) | `0x240C18..0x240CA8`, `0x132C04`, `STREAM.IRX 0xB790` | `msae_reverb.cpp` | Environment acoustic zone triggers (Zone 0 Open Snow `HALL`, Zone 1 Tunnel/Ice Cave `ROOM`) & SPU2 reverb parameters | Small | `PS2Runtime::replaceFunction` + `ps2_audio` | Modern algorithmic/convolution reverb (smooth crossfade entering tunnels/ice caves, distinct canyon/snow/ice IRs) |
| **A6** (PR 6) | `0x23FAE0..0x23FBC0` (`0x23FB88` `sceSifFreeIopHeap`) | `msae_soundbank.cpp` | Sound bank SPU RAM uploader & sample descriptor table (`0x330628`) | Small | `PS2Runtime::replaceFunction` + `ps2_audio` | Direct host PCM/ADPCM sample bank caching (zero IOP heap churn), optional HD SFX pack overrides |

---

## 4. Recommended Implementation Sequence & Verification Strategy

1. **Highest-Leverage Quick Wins First**:
   - **Graphics PR 1 (`G2` Camera/FOV)** and **Audio PR 1 (`A1` Music Stream)** are small, cleanly bounded, and immediately unlock headline PC features (Custom FOV/Ultrawide + Custom Lossless Soundtrack).
   - **Graphics PR 2 (`G1` Card 2 VU1 Vehicle HLE)** builds directly on the existing Card 1 (`ps2_vu1_hle.cpp` + `MSAE_VU1_HLE_DIFF=1` + `ps2_vu1_tests.cpp`) infrastructure and unlocks the biggest CPU frame-time gain plus PBR vehicle shader hooks.
   - **Audio PR 2 (`A2` 3D Emitter Solver + `A5` Reverb Zones)** is a single pure-math EE function (`0x242730`) plus a 2-state trigger (`0x240C18`), yielding clean bit-exact differential verification and immediate HRTF/convolution reverb hooks.
2. **Differential Verification Standard (`MSAE_*_DIFF=1`)**:
   - Every replaced EE function runs both the guest recompiled function (on snapshotted input state) and the clean-room C++ implementation when its `MSAE_<SUBSYSTEM>_DIFF=1` env var is enabled, asserting output fields within strict ULP/exact tolerances before committing the native result.
   - VU1 Overlay B HLE runs against the live VU1 interpreter via `MSAE_VU1_HLE_DIFF=1`, verifying `vf00..vf31`, `vi00..vi15`, `q0..q98`, XGKICK GIF packet bytes, and `q32` double-buffer cursors.
3. **Standalone Unit Tests**:
   - Pure math & state-machine modules (`msae_camera`, `msae_culling`, `msae_audio_3d`, `ps2_vu1_hle_veh`, `ps2_multistream_hle`) MUST have deterministic CTest unit tests using synthetic inputs (zero copyrighted game assets in tests).
