#include "msae_postfx.h"
#include "msae_decomp_common.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstring>
#include <emmintrin.h>

namespace msae::decomp::postfx
{
    namespace
    {
        PS2Runtime::RecompiledFunction g_orig21AF80 = nullptr;
        PS2Runtime::RecompiledFunction g_orig217F28 = nullptr;
        PS2Runtime::RecompiledFunction g_orig2172F8 = nullptr;
        PS2Runtime::RecompiledFunction g_orig217728 = nullptr;
        PS2Runtime::RecompiledFunction g_orig218F00 = nullptr;
        PS2Runtime::RecompiledFunction g_orig232718 = nullptr;

        constexpr float kLumR = 0.30f; // 0x3E99999A
        constexpr float kLumG = 0.59f; // 0x3F170A3D
        constexpr float kLumB = 0.11f; // 0x3DE147AE

        // 0x21AF80: Sun occlusion 16x16 Z-readback & smoothed visibility tracker.
        void hook21AF80(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
        {
            const uint32_t zBufAddr = readU32(rdram, 0x32B988u);
            const uint32_t vpInit = readU32(rdram, 0x32B98Cu);

            if (zBufAddr != 0u && readU32(rdram, 0x32B980u + (vpInit << 2)) != 0u)
            {
                const float sunX = readF32(rdram, 0x32B970u + (vpInit << 2)) - 8.0f;
                const float sunY = readF32(rdram, 0x32B978u + (vpInit << 2)) - 8.0f;
                int32_t x0 = static_cast<int32_t>(sunX);
                int32_t y0 = static_cast<int32_t>(sunY);
                int32_t skipX = 0;
                int32_t skipY = 0;
                if (x0 < 0)
                {
                    skipX = -x0;
                    x0 = 0;
                }
                if (y0 < 0)
                {
                    skipY = -y0;
                    y0 = 0;
                }

                {
                    R5900Context sub = *ctx;
                    setRegU32(&sub, 4, readU32(rdram, 0x32C1E4u));
                    setRegU32(&sub, 5, static_cast<uint32_t>(x0));
                    setRegU32(&sub, 6, static_cast<uint32_t>(y0));
                    setRegU32(&sub, 7, 16u);
                    setRegU32(&sub, 8, 16u);
                    setRegU32(&sub, 9, zBufAddr);
                    callGuestAddress(0x2856D0u, rdram, &sub, runtime);
                }

                const uint32_t vp = readU32(rdram, 0x32B98Cu);
                const int32_t width = 16 - skipX;
                const int32_t height = 16 - skipY;
                writeU32(rdram, 0x32B998u + (vp << 2), 0u);

                if (width > 0 && height > 0)
                {
                    const uint32_t buf = readU32(rdram, 0x32B988u);
                    const uint32_t curVp = readU32(rdram, 0x32B98Cu);
                    uint32_t zeroCount = 0u;
                    if (width == 16 && height == 16)
                    {
                        const __m128i z = _mm_setzero_si128();
                        for (int32_t y = 0; y < 16; ++y)
                        {
                            const uint8_t *rowPtr = rdram + ((buf + static_cast<uint32_t>(y) * 0x20u) & kRdramMask);
                            const __m128i lo = _mm_loadu_si128(reinterpret_cast<const __m128i *>(rowPtr));
                            const __m128i hi = _mm_loadu_si128(reinterpret_cast<const __m128i *>(rowPtr + 16));
                            const uint32_t m0 = static_cast<uint32_t>(_mm_movemask_epi8(_mm_cmpeq_epi16(lo, z))) & 0x5555u;
                            const uint32_t m1 = static_cast<uint32_t>(_mm_movemask_epi8(_mm_cmpeq_epi16(hi, z))) & 0x5555u;
                            uint32_t m = m0 | (m1 << 16u);
                            while (m != 0u)
                            {
                                ++zeroCount;
                                m &= (m - 1u);
                            }
                        }
                    }
                    else
                    {
                        for (int32_t x = 0; x < width; ++x)
                        {
                            uint32_t colOff = static_cast<uint32_t>(x) << 1;
                            for (int32_t y = 0; y < height; ++y)
                            {
                                if (readU16(rdram, buf + colOff) == 0u)
                                    ++zeroCount;
                                colOff += 0x20u;
                            }
                        }
                    }
                    writeU32(rdram, 0x32B998u + (curVp << 2), zeroCount);
                }
            }
            else
            {
                const uint32_t vp = readU32(rdram, 0x32B98Cu);
                writeU32(rdram, 0x32B998u + (vp << 2), 0u);
            }

            const uint32_t vp = readU32(rdram, 0x32B98Cu);
            const uint32_t cooldownAddr = 0x32B9A0u + (vp << 2);
            const int32_t cooldown = readS32(rdram, cooldownAddr);
            if (cooldown != 0)
            {
                writeS32(rdram, cooldownAddr, cooldown - 1);
            }
            else
            {
                const uint32_t smoothAddr = 0x32B990u + (vp << 2);
                const int32_t curSmooth = readS32(rdram, smoothAddr);
                const int32_t rawVis = readS32(rdram, 0x32B998u + (vp << 2));
                const int32_t scaledVis = scaleSunBloomVisibility(rawVis, configuredBloomScale());
                const int32_t nextSmooth = smoothSunOcclusionCount(curSmooth, scaledVis);
                if (nextSmooth != curSmooth)
                {
                    writeS32(rdram, smoothAddr, nextSmooth);
                }
            }

            if (readU32(rdram, 0x32D364u) != 0u)
            {
                const int32_t curVp = readS32(rdram, 0x32B98Cu);
                writeS32(rdram, 0x32B98Cu, (curVp + 1) % 2);
            }

            finishHookReturn(ctx);
        }

        // 0x217F28: Auto-exposure framebuffer readback DMA trigger.
        void hook217F28(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
        {
            const uint32_t obj = getRegU32(ctx, 4);
            const uint32_t readbackBuf = readU32(rdram, obj + 0x98u);
            if (readbackBuf == 0u)
            {
                finishHookReturn(ctx);
                return;
            }

            const uint32_t dispObj = readU32(rdram, 0x32C1E4u);
            const bool split = readU32(rdram, 0x32D364u) != 0u;

            R5900Context sub = *ctx;
            setRegU32(&sub, 4, dispObj);
            setRegU32(&sub, 5, 0u);
            if (split)
            {
                const uint32_t vp = readU32(rdram, obj + 0x9Cu);
                setRegU32(&sub, 6, (vp != 0u) ? 0x40u : 0u);
                setRegU32(&sub, 7, 0x100u);
                setRegU32(&sub, 8, 0x40u);
            }
            else
            {
                setRegU32(&sub, 6, 0u);
                setRegU32(&sub, 7, 0x100u);
                setRegU32(&sub, 8, 0x80u);
            }
            setRegU32(&sub, 9, readbackBuf);
            setRegU32(&sub, 10, 0x100u);
            setRegU32(&sub, 11, 2u);
            callGuestAddress(0x2857D0u, rdram, &sub, runtime);

            finishHookReturn(ctx);
        }

        void run2172F8Body(uint8_t *rdram, uint32_t obj)
        {
            if (readU32(rdram, obj + 0xA0u) == 0u)
                return;

            const bool split = readU32(rdram, 0x32D364u) != 0u;
            const uint32_t pixelAddr = readU32(rdram, obj + 0x98u);
            const auto *pixels = reinterpret_cast<const uint16_t *>(rdram + (pixelAddr & kRdramMask));

            float ringBuf[2][6];
            int32_t ringCount[2];
            int32_t ringCursor[2];
            float targetExp[2];
            float smoothedExp[2];

            std::memcpy(ringBuf, rdram + ((obj + 0x58u) & kRdramMask), sizeof(ringBuf));
            std::memcpy(ringCount, rdram + ((obj + 0x88u) & kRdramMask), sizeof(ringCount));
            std::memcpy(ringCursor, rdram + ((obj + 0x90u) & kRdramMask), sizeof(ringCursor));
            std::memcpy(targetExp, rdram + ((obj + 0x48u) & kRdramMask), sizeof(targetExp));
            std::memcpy(smoothedExp, rdram + ((obj + 0x50u) & kRdramMask), sizeof(smoothedExp));
            int32_t activeVp = readS32(rdram, obj + 0x9Cu);

            const float minExp = readF32(rdram, obj + 0xACu);
            const float lumBias = readF32(rdram, obj + 0xB0u);
            const float lumScale = readF32(rdram, obj + 0xB4u);
            const float quadCoeff = readF32(rdram, obj + 0xB8u);

            updateAutoExposureState(pixels, split, ringBuf, ringCount, ringCursor, activeVp,
                                    targetExp, smoothedExp, minExp, lumBias, lumScale, quadCoeff);

            std::memcpy(rdram + ((obj + 0x58u) & kRdramMask), ringBuf, sizeof(ringBuf));
            std::memcpy(rdram + ((obj + 0x88u) & kRdramMask), ringCount, sizeof(ringCount));
            std::memcpy(rdram + ((obj + 0x90u) & kRdramMask), ringCursor, sizeof(ringCursor));
            std::memcpy(rdram + ((obj + 0x48u) & kRdramMask), targetExp, sizeof(targetExp));
            std::memcpy(rdram + ((obj + 0x50u) & kRdramMask), smoothedExp, sizeof(smoothedExp));
            writeS32(rdram, obj + 0x9Cu, activeVp);
        }

        // 0x2172F8: BT.601 auto-exposure metering and EMA smoother (pure leaf).
        void hook2172F8(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
        {
            const uint32_t obj = getRegU32(ctx, 4);

            if (diffVerifyEnabled() && g_orig2172F8)
            {
                globalDiffStats().checks.fetch_add(1u, std::memory_order_relaxed);
                constexpr uint32_t kOff = 0x48u;
                constexpr uint32_t kLen = 0x58u; // 0x48..0x9F
                std::array<uint8_t, kLen> pre{};
                std::memcpy(pre.data(), rdram + ((obj + kOff) & kRdramMask), kLen);

                R5900Context origCtx = *ctx;
                callGuestFunction(g_orig2172F8, 0x2172F8u, rdram, &origCtx, runtime);
                std::array<uint8_t, kLen> guestState{};
                std::memcpy(guestState.data(), rdram + ((obj + kOff) & kRdramMask), kLen);

                std::memcpy(rdram + ((obj + kOff) & kRdramMask), pre.data(), kLen);
                run2172F8Body(rdram, obj);
                std::array<uint8_t, kLen> decompState{};
                std::memcpy(decompState.data(), rdram + ((obj + kOff) & kRdramMask), kLen);

                for (uint32_t off = 0u; off < kLen; off += 4u)
                {
                    uint32_t gw = 0u, dw = 0u;
                    std::memcpy(&gw, guestState.data() + off, 4u);
                    std::memcpy(&dw, decompState.data() + off, 4u);
                    // Ring counts/cursors/vp at 0x88..0x9F (relative 0x40..0x54) must match exact; floats within 2 ULP.
                    const bool isInt = (off >= 0x40u);
                    const bool ok = isInt ? (gw == dw) : floatBitsNear(bitsToF32(gw), bitsToF32(dw), 2u);
                    if (!ok)
                    {
                        logDiffMismatch("postfx_2172F8", 0x2172F8u, "state", gw, dw);
                        break;
                    }
                }
                finishHookReturn(ctx);
                return;
            }

            run2172F8Body(rdram, obj);
            finishHookReturn(ctx);
        }

        // 0x217728: Submit fullscreen/split-screen multiplicative exposure overlay quads.
        void hook217728(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
        {
            const uint32_t obj = getRegU32(ctx, 4);
            if (readU32(rdram, obj + 0xA0u) == 0u)
            {
                finishHookReturn(ctx);
                return;
            }

            // Disable Z-test / Z-write state bits (bits 1 and 2) in render-state tracker.
            {
                const uint32_t maskNot = ~static_cast<uint32_t>(readU16(rdram, 0x32C482u));
                const uint32_t bit2 = maskNot & 4u;
                const uint32_t bit1 = maskNot & 2u;
                uint32_t dirty = readU32(rdram, 0x32C48Cu) | bit2 | bit1;
                uint16_t flags = static_cast<uint16_t>(readU16(rdram, 0x32C480u) & ~bit2 & ~bit1);
                writeU32(rdram, 0x32C48Cu, dirty);
                writeU16(rdram, 0x32C480u, flags);

                R5900Context sub = *ctx;
                setRegU32(&sub, 4, 0u);
                callGuestAddress(0x251A40u, rdram, &sub, runtime);
            }

            const uint32_t vpObj = readU32(rdram, 0x32C4C4u);
            const float vpW = u32ToF32Exact(readU32(rdram, vpObj + 0x14u));
            const float vpH = u32ToF32Exact(readU32(rdram, vpObj + 0x18u));
            const uint32_t quadPool = readU32(rdram, 0x32C138u);
            const bool split = readU32(rdram, 0x32D364u) != 0u;

            const uint32_t savedSp = getRegU32(ctx, 29);
            const uint32_t ptrSlotAddr = savedSp - 0x10u;

            auto submitQuad = [&](uint8_t fixByte, float yTop, float yBot)
            {
                writeU8(rdram, obj + 0x2Au, 1u);
                writeU8(rdram, obj + 0x2Bu, 2u);
                writeU8(rdram, obj + 0x2Cu, 2u);
                writeU8(rdram, obj + 0x2Du, 2u);
                writeU8(rdram, obj + 0x2Eu, fixByte);

                {
                    R5900Context sub = *ctx;
                    setRegU32(&sub, 29, ptrSlotAddr);
                    setRegU32(&sub, 4, obj);
                    setRegU32(&sub, 5, 1u);
                    callGuestAddress(0x24E2F8u, rdram, &sub, runtime);
                }

                {
                    R5900Context sub = *ctx;
                    setRegU32(&sub, 29, ptrSlotAddr);
                    setRegU32(&sub, 4, quadPool);
                    setRegU32(&sub, 5, ptrSlotAddr);
                    setRegU32(&sub, 6, 1u);
                    callGuestAddress(0x2AAEC0u, rdram, &sub, runtime);
                }

                const uint32_t qPtr = readU32(rdram, ptrSlotAddr);
                auto writeVtx = [&](uint32_t vIdx, float x, float y)
                {
                    const uint32_t base = qPtr + vIdx * 0x20u;
                    writeF32(rdram, base + 0x10u, 0.0f);
                    writeF32(rdram, base + 0x14u, x);
                    writeF32(rdram, base + 0x18u, y);
                    writeF32(rdram, base + 0x1Cu, 0.0f);
                };
                writeVtx(0u, 0.0f, yTop);
                writeVtx(1u, vpW, yTop);
                writeVtx(2u, vpW, yBot);
                writeVtx(3u, 0.0f, yBot);

                {
                    R5900Context sub = *ctx;
                    setRegU32(&sub, 29, ptrSlotAddr);
                    setRegU32(&sub, 4, quadPool);
                    setRegU32(&sub, 5, readU32(rdram, ptrSlotAddr));
                    setRegU32(&sub, 6, 1u);
                    callGuestAddress(0x245AB0u, rdram, &sub, runtime);
                }
            };

            auto emitExposureRegion = [&](float smoothedExp, float yTop, float yBot)
            {
                const float dynGain = readF32(rdram, obj + 0xA8u);
                const uint32_t fixVal = computeExposureFixValue(smoothedExp, dynGain, configuredExposureBias());
                if (fixVal < 0xFFu)
                {
                    submitQuad(static_cast<uint8_t>(fixVal), yTop, yBot);
                }
                else
                {
                    submitQuad(0xFFu, yTop, yBot);
                    const uint8_t halfFix = static_cast<uint8_t>(static_cast<int32_t>(static_cast<float>(fixVal) * 0.5f));
                    submitQuad(halfFix, yTop, yBot);
                }
            };

            if (split)
            {
                const float halfH = vpH * 0.5f;
                emitExposureRegion(readF32(rdram, obj + 0x50u), 0.0f, halfH);
                emitExposureRegion(readF32(rdram, obj + 0x54u), halfH, vpH);
            }
            else
            {
                emitExposureRegion(readF32(rdram, obj + 0x50u), 0.0f, vpH);
            }

            // Re-enable Z-test bit (bit 2).
            {
                const uint32_t bit2 = (~static_cast<uint32_t>(readU16(rdram, 0x32C482u))) & 4u;
                writeU32(rdram, 0x32C48Cu, readU32(rdram, 0x32C48Cu) | bit2);
                writeU16(rdram, 0x32C480u, static_cast<uint16_t>(readU16(rdram, 0x32C480u) | bit2));

                R5900Context sub = *ctx;
                setRegU32(&sub, 4, 0u);
                callGuestAddress(0x251A40u, rdram, &sub, runtime);
            }

            finishHookReturn(ctx);
        }

        // 0x218F00: Post-process pass entry wrapper -> calls 0x19F398.
        void hook218F00(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
        {
            if (configuredBloomScale() <= 0.0f)
            {
                setReturnU32(ctx, 0u);
                finishHookReturn(ctx);
                return;
            }
            R5900Context sub = *ctx;
            callGuestAddress(0x19F398u, rdram, &sub, runtime);
            setReturnU32(ctx, getRegU32(&sub, 2));
            finishHookReturn(ctx);
        }

        // 0x232718: In-race high-speed radial motion blur / previous-frame ghosting pass.
        void hook232718(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
        {
            if (!shouldSubmitSpeedBlurPass(ctx->f[12], configuredMotionBlurEnabled()))
            {
                finishHookReturn(ctx);
                return;
            }
            if (g_orig232718)
            {
                callGuestFunction(g_orig232718, 0x232718u, rdram, ctx, runtime);
            }
            finishHookReturn(ctx);
        }
    } // namespace

    bool isEnabled()
    {
        static const bool autoEnable =
            (configuredExposureBias() != 1.0f) ||
            (configuredBloomScale() != 1.0f) ||
            (!configuredMotionBlurEnabled());
        static const bool enabled = moduleToggleEnabled("MSAE_DECOMP_POSTFX", autoEnable);
        return enabled;
    }

    bool shouldSubmitSpeedBlurPass(float blurStrength, bool motionBlurEnabled)
    {
        return motionBlurEnabled && (blurStrength > 0.0f);
    }

    int32_t scaleSunBloomVisibility(int32_t rawVisibleCount, float bloomScale)
    {
        if (bloomScale == 1.0f)
            return rawVisibleCount;
        if (bloomScale <= 0.0f || rawVisibleCount <= 0)
            return 0;
        const float scaled = std::round(static_cast<float>(rawVisibleCount) * bloomScale);
        return static_cast<int32_t>(std::max(0.0f, std::min(256.0f, scaled)));
    }

    uint32_t computeExposureFixValue(float smoothedExp, float dynGain, float exposureBias)
    {
        const float gain = dynGain * 128.0f;
        if (exposureBias == 1.0f)
        {
            return static_cast<uint32_t>(static_cast<int32_t>(smoothedExp * gain)) & 0xFFFFu;
        }
        const float scaled = smoothedExp * gain * std::max(0.0f, exposureBias);
        const float clamped = std::max(0.0f, std::min(510.0f, scaled));
        return static_cast<uint32_t>(static_cast<int32_t>(clamped));
    }

    float computeBt601LuminanceRgb5551(uint16_t pixel)
    {
        const float r = static_cast<float>((pixel & 0x1Fu) << 3);
        const float g = static_cast<float>((pixel >> 2) & 0xF8u);
        const float b = static_cast<float>((pixel >> 7) & 0xF8u);
        return (r * kLumR + g * kLumG) + b * kLumB;
    }

    int32_t smoothSunOcclusionCount(int32_t currentSmoothed, int32_t rawVisibleCount)
    {
        if (rawVisibleCount < currentSmoothed)
        {
            const int32_t decayed = currentSmoothed - 16;
            return (decayed < rawVisibleCount) ? rawVisibleCount : decayed;
        }
        if (currentSmoothed < rawVisibleCount)
        {
            return rawVisibleCount;
        }
        return currentSmoothed;
    }

    void updateAutoExposureState(const uint16_t *pixels,
                                 bool splitScreen,
                                 float ringBuf[2][6],
                                 int32_t ringCount[2],
                                 int32_t ringCursor[2],
                                 int32_t &activeVp,
                                 float targetExp[2],
                                 float smoothedExp[2],
                                 float minExp,
                                 float lumBias,
                                 float lumScale,
                                 float quadCoeff)
    {
        const uint32_t yStep = splitScreen ? 4u : 8u;
        const uint32_t yStart = yStep >> 1;
        const uint32_t yLimit = ((splitScreen ? 0x40u : 0x80u) - yStart) & 0xFFFFu;

        float lumSum = 0.0f;
        float lumMax = 0.0f;
        int32_t sampleCount = 0;

        for (uint32_t y = yStart; y <= yLimit; y = (y + yStep) & 0xFFFFu)
        {
            const uint16_t *row = pixels + (y << 8);
            for (uint32_t x = 8u; x <= 0xF8u; x = (x + 16u) & 0xFFFFu)
            {
                const float lum = computeBt601LuminanceRgb5551(row[x]);
                lumSum += lum;
                if (lumMax < lum)
                    lumMax = lum;
                ++sampleCount;
            }
        }

        const float invTotal = 1.0f / (static_cast<float>(sampleCount) * 255.0f);
        const float avgNorm = lumSum * invTotal;
        const float maxNorm = lumMax * bitsToF32(0x3B808081u); // 1/255
        float blended = avgNorm + (maxNorm - avgNorm) * bitsToF32(0x3E2E147Bu); // 0.17f
        if (1.0f < blended)
            blended = 1.0f;
        else if (blended < 0.0f)
            blended = 0.0f;

        const int32_t vp = activeVp;
        if (ringCount[vp] == 0)
        {
            ringBuf[vp][ringCursor[vp]] = blended;
            ringCount[vp] += 1;
            ringCursor[vp] += 1;
        }
        else
        {
            ringBuf[vp][ringCursor[vp]] = blended;
            ringCursor[vp] += 1;
            if (ringCount[vp] < 6)
                ringCount[vp] += 1;
            if (ringCursor[vp] == 6)
                ringCursor[vp] = 0;
        }

        float ringSum = 0.0f;
        for (int32_t i = 0; i < ringCount[vp]; ++i)
        {
            ringSum += ringBuf[vp][i];
        }
        const float ringAvg = ringSum / static_cast<float>(ringCount[vp]);

        float t = (ringAvg + lumBias) * lumScale;
        if (1.0f < t)
            t = 1.0f;
        else if (t < 0.0f)
            t = 0.0f;

        const float u = 1.0f - t;
        const float curve = quadCoeff * (u * u) + (1.0f - quadCoeff) * u;
        targetExp[vp] = minExp + curve * (1.0f - minExp);

        const int32_t vpCount = splitScreen ? 2 : 1;
        const float emaAlpha = bitsToF32(0x3EA8F5C3u); // 0.33f
        for (int32_t i = 0; i < vpCount; ++i)
        {
            float v = smoothedExp[i] + (targetExp[i] - smoothedExp[i]) * emaAlpha;
            if (1.0f < v)
                v = 1.0f;
            else if (v < minExp)
                v = minExp;
            smoothedExp[i] = v;
        }

        if (splitScreen)
        {
            activeVp = (activeVp + 1) % 2;
        }
    }

    void installHooks(PS2Runtime &runtime)
    {
        if (!isEnabled())
            return;

        g_orig21AF80 = runtime.lookupFunction(0x21AF80u);
        g_orig217F28 = runtime.lookupFunction(0x217F28u);
        g_orig2172F8 = runtime.lookupFunction(0x2172F8u);
        g_orig217728 = runtime.lookupFunction(0x217728u);
        g_orig218F00 = runtime.lookupFunction(0x218F00u);
        g_orig232718 = runtime.lookupFunction(0x232718u);

        if (g_orig21AF80)
            runtime.replaceFunction(0x21AF80u, hook21AF80);
        if (g_orig217F28)
            runtime.replaceFunction(0x217F28u, hook217F28);
        if (g_orig2172F8)
            runtime.replaceFunction(0x2172F8u, hook2172F8);
        if (g_orig217728)
            runtime.replaceFunction(0x217728u, hook217728);
        if (g_orig218F00)
            runtime.replaceFunction(0x218F00u, hook218F00);
        if (g_orig232718 && !configuredMotionBlurEnabled())
            runtime.replaceFunction(0x232718u, hook232718);
    }
} // namespace msae::decomp::postfx
