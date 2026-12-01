#pragma once

#include "ps2_runtime.h"

#include <cstdint>

namespace msae::decomp::postfx
{
    bool isEnabled();

    // Pure math / state helpers (unit-testable without full PS2Runtime).
    float computeBt601LuminanceRgb5551(uint16_t pixel);

    int32_t smoothSunOcclusionCount(int32_t currentSmoothed, int32_t rawVisibleCount);

    int32_t scaleSunBloomVisibility(int32_t rawVisibleCount, float bloomScale);

    bool shouldSubmitSpeedBlurPass(float blurStrength, bool motionBlurEnabled);

    uint32_t computeExposureFixValue(float smoothedExp, float dynGain, float exposureBias);

    void updateAutoExposureState(const uint16_t *pixels,
                                 bool splitScreen,
                                 float ringBuf[2][6],
                                 int32_t ringCount[2],
                                 int32_t ringCursor[2],
                                 int32_t &activeVp,
                                 float targetExp[2],
                                 float smoothedExp[2],
                                 float minExp,
                                 float lumBias,
                                 float lumScale,
                                 float quadCoeff);

    // Register post-processing / exposure / sunflare hooks when MSAE_DECOMP_POSTFX (or MSAE_DECOMP_ALL) is enabled.
    void installHooks(PS2Runtime &runtime);
} // namespace msae::decomp::postfx
