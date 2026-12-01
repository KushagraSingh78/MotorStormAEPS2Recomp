#pragma once

#include "ps2_runtime.h"

#include <cstdint>

namespace msae::decomp::voices
{
    bool isEnabled();

    // Pure helpers (unit-testable without full PS2Runtime).
    int32_t compareVoiceBankIds(int32_t bankIdA, int32_t bankIdB);

    uint32_t computeScaledVoiceVol(float pairGain, float voiceGain, uint32_t baseVol, float categoryGain);

    // Register voice pool / mixer hooks when MSAE_DECOMP_VOICES (or MSAE_DECOMP_ALL) is enabled.
    void installHooks(PS2Runtime &runtime);
} // namespace msae::decomp::voices
