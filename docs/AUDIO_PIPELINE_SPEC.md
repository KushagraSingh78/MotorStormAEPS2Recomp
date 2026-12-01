# MotorStorm: Arctic Edge (PAL `SCES_555.73`) — Audio & Music Pipeline Specification

Clean-room behavioral specification for Part 2 C++ decompilation, MultiStream IOP HLE, differential verification (`MSAE_AUDIO_DIFF=1`), unit testing, and modern audio enhancements (lossless custom soundtrack, 3D HRTF/5.1 spatialization, per-category mixer, dynamic reverb).

Legend (matching [`VU1_1C28_SPEC.md`](../VU1_1C28_SPEC.md)):
- **`[PROVEN]`** — Derived directly from static analysis of `SCES_555.73`, `IRX/STREAM.IRX`, and `IRX/LIBSD.IRX`.
- **`[MEASURED]`** — Confirmed against live runtime hooks in `msae_recomp/src/runtime/main.cpp`.
- **`[OPEN]`** — Runtime-only content (e.g., exact numeric mapping of all 10 gameplay category IDs or live track-ID strings from `FE.PAK`/`MAIN.PAK`) to confirm during Part 2 auditing.

---

## 1. Architecture Overview & SIF RPC Protocol (`STREAM.IRX` + `LIBSD.IRX`) `[PROVEN]`

### 1.1 Key Discovery: Single-Bridge MultiStream V7.1 Architecture
The EE executable (`SCES_555.73`) **never** issues direct `LIBSD` (`SID 0x80000701`) SIF RPCs. Instead, **100% of EE audio** — music streaming, Core 0 SFX voice playback, 3D volume/pitch updates, sound-bank SPU2 uploads, and SPU2 reverb configuration — is batched through **Sony MultiStream V7.1 (`IRX/STREAM.IRX`)** over a single SIF RPC server:
- **SIF RPC Server ID**: **`SID = 0x00012345`** (bound at `0x251EB4..0x251EC4`, invoked via `0x251ED8` -> `sceSifCallRpc`).
- **IOP Backend**: `IRX/STREAM.IRX` imports 16 exports from `IRX/LIBSD.IRX` (import stub table at `STREAM.IRX 0x000002AC..0x00000324`) and drives both SPU2 cores directly on the IOP.

### 1.2 SPU2 Voice Partitioning (48 Hardware Voices) `[PROVEN]`

| Voice Indices | SPU2 Hardware Mapping | Pool Owner | Reverb Routing (`VMIXEL`/`VMIXER`) |
|---|---|---|---|
| `0x00 .. 0x17` (0–23) | Core 0 voices 0–23 | 3D & 2D SFX pool (44 voices total) | Wet by default (`SND_FX_ALL_CHANS_ON(0)`) / per-voice `SND_FX_CHAN_ON` (`flags & 0x400`) |
| `0x18 .. 0x2B` (24–43) | Core 1 voices 0–19 | 3D & 2D SFX pool (overflow) | Dry or per-voice effect flag |
| `0x2C .. 0x2F` (44–47) | Core 1 voices 20–23 | **Stereo Music / FMV Streams** (2 stereo pairs) | Explicitly **DRY** (`SND_FX_CHAN_OFF` `0x19` on both L & R channels) |

### 1.3 `IRX/STREAM.IRX` SIF RPC Server (`0x00007674`) `[PROVEN]`

Server thread `0x000076C0` registers `SID 0x00012345` with handler `0x00007674` and reply buffer at `STREAM.IRX 0x0001D2FC` (populated by `0x0000772C` with **9 words × 48 channels** of live voice/stream status, DMA progress, and playback positions).

| `rpcFunc` | IOP Handler | Packet Format & Purpose |
|---:|---|---|
| **`0`** | `0x00009CE0` | **Batch Command Executor**: Packet starts with 4-byte header `{ s16 magic = 0x0048 ('H'); s16 count; }`, followed by `count` variable-length subcommands `{ s16 opcode; s16 nHalfwords; u16 params[nHalfwords]; }`. Dispatches `opcode` (`0x00..0x75`) through a **118-entry jump table** at `STREAM.IRX 0x000141A0`. |
| **`1`** | `0x00013460` | **Async IOP File/CD Streaming Service**: Manages an aligned `0x40200`-byte (256.5 KiB) IOP ring buffer across 8 sub-operations (`0..7`: open, seek/offset, read chunk, close, query status, abort, set buffer, sync). |

