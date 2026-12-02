#pragma once

// Strict 1:1 C++ decompilation of MotorStorm: Arctic Edge (SCES_555.73)
// Vehicle Geometry & Skinning Helpers (G6):
//   - 0x286078 (Skin A morph/damage dispatcher) covering all 4 kernels:
//       * 0x286B00: float  pos-only      (32B/v  -> 16B/v float pos, w preserved)
//       * 0x286BC0: float  pos+norm      (64B/v  -> 16B/v float pos + 4B/v int8 norm)
//       * 0x286DD8: packed pos-only      (16B/v  ->  8B/v int16 pos, origW preserved)
//       * 0x2870D0: packed pos+norm      (32B/v  ->  8B/v int16 pos + 4B/v int8 norm)
//   - 0x288718 (Skin B skeletal/suspension/driver dispatcher) covering all 8 kernels:
//       * 0x289210: packed 2-bone pos-only (32B/2v -> 8B/v int16 pos)
//       * 0x2893B0: packed 2-bone pos+norm (48B/2v -> 8B/v int16 pos + 4B/v int8 norm)
//       * 0x289618: packed 4-bone pos-only (32B/v  -> 8B/v int16 pos)
//       * 0x289770: packed 4-bone pos+norm (32B/v  -> 8B/v int16 pos + 4B/v int8 norm)
//       * 0x289950: float  2-bone pos-only (64B/2v -> 16B/v float pos)
//       * 0x289A38: float  2-bone pos+norm (80B/2v -> 16B/v float pos + 4B/v int8 norm)
//       * 0x289BB8: float  4-bone pos-only (48B/v  -> 16B/v float pos)
//       * 0x289C80: float  4-bone pos+norm (48B/v  -> 16B/v float pos + 4B/v int8 norm)
//
// Uses SSE2/AVX2 directly on guest RDRAM, bypassing fromSPR/toSPR Scratchpad round-trips
// while preserving exact byte parity with the original VU0 microprograms.
// Gated behind MSAE_DECOMP_VEHSKIN=1 (or MSAE_DECOMP_ALL=1) and wired into MSAE_DECOMP_DIFF=1.

#include "ps2_runtime.h"

#include <cstdint>

namespace msae::decomp::vehskin
{
    bool isEnabled();
    void installHooks(PS2Runtime &runtime);

    // Pure kernels (directly unit-testable with zero runtime dependency).
    void runSkinA_286B00_FloatPos(const uint8_t *src, const float blend4[4], uint32_t verts, uint8_t *dstPos);
    void runSkinA_286BC0_FloatPosNorm(const uint8_t *src,
                                      const float blend4[4],
                                      uint32_t verts,
                                      uint8_t *dstPos,
                                      uint8_t *dstNorm);
    void runSkinA_286DD8_PackedPos(const uint8_t *src, const float blend4[4], uint32_t verts, uint8_t *dstPos);
    void runSkinA_2870D0_PackedPosNorm(const uint8_t *src,
                                       const float blend4[4],
                                       uint32_t verts,
                                       uint8_t *dstPos,
                                       uint8_t *dstNorm);

    void runSkinB_289210_Packed2BonePos(const uint8_t *src, const float *vu0Data, uint32_t verts, uint8_t *dstPos);
    void runSkinB_2893B0_Packed2BonePosNorm(const uint8_t *src,
                                            const float *vu0Data,
                                            uint32_t verts,
                                            uint8_t *dstPos,
                                            uint8_t *dstNorm);
    void runSkinB_289618_Packed4BonePos(const uint8_t *src, const float *vu0Data, uint32_t verts, uint8_t *dstPos);
    void runSkinB_289770_Packed4BonePosNorm(const uint8_t *src,
                                            const float *vu0Data,
                                            uint32_t verts,
                                            uint8_t *dstPos,
                                            uint8_t *dstNorm);
    void runSkinB_289950_Float2BonePos(const uint8_t *src, const float *vu0Data, uint32_t verts, uint8_t *dstPos);
    void runSkinB_289A38_Float2BonePosNorm(const uint8_t *src,
                                           const float *vu0Data,
                                           uint32_t verts,
                                           uint8_t *dstPos,
                                           uint8_t *dstNorm);
    void runSkinB_289BB8_Float4BonePos(const uint8_t *src, const float *vu0Data, uint32_t verts, uint8_t *dstPos);
    void runSkinB_289C80_Float4BonePosNorm(const uint8_t *src,
                                           const float *vu0Data,
                                           uint32_t verts,
                                           uint8_t *dstPos,
                                           uint8_t *dstNorm);
} // namespace msae::decomp::vehskin
