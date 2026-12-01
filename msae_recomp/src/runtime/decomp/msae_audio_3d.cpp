#include "msae_audio_3d.h"
#include "msae_decomp_common.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstring>

namespace msae::decomp::audio3d
{
    namespace
    {
        PS2Runtime::RecompiledFunction g_orig242730 = nullptr;

        constexpr float kSpeedOfSound = 343.3f;      // 0x43ABA666
        constexpr float kDistScaleFlagMul = 0.3f;    // 0x3E99999A
        constexpr float kMinAudibleGain = 0.01f;     // 0x3C23D70A
        constexpr float kDopplerTeleportLimit = 300.0f; // 0x43960000

        float clampSym(float v, float limit)
        {
            if (v > limit)
                return limit;
            if (v < -limit)
                return -limit;
            return v;
        }

        // Exact VU0 SinCos microprogram (0x2BD1F0, vcallms 0x0000):
        // Given angle a, computes outX = sin(a), outY = cos(a) using the exact
        // Sony sceVu0SinCos range reduction and degree-9 odd polynomial.
        void vu0SinCos(float angle, float &outSin, float &outCos)
        {
            constexpr float kPiOver2 = 1.57079637f;       // 0x3FC90FDB
            constexpr float kNegInv2Pi = -0.159154937f;   // 0xBE22F983
            constexpr float kMagicRound = 12582912.0f;    // 0x4B400000
            constexpr float kC7 = -76.5749588f;           // 0xC2992661 (vf06 * t^2 * t^4)
            constexpr float kC3 = -41.3416748f;           // 0xC2255DE0 (vf04 * t^2)
            constexpr float kC5 = 81.6022263f;            // 0x42A33457 (vf05 * t^4)
            constexpr float kC9 = 39.7106590f;            // 0x421ED7B7 (vf04 * t^8)
            constexpr float kC1 = 6.28318501f;            // 0x40C90FDA (vf01 * I)

            auto evalSinWave = [&](float x) -> float
            {
                const float ax = std::fabs(x);
                const float scaled = ax * kNegInv2Pi;
                const float rounded = (scaled - kMagicRound) + kMagicRound;
                const float frac = (rounded - ax * kNegInv2Pi) - 0.5f;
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
            };

            outSin = evalSinWave(angle - kPiOver2);
            outCos = evalSinWave(angle);
        }

        void run242730Body(uint8_t *rdram, uint32_t pairAddr)
        {
            const uint32_t emitterIdx = readU32(rdram, pairAddr + 0x00u);
            const uint32_t listenerIdx = readU32(rdram, pairAddr + 0x04u);
            const uint32_t listenerAddr = readU32(rdram, 0x330658u) + listenerIdx * 0x60u;
            const uint32_t emitterAddr = readU32(rdram, 0x330668u) + emitterIdx * 0x70u;

            Listener3D listener{};
            listener.rightVec[0] = readF32(rdram, listenerAddr + 0x00u);
            listener.rightVec[1] = readF32(rdram, listenerAddr + 0x04u);
            listener.rightVec[2] = readF32(rdram, listenerAddr + 0x08u);
            listener.pos[0] = readF32(rdram, listenerAddr + 0x30u);
            listener.pos[1] = readF32(rdram, listenerAddr + 0x34u);
            listener.pos[2] = readF32(rdram, listenerAddr + 0x38u);
            listener.vel[0] = readF32(rdram, listenerAddr + 0x40u);
            listener.vel[1] = readF32(rdram, listenerAddr + 0x44u);
            listener.vel[2] = readF32(rdram, listenerAddr + 0x48u);
            listener.masterGain = readF32(rdram, listenerAddr + 0x50u);

            Emitter3D emitter{};
            emitter.pos[0] = readF32(rdram, emitterAddr + 0x00u);
            emitter.pos[1] = readF32(rdram, emitterAddr + 0x04u);
            emitter.pos[2] = readF32(rdram, emitterAddr + 0x08u);
            emitter.vel[0] = readF32(rdram, emitterAddr + 0x10u);
            emitter.vel[1] = readF32(rdram, emitterAddr + 0x14u);
            emitter.vel[2] = readF32(rdram, emitterAddr + 0x18u);
            emitter.dir[0] = readF32(rdram, emitterAddr + 0x20u);
            emitter.dir[1] = readF32(rdram, emitterAddr + 0x24u);
            emitter.dir[2] = readF32(rdram, emitterAddr + 0x28u);
            emitter.baseGain = readF32(rdram, emitterAddr + 0x30u);
            emitter.maxDist = readF32(rdram, emitterAddr + 0x34u);
            emitter.rolloffExp = readF32(rdram, emitterAddr + 0x38u);
            emitter.refDist = readF32(rdram, emitterAddr + 0x3Cu);
            emitter.fadeStartDist = readF32(rdram, emitterAddr + 0x40u);
            emitter.cutoffDist = readF32(rdram, emitterAddr + 0x44u);
            emitter.minGain = readF32(rdram, emitterAddr + 0x48u);
            emitter.maxGain = readF32(rdram, emitterAddr + 0x4Cu);
            emitter.outerConeGain = readF32(rdram, emitterAddr + 0x50u);
            emitter.innerConeAngle = readF32(rdram, emitterAddr + 0x54u);
            emitter.outerConeAngle = readF32(rdram, emitterAddr + 0x58u);
            emitter.dopplerFactor = readF32(rdram, emitterAddr + 0x5Cu);
            emitter.scaleDistFlag = readU32(rdram, emitterAddr + 0x64u);

            SolverOut3D out{};
            out.leftGain = readF32(rdram, pairAddr + 0x0Cu);
            out.rightGain = readF32(rdram, pairAddr + 0x10u);
            out.dopplerCur = readF32(rdram, pairAddr + 0x14u);
            out.clampedDist = readF32(rdram, pairAddr + 0x18u);
            out.dopplerPrev = readF32(rdram, pairAddr + 0x1Cu);
            out.dopplerRaw = readF32(rdram, pairAddr + 0x20u);

            solve3dEmitter(listener, emitter, out);

            writeF32(rdram, pairAddr + 0x0Cu, out.leftGain);
            writeF32(rdram, pairAddr + 0x10u, out.rightGain);
            writeF32(rdram, pairAddr + 0x14u, out.dopplerCur);
            writeF32(rdram, pairAddr + 0x18u, out.clampedDist);
            writeF32(rdram, pairAddr + 0x1Cu, out.dopplerPrev);
            writeF32(rdram, pairAddr + 0x20u, out.dopplerRaw);
        }