### 1.4 EE MultiStream Batch Builder & Key `SND_*` Opcodes `[PROVEN]`

EE command buffer builder (`0x331D80` DMA transmit buffer):
- `0x2554B8(s32 opcode)`: Begins a subcommand entry in the batch buffer.
- `0x255648(u32 word)`: Appends a 32-bit parameter (split into 2 halfwords).
- `0x2554E0()`: Finalizes subcommand halfword count and increments header `count`.
- `0x256F70(s32 waitFlag)`: Flushes the `'H'` batch packet at `0x331D80` via `0x251ED8` (`sceSifCallRpc` `SID 0x00012345`, `rpcFunc = 0`).

The full 118-command `SND_*` name table (`0x00..0x75`, stride `0x32`) resides in `SCES_555.73` at `0x0031FCD0..0x003213AA`. Critical opcodes actively invoked by the game (50 linked SDK wrappers in `0x255720..0x258800`):

| Opcode | `SND_*` Command | EE Wrapper | Primary Game Caller(s) | Functional Contract |
|---:|---|---|---|---|
| `0x01` | `SND_PLAY_STREAM` | `0x255878` | `0x2418B8` | Start streaming audio on allocated channel (44,100 Hz for music). |
| `0x03` | `SND_SET_PITCH` | `0x255DC8` | `0x240528` | Set SPU2 voice pitch (`0x1000` = 48 kHz native / clamped max `0x1000`). |
| `0x05` | `SND_STOP_STREAM` | `0x255EB8` | `0x241848` | Stop active stream voice and release IOP stream handle. |
| `0x0E` | `SND_SET_SPU_START_ADDRESS` | `0x2562C8` | `0x23FB90` | Bind sample descriptor ID to uploaded SPU2 RAM byte address. |
| `0x18` | `SND_FX_CHAN_ON` | `0x256558` | `0x240528` | Enable reverb send (`VMIXEL`/`VMIXER` bit) for a specific SFX voice. |
| `0x19` | `SND_FX_CHAN_OFF` | `0x2565B0` | `0x241960`, `0x241A10` | Disable reverb send (keeps stereo music/FMV streams completely dry). |
| `0x1A` | `SND_FX_ALL_CHANS_ON` | `0x256608` | `0x240C60` | Enable reverb send across all voices on target SPU2 core. |
| `0x1C` | `SND_ENABLE_FX` | `0x2566B8` | `0x240C48` | Configure SPU2 reverb core, `SD_REV_MODE`, depth L/R, delay, feedback (`STREAM.IRX 0xB790`). |
| `0x29` | `SND_SET_FILE_OFFSET_AND_SIZE` | `0x256B70` | `0x241C48` | Slice stream source to exact `(byteOffset, byteSize)` inside `FE.PAK` / `MAIN.PAK`. |
| `0x2B` | `SND_SET_STREAM_PARENT` | `0x256C50` | `0x241948` | Mark Left music voice (`0x8000` flag) as stereo sync master. |
| `0x2C` | `SND_SET_STREAM_CHILD` | `0x256CB0` | `0x2419F8` | Bind Right music voice (`0xD010` flag) to Left parent for lockstep playback. |
| `0x2E` / `0x2F` | `SND_ALLOW_KON` / `SND_DISABLE_KON` | `0x256D40` / `0x256D78` | `0x2418B8..0x241A60` | Bracket stereo L+R setup so both voices key-on on the exact same SPU2 sample tick. |
| `0x34` | `SND_TRANS_IOP_TO_SPU` | `0x257FC0` | `0x23FB60` | DMA sound-bank ADPCM data from IOP heap into SPU2 RAM via `sceSdVoiceTrans`. |
| `0x39` | `SND_PLAY_SFX_LOOP` | `0x255A78` | `0x242078` | Trigger one-shot or looping SFX sample on allocated voice (`0x00..0x2B`). |
| `0x60` | `SND_SET_VOL_SMOOTH` | `0x257A00` | `0x240528`, `0x241AB8` | Ramp voice L/R volume (`0..0x3FFF`) smoothly to prevent zipper clicks. |
| `0x63` | `SND_SET_MIB_END` | `0x257B98` | `0x241980` | Configure interleaved stereo MIB stream loop/end behavior. |
| `0x65` / `0x66` | `SND_PAUSE_SPU_CHANS` / `SND_RESUME_SPU_CHANS` | `0x257C80` / `0x257CD8` | `0x241848` | Pause/resume stereo music streams during pause menu or loading. |
| `0x74` | `SND_CREATE_FILE_INFO_WITH_HANDLE` | `0x258380` | `0x241C38` | Create MultiStream file descriptor referencing an open PAK file handle. |

