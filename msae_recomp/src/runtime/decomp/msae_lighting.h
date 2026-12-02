#pragma once

#include "ps2_runtime.h"

#include <cstdint>

namespace msae::decomp::lighting
{
    bool isEnabled();

    // Clean read-only C++ snapshot of the active EE scene light-rig, fog, and bound
    // material metadata. Populated during 1:1 execution with zero behavioral change so
    // gs_gl_backend.cpp / gs_gl_postprocess.cpp can consume it for per-pixel lighting,
    // PBR, and dynamic shadows in a follow-up PR.
    struct DirectionalLightSnapshot
    {
        float direction[4] = {};
        float color[4] = {};
        bool active = false;
    };

    struct PointLightSnapshot
    {
        float position[4] = {};
        float color[4] = {};
        float attenuation[4] = {};
        uint8_t slotMask = 0u;
        bool active = false;
    };

    struct MaterialMetadataSnapshot
    {
        uint32_t materialPtr = 0u;
        uint8_t flags28 = 0u;
        int32_t state14 = 0;
        uint32_t frameMask4DC = 0u;
        uint32_t diffuseRgba8 = 0u;
        uint32_t pass2Rgba8 = 0u;
        uint8_t twoPassMode = 0u;
        uint8_t fogAlphaOverride = 0u;
    };

    struct SceneLightingSnapshot
    {
        float sunDirection[3] = {};
        uint32_t ambientRgba8 = 0u;
        float ambientFloat[4] = {};
        DirectionalLightSnapshot directional[4] = {};
        PointLightSnapshot point{};
        uint32_t activeLightCount = 0u;
        uint8_t lightSlotMask = 0u;
        MaterialMetadataSnapshot material{};
        bool valid = false;
    };

    const SceneLightingSnapshot &currentSnapshot();

    // Pure unit-testable helpers matching SCES_555.73 0x24DA18 / 0x2817E8 / 0x2822E0 1:1.
    void unpackRgba8ToHalfFloat4(uint32_t rgba8, float out[4]);
    void rotateAndNormalizeDir4(const float mat3x3Cols[3][4], const float inDir[4], float outDir[4]);
    uint32_t applyFogAlphaToColor(uint32_t baseRgba8, uint8_t overrideFlag, uint8_t overrideAlpha);

    // Register scene light-rig & material metadata hooks on PS2Runtime when
    // MSAE_DECOMP_LIGHTING (or explicit MSAE_DECOMP_ALL=1) is enabled.
    void installHooks(PS2Runtime &runtime);
} // namespace msae::decomp::lighting
