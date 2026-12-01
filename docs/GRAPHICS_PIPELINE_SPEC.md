# MotorStorm: Arctic Edge (PAL `SCES_555.73`) — Graphics & Renderer Pipeline Specification

Clean-room behavioral specification for Part 2 C++ decompilation, differential verification (`MSAE_*_DIFF=1`), unit testing, and modern rendering enhancements.

Legend (matching [`VU1_1C28_SPEC.md`](../VU1_1C28_SPEC.md)):
- **`[PROVEN]`** — Derived directly from static analysis of `SCES_555.73` and/or `vu1_code_2860.bin` + `vu1_data_2860.bin`.
- **`[MEASURED]`** — Confirmed against live runtime capture (`vu1_data_2860.bin` snapshot or existing `main.cpp` telemetry).
- **`[OPEN]`** — Dynamic/runtime-only value or edge case to be verified under `MSAE_*_DIFF=1` during Part 2.

ELF baseline (`SCES_555.73`, 32-bit LE MIPS R5900 `ET_EXEC`):
- Entry point: `0x00100008`, single `PT_LOAD` at `0x00100000` (filesz `0x22CA9C`, memsz `0x24D55C`).
- Global pointer: **`$gp = 0x0032E5F0`** (`.reginfo`).
- Key sections: `.text` `0x00100000..0x002BCB80`, `.vutext` `0x002BCB80` (size `0x13530`), `.data` `0x002D0100`, `.rodata` `0x002DC880`, `.sdata` `0x00326600`, `.sbss` `0x0032CB00`, `.bss` `0x0032DA80..0x0034D55C`.

---

## 1. Frame Loop, VSync, Double-Buffering & PATH3 Texture Upload `[PROVEN]`

| Guest Address | Role | ABI / Key Globals & Hardware Registers |
|---|---|---|
| `0x2841E0` | 30 FPS frame-limiter alarm callback | `void onFrameAlarm(s32 id, u16 time, void* arg)` -> calls `iWakeupThread(0x2A2FF8)` with main thread ID `arg`. |
| `0x284208` | Arm 30 FPS alarm | Calls `SetAlarm(ticks << 4, 0x2841E0, tid)`. |
| `0x249B80` | Frame-end VSync & present orchestrator | Polls `D1_CHCR` (`0x10009000 & 0x100`, VIF1) and `D2_CHCR` (`0x1000A000 & 0x100`, GIF), checks DMA ring headroom (`0x32C1EC`), flushes `0x289E68` (`0x32C1F0`), calls `0x10A1A0`, `sceGsSyncV(0)` (`0x28C7A0` at `0x249C78`), `0x284C90` (`0x32C1E4` GS display flip), `0x27FD38` / `0x27FC20`. |
| `0x284300` | Display & GS double-buffer init | Calls `0x284250` -> `sceGsResetGraph` (`0x28C4B0`), `sceGsSetDefDBuffDc` (`0x28D730`), and `sceGsSwapDBuffDc` (`0x28DA18` at `0x284410` and `0x28441C`). |
| `0x27FA00` | `INTC_VIF1` (cause 5) PATH3 texture upload ISR | If `*(u32*)0x32CA10 == 0`: polls `GIF_STAT & 0xC00`, clears `D_STAT = 4`, starts GIF PATH3 DMA `D2_CHCR = 0x185`, polls `GIF_STAT` `OPH`/`APATH`, then writes `VIF1_FBRST = 8` (force-break/resume). Already natively hooked in `main.cpp` when `MSAE_ASYNC_VIF1=1`. |

**Enhancement Hook (`msae_frame_pacing.cpp`)**: Intercept `0x284208` / `0x249B80` to unlock 60/120 FPS frame pacing and decouple simulation dt from the 30 Hz PAL alarm.

---

## 2. Camera, Aspect, Projection & FOV Subsystem `[PROVEN]`

### 2.1 Aspect Detection & Viewport Table

| Guest Address | Signature / Role | Exact Behavior |
|---|---|---|
| `0x24A730` | `int isWidescreen()` | Calls `sceScfGetAspect` (`0x295C98`, backed by `GetOsdConfigParam`); returns non-zero for 16:9 Hor+, 0 for 4:3. Callers: `0x118E28`, `0x2AB940`. |
| `0x25EB70` | `void Viewport::init(Viewport* vp, f32 x, f32 y, f32 w, f32 h)` | Stores viewport bounds into viewport object. |
| `0x25EC00` | `void Viewport::setAspect(Viewport* vp, f32 aspect)` | Writes `*(f32*)vp = aspect`. Base constants: `4.0f / 3.0f` (`0x3FAAAAAB`) and `16.0f / 9.0f` (`0x3FE38E39`). |
| `0x252160` | `void initViewports()` | Reads `g_screenW = *(u32*)0x32C1A4`, `g_screenH = *(u32*)0x32C1A8`, base aspect `A` (`4/3` or `16/9`), and constructs 5 viewports + 2D HUD camera. |

Global viewport & camera pointers:

| Global Address | Symbol | Layout / Meaning |
|---|---|---|
| `0x32C4C0` | `g_vpFull` | Fullscreen viewport `(0, 0, W, H)`, aspect `A`. |
| `0x32C4C4` | `g_vpActive` | Active render viewport (defaults to `(0, 0, W, H)`, aspect `A`). |
| `0x32C4C8` / `0x32C4CC` | `g_vpSplitL` / `g_vpSplitR` | Vertical split-screen L/R: `(0, 0, W/2, H)` and `(W/2, 0, W/2, H)`, aspect `0.5 * A`. |
| `0x32C4D0` / `0x32C4D4` | `g_vpSplitT` / `g_vpSplitB` | Horizontal split-screen T/B: `(0, 0, W, H/2)` and `(0, H/2, W, H/2)`, aspect `2.0 * A`. |
| `0x32C4DC` | `g_hudOrthoCam` | 2D HUD orthographic camera object (`0x22F1C8`). |
| `0x32C4E0` | `g_activeCamera` | Active 3D camera pointer (121 xrefs across renderer/audio). World position `(x, y, z)` at `+0x70..+0x78`. |

### 2.2 Global Projection & Frustum Pipeline

