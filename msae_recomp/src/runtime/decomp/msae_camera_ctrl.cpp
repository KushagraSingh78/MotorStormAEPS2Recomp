#include "msae_camera_ctrl.h"
#include "msae_decomp_common.h"
#include "runtime/ps2_mouse_host.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstring>

namespace ps2_pad_host
{
    struct HostPadState
    {
        bool connected = false;
        uint16_t buttons = 0xFFFFu;
        uint8_t rx = 0x80u;
        uint8_t ry = 0x80u;
        uint8_t lx = 0x80u;
        uint8_t ly = 0x80u;
        uint8_t l2Pressure = 0u;
        uint8_t r2Pressure = 0u;
    };

    bool readController(int port, HostPadState &outState);
} // namespace ps2_pad_host

namespace msae::decomp::cameractrl
{
    namespace
    {
        PS2Runtime::RecompiledFunction g_orig2533D8 = nullptr;
        PS2Runtime::RecompiledFunction g_orig2533F8 = nullptr;
        PS2Runtime::RecompiledFunction g_orig253420 = nullptr;
        PS2Runtime::RecompiledFunction g_orig22F490 = nullptr;
        PS2Runtime::RecompiledFunction g_orig22F4E8 = nullptr;
        PS2Runtime::RecompiledFunction g_orig22F538 = nullptr;
        PS2Runtime::RecompiledFunction g_orig22F588 = nullptr;
        PS2Runtime::RecompiledFunction g_orig22F598 = nullptr;
        PS2Runtime::RecompiledFunction g_orig121E58 = nullptr;
        PS2Runtime::RecompiledFunction g_orig121D58 = nullptr;
        PS2Runtime::RecompiledFunction g_orig121748 = nullptr;
        PS2Runtime::RecompiledFunction g_orig120078 = nullptr;
        PS2Runtime::RecompiledFunction g_orig11F868 = nullptr;
        PS2Runtime::RecompiledFunction g_orig11F8D0 = nullptr;
        PS2Runtime::RecompiledFunction g_orig11F950 = nullptr;
        PS2Runtime::RecompiledFunction g_orig11FA20 = nullptr;
        PS2Runtime::RecompiledFunction g_orig1214B0 = nullptr;
        PS2Runtime::RecompiledFunction g_orig120120 = nullptr;
        PS2Runtime::RecompiledFunction g_orig126880 = nullptr;
        PS2Runtime::RecompiledFunction g_orig126908 = nullptr;
        PS2Runtime::RecompiledFunction g_orig126A28 = nullptr;
        PS2Runtime::RecompiledFunction g_orig11D540 = nullptr;
        PS2Runtime::RecompiledFunction g_orig11BF88 = nullptr;
        PS2Runtime::RecompiledFunction g_orig1436A0 = nullptr;

        inline void run1214B0Body(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime,
                                  uint32_t camPosAddr, uint32_t targetPosAddr, uint32_t outLookDirAddr);

        CameraCtrlSnapshot g_snapshot{};

        struct CameraEnhState
        {
            std::chrono::steady_clock::time_point lastTick{};
            bool hasTick = false;
            float hostDtSec = 1.0f / 60.0f;
            float airTimeSec = 0.0f;
            float bounceTimeSec = 0.0f;
            float smoothPullLen = 0.0f;
            float yawRad = 0.0f;
            float yawVel = 0.0f;
            float pitchRad = 0.0f;
            float pitchVel = 0.0f;
            float idleSec = 0.0f;
            uint32_t lastShakeFrame = 0u;
            std::chrono::steady_clock::time_point lastShakeTime{};
            bool hasShakeTime = false;
            float shakeDtSec = 1.0f / 60.0f;
            bool hasLastActiveFov = false;
            float lastActiveFovRad = 0.0f;
            float lastActiveCamPos[3] = {};
            std::chrono::steady_clock::time_point lastFovWriteTime{};
            bool hasFovWriteTime = false;
            bool inRun11FA20 = false;
            float nominalChaseDist = 0.0f;
            bool hasNominalChaseDist = false;
            float smoothedChaseDist = 0.0f;
            bool hasSmoothedChaseDist = false;
            uint32_t lastChaseCamPtr = 0u;
            uint32_t lastChaseLookBack = 0u;
            float lastVehPos[3] = {};
            bool hasLastVehPos = false;
        };

        CameraEnhState g_enh{};

        inline float getChaseMinDist()
        {
            return g_enh.hasNominalChaseDist ? std::clamp(g_enh.nominalChaseDist * 0.76f, 3.3f, 5.2f) : 3.5f;
        }

        inline void updateHostCameraDt()
        {
            const auto now = std::chrono::steady_clock::now();
            if (!g_enh.hasTick)
            {
                g_enh.lastTick = now;
                g_enh.hasTick = true;
                g_enh.hostDtSec = 1.0f / 60.0f;
                return;
            }
            const float dt = std::chrono::duration<float>(now - g_enh.lastTick).count();
            g_enh.lastTick = now;
            g_enh.hostDtSec = std::clamp(dt, 0.001f, 0.05f);
        }

        inline void updateHostShakeDt()
        {
            const auto now = std::chrono::steady_clock::now();
            if (!g_enh.hasShakeTime)
            {
                g_enh.lastShakeTime = now;
                g_enh.hasShakeTime = true;
                g_enh.shakeDtSec = 1.0f / 60.0f;
                return;
            }
            const float dt = std::chrono::duration<float>(now - g_enh.lastShakeTime).count();
            g_enh.lastShakeTime = now;
            g_enh.shakeDtSec = std::clamp(dt, 0.001f, 0.05f);
        }

        inline void normalize3(float &x, float &y, float &z)
        {
            const float inv = 1.0f / std::sqrt(x * x + y * y + z * z);
            x *= inv;
            y *= inv;
            z *= inv;
        }

        inline float callGuestTan(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime, float x)
        {
            R5900Context sub = *ctx;
            sub.f[12] = x;
            callGuestAddress(0x2901A0u, rdram, &sub, runtime);
            return sub.f[0];
        }

        inline void run253420Body(uint8_t *rdram)
        {
            const uint32_t curCull = readU32(rdram, 0x32C4D8u);
            const uint32_t active = readU32(rdram, 0x32C4E0u);
            if (curCull != active)
            {
                writeU32(rdram, 0x32C4D8u, active);
                const uint16_t dirty = readU16(rdram, 0x32C510u);
                writeU16(rdram, 0x32C510u, static_cast<uint16_t>(dirty | 2u));
            }
            g_snapshot.activeCamPtr = active;
            g_snapshot.cullCamPtr = readU32(rdram, 0x32C4D8u);
            g_snapshot.valid = (active != 0u);
        }

        inline void run2533F8Body(uint8_t *rdram)
        {
            const uint32_t curCull = readU32(rdram, 0x32C4D8u);
            const uint32_t hudCam = readU32(rdram, 0x32C4DCu);
            if (curCull != hudCam)
            {
                writeU32(rdram, 0x32C4D8u, hudCam);
                const uint16_t dirty = readU16(rdram, 0x32C510u);
                writeU16(rdram, 0x32C510u, static_cast<uint16_t>(dirty | 2u));
            }
            g_snapshot.cullCamPtr = readU32(rdram, 0x32C4D8u);
        }

        inline void run2533D8Body(uint8_t *rdram, uint32_t camPtr)
        {
            writeU32(rdram, 0x32C4E0u, camPtr);
            run253420Body(rdram);
        }

        inline void run22F490Body(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime,
                                  uint32_t camPtr, uint32_t worldMatAddr)
        {
            std::memcpy(rdram + ((camPtr + 0x40u) & kRdramMask),
                        rdram + (worldMatAddr & kRdramMask), 64u);
            {
                R5900Context sub = *ctx;
                setRegU32(&sub, 4, camPtr);
                setRegU32(&sub, 5, worldMatAddr);
                callGuestAddress(0x25CA60u, rdram, &sub, runtime);
            }
            writeU32(rdram, camPtr + 0xD8u, 1u);

            if (camPtr == readU32(rdram, 0x32C4E0u))
            {
                g_snapshot.worldPos[0] = readF32(rdram, camPtr + 0x70u);
                g_snapshot.worldPos[1] = readF32(rdram, camPtr + 0x74u);
                g_snapshot.worldPos[2] = readF32(rdram, camPtr + 0x78u);
                g_snapshot.valid = true;
            }
        }

        inline void run22F4E8Body(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime,
                                  uint32_t camPtr, uint32_t viewMatAddr)
        {
            std::memcpy(rdram + (camPtr & kRdramMask),
                        rdram + (viewMatAddr & kRdramMask), 64u);
            {
                R5900Context sub = *ctx;
                setRegU32(&sub, 4, camPtr + 0x40u);
                setRegU32(&sub, 5, viewMatAddr);
                callGuestAddress(0x25CA60u, rdram, &sub, runtime);
            }
            writeU32(rdram, camPtr + 0xD8u, 1u);

            if (camPtr == readU32(rdram, 0x32C4E0u))
            {
                g_snapshot.worldPos[0] = readF32(rdram, camPtr + 0x70u);
                g_snapshot.worldPos[1] = readF32(rdram, camPtr + 0x74u);
                g_snapshot.worldPos[2] = readF32(rdram, camPtr + 0x78u);
                g_snapshot.valid = true;
            }
        }

        inline void run22F538Body(uint8_t *rdram, uint32_t camPtr, float fovRad)
        {
            const uint32_t activeCam = readU32(rdram, 0x32C4E0u);
            if (camPtr == activeCam && camSmoothEnabled() && !diffVerifyEnabled())
            {
                const auto now = std::chrono::steady_clock::now();
                float fovDt = 1.0f / 60.0f;
                if (g_enh.hasFovWriteTime)
                {
                    fovDt = std::clamp(std::chrono::duration<float>(now - g_enh.lastFovWriteTime).count(), 0.001f, 0.05f);
                }
                g_enh.lastFovWriteTime = now;
                g_enh.hasFovWriteTime = true;

                const float cx = readF32(rdram, camPtr + 0x70u);
                const float cy = readF32(rdram, camPtr + 0x74u);
                const float cz = readF32(rdram, camPtr + 0x78u);
                const float dx = cx - g_enh.lastActiveCamPos[0];
                const float dy = cy - g_enh.lastActiveCamPos[1];
                const float dz = cz - g_enh.lastActiveCamPos[2];
                const float camJumpDist = std::sqrt(dx * dx + dy * dy + dz * dz);

                if (g_enh.hasLastActiveFov && !g_enh.inRun11FA20 && camJumpDist < 12.0f &&
                    std::fabs(fovRad - g_enh.lastActiveFovRad) > 0.001f)
                {
                    fovRad = smoothExternalFovTransition(g_enh.lastActiveFovRad, fovRad, fovDt);
                }

                g_enh.lastActiveFovRad = fovRad;
                g_enh.lastActiveCamPos[0] = cx;
                g_enh.lastActiveCamPos[1] = cy;
                g_enh.lastActiveCamPos[2] = cz;
                g_enh.hasLastActiveFov = true;
            }

            writeF32(rdram, camPtr + 0xC0u, fovRad);
            writeU32(rdram, camPtr + 0xDCu, 1u);
            if (camPtr == activeCam)
                g_snapshot.currentFovRad = fovRad;
        }

        inline void run22F588Body(uint8_t *rdram, uint32_t camPtr, float nearZ)
        {
            writeF32(rdram, camPtr + 0xC4u, nearZ);
            writeU32(rdram, camPtr + 0xDCu, 1u);
        }

        inline void run22F598Body(uint8_t *rdram, uint32_t camPtr, float farZ)
        {
            writeF32(rdram, camPtr + 0xC8u, farZ);
            writeU32(rdram, camPtr + 0xDCu, 1u);
        }

        inline void run121E58Body(uint8_t *rdram, int32_t camIdx)
        {
            const uint32_t camArray = readU32(rdram, 0x32D540u);
            const uint32_t camPtr = camArray + static_cast<uint32_t>(camIdx * 0xF0);
            run2533D8Body(rdram, camPtr);
            writeS32(rdram, 0x327640u, camIdx); // $gp - 0x6FB0
            g_snapshot.activeCamIdx = camIdx;
        }

