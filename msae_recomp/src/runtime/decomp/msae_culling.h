#pragma once

#include "ps2_runtime.h"

#include <cstdint>

namespace msae::decomp::culling
{
    bool isEnabled();

    // Pure math cores (unit-testable without full PS2Runtime).
    uint32_t frustumCullCorners(const float viewMat[16],
                                const float frustumPlanes[4][4],
                                float nearZ,
                                float farZ,
                                const float (*corners)[4],
                                uint32_t count,
                                const float worldMat[16],
                                float *outMinZ);

    int32_t testObbDirectionalOverlap(const float dirVec[4],
                                      const float matA[16],
                                      const float halfExtA[3],
                                      const float matB[16],
                                      const float halfExtB[3],
                                      float scratchCornersOut[8][4]);

    // Scale far clip distance for extended draw distance (identity when drawDistScale == 1.0f).
    float applyDrawDistanceScale(float farZ, float drawDistScale);

    // Register culling/spatial hooks on PS2Runtime when MSAE_DECOMP_CULLING (or MSAE_DECOMP_ALL) is enabled.
    void installHooks(PS2Runtime &runtime);
} // namespace msae::decomp::culling
