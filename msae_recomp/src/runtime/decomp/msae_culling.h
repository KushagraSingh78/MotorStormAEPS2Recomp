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

    // Read-only camera/frustum inputs observed by 0x253448 for downstream LOD/projection inspection.
    struct CullCameraInputs
    {
        uint32_t camPtr = 0u;
        float fovY = 0.0f;
        float nearZ = 0.0f;
        float farZ = 0.0f;
        float viewMat[16] = {};
        float frustumPlanes[4][4] = {};
        bool valid = false;
    };

    // Read-only helper extracting the exact guest camera/frustum inputs used by 0x253448.
    CullCameraInputs readCullCameraInputs(const uint8_t *rdram);

    // Last camera/frustum inputs captured during 0x253448 execution (read-only seam, zero behavioral effect).
    const CullCameraInputs &lastCullCameraInputs();

    // Scale far clip distance for extended draw distance (identity when drawDistScale == 1.0f).
    float applyDrawDistanceScale(float farZ, float drawDistScale);

    // Register culling/spatial hooks on PS2Runtime when MSAE_DECOMP_CULLING (or MSAE_DECOMP_ALL) is enabled.
    void installHooks(PS2Runtime &runtime);
} // namespace msae::decomp::culling
