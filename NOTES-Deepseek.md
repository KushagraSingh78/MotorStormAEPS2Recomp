# NOTES-Deepseek.md — operator handoff for the next instance of me

Written at the end of a long session on MotorStorm: Arctic Edge (PS2) → `msae_recomp`.
Read this before touching anything. It is the stuff that cost me real time.

Repo root: `C:\Users\Admin\Documents\MotorStormAEPS2Recomp`
Shell I use: **Git Bash** (paths `/c/Users/...`). The user runs **PowerShell 5.1** — never `&&`, use `; if ($LASTEXITCODE -eq 0) { ... }`.
**The tree is NOT a git repository.** There is no undo. Prefer `edit` with exact anchors over whole-file rewrites.

---

## 1. First 10 minutes

```bash
cd /c/Users/Admin/Documents/MotorStormAEPS2Recomp

# rebuild both targets (incremental: ps2_runtime ~2-3 min, msae_recomp link ~2-4 min w/ LTCG)
cmake --build PS2Recomp/out/build --config Release --target ps2_runtime -j 16
cmake --build msae_recomp/build --config Release --target msae_recomp -j 16

# canonical in-race run (~80 s reaches the race; 45 s only reaches menus)
MSAE_AUTOPAD=1 MSAE_FPS_LOG=1 MSAE_GS_BACKEND=gl MSAE_RES_SCALE=2 MSAE_ASPECT=16:9 \
  MSAE_MAX_FPS=120 timeout 80 ./msae_recomp/build/Release/msae_recomp.exe ./game_data/SCES_555.73 \
  > logs/run.log 2>&1
```

Budget per turn is roughly **1–2 builds + 1–2 runs**. Plan the turn around that.

`MSAE_AUTOPAD` schedule (time-based, wall clock): 8–23 s presses Cross/Start through the intro, <65 s taps Cross to advance menus, **>65 s holds R2+Cross = actually racing**. Anything before ~65 s is not in-race data.

---

## 2. Taking a screenshot / seeing a frame (this is the big unlock)

I cannot see the screen. Three ways to get eyes on output, in order of cost:

**a) RenderDoc thumbnail — best, I can read the PNG myself.**
`renderdoccmd` is installed at `C:\Program Files\RenderDoc\renderdoccmd.exe`.

The runtime already auto-captures when `MSAE_RDOC_CAPTURE_SEC=<seconds>` is set (it calls `StartFrameCapture` once, N seconds after start; requires the build to have found `renderdoc_app.h`).

```powershell
$env:MSAE_GS_BACKEND="gl"; $env:MSAE_RES_SCALE="2"; $env:MSAE_MAX_FPS="120"; $env:MSAE_AUTOPAD="1"
$env:MSAE_ASYNC_GIF="0"          # capture needs synchronous GIF
$env:MSAE_RDOC_CAPTURE_SEC="55"  # ~race time
.\msae_recomp\build\Release\msae_recomp.exe .\game_data\SCES_555.73 2> .\logs\rdoc.txt
# the .rdc lands next to the exe / cwd; find it, then:
& 'C:\Program Files\RenderDoc\renderdoccmd.exe' thumb .\frame.rdc .\logs\frame.png
```
Then `read_file` the `.png` — image files come back as the image itself.

**b) External capture** (from handoff.md):
```powershell
& 'C:\Program Files\RenderDoc\renderdoccmd.exe' capture -d <cwd> -c <capture-dir> -w <exe-path>
```

**c) CPU backend for ground truth pixels:** `MSAE_GS_BACKEND=cpu` (`gs_cpu_backend.cpp` must stay untouched). ~30 FPS, but it is the reference renderer.

Note: on a headless/non-composited session `PrintWindow` gives white — use the thumbnail path, not screen grabs.

---

## 3. Env vars that exist (check here before writing new ones)

