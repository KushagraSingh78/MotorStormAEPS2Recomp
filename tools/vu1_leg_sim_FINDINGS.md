# VU1 Overlay A — validated leg model (Card 1 HLE reference)

(Copied from the session scratchpad; canonical copy now lives here next to
`tools/vu1_leg_sim.py`, the byte-exact Python simulator of the body leg, and
`tools/legdump_1..3_*.bin`, the full 16 KiB pre/post reference dumps.)

## Leg model (PROVEN, supersedes VU1_1C28_SPEC.md §11 where noted)
- One chunk per run() leg. MSCAL 0x1b40 = loader leg (0x1b40..0x1c20; E-bit on
  the 0x1c18 UPPER, 0x1c20 executes as the delay, exit pc = 0x1c28). Each MSCNT
  resumes at 0x1c28 = one body chunk, same exit. ~2 body legs per MSCAL.
- count = (W(top+1, 0) & 0x7FFF) — NLOOP of the GIFtag staged at qword top+1.
  Why: 0x1c48 ILW.x vi07, 1(vi06) loads the 0x8006-style word; 0x1c68
  IADDIU vi03,vi00,"-1" in THIS emulator decodes imm15 =
  (lo&0x7FF)|((lo>>10)&0x7800) = 0x7FFF (not -1!); 0x1ca0 IAND vi07 =
  vi07 & vi03 -> NLOOP. (IADDIU imm is 15-bit unsigned in this emulator.)
- Body flow for hot modes (0x14/0x16/0x94/0x96/0x06/0x04, all bit2 set):
  0x1c28 control (status W(92,0)=2 via ISW 16-bit), path B (bit4) at 0x1e50 or
  path A 0x1d30, kernel 0x09a0, then: bit7(0x80) set -> skip 0x0c38 (jump
  0x1d10); else status!=0 -> 0x0c38.
  0x0c38 ends JR vi15 where vi15=930 -> 0x1D10 (930*8!) — NOT 0x1d20:
  0x1d10 BAL 0x1f60 sets vi15=932 (BAL link goes to VIT=vi15); delay 0x1d18:
  vi01=W(92,1)&0xFFFF (=52).
  0x1f60: XGKICK vi01 (kick q52 header packet), ISW.y vi02 (16-bit) ->
  W(32,1)=old W(32,0), ISW.x vi03 -> W(32,0)=old W(32,1), XGKICK vi02 (kick
  the ring packet just written).
  JR vi15(932) -> 0x1D20 -> B 0x1c18 (delay 0x1d28: vi04=W(56,2)) -> 0x1c18
  vi05=1, E -> stop, pc=0x1c28.
- Body leg writes: ring packet at old W(32,0) (tag = qword top+1 verbatim +
  3 qwords/vertex), alpha region q(top+66..+66+count)
  (FTOI0(ITOF0raw(w)/128)), UV scratch q(top+130..), ring pair swap,
  W(92,0) status. Kick order: [52-header, ring].
- vi15 values: 921 (path B link from 0x1cb0) -> 923 (kernel link 0x1cc8,
  =0x1cd8/8) -> 930 (0x1cf0) -> 932 (BAL 0x1f60 link). vi13 = old ring x;
  vi10 = ring+1, +3/vertex.

## Emulator semantics quirks the HLE MUST replicate (validated in vu1_leg_sim.py)
1. fastNorm on FMAC operands: denormal->+-0, inf/nan->+-FLT_MAX.
2. Round-toward-zero everywhere: run() sets MXCSR 0x6000; JIT+interpreter
   compute with truncation. (Plain C++ floats under the same MXCSR match the
   JIT bit-for-bit.)
3. ITOF0/4/12/15 read the vf register's RAW 32 BITS as int32 (not the float,
   not s16!): ITOF12 = (int32)bits / 4096.0f. FTOI0/4/12 = vuFloatToInt(v,
   scale) with DOUBLE scaling + clamp.
