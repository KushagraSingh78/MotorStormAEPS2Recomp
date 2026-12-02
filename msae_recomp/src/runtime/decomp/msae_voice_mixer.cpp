#include "msae_voice_mixer.h"
#include "msae_decomp_common.h"
#include "msae_reverb.h"

#include <cmath>

namespace msae::decomp::voices
{
    namespace
    {
        PS2Runtime::RecompiledFunction g_orig23FCF8 = nullptr;
        PS2Runtime::RecompiledFunction g_orig240528 = nullptr;
        PS2Runtime::RecompiledFunction g_orig242078 = nullptr;

        uint32_t call1Arg(uint32_t addr, uint32_t a0, uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
        {
            R5900Context sub = *ctx;
            setRegU32(&sub, 4, a0);
            callGuestAddress(addr, rdram, &sub, runtime);
            return getRegU32(&sub, 2);
        }

        uint32_t call2Arg(uint32_t addr, uint32_t a0, uint32_t a1, uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
        {
            R5900Context sub = *ctx;
            setRegU32(&sub, 4, a0);
            setRegU32(&sub, 5, a1);
            callGuestAddress(addr, rdram, &sub, runtime);
            return getRegU32(&sub, 2);
        }

        uint32_t call3Arg(uint32_t addr, uint32_t a0, uint32_t a1, uint32_t a2,
                          uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
        {
            R5900Context sub = *ctx;
            setRegU32(&sub, 4, a0);
            setRegU32(&sub, 5, a1);
            setRegU32(&sub, 6, a2);
            callGuestAddress(addr, rdram, &sub, runtime);
            return getRegU32(&sub, 2);
        }

        uint32_t callGuestFloatToInt(float v, uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
        {
            R5900Context sub = *ctx;
            sub.f[12] = v;
            callGuestAddress(0x226EC0u, rdram, &sub, runtime);
            return getRegU32(&sub, 2);
        }

        // 0x23FCF8: qsort comparator for voice pointer array (sorts active slots before -1 sentinel).
        void hook23FCF8(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
        {
            const uint32_t ptrA = readU32(rdram, getRegU32(ctx, 4));
            const uint32_t ptrB = readU32(rdram, getRegU32(ctx, 5));
            const int32_t bankA = readS32(rdram, ptrA);
            const int32_t bankB = readS32(rdram, ptrB);
            const int32_t decompRet = compareVoiceBankIds(bankA, bankB);

            if (diffVerifyEnabled() && g_orig23FCF8)
            {
                globalDiffStats().checks.fetch_add(1u, std::memory_order_relaxed);
                R5900Context origCtx = *ctx;
                callGuestFunction(g_orig23FCF8, 0x23FCF8u, rdram, &origCtx, runtime);
                const int32_t guestRet = static_cast<int32_t>(getRegU32(&origCtx, 2));
                if (guestRet != decompRet)
                {
                    logDiffMismatch("voice_23FCF8", 0x23FCF8u, "cmp",
                                    static_cast<uint32_t>(guestRet), static_cast<uint32_t>(decompRet));
                }
            }

            setReturnS32(ctx, decompRet);
            finishHookReturn(ctx);
        }

        // 0x242078: Allocate SPU2 voice channel (0..43) and trigger hardware key-on.
        void run242078Body(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime,
                           uint32_t voiceAddr, uint32_t bankEntryAddr)
        {
            if (voiceAddr == 0u)
                return;
            if (readS32(rdram, voiceAddr + 0x08u) != -1)
                return;

            R5900Context frameCtx = *ctx;
            setRegU32(&frameCtx, 29, getRegU32(ctx, 29) - 0x30u);

            const int32_t chan = static_cast<int32_t>(call2Arg(0x256DD8u, 0u, 0x2Bu, rdram, &frameCtx, runtime));
            if (chan == -1 || bankEntryAddr == 0u)
                return;

            const uint32_t spuPitch = call1Arg(0x257478u, readU32(rdram, voiceAddr + 0x04u), rdram, &frameCtx, runtime);
            const uint32_t flags = readU32(rdram, voiceAddr + 0x0Cu);
            const uint32_t loopArg = ((flags >> 1) ^ 1u) & 1u;

            {
                R5900Context sub = frameCtx;
                setRegU32(&sub, 4, readU32(rdram, bankEntryAddr + 0x20u));
                setRegU32(&sub, 5, static_cast<uint32_t>(chan));
                setRegU32(&sub, 6, 0u);
                setRegU32(&sub, 7, 0u);
                setRegU32(&sub, 8, spuPitch);
                setRegU32(&sub, 9, 0u);
                setRegU32(&sub, 10, 0u);
                setRegU32(&sub, 11, loopArg);
                callGuestAddress(0x255A78u, rdram, &sub, runtime);
            }

            writeS32(rdram, voiceAddr + 0x08u, chan);
            writeU32(rdram, voiceAddr + 0x0Cu, readU32(rdram, voiceAddr + 0x0Cu) | 8u);
            call1Arg(0x2572F8u, static_cast<uint32_t>(chan), rdram, &frameCtx, runtime);
            writeU32(rdram, voiceAddr + 0x10u, 1u);
        }

        bool g_hook242078Active = false;

        void hook242078(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
        {
            if (shouldFallbackToGuestOnCrossThreadNest(runtime) && g_orig242078)
            {
                g_orig242078(rdram, ctx, runtime);
                return;
            }
            run242078Body(rdram, ctx, runtime, getRegU32(ctx, 4), getRegU32(ctx, 5));
            finishHookReturn(ctx);
        }

        // 0x240528: Per-frame audio voice pool mixer, emitter update, stream pump,
        // pending-voice sort/allocation, and SPU2 reverb transition epilogue.
        void hook240528(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
        {
            if (shouldFallbackToGuestOnCrossThreadNest(runtime) && g_orig240528)
            {
                g_orig240528(rdram, ctx, runtime);
                return;
            }

            // Reserve a full 320-byte guest frame matching 0x240528 (`addiu sp, sp, -320`).
            // pendingQueueAddr occupies [frameSp, frameSp + 0x100); passing frameSp as $sp
            // to every callee prevents Pass 2 guest calls from clobbering queued pointers.
            const uint32_t savedSp = getRegU32(ctx, 29);
            const uint32_t frameSp = savedSp - 0x140u;
            const uint32_t pendingQueueAddr = frameSp;
            R5900Context frameCtx = *ctx;
            setRegU32(&frameCtx, 29, frameSp);

            // Step 1: Update all active 3D emitter/listener pairs (stride 0x24).
            for (uint32_t i = 0u; i < readU32(rdram, 0x33067Cu); ++i)
            {
                const uint32_t pairBase = readU32(rdram, 0x330678u);
                if (pairBase == 0u)
                    break;
                const uint32_t pairAddr = pairBase + i * 0x24u;
                if (readS32(rdram, pairAddr + 0x04u) != -1 && readS32(rdram, pairAddr + 0x00u) != -1)
                {
                    call1Arg(0x242730u, pairAddr, rdram, &frameCtx, runtime);
                }
            }

            // Step 2: Pump all active stereo streams (stride 0x20).
            for (uint32_t i = 0u; i < readU32(rdram, 0x33064Cu); ++i)
            {
                const uint32_t streamBase = readU32(rdram, 0x330648u);
                if (streamBase == 0u)
                    break;
                const uint32_t streamAddr = streamBase + (i << 5);
                call1Arg(0x241848u, streamAddr, rdram, &frameCtx, runtime);
            }

            // Step 3: Pass 1 over voice pool (stride 0x40) — update active volumes/pitch & dirty flag.
            for (uint32_t i = 0u; i < readU32(rdram, 0x33063Cu); ++i)
            {
                const uint32_t voiceBase = readU32(rdram, 0x330638u);
                if (voiceBase == 0u)
                    break;
                const uint32_t voice = voiceBase + (i << 6);
                const int32_t chan = readS32(rdram, voice + 0x08u);
                if (chan < 0)
                    continue;

                const uint32_t playing = call1Arg(0x256EE0u, static_cast<uint32_t>(chan), rdram, &frameCtx, runtime);
                if (playing == 0u && (readU32(rdram, voice + 0x0Cu) & 2u) == 0u)
                {
                    const uint32_t status = call1Arg(0x256EE0u, readU32(rdram, voice + 0x08u), rdram, &frameCtx, runtime);
                    call3Arg(0x2423F8u, voice, 0x195u, status, rdram, &frameCtx, runtime);
                    continue;
                }

                const uint32_t savedPitch = readU32(rdram, voice + 0x04u);
                const int32_t pairIdx = readS32(rdram, voice + 0x14u);

                if (pairIdx >= 0)
                {
                    const uint32_t pairAddr = readU32(rdram, 0x330678u) + static_cast<uint32_t>(pairIdx) * 0x24u;
                    const uint32_t playFlag = readU32(rdram, voice + 0x28u);
                    const float voiceGain = readF32(rdram, voice + 0x30u);

                    if (playFlag == 2u) // Stereo 3D
                    {
                        const float catL = readF32(rdram, 0x346C78u + (readU32(rdram, voice + 0x3Cu) << 2));
                        const float volLF = (readF32(rdram, pairAddr + 0x0Cu) * voiceGain) *
                                            u32ToF32Exact(readU32(rdram, voice + 0x20u)) * catL;
                        writeU32(rdram, voice + 0x18u, callGuestFloatToInt(volLF, rdram, &frameCtx, runtime));

                        const float catR = readF32(rdram, 0x346C78u + (readU32(rdram, voice + 0x3Cu) << 2));
                        const float volRF = (readF32(rdram, pairAddr + 0x10u) * readF32(rdram, voice + 0x30u)) *
                                            u32ToF32Exact(readU32(rdram, voice + 0x24u)) * catR;
                        writeU32(rdram, voice + 0x1Cu, callGuestFloatToInt(volRF, rdram, &frameCtx, runtime));
                    }
                    else if (playFlag == 0u) // Left only
                    {
                        const float catL = readF32(rdram, 0x346C78u + (readU32(rdram, voice + 0x3Cu) << 2));
                        const float volLF = (readF32(rdram, pairAddr + 0x0Cu) * voiceGain) *
                                            u32ToF32Exact(readU32(rdram, voice + 0x20u)) * catL;
                        writeU32(rdram, voice + 0x18u, callGuestFloatToInt(volLF, rdram, &frameCtx, runtime));
                        writeU32(rdram, voice + 0x1Cu, 0u);
                    }
                    else if (playFlag == 1u) // Right only (reads pair+0x0C, exact original behavior)
                    {
                        writeU32(rdram, voice + 0x18u, 0u);
                        const float catR = readF32(rdram, 0x346C78u + (readU32(rdram, voice + 0x3Cu) << 2));
                        const float volRF = (readF32(rdram, pairAddr + 0x0Cu) * voiceGain) *
                                            u32ToF32Exact(readU32(rdram, voice + 0x24u)) * catR;
                        writeU32(rdram, voice + 0x1Cu, callGuestFloatToInt(volRF, rdram, &frameCtx, runtime));
                    }
                    else
                    {
                        call2Arg(0x2987C8u, 0x0031DF30u, playFlag, rdram, &frameCtx, runtime);
                        writeU32(rdram, voice + 0x18u, 0u);
                        writeU32(rdram, voice + 0x1Cu, 0u);
                    }

                    const uint32_t bankIdx = readU32(rdram, voice + 0x00u);
                    const uint32_t bankEntry = readU32(rdram, readU32(rdram, 0x330628u) + (bankIdx << 2));
                    const float baseRate = static_cast<float>(readS32(rdram, bankEntry + 0x1Cu));
                    const float pitchScale = readF32(rdram, voice + 0x2Cu);
                    float finalRate = baseRate * pitchScale;
                    if ((readU32(rdram, voice + 0x0Cu) & 0x200u) == 0u)
                    {
                        finalRate *= readF32(rdram, pairAddr + 0x14u); // Doppler
                    }
                    writeS32(rdram, voice + 0x04u, static_cast<int32_t>(finalRate));
                }
                else
                {
                    const uint32_t bankIdx = readU32(rdram, voice + 0x00u);
                    const uint32_t bankEntry = readU32(rdram, readU32(rdram, 0x330628u) + (bankIdx << 2));
                    const float baseRate = static_cast<float>(readS32(rdram, bankEntry + 0x1Cu));
                    const float finalRate = baseRate * readF32(rdram, voice + 0x2Cu);
                    writeS32(rdram, voice + 0x04u, static_cast<int32_t>(finalRate));

                    const float catL = readF32(rdram, 0x346C78u + (readU32(rdram, voice + 0x3Cu) << 2));
                    const float volLF = (u32ToF32Exact(readU32(rdram, voice + 0x20u)) * readF32(rdram, voice + 0x30u)) * catL;
                    writeU32(rdram, voice + 0x18u, callGuestFloatToInt(volLF, rdram, &frameCtx, runtime));

                    const float catR = readF32(rdram, 0x346C78u + (readU32(rdram, voice + 0x3Cu) << 2));
                    const float volRF = (u32ToF32Exact(readU32(rdram, voice + 0x24u)) * readF32(rdram, voice + 0x30u)) * catR;
                    writeU32(rdram, voice + 0x1Cu, callGuestFloatToInt(volRF, rdram, &frameCtx, runtime));
                }

                const uint32_t hwVol = call1Arg(0x2586F0u, readU32(rdram, voice + 0x08u), rdram, &frameCtx, runtime);
                const uint32_t hwL = hwVol >> 16;
                const uint32_t hwR = hwVol & 0xFFFFu;
                if (readU32(rdram, voice + 0x18u) != hwL ||
                    readU32(rdram, voice + 0x1Cu) != hwR ||
                    readU32(rdram, voice + 0x04u) != savedPitch)
                {
                    writeU32(rdram, voice + 0x0Cu, readU32(rdram, voice + 0x0Cu) | 0x20u);
                }
            }

            // Step 4: Pass 2 over voice pool — stop/update active voices, collect pending key-ons (max 64).
            int32_t pendingCount = 0;

            for (uint32_t i = 0u; i < readU32(rdram, 0x33063Cu); ++i)
            {
                const uint32_t voiceBase = readU32(rdram, 0x330638u);
                if (voiceBase == 0u)
                    break;
                const uint32_t voice = voiceBase + (i << 6);
                const int32_t bankIdx = readS32(rdram, voice + 0x00u);
                if (bankIdx == -1)
                    continue;

                const int32_t chan = readS32(rdram, voice + 0x08u);
                const uint32_t flags = readU32(rdram, voice + 0x0Cu);

                if (chan == -1)
                {
                    if ((flags & 0x40u) != 0u)
                    {
                        call3Arg(0x2423F8u, voice, 0x1E0u, 0xFFFFFFFFu, rdram, &frameCtx, runtime);
                        continue;
                    }
                    bool keep = true;
                    const int32_t pairIdx = readS32(rdram, voice + 0x14u);
                    if (pairIdx >= 0)
                    {
                        const uint32_t pairAddr = readU32(rdram, 0x330678u) + static_cast<uint32_t>(pairIdx) * 0x24u;
                        if (readF32(rdram, pairAddr + 0x0Cu) == 0.0f &&
                            readF32(rdram, pairAddr + 0x10u) == 0.0f)
                        {
                            call3Arg(0x2423F8u, voice, 0x1EDu, 0xFFFFFFFFu, rdram, &frameCtx, runtime);
                            keep = false;
                        }
                    }
                    if (keep && pendingCount < 64)
                    {
                        writeU32(rdram, pendingQueueAddr + (static_cast<uint32_t>(pendingCount) << 2), voice);
                        ++pendingCount;
                    }
                }
                else
                {
                    if ((flags & 0x40u) != 0u)
                    {
                        call1Arg(0x255D68u, static_cast<uint32_t>(chan), rdram, &frameCtx, runtime);
                        const uint32_t status = call1Arg(0x256EE0u, readU32(rdram, voice + 0x08u), rdram, &frameCtx, runtime);
                        call3Arg(0x2423F8u, voice, 0x208u, status, rdram, &frameCtx, runtime);
                    }
                    else if ((flags & 0x5A0u) != 0u)
                    {
                        const uint32_t bankEntry = readU32(rdram, readU32(rdram, 0x330628u) + (static_cast<uint32_t>(bankIdx) << 2));
                        call2Arg(0x2422A8u, voice, bankEntry, rdram, &frameCtx, runtime);

                        const uint32_t curFlags = readU32(rdram, voice + 0x0Cu);
                        const uint32_t cleared = curFlags & ~0x5A0u;
                        writeU32(rdram, voice + 0x0Cu, cleared);
                        if ((curFlags & 0x800u) != 0u &&
                            readU32(rdram, voice + 0x18u) == 0u &&
                            readU32(rdram, voice + 0x1Cu) == 0u)
                        {
                            writeU32(rdram, voice + 0x0Cu, cleared | 0x40u);
                        }
                    }
                }
            }

            // Step 5: Sort pending voices with 0x23FCF8 and allocate/key-on each via 0x242078.
            if (pendingCount > 1)
            {
                R5900Context sub = frameCtx;
                setRegU32(&sub, 4, pendingQueueAddr);
                setRegU32(&sub, 5, static_cast<uint32_t>(pendingCount));
                setRegU32(&sub, 6, 4u);
                setRegU32(&sub, 7, 0x23FCF8u);
                callGuestAddress(0x299E38u, rdram, &sub, runtime);
            }

            for (int32_t i = 0; i < pendingCount; ++i)
            {
                const uint32_t voice = readU32(rdram, pendingQueueAddr + (static_cast<uint32_t>(i) << 2));
                const uint32_t bankIdx = readU32(rdram, voice + 0x00u);
                const uint32_t bankTable = readU32(rdram, 0x330628u);
                const uint32_t bankEntry = (bankTable != 0u) ? readU32(rdram, bankTable + (bankIdx << 2)) : 0u;
                if (g_hook242078Active)
                    run242078Body(rdram, &frameCtx, runtime, voice, bankEntry);
                else
                    call2Arg(0x242078u, voice, bankEntry, rdram, &frameCtx, runtime);
            }

            // Step 6: Reverb zone transition epilogue (0x240C18..0x240CA8) + MultiStream flush + sync.
            reverb::applyReverbZoneTransition(rdram, &frameCtx, runtime);
            call1Arg(0x256F70u, 1u, rdram, &frameCtx, runtime);
            call1Arg(0x2A2620u, 0u, rdram, &frameCtx, runtime);

            finishHookReturn(ctx);
        }
    } // namespace

    bool isEnabled()
    {
        static const bool enabled = moduleToggleEnabled("MSAE_DECOMP_VOICES");
        return enabled;
    }

    int32_t compareVoiceBankIds(int32_t bankIdA, int32_t bankIdB)
    {
        if (bankIdA == -1)
            return (bankIdB == -1) ? 0 : 1;
        return (bankIdB == -1) ? -1 : 0;
    }

    uint32_t computeScaledVoiceVol(float pairGain, float voiceGain, uint32_t baseVol, float categoryGain)
    {
        const float v = (pairGain * voiceGain) * u32ToF32Exact(baseVol) * categoryGain;
        return static_cast<uint32_t>(static_cast<int32_t>(v));
    }

    void installHooks(PS2Runtime &runtime)
    {
        if (!isEnabled())
            return;

        const bool cmpEnabled = subToggleEnabled("MSAE_DECOMP_VOICES_CMP", true);
        const bool mixerEnabled = subToggleEnabled("MSAE_DECOMP_VOICES_MIXER", true);
        const bool allocEnabled = subToggleEnabled("MSAE_DECOMP_VOICES_ALLOC", true);

        g_hook242078Active = false;

        if (cmpEnabled)
        {
            g_orig23FCF8 = runtime.hasFunction(0x23FCF8u) ? runtime.lookupFunction(0x23FCF8u) : nullptr;
            if (g_orig23FCF8)
                runtime.replaceFunction(0x23FCF8u, hook23FCF8);
        }

        if (mixerEnabled)
        {
            g_orig240528 = runtime.hasFunction(0x240528u) ? runtime.lookupFunction(0x240528u) : nullptr;
            if (g_orig240528)
                runtime.replaceFunction(0x240528u, hook240528);
        }

        if (allocEnabled)
        {
            g_orig242078 = runtime.hasFunction(0x242078u) ? runtime.lookupFunction(0x242078u) : nullptr;
            if (g_orig242078)
            {
                runtime.replaceFunction(0x242078u, hook242078);
                g_hook242078Active = true;
            }
        }
    }
} // namespace msae::decomp::voices
