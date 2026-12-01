#pragma once

#include <cstdint>

// Frame-rate configuration for a recompiled session.
//
// A single knob drives the three places that used to be hardcoded to 60 Hz:
//   * the host frame pacer in PS2Runtime::run()
//   * the virtual VBlank period scheduled by EeScheduler
//   * whether the guest's own 30 FPS software lock (alarm handler 0x2841e0) is
//     suppressed, so the game is allowed to produce more than 30 frames/second
//
// The value is read from the environment exactly once, on first use:
//   MSAE_MAX_FPS=<n>      0 = uncapped, otherwise clamped to 30..180
//   MSAE_TARGET_FPS=<n>   legacy alias, only consulted when MSAE_MAX_FPS is absent
//
// MSAE_MAX_FPS is the guest's frame rate, not the virtual VBlank rate. The two
// differ because the guest presents one frame every MSAE_VBLANKS_PER_FRAME
// VBlanks: MotorStorm's present path flips on the second field, so it renders
// one frame per two VBlanks. Driving VBlank at the requested rate therefore
// produced exactly half the requested frames (measured 15.05/29.98/44.99/59.97
// fps for 30/60/90/120), which is why VBlank is now derived as
// rate * MSAE_VBLANKS_PER_FRAME. The guest still derives its frame delta from
// real COP0.Count, so this raises frames per second without changing
// simulation speed.
//   MSAE_VBLANKS_PER_FRAME=<n> VBlanks per guest frame, 1..4 (default 2)
//
// Auto-frameskip drops the host draw/present work for a frame whenever the render
// thread has already missed its deadline, while the guest keeps running on its own
// thread at the configured rate, so simulation speed stays 1:1. It is opt-in and
// always bounded: after MSAE_MAX_FRAMESKIP consecutive drops a frame is drawn no
// matter how far behind the pacing is, so the image can never freeze.
//   MSAE_AUTO_FRAMESKIP=1 auto-frameskip on (default off)
//   MSAE_MAX_FRAMESKIP=<n> consecutive drop cap, 0..8 (default 2)
//
// With neither variable set the historical behaviour is preserved: 60 Hz host
// present, 60 Hz virtual VBlank, and the guest 30 FPS lock left enabled.
namespace ps2_frame_pacing
{
    struct Config
    {
        int targetFps = 60;            // resolved request, 0 when uncapped
        int hostPresentFps = 60;       // 0 means "no host limiter"
        int vblankHz = 60;             // never 0
        int vblanksPerGuestFrame = 2;  // VBlanks the guest's present path consumes
        bool uncapped = false;
        bool guestFrameUnlock = false; // suppress the guest's 30 FPS alarm sleep
        bool fromEnvironment = false;  // a variable actually requested a rate
        bool autoFrameskip = false;
        int maxFrameskip = 2;
    };

    const Config &config();

    // Host present period in nanoseconds, or 0 when running uncapped.
    int64_t hostFramePeriodNanoseconds();

    // Virtual VBlank period in microseconds. Never 0; stays finite even when the
    // host is uncapped, because the guest's EE cycles are anchored to real time.
    uint64_t vblankPeriodMicroseconds();

    // True when the guest's 30 FPS software lock should be neutralised.
    bool guestFrameUnlock();

    // Host draw/present may be dropped for a frame when pacing has slipped.
    bool autoFrameskipEnabled();

    // Hard cap on consecutive dropped frames (0..8).
    int maxConsecutiveFrameskip();

    // Prints the resolved configuration to stderr once.
    void logConfiguration();
}