Globals & matrices:
- `0x32C208`: `f32 g_near`
- `0x32C20C`: `f32 g_far`
- `0x32C210`: `f32 g_fov` (vertical FOV in radians)
- `0x32C214`: `f32 g_aspect`
- `0x32D2F8`: `u32 g_vpStackIdx` (indexes `0x330840 + idx * 0x14`, containing viewport width/height)
- `0x330700`: `mat4 g_viewMat` (4×4 float, 64 B)
- `0x330740`: `mat4 g_worldMat` (4×4 float, 64 B)
- `0x330780`: `mat4 g_guardBandProjMat` (guard-band scaled perspective matrix for GS 4096×4096 coordinate space)
- `0x3307C0`: `mat4 g_clipProjMat` (standard clip-space perspective matrix)
- `0x331C40`: `mat4 g_viewProjMat` (combined view-projection used by culling `0x253448`)

Camera config string anchors in `.rodata` / `.sdata`: `DefaultFOV` (`0x2E8928`), `DistAdjustForFOV` (`0x2E8938`), `MaxFOV` (`0x327698`).

#### `0x248F70` — `setCameraProjection` `[PROVEN]`
- **ABI**: `void setCameraProjection(s32 useOrtho /*$a0*/, const mat4* viewMat /*$a1*/, const mat4* worldMat /*$a2*/, f32 aspect /*$f12*/, f32 fovRad /*$f13*/, f32 nearZ /*$f14*/, f32 farZ /*$f15*/)`
- **Behavior**:
  1. Updates `g_aspect = aspect`, `g_fov = fovRad`, `g_near = nearZ`, `g_far = farZ`.
  2. Copies `viewMat` -> `0x330700` and `worldMat` -> `0x330740`.
  3. Calls `0x248E18` (perspective rebuild) and `0x280938` (frustum plane builder).
  4. Writes near/far Z to GS/VU context at `gsCtx+0x4A0` (`nearZ`) and `gsCtx+0x4A4` (`farZ`), setting dirty flag bit `0x4` in `gsCtx+0x45C`.

#### `0x248E18` & `0x248CD8` — Perspective & Guard-Band Matrix Builder `[PROVEN]`
- **`0x248E18`**:
  ```cpp
  float top    = g_near * tanf(0.5f * g_fov);
  float bottom = -top;
  float right  = top * g_aspect;
  float left   = -right;

  // Viewport dimensions from active viewport stack entry at 0x330840 + g_vpStackIdx * 0x14
  float gbScaleX = 4096.0f / vpW;
  float gbScaleY = 4096.0f / vpH;

  // 1) Guard-band perspective matrix (for VU1 guard-band clip test)
  buildPerspectiveFrustum(g_guardBandProjMat /*0x330780*/,
                          left * gbScaleX, right * gbScaleX,
                          top  * gbScaleY, bottom * gbScaleY,
                          g_near, g_far);

  // 2) Standard clip-space perspective matrix
  buildPerspectiveFrustum(g_clipProjMat /*0x3307C0*/,
                          left, right, top, bottom, g_near, g_far);
  ```
- **`0x248CD8`** (`void buildPerspectiveFrustum(mat4* out, f32 l, f32 r, f32 t, f32 b, f32 n, f32 f)`):
  Standard OpenGL-style right-handed column-major frustum matrix:
  $$M = \begin{bmatrix}
  \frac{2n}{r-l} & 0 & \frac{r+l}{r-l} & 0 \\
  0 & \frac{2n}{t-b} & \frac{t+b}{t-b} & 0 \\
  0 & 0 & \frac{n+f}{n-f} & \frac{2nf}{n-f} \\
  0 & 0 & -1 & 0
  \end{bmatrix}$$

#### `0x280938` — Frustum Plane Builder `[PROVEN]`
- Uses `tanf`, `atanf`, `cosf`, `sinf` on `g_fov`, `g_aspect`, `g_near`, `g_far` to derive 6 clip-space frustum planes plus 1/8 guard-band clip planes, writing them to `ctx+0x180..0x1F0` (later uploaded to VU1 `q22..q27` and `q12..q15`).

### 2.3 Verification & Enhancement Hooks
- **`MSAE_CAM_DIFF=1`**: Snapshot `(aspect, fov, near, far, vpW, vpH)` at `0x248F70`, run guest and native `buildPerspectiveFrustum` + `0x280938`, assert `<= 1e-6f` max element error across `0x330780`, `0x3307C0`, and frustum planes `ctx+0x180..0x1F0`.
- **Modern Enhancements**:
  - **Custom FOV & Ultrawide (21:9 / 32:9)**: Override `g_aspect` in `0x252160` / `0x248F70` and scale `g_fov` (with Hor+ preservation or user multiplier). Because `0x280938` derives frustum planes from the same globals, culling automatically expands to the wider viewport with zero side-pop-in.
  - **Extended Z Precision**: Increase `g_far` and adjust `g_near` cleanly in `0x248F70` alongside floating-point depth in `gs_gl_backend`.

---

## 3. Scene Culling, Spatial Lookup, LOD & Vehicle Skinning (Tier 2 Cards 5–10)

### 3.1 Card 7 (`0x253448` & `0x2537D8`) — OBB/Sphere Frustum Visibility Test `[PROVEN]`
- **Leaf**: Pure leaf (`0` callees). Callers: `0x238DF8`, `0x253884`.
- **ABI**: `s32 testObbInFrustum(const vec4* corners /*$a0*/, s32 count /*$a1*/, const mat4* worldMat /*$a2*/, ...)`
- **Behavior**:
  1. If `worldMat != nullptr`, concatenates `worldMat` with global view-projection `0x331C40`; otherwise uses `0x331C40` directly.
  2. Transforms `count` (typically 8) OBB corners into clip space, tracks screen/view extents and depth distance against camera/cull descriptor `*(u32*)0x32C4D8` (fields at `+0xC0..+0xC8`).
  3. Performs 6-plane frustum reject; returns `1` if visible, `0` if culled.
- **Sibling `0x2537D8`**: Bounding-sphere / flag-1 fast path.
- **Enhancement Hook**: Bypass or relax far-plane reject for extended draw distance without modifying world data.