### 1.5 `IRX/LIBSD.IRX` Imported Exports Used by `STREAM.IRX` `[PROVEN]`
`LIBSD.IRX` exports 34 functions; `STREAM.IRX` imports 16 of them (`0x2AC..0x324`), including `sceSdInit`, `sceSdSetParam`, `sceSdGetParam`, `sceSdSetSwitch`, `sceSdGetSwitch`, `sceSdSetAddr`, `sceSdGetAddr`, `sceSdSetCoreAttr`, `sceSdSetTransCallback`, `sceSdVoiceTrans`, `sceSdVoiceTransStatus`, `sceSdSetEffectAttr`, `sceSdClearEffectWorkArea`, and `sceSdProcBatch`.

---

## 2. MultiStream Music Pipeline (`0x12FDB8`, `0x241778`, `0x241848`, `0x241EA8`) `[PROVEN]`

### 2.1 Tracklist & PAK Descriptor Loading
- `0x108498` loads `Audio\Music\UMDMusic.PS2_MUSICLIST_MAIN` and invokes `0x10BB08` to perform in-place pointer fixups on the track metadata table (track ID, display metadata, PAK offset/size, loop flags, gain).
- `0x10BBB4` loads the companion descriptor `Audio\Music\UMDMusic.PS2_MUSICLIST_DATA`.
- Audio streams are **not** standalone files on disc; `0x241C38` (`SND_CREATE_FILE_INFO_WITH_HANDLE`, op `0x74`) + `0x241C48` (`SND_SET_FILE_OFFSET_AND_SIZE`, op `0x29`) stream PS2 ADPCM MIB chunks directly from byte ranges inside `FE.PAK` / `MAIN.PAK`.

### 2.2 High-Level Music State Machine (`0x12FDB8`)

| Global Address | Type | Meaning |
|---|---|---|
| `0x327CA0` | `s32` | Music state machine phase (`0` = Idle, `1` = Loading/Pre-buffering, `2` = Playing, `3` = Fading Out, `4` = Paused, `5` = Stopping/Transition) |
| `0x327CA4` | `s32` | Active track slot index |
| `0x327CA8` | `s32` | Pending/next track slot index |
| `0x327CAC` | `s32` | Queued track ID |
| `0x32D584` | `f32` | Master music bus volume (`0.0f .. 1.0f`) |
| `0x32D978` | `f32` | FMV / speech bus volume (`0.0f .. 1.0f`) |
| `0x330648` | `StreamSlot*` | Pointer to stream slot array (stride **`0x20`** bytes per stream slot) |

### 2.3 Stream Slot Lifecycle (`0x241778`, `0x241848`, `0x241EA8`)
- **`0x241778`**: Opens/arms a stereo stream slot (`streamObj`, stride `0x20`) with PAK file handle, byte offset, byte size, and loop mode.
- **`0x241848`** (called once per frame per active slot from `0x240528`):
  1. **Stereo Channel Pairing (`0x2418B8..0x241A7C`)**:
     - Allocates 2 voices from **`0x2C..0x2F`** via `0x256DD8(0x2C, 0x2F)`.
     - Emits `SND_DISABLE_KON` (`0x2F`).
     - Left channel: `SND_PLAY_STREAM` (`0x01`, 44,100 Hz) + `SND_SET_STREAM_PARENT` (`0x2B`, flag `0x8000`) + `SND_FX_CHAN_OFF` (`0x19`) + optional `SND_SET_MIB_END` (`0x63`).
     - Right channel: `SND_SET_STREAM_CHILD` (`0x2C`, flag `0xD010`) + `SND_FX_CHAN_OFF` (`0x19`).
     - Emits `SND_ALLOW_KON` (`0x2E`) so L and R start in sample lockstep.
  2. **Volume & Hard-Pan Update (`0x241AB8`)**:
     - Music stream: `vol = clamp(slotVol * g_musicVol(0x32D584) * 16383.5f, 0, 0x3FFF)`.
     - FMV / speech stream: `vol = clamp(slotVol * g_fmvVol(0x32D978) * 8191.5f, 0, 0x3FFF)`.
     - Emits `SND_SET_VOL_SMOOTH` (`0x60`) hard-panned `(vol, 0)` on Left voice and `(0, vol)` on Right voice.
  3. Handles `SND_PAUSE_SPU_CHANS` (`0x65`), `SND_RESUME_SPU_CHANS` (`0x66`), and `SND_STOP_STREAM` (`0x05`) transitions.
