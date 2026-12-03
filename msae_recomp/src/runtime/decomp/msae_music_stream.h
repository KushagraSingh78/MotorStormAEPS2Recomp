#pragma once

#include "ps2_runtime.h"

#include <cstdint>
#include <string>

namespace msae::decomp::music
{
    struct TrackInfo
    {
        int32_t index = -1;
        int32_t totalTracks = 0;
        std::string title;
        std::string artist;
        bool isSwitching = false;
        bool isCustom = false;
    };

    bool isEnabled();

    void initCustomMusic(const std::string &exeDirFallback);
    void shutdownCustomMusic();

    TrackInfo getCurrentTrackInfo(const uint8_t *rdram);
    bool stepTrack(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime, int32_t delta);
    void setPauseMenuOpen(bool open);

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