### 3.2 Card 6 (`0x26C480` + helper `0x26BC18`) — 3D Uniform Spatial Grid Query `[PROVEN]`
- **Caller**: `0x26D754`.
- **ABI**: `void querySpatialGrid(const SpatialGrid* grid /*$a0*/, void** outBuf /*$a1*/, s32 maxOut /*$a2*/, const vec3* aabbMin /*$a3*/, const vec3* aabbMax /*$t0*/, s32* outCount /*$t1*/)`
- **Grid Struct (`grid = $a0`)**:
  - `+0x20`: `GridCell* cells` (3D flattened array of cell buckets)
  - `+0x30`: `vec3 origin`
  - `+0x50`: `vec3 cellSize`
  - `+0x80`: `vec3 cellMargin` (half-cell/safety padding)
- **Behavior**:
  1. Expands query AABB: `qMin = aabbMin - grid->cellMargin`, `qMax = aabbMax + grid->cellMargin`.
  2. Calls `0x26BC18` twice to map `qMin` and `qMax` to clamped 3D integer cell coordinates:
     `cellIdx = floor((p - grid->origin) / grid->cellSize)`.
  3. Computes fixed-point Q14 scaling factors (`* 2^30` via float `0x4E800000`) for fast integer AABB comparison.
  4. Iterates 3 nested loops `(y, z, x)` over `grid->cells`; for each candidate entry, unpacks `int16` half-extents at `+0x04, +0x06, +0x08` shifted left by 14 (`<< 14`), tests overlap against query AABB, and appends matching object pointers to `outBuf` up to `maxOut`, updating `*outCount`.
- **Verification**: Exact set equality of `outBuf[0..*outCount-1]` against guest under `MSAE_SPATIAL_DIFF=1`.

### 3.3 Card 10 (`0x202E08`) — Oriented Bounding Box Basis & Projection `[PROVEN]`
- **Leaf**: Pure leaf (`0` callees, `866` VU0 macro ops). Caller: `0x203974`.
- **ABI**: Non-standard 6-register call (`$a0..$a3`, `$t0`, `$t1`).
  - `$a1`: forward direction vector `dir`
  - `$a3`: OBB half-extents `(hx, hy, hz)`
  - `$a2`, `$t0`, `$t1`: target transform/projection buffers
- **Behavior**:
  1. Builds right-handed orthonormal basis from `dir` (`$a1`) and world-up `(0, 1, 0)` via VU0 `vrsqrt` and `vopmula`/`vopmsub` cross products.
  2. Generates all 8 OBB corners from half-extents `$a3` into scratch array `0x32F080..0x32F0F0` (8 × 16 B).
  3. Transforms and projects the 8 corners against `$a2`/`$t0`/`$t1`.

### 3.4 Card 5 (`0x264B30`) — High-Density VU0 Mesh/Collision Kernel `[PROVEN]`
- **Caller**: `0x267A28`. Callees: `0x297B4C`, `0x2628F8`.
- **Size**: `2,636` MIPS instructions (`2,455` VU0 macro ops).
- **Non-Standard ABI**: `$t2` is live at entry (must be preserved/passed explicitly in any `replaceFunction` hook!).
- **Behavior**: Transforms plane/normal by matrix `$s3` (`$a3`), dots with translation `$s3+0x30` + `0xC($a3)`, and iterates `*(s32*)($s7+0x10)` vertices at `*(void**)($s7+0x18)` performing plane/OBB mesh collision and culling evaluations.

### 3.5 LOD Thresholds, Draw Distance & Vehicle Geometry/Skinning `[PROVEN]`
- **Dynamic Draw-Distance Clamp (`0x32C0BC`)**:
  - Global `f32 g_drawDistOverride` (`0x32C0BC`, default `0.0f` = unclamped).
  - In main frame render `0x1096D8`: explicitly written to `300.0f` before track-effects pass `0x1FFDF8` (`0x1098D0`) and `100.0f` before prop/debris pass `0x158DB8` (`0x10993C`), then cleared back to `0.0f`.
  - **Enhancement Hook**: Scale or zero out `0x32C0BC` writes to eliminate mid-range prop/weather pop-in.
- **Vehicle LOD Selection (`0x14D268..0x14D344`)**:
  - Vehicle renderer inspects LOD levels (`LOD0`, `LOD1`, `LOD2`; diagnostic string `"LOD2 has missing Decal Material %d"`). `[OPEN]`: Capture exact distance thresholds for LOD0->LOD1->LOD2 transitions in a live race via `MSAE_LOD_AUDIT=1` so Part 2 can expose a "Force LOD0" toggle.
- **Vehicle Rigid Geometry & Skinning Builders**:
  - `0x286078` (with sub-kernel `0x2870D0`): Called from `0x285C08` (`0x285BA0`), which copies a `0x3C`-byte draw descriptor from `$a1` onto stack `0x30($sp)..0x50($sp)` and passes `(meshObj=$a0, drawCtx=$a1, descWord0=$a2)`, returning `meshObj+0x18`.
  - `0x288718` (with sub-kernels `0x2893B0`, `0x289770`): Called from `0x288068` (`0x288000`) with identical `0x3C`-byte descriptor copy, returning `skinObj+0x64`. Computes skinned driver/suspension matrices and emits VIF1 packets.

---

## 4. Render Bucket Queue, Material State & Post-Processing Pipeline `[PROVEN]`

### 4.1 Render Bucket Struct & Sorting (`0x299E38` `qsort`)

Bucket object layout (`Bucket* a0`):
- `+0x08`: `DrawItem** items` (array of pointers to queued draw items)
- `+0x14`: `u32 count`
- `+0x40`: `u32 stateFlag` (reset to `1` at frame start in `0x109750..0x109768`)

DrawItem fields used by sorters:
- `+0x40`: `Material* mat` (`mat+0x18` = material type ID, `mat+0x1C` = `u32 sortKey`)
- `+0x44`: `Transform* xform` (`xform+0x60..+0x68` = world position `vec3`)
- `+0x54`: `f32 camDist` (cached distance from `g_activeCamera->pos` at `*(u32*)0x32C4E0 + 0x70`)