- **`0x241EA8(StreamSlot* streamObj)`** `[MEASURED]`:
  - Returns `(*(u32*)(streamObj + 0x14) == 1)` (pre-buffering wait predicate). Already bounded in `main.cpp` (`boundedStreamWaitCheck`) so headless/fast IOP transitions never deadlock.

### 2.4 Modern Enhancement Hook: Native Lossless Custom Soundtrack (FLAC / OGG / WAV)
To stream native high-bitrate audio cleanly **without breaking guest timing or end-of-track transitions**:
1. **Track Intercept (`0x12FDB8` / `0x241778`)**: Read `trackId` (`0x327CAC` / `0x327CA4`) and `(pakOffset, pakSize)` at `0x241C48`. Look up a user override file (`music/track_<id>.{flac,ogg,wav}` or mapped by `UMDMusic.PS2_MUSICLIST_MAIN` entry).
2. **Silent Guest Sync**: When a native track is active, mute the SPU2 voice pair `(0, 0)` (or stub the `0x2C..0x2F` RPCs in `ps2_multistream_hle`) while mirroring real playback state (`playing`, `paused`, `eof`) into `streamObj+0x14` and the `STREAM.IRX` reply buffer so `0x12FDB8` advances to the next playlist track automatically when the native file finishes.
3. **Volume & Pause Forwarding**: Mirror `slotVol * *(f32*)0x32D584` and `SND_PAUSE_SPU_CHANS` / `SND_RESUME_SPU_CHANS` directly to the host decoder (`miniaudio` / `dr_flac` / `stb_vorbis`).

---

## 3. Core 0 Sound Bank, Voice Manager & 3D Positional SFX Pipeline `[PROVEN]`

### 3.1 Sound Bank Upload (`0x23FAE0..0x23FBC0`, `0x23FB88`)
1. Checks available SPU2 RAM budget (prevents SPU RAM overflow).
2. Allocates temporary IOP buffer via `sceSifAllocIopHeap` (`0x2A7800`).
3. DMAs ADPCM bank from EE RAM to IOP heap (`0x257B40`).
4. Queues `SND_TRANS_IOP_TO_SPU` (`0x257FC0`, op `0x34`) and flushes `0x256F70(0)` twice to wait for SPU DMA completion.
5. Frees IOP buffer via `sceSifFreeIopHeap` (`0x2A78E8` at **`0x23FB88`**).
6. Registers each sample in the global sample descriptor array `*(SampleDesc**)0x330628` (`+0x1C` = base sample rate / pitch scale, `+0x20` = MultiStream SFX ID) via `SND_SET_SPU_START_ADDRESS` (`0x2562C8`, op `0x0E`).

### 3.2 Voice Pool, Category Mixer & Priority Voice Stealing (`0x240528`)

Key globals & arrays:
- `*(EmitterState**)0x330678`, count `*(u32*)0x33067C`: Active 3D emitters (stride **`0x24`** B).
- `*(VoiceSlot**)0x330638`, count `*(u32*)0x33063C`: Active SFX voices (stride **`0x40`** B).
- **`0x00346C78`**: **`f32 g_categoryVol[10]`** — 10-entry category volume table initialized to `1.0f` (`0x3F800000`) at `0x240464..0x24048C`. Gameplay camera/ducking logic at `0x12E5C4..0x12E5D4` dynamically modulates categories `0`, `1`, and `4` simultaneously (`f0 + 0.5f`). `[OPEN]`: Log `voice->category (+0x3C)` vs sample IDs at runtime (`MSAE_AUDIO_AUDIT=1`) to label all 10 category indices (player engine, AI engines, tires/surface, impacts, air horns, helicopter, ambience, UI, etc.).
- Master bus scales (`0x242138`):
  - `flags & 0x2000` -> `*(f32*)0x32D978` (FMV / voice bus)
  - `flags & 0x4000` -> `*(f32*)0x32D970` (UI / secondary bus)
  - Else -> `*(f32*)0x32D4E8` (Main SFX bus)
  - Global pitch/slow-mo scale -> `*(f32*)0x32D974` (bypassed if `flags & 0x200`).