        inline void run121748Body(uint8_t *rdram, uint32_t ctrlPtr)
        {
            const int32_t curIdx = readS32(rdram, 0x327638u);
            const uint32_t activeCam = readU32(rdram, 0x32C4E0u);
            const uint32_t listenerBase = readU32(rdram, 0x330658u);
            const uint32_t listenerOff = static_cast<uint32_t>(curIdx * 0x60);
            const uint32_t dstListener = listenerBase + listenerOff;

            std::memcpy(rdram + (dstListener & kRdramMask),
                        rdram + ((activeCam + 0x40u) & kRdramMask), 64u);

            const uint32_t cam2 = readU32(rdram, 0x32C4E0u);
            const float posX = readF32(rdram, cam2 + 0x70u);
            const float posY = readF32(rdram, cam2 + 0x74u);
            const float posZ = readF32(rdram, cam2 + 0x78u);

            const int16_t modeCur = readS16(rdram, ctrlPtr + 0x10u);
            const int16_t modePrev = readS16(rdram, ctrlPtr + 0x12u);
            if (modeCur == modePrev)
            {
                const float invDt = 1.0f / readF32(rdram, 0x32D4ACu);
                const float prevX = readF32(rdram, ctrlPtr + 0x00u);
                const float prevY = readF32(rdram, ctrlPtr + 0x04u);
                const float prevZ = readF32(rdram, ctrlPtr + 0x08u);
                const float vx = (posX - prevX) * invDt;
                const float vy = (posY - prevY) * invDt;
                const float vz = (posZ - prevZ) * invDt;

                const uint32_t dstListener2 = readU32(rdram, 0x330658u) + listenerOff;
                writeF32(rdram, dstListener2 + 0x40u, vx);
                writeF32(rdram, dstListener2 + 0x44u, vy);
                writeF32(rdram, dstListener2 + 0x48u, vz);

                g_snapshot.velocity[0] = vx;
                g_snapshot.velocity[1] = vy;
                g_snapshot.velocity[2] = vz;
            }

            writeF32(rdram, ctrlPtr + 0x00u, posX);
            writeF32(rdram, ctrlPtr + 0x04u, posY);
            writeF32(rdram, ctrlPtr + 0x08u, posZ);
            writeU16(rdram, ctrlPtr + 0x12u, readU16(rdram, ctrlPtr + 0x10u));

            g_snapshot.worldPos[0] = posX;
            g_snapshot.worldPos[1] = posY;
            g_snapshot.worldPos[2] = posZ;
        }

        inline void run126880Body(uint8_t *rdram, uint32_t shakePtr)
        {
            writeU32(rdram, shakePtr + 0x00u, 0u);
            writeU32(rdram, shakePtr + 0x04u, 0u);
            writeU32(rdram, shakePtr + 0x08u, 0u);
            writeU32(rdram, shakePtr + 0x0Cu, 0u);
            writeU32(rdram, shakePtr + 0x10u, 0u);
            writeU32(rdram, shakePtr + 0x14u, 0u);
            writeU32(rdram, shakePtr + 0x18u, 0u);
            writeU32(rdram, shakePtr + 0x1Cu, 0u);

            // 0x126898..0x126900: freq = (twoPi * (1/30)) * {17.0, 15.0, 5.1, 4.1}
            constexpr float kInv30 = 0.0333333351f; // 0x3D088889
            const float stepBase = readF32(rdram, 0x32C338u) * kInv30;
            writeF32(rdram, shakePtr + 0x20u, stepBase * 17.0f);       // 0x41880000
            writeF32(rdram, shakePtr + 0x24u, stepBase * 15.0f);       // 0x41700000
            writeF32(rdram, shakePtr + 0x28u, stepBase * 5.0999999f);  // 0x40A33333
            writeF32(rdram, shakePtr + 0x2Cu, stepBase * 4.0999999f);  // 0x40833333

            g_snapshot.shakeOffset[0] = 0.0f;
            g_snapshot.shakeOffset[1] = 0.0f;
            g_snapshot.shakeIntensity = 0.0f;
        }

        inline void run126908Body(uint8_t *rdram, uint32_t shakePtr, float baseAmp, float maxAmp)
        {
            float outX = readF32(rdram, shakePtr + 0x00u);
            float outY = readF32(rdram, shakePtr + 0x04u);
            float curAmp = readF32(rdram, shakePtr + 0x08u);
            float targetAmp = readF32(rdram, shakePtr + 0x0Cu);
            float phases[4] = {
                readF32(rdram, shakePtr + 0x10u),
                readF32(rdram, shakePtr + 0x14u),
                readF32(rdram, shakePtr + 0x18u),
                readF32(rdram, shakePtr + 0x1Cu),
            };
            const float freqSteps[4] = {
                readF32(rdram, shakePtr + 0x20u),
                readF32(rdram, shakePtr + 0x24u),
                readF32(rdram, shakePtr + 0x28u),
                readF32(rdram, shakePtr + 0x2Cu),
            };
            const float dt = readF32(rdram, 0x32D564u);

            if (camSmoothEnabled())
            {
                updateHostShakeDt();
                tickCameraShakeSmooth(outX, outY, curAmp, targetAmp, phases, freqSteps,
                                      baseAmp, maxAmp, g_enh.shakeDtSec, configuredCamShakeScale());
            }
            else
            {
                tickCameraShake(outX, outY, curAmp, targetAmp, phases, freqSteps, baseAmp, maxAmp, dt);
            }

            writeF32(rdram, shakePtr + 0x00u, outX);
            writeF32(rdram, shakePtr + 0x04u, outY);
            writeF32(rdram, shakePtr + 0x08u, curAmp);
            writeF32(rdram, shakePtr + 0x0Cu, targetAmp);
            writeF32(rdram, shakePtr + 0x10u, phases[0]);
            writeF32(rdram, shakePtr + 0x14u, phases[1]);
            writeF32(rdram, shakePtr + 0x18u, phases[2]);
            writeF32(rdram, shakePtr + 0x1Cu, phases[3]);

            g_snapshot.shakeOffset[0] = outX;
            g_snapshot.shakeOffset[1] = outY;
            g_snapshot.shakeIntensity = curAmp;
        }

        inline void run126A28Body(uint8_t *rdram, uint32_t shakePtr, float addVal, float clampMax)
        {
            float next = readF32(rdram, shakePtr + 0x0Cu) + addVal;
            if (clampMax < next)
                next = clampMax;
            writeF32(rdram, shakePtr + 0x0Cu, next);
            g_snapshot.shakeIntensity = next;
        }

        inline uint32_t run11F868Body(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime,
                                      uint32_t ctrlPtr, uint32_t playerIdx)
        {
            if (readU32(rdram, ctrlPtr + 0x54u) == 0u)
                return 0u;

            const uint32_t playersBase = readU32(rdram, 0x32D398u); // $gp - 0x1258
            const uint32_t playerObj = readU32(rdram, playersBase + (playerIdx << 2) + 0x12C4u);
            const uint32_t padPtr = readU32(rdram, playerObj + 0x08u);

            R5900Context sub = *ctx;
            setRegU32(&sub, 4, padPtr);
            callGuestAddress(0x1436A0u, rdram, &sub, runtime);
            const uint32_t lookDir = getRegU32(&sub, 2);

            if (lookDir == 0u)
                return 1u;
            if (lookDir == 2u || lookDir == 3u)
                return 1u;
            if (lookDir == 1u)
                return 0u;
            return 0u;
        }

        inline uint32_t run11F8D0Body(const uint8_t *rdram, uint32_t ctrlPtr, uint32_t playerIdx)
        {
            const uint32_t playersBase = readU32(rdram, 0x32D398u);
            const uint32_t playerObj = readU32(rdram, playersBase + (playerIdx << 2) + 0x12C4u);
            const uint32_t padPtr = readU32(rdram, playerObj + 0x08u);
            const uint32_t padBits = readU32(rdram, padPtr + 0x20u);

            const uint32_t dirMask = (camOrbitEnabled() && !diffVerifyEnabled()) ? 0x00C00000u : 0x0FC00000u;
            if ((padBits & dirMask) != 0u)
                return 0u;
            if (readU32(rdram, ctrlPtr + 0xC8u) == 0u)
                return 0u;
            if (readU32(rdram, ctrlPtr + 0xC4u) == 0u)
                return 0u;
            return (readU32(rdram, ctrlPtr + 0x54u) == 0u) ? 1u : 0u;
        }

        inline void run11F950Body(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime,
                                  uint32_t ctrlPtr, uint32_t playerIdx)
        {
            const uint32_t playersBase = readU32(rdram, 0x32D398u);
            const uint32_t playerObj = readU32(rdram, playersBase + (playerIdx << 2) + 0x12C4u);
            const uint32_t padPtr = readU32(rdram, playerObj + 0x08u);

            {
                R5900Context sub = *ctx;
                setRegU32(&sub, 4, padPtr);
                callGuestAddress(0x1436A0u, rdram, &sub, runtime);
            }
            uint32_t togglePressed = 0u;
            {
                R5900Context sub = *ctx;
                setRegU32(&sub, 4, padPtr);
                callGuestAddress(0x1436E0u, rdram, &sub, runtime);
                togglePressed = getRegU32(&sub, 2);
            }

            if (togglePressed != 0u)
            {
                if (readU32(rdram, 0x3274B0u) == readU32(rdram, 0x2D017Cu) &&
                    readU32(rdram, ctrlPtr + 0x54u) != 0u)
                {
                    R5900Context sub = *ctx;
                    setRegU32(&sub, 4, 6u);
                    setRegU32(&sub, 5, playerIdx);
                    callGuestAddress(0x121F08u, rdram, &sub, runtime);
                }

                const uint32_t newMode = readU32(rdram, ctrlPtr + 0x54u) ^ 1u;
                writeU32(rdram, ctrlPtr + 0x54u, newMode);
                if (newMode == 0u)
                {
                    const uint32_t vtbl = readU32(rdram, ctrlPtr + 0x14u);
                    const int16_t thisOff = readS16(rdram, vtbl + 0x30u);
                    const uint32_t fnAddr = readU32(rdram, vtbl + 0x34u);
                    R5900Context sub = *ctx;
                    setRegU32(&sub, 4, static_cast<uint32_t>(static_cast<int32_t>(ctrlPtr) + thisOff));
                    setRegU32(&sub, 5, 0u);
                    callGuestAddress(fnAddr, rdram, &sub, runtime);
                }

                const uint32_t invMode = readU32(rdram, ctrlPtr + 0x54u) ^ 1u;
                const uint32_t hudStatePtr = readU32(rdram, 0x32692Cu);
                writeU32(rdram, hudStatePtr + 0x28C0u, invMode);
                {
                    R5900Context sub = *ctx;
                    setRegU32(&sub, 4, 0u);
                    callGuestAddress(0x21B158u, rdram, &sub, runtime);
                }
            }

            g_snapshot.viewMode = readU32(rdram, ctrlPtr + 0x54u);
        }