| Sorter Address | Comparator (`qsort` `0x299E38`) | Ordering & Exact Key Formula |
|---|---|---|
| `0x23E6E0` | `0x23E0A8` | **Material-key descending**: compares `item->mat->sortKey` (`*(u32*)(*(u32*)(item+0x40)+0x1C)`). Minimizes GS/VU1 state & texture switches for skybox/terrain. |
| `0x23E870` | `0x23E118` | **Opaque front-to-back**: computes `item->camDist = |xform->pos - cam->pos|` if `0`, sorts ascending float for early-Z rejection. |
| `0x23E710` | `0x23E0D8` | **Transparent back-to-front**: computes `item->camDist` if `0`, applies material-type depth bias (`-0.5f` if `mat->type >= 0x65`, `-1.0f` if `0x11 <= mat->type <= 0x15`), sorts descending float. |
| `0x23E988` | — (Dispatcher) | Flushes render state via `0x24DA18(0x32C2E0)`, iterates `items[0..count-1]`, dispatches each `DrawItem*` to VIF1/GS via `0x32C1E8`. |

### 4.2 Material Stage Encoding & VRAM Texture Cache (Tier 2 Cards 8 & 9)

#### Card 8b (`0x281830`) — GS Material Stage Register Encoder `[PROVEN]`
- Callers: `0x249504`, `0x281358`, `0x2814E8`.
- Encodes per-stage (`stage = 0, 1`, stride `0x48` in `ctx`) GS state:
  - `ctx + 0x380 + stage*0x48`: `PRMODE` (sets `TME` bit 4 when textured)
  - `ctx + 0x390 + stage*0x48`: 64-bit `TEX0_1` (`TBP0`, `TBW`, `PSM`, `TW`, `TH`, `TCC`, `TFX`, `CBP`, `CPSM`, `CSM`, `CSA`, `CLD`)
  - `ctx + 0x398 + stage*0x48`: 64-bit `TEX1_1` (`LCM`, `MXL`, `MMAG`, `MMIN`, `MTBA`, `L`, `K`)
  - `ctx + 0x3B0 + stage*0x48`: 64-bit `MIPTBP1_1`
  - `ctx + 0x3B8 + stage*0x48`: Packed diffuse `RGBA8` with PS2 alpha scaling (`A >> 1`, mapping `0..255` -> `0..127`)
  - Sets dirty bitmasks `(0x4000 | 0x0100 | 0x0800) << stage` in `ctx + 0x458`.

#### Card 8a (`0x282168`) — VIF1 Material UNPACK Builder `[PROVEN]`
- Pure leaf (`0` callees). Callers: `0x283284`, `0x283624`, `0x2839C8`.
- Emits VIF1 DMA commands into the active VIF1 packet cursor:
  1. `STCYCL` `0x01000404` + `UNPACK V4-32` targeting VU1 data block `0x30` or `0x34`.
  2. Optional 4×4 matrix from `ctx + 0x2C0` if `ctx + 0x45C & 0x10`.
  3. 3-qword GS `A+D` GIFtag carrying `TEX0_1` (reg `0x06`, from `ctx + 0x390`) and `PRMODE` (reg `0x1B`, from `ctx + 0x380`).
  4. Unpacks `RGBA8` (`ctx + 0x3B8`) to `float4`.
  5. Optional UV matrix from `ctx + 0x300` if `ctx + 0x45C & 0x20`.
  6. Clears dirty bits `0x4100` in `ctx + 0x458` and `0x0030` in `ctx + 0x45C`.

#### Card 9a (`0x289E88`) & Card 9b (`0x289FF0`) — VRAM Texture Cache Ring `[PROVEN]`
- Callers of `0x289E88`: `0x24940C`, `0x2494B8`, `0x249550`; caller of `0x289FF0`: `0x289F90`.
- **`0x289E88`**: Inspects up to 2 texture stages at `mat + 0x40[0..1]`. For each resident texture with `flags(+0x26) & 0x100` whose frame/ring stamp `tex+0x22 != mgr+0x20`, sums required VRAM pages `info+0x2C`. If total exceeds ring capacity, flushes ring via `0x28A288`, then calls `0x289FF0` per texture.
- **`0x289FF0`**: Copies 128-byte (8-qword) uncached (`0x20000000` / `0x30000000`) GIF `BITBLTBUF`/`TRXPOS`/`TRXREG`/`TRXDIR` upload templates per CLUT and mip level (`info+0x2B`) into DMA GIF ring (`mgr+0x24`), patching destination base pointer `DBP = (vramPage + mipOff) << 5` into qword 2 upper 32 bits.

### 4.3 In-Race Frame Pass Order (`0x1096D8..0x109B40`) `[PROVEN]`

| Pass | Guest Call(s) & Bucket Globals | Description & Pass-Tagging Hook Point |
|---:|---|---|
| **0** | `0x23F108` on `0x32C508`, `0x32C500`, `0x32C504` | Reset render buckets and set `bucket->stateFlag = 1`. |
| **1** | `0x102D40`, `0x1063B8` (`0x32D348`), `0x102F80` (`0x32D33C`), `0x1064A8`/`0x1064D8` | **Skybox & Terrain**: Material-sorted skybox (`0x32D348`), front-to-back opaque terrain (`0x32D33C`). |
| **2** | `0x13E2B8` (`0x32D370`), `0x158E98` (`0x32D350`), `0x106478` (`0x32D34C`), `0x1475D0` (`0x32D360`), `0x23E988` (`0x32C500`) | **Vehicles, Track Props, Drivers & Shadows**: Dispatches opaque vehicle/world bucket `0x32C500`. |
| **3** | `0x21D788` (`0x32D354`), `0x1FFDF8` (`0x32D380`, `0x32C0BC=300.0f`), `0x158DB8` (`0x32D350`, `0x32C0BC=100.0f`) | **Weather, Snow & Track Effects**: Snowfalls, spray, track debris with draw-distance clamps. |
| **4** | `0x191C30` (`0x32D37C`) -> `0x23E710` (`0x32C504`) -> `0x23E988` (`0x32C504`) | **Transparent & Particle Bucket**: Back-to-front sorted glass, smoke, snow kickup, boost flames. |
| **5** | `0x103620` -> VIF0 DMA `0x10008000 = 0x144` | **VU0 SinCos Microcode Upload**: Loads `0x2BD1F0..0x2BD2C0` into VU0 micromem (used by both boost-overheat radial fan and 3D audio `vcallms 0x0000`). |
| **6** | `0x158E30`, `0x21AF80`, `0x217F28`, `0x2172F8`, `0x217728`, `0x218F00` (`0x19F398`) | **Sun Occlusion, Auto-Exposure, Bloom & Lens Flares** (detailed in §4.4). |
| **7** | `0x1ADCD0` (`0x32D358` -> `0x1AF928` / `0x1A93D0`), `0x1A2190` | **2D HUD & Boost Overheat Radial Fan**: Resets identity matrix (`0x253368`), draws HUD overlays and overheat gauge. |