High-level game SFX trigger entry points: `PlaySoundWithoutPitch` (`0x12D5E0`), `PlaySoundWithPitch` (`0x12D668`), `TriggerSound` (`0x143C40`), `Audio\Game` (`0x10B380`), `VEH AUDIO` (`0x10BD70`).

**Per-Frame Audio Tick (`0x240528`) Execution Order**:
1. **3D Emitter Pass**: Calls `0x242730` for every active 3D emitter in `0x330678`.
2. **Music Stream Pass**: Calls `0x241848` for every active stream slot in `0x330648`.
3. **Active SFX Voice Update (`0x330638`, stride `0x40`)**:
   - Checks live channel status via `0x256EE0`.
   - Computes final Left/Right volumes:
     $$V_L = \text{clamp}\!\left(v.\text{baseL}(+0\text{x}20) \cdot e.\text{panL}(+0\text{x}0\text{C}) \cdot v.\text{scale}(+0\text{x}30) \cdot \text{catVol}[v.\text{cat}(+0\text{x}3\text{C})] \cdot \text{busVol},\; 0,\; 0\text{x}3\text{FFF}\right)$$
     $$V_R = \text{clamp}\!\left(v.\text{baseR}(+0\text{x}24) \cdot e.\text{panR}(+0\text{x}10) \cdot v.\text{scale}(+0\text{x}30) \cdot \text{catVol}[v.\text{cat}(+0\text{x}3\text{C})] \cdot \text{busVol},\; 0,\; 0\text{x}3\text{FFF}\right)$$
   - Computes final pitch:
     $$P = \min\!\left(\text{sample.baseRate}(+0\text{x}1\text{C}) \cdot v.\text{pitch}(+0\text{x}2\text{C}) \cdot e.\text{doppler}(+0\text{x}14) \cdot \text{globalPitch},\; 0\text{x}1000\right)$$
   - Emits `SND_FX_CHAN_ON` (`0x18`, if `flags & 0x400`), `SND_SET_PITCH` (`0x03`), and `SND_SET_VOL_SMOOTH` (`0x60`).
4. **Priority Queue & Voice Stealing**:
   - Sorts pending SFX trigger requests with `qsort` (`0x299E38`, stride 4, comparator **`0x23FCF8`**).
   - Starts highest-priority triggers via `0x242078` -> allocates free voice in **`0x00..0x2B`** (`0x256DD8(0, 0x2B)`) -> emits `SND_PLAY_SFX_LOOP` (`0x255A78`, op `0x39`).

### 3.3 Complete 3D Positional Emitter Solver (`0x242730`) `[PROVEN]`

Struct layouts observed in `0x242730`:
- **Emitter Desc (`$s2`)**:
  - `+0x00`: `vec3 pos`
  - `+0x10`: `vec3 vel` (velocity $\vec{v}_S$, m/s)
  - `+0x20`: `vec3 coneAxis` (unit forward direction for directional cone)
  - `+0x30`: `f32 emitterGain`
  - `+0x38`: `f32 rolloffExp` (power-law distance exponent)
  - `+0x3C`: `f32 minDist`
  - `+0x40`: `f32 fadeStartDist`
  - `+0x44`: `f32 maxDist`
  - `+0x48` / `+0x4C`: `f32 minGain` / `f32 maxGain` (gain clamp)
  - `+0x50`: `f32 coneOuterGain`
  - `+0x54` / `+0x58`: `f32 coneInnerAngle` / `f32 coneOuterAngle` (radians)
  - `+0x5C`: `f32 dopplerFactor` ($D$)
  - `+0x64`: `u32 distScaleFlag` (if non-zero, multiplies distance by `0.3f` (`0x3E99999A`))
- **Listener (`$s4`)**:
  - `+0x00..+0x2F`: 3×3 orientation basis (right, up, forward)
  - `+0x30`: `vec3 pos`
  - `+0x40`: `vec3 vel` (velocity $\vec{v}_L$, m/s)
  - `+0x50`: `f32 listenerGain`