### Frame rate / pacing (I wrote these)
| var | meaning |
|---|---|
| `MSAE_MAX_FPS=<n>` | target: `30..180`, `0` = uncapped. Drives host pacer + virtual VBlank + guest 30 FPS alarm unlock. `MSAE_TARGET_FPS` still works as a legacy alias. |
| `MSAE_AUTO_FRAMESKIP=1` | drop host draw/present when behind; `MSAE_MAX_FRAMESKIP=<n>` cap (default 2). Measured +10–15 % guest throughput, ~50 % frames skipped. |

### My parity / instrumentation harnesses
| var | what it does | state |
|---|---|---|
| `MSAE_QSORT_DIFF=1` | per-call parity of native qsort vs lifted `0x299E38`; logs `KEY MISMATCH` + `atexit` summary | **shipped, 0 mismatches** |
| `MSAE_QSORT_NATIVE=0` | kill switch → lifted qsort (A/B) | shipped |
| `MSAE_QSORT_LOG=1` | comparator/elemSize inventory | shipped |
| `MSAE_QSORT_EXPERIMENTAL=1` | enables the 2 comparators that showed divergence | off by default |
| `MSAE_VU1_1C28_AUDIT=1` | read-only VU1 census: code hash, `vi04` histogram, XTOP, PRIM | shipped |
| `MSAE_VU1_HLE=1` | Card 1 gate **measurement only** — never skips the JIT | shipped, inert |
| `MSAE_VU1_HLE_DIFF=1` | 3-sample empirical probe dump (inputs, matrices, output qwords) | shipped |
| `MSAE_VU1_HLE_EMPTY=1` | would skip empty batches — **DO NOT ENABLE**, model verified wrong | off, `skipped=0` |
| `MSAE_GS_DIGEST=1` | per-2048-draw window FNV hashes of GS register writes + submitted vertices | new; see §5 |
| `MSAE_PAD_REPLAY=<file>` | deterministic input replay from `[input]` log lines | new; see §5 |

### Pre-existing ones worth knowing
`MSAE_GS_BACKEND=gl|cpu`, `MSAE_RES_SCALE=1..4`, `MSAE_ASPECT=16:9|4:3`, `MSAE_FPS_LOG=1`, `MSAE_PERF_DETAIL=1`, `MSAE_VU1_PROF=1`, `MSAE_VU1_DUMP=1`, `MSAE_VU1_EXACT=1` (slow reference path), `MSAE_ASYNC_GIF=0`, `MSAE_RDOC_CAPTURE_SEC`, `MSAE_AUTOPAD`, `MSAE_PAD_LOG`, `MSAE_INPUT_LOG`, `MSAE_RUMBLE`, `MSAE_STICK_DEADZONE`.

**Rule:** every feature I add must be default-OFF and I must verify the OFF state produces zero output/behaviour change (grep the log for the tag; expect 0).

---

## 4. Measurement traps I actually fell into

1. **`vif1=` used to include all of VU1.** `recordVif1` wraps `processVIF1Data`, which invokes the MSCAL/MSCNT callbacks. Fixed: the `[fps]` line now prints `vif1=…(own)` and `vu1nest=…`, which sum to the old number. I once recommended "pivot to VIF1, it's 50 % of the frame" — wrong, it is **7 %**.
2. **`MSAE_PERF_DETAIL=1` costs FPS** (50–53 vs 68). Never quote a profiled FPS as the in-race number.
3. **Wall-clock windowing doesn't align between runs.** Any digest/stat windowed on seconds shifts by whole frames. Window on **draw counts** or guest frames.
4. **FPS depends heavily on race position**: 55–67 in the dense pack, 88–96 on open track, ~68 average. A single window tells you nothing.
5. **`[vu1:prof]` `calls=` counts per-invocation, and ns/cyc is already near floor** — do not "optimize the VU1 JIT" on intuition, see §6.
6. **Instrumentation on the wrong function returns 0 and looks like a finding.** My `XGKICK` counter at `startXgkick` and at the drain-submit site reported 0 for 450 k runs; the live emitters are `finishXgkick()` and the contiguous fast path in `ps2_vu1_core.cpp`. Always prove a new counter fires at the expected magnitude before believing it (expected ≈ draw-batch count).
7. **Measured: ~443 k VU1 runs / 2 s, of which 64 % emit exactly 2 packets (the `0x1f60` pair), 23 % emit none.** No sub-batch chain. See `VU1_1C28_SPEC.md` §8.8.