### 4.4 Post-Processing, Sun Occlusion & Auto-Exposure Internals `[PROVEN]`

All post-processing state lives in singleton `PostFxObj* g_postFx = *(PostFxObj**)0x32B8FC`:

1. **Sun Occlusion Readback (`0x21AF80` -> `0x2856D0`)**:
   - Projects sun world position to screen `(sx, sy)`.
   - Calls `0x2856D0` -> `sceGsExecStoreImage` with `sbp = 0x2000`, `psm = 0x3A` (`Z16S` 16-bit depth), rect `(sx - 8, sy - 8, 16, 16)`.
   - Counts unoccluded sky pixels (`z == farZ`) in the `16×16` patch to drive sunflare alpha in `0x218F00` -> `0x19F398` (sprites `WE_Flares_A` @ `0x219454`, `WE_Flares_B` @ `0x219470`).
   - **Enhancement Hook**: Replace GS->EE readback stall with a native OpenGL `GL_SAMPLES_PASSED` / depth-texture GPU occlusion query.
2. **Downsampled Scene RTT Readback (`0x217F28` -> `0x2857D0`)**:
   - Calls `0x2857D0` -> `sceGsExecStoreImage` with `sbp = 0x2800`, `psm = 0x02` (`CT16` `RGBA5551`), size `256×128` (or `256×64` in horizontal split-screen) into EE buffer `g_postFx->rttBuf` (`+0x98`).
   - Separate capture caller `0x15A290` -> `0x2857D0` reads `128×64 CT32` (`psm = 0`) for thumbnails/mirrors.
3. **CPU Auto-Exposure Luminance Meter (`0x2172F8`)**:
   - Samples a `16×16` grid of `RGBA5551` pixels from `g_postFx+0x98`.
   - Computes BT.601 luminance per sample:
     $$L = 0.30 \cdot R + 0.59 \cdot G + 0.11 \cdot B$$
   - Tracks `avgL` and `maxL`, blends `targetL = avgL + 0.17f * (maxL - avgL)`, and updates temporally smoothed eye-adaptation multiplier `g_postFx->dynExposure` (`+0xA8`).
4. **Fullscreen Exposure Scale Pass (`0x217728`)**:
   - Computes GS fixed-alpha intensity:
     $$\text{fix} = \lfloor \text{g\_postFx->baseExposure}(+0\text{x}50) \times \text{g\_postFx->dynExposure}(+0\text{xA8}) \times 128.0 \rfloor$$
   - Writes `ALPHA_1` fields `(A=1, B=2, C=2, D=2, FIX=fix)` into packet buffer `s2+0x2A..0x2E` — yielding GS blend equation $C_{\text{out}} = \frac{(C_d - 0) \cdot \text{FIX}}{128} + 0 = C_d \cdot \frac{\text{FIX}}{128}$ (the observed `(1, 2, 2, 2, fix=195)` fullscreen exposure scale!).
   - If `fix >= 255`: emits two passes — first with `FIX = 255`, second with `FIX = int(fix * 0.5f)` to exceed 2× exposure gain.
   - **Enhancement Hook**: Intercept `0x2172F8`/`0x217728` and feed `baseExposure * dynExposure` directly into a native HDR ACES/filmic tonemap + Kawase bloom + FXAA/MSAA shader in `gs_gl_backend`.

---

## 5. Card 2 VU1 Vehicle Shader Suite (Overlay B: `0x24C0`, `0x2860`, `0x2CB8`, `0x2B40`, `0x2928`, `0x31B0`)

### 5.1 Program Identification & Provenance `[PROVEN]`

Code hashes (FNV-1a 64, offset basis `0xcbf29ce484222325`, prime `0x100000001b3`), computed from `vu1_code_2860.bin`:

| Byte Range | FNV-1a 64 Hash | Contents |
|---|---|---|
| **Full 16 KiB VU1 code image** (`0x0000..0x4000`) | **`0xa446fbbbee287bb2`** | Runtime hash key for `ps2_vu1_hle_veh` |
| Active Overlay B code (`0x0000..0x3488`) | `0x22f130cf314ae9f2` | Common helpers + all 5 vehicle shader variants |
| Shared helper lower half (`0x0000..0x2000`) | `0xfdfb7f82a748c163` | Matrix concat, frustum cull, lighting, vertex & clip kernels |
| Vehicle overlay upper half (`0x2000..0x3488`) | `0x05b6a1469f233944` | Env-map `0x2270`, loader `0x24C0`, body `0x26B8`, 5 entry legs, unpackers, XGKICK |

- **ELF Provenance `[PROVEN]`**: Matches `SCES_555.73` `.vutext` `0x002BEB80..0x002C2038` byte-for-byte across 7 VIF1 `MPG` chunks (`6 × 0x800` B + `0x488` B tail, separated by 8-byte `MPG` headers).
- **7 E-Bit Leg Boundaries `[PROVEN]`**: `0x0280`, `0x0470`, `0x2850` (resumes at `0x2860`), `0x2918` (resumes at `0x2928`), `0x2B30` (resumes at `0x2B40`), `0x2CA8` (resumes at `0x2CB8`), `0x31A0` (resumes at `0x31B0`).

### 5.2 Execution Lifecycle: `MSCAL 0x24C0` -> `MSCNT` Entry Dispatch `[PROVEN]`

Unlike Overlay A (where `0x1B40` falls straight into `0x1C28`), Overlay B executes as a **loader leg (`MSCAL 0x24C0`)** followed by **one or more batch legs (`MSCNT`)**:

1. **`MSCAL 0x24C0`** (Vehicle Setup Loader):
   - Reads `vi04 = ILW.z 65(vi00)` (mode flags), `XTOP vi01`, `vi08 = ILW.x 0(vi01)`.
   - Conditional setup calls (encoded as `IBNE vi00, vi02, target` with return address in `vi15` delay slot):
     - If `vi04 & 0x002`: call `0x0000` (GIF/emit helper, returns to `0x2518`).
     - If `vi04 & 0x020`: call `0x0098` (secondary emit helper, returns to `0x2550`).
   - Reads **`vi09 = ILW.w 65(vi00)`** (**shader mode selector**).
   - Matrix staging:
     - If `vi04 & 0x001`: call `0x06A8` (translation-only concat using `q59`: translates `q12..15 -> q84..87`, `q8..11 -> q80..83`, `q16..19 -> q88..91`, `q4..7 -> vf01..vf04`).
     - Else: call `0x0480` (full 4×4 matrix multiply with object world matrix `q56..59` into `q84..87`, `q80..83`, `q88..91`, `vf01..vf04`).
   - Dynamic point-light inverse-world prep:
     - If `vi04 & 0x100`: call `0x0820` (if `vi04 & 1`, pure translation) or `0x0798` (transposes orthonormal 3×3 `q56..58` and computes $-R^T t$ into `q92..95`).
   - Identity UV basis initialization: sets `vf29 = (1,0,0,1)`, `vf30 = (0,1,0,1)`, `vf31 = (0,0,1,1)`:
     - If `!(vi04 & 0x200)`: stores `vf29..vf31` -> `q66..68` (Pass 1 UV matrix).
     - If `!(vi04 & 0x400)`: stores `vf29..vf31` -> `q74..76` (Pass 2 UV matrix).
   - Dispatches on `vi09` (`q65.w`), initializes Pass 1 active state (`q96.y = 62 (0x3E)`, `q97 = q61`, `q98 = q65`, `vi05 = 1`), and halts at an E-bit instruction so the next `MSCNT` enters the selected batch shader:

| `vi09` (`q65.w`) | Setup Stub & E-Bit PC | `MSCNT` Entry PC | Shader Variant | Passes |
|---:|---|---|---|---|
| `0` | `0x2820..0x2850[E]` | **`0x2860`** | Standard lit vehicle mesh (4-dir + optional point light) | 1 |
| `1` | `0x28E8..0x2918[E]` | **`0x2928`** | Alternate env-map/position variant (`0x10D0` + `0x2270`) | 1 |
| `2` | `0x2B00..0x2B30[E]` | **`0x2B40`** | Two-pass non-envmap vehicle mesh (base + decal/detail) | 2 |
| `3` | `0x2C78..0x2CA8[E]` | **`0x2CB8`** | Two-pass chrome/paint reflection vehicle mesh (base + spherical env-map `0x2270`) | 2 |
| `8` | `0x3170..0x31A0[E]` | **`0x31B0`** | Two-pass alternate kernel (`JALR` `0x10D0` / `0x1368`) | 2 |

### 5.3 VU1 Data Memory Map (Verified Against Live `vu1_data_2860.bin`) `[PROVEN / MEASURED]`

All block indices are 16-byte quadwords (`addr = block * 16`).

| VU1 Block(s) | Producer | Consumer(s) | Exact Contents (Verified in `vu1_data_2860.bin`) |
|---|---|---|---|
| `0..3` | Frame init | `0x1208` | Viewport / Z-scale constants (live: `z = -32750.0, +65500.0`, GS offset `2048.0`) |
| `4..7` | Frame init | `0x0480`/`0x06A8` | Screen-space MVP matrix (staged into `vf01..vf04`) |
| `8..11` | Frame init | `0x0480`/`0x06A8` | Standard clip-space MVP matrix (staged into `q80..83`) |
| `12..15` | Frame init | `0x0480`/`0x06A8` | 1/8 guard-band clip MVP matrix (staged into `q84..87`) |
| `16..19` | Frame init | `0x0480`/`0x06A8`, `0x2270` | Camera view matrix (`q16..17` also used by `0x2270` for reflection projection) |
| `20..21` | Frame init | Env/lighting | Camera up & forward basis vectors |
| `22..27` | Frame init | `0x0870` | 6 view-frustum clip planes |
| `28` | Frame init | `0x0870`, `0x1208` | Fog constants (live: `[0.49998, 1000.0, -0.001, 1000.0]`) |
| `32` | `0x3120` (RW) | `0x0000`, `0x1208`, `0x1368`, `0x3120` | **XGKICK double-buffer cursors** (live: `.x = 0x34E`, `.y = 0x1BE`, `.z = 0`, `.w = 2`; `0x3120` swaps `.x <-> .y` via 16-bit `ISW`) |
| `33..36` | Frame init | `0x1208` | GS GIFtag templates (`STQ` + `RGBAQ` + `XYZF2`, `NREG=3`) |
| `45..47` | EE per-obj | `0x0DA0` | Dynamic point light: `q45` world pos + radius, `q46` color, `q47` attenuation |
| `48..51` | EE per-obj | `0x09A0`/`0x0BB0` | Directional light direction matrix (3×4 packed 4 directional light vectors) |
| `52..55` | EE per-obj | `0x09A0`/`0x0BB0` | Directional light RGB colors (scaled by `1/128`) |
| `56..59` | EE per-obj | `0x0480`/`0x06A8`/`0x0798` | Object world matrix (`q56..58` 3×3 rotation, `q59` translation) |
| `60` | EE per-obj | `0x09A0`/`0x0BB0` | Ambient RGB color (scaled by `1/128`) |
| `61` | EE per-mat | `0x24C0`, `0x2CB8` | Pass 1 material diffuse color + alpha multiplier |
| `62..64` | EE per-mat | `0x3120` (`XGKICK 62`) | Pass 1 GS `A+D` header block (GIFtag + `TEX0_1` + `PRMODE`) |
| `65` | EE per-mat | `0x24C0`, `0x26B8`, `0x1208` | `.xy` Pass 1 UV bias, **`.z` mode flags (`vi04`, live `0x10E`)**, **`.w` shader mode (`vi09`)** |
| `66..68` | EE / `0x24C0` | Unpackers `0x2E00..0x3068` | Pass 1 UV transform matrix (`q66` scale, `q67` offset) |
| `69..71` | EE per-mat | `0x3120` (`XGKICK 69`) | Pass 2 GS `A+D` header block (GIFtag + `TEX0_2` + `PRMODE`, env/decal texture) |
| `72..76` | EE / `0x24C0` | `0x2B40`, `0x2CB8` | Pass 2 material color (`q72`), UV bias (`q73`), Pass 2 UV matrix (`q74..76`) |
| `80..91` | `0x0480`/`0x06A8` | `0x0870`, `0x09A0`, `0x0BB0`, `0x1368`, `0x2270` | Staged object matrices: `80..83` clip MVP, `84..87` 1/8 guard-band MVP, `88..91` object-to-view |
| `92..95` | `0x0798`/`0x0820` | `0x0DA0` | Inverse object world matrix ($R^T$ and $-R^T t$) for point light |
| `96` | `0x0870`/`0x24C0`/`0x2CB8` | `0x26B8`/`0x1368`/`0x3120` | `.x` clip status (`0`=inside, `1`=culled, `2`=clip-check needed; live `2`), `.y` active GS header block (`62` or `69`) |
| `97..98` | `0x24C0`/`0x2B40`/`0x2CB8`/`0x2270` | `0x1208` | Active pass material color (`q97`) and UV bias (`q98`) |
| `XTOP` (`216`/`616`) | EE VIF1 double-buf | `0x26B8`, `0x1208`, `0x2270` | Input vertex batch: `+0` AABB, `+1` GIFtag (`NLOOP = .x & 0x7FFF`), `+2..+57` positions (≤56 verts), `+58..+113` RGBA, `+114..+169` normals, `+170..+225` UVs |