- **Emitter Output (`$s3`, stride `0x24`)**:
  - `+0x0C` / `+0x10`: `f32 panGainL` / `f32 panGainR`
  - `+0x14`: `f32 smoothedDopplerPitch`
  - `+0x1C`: `f32 prevDopplerPitch`
  - `+0x20`: `f32 rawDopplerPitch`

**Exact Mathematical Pipeline (`0x242730`)**:
1. **Distance & Direction**:
   $$\vec{\Delta} = \text{emitter.pos} - \text{listener.pos}, \qquad d = \|\vec{\Delta}\| \text{ (VU0 vsqrt)}, \qquad \hat{d} = \frac{\vec{\Delta}}{d}$$
   If `emitter.distScaleFlag != 0`: $d \leftarrow 0.3 \cdot d$.
2. **Power-Law Attenuation & Linear Tail Fade**:
   - Clamp $d_{\text{eff}} = \text{clamp}(d,\, \text{minDist},\, \text{maxDist})$.
   - Base attenuation: $g_{\text{dist}} = \left(\frac{d_{\text{eff}}}{\text{minDist}}\right)^{-\text{rolloffExp}}$.
   - Tail fade (for $d > \text{fadeStartDist}$): linear ramp to `0` at `maxDist`.
   - Multiply by `emitter.emitterGain`.
3. **Directional Sound Cone**:
   - $\theta = \arccos(-\hat{d} \cdot \text{emitter.coneAxis})$.
   - For $\theta \le \text{coneInnerAngle}$: $g_{\text{cone}} = 1.0$; for $\theta \ge \text{coneOuterAngle}$: $g_{\text{cone}} = \text{coneOuterGain}$; linearly interpolated in between.
4. **Gain Clamp & Listener Scale**:
   $$g = \text{clamp}(g_{\text{dist}} \cdot g_{\text{cone}},\, \text{minGain},\, \text{maxGain}) \cdot \text{listener.listenerGain}$$
5. **Equal-Power Stereo Panning via VU0 `vcallms 0x0000` (`0x242AA8..0x242ADC`)**:
   - Projects $\hat{d}$ onto listener horizontal azimuth using `$s4+0x00..0x2F`.
   - If $g > 0$: calls **`vcallms 0x0000`** (VU0 SinCos microprogram uploaded by `0x103620` from `0x2BD1F0`), returning equal-power stereo weights `(panL, panR)` in `vf01.xy`, and stores `s3->panGainL = g * panL`, `s3->panGainR = g * panR`. Else stores `0.0f, 0.0f`.
6. **Physical Doppler Shift & 2-Tap Temporal Smoother (`0x242AE0..0x242C14`)**:
   - Radial speeds along $\hat{d}$:
     $$v_{L,r} = \hat{d} \cdot \vec{v}_L, \qquad v_{S,r} = \hat{d} \cdot \vec{v}_S$$
   - **Teleport Guard**: If $|v_{L,r}| > 300.0\text{ m/s}$ (`0x43960000` / `0xC3960000`), skip raw Doppler update (prevents camera-cut pitch spikes).
   - **Speed of Sound**: $c = 343.3\text{ m/s}$ (`0x43ABA666`).
   - Clamp radial speeds against Mach singularity:
     $$v_{L,r} \leftarrow \min\!\left(v_{L,r},\, \frac{343.3}{D}\right), \qquad v_{S,r} \leftarrow \min\!\left(v_{S,r},\, \frac{343.3}{D}\right)$$
   - Raw Doppler ratio (stored to `s3+0x20`, shifting old `s3+0x14` -> `s3+0x1C`):
     $$r_{\text{raw}} = \frac{343.3 - D \cdot v_{L,r}}{343.3 - D \cdot v_{S,r}}$$
   - 2-tap temporal smoothing (stored to `s3+0x14`):
     $$r_{\text{smooth}} = 0.5 \cdot \left(s3.\text{prevDopplerPitch}(+0\text{x}1\text{C}) + r_{\text{raw}}\right)$$

### 3.4 Modern Enhancement Hooks (3D HRTF / 5.1 Surround & Per-Category Mixer)
- **True 3D HRTF / 5.1 / 7.1 Spatial Audio**: Hook `0x242730` to capture full 3D `(emitter.pos, emitter.vel, coneAxis)` and `(listener.mat, listener.pos, listener.vel)` BEFORE collapse to 2-channel `(panGainL, panGainR)`, forwarding per-voice 3D transforms directly to OpenAL Soft / Steam Audio / `miniaudio` HRTF while keeping `smoothedDopplerPitch` and attenuation `g` bit-compatible.
- **Per-Category User Mixer & Expanded Voice Pool**: Expose multipliers over `0x346C78[0..9]` and bus globals (`0x32D584`, `0x32D4E8`, `0x32D970`, `0x32D978`), and lift the 44-voice limit in `ps2_multistream_hle` to 128+ virtual voices so distant engines/impacts are never stolen.