        // Exact 1:1 decompilation of sub_0011FA20 (boost FOV kick, pullback, landing bounce, min clearance).
        inline void run11FA20Body(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime,
                                  uint32_t ctrlPtr, uint32_t playerIdx)
        {
            if (readU32(rdram, ctrlPtr + 0x54u) != 0u)
                return;

            const uint32_t savedSp = getRegU32(ctx, 29);
            const uint32_t frameSp = savedSp - 0x120u;
            R5900Context frameCtx = *ctx;
            setRegU32(&frameCtx, 29, frameSp);

            const uint32_t playersBase = readU32(rdram, 0x32D398u);
            const uint32_t playerObj = readU32(rdram, playersBase + (playerIdx << 2) + 0x12C4u);
            const uint32_t vehNode = readU32(rdram, playerObj + 0x0Cu);
            const uint32_t padPtr = readU32(rdram, playerObj + 0x08u);
            const uint32_t vehPtr = readU32(rdram, vehNode + 0x20u);
            const uint32_t boostObj = vehPtr + 0x89Cu;

            uint32_t fwdVecAddr = 0u;
            {
                R5900Context sub = frameCtx;
                setRegU32(&sub, 4, vehPtr);
                callGuestAddress(0x2AF818u, rdram, &sub, runtime);
                fwdVecAddr = getRegU32(&sub, 2);
            }

            float fwdSpeed =
                readF32(rdram, vehPtr + 0x10u) * readF32(rdram, fwdVecAddr + 0x00u) +
                readF32(rdram, vehPtr + 0x14u) * readF32(rdram, fwdVecAddr + 0x04u) +
                readF32(rdram, vehPtr + 0x18u) * readF32(rdram, fwdVecAddr + 0x08u);

            uint32_t lookBack = 0u;
            {
                R5900Context sub = frameCtx;
                setRegU32(&sub, 4, padPtr);
                callGuestAddress(0x1436A0u, rdram, &sub, runtime);
                lookBack = getRegU32(&sub, 2);
            }
            g_snapshot.lookBackActive = (lookBack != 0u);

            if (fwdSpeed < 0.0f || lookBack != 0u)
                fwdSpeed = 0.0f;

            const uint32_t camModeByte = readU8(rdram, ctrlPtr + 0x54u);
            const uint32_t paramsPtr = vehNode + 0x70u + (camModeByte << 9);

            const float boostVal = readF32(rdram, boostObj + 0x5Cu);
            const float minFovDeg = readF32(rdram, paramsPtr + 0x120u);
            const float maxFovDeg = readF32(rdram, paramsPtr + 0x124u);
            const float degToRad = readF32(rdram, 0x32C334u);

            const float targetFovRad = computeBoostFovTargetRad(fwdSpeed, boostVal, minFovDeg, maxFovDeg, degToRad);
            const float curFovRad = readF32(rdram, ctrlPtr + 0x64u);
            const float newFovRad = camSmoothEnabled()
                                        ? stepSmoothedFovRadSmooth(curFovRad, targetFovRad, fwdSpeed, g_enh.hostDtSec)
                                        : stepSmoothedFovRad(curFovRad, targetFovRad, fwdSpeed);
            writeF32(rdram, ctrlPtr + 0x64u, newFovRad);

            g_enh.inRun11FA20 = true;
            run22F538Body(rdram, readU32(rdram, 0x32C4E0u), newFovRad);
            g_enh.inRun11FA20 = false;

            // Copy active camera world matrix (4x4) to frameSp + 0x00..0x3F.
            const uint32_t activeCam = readU32(rdram, 0x32C4E0u);
            float camMat[16] = {};
            std::memcpy(camMat, rdram + ((activeCam + 0x40u) & kRdramMask), sizeof(camMat));

            const float vx = readF32(rdram, vehPtr + 0x90u);
            const float vy = readF32(rdram, vehPtr + 0x94u);
            const float vz = readF32(rdram, vehPtr + 0x98u);
            const float dx0 = vx - camMat[12];
            const float dy0 = vy - camMat[13];
            const float dz0 = vz - camMat[14];
            const float dist = std::sqrt(dx0 * dx0 + dy0 * dy0 + dz0 * dz0);

            if (camSmoothEnabled() && !diffVerifyEnabled())
            {
                float vehJumpSq = 0.0f;
                if (g_enh.hasLastVehPos)
                {
                    const float jx = vx - g_enh.lastVehPos[0];
                    const float jy = vy - g_enh.lastVehPos[1];
                    const float jz = vz - g_enh.lastVehPos[2];
                    vehJumpSq = jx * jx + jy * jy + jz * jz;
                }
                if (activeCam != g_enh.lastChaseCamPtr || lookBack != g_enh.lastChaseLookBack || vehJumpSq > 225.0f)
                {
                    g_enh.smoothPullLen = 0.0f;
                    g_enh.hasSmoothedChaseDist = false;
                    g_enh.hasNominalChaseDist = false;
                }
                g_enh.lastChaseCamPtr = activeCam;
                g_enh.lastChaseLookBack = lookBack;
                g_enh.lastVehPos[0] = vx;
                g_enh.lastVehPos[1] = vy;
                g_enh.lastVehPos[2] = vz;
                g_enh.hasLastVehPos = true;

                if (lookBack == 0u && !g_snapshot.collisionPulled && dist >= 3.5f && dist <= 12.0f)
                {
                    if (!g_enh.hasNominalChaseDist)
                    {
                        g_enh.nominalChaseDist = dist;
                        g_enh.hasNominalChaseDist = true;
                    }
                    else if (fwdSpeed > 2.0f)
                    {
                        const float alpha = computeExpSmoothingFactor(0.02f, g_enh.hostDtSec);
                        g_enh.nominalChaseDist += (dist - g_enh.nominalChaseDist) * alpha;
                    }
                }
            }

            const float degToRad2 = readF32(rdram, 0x32C334u);
            const float tanBase = callGuestTan(rdram, &frameCtx, runtime, minFovDeg * degToRad2 * 0.5f);
            const float tanCur = callGuestTan(rdram, &frameCtx, runtime, readF32(rdram, ctrlPtr + 0x64u) * 0.5f);
            const float distAdj = readF32(rdram, paramsPtr + 0x128u);
            float pullDelta = (dist - ((dist * tanBase) / tanCur)) * distAdj;
            if (camSmoothEnabled() && !diffVerifyEnabled())
            {
                const float minDist = getChaseMinDist();
                if (dist < minDist + 0.6f)
                {
                    const float closeFade = std::clamp(dist - (minDist - 0.4f), 0.0f, 1.0f);
                    pullDelta *= closeFade * closeFade * (3.0f - 2.0f * closeFade);
                }
            }

            camMat[12] += camMat[8] * pullDelta;
            camMat[13] += camMat[9] * pullDelta;
            camMat[14] += camMat[10] * pullDelta;
            camMat[15] = 1.0f;

            // 0x11FDC0..0x11FE80: landing bounce when global flag 0x32D364 != 0.
            if (readU32(rdram, 0x32D364u) != 0u)
            {
                R5900Context sub = frameCtx;
                setRegU32(&sub, 4, readU32(rdram, vehNode + 0x20u));
                callGuestAddress(0x1767D0u, rdram, &sub, runtime);
                const uint32_t grounded = getRegU32(&sub, 2);

                if (camSmoothEnabled())
                {
                    if (grounded != 0u)
                    {
                        if (g_enh.airTimeSec >= 1.0f)
                        {
                            g_enh.bounceTimeSec = 10.0f / 30.0f;
                        }
                        g_enh.airTimeSec = 0.0f;
                        writeS32(rdram, ctrlPtr + 0xE4u, 0);
                    }
                    else
                    {
                        g_enh.airTimeSec += g_enh.hostDtSec;
                    }

                    if (g_enh.bounceTimeSec > 0.0f)
                    {
                        const float fTimer = g_enh.bounceTimeSec * 30.0f;
                        const float t = fTimer - 5.0f;
                        const float bounceY = t * (t * -0.02f) + 0.5f;
                        g_enh.bounceTimeSec = std::max(0.0f, g_enh.bounceTimeSec - g_enh.hostDtSec);
                        camMat[13] += bounceY;
                    }
                    writeS32(rdram, ctrlPtr + 0xE8u, 0);
                }
                else
                {
                    int32_t airFrames = readS32(rdram, ctrlPtr + 0xE4u);
                    if (grounded != 0u)
                    {
                        if (airFrames >= 30)
                        {
                            writeS32(rdram, ctrlPtr + 0xE4u, 0);
                            writeS32(rdram, ctrlPtr + 0xE8u, 10);
                        }
                        else if (airFrames != 0)
                        {
                            writeS32(rdram, ctrlPtr + 0xE4u, 0);
                        }
                    }
                    else
                    {
                        writeS32(rdram, ctrlPtr + 0xE4u, airFrames + 1);
                    }

                    const int32_t bounceTimer = readS32(rdram, ctrlPtr + 0xE8u);
                    if (bounceTimer != 0)
                    {
                        const float t = static_cast<float>(bounceTimer - 5);
                        const float bounceY = t * (t * -0.02f) + 0.5f;
                        writeS32(rdram, ctrlPtr + 0xE8u, bounceTimer - 1);
                        camMat[13] += bounceY;
                    }
                }
            }

            // 0x11FE84..0x120000: minimum clearance pushback against vehicle origin.
            if (readU32(rdram, ctrlPtr + 0x54u) == 0u)
            {
                if (camSmoothEnabled() && !diffVerifyEnabled())
                {
                    const float cdx = vx - camMat[12];
                    const float cdy = vy - camMat[13];
                    const float cdz = vz - camMat[14];
                    const float curDist = std::sqrt(cdx * cdx + cdy * cdy + cdz * cdz);
                    const float pen = computeSmoothCloseClearancePushForMinDist(curDist, getChaseMinDist());
                    if (pen > 0.0f && curDist > 1e-4f)
                    {
                        float nx = cdx;
                        float ny = cdy;
                        float nz = cdz;
                        normalize3(nx, ny, nz);
                        camMat[12] -= nx * pen;
                        camMat[13] -= ny * pen;
                        camMat[14] -= nz * pen;
                        camMat[13] += pen * 0.15f;
                    }
                }
                else
                {
                    const uint32_t curCam = readU32(rdram, 0x32C4E0u);
                    const float cdx = readF32(rdram, vehPtr + 0x90u) - readF32(rdram, curCam + 0x70u);
                    const float cdy = readF32(rdram, vehPtr + 0x94u) - readF32(rdram, curCam + 0x74u);
                    const float cdz = readF32(rdram, vehPtr + 0x98u) - readF32(rdram, curCam + 0x78u);
                    const float curDist = std::sqrt(cdx * cdx + cdy * cdy + cdz * cdz);
                    if (curDist < 2.5f)
                    {
                        const float pen = 2.5f - curDist;
                        float nx = cdx;
                        float ny = cdy;
                        float nz = cdz;
                        normalize3(nx, ny, nz);
                        camMat[12] -= nx * pen;
                        camMat[13] -= ny * pen;
                        camMat[14] -= nz * pen;
                        camMat[13] += pen * 0.25f;
                    }
                }
            }

            // Smooth outward chase-distance recovery so the camera never teleports back in 1 frame.
            if (camSmoothEnabled() && !diffVerifyEnabled() && lookBack == 0u)
            {
                const float rdx = camMat[12] - vx;
                const float rdy = camMat[13] - vy;
                const float rdz = camMat[14] - vz;
                const float postDist = std::sqrt(rdx * rdx + rdy * rdy + rdz * rdz);
                if (postDist > 1e-4f)
                {
                    if (!g_enh.hasSmoothedChaseDist)
                    {
                        g_enh.smoothedChaseDist = postDist;
                        g_enh.hasSmoothedChaseDist = true;
                    }
                    else
                    {
                        const float nextDist = stepSmoothChaseDistRecovery(g_enh.smoothedChaseDist, postDist, g_enh.hostDtSec);
                        if (nextDist < postDist - 1e-5f)
                        {
                            const float scale = nextDist / postDist;
                            camMat[12] = vx + rdx * scale;
                            camMat[13] = vy + rdy * scale;
                            camMat[14] = vz + rdz * scale;
                        }
                        g_enh.smoothedChaseDist = nextDist;
                    }
                }
            }

            // Smooth 360-degree right-stick or RMB-drag orbit around vehicle anchor (opt-out: MSAE_CAM_ORBIT=0).
            if (camOrbitEnabled() && !diffVerifyEnabled())
            {
                const ps2_mouse_host::HostMouseSnapshot mouseSnap = ps2_mouse_host::readSnapshot();
                float mouseDx = 0.0f;
                float mouseDy = 0.0f;
                ps2_mouse_host::consumeMouseDelta(mouseDx, mouseDy);
                const bool menuActive = ps2_mouse_host::isMenuActive();
                const bool rmbOrbit = (playerIdx == 0u) && !menuActive && mouseSnap.windowFocused && mouseSnap.rightDown;

                if (!menuActive && playerIdx == 0u)
                {
                    ps2_mouse_host::setDesiredCursorMode(rmbOrbit ? ps2_mouse_host::CursorMode::Locked
                                                                  : ps2_mouse_host::CursorMode::Hidden);
                }

                if (lookBack != 0u)
                {
                    g_enh.yawRad = 0.0f;
                    g_enh.yawVel = 0.0f;
                    g_enh.pitchRad = 0.0f;
                    g_enh.pitchVel = 0.0f;
                    g_enh.idleSec = 0.0f;
                }
                else if (rmbOrbit)
                {
                    if (mouseOrbitInvertX())
                        mouseDx = -mouseDx;
                    stepMouseOrbitState(g_enh.yawRad, g_enh.yawVel,
                                        g_enh.pitchRad, g_enh.pitchVel,
                                        g_enh.idleSec, mouseDx,
                                        configuredMouseOrbitSens(), g_enh.hostDtSec);
                }
                else
                {
                    ps2_pad_host::HostPadState padState{};
                    float normRx = 0.0f;
                    float normRy = 0.0f;
                    if (ps2_pad_host::readController(static_cast<int>(playerIdx), padState) && padState.connected)
                    {
                        normRx = (static_cast<float>(padState.rx) - 128.0f) / 127.0f;
                        normRy = (static_cast<float>(padState.ry) - 128.0f) / 127.0f;
                    }
                    stepSmoothOrbitState(g_enh.yawRad, g_enh.yawVel,
                                         g_enh.pitchRad, g_enh.pitchVel,
                                         g_enh.idleSec, normRx, normRy, fwdSpeed, g_enh.hostDtSec);
                }

                if (lookBack == 0u && (std::fabs(g_enh.yawRad) > 1e-4f || std::fabs(g_enh.pitchRad) > 1e-4f))
                    {
                        const float anchor[3] = {vx, vy + 1.15f, vz};
                        const float offX = camMat[12] - anchor[0];
                        const float offY = camMat[13] - anchor[1];
                        const float offZ = camMat[14] - anchor[2];

                        // Rotate offset around world Y by yawRad.
                        const float cy = std::cos(g_enh.yawRad);
                        const float sy = std::sin(g_enh.yawRad);
                        const float yawX = offX * cy + offZ * sy;
                        const float yawY = offY;
                        const float yawZ = -offX * sy + offZ * cy;

                        // Rotate around camera-right axis by pitchRad.
                        const float horizLen = std::sqrt(yawX * yawX + yawZ * yawZ);
                        float rotX = yawX;
                        float rotY = yawY;
                        float rotZ = yawZ;
                        if (horizLen > 1e-4f)
                        {
                            // Look dir is (-yawX, -yawY, -yawZ); right = cross((0,1,0), lookDir) = (-yawZ, 0, yawX) / horizLen.
                            const float ax = -yawZ / horizLen;
                            const float az = yawX / horizLen;
                            const float cp = std::cos(g_enh.pitchRad);
                            const float sp = std::sin(g_enh.pitchRad);
                            const float kDotV = ax * yawX + az * yawZ;
                            // Rodrigues rotation around unit axis (ax, 0, az).
                            const float c0x = -az * yawY;
                            const float c0y = az * yawX - ax * yawZ;
                            const float c0z = ax * yawY;
                            rotX = yawX * cp + c0x * sp + ax * kDotV * (1.0f - cp);
                            rotY = yawY * cp + c0y * sp;
                            rotZ = yawZ * cp + c0z * sp + az * kDotV * (1.0f - cp);
                        }

                        float newCam[3] = {
                            anchor[0] + rotX,
                            std::max(anchor[1] + 0.35f, anchor[1] + rotY),
                            anchor[2] + rotZ,
                        };

                        // Prevent orbited camera from clipping into cliffs/ground.
                        const uint32_t tmpCamAddr = frameSp + 0x40u;
                        const uint32_t tmpTgtAddr = frameSp + 0x50u;
                        const uint32_t tmpDirAddr = frameSp + 0x60u;
                        writeF32(rdram, tmpCamAddr + 0x00u, newCam[0]);
                        writeF32(rdram, tmpCamAddr + 0x04u, newCam[1]);
                        writeF32(rdram, tmpCamAddr + 0x08u, newCam[2]);
                        writeF32(rdram, tmpTgtAddr + 0x00u, anchor[0]);
                        writeF32(rdram, tmpTgtAddr + 0x04u, anchor[1]);
                        writeF32(rdram, tmpTgtAddr + 0x08u, anchor[2]);
                        run1214B0Body(rdram, &frameCtx, runtime, tmpCamAddr, tmpTgtAddr, tmpDirAddr);
                        newCam[0] = readF32(rdram, tmpCamAddr + 0x00u);
                        newCam[1] = readF32(rdram, tmpCamAddr + 0x04u);
                        newCam[2] = readF32(rdram, tmpCamAddr + 0x08u);

                        float c2x = anchor[0] - newCam[0];
                        float c2y = anchor[1] - newCam[1];
                        float c2z = anchor[2] - newCam[2];
                        const float lookLen = std::sqrt(c2x * c2x + c2y * c2y + c2z * c2z);
                        if (lookLen > 1e-4f)
                        {
                            c2x /= lookLen;
                            c2y /= lookLen;
                            c2z /= lookLen;
                            // Left-handed / MotorStorm camera basis: c0 = normalize(cross((0,1,0), c2)), c1 = cross(c2, c0).
                            float c0x = c2z;
                            float c0y = 0.0f;
                            float c0z = -c2x;
                            const float c0Len = std::sqrt(c0x * c0x + c0z * c0z);
                            if (c0Len > 1e-4f)
                            {
                                c0x /= c0Len;
                                c0z /= c0Len;
                            }
                            else
                            {
                                c0x = 1.0f;
                                c0z = 0.0f;
                            }
                            const float c1x = c2y * c0z - c2z * c0y;
                            const float c1y = c2z * c0x - c2x * c0z;
                            const float c1z = c2x * c0y - c2y * c0x;

                            camMat[0] = c0x; camMat[1] = c0y; camMat[2] = c0z; camMat[3] = 0.0f;
                            camMat[4] = c1x; camMat[5] = c1y; camMat[6] = c1z; camMat[7] = 0.0f;
                            camMat[8] = c2x; camMat[9] = c2y; camMat[10] = c2z; camMat[11] = 0.0f;
                            camMat[12] = newCam[0]; camMat[13] = newCam[1]; camMat[14] = newCam[2]; camMat[15] = 1.0f;
                        }
                    }
            }

            std::memcpy(rdram + (frameSp & kRdramMask), camMat, sizeof(camMat));
            run22F490Body(rdram, &frameCtx, runtime, readU32(rdram, 0x32C4E0u), frameSp);

            const uint16_t modeTag = static_cast<uint16_t>((lookBack + readU32(rdram, ctrlPtr + 0x54u)) & 0xFFFFu);
            writeU16(rdram, ctrlPtr + 0x10u, modeTag);
            run121748Body(rdram, ctrlPtr);

            if (static_cast<int32_t>(lookBack) != static_cast<int32_t>(readS8(rdram, ctrlPtr + 0x50u)))
            {
                writeU8(rdram, ctrlPtr + 0x50u, static_cast<uint8_t>(lookBack & 0xFFu));
                R5900Context sub = frameCtx;
                setRegU32(&sub, 4, readU32(rdram, padPtr + 0x14u));
                callGuestAddress(0x21B158u, rdram, &sub, runtime);
            }
        }