---

## 5. What I built and verified (baseline numbers to compare against)

### Frame budget, in-race, 2x res, 61 FPS → 16.3 ms/frame
| item | ms/frame | share |
|---|---|---|
| **VU1 execution** | 6.6 | **41 %** |
| lifted EE + runtime | ~5.3 | 32 % |
| VIF1 own decode | 1.2 | 7 % |
| gif arbiter | 1.0 | 6 % |
| vu0 (COP2 macros) | 1.0 | 6 % |
| dma | 0.8 | 5 % |
| pres | 0.4 | 2.5 % |

Unprofiled in-race FPS measured today: **avg ~68** (pack 55–67, open 88–96). Frameskip off.

### `MSAE_GS_DIGEST=1` — parity oracle
Emits `[gsdigest] win=N draws=… verts=… writes=… state=0x… vertex=0x… secs=…` every 2048 draws, hashes reset per window.
- **state hash is reproducible across runs** (34/40 windows identical with replay in place) → usable as a pass/fail regression gate for GS state, draw counts, culling changes, GS/GL refactors.
- **vertex hash is NOT reproducible cross-run** (0/40): EE cycles are wall-clock paced, so simulation content varies. Do **not** try to validate a VU1 vertex HLE with it — use the in-process `MSAE_VU1_HLE_DIFF` style (both paths, same frame) instead.
- `MSAE_ASYNC_GIF=0` makes state determinism *worse* (12/40). Leave async on.

### `MSAE_PAD_REPLAY=<file>` — deterministic input
Parses `[input] t=…s port=… raw=0x… L=(x,y) R=(x,y)` lines (produced by `MSAE_INPUT_LOG=1`, extracted by the `play_*.bat` wrappers) and drives the pad override. Verified: 232 records armed, per-window draw/vertex counts become identical run to run.
Make a replay file with: `grep "\[input\]" logs/run1.log > logs/replay1.txt`.

---

## 6. Where the performance actually is (measured, don't re-litigate)

