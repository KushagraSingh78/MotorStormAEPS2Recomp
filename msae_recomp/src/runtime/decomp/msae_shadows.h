#pragma once

#include "ps2_runtime.h"

#include <cstdint>

namespace msae::decomp::shadows
{
    bool isEnabled();

    // Pure unit-testable math helpers matching SCES_555.73 0x1794C0 1:1.
    float computeBlobShadowAlpha(float flatFwdX,
                                 float flatFwdZ,
                                 bool airborneCheck,
                                 int32_t wheelCount,
                                 float wheelMinClearance,
                                 float fltMaxInit);

    void buildBlobShadowProjection(const float vehPos[3],
                                   const float rawFwdXZ[2],
                                   float scaleU,
                                   float scaleV,
                                   float fwdOffset,
                                   float outOrigin[4],
                                   float outUvBasis[4]);

    void accumulateShadowBoundsExact(const float (*verts)[4],
                                     uint32_t vertCount,
                                     float initMin,
                                     float initMax,
                                     float outMin[3],
                                     float outMax[3]);

    // Read-only diagnostic/seam snapshot of the latest blob-shadow pass.
    // Populated during 1:1 execution with zero behavioral change so a future
    // native GL shadow-map renderer can inspect or cleanly isolate the blob pass.
    struct BlobShadowEntrySnapshot
    {
        uint32_t vehiclePtr = 0u;
        uint32_t materialPtr = 0u;
        float origin[4] = {};
        float uvBasis[4] = {};
        float alpha = 0.0f;
        uint32_t submittedVertCount = 0u;
        bool usedFrameCache = false;
    };

    struct BlobShadowPassSnapshot
    {
        uint32_t frameCounter = 0u;
        uint32_t totalVehicles = 0u;
        uint32_t submittedCount = 0u;
        static constexpr uint32_t kMaxEntries = 16u;
        BlobShadowEntrySnapshot entries[kMaxEntries] = {};
    };

    const BlobShadowPassSnapshot &lastPassSnapshot();

    // Register vehicle blob-shadow hooks on PS2Runtime when MSAE_DECOMP_SHADOWS (or explicit MSAE_DECOMP_ALL=1) is enabled.
    void installHooks(PS2Runtime &runtime);
} // namespace msae::decomp::shadows