        // Exact 1:1 decompilation of sub_00120078 (GameplayCamera::tick).
        inline void run120078Body(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime,
                                  uint32_t ctrlPtr, uint32_t playerIdx)
        {
            updateHostCameraDt();
            run11F950Body(rdram, ctx, runtime, ctrlPtr, playerIdx);

            if (readU32(rdram, ctrlPtr + 0x58u) != 0u && playerIdx == 0u)
            {
                run11FA20Body(rdram, ctx, runtime, ctrlPtr, playerIdx);
                return;
            }

            if (run11F868Body(rdram, ctx, runtime, ctrlPtr, playerIdx) != 0u)
            {
                R5900Context sub = *ctx;
                setRegU32(&sub, 4, ctrlPtr);
                setRegU32(&sub, 5, playerIdx);
                callGuestAddress(0x11D728u, rdram, &sub, runtime);
            }
            else if (run11F8D0Body(rdram, ctrlPtr, playerIdx) != 0u)
            {
                R5900Context sub = *ctx;
                setRegU32(&sub, 4, ctrlPtr);
                setRegU32(&sub, 5, playerIdx);
                callGuestAddress(0x11E140u, rdram, &sub, runtime);
            }
            else
            {
                R5900Context sub = *ctx;
                setRegU32(&sub, 4, ctrlPtr);
                setRegU32(&sub, 5, playerIdx);
                callGuestAddress(0x11E6B0u, rdram, &sub, runtime);
            }

            writeU32(rdram, ctrlPtr + 0xE0u, 1u);
            run11FA20Body(rdram, ctx, runtime, ctrlPtr, playerIdx);
        }

        // Exact 1:1 decompilation of sub_001214B0 (camera terrain/cliff raycast avoidance).
        inline void run1214B0Body(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime,
                                  uint32_t camPosAddr, uint32_t targetPosAddr, uint32_t outLookDirAddr)
        {
            const uint32_t savedSp = getRegU32(ctx, 29);
            const uint32_t frameSp = savedSp - 0xE0u;
            R5900Context frameCtx = *ctx;
            setRegU32(&frameCtx, 29, frameSp);

            uint32_t worldColPtr = 0u;
            {
                R5900Context sub = frameCtx;
                callGuestAddress(0x106CA0u, rdram, &sub, runtime);
                worldColPtr = getRegU32(&sub, 2);
            }
            const uint32_t hitResAddr = frameSp + 0x30u;
            {
                R5900Context sub = frameCtx;
                setRegU32(&sub, 4, hitResAddr);
                callGuestAddress(0x2ABB98u, rdram, &sub, runtime);
            }

            float camPos[3] = {
                readF32(rdram, camPosAddr + 0x00u),
                readF32(rdram, camPosAddr + 0x04u),
                readF32(rdram, camPosAddr + 0x08u),
            };
            const float targetPos[3] = {
                readF32(rdram, targetPosAddr + 0x00u),
                readF32(rdram, targetPosAddr + 0x04u),
                readF32(rdram, targetPosAddr + 0x08u),
            };

            const float dx = camPos[0] - targetPos[0];
            const float dy = camPos[1] - targetPos[1];
            const float dz = camPos[2] - targetPos[2];
            const float dist = std::sqrt(dx * dx + dy * dy + dz * dz);
            float maxPull = dist - 0.5f;
            if (maxPull < 0.0f)
                maxPull = 0.0f;

            float nx = dx;
            float ny = dy;
            float nz = dz;
            normalize3(nx, ny, nz);

            const float rayEnd[3] = {
                camPos[0] + nx,
                camPos[1] + ny,
                camPos[2] + nz,
            };
            writeF32(rdram, frameSp + 0x00u, rayEnd[0]);
            writeF32(rdram, frameSp + 0x04u, rayEnd[1]);
            writeF32(rdram, frameSp + 0x08u, rayEnd[2]);

            uint32_t hit = 0u;
            {
                R5900Context sub = frameCtx;
                setRegU32(&sub, 4, worldColPtr);
                setRegU32(&sub, 5, targetPosAddr);
                setRegU32(&sub, 6, frameSp + 0x00u);
                setRegU32(&sub, 7, hitResAddr);
                callGuestAddress(0x26CF78u, rdram, &sub, runtime);
                hit = getRegU32(&sub, 2);
            }

            g_snapshot.collisionPulled = (hit != 0u);
            if (camSmoothEnabled() && !diffVerifyEnabled())
            {
                const float smoothMaxPull = std::max(0.0f, dist - getChaseMinDist());
                float rawPull = 0.0f;
                if (hit != 0u)
                {
                    const float hitPos[3] = {
                        readF32(rdram, frameSp + 0x40u),
                        readF32(rdram, frameSp + 0x44u),
                        readF32(rdram, frameSp + 0x48u),
                    };
                    const float pdx = rayEnd[0] - hitPos[0];
                    const float pdy = rayEnd[1] - hitPos[1];
                    const float pdz = rayEnd[2] - hitPos[2];
                    rawPull = std::sqrt(pdx * pdx + pdy * pdy + pdz * pdz);
                }

                g_enh.smoothPullLen = stepSmoothCollisionPull(g_enh.smoothPullLen, rawPull, smoothMaxPull, g_enh.hostDtSec);
                if (g_enh.smoothPullLen > 1e-3f)
                {
                    const float pull = g_enh.smoothPullLen;
                    camPos[0] -= nx * pull;
                    camPos[1] -= ny * pull;
                    camPos[2] -= nz * pull;
                    writeF32(rdram, camPosAddr + 0x00u, camPos[0]);
                    writeF32(rdram, camPosAddr + 0x04u, camPos[1]);
                    writeF32(rdram, camPosAddr + 0x08u, camPos[2]);
                    float ldx = targetPos[0] - camPos[0];
                    float ldy = targetPos[1] - camPos[1];
                    float ldz = targetPos[2] - camPos[2];
                    normalize3(ldx, ldy, ldz);
                    writeF32(rdram, outLookDirAddr + 0x00u, ldx);
                    writeF32(rdram, outLookDirAddr + 0x04u, ldy);
                    writeF32(rdram, outLookDirAddr + 0x08u, ldz);
                }
            }
            else if (hit != 0u)
            {
                const float hitPos[3] = {
                    readF32(rdram, frameSp + 0x40u),
                    readF32(rdram, frameSp + 0x44u),
                    readF32(rdram, frameSp + 0x48u),
                };
                float lookDir[3] = {};
                applyCameraCollisionPull(targetPos, camPos, rayEnd, hitPos, maxPull, lookDir);

                writeF32(rdram, camPosAddr + 0x00u, camPos[0]);
                writeF32(rdram, camPosAddr + 0x04u, camPos[1]);
                writeF32(rdram, camPosAddr + 0x08u, camPos[2]);

                writeF32(rdram, outLookDirAddr + 0x00u, lookDir[0]);
                writeF32(rdram, outLookDirAddr + 0x04u, lookDir[1]);
                writeF32(rdram, outLookDirAddr + 0x08u, lookDir[2]);
            }
        }

