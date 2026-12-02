#pragma once

#include <cstdint>

class GS;

namespace msae_gs
{
    struct DynamicShadowParams
    {
        float sunDir[3] = {0.35f, -0.82f, 0.45f};
        float ambientRgb[3] = {0.18f, 0.22f, 0.30f};
        float focusPos[3] = {0.0f, 0.0f, 0.0f};
        uint32_t vehicleCount = 0u;
        float shadowRadius = 45.0f;
        float shadowStrength = 0.62f;
    };

    bool glDynamicShadowsEnabled();
    bool glHqReflectionsEnabled();
    void glUpdateShadowLighting(const float sunDir[3], const float ambientRgb[3]);
    bool glEnqueueDynamicShadowPass(GS *gs, const DynamicShadowParams &params);
} // namespace msae_gs