        // 0x242730: 3D positional audio emitter solver (distance, cone, VU0 equal-power pan, Doppler).
        void hook242730(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
        {
            const uint32_t pairAddr = getRegU32(ctx, 4);

            if (diffVerifyEnabled() && g_orig242730)
            {
                globalDiffStats().checks.fetch_add(1u, std::memory_order_relaxed);
                std::array<float, 6> pre{};
                std::memcpy(pre.data(), rdram + ((pairAddr + 0x0Cu) & kRdramMask), sizeof(pre));

                R5900Context origCtx = *ctx;
                callGuestFunction(g_orig242730, 0x242730u, rdram, &origCtx, runtime);
                std::array<float, 6> guestOut{};
                std::memcpy(guestOut.data(), rdram + ((pairAddr + 0x0Cu) & kRdramMask), sizeof(guestOut));

                std::memcpy(rdram + ((pairAddr + 0x0Cu) & kRdramMask), pre.data(), sizeof(pre));
                run242730Body(rdram, pairAddr);
                std::array<float, 6> decompOut{};
                std::memcpy(decompOut.data(), rdram + ((pairAddr + 0x0Cu) & kRdramMask), sizeof(decompOut));

                for (size_t i = 0u; i < 6u; ++i)
                {
                    // Allow small trig ULP tolerance between host powf/acosf and guest libm.
                    if (!floatBitsNear(guestOut[i], decompOut[i], 32u) &&
                        std::fabs(guestOut[i] - decompOut[i]) > 1e-4f)
                    {
                        logDiffMismatch("audio3d_242730", 0x242730u, "out",
                                        f32ToBits(guestOut[i]), f32ToBits(decompOut[i]));
                        break;
                    }
                }
                finishHookReturn(ctx);
                return;
            }

            run242730Body(rdram, pairAddr);
            finishHookReturn(ctx);
        }
    } // namespace

    bool isEnabled()
    {
        static const bool enabled = moduleToggleEnabled("MSAE_DECOMP_AUDIO3D");
        return enabled;
    }