---

## 4. SPU2 Reverb & Environment Acoustics Triggers `[PROVEN]`

### 4.1 Environment Zone Detection & State Machine (`0x132C04`, `0x240C18..0x240CA8`)

| Global Address | Meaning |
|---|---|
| `0x32C0E0` | `s32 g_desiredReverbZone` (`0` = Open Snow / Outdoors, `1` = Tunnel / Ice Cave) |
| `0x32C0E4` | `s32 g_activeReverbZone` (last applied zone; avoids redundant SPU2 work-area clears) |

- **Zone Trigger (`0x132C04..0x132C40`)**: Tests **bit 6 (`(flags >> 6) & 1`)** of the active track/surface acoustic zone bitfield (`$s5` / `$s4`, set inside tunnels, bridges, and ice caves). Writes `g_desiredReverbZone = 1` when bit 6 is set, `0` when clear. `0x1333FC` resets `g_desiredReverbZone = 0` on race/scene exit.
- **Reverb Switcher (`0x240C18..0x240CA8`, init also called from `0x240434`)**: When `g_desiredReverbZone != g_activeReverbZone`, emits `SND_ENABLE_FX` (`0x1C`) + `SND_FX_ALL_CHANS_ON` (`0x1A`) on **SPU2 Core 0**:

| Zone | Environment | Core | `SD_REV_MODE` | `depthL` / `depthR` (`EVOLL`/`EVOLR`) | `delay` / `feedback` | Effect Mix |
|---:|---|---:|---|---|---|---|
| **0** | Open Snow / Canyon (default) | `0` | `5` (`SD_REV_MODE_HALL`) | `0x0666` / `0x0666` (~5.0% of `0x7FFF`) | `0` / `0` | `SND_FX_ALL_CHANS_ON(0)` |
| **1** | Tunnel / Ice Cave | `0` | `1` (`SD_REV_MODE_ROOM`) | `0x0CCC` / `0x0CCC` (~10.0% of `0x7FFF`) | `0` / `0` | `SND_FX_ALL_CHANS_ON(0)` |

*(Music voices `0x2C..0x2F` on Core 1 explicitly call `SND_FX_CHAN_OFF` (`0x19`), keeping the soundtrack unaffected by tunnel reverb.)*

### 4.2 `IRX/STREAM.IRX` Reverb Hardware Setup (`0x0000B790`) & Work-Area Table `[PROVEN]`

When `STREAM.IRX` executes `SND_ENABLE_FX` (`0x1C`), handler `0x0000B790` configures `LIBSD.IRX` in this exact sequence:
1. Looks up Core end address (`EEA`) and work-area size from `STREAM.IRX 0x000143E8..0x0001441C`:
   - **Core 0 `EEA` = `0x1FFFFF`**; **Core 1 `EEA` = `0x1DFFFF`** (start address `ESA = EEA + 1 - workSize`).
   - Exact work-area byte sizes per `SD_REV_MODE` (`0..9`):

| `SD_REV_MODE` | Constant Name | Work-Area Size (bytes) | Core 0 `ESA` (`EEA=0x1FFFFF`) |
|---:|---|---:|---:|
| `0` | `SD_REV_MODE_OFF` | `0x00000` | — |
| `1` | `SD_REV_MODE_ROOM` *(Zone 1 Tunnel/Ice Cave)* | `0x026C0` | `0x1FD940` |
| `2` | `SD_REV_MODE_STUDIO_A` | `0x01F40` | `0x1FE0C0` |
| `3` | `SD_REV_MODE_STUDIO_B` | `0x04840` | `0x1FB7C0` |
| `4` | `SD_REV_MODE_STUDIO_C` | `0x06FE0` | `0x1F9020` |
| `5` | `SD_REV_MODE_HALL` *(Zone 0 Open Snow)* | `0x0ADE0` | `0x1F5220` |
| `6` | `SD_REV_MODE_SPACE` | `0x0F6C0` | `0x1F0940` |
| `7` | `SD_REV_MODE_ECHO` | `0x18040` | `0x1E7FC0` |
| `8` | `SD_REV_MODE_DELAY` | `0x18040` | `0x1E7FC0` |
| `9` | `SD_REV_MODE_PIPE` | `0x03C00` | `0x1FC400` |