### 5.4 Mode Flags (`vi04 = q65.z`) `[PROVEN]`

| Bit | Mask | Effect in Overlay B |
|---:|---|---|
| 0 | `0x001` | Translation-only world transform (`0x06A8` + `0x0820`) instead of full 4×4 (`0x0480` + `0x0798`) |
| 1 | `0x002` | Loader calls `0x0000` (emit helper) |
| 2 | `0x004` | Skip frustum cull `0x0870`; force `q96.x = 2` (clip-check active) |
| 3 | `0x008` | Vertex stream omits packed colors -> use pure directional+ambient kernel `0x0BB0` (and unpackers `0x2E00`/`0x2ED0`) instead of vertex-color modulated `0x09A0` (`0x2F88`/`0x3068`) |
| 4 | `0x010` | Positions are IEEE float (`0x2ED0`/`0x3068`) instead of packed `int16` (`0x2E00`/`0x2F88`) |
| 5 | `0x020` | Loader calls `0x0098` (secondary emit helper) |
| 7 | `0x080` | Skip secondary guard-band clip/ADC annotator `0x1368` |
| 8 | `0x100` | Enable dynamic point light (`0x0798`/`0x0820` inverse world + `0x0DA0` lighting pass) |
| 9 | `0x200` | Preserve EE-uploaded Pass 1 UV matrix `q66..68` (skip identity overwrite) |
| 10 | `0x400` | Preserve EE-uploaded Pass 2 UV matrix `q74..76` (skip identity overwrite) |

*(Live `vu1_data_2860.bin` shows `q65.z = 0x10E = 0x100 | 0x008 | 0x004 | 0x002`: point light enabled, normals-only lighting `0x0BB0`, skip cull `q96.x=2`, emit helper `0x0000`, packed int16 positions `0x2E00`.)*

### 5.5 Shared Body Prep (`0x26B8`) & Per-Vertex Math `[PROVEN]`

Called by `0x2860`, `0x2B40`, and `0x2CB8`:
1. **Batch Header & Cull**:
   - `vi06 = XTOP`, `vi07 = ILW.x 1(vi06) & 0x7FFF` (`NLOOP`).
   - If `!(vi04 & 0x004)`: call `0x0870` (AABB frustum test using `0(vi06)` and `q22..27`). If `vi02 == vi05` (`1`), batch is culled -> return immediately to E-bit loop.
   - Else: write `q96.x = 2`.
2. **Vertex Unpackers** (selected by `(vi04 & 0x08)` and `(vi04 & 0x10)`):
   - **`0x2E00`** (`!(flags&8) == false`, `!(flags&16)` -> normals-only, packed pos):
     - Pos (`top+2`): `ITOF12(raw) * 16.0f`
     - Normal (`top+114`): `ITOF0(raw) * 0x3C010204` (`1.0f / 127.0f` = `0.0078740157f`)
     - UV (`top+170`): `ITOF12(raw) * q66 + q67`
   - **`0x2ED0`** (normals-only, float pos): Pos untouched; Normal `* (1/127)`; UV `ITOF12 * q66 + q67`.
   - **`0x2F88`** (vertex-colored, packed pos) & **`0x3068`** (vertex-colored, float pos): Same as above, plus RGBA (`top+58`) unpacked via `ITOF0(raw) * 0x3C000000` (`1.0f / 128.0f`).
3. **4-Directional + Ambient Lighting (`0x0BB0` / `0x09A0`)**:
   - Transforms 4 directional light vectors `q48..50` into object space via `q88..90`.
   - Processes 4 vertices per loop iteration:
     $$C_i = \frac{\text{ambient}(q60)}{128} + \sum_{k=0}^{3} \max(N_i \cdot L_k,\, 0) \cdot \frac{C_{\text{light},k}(q52..55)}{128}$$
   - `0x0BB0` writes $C_i$ directly to `top+58+i`; `0x09A0` multiplies $C_i$ component-wise by unpacked vertex color `top+58+i`.
4. **Dynamic Point Light (`0x0DA0`, when `vi04 & 0x100`)**:
   - Transforms world point-light position `q45` into object space via inverse world matrix `q92..95`.
   - For each vertex $P_i$: computes $\vec{d} = P_{\text{light}} - P_i$ and squared distance $r^2 = |\vec{d}|^2$.
   - Computes $1/\sqrt{r^2}$ using VU1 IEEE-754 integer bit-hack with float constants `0x4EBE6B85` and `0x4DFDD917` (a fast single-step Newton-Raphson style reciprocal square root — **HLE must replicate bit-for-bit to match `MSAE_VU1_HLE_DIFF=1`**).
   - Evaluates $\max(N_i \cdot \hat{d},\, 0)$ attenuated by distance and `q47`, accumulates `* q46` into `top+58+i`.

### 5.6 Pass 1 & Pass 2 Execution (`0x1208`, `0x1368`, `0x3120`, `0x2270`) `[PROVEN]`

