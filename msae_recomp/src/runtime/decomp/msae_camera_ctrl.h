#pragma once

#include "ps2_runtime.h"

#include <cstdint>

namespace msae::decomp::cameractrl
{
    bool isEnabled();

    // Clean read-only snapshot of upstream gameplay camera controller state.
    // Populated during 1:1 execution with zero behavioral change so a future
    // camera enhancement layer can inspect mode, FOV kick, pullback, shake,
    // and terrain collision clamping cleanly.
    struct CameraCtrlSnapshot
    {
        uint32_t activeCamPtr = 0u;
        uint32_t cullCamPtr = 0u;
        int32_t activeCamIdx = 0;
        uint32_t viewMode = 0u; // 0 = chase, 1 = hood/bumper
        bool lookBackActive = false;
        float currentFovRad = 0.0f;
        float worldPos[3] = {};
        float velocity[3] = {};
        float shakeOffset[2] = {};
        float shakeIntensity = 0.0f;
        bool collisionPulled = false;
        bool valid = false;
    };

    const CameraCtrlSnapshot &currentSnapshot();

    // Pure unit-testable math helpers matching SCES_555.73 1:1.
    float vu0SinExact(float angleRad);

    void tickCameraShake(float &outX,
                         float &outY,
                         float &curAmp,
                         float &targetAmp,
                         float phases[4],
                         const float freqSteps[4],
                         float baseAmp,
                         float maxAmp,
                         float dt);

    float computeBoostFovTargetRad(float fwdSpeed,
                                   float boostValue,
                                   float minFovDeg,
                                   float maxFovDeg,
                                   float degToRad);

    float stepSmoothedFovRad(float curFovRad, float targetFovRad, float fwdSpeed);

    void applyCameraCollisionPull(const float targetPos[3],
                                  float camPos[3],
                                  const float rayEnd[3],
                                  const float hitPos[3],
                                  float maxPull,
                                  float outLookDir[3]);

    void orthonormalizeHorizontalBasis(float cols[3][4]);

    // Register upstream gameplay camera controller hooks on PS2Runtime when
    // MSAE_DECOMP_CAMERA_CTRL (or explicit MSAE_DECOMP_ALL=1) is enabled.
    void installHooks(PS2Runtime &runtime);
} // namespace msae::decomp::cameractrl