2. Exact `LIBSD.IRX` call sequence:
   - `sceSdSetAddr(core | 0x1D00 /*SD_A_EEA*/, eea)`
   - `sceSdSetCoreAttr(core | 0x0002 /*SD_C_EFFECT_ENABLE*/, 0)` (disable write to work area before mode change)
   - `sceSdSetEffectAttr(core, &attr)` (`mode`, `depth_L`, `depth_R`, `delay`, `feedback`)
   - `sceSdClearEffectWorkArea(core, 0, mode)` (zero SPU2 delay buffer to prevent stale tail pops)
   - `sceSdSetCoreAttr(core | 0x0002 /*SD_C_EFFECT_ENABLE*/, 1)`
   - `sceSdSetParam(core | 0x0B80 /*SD_P_EVOLL*/, depthL)` and `sceSdSetParam(core | 0x0C80 /*SD_P_EVOLR*/, depthR)`
   - Voice wet routing (`VMIXEL` `0x1980` / `VMIXER` `0x1A80`) and master mix (`MMIX` `0x0D80`) are updated by `SND_FX_CHAN_ON`/`OFF`/`ALL_CHANS_ON`.

### 4.3 Modern Enhancement Hook: Dynamic Crossfaded Convolution Reverb
Because PS2 hardware requires `sceSdClearEffectWorkArea` when switching between `HALL` (Zone 0) and `ROOM` (Zone 1), reverb abruptly cuts on tunnel entry/exit. Hook `0x240C18` (or `SND_ENABLE_FX` in `ps2_multistream_hle`) to crossfade smoothly over 150–300 ms between native stereo impulse responses (e.g., *Arctic Canyon Open Snow* vs *Ice Cave / Concrete Tunnel*) while preserving dry routing for music and UI voices.

---

## 5. Differential Verification (`MSAE_AUDIO_DIFF=1`) & Unit-Test Invariants

| Module | `MSAE_AUDIO_DIFF=1` Assertion Criteria | Synthetic Unit Tests (Zero Game Assets) |
|---|---|---|
| `msae_audio_3d.cpp` (`0x242730`) | Compare `(panGainL, panGainR, smoothedDopplerPitch, rawDopplerPitch)` against guest EE execution; tolerance `<= 1e-5f` (exact `0.0f` when culled or `g <= 0`). | (1) Distance clamp & power-law rolloff, (2) `distScaleFlag != 0` `0.3f` scaling, (3) Cone inner/outer `acosf` lerp, (4) `|v_L| > 300 m/s` teleport guard, (5) `343.3 / D` Mach clamp + 2-tap Doppler smoother. |
| `msae_voice_mixer.cpp` (`0x240528`) | Compare emitted `SND_SET_VOL_SMOOTH` (`0..0x3FFF`), `SND_SET_PITCH` (`0..0x1000`), and `qsort` voice-steal winner list (`0x23FCF8`) bit-for-bit. | (1) 10-category multiplier product + bus flag selection (`0x2000`/`0x4000`), (2) `flags & 0x200` global pitch bypass, (3) 44-voice saturation & deterministic priority stealing. |
| `msae_music_stream.cpp` (`0x12FDB8`, `0x241848`) | Verify exact `SND_*` opcode sequence (`DISABLE_KON` -> `PLAY_STREAM`/`PARENT`/`CHILD`/`FX_CHAN_OFF` -> `ALLOW_KON`) and `streamObj+0x14` state transitions. | (1) Stereo voice allocation in `0x2C..0x2F`, (2) Hard-pan L/R volume scaling (`16383.5` vs `8191.5`), (3) Native track override EOF advancing guest state machine cleanly. |
| `ps2_multistream_hle.cpp` (`SID 0x00012345`) | Shadow-parse `'H'` batch packets against `STREAM.IRX` jump table; verify every command byte offset, halfword count, and `0xB790` `EEA`/`ESA` register write. | (1) Multi-command `'H'` packet framing & bounds checks, (2) All 10 `SD_REV_MODE` work-area size / `ESA` calculations, (3) Async `rpcFunc=1` ring wraparound. |
