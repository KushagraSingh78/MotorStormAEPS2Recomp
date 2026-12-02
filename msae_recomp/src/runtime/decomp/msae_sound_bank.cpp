#include "msae_sound_bank.h"
#include "msae_decomp_common.h"

namespace msae::decomp::soundbank
{
    namespace
    {
        PS2Runtime::RecompiledFunction g_orig23FBE8 = nullptr;
        PS2Runtime::RecompiledFunction g_orig23FC38 = nullptr;
        PS2Runtime::RecompiledFunction g_orig23FC90 = nullptr;

        uint32_t callNoArgRet(uint32_t addr, uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
        {
            R5900Context sub = *ctx;
            callGuestAddress(addr, rdram, &sub, runtime);
            return getRegU32(&sub, 2);
        }

        uint32_t call1ArgRet(uint32_t addr, uint32_t a0, uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
        {
            R5900Context sub = *ctx;
            setRegU32(&sub, 4, a0);
            callGuestAddress(addr, rdram, &sub, runtime);
            return getRegU32(&sub, 2);
        }

        void call2Arg(uint32_t addr, uint32_t a0, uint32_t a1, uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
        {
            R5900Context sub = *ctx;
            setRegU32(&sub, 4, a0);
            setRegU32(&sub, 5, a1);
            callGuestAddress(addr, rdram, &sub, runtime);
        }

        void call3Arg(uint32_t addr,
                      uint32_t a0,
                      uint32_t a1,
                      uint32_t a2,
                      uint8_t *rdram,
                      R5900Context *ctx,
                      PS2Runtime *runtime)
        {
            R5900Context sub = *ctx;
            setRegU32(&sub, 4, a0);
            setRegU32(&sub, 5, a1);
            setRegU32(&sub, 6, a2);
            callGuestAddress(addr, rdram, &sub, runtime);
        }

        uint32_t call4ArgRet(uint32_t addr,
                             uint32_t a0,
                             uint32_t a1,
                             uint32_t a2,
                             uint32_t a3,
                             uint8_t *rdram,
                             R5900Context *ctx,
                             PS2Runtime *runtime)
        {
            R5900Context sub = *ctx;
            setRegU32(&sub, 4, a0);
            setRegU32(&sub, 5, a1);
            setRegU32(&sub, 6, a2);
            setRegU32(&sub, 7, a3);
            callGuestAddress(addr, rdram, &sub, runtime);
            return getRegU32(&sub, 2);
        }

        // 0x23FAA0 (body 0x23FAE0..0x23FBC0):
        // Upload an EE sound-bank buffer to Core 0 SPU2 RAM via IOP staging heap + MultiStream RPC.
        // Coordinates cleanly with main.cpp's 0x2A78E8 (sceSifFreeIopHeap) hook via callGuestAddress.
        void hook23FAA0(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
        {
            const uint32_t eeDataAddr = getRegU32(ctx, 4);
            const uint32_t sizeBytes = getRegU32(ctx, 5);

            // 1. FlushCache(0)
            call1ArgRet(0x2A2620u, 0u, rdram, ctx, runtime);

            // 2. Query current SPU2 allocation cursor and check Core 0 reverb boundary (0x1F5220).
            const uint32_t spuStartAddr = callNoArgRet(0x258690u, rdram, ctx, runtime);
            uint32_t spuEndAddr = 0u;
            if (exceedsCore0SpuBudget(spuStartAddr, sizeBytes, spuEndAddr))
            {
                const uint32_t overflowTotal = readU32(rdram, 0x0032D2F0u) + sizeBytes;
                writeU32(rdram, 0x0032D2F0u, overflowTotal);
                call2Arg(0x2987C8u, 0x0031DE90u, spuStartAddr, rdram, ctx, runtime);
                call2Arg(0x2987C8u, 0x0031DEB8u, readU32(rdram, 0x0032D2F0u), rdram, ctx, runtime);
                setReturnU32(ctx, 0u);
                finishHookReturn(ctx);
                return;
            }

            // 3. Allocate temporary IOP staging buffer (sceSifAllocIopHeap).
            const uint32_t iopBuf = call1ArgRet(0x2A7800u, sizeBytes, rdram, ctx, runtime);
            if (iopBuf == 0u)
            {
                call1ArgRet(0x2987C8u, 0x0031DED0u, rdram, ctx, runtime);
                setReturnU32(ctx, 0u);
                finishHookReturn(ctx);
                return;
            }

            // 4. DMA EE -> IOP staging buffer (synchronous mode = 1).
            const int32_t dmaRet = static_cast<int32_t>(
                call4ArgRet(0x257B40u, eeDataAddr, iopBuf, sizeBytes, 1u, rdram, ctx, runtime));
            if (dmaRet == -1)
            {
                call1ArgRet(0x2987C8u, 0x0031DEF0u, rdram, ctx, runtime);
                setReturnU32(ctx, 0u);
                finishHookReturn(ctx);
                return;
            }

            // 5. Queue MultiStream IOP -> SPU2 transfer (op 0x34) and flush twice.
            call3Arg(0x257FC0u, iopBuf, spuStartAddr, sizeBytes, rdram, ctx, runtime);
            call1ArgRet(0x256F70u, 0u, rdram, ctx, runtime);
            call1ArgRet(0x256F70u, 0u, rdram, ctx, runtime);

            // 6. Free IOP staging buffer (0x2A78E8 -> main.cpp hostSifFreeIopHeap hook when active).
            const uint32_t freeRet = call1ArgRet(0x2A78E8u, iopBuf, rdram, ctx, runtime);
            if (freeRet != 0u)
            {
                call1ArgRet(0x2987C8u, 0x0031DF10u, rdram, ctx, runtime);
                setReturnU32(ctx, 0u);
                finishHookReturn(ctx);
                return;
            }

            // 7. Advance SPU2 allocation cursor (op 0x0E) and flush once.
            call1ArgRet(0x2562C8u, spuEndAddr, rdram, ctx, runtime);
            call1ArgRet(0x256F70u, 0u, rdram, ctx, runtime);

            setReturnU32(ctx, spuStartAddr);
            finishHookReturn(ctx);
        }

        // 0x23FBE8: Scan sample pointer table for first free (0) slot.
        void hook23FBE8(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
        {
            const uint32_t tableBase = readU32(rdram, 0x00330628u);
            const uint32_t slotCount = readU32(rdram, 0x0033062Cu);
            const int32_t decompSlot = findFreeSampleSlot(rdram, tableBase, slotCount);

            if (diffVerifyEnabled() && g_orig23FBE8)
            {
                R5900Context guestCtx = *ctx;
                callGuestFunction(g_orig23FBE8, 0x23FBE8u, rdram, &guestCtx, runtime);
                const int32_t guestSlot = static_cast<int32_t>(getRegU32(&guestCtx, 2));
                globalDiffStats().checks.fetch_add(1u, std::memory_order_relaxed);
                if (guestSlot != decompSlot)
                {
                    logDiffMismatch("soundbank_sample_slot", 0x23FBE8u, "slot",
                                    static_cast<uint32_t>(guestSlot), static_cast<uint32_t>(decompSlot));
                }
            }

            setReturnS32(ctx, decompSlot);
            finishHookReturn(ctx);
        }

        // 0x23FC38: Scan voice descriptor table (stride 0x40) for first free (field0 == -1) slot.
        void hook23FC38(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
        {
            const uint32_t tableBase = readU32(rdram, 0x00330638u);
            const uint32_t slotCount = readU32(rdram, 0x0033063Cu);
            const int32_t decompSlot = findFreeVoiceSlot(rdram, tableBase, slotCount);

            if (diffVerifyEnabled() && g_orig23FC38)
            {
                R5900Context guestCtx = *ctx;
                callGuestFunction(g_orig23FC38, 0x23FC38u, rdram, &guestCtx, runtime);
                const int32_t guestSlot = static_cast<int32_t>(getRegU32(&guestCtx, 2));
                globalDiffStats().checks.fetch_add(1u, std::memory_order_relaxed);
                if (guestSlot != decompSlot)
                {
                    logDiffMismatch("soundbank_voice_slot", 0x23FC38u, "slot",
                                    static_cast<uint32_t>(guestSlot), static_cast<uint32_t>(decompSlot));
                }
            }

            setReturnS32(ctx, decompSlot);
            finishHookReturn(ctx);
        }

        // 0x23FC90: Scan stream descriptor table (stride 0x20) for first free (+0x0C == -1 && +0x10 == -1) slot.
        void hook23FC90(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
        {
            const uint32_t tableBase = readU32(rdram, 0x00330648u);
            const uint32_t slotCount = readU32(rdram, 0x0033064Cu);
            const int32_t decompSlot = findFreeStreamSlot(rdram, tableBase, slotCount);

            if (diffVerifyEnabled() && g_orig23FC90)
            {
                R5900Context guestCtx = *ctx;
                callGuestFunction(g_orig23FC90, 0x23FC90u, rdram, &guestCtx, runtime);
                const int32_t guestSlot = static_cast<int32_t>(getRegU32(&guestCtx, 2));
                globalDiffStats().checks.fetch_add(1u, std::memory_order_relaxed);
                if (guestSlot != decompSlot)
                {
                    logDiffMismatch("soundbank_stream_slot", 0x23FC90u, "slot",
                                    static_cast<uint32_t>(guestSlot), static_cast<uint32_t>(decompSlot));
                }
            }

            setReturnS32(ctx, decompSlot);
            finishHookReturn(ctx);
        }
    } // namespace

    bool isEnabled()
    {
        static const bool enabled = moduleToggleEnabled("MSAE_DECOMP_SOUNDBANK");
        return enabled;
    }

    bool exceedsCore0SpuBudget(uint32_t spuStartAddr, uint32_t sizeBytes, uint32_t &outEndAddr)
    {
        outEndAddr = spuStartAddr + sizeBytes;
        return outEndAddr > kCore0SpuMaxEndAddr;
    }

    int32_t findFreeSampleSlot(const uint8_t *rdram, uint32_t tableBase, uint32_t slotCount)
    {
        if (!rdram || tableBase == 0u || slotCount == 0u)
            return -1;
        for (uint32_t i = 0u; i < slotCount; ++i)
        {
            if (readU32(rdram, tableBase + (i << 2)) == 0u)
                return static_cast<int32_t>(i);
        }
        return -1;
    }

    int32_t findFreeVoiceSlot(const uint8_t *rdram, uint32_t tableBase, uint32_t slotCount)
    {
        if (!rdram || tableBase == 0u || slotCount == 0u)
            return -1;
        for (uint32_t i = 0u; i < slotCount; ++i)
        {
            if (readS32(rdram, tableBase + (i << 6)) == -1)
                return static_cast<int32_t>(i);
        }
        return -1;
    }

    int32_t findFreeStreamSlot(const uint8_t *rdram, uint32_t tableBase, uint32_t slotCount)
    {
        if (!rdram || tableBase == 0u || slotCount == 0u)
            return -1;
        for (uint32_t i = 0u; i < slotCount; ++i)
        {
            const uint32_t entry = tableBase + (i << 5);
            if (readS32(rdram, entry + 0x0Cu) == -1 && readS32(rdram, entry + 0x10u) == -1)
                return static_cast<int32_t>(i);
        }
        return -1;
    }

    void installHooks(PS2Runtime &runtime)
    {
        if (!isEnabled())
            return;

        if (subToggleEnabled("MSAE_DECOMP_SOUNDBANK_UPLOAD", true) && runtime.hasFunction(0x23FAA0u))
        {
            runtime.replaceFunction(0x23FAA0u, hook23FAA0);
        }
        if (subToggleEnabled("MSAE_DECOMP_SOUNDBANK_TABLES", true))
        {
            if (runtime.hasFunction(0x23FBE8u))
            {
                g_orig23FBE8 = runtime.lookupFunction(0x23FBE8u);
                runtime.replaceFunction(0x23FBE8u, hook23FBE8);
            }
            if (runtime.hasFunction(0x23FC38u))
            {
                g_orig23FC38 = runtime.lookupFunction(0x23FC38u);
                runtime.replaceFunction(0x23FC38u, hook23FC38);
            }
            if (runtime.hasFunction(0x23FC90u))
            {
                g_orig23FC90 = runtime.lookupFunction(0x23FC90u);
                runtime.replaceFunction(0x23FC90u, hook23FC90);
            }
        }
    }
} // namespace msae::decomp::soundbank