        // Exact 1:1 decompilation of sub_00120120 (add vehicle-scaled camera shake).
        inline void run120120Body(uint8_t *rdram, uint32_t ctrlPtr, float amount)
        {
            const int32_t vehIdx = readS32(rdram, ctrlPtr + 0x70u);
            uint32_t vehNode = 0u;
            if (vehIdx == -1)
            {
                const uint32_t curCamIdx = readU32(rdram, 0x327638u);
                const uint32_t playersBase = readU32(rdram, 0x32D398u);
                const uint32_t playerObj = readU32(rdram, playersBase + (curCamIdx << 2) + 0x12C4u);
                if (playerObj != 0u)
                    vehNode = readU32(rdram, playerObj + 0x0Cu);
                if (vehNode == 0u)
                {
                    const uint32_t vehMgr = readU32(rdram, 0x32D350u);
                    const uint32_t listPtr = readU32(rdram, vehMgr + 0x0Cu);
                    const uint32_t entry0 = readU32(rdram, listPtr);
                    vehNode = readU32(rdram, entry0 + 0x20u);
                }
            }
            else
            {
                const uint32_t vehMgr = readU32(rdram, 0x32D350u);
                const uint32_t listPtr = readU32(rdram, vehMgr + 0x0Cu);
                const uint32_t entry = readU32(rdram, listPtr + (static_cast<uint32_t>(vehIdx) << 2));
                vehNode = readU32(rdram, entry + 0x20u);
            }

            const uint32_t modeByte = readU8(rdram, ctrlPtr + 0x54u);
            const uint32_t paramsPtr = vehNode + 0x70u + (modeByte << 9);
            const float scale = readF32(rdram, paramsPtr + 0x100u);
            const float clampMax = readF32(rdram, paramsPtr + 0x108u);
            run126A28Body(rdram, ctrlPtr + 0x20u, amount * scale, clampMax);
        }

        // Exact 1:1 decompilation of sub_0011D540 (ChaseCamera::orthonormalizeHorizontalBasis).
        inline void run11D540Body(uint8_t *rdram, uint32_t matAddr)
        {
            float cols[3][4] = {};
            std::memcpy(cols, rdram + (matAddr & kRdramMask), sizeof(cols));
            orthonormalizeHorizontalBasis(cols);
            std::memcpy(rdram + (matAddr & kRdramMask), cols, sizeof(cols));
        }

        // Exact 1:1 decompilation of sub_0011BF88 (MenuOrbitCamera::tick).
        inline void run11BF88Body(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime,
                                  uint32_t ctrlPtr, uint32_t playerIdx)
        {
            const uint32_t savedSp = getRegU32(ctx, 29);
            const uint32_t frameSp = savedSp - 0x40u;
            R5900Context frameCtx = *ctx;
            setRegU32(&frameCtx, 29, frameSp);

            run126880Body(rdram, ctrlPtr + 0x20u);

            uint32_t animObj = 0u;
            {
                R5900Context sub = frameCtx;
                setRegU32(&sub, 4, readU32(rdram, 0x32D3ACu)); // $gp - 0x1244
                callGuestAddress(0x2140C0u, rdram, &sub, runtime);
                animObj = getRegU32(&sub, 2);
            }
            {
                R5900Context sub = frameCtx;
                setRegU32(&sub, 4, frameSp);
                setRegU32(&sub, 5, animObj);
                setRegU32(&sub, 6, 1u);
                callGuestAddress(0x232ED0u, rdram, &sub, runtime);
            }

            const uint32_t menuCamCfg = readU32(rdram, 0x32D3ACu);
            uint32_t targetMatPtr = 0u;
            if (readU32(rdram, menuCamCfg + 0x18u) != 0u)
            {
                const uint32_t playersBase = readU32(rdram, 0x32D398u);
                const uint32_t playerObj = readU32(rdram, playersBase + (playerIdx << 2) + 0x12C4u);
                const uint32_t vehNode = readU32(rdram, playerObj + 0x0Cu);
                const uint32_t vehPtr = readU32(rdram, vehNode + 0x20u);
                targetMatPtr = vehPtr + 0x60u;
            }

            const uint32_t activeCam = readU32(rdram, 0x32C4E0u);
            const float savedNear = readF32(rdram, activeCam + 0xC4u);
            const float savedFar = readF32(rdram, activeCam + 0xC8u);

            {
                R5900Context sub = frameCtx;
                setRegU32(&sub, 4, activeCam);
                setRegU32(&sub, 5, readU32(rdram, menuCamCfg + 0x08u));
                setRegU32(&sub, 6, readU32(rdram, frameSp));
                setRegU32(&sub, 7, targetMatPtr);
                sub.f[12] = readF32(rdram, menuCamCfg + 0x0Cu);
                callGuestAddress(0x22F600u, rdram, &sub, runtime);
            }

            run22F588Body(rdram, readU32(rdram, 0x32C4E0u), savedNear);
            run22F598Body(rdram, readU32(rdram, 0x32C4E0u), savedFar);
            run121748Body(rdram, ctrlPtr);
        }