1. **Core Vertex Transform Kernel (`0x1208`)**:
   - Software-pipelined loop over `vi07` vertices writing 3 qwords/vertex (`[STQ][RGBAQ][XYZF2]`) + GIFtag at `ring = ILW.x 32(vi00)`:
     - Projects `P` by `vf01..vf04` -> `Q = 1.0f / clip.w`, `xyz_screen = clip.xyz * Q` -> `FTOI4.xyz` (saturating).
     - Color: `clamp(litColor * q97, 0.0f, 255.0f)` -> `FTOI0.xyzw`.
     - Fog: `clamp(fogA * Q + fogB, 0, 255)` from `q28` packed into `XYZF2.w`.
     - Texture coords: `STQ = ((UV + q98) * Q, Q)`.
2. **Secondary Guard-Band Clip / ADC Annotator (`0x1368`)**:
   - Skipped if `(vi04 & 0x080) || (q96.x == 0)`.
   - Identical architecture to Overlay A `0x0C38`: transforms vertices by clip MVP `q80..83` and 1/8 guard-band MVP `q84..87`, evaluates `CLIPw`, sets GS `ADC` (bit 15 of `XYZF2.z`) for clipped/out-of-guard-band triangles.
3. **Dual `XGKICK` & Ring Swap (`0x3120`)**:
   - Reads `vi01 = ILW.y 96(vi00)` (`62` for Pass 1, `69` for Pass 2) -> `XGKICK vi01` (sends material `TEX0`/`PRMODE` A+D header).
   - Reads `ring = ILW.x 32(vi00)` -> `XGKICK ring` (sends vertex strip).
   - Swaps `q32.x <-> q32.y` via **16-bit `ISW.x` / `ISW.y`** (upper 16 bits of word are untouched!).
4. **Pass 2 Spherical Reflection Env-Map in `0x2CB8` (`0x2D30..0x2DF0`) & `0x2270`**:
   - After Pass 1 completes, `0x2CB8` reloads `XTOP vi06`, sets Pass 2 active state (`q96.y = 69 (0x45)`, `q97 = q72`, `q98 = q73`), and calls **`0x2270`**:
     - Transforms each vertex position `P` (`top+2`) and normal `N` (`top+114`) into view space via `q88..91`.
     - Normalizes view vector $V = \text{normalize}(P_{\text{view}})$ via `RSQRT`.
     - Computes reflection vector:
       $$R = 2 (V \cdot N_{\text{view}}) N_{\text{view}} - V$$
     - Projects $R$ into spherical reflection UV space using `0.5 * [q16; q17]`, writing `(u, v)` into `top+170+i` and setting UV bias `q98 = (0.5, 0.5, 0.0, 0.0)`.
   - Re-executes `0x1208` -> `0x1368` -> `0x3120` (emitting the additive/alpha chrome/clearcoat reflection strip!), restores Pass 1 state (`q96.y = 62`, `q97 = q61`, `q98 = q65`), and halts at `0x2CA8[E]`.
   - **`0x2B40`** follows the exact same 2-pass flow without calling `0x2270` (instead re-transforming Pass 2 UVs with `q74..76`).

### 5.7 Register Contracts, Emulator Quirks & `MSAE_VU1_HLE_DIFF=1` Invariants `[PROVEN]`

- **Live Registers Across `MSCAL 0x24C0` -> `MSCNT`**:
  - `vf01..vf04`: staged screen MVP matrix (MUST persist from `0x24C0` into all subsequent `MSCNT` calls!).
  - `vi04`: mode flags (`q65.z`), `vi05 = 1` (cull sentinel), `vi08 = ILW.x 0(XTOP)`.
- **Critical PS2 VU1 Quirks to Match in HLE**:
  1. **MXCSR Round-Toward-Zero (`RZ`) & Denormal Flush (`FTZ`/`DAZ`)**: VU1 FMAC truncates toward zero (no round-to-nearest-even); HLE must match `ps2_vu1_upper.cpp` rounding (`FE_TOWARDZERO` or exact VU1 helper).
  2. **16-Bit `ISW` Semantics**: `0x3120` swaps `q32.x <-> q32.y` using `ISW`, which only modifies the low 16 bits of the 32-bit VU1 memory lane.
  3. **Exact Constants**: Normal unpack uses `0x3C010204` (`1/127`), color unpack uses `0x3C000000` (`1/128`), point-light inv-sqrt uses `0x4EBE6B85` / `0x4DFDD917`.
  4. **Double-Buffered `XTOP`**: Alternates between blocks `216` and `616` (`[MEASURED]`).
- **`MSAE_VU1_HLE_DIFF=1` & `ps2_vu1_tests.cpp` Unit-Test Invariants**:
  - Assert `hash(vu1Code) == 0xa446fbbbee287bb2ULL` before dispatching `0x24C0`/`0x2860`/`0x2B40`/`0x2CB8`/`0x2928`/`0x31B0`.
  - Differential verifier snapshots VU1 data mem + regs before `MSCAL`/`MSCNT`, runs both interpreter and HLE, and compares: (a) exact GIF XGKICK byte streams for both Pass 1 and Pass 2, (b) `q32.xy` cursor swap, (c) `q96..q98`, `vf01..vf04`, `vi04..vi05`.
  - Synthetic unit tests in `ps2_vu1_tests.cpp`: (1) `0x24C0` matrix staging for `vi04 & 1` vs full 4×4, (2) `0x2860` 4-dir + point light bit-hack exact match, (3) `0x2CB8` spherical reflection UV `0x2270` + dual XGKICK pass ordering & Pass 1 state restoration, (4) `0x0870` frustum cull early-out leaving `q32` untouched.
- **Modern Enhancement Hook (`gs_gl_backend` PBR Vehicle Shader)**:
  - Because `ps2_vu1_hle_veh` receives un-projected object-space positions, normals, UVs, 4 directional lights (`q48..55`), ambient (`q60`), point light (`q45..47`), and Pass 2 env-map material (`q69..76`), Part 2 can optionally tag and forward raw PBR vertex streams directly to a native OpenGL vehicle shader (per-pixel Blinn-Phong/GGX specular, real cubemap reflections replacing `0x2270`, normal maps, and smooth shadow/clearcoat blending).
