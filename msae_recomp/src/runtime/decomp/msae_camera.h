#pragma once

#include "ps2_runtime.h"

#include <cstdint>

namespace msae::decomp::camera
{
    bool isEnabled();

    // Pure math core (unit-testable without full PS2Runtime).
    void buildPerspectiveMatrix(float outMat[16],
                                float left,
                                float right,
                                float bottom,
                                float top,
                                float nearZ,
                                float farZ);

    void buildFrustumPlaneBlocks(float frustumBlock[16],
                                 float guardBandBlock[16],
                                 float fovY,
                                 float aspect,
                                 float dispW,
                                 float dispH);

    // Apply optional FOV, ultrawide aspect, and far-plane scaling (identity when stock values are passed).
    void applyCameraEnhancements(float &fovY,
                                 float &aspect,
                                 float &farZ,
                                 float fovScale,
                                 float fovDeg,
                                 float customAspect,
                                 float drawDistScale);

    // Register camera hooks on PS2Runtime when MSAE_DECOMP_CAMERA (or MSAE_DECOMP_ALL) is enabled.
    void installHooks(PS2Runtime &runtime);
} // namespace msae::decomp::camera