        // Exact 1:1 decompilation of sub_00121D58 (CameraManager::tickAllCameras).
        inline void run121D58Body(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
        {
            const int32_t numCams = readS32(rdram, 0x32763Cu); // $gp - 0x6FB4
            if (numCams <= 0)
            {
                writeS32(rdram, 0x327638u, 0);
                run121E58Body(rdram, 0);
                return;
            }

            for (int32_t i = 0; i < readS32(rdram, 0x32763Cu); ++i)
            {
                writeS32(rdram, 0x327638u, i); // $gp - 0x6FB8
                run121E58Body(rdram, i);

                const uint32_t slotOff = static_cast<uint32_t>(i) << 2;
                const uint32_t pendingSlot = 0x32D548u + slotOff;
                const uint32_t activeSlot = 0x32D4B8u + slotOff;

                const uint32_t pendingCtrl = readU32(rdram, pendingSlot);
                if (pendingCtrl != 0u)
                {
                    const uint32_t oldCtrl = readU32(rdram, activeSlot);
                    const uint32_t oldVtbl = readU32(rdram, oldCtrl + 0x14u);
                    const int16_t exitOff = readS16(rdram, oldVtbl + 0x18u);
                    const uint32_t exitFn = readU32(rdram, oldVtbl + 0x1Cu);
                    {
                        R5900Context sub = *ctx;
                        setRegU32(&sub, 4, static_cast<uint32_t>(static_cast<int32_t>(oldCtrl) + exitOff));
                        setRegU32(&sub, 5, static_cast<uint32_t>(i));
                        callGuestAddress(exitFn, rdram, &sub, runtime);
                    }

                    const uint32_t newCtrl = readU32(rdram, pendingSlot);
                    const uint32_t newVtbl = readU32(rdram, newCtrl + 0x14u);
                    const int16_t enterOff = readS16(rdram, newVtbl + 0x10u);
                    const uint32_t enterFn = readU32(rdram, newVtbl + 0x14u);
                    {
                        R5900Context sub = *ctx;
                        setRegU32(&sub, 4, static_cast<uint32_t>(static_cast<int32_t>(newCtrl) + enterOff));
                        setRegU32(&sub, 5, static_cast<uint32_t>(i));
                        callGuestAddress(enterFn, rdram, &sub, runtime);
                    }

                    const uint32_t committed = readU32(rdram, pendingSlot);
                    writeU32(rdram, pendingSlot, 0u);
                    writeU32(rdram, activeSlot, committed);
                }

                const uint32_t activeCtrl = readU32(rdram, activeSlot);
                const uint32_t activeVtbl = readU32(rdram, activeCtrl + 0x14u);
                const int16_t tickOff = readS16(rdram, activeVtbl + 0x20u);
                const uint32_t tickFn = readU32(rdram, activeVtbl + 0x24u);
                {
                    R5900Context sub = *ctx;
                    setRegU32(&sub, 4, static_cast<uint32_t>(static_cast<int32_t>(activeCtrl) + tickOff));
                    setRegU32(&sub, 5, static_cast<uint32_t>(i));
                    callGuestAddress(tickFn, rdram, &sub, runtime);
                }
            }

            writeS32(rdram, 0x327638u, 0);
            run121E58Body(rdram, 0);
        }

        // --- Hook Wrappers (with MSAE_DECOMP_DIFF=1 verification) ---

        void hook2533D8(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
        {
            const uint32_t camPtr = getRegU32(ctx, 4);
            if (diffVerifyEnabled() && g_orig2533D8)
            {
                globalDiffStats().checks.fetch_add(1u, std::memory_order_relaxed);
                const uint32_t sAct = readU32(rdram, 0x32C4E0u);
                const uint32_t sCull = readU32(rdram, 0x32C4D8u);
                const uint16_t sDirty = readU16(rdram, 0x32C510u);

                R5900Context orig = *ctx;
                callGuestFunction(g_orig2533D8, 0x2533D8u, rdram, &orig, runtime);
                const uint32_t gAct = readU32(rdram, 0x32C4E0u);
                const uint32_t gCull = readU32(rdram, 0x32C4D8u);
                const uint16_t gDirty = readU16(rdram, 0x32C510u);

                writeU32(rdram, 0x32C4E0u, sAct);
                writeU32(rdram, 0x32C4D8u, sCull);
                writeU16(rdram, 0x32C510u, sDirty);

                run2533D8Body(rdram, camPtr);
                if (gAct != readU32(rdram, 0x32C4E0u) ||
                    gCull != readU32(rdram, 0x32C4D8u) ||
                    gDirty != readU16(rdram, 0x32C510u))
                {
                    logDiffMismatch("camctrl_2533D8", 0x2533D8u, "camState", gCull, readU32(rdram, 0x32C4D8u));
                }
                finishHookReturn(ctx);
                return;
            }
            run2533D8Body(rdram, camPtr);
            finishHookReturn(ctx);
        }

        void hook2533F8(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
        {
            if (diffVerifyEnabled() && g_orig2533F8)
            {
                globalDiffStats().checks.fetch_add(1u, std::memory_order_relaxed);
                const uint32_t sCull = readU32(rdram, 0x32C4D8u);
                const uint16_t sDirty = readU16(rdram, 0x32C510u);
                R5900Context orig = *ctx;
                callGuestFunction(g_orig2533F8, 0x2533F8u, rdram, &orig, runtime);
                const uint32_t gCull = readU32(rdram, 0x32C4D8u);
                const uint16_t gDirty = readU16(rdram, 0x32C510u);
                writeU32(rdram, 0x32C4D8u, sCull);
                writeU16(rdram, 0x32C510u, sDirty);
                run2533F8Body(rdram);
                if (gCull != readU32(rdram, 0x32C4D8u) || gDirty != readU16(rdram, 0x32C510u))
                {
                    logDiffMismatch("camctrl_2533F8", 0x2533F8u, "hudCam", gCull, readU32(rdram, 0x32C4D8u));
                }
                finishHookReturn(ctx);
                return;
            }
            run2533F8Body(rdram);
            finishHookReturn(ctx);
        }

        void hook253420(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
        {
            if (diffVerifyEnabled() && g_orig253420)
            {
                globalDiffStats().checks.fetch_add(1u, std::memory_order_relaxed);
                const uint32_t sCull = readU32(rdram, 0x32C4D8u);
                const uint16_t sDirty = readU16(rdram, 0x32C510u);
                R5900Context orig = *ctx;
                callGuestFunction(g_orig253420, 0x253420u, rdram, &orig, runtime);
                const uint32_t gCull = readU32(rdram, 0x32C4D8u);
                const uint16_t gDirty = readU16(rdram, 0x32C510u);
                writeU32(rdram, 0x32C4D8u, sCull);
                writeU16(rdram, 0x32C510u, sDirty);
                run253420Body(rdram);
                if (gCull != readU32(rdram, 0x32C4D8u) || gDirty != readU16(rdram, 0x32C510u))
                {
                    logDiffMismatch("camctrl_253420", 0x253420u, "syncCull", gCull, readU32(rdram, 0x32C4D8u));
                }
                finishHookReturn(ctx);
                return;
            }
            run253420Body(rdram);
            finishHookReturn(ctx);
        }

        void hook22F490(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
        {
            const uint32_t camPtr = getRegU32(ctx, 4);
            const uint32_t matAddr = getRegU32(ctx, 5);
            if (diffVerifyEnabled() && g_orig22F490)
            {
                globalDiffStats().checks.fetch_add(1u, std::memory_order_relaxed);
                std::array<uint8_t, 0xE0u> savedCam{};
                std::memcpy(savedCam.data(), rdram + (camPtr & kRdramMask), savedCam.size());

                R5900Context orig = *ctx;
                callGuestFunction(g_orig22F490, 0x22F490u, rdram, &orig, runtime);
                std::array<uint8_t, 0xE0u> guestCam{};
                std::memcpy(guestCam.data(), rdram + (camPtr & kRdramMask), guestCam.size());

                std::memcpy(rdram + (camPtr & kRdramMask), savedCam.data(), savedCam.size());
                run22F490Body(rdram, ctx, runtime, camPtr, matAddr);
                if (std::memcmp(guestCam.data(), rdram + (camPtr & kRdramMask), guestCam.size()) != 0)
                {
                    logDiffMismatch("camctrl_22F490", 0x22F490u, "worldMat", 0u, 1u);
                }
                finishHookReturn(ctx);
                return;
            }
            run22F490Body(rdram, ctx, runtime, camPtr, matAddr);
            finishHookReturn(ctx);
        }

        void hook22F4E8(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
        {
            const uint32_t camPtr = getRegU32(ctx, 4);
            const uint32_t matAddr = getRegU32(ctx, 5);
            if (diffVerifyEnabled() && g_orig22F4E8)
            {
                globalDiffStats().checks.fetch_add(1u, std::memory_order_relaxed);
                std::array<uint8_t, 0xE0u> savedCam{};
                std::memcpy(savedCam.data(), rdram + (camPtr & kRdramMask), savedCam.size());

                R5900Context orig = *ctx;
                callGuestFunction(g_orig22F4E8, 0x22F4E8u, rdram, &orig, runtime);
                std::array<uint8_t, 0xE0u> guestCam{};
                std::memcpy(guestCam.data(), rdram + (camPtr & kRdramMask), guestCam.size());

                std::memcpy(rdram + (camPtr & kRdramMask), savedCam.data(), savedCam.size());
                run22F4E8Body(rdram, ctx, runtime, camPtr, matAddr);
                if (std::memcmp(guestCam.data(), rdram + (camPtr & kRdramMask), guestCam.size()) != 0)
                {
                    logDiffMismatch("camctrl_22F4E8", 0x22F4E8u, "viewMat", 0u, 1u);
                }
                finishHookReturn(ctx);
                return;
            }
            run22F4E8Body(rdram, ctx, runtime, camPtr, matAddr);
            finishHookReturn(ctx);
        }

        void hook22F538(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
        {
            const uint32_t camPtr = getRegU32(ctx, 4);
            const float fov = ctx->f[12];
            if (diffVerifyEnabled() && g_orig22F538)
            {
                globalDiffStats().checks.fetch_add(1u, std::memory_order_relaxed);
                R5900Context orig = *ctx;
                callGuestFunction(g_orig22F538, 0x22F538u, rdram, &orig, runtime);
                const float gFov = readF32(rdram, camPtr + 0xC0u);
                run22F538Body(rdram, camPtr, fov);
                if (f32ToBits(gFov) != f32ToBits(readF32(rdram, camPtr + 0xC0u)))
                {
                    logDiffMismatch("camctrl_22F538", 0x22F538u, "fov", f32ToBits(gFov), f32ToBits(fov));
                }
                finishHookReturn(ctx);
                return;
            }
            run22F538Body(rdram, camPtr, fov);
            finishHookReturn(ctx);
        }

        void hook22F588(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
        {
            const uint32_t camPtr = getRegU32(ctx, 4);
            const float nearZ = ctx->f[12];
            if (diffVerifyEnabled() && g_orig22F588)
            {
                globalDiffStats().checks.fetch_add(1u, std::memory_order_relaxed);
                R5900Context orig = *ctx;
                callGuestFunction(g_orig22F588, 0x22F588u, rdram, &orig, runtime);
                const float gNear = readF32(rdram, camPtr + 0xC4u);
                run22F588Body(rdram, camPtr, nearZ);
                if (f32ToBits(gNear) != f32ToBits(readF32(rdram, camPtr + 0xC4u)))
                {
                    logDiffMismatch("camctrl_22F588", 0x22F588u, "nearZ", f32ToBits(gNear), f32ToBits(nearZ));
                }
                finishHookReturn(ctx);
                return;
            }
            run22F588Body(rdram, camPtr, nearZ);
            finishHookReturn(ctx);
        }

        void hook22F598(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
        {
            const uint32_t camPtr = getRegU32(ctx, 4);
            const float farZ = ctx->f[12];
            if (diffVerifyEnabled() && g_orig22F598)
            {
                globalDiffStats().checks.fetch_add(1u, std::memory_order_relaxed);
                R5900Context orig = *ctx;
                callGuestFunction(g_orig22F598, 0x22F598u, rdram, &orig, runtime);
                const float gFar = readF32(rdram, camPtr + 0xC8u);
                run22F598Body(rdram, camPtr, farZ);
                if (f32ToBits(gFar) != f32ToBits(readF32(rdram, camPtr + 0xC8u)))
                {
                    logDiffMismatch("camctrl_22F598", 0x22F598u, "farZ", f32ToBits(gFar), f32ToBits(farZ));
                }
                finishHookReturn(ctx);
                return;
            }
            run22F598Body(rdram, camPtr, farZ);
            finishHookReturn(ctx);
        }

        void hook121E58(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
        {
            const int32_t camIdx = static_cast<int32_t>(getRegU32(ctx, 4));
            if (diffVerifyEnabled() && g_orig121E58)
            {
                globalDiffStats().checks.fetch_add(1u, std::memory_order_relaxed);
                const uint32_t sAct = readU32(rdram, 0x32C4E0u);
                const uint32_t sCull = readU32(rdram, 0x32C4D8u);
                const uint16_t sDirty = readU16(rdram, 0x32C510u);
                const int32_t sIdx = readS32(rdram, 0x327640u);

                R5900Context orig = *ctx;
                callGuestFunction(g_orig121E58, 0x121E58u, rdram, &orig, runtime);
                const uint32_t gAct = readU32(rdram, 0x32C4E0u);
                const int32_t gIdx = readS32(rdram, 0x327640u);

                writeU32(rdram, 0x32C4E0u, sAct);
                writeU32(rdram, 0x32C4D8u, sCull);
                writeU16(rdram, 0x32C510u, sDirty);
                writeS32(rdram, 0x327640u, sIdx);

                run121E58Body(rdram, camIdx);
                if (gAct != readU32(rdram, 0x32C4E0u) || gIdx != readS32(rdram, 0x327640u))
                {
                    logDiffMismatch("camctrl_121E58", 0x121E58u, "activeIdx", gAct, readU32(rdram, 0x32C4E0u));
                }
                finishHookReturn(ctx);
                return;
            }
            run121E58Body(rdram, camIdx);
            finishHookReturn(ctx);
        }

        void hook121D58(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
        {
            run121D58Body(rdram, ctx, runtime);
            finishHookReturn(ctx);
        }

        void hook121748(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
        {
            const uint32_t ctrlPtr = getRegU32(ctx, 4);
            if (diffVerifyEnabled() && g_orig121748)
            {
                globalDiffStats().checks.fetch_add(1u, std::memory_order_relaxed);
                const int32_t curIdx = readS32(rdram, 0x327638u);
                const uint32_t dstListener = readU32(rdram, 0x330658u) + static_cast<uint32_t>(curIdx * 0x60);
                std::array<uint8_t, 0x50u> savedL{};
                std::array<uint8_t, 0x14u> savedC{};
                std::memcpy(savedL.data(), rdram + (dstListener & kRdramMask), savedL.size());
                std::memcpy(savedC.data(), rdram + (ctrlPtr & kRdramMask), savedC.size());

                R5900Context orig = *ctx;
                callGuestFunction(g_orig121748, 0x121748u, rdram, &orig, runtime);
                float gVel[3] = {
                    readF32(rdram, dstListener + 0x40u),
                    readF32(rdram, dstListener + 0x44u),
                    readF32(rdram, dstListener + 0x48u),
                };

                std::memcpy(rdram + (dstListener & kRdramMask), savedL.data(), savedL.size());
                std::memcpy(rdram + (ctrlPtr & kRdramMask), savedC.data(), savedC.size());
                run121748Body(rdram, ctrlPtr);

                for (uint32_t i = 0u; i < 3u; ++i)
                {
                    const float dVel = readF32(rdram, dstListener + 0x40u + (i << 2));
                    if (!floatBitsNear(gVel[i], dVel, 2u))
                    {
                        logDiffMismatch("camctrl_121748", 0x121748u, "vel", f32ToBits(gVel[i]), f32ToBits(dVel));
                    }
                }
                finishHookReturn(ctx);
                return;
            }
            run121748Body(rdram, ctrlPtr);
            finishHookReturn(ctx);
        }

        void hook120078(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
        {
            const uint32_t ctrlPtr = getRegU32(ctx, 4);
            const uint32_t playerIdx = getRegU32(ctx, 5);
            run120078Body(rdram, ctx, runtime, ctrlPtr, playerIdx);
            finishHookReturn(ctx);
        }

        void hook11F868(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
        {
            const uint32_t ctrlPtr = getRegU32(ctx, 4);
            const uint32_t playerIdx = getRegU32(ctx, 5);
            const uint32_t ret = run11F868Body(rdram, ctx, runtime, ctrlPtr, playerIdx);
            if (diffVerifyEnabled() && g_orig11F868)
            {
                globalDiffStats().checks.fetch_add(1u, std::memory_order_relaxed);
                R5900Context orig = *ctx;
                callGuestFunction(g_orig11F868, 0x11F868u, rdram, &orig, runtime);
                const uint32_t gRet = getRegU32(&orig, 2);
                if (gRet != ret)
                    logDiffMismatch("camctrl_11F868", 0x11F868u, "ret", gRet, ret);
            }
            setReturnU32(ctx, ret);
            finishHookReturn(ctx);
        }

        void hook11F8D0(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
        {
            const uint32_t ctrlPtr = getRegU32(ctx, 4);
            const uint32_t playerIdx = getRegU32(ctx, 5);
            const uint32_t ret = run11F8D0Body(rdram, ctrlPtr, playerIdx);
            if (diffVerifyEnabled() && g_orig11F8D0)
            {
                globalDiffStats().checks.fetch_add(1u, std::memory_order_relaxed);
                R5900Context orig = *ctx;
                callGuestFunction(g_orig11F8D0, 0x11F8D0u, rdram, &orig, runtime);
                const uint32_t gRet = getRegU32(&orig, 2);
                if (gRet != ret)
                    logDiffMismatch("camctrl_11F8D0", 0x11F8D0u, "ret", gRet, ret);
            }
            setReturnU32(ctx, ret);
            finishHookReturn(ctx);
        }

        void hook11F950(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
        {
            const uint32_t ctrlPtr = getRegU32(ctx, 4);
            const uint32_t playerIdx = getRegU32(ctx, 5);
            run11F950Body(rdram, ctx, runtime, ctrlPtr, playerIdx);
            finishHookReturn(ctx);
        }

        void hook11FA20(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
        {
            const uint32_t ctrlPtr = getRegU32(ctx, 4);
            const uint32_t playerIdx = getRegU32(ctx, 5);
            run11FA20Body(rdram, ctx, runtime, ctrlPtr, playerIdx);
            finishHookReturn(ctx);
        }

        void hook1214B0(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
        {
            const uint32_t camPosAddr = getRegU32(ctx, 4);
            const uint32_t targetPosAddr = getRegU32(ctx, 5);
            const uint32_t outLookDirAddr = getRegU32(ctx, 6);
            if (diffVerifyEnabled() && g_orig1214B0)
            {
                globalDiffStats().checks.fetch_add(1u, std::memory_order_relaxed);
                std::array<uint8_t, 16u> savedPos{};
                std::array<uint8_t, 16u> savedDir{};
                std::memcpy(savedPos.data(), rdram + (camPosAddr & kRdramMask), 16u);
                std::memcpy(savedDir.data(), rdram + (outLookDirAddr & kRdramMask), 16u);

                R5900Context orig = *ctx;
                callGuestFunction(g_orig1214B0, 0x1214B0u, rdram, &orig, runtime);
                float gPos[3] = {
                    readF32(rdram, camPosAddr + 0x00u),
                    readF32(rdram, camPosAddr + 0x04u),
                    readF32(rdram, camPosAddr + 0x08u),
                };

                std::memcpy(rdram + (camPosAddr & kRdramMask), savedPos.data(), 16u);
                std::memcpy(rdram + (outLookDirAddr & kRdramMask), savedDir.data(), 16u);
                run1214B0Body(rdram, ctx, runtime, camPosAddr, targetPosAddr, outLookDirAddr);

                for (uint32_t i = 0u; i < 3u; ++i)
                {
                    const float dPos = readF32(rdram, camPosAddr + (i << 2));
                    if (!floatBitsNear(gPos[i], dPos, 4u))
                    {
                        logDiffMismatch("camctrl_1214B0", 0x1214B0u, "camPos", f32ToBits(gPos[i]), f32ToBits(dPos));
                    }
                }
                finishHookReturn(ctx);
                return;
            }
            run1214B0Body(rdram, ctx, runtime, camPosAddr, targetPosAddr, outLookDirAddr);
            finishHookReturn(ctx);
        }

        void hook120120(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
        {
            const uint32_t ctrlPtr = getRegU32(ctx, 4);
            const float amount = ctx->f[12];
            if (diffVerifyEnabled() && g_orig120120)
            {
                globalDiffStats().checks.fetch_add(1u, std::memory_order_relaxed);
                const float savedTarget = readF32(rdram, ctrlPtr + 0x2Cu);
                R5900Context orig = *ctx;
                callGuestFunction(g_orig120120, 0x120120u, rdram, &orig, runtime);
                const float gTarget = readF32(rdram, ctrlPtr + 0x2Cu);
                writeF32(rdram, ctrlPtr + 0x2Cu, savedTarget);
                run120120Body(rdram, ctrlPtr, amount);
                const float dTarget = readF32(rdram, ctrlPtr + 0x2Cu);
                if (!floatBitsNear(gTarget, dTarget, 2u))
                {
                    logDiffMismatch("camctrl_120120", 0x120120u, "shakeTarget", f32ToBits(gTarget), f32ToBits(dTarget));
                }
                finishHookReturn(ctx);
                return;
            }
            run120120Body(rdram, ctrlPtr, amount);
            finishHookReturn(ctx);
        }

        void hook126880(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
        {
            const uint32_t shakePtr = getRegU32(ctx, 4);
            if (diffVerifyEnabled() && g_orig126880)
            {
                globalDiffStats().checks.fetch_add(1u, std::memory_order_relaxed);
                R5900Context orig = *ctx;
                callGuestFunction(g_orig126880, 0x126880u, rdram, &orig, runtime);
                std::array<uint8_t, 0x30u> guestS{};
                std::memcpy(guestS.data(), rdram + (shakePtr & kRdramMask), guestS.size());
                run126880Body(rdram, shakePtr);
                if (std::memcmp(guestS.data(), rdram + (shakePtr & kRdramMask), guestS.size()) != 0)
                {
                    logDiffMismatch("camctrl_126880", 0x126880u, "shakeReset", 0u, 1u);
                }
                finishHookReturn(ctx);
                return;
            }
            run126880Body(rdram, shakePtr);
            finishHookReturn(ctx);
        }

        void hook126908(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
        {
            const uint32_t shakePtr = getRegU32(ctx, 4);
            const float baseAmp = ctx->f[12];
            const float maxAmp = ctx->f[13];
            if (diffVerifyEnabled() && g_orig126908)
            {
                globalDiffStats().checks.fetch_add(1u, std::memory_order_relaxed);
                std::array<uint8_t, 0x30u> savedS{};
                std::memcpy(savedS.data(), rdram + (shakePtr & kRdramMask), savedS.size());

                R5900Context orig = *ctx;
                callGuestFunction(g_orig126908, 0x126908u, rdram, &orig, runtime);
                const float gOutX = readF32(rdram, shakePtr + 0x00u);
                const float gOutY = readF32(rdram, shakePtr + 0x04u);

                std::memcpy(rdram + (shakePtr & kRdramMask), savedS.data(), savedS.size());
                run126908Body(rdram, shakePtr, baseAmp, maxAmp);
                const float dOutX = readF32(rdram, shakePtr + 0x00u);
                const float dOutY = readF32(rdram, shakePtr + 0x04u);
                if (!floatBitsNear(gOutX, dOutX, 4u) || !floatBitsNear(gOutY, dOutY, 4u))
                {
                    logDiffMismatch("camctrl_126908", 0x126908u, "shakeOut", f32ToBits(gOutX), f32ToBits(dOutX));
                }
                finishHookReturn(ctx);
                return;
            }
            run126908Body(rdram, shakePtr, baseAmp, maxAmp);
            finishHookReturn(ctx);
        }

        void hook126A28(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
        {
            const uint32_t shakePtr = getRegU32(ctx, 4);
            const float addVal = ctx->f[12];
            const float clampMax = ctx->f[13];
            if (diffVerifyEnabled() && g_orig126A28)
            {
                globalDiffStats().checks.fetch_add(1u, std::memory_order_relaxed);
                const float saved = readF32(rdram, shakePtr + 0x0Cu);
                R5900Context orig = *ctx;
                callGuestFunction(g_orig126A28, 0x126A28u, rdram, &orig, runtime);
                const float gVal = readF32(rdram, shakePtr + 0x0Cu);
                writeF32(rdram, shakePtr + 0x0Cu, saved);
                run126A28Body(rdram, shakePtr, addVal, clampMax);
                const float dVal = readF32(rdram, shakePtr + 0x0Cu);
                if (f32ToBits(gVal) != f32ToBits(dVal))
                {
                    logDiffMismatch("camctrl_126A28", 0x126A28u, "shakeAdd", f32ToBits(gVal), f32ToBits(dVal));
                }
                finishHookReturn(ctx);
                return;
            }
            run126A28Body(rdram, shakePtr, addVal, clampMax);
            finishHookReturn(ctx);
        }

        void hook11D540(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
        {
            const uint32_t matAddr = getRegU32(ctx, 4);
            if (diffVerifyEnabled() && g_orig11D540)
            {
                globalDiffStats().checks.fetch_add(1u, std::memory_order_relaxed);
                std::array<uint8_t, 48u> savedM{};
                std::memcpy(savedM.data(), rdram + (matAddr & kRdramMask), 48u);

                R5900Context orig = *ctx;
                callGuestFunction(g_orig11D540, 0x11D540u, rdram, &orig, runtime);
                float gM[12] = {};
                std::memcpy(gM, rdram + (matAddr & kRdramMask), 48u);

                std::memcpy(rdram + (matAddr & kRdramMask), savedM.data(), 48u);
                run11D540Body(rdram, matAddr);
                for (uint32_t i = 0u; i < 12u; ++i)
                {
                    const float dV = readF32(rdram, matAddr + (i << 2));
                    if (!floatBitsNear(gM[i], dV, 2u))
                    {
                        logDiffMismatch("camctrl_11D540", 0x11D540u, "basis", f32ToBits(gM[i]), f32ToBits(dV));
                    }
                }
                finishHookReturn(ctx);
                return;
            }
            run11D540Body(rdram, matAddr);
            finishHookReturn(ctx);
        }

        void hook11BF88(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
        {
            const uint32_t ctrlPtr = getRegU32(ctx, 4);
            const uint32_t playerIdx = getRegU32(ctx, 5);
            run11BF88Body(rdram, ctx, runtime, ctrlPtr, playerIdx);
            finishHookReturn(ctx);
        }

        void hook1436A0(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
        {
            if (camOrbitEnabled() && !diffVerifyEnabled())
            {
                const uint32_t padPtr = getRegU32(ctx, 4);
                const uint32_t padBits = (padPtr != 0u) ? readU32(rdram, padPtr + 0x20u) : 0u;
                // Preserve Look Back (0x00C00000) while suppressing snapped Left/Right camera (0x0F000000).
                setReturnU32(ctx, ((padBits & 0x00C00000u) != 0u) ? 1u : 0u);
                finishHookReturn(ctx);
                return;
            }
            if (g_orig1436A0)
            {
                g_orig1436A0(rdram, ctx, runtime);
                return;
            }
            finishHookReturn(ctx);
        }
    } // namespace

    bool isEnabled()
    {
        static const bool autoEnable = camSmoothEnabled() || camOrbitEnabled();
        static const bool enabled = moduleToggleEnabled("MSAE_DECOMP_CAMERA_CTRL", autoEnable);
        return enabled;
    }

    const CameraCtrlSnapshot &currentSnapshot()
    {
        return g_snapshot;
    }

    float vu0SinExact(float angleRad)
    {
        // Exact VU0 SinCos microprogram (0x2BD1F0, vcallms 0x0) sine lane.
        // Note: VU0 runs in RTZ mode so (scaled - 0x4B400000) + 0x4B400000 performs exact
        // truncation toward zero (std::trunc); on x86 default RN mode we use std::trunc directly.
        constexpr float kPiOver2 = 1.57079637f;     // 0x3FC90FDB
        constexpr float kNegInv2Pi = -0.159154937f; // 0xBE22F983
        constexpr float kC7 = -76.5749588f;         // 0xC2992661
        constexpr float kC3 = -41.3416748f;         // 0xC2255DE0
        constexpr float kC5 = 81.6022263f;          // 0x42A33457
        constexpr float kC9 = 39.7106590f;          // 0x421ED7B7
        constexpr float kC1 = 6.28318501f;          // 0x40C90FDA

        const float ax = std::fabs(angleRad - kPiOver2);
        const float scaled = ax * kNegInv2Pi;
        const float rounded = std::trunc(scaled);
        const float frac = (rounded - scaled) - 0.5f;
        const float t = std::fabs(frac) - 0.25f;
        const float t2 = t * t;
        const float t4 = t2 * t2;
        const float t8 = t4 * t4;
        const float vf06 = (kC7 * t) * t2;
        const float vf04a = kC3 * t;
        const float vf05 = kC5 * t;
        const float vf04b = kC9 * t;
        float acc = vf04a * t2;
        acc += vf06 * t4;
        acc += vf05 * t4;
        acc += kC1 * t;
        return acc + vf04b * t8;
    }

    void tickCameraShake(float &outX,
                         float &outY,
                         float &curAmp,
                         float &targetAmp,
                         float phases[4],
                         const float freqSteps[4],
                         float baseAmp,
                         float maxAmp,
                         float dt)
    {
        // Exact 0x126908..0x126A18.
        constexpr float kLerpRate = 0.300000012f; // 0x3E99999A
        constexpr float kDecayRate = 0.150000006f; // 0x3E19999A

        curAmp = curAmp + (targetAmp - curAmp) * kLerpRate;
        float effAmp = baseAmp + curAmp;
        targetAmp = targetAmp * (1.0f - dt * kDecayRate);
        if (maxAmp < effAmp)
            effAmp = maxAmp;

        const float s0 = vu0SinExact(phases[0]);
        const float s2 = vu0SinExact(phases[2]);
        outY = s2 * effAmp;
        outX = (s0 + s2) * effAmp;

        for (uint32_t i = 0u; i < 4u; ++i)
        {
            phases[i] += freqSteps[i] * dt;
        }
    }

    float computeBoostFovTargetRad(float fwdSpeed,
                                   float boostValue,
                                   float minFovDeg,
                                   float maxFovDeg,
                                   float degToRad)
    {
        float speedFactor = 0.0f;
        if (50.0f <= fwdSpeed)
            speedFactor = 1.0f;
        else if (fwdSpeed <= 10.0f)
            speedFactor = 0.0f;
        else
            speedFactor = (fwdSpeed - 10.0f) / 40.0f;

        constexpr float kInv3 = 0.333333343f; // 0x3EAAAAAB
        float boostTerm = (boostValue * speedFactor) * kInv3;
        if (1.0f < boostTerm)
            boostTerm = 1.0f;
        else if (boostTerm < -1.0f)
            boostTerm = -1.0f;

        constexpr float kVelScale = 0.0199999996f; // 0x3CA3D70A
        float velTerm = fwdSpeed * kVelScale;
        if (1.0f < velTerm)
            velTerm = 1.0f;
        else if (velTerm < -1.0f)
            velTerm = -1.0f;

        constexpr float kVelWeight = 0.649999976f;   // 0x3F266666
        constexpr float kBoostWeight = 0.349999994f; // 0x3EB33333
        const float blend = velTerm * kVelWeight + boostTerm * kBoostWeight;
        const float fovDeg = minFovDeg + (maxFovDeg - minFovDeg) * blend;
        return fovDeg * degToRad;
    }

    float stepSmoothedFovRad(float curFovRad, float targetFovRad, float fwdSpeed)
    {
        constexpr float kSlowRate = 0.0299999993f; // 0x3CF5C28F
        constexpr float kFastRate = 0.100000001f;  // 0x3DCCCCCD
        const float delta = targetFovRad - curFovRad;
        float rate = kSlowRate;
        if (!(curFovRad < targetFovRad) && (fwdSpeed < 20.0f))
        {
            rate = kFastRate;
        }
        return curFovRad + delta * rate;
    }

    void applyCameraCollisionPull(const float targetPos[3],
                                  float camPos[3],
                                  const float rayEnd[3],
                                  const float hitPos[3],
                                  float maxPull,
                                  float outLookDir[3])
    {
        float pdx = rayEnd[0] - hitPos[0];
        float pdy = rayEnd[1] - hitPos[1];
        float pdz = rayEnd[2] - hitPos[2];
        float pullLen = std::sqrt(pdx * pdx + pdy * pdy + pdz * pdz);
        normalize3(pdx, pdy, pdz);
        if (maxPull < pullLen)
            pullLen = maxPull;

        const float negPull = -pullLen;
        camPos[0] += pdx * negPull;
        camPos[1] += pdy * negPull;
        camPos[2] += pdz * negPull;

        float ldx = targetPos[0] - camPos[0];
        float ldy = targetPos[1] - camPos[1];
        float ldz = targetPos[2] - camPos[2];
        normalize3(ldx, ldy, ldz);
        outLookDir[0] = ldx;
        outLookDir[1] = ldy;
        outLookDir[2] = ldz;
    }

    void orthonormalizeHorizontalBasis(float cols[3][4])
    {
        // Exact 1:1 reproduction of sub_0011D540.
        float c0[3] = {cols[0][0], cols[0][1], cols[0][2]};
        const float c1[3] = {0.0f, 1.0f, 0.0f};
        float c2[3] = {cols[2][0], cols[2][1], cols[2][2]};

        const float c0HorizLen = std::sqrt(c0[0] * c0[0] + c0[2] * c0[2]);
        c0[1] = 0.0f;
        if (0.0f < c0HorizLen)
        {
            normalize3(c0[0], c0[1], c0[2]);
            const float c2HorizLen = std::sqrt(c2[0] * c2[0] + c2[2] * c2[2]);
            c2[1] = 0.0f;
            if (0.0f < c2HorizLen)
            {
                normalize3(c2[0], c2[1], c2[2]);
            }
            else
            {
                // c2 = c0 x (0, 1, 0) = (-c0.z, 0, c0.x)
                c2[0] = -c0[2];
                c2[1] = 0.0f;
                c2[2] = c0[0];
            }
        }
        else
        {
            c2[1] = 0.0f;
            normalize3(c2[0], c2[1], c2[2]);
            // c0 = (0, 1, 0) x c2 = (c2.z, 0, -c2.x)
            c0[0] = c2[2];
            c0[1] = 0.0f;
            c0[2] = -c2[0];
        }

        cols[0][0] = c0[0];
        cols[0][1] = c0[1];
        cols[0][2] = c0[2];
        cols[0][3] = 0.0f;

        cols[1][0] = c1[0];
        cols[1][1] = c1[1];
        cols[1][2] = c1[2];
        cols[1][3] = 0.0f;

        cols[2][0] = c2[0];
        cols[2][1] = c2[1];
        cols[2][2] = c2[2];
        cols[2][3] = 0.0f;
    }

    float computeExpSmoothingFactor(float baseRateAt30Hz, float dtSec)
    {
        const float r = std::clamp(baseRateAt30Hz, 0.0f, 0.9999f);
        const float dt = std::clamp(dtSec, 0.0005f, 0.1f);
        return 1.0f - std::pow(1.0f - r, dt * 30.0f);
    }

    void tickCameraShakeSmooth(float &outX,
                               float &outY,
                               float &curAmp,
                               float &targetAmp,
                               float phases[4],
                               const float freqSteps[4],
                               float baseAmp,
                               float maxAmp,
                               float dtSec,
                               float shakeScale)
    {
        constexpr float kLerpRate30 = 0.300000012f;
        constexpr float kDecayRate30 = 0.150000006f;
        const float dt = std::clamp(dtSec, 0.0005f, 0.1f);
        const float lerpAlpha = computeExpSmoothingFactor(kLerpRate30, dt);

        curAmp = curAmp + (targetAmp - curAmp) * lerpAlpha;
        float effAmp = baseAmp + curAmp;
        targetAmp = targetAmp * std::pow(1.0f - kDecayRate30, dt * 30.0f);
        if (maxAmp < effAmp)
            effAmp = maxAmp;
        effAmp *= std::clamp(shakeScale, 0.0f, 2.0f);

        const float s0 = vu0SinExact(phases[0]);
        const float s2 = vu0SinExact(phases[2]);
        outY = s2 * effAmp;
        outX = (s0 + s2) * effAmp;

        // freqSteps are calibrated for 30 Hz frames; scale by dt * 30.
        const float stepScale = dt * 30.0f;
        for (uint32_t i = 0u; i < 4u; ++i)
        {
            phases[i] += freqSteps[i] * stepScale;
        }
    }

    float stepSmoothedFovRadSmooth(float curFovRad, float targetFovRad, float fwdSpeed, float dtSec)
    {
        constexpr float kSlowRate30 = 0.0299999993f;
        constexpr float kReturnRate30 = 0.048f;
        constexpr float kMaxFovSlewRadPerSec = 0.45f;
        const float dt = std::clamp(dtSec, 0.0005f, 0.1f);
        const float delta = targetFovRad - curFovRad;
        float baseRate = kSlowRate30;
        if (curFovRad >= targetFovRad)
        {
            // Smoothly blend return rate across speed instead of snapping 3.3x faster below 20 m/s.
            const float lowSpeedT = std::clamp((25.0f - fwdSpeed) / 20.0f, 0.0f, 1.0f);
            const float smoothT = lowSpeedT * lowSpeedT * (3.0f - 2.0f * lowSpeedT);
            baseRate = kSlowRate30 + (kReturnRate30 - kSlowRate30) * smoothT;
        }
        float step = delta * computeExpSmoothingFactor(baseRate, dt);
        const float maxStep = kMaxFovSlewRadPerSec * dt;
        step = std::clamp(step, -maxStep, maxStep);
        return curFovRad + step;
    }

    float computeSmoothCloseClearancePush(float distMeters)
    {
        if (distMeters >= 3.0f)
            return 0.0f;
        if (distMeters >= 2.2f)
        {
            const float t = (3.0f - distMeters) / 0.8f;
            return 0.35f * t * t;
        }
        return 0.35f + (2.2f - distMeters);
    }

    float computeSmoothCloseClearancePushForMinDist(float distMeters, float minDistMeters)
    {
        const float floorDist = std::clamp(minDistMeters, 2.5f, 5.5f);
        const float rampStart = floorDist + 0.65f;
        const float hardStart = floorDist - 0.35f;
        if (distMeters >= rampStart)
            return 0.0f;
        if (distMeters >= hardStart)
        {
            const float t = (rampStart - distMeters) / (rampStart - hardStart);
            return 0.35f * t * t;
        }
        return 0.35f + (hardStart - distMeters);
    }

    float stepSmoothCollisionPull(float prevPullLen, float targetPullLen, float maxPullLen, float dtSec)
    {
        const float dt = std::clamp(dtSec, 0.0005f, 0.1f);
        const float clampedMax = std::max(0.0f, maxPullLen);
        const float clampedTarget = std::clamp(targetPullLen, 0.0f, clampedMax);
        const float clampedPrev = std::clamp(prevPullLen, 0.0f, clampedMax);
        if (clampedTarget >= clampedPrev)
            return clampedTarget;

        const float expNext = clampedTarget + (clampedPrev - clampedTarget) * std::exp(-dt * 2.6f);
        const float slewNext = clampedPrev - 3.2f * dt;
        const float next = std::max(clampedTarget, std::max(expNext, slewNext));
        return (next < 1e-3f && clampedTarget <= 0.0f) ? 0.0f : next;
    }

    float stepSmoothChaseDistRecovery(float prevDist, float targetDist, float dtSec)
    {
        const float dt = std::clamp(dtSec, 0.0005f, 0.1f);
        if (targetDist <= prevDist)
            return targetDist;

        const float expNext = targetDist - (targetDist - prevDist) * std::exp(-dt * 3.0f);
        const float slewNext = prevDist + 4.0f * dt;
        return std::min(targetDist, std::min(expNext, slewNext));
    }

    float smoothExternalFovTransition(float prevFovRad, float requestedFovRad, float dtSec)
    {
        constexpr float kExternalRate30 = 0.045f;
        constexpr float kMaxFovSlewRadPerSec = 0.45f;
        const float dt = std::clamp(dtSec, 0.0005f, 0.1f);
        float step = (requestedFovRad - prevFovRad) * computeExpSmoothingFactor(kExternalRate30, dt);
        const float maxStep = kMaxFovSlewRadPerSec * dt;
        step = std::clamp(step, -maxStep, maxStep);
        return prevFovRad + step;
    }

    void stepSmoothOrbitState(float &yawRad,
                              float &yawVel,
                              float &pitchRad,
                              float &pitchVel,
                              float &idleSec,
                              float normRx,
                              float normRy,
                              float fwdSpeed,
                              float dtSec)
    {
        const float dt = std::clamp(dtSec, 0.0005f, 0.1f);
        constexpr float kDeadzone = 0.14f;
        constexpr float kMaxYawSpeed = 2.6f;   // rad/s
        constexpr float kMaxPitchSpeed = 1.6f; // rad/s
        constexpr float kVelResp = 14.0f;
        constexpr float kAutoCenterDelay = 1.25f;
        constexpr float kReturnSpeed = 4.5f;

        auto shapeAxis = [](float raw) noexcept -> float
        {
            const float a = std::fabs(raw);
            if (a <= kDeadzone)
                return 0.0f;
            const float scaled = std::min(1.0f, (a - kDeadzone) / (1.0f - kDeadzone));
            const float curved = scaled * scaled;
            return (raw < 0.0f) ? -curved : curved;
        };

        const float sx = shapeAxis(normRx);
        const float sy = shapeAxis(normRy);
        const float velBlend = 1.0f - std::exp(-kVelResp * dt);

        if (sx != 0.0f || sy != 0.0f)
        {
            idleSec = 0.0f;
            const float targetYawVel = sx * kMaxYawSpeed;
            const float targetPitchVel = sy * kMaxPitchSpeed;
            yawVel += (targetYawVel - yawVel) * velBlend;
            pitchVel += (targetPitchVel - pitchVel) * velBlend;
            yawRad += yawVel * dt;
            pitchRad = std::clamp(pitchRad + pitchVel * dt, -0.18f, 0.48f);

            // Wrap yaw cleanly to [-pi, pi]
            constexpr float kPi = 3.14159265358979323846f;
            constexpr float kTwoPi = 2.0f * kPi;
            if (yawRad > kPi)
                yawRad -= kTwoPi;
            else if (yawRad < -kPi)
                yawRad += kTwoPi;
        }
        else
        {
            yawVel += (0.0f - yawVel) * velBlend;
            pitchVel += (0.0f - pitchVel) * velBlend;
            yawRad += yawVel * dt;
            pitchRad = std::clamp(pitchRad + pitchVel * dt, -0.18f, 0.48f);

            idleSec += dt;
            if (idleSec >= kAutoCenterDelay && std::fabs(fwdSpeed) > 3.0f)
            {
                const float decay = std::exp(-kReturnSpeed * dt);
                yawRad *= decay;
                pitchRad *= decay;
                if (std::fabs(yawRad) < 1e-4f)
                    yawRad = 0.0f;
                if (std::fabs(pitchRad) < 1e-4f)
                    pitchRad = 0.0f;
            }
        }
    }

    void stepMouseOrbitState(float &yawRad,
                             float &yawVel,
                             float &pitchRad,
                             float &pitchVel,
                             float &idleSec,
                             float mouseDx,
                             float sensRadPerPx,
                             float dtSec)
    {
        const float dt = std::clamp(dtSec, 0.0005f, 0.1f);
        const float dYaw = std::clamp(mouseDx * sensRadPerPx, -0.5f, 0.5f);
        yawRad += dYaw;

        constexpr float kPi = 3.14159265358979323846f;
        constexpr float kTwoPi = 2.0f * kPi;
        if (yawRad > kPi)
            yawRad -= kTwoPi;
        else if (yawRad < -kPi)
            yawRad += kTwoPi;

        const float damp = std::exp(-14.0f * dt);
        yawVel *= damp;
        pitchVel *= damp;
        pitchRad = std::clamp(pitchRad, -0.18f, 0.48f);
        idleSec = 0.0f;
    }

    void installHooks(PS2Runtime &runtime)
    {
        if (!isEnabled())
            return;

        auto hook = [&](uint32_t addr, PS2Runtime::RecompiledFunction &orig, PS2Runtime::RecompiledFunction fn) {
            orig = runtime.lookupFunction(addr);
            if (orig)
                runtime.replaceFunction(addr, fn);
        };

        hook(0x2533D8u, g_orig2533D8, hook2533D8);
        hook(0x2533F8u, g_orig2533F8, hook2533F8);
        hook(0x253420u, g_orig253420, hook253420);
        hook(0x22F490u, g_orig22F490, hook22F490);
        hook(0x22F4E8u, g_orig22F4E8, hook22F4E8);
        hook(0x22F538u, g_orig22F538, hook22F538);
        hook(0x22F588u, g_orig22F588, hook22F588);
        hook(0x22F598u, g_orig22F598, hook22F598);
        hook(0x121E58u, g_orig121E58, hook121E58);
        hook(0x121D58u, g_orig121D58, hook121D58);
        hook(0x121748u, g_orig121748, hook121748);
        hook(0x120078u, g_orig120078, hook120078);
        hook(0x11F868u, g_orig11F868, hook11F868);
        hook(0x11F8D0u, g_orig11F8D0, hook11F8D0);
        hook(0x11F950u, g_orig11F950, hook11F950);
        hook(0x11FA20u, g_orig11FA20, hook11FA20);
        hook(0x1214B0u, g_orig1214B0, hook1214B0);
        hook(0x120120u, g_orig120120, hook120120);
        hook(0x126880u, g_orig126880, hook126880);
        hook(0x126908u, g_orig126908, hook126908);
        hook(0x126A28u, g_orig126A28, hook126A28);
        hook(0x11D540u, g_orig11D540, hook11D540);
        hook(0x11BF88u, g_orig11BF88, hook11BF88);
        hook(0x1436A0u, g_orig1436A0, hook1436A0);
    }
} // namespace msae::decomp::cameractrl