    void solve3dEmitter(const Listener3D &listener,
                        const Emitter3D &emitter,
                        SolverOut3D &inOut)
    {
        const float dx = emitter.pos[0] - listener.pos[0];
        const float dy = emitter.pos[1] - listener.pos[1];
        const float dz = emitter.pos[2] - listener.pos[2];
        const float distRaw = std::sqrt(dx * dx + dy * dy + dz * dz);

        if (distRaw == 0.0f)
        {
            inOut.leftGain = 1.0f;
            inOut.rightGain = 1.0f;
            inOut.dopplerCur = 1.0f;
            return;
        }

        const float invDist = 1.0f / distRaw;
        const float dirUnit[3] = {dx * invDist, dy * invDist, dz * invDist};

        float dist = (emitter.scaleDistFlag != 0u) ? (distRaw * kDistScaleFlagMul) : distRaw;
        if (!(emitter.refDist < dist))
            dist = emitter.refDist;

        inOut.clampedDist = (dist < emitter.maxDist) ? dist : emitter.maxDist;

        float gain = 1.0f;
        if (emitter.cutoffDist < dist)
        {
            if (emitter.minGain == 0.0f)
            {
                inOut.leftGain = 0.0f;
                inOut.rightGain = 0.0f;
                inOut.dopplerCur = 1.0f;
                return;
            }
            gain = emitter.minGain;
        }
        else
        {
            if (emitter.fadeStartDist < dist)
            {
                gain -= (dist - emitter.fadeStartDist) / (emitter.cutoffDist - emitter.fadeStartDist);
            }
            const float atten = std::pow(dist / emitter.refDist, -emitter.rolloffExp);
            gain = gain * atten * emitter.baseGain;
        }

        // 2D XZ azimuth between (emitter - listener) and listener.rightVec
        float toEmX = emitter.pos[0] - listener.pos[0];
        float toEmZ = emitter.pos[2] - listener.pos[2];
        const float toEmLen = std::sqrt(toEmX * toEmX + toEmZ * toEmZ);
        if (toEmLen > 0.0f)
        {
            toEmX /= toEmLen;
            toEmZ /= toEmLen;
        }

        float rX = listener.rightVec[0];
        float rZ = listener.rightVec[2];
        const float rLen = std::sqrt(rX * rX + rZ * rZ);
        if (rLen > 0.0f)
        {
            rX /= rLen;
            rZ /= rLen;
        }

        const float dotAz = clampSym(toEmX * rX + toEmZ * rZ, 1.0f);
        const float halfAzimuth = std::acos(dotAz) * 0.5f;

        // Directional cone attenuation
        if (emitter.innerConeAngle != emitter.outerConeAngle)
        {
            const float dotCone = emitter.dir[0] * dirUnit[0] +
                                  emitter.dir[1] * dirUnit[1] +
                                  emitter.dir[2] * dirUnit[2];
            const float coneAngle = std::acos(clampSym(-dotCone, 1.0f));
            if (emitter.outerConeAngle < coneAngle)
            {
                gain *= emitter.outerConeGain;
            }
            else if (emitter.innerConeAngle < coneAngle)
            {
                const float t = (coneAngle - emitter.innerConeAngle) /
                                (emitter.outerConeAngle - emitter.innerConeAngle);
                const float coneGain = emitter.outerConeGain * t + (1.0f - t);
                gain *= coneGain;
            }
        }

        // Clamp gain to [minGain, maxGain], multiply by listener masterGain, apply 0.01 threshold.
        float clampedGain = gain;
        if (emitter.maxGain < gain)
            clampedGain = emitter.maxGain;
        else if (gain < emitter.minGain)
            clampedGain = emitter.minGain;

        gain = clampedGain * listener.masterGain;
        if (gain <= kMinAudibleGain)
            gain = 0.0f;

        if (0.0f < gain)
        {
            float sinA = 0.0f, cosA = 1.0f;
            vu0SinCos(halfAzimuth, sinA, cosA);
            inOut.leftGain = gain * sinA;
            inOut.rightGain = gain * cosA;
        }
        else
        {
            inOut.leftGain = 0.0f;
            inOut.rightGain = 0.0f;
        }

        // Doppler shift with +-300 m/s teleport guard and 2-frame average smoother
        float vListener = dirUnit[0] * listener.vel[0] +
                          dirUnit[1] * listener.vel[1] +
                          dirUnit[2] * listener.vel[2];
        float vEmitter = dirUnit[0] * emitter.vel[0] +
                         dirUnit[1] * emitter.vel[1] +
                         dirUnit[2] * emitter.vel[2];

        const bool validDoppler = !(kDopplerTeleportLimit < vListener || vListener < -kDopplerTeleportLimit);
        const float maxVel = kSpeedOfSound / emitter.dopplerFactor;
        if (!(vListener < maxVel))
            vListener = maxVel;
        if (!(vEmitter < maxVel))
            vEmitter = maxVel;

        if (validDoppler)
        {
            inOut.dopplerPrev = inOut.dopplerCur;
            inOut.dopplerCur = inOut.dopplerRaw;
            inOut.dopplerRaw = (kSpeedOfSound - emitter.dopplerFactor * vListener) /
                               (kSpeedOfSound - emitter.dopplerFactor * vEmitter);
        }
        inOut.dopplerCur = (inOut.dopplerPrev + inOut.dopplerRaw) * 0.5f;
    }

    void installHooks(PS2Runtime &runtime)
    {
        if (!isEnabled())
            return;

        g_orig242730 = runtime.lookupFunction(0x242730u);
        if (g_orig242730)
            runtime.replaceFunction(0x242730u, hook242730);
    }
} // namespace msae::decomp::audio3d
