#pragma once

#include "ps2_runtime.h"

#include <cstdint>

namespace msae::decomp::music
{
    bool isEnabled();

    // Pure helpers (unit-testable without full PS2Runtime).
    struct StreamWaitBoundState
    {
        uint32_t lastObj = 0u;
        uint32_t pollCount = 0u;
    };

    // Strict 1:1 check of stream state==1 with the existing 8-poll bring-up safety bound
    // (matches main.cpp::boundedStreamWaitCheck).
    uint32_t checkPrebufferingBounded(uint32_t objAddr, uint32_t &inOutState, StreamWaitBoundState &tracker);
    void resetWaitBoundTracker();

    // Pure state transition helper for 0x12FDB8 state 1 -> {2, 4}.
    uint32_t nextStateOnSwitchRequest(int32_t activeHandle);

    // Register music stream hooks when MSAE_DECOMP_MUSIC (or MSAE_DECOMP_ALL) is enabled.
    void installHooks(PS2Runtime &runtime);
} // namespace msae::decomp::music
