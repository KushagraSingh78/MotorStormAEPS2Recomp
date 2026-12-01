#pragma once

#include "ps2_runtime.h"

#include <cstdint>

namespace msae::decomp::reverb
{
    bool isEnabled();

    struct ReverbPreset
    {
        uint32_t spu2Mode;
        uint32_t depthL;
        uint32_t depthR;
        bool valid;
    };

    // Pure helpers (unit-testable without full PS2Runtime).
    uint32_t detectReverbZoneFromWheelFlags(uint32_t frontWheelFlags, uint32_t rearWheelFlags);

    bool isSpecialAudioSurface(int32_t surfaceType);

    ReverbPreset selectReverbPreset(uint32_t targetZone);

    // Execute the 0x240C18..0x240CA8 SPU2 reverb zone transition sequence
    // (invoked by msae_voice_mixer's 0x240528 epilogue).
    void applyReverbZoneTransition(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime);

    // Register reverb hooks (0x132B48) when MSAE_DECOMP_REVERB (or MSAE_DECOMP_ALL) is enabled.
    void installHooks(PS2Runtime &runtime);
} // namespace msae::decomp::reverb