- **VU1 is 41 % and it is genuine work**: 555 M VU cycles per 2 s ≈ 94 % of a real VU1's throughput, executed at **1.48 ns/cycle** (2.3× faster than real hardware's 3.39). The exact interpreter path (`MSAE_VU1_EXACT=1`) runs at **59 ns/cycle / 1.84 FPS** — the JIT is **40× faster**. There is no easy fat left; `#3 VU1 JIT per-cycle` was investigated and **dropped**.
- The only way to cut VU1 materially is **emulate fewer cycles** = Card 1 HLE.
- Blocked: skipping empty batches (needs a discriminator that isn't knowable before the run).
- Worth doing: GS/GL submission (#4, needed past ~90 FPS), VU0-heavy lifted EE (#5, `0x264B30` / `0x202E08`).

---

## 7. Card 1 state (VU1 `0x1b40` → `0x1c28`), so I don't redo the decode

Full detail in `VU1_1C28_SPEC.md` (§7.5, §8.4, §8.5). Summary of what is **proven**:
- Code hash **`0x92b9714528fe41cd`** over the full 16 KiB image (matches offline FNV of `tools/vu1_code_1c28.bin`).
- **`0x1c28` is never MSCAL'd directly** — `0x1b40` falls through into it. Hook the `0x1b40` entry.
- `vi04` lives at **`vuMem + 0x388`** (`ILW` in this emulator is `(vi[base]+imm)*16`, lane from the dest mask). Histogram in-race: `0x14` 61 %, `0x16` 25 %, `0x94` 6.5 %, `0x06` 3 %, `0x96` 1.6 %, `0x04` 1 %, 12 distinct total.
- **`0x0c38` is on the dominant path (~87 %)**, not rare: it re-transforms by globals `80..83`, 4-corner `CLIPw` vs `84..87`, and only ORs flag bits into the output `w` word.
- `(top+1).x == 0` = empty batch, and there are **two kinds**: 58 % run the body and swap `32(vi00)`, 42 % never enter the body. Not predictable at the seam → skip unsafe.
- MVP is **column-major**: `clip.xyzw = vf04 + vf01*x + vf02*y + vf03*z`, all four components in one shot; `vf01..vf04` are live in `runtime.vu1().state().vf[1..4]`.
- For the sampled `0x14` batch, `vf1..vf4` was **identity + viewport** and positions at `XTOP+2` were **packed int16 (1/256)**, i.e. that batch looked like 2D/HUD content, not world geometry. **Open question: which mode carries the most *vertices* (not calls)** — a `vi04` histogram weighted by `count` is the next cheap step and decides whether the HLE is worth building.
- `0x0480` = column-major 4×4 × 4×4 concat → globals `84..87`; my model matches the JIT on **99.99 %** of batches.
- Tooling: `tools/vu1_disasm_local.py` — validated VU1 decoder (`--verify` → 445/450 lines, `--range 0x1b40 0x1c28`).

---

## 8. Editing pitfalls that cost me whole turns

1. **CRLF.** Most `.cpp` are CRLF. Python patching with `newline=""` + `\n` anchors silently fails to match. Always:
   `raw=open(p,"rb").read(); c=b"\r\n" in raw; s=raw.decode().replace("\r\n","\n")` … then write back with `.replace("\n","\r\n")` if `c`.
2. **Never put `\n` inside a C string literal through a bash heredoc** — it becomes a real newline and breaks the build (`C2001: newline in constant`). Use `chr(92)+'n'` in Python, or the `edit` tool.
3. **`edit` tool is safer than Python** for anything with escaping. Python is only better for repetitive/line-indexed surgery.
4. Anchors that look unique often aren't (`culled_skipped=%llu` matched two different printf lines and I corrupted both). Re-grep after every patch
   (`grep -n "<new text>" file`) before building.
5. Shared headers `ps2_memory.h`, `ps2_runtime.h`, `gs_frontend.h` are the PCH — avoid editing them (rebuild cost explodes). Editing `gs_frontend.cpp` / `ps2_runtime.cpp` / `Pad.cpp` is fine (source, not header).
6. **Never hand-edit `msae_recomp/src/recompiled/`** — generated output.
7. After a run, check for stray processes: `tasklist | grep -i msae_recomp` (should be none).

---

## 9. Process discipline (the meta-lesson of this session)

- **Build the oracle before the optimization.** Every task with a numeric/self-verifying check shipped (qsort, pacer, frameskip, digest, replay). Every task needing visual equivalence stalled (Card 1: 8 passes, thousands of lines of decode, zero shipped code).
- **Do not run more than 2 consecutive decode-only passes.** If a pass produces no code or measurement, change target next turn.
- **Distrust your own instrumentation first.** Two of my biggest wastes were a double-counted timer and a wall-clock window. Add a self-consistency check.
- **Prefer "measure once, decide" over "decode further":** #2 and #3 both resolved in a *single* measured pass, while Card 1's static decode kept producing new facts that invalidated the previous model.
- When a task turns out to be unexpectedly large, say so with the numbers rather than emitting another partial.

---

## 10. Open threads, in the order I'd take them

1. **Vertex-weighted `vi04` histogram** (one probe change) — decides whether Card 1 HLE targets `0x14` (its layout is still unproven) or `0x94`/`0x96` (bit 7 skips `0x0c38`, materially simpler).
2. **#4 GS/GL submission** — 450 draws/frame at 7.7 µs; must roughly halve to survive >90 FPS. Use `MSAE_GS_DIGEST` as the gate (state hash is reproducible).
3. **#5 VU0-heavy lifted EE** — `0x264B30` (2 455 VU0 ops), `0x202E08` (866 VU0 ops). Verify-then-replace each with `MSAE_<NAME>_NATIVE=0` kill switch, same discipline as qsort.
4. **Cross-run vertex determinism** (only if Card 1 becomes the main line): needs guest-level determinism, i.e. cycle-locked EE pacing instead of wall-clock — a large change; until then use in-process diffing.
