#pragma once

#include <cstdint>

class PS2Runtime;
struct VU1State;

// Card 1 Pass 2 - VU1 Overlay A (`0x1b40` -> `0x1c28`) host fast path.
//
// Only the parts that Pass 1.5 proved are active. Everything else is measured and
// counted, never acted on, so enabling this can never change what is drawn until a
// mode is explicitly opted into.
//
//   MSAE_VU1_HLE=1        enable the fast path at all (default 0: the JIT runs and
//                         nothing here is touched apart from one cached bool test)
//   MSAE_VU1_HLE_CULL=1   additionally skip VU1 execution for chunks that the host
//                         AABB test proves fully outside the frustum (writes the
//                         same clip-status word 0x0870 would have written)
//   MSAE_VU1_HLE_DIFF=1   reserved for the vertex differential test; currently the
//                         probe only (no vertex HLE is submitted yet)
namespace msae_gs
{
    struct DirectTriStripHeader;
    struct DirectStripVertex;
    struct GpuVu1ChunkHeader;
    struct GpuVu1RawVertex;
}

namespace ps2_vu1_hle
{
    struct GateResult
    {
        bool programMatched = false;   // code hash + entry PC
        bool fastPath = false;         // full fast-path predicate held
        bool culled = false;           // host AABB test says: fully outside
        bool needsFallback = false;    // unsupported mode/setup bit, or partial clip
        uint32_t flags = 0;            // vi04 as actually loaded by ILW.z
        uint32_t vertexCount = 0;
        uint32_t prim = 0;
        uint32_t clipStatus = 0;
    };

    // Returns true when the caller must NOT run `m_vu1.execute` for this MSCAL
    // (i.e. the batch was culled and the clip-status word was written).
    bool interceptMscal(PS2Runtime &runtime,
                        uint8_t *vu1Code,
                        uint8_t *vu1Data,
                        uint32_t startPC,
                        uint32_t top,
                        uint32_t itop);

    void afterVu1Execute(uint8_t *vu1Data);

    void logCounters();

    // Offset of vi04's source inside VU1 data memory, proven against
    // ps2_vu1_lower.cpp: `ILW` computes `addr = (vi[index] + imm) * 16` and the lane
    // comes from the dest mask (ILW.z -> component 2). So 56(vi00).z lives at
    // qword 56 + 8 bytes = 0x388.
    constexpr uint32_t kVi04ByteOffset = 56u * 16u + 8u;

    // Measured in-race vi04 distribution (Pass 2B, 48 s capture, 640 967 MSCALs, only
    // 12 distinct values in total):
    //   0x0014 61.3%  bits 2+4    no cull (status forced to 2), path B (UV base 130)
    //   0x0016 24.8%  bits 1+2+4  as above plus the 0x0000 emit-helper call
    //   0x0094  6.5%  bits 2+4+7  bit 7 skips 0x0c38 -> straight to XGKICK
    //   0x0006  3.2%  bits 1+2
    //   0x0096  1.6%  bits 1+2+4+7
    //   0x0004  1.1%  bit 2 only
    // Bit 2 (0x4) skips the 0x0870 cull, bit 4 (0x10) selects path B, bit 7 (0x80)
    // skips the 0x0c38 secondary transform, bit 1 (0x2) makes the loader call 0x0000.
    // Only these values are allowlisted; anything else falls back to the JIT untouched.
    constexpr uint16_t kSupportedModeValues[] = {0x0014u, 0x0016u, 0x0094u, 0x0006u, 0x0096u, 0x0004u};

    constexpr bool isSupportedMode(uint16_t vi04)
    {
        for (uint16_t value : kSupportedModeValues)
        {
            if (value == vi04)
            {
                return true;
            }
        }
        return false;
    }

    // Bit 2 makes 0x1c28 force the clip status to 2 and skip 0x0870 entirely, so the
    // host probe must not invent a cull for those batches.
    constexpr uint16_t kModeSkipCull = 0x0004u;
    // Bit 4 selects path B, whose UV stream lives at qword 130 instead of 66.
    constexpr uint16_t kModePathB = 0x0010u;
    // Bit 7 jumps straight to XGKICK, skipping the 0x0c38 secondary transform.
    constexpr uint16_t kModeSkipSecondary = 0x0080u;

    struct Vu1HleLegContext
    {
        VU1State *state = nullptr;
        const uint8_t *vuCode = nullptr;
        uint32_t codeSize = 0u;
        uint64_t codeGeneration = 0ull;
        uint8_t *vuData = nullptr;
        uint32_t dataSize = 0u;
        void *xgkickUser = nullptr;
        void (*xgkick)(void *user, uint32_t qwordAddr) = nullptr;
        // Optional Direct VBO fast-path callback (MSAE_DIRECT_VBO=1, non-diff, GL backend).
        // Returns true if the pre-transformed triangle strip was accepted directly by GSGlBackend;
        // returns false to cleanly fall back to materializing VU1 RAM + xgkick.
        bool (*directTriStrip)(void *user,
                               const msae_gs::DirectTriStripHeader *hdr,
                               const msae_gs::DirectStripVertex *verts) = nullptr;
        bool (*gpuVu1Chunk)(void *user,
                            const msae_gs::GpuVu1ChunkHeader *hdr,
                            const msae_gs::GpuVu1RawVertex *verts) = nullptr;
        uint64_t cyclesExecuted = 0ull;
    };

    bool kernelHleEnabled();
    bool kernelHleDiffEnabled();
    bool directVboEnabled();
    bool gpuVu1HleEnabled();
    // Test helper: -1 = follow MSAE_DIRECT_VBO env (default 0), 0 = force off, 1 = force on.
    void setDirectVboOverrideForTests(int mode);
    bool tryRunOverlayALeg(Vu1HleLegContext &ctx);

    // Card 2 - VU1 Overlay B vehicle shader suite (hash 0xa446fbbbee287bb2):
    //   0x24c0 loader, 0x2860 (mode 0), 0x2928 (mode 1), 0x2b40 (mode 2),
    //   0x2cb8 (mode 3), 0x31b0 (mode 8).
    // Opt-in via MSAE_VU1_HLE_CARD2=1 (or MSAE_DECOMP_ALL=1 unless overridden
    // by MSAE_VU1_HLE_CARD2=0); diff-verified via MSAE_VU1_HLE_DIFF=1.
    bool card2HleEnabled();
    bool isOverlayBEntryPc(uint32_t pc);
    bool tryRunOverlayBLeg(Vu1HleLegContext &ctx);

    // Remaining 3D World/Terrain/Foliage VU1 overlays:
    //   Slot 3 (Overlay D, prefix hash 0xf4e9419be162c927): 0x1dd8 loader, 0x1f08 two-pass terrain/detail.
    //   Slot 5 (Overlay F, prefix hash 0x9b049c27e8531a19): 0x1340 loader, 0x1440 Mode 0, 0x14e0 Mode 1.
    // Opt-in via MSAE_VU1_HLE_WORLD=1 (or MSAE_DECOMP_ALL=1 unless overridden
    // by MSAE_VU1_HLE_WORLD=0); diff-verified via MSAE_VU1_HLE_DIFF=1.
    bool worldHleEnabled();
    bool isWorldOverlayEntryPc(uint32_t pc);
    bool tryRunWorldOverlayLeg(Vu1HleLegContext &ctx);
}
