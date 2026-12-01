#pragma once

#include "ps2_runtime.h"

#include <cstdint>

namespace msae::decomp::audio3d
{
    bool isEnabled();

    struct Listener3D
    {
        float rightVec[3]; // +0x00 (x, y, z; only x, z used for 2D azimuth)
        float pos[3];      // +0x30
        float vel[3];      // +0x40
        float masterGain;  // +0x50
    };

    struct Emitter3D
    {
        float pos[3];         // +0x00
        float vel[3];         // +0x10
        float dir[3];         // +0x20
        float baseGain;       // +0x30
        float maxDist;        // +0x34 (also used as distance clamp for +0x18)
        float rolloffExp;     // +0x38
        float refDist;        // +0x3C
        float fadeStartDist;  // +0x40
        float cutoffDist;     // +0x44
        float minGain;        // +0x48
        float maxGain;        // +0x4C
        float outerConeGain;  // +0x50
        float innerConeAngle; // +0x54
        float outerConeAngle; // +0x58
        float dopplerFactor;  // +0x5C
        uint32_t scaleDistFlag; // +0x64 (when nonzero, distance *= 0.3f)
    };

    struct SolverOut3D
    {
        float leftGain;    // +0x0C
        float rightGain;   // +0x10
        float dopplerCur;  // +0x14
        float clampedDist; // +0x18
        float dopplerPrev; // +0x1C
        float dopplerRaw;  // +0x20
    };

    // Pure math core matching 0x242730 (unit-testable without PS2Runtime).
    void solve3dEmitter(const Listener3D &listener,
                        const Emitter3D &emitter,
                        SolverOut3D &inOut);

    // Register 3D audio solver hook when MSAE_DECOMP_AUDIO3D (or MSAE_DECOMP_ALL) is enabled.
    void installHooks(PS2Runtime &runtime);
} // namespace msae::decomp::audio3d