4. JIT ISW/ISWR store only 16 bits per lane (movStore16BaseR12) — upper 16
   bits of each 32-bit word SURVIVE. Interpreter writes full 32 — production
   runs the JIT, so HLE = 16-bit. (Explains W(92,0)=0x3ead0002 garbage bits.)
5. IADDIU/ISUBIU imm15 = (lo & 0x7FF) | ((lo >> 10) & 0x7800) — 15-bit
   UNSIGNED, never negative ("−1" encodes as 0x7FFF). LQ/SQ/ILW/ISW/branch
   immediates are proper signed 11-bit.
6. BAL writes its link to vi[VIT] (bits 16-19); JR reads vi[VIS] (bits 11-14)
   — NOT symmetrical!
7. A-ops (MULA/MADDA etc. special 0x3C-0x3F) write ACC ONLY
   (applyFmacDestAcc); the disasm's printed dest register is misleading — fd
   is ignored. MADD/MUL main-group write vf[fd] only.
8. CLIP reads RAW register bits (no fastNorm) — 6 flags, queueClip ->
   clip=(clip<<6|f)&0xFFFFFF in fastMode. FCAND: vi1 = (clip & imm24)!=0;
   FCOR: vi1 = (clip|imm24)==0xFFFFFF.
9. DIV: num/den with den==0 -> +-FLT_MAX by sign; JIT uses divss.
10. MULA bc semantics: acc = vs*bc(lane); MADDA: acc = fastNorm(acc)+vs*bc.
11. Kernel stores: SQ.xyzw vf13, 1(vi10) [attr verbatim], SQ vf12, -3(vi10)
    [screen+Q], SQ vf09, -1(vi10) [FTOI4 xyz], SQ.w vf17, -4(vi10) [flag].
    vi10 = ring+1, +3/vertex.
    Epilogue: LQ vf07, 1(vi06) (tag) -> SQ vf07, 0(vi13); SQ.w vf17, -1(vi10)
    (delay of JR).

## Sim validation state
Ring output (the kicked GS bytes), alpha region, kicks, flow, register state
all byte-exact vs 3 full-leg dumps (tools/legdump_1..3_*.bin, captured with
MSAE_VU1_LEGPROBE/MSAE_VU1_LEGDUMP). Remaining diffs: path-B UV scratch stale
lanes (sim=stale vs JIT=0 — scratch only, never kicked) and 1-ULP Q values
from python rounding (vanish with C++ SSE arithmetic).

## Performance reality check (measured)
Dense window (MSAE_PERF_DETAIL): vu1 ~850-940ms/2s (~45% of frame, ~400K
legs/2s, ~1500 cyc/leg at ~1.7-2.2us/leg JIT-native), gif~150, vif1own~160,
dma~105, gs_up~33. Hand-C++ kernel HLE upside ~2-3x on the kernel loop ->
~1.5-2.5 ms/f total. NO_JIT (interpreter) ~8x slower — JIT already efficient.

## Implementation plan
1. Port vu1_leg_sim.py to C++: VU1Interpreter::hleTryLeg(entryPc) in
   ps2_vu1_hle.cpp (member fn, full private access; add decl to ps2_vu1.h
   public section; call from run() right after m_activeMemory assignment,
   behind MSAE_VU1_HLE_KERNEL, returning true -> set m_state.cycles and
   return early). Plain float math (mxcsr already truncation inside run).
2. Tight-loop the kernel + path B/A + 0x0c38; straight-line the rest. UV stale
   lanes: write 0 in z/w to match the JIT (verify with harness; flip if wrong).
3. In-process diff harness (MSAE_VU1_HLE_DIFF=1): snapshot 16KiB+vi/vf
   pre-leg, run HLE dry, restore, run JIT, compare full mem + kicked
   (addr,bytes) + vi — require 0 ring/kick mismatches over the race.
4. Cycle model: m_cycle += fitted estimate (~150 + count*40).
5. Then loader-leg HLE (straight-line), then measure FPS.
