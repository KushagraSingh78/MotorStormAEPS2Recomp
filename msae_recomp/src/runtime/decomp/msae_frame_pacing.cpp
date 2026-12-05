#include "msae_frame_pacing.h"
#include "msae_decomp_common.h"

namespace msae::decomp::framepacing
{
    namespace
    {
        void callNoArg(uint32_t addr, uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
        {
            const __m128i savedV0 = ctx->r[2];
            callGuestAddress(addr, rdram, ctx, runtime);
            ctx->r[2] = savedV0;
        }

        uint32_t callNoArgRet(uint32_t addr, uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
        {
            const __m128i savedV0 = ctx->r[2];
            callGuestAddress(addr, rdram, ctx, runtime);
            const uint32_t ret = getRegU32(ctx, 2);
            ctx->r[2] = savedV0;
            return ret;
        }

        void call1Arg(uint32_t addr, uint32_t a0, uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
        {
            const __m128i savedV0 = ctx->r[2];
            const __m128i savedA0 = ctx->r[4];
            setRegU32(ctx, 4, a0);
            callGuestAddress(addr, rdram, ctx, runtime);
            ctx->r[4] = savedA0;
            ctx->r[2] = savedV0;
        }

        void call2Arg(uint32_t addr, uint32_t a0, uint32_t a1, uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
        {
            const __m128i savedV0 = ctx->r[2];
            const __m128i savedA0 = ctx->r[4];
            const __m128i savedA1 = ctx->r[5];
            setRegU32(ctx, 4, a0);
            setRegU32(ctx, 5, a1);
            callGuestAddress(addr, rdram, ctx, runtime);
            ctx->r[5] = savedA1;
            ctx->r[4] = savedA0;
            ctx->r[2] = savedV0;
        }

        uint32_t call3ArgRet(uint32_t addr,
                             uint32_t a0,
                             uint32_t a1,
                             uint32_t a2,
                             uint8_t *rdram,
                             R5900Context *ctx,
                             PS2Runtime *runtime)
        {
            const __m128i savedV0 = ctx->r[2];
            const __m128i savedA0 = ctx->r[4];
            const __m128i savedA1 = ctx->r[5];
            const __m128i savedA2 = ctx->r[6];
            setRegU32(ctx, 4, a0);
            setRegU32(ctx, 5, a1);
            setRegU32(ctx, 6, a2);
            callGuestAddress(addr, rdram, ctx, runtime);
            const uint32_t ret = getRegU32(ctx, 2);
            ctx->r[6] = savedA2;
            ctx->r[5] = savedA1;
            ctx->r[4] = savedA0;
            ctx->r[2] = savedV0;
            return ret;
        }

        // Inline 1:1 port of sub_00289E68 -> sub_0028A288 (GS VRAM ring flush).
        void flushVramRing289E68Inline(uint8_t *rdram, uint32_t vramRing)
        {
            if (vramRing == 0u)
                return;
            const uint32_t curTag = readU32(rdram, vramRing + 0x18u);
            if (curTag != 0u)
            {
                const uint32_t prevTag = readU32(rdram, vramRing + 0x1Cu);
                if (prevTag != 0u)
                {
                    writeU64(rdram, prevTag, readU64(rdram, prevTag) | 0x8000ull);
                    const uint32_t tag = readU32(rdram, vramRing + 0x18u);
                    writeU32(rdram, tag, readU32(rdram, tag) | 0x80000000u);
                }
            }
            const uint32_t nextIdx = (readU32(rdram, vramRing + 0x14u) + 1u) & 1u;
            const uint16_t nextEpoch = static_cast<uint16_t>(readU16(rdram, vramRing + 0x20u) + 1u);
            writeU32(rdram, vramRing + 0x18u, 0u);
            writeU16(rdram, vramRing + 0x20u, nextEpoch);
            writeU32(rdram, vramRing + 0x1Cu, 0u);
            writeU32(rdram, vramRing + 0x14u, nextIdx);
            const uint32_t nextBase = readU32(rdram, vramRing + 0x04u + (nextIdx << 2));
            writeU32(rdram, vramRing + 0x0Cu, nextBase);
        }

        // Inline 1:1 port of sub_002BAAD0 (DMA buffer headroom check for idx=0, addBytes=32).
        bool dmaCheck0Inline(const uint8_t *rdram, uint32_t dmaBuf, uint32_t addBytes)
        {
            if ((addBytes & 0xFu) != 0u)
                return false;
            const uint32_t base = readU32(rdram, dmaBuf + 0x00u);
            const uint32_t cur = readU32(rdram, dmaBuf + 0x10u);
            const uint32_t cap = readU32(rdram, dmaBuf + 0x18u);
            if ((cap - 0x400u) < (cur - base))
                return false;
            if (addBytes == 0u)
                return true;
            return ((cur + addBytes) - base) <= cap;
        }

        // 0x2841E0(alarmId, ticks, threadId): HSync alarm callback waking the sleeping EE thread.
        void hook2841E0(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
        {
            const uint32_t threadId = getRegU32(ctx, 6);
            call1Arg(0x2A2FF8u, threadId, rdram, ctx, runtime); // iWakeupThread
            finishHookReturn(ctx);
        }

        // 0x284208(hsyncTicks): Sleep current EE thread for ((hsyncTicks << 4) & 0xFFF0) HSyncs.
        // Delegates to guest SetAlarm (0x2A2120) so EeScheduler's MSAE_TARGET_FPS / MSAE_MAX_FPS
        // cadence pacing remains 100% intact.
        void hook284208(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
        {
            const uint32_t rawTicks = getRegU32(ctx, 4);
            const uint32_t tid = callNoArgRet(0x2A2290u, rdram, ctx, runtime); // GetThreadId
            const uint32_t alarmTicks = computeAlarmHsyncTicks(rawTicks);
            call3ArgRet(0x2A2120u, alarmTicks, 0x002841E0u, tid, rdram, ctx, runtime); // SetAlarm
            callNoArg(0x2A22C0u, rdram, ctx, runtime);                                 // SleepThread
            finishHookReturn(ctx);
        }

        // 0x249B80(doPreFlush, fieldFlag, doVsyncWait):
        // Wait for prior VBlank/DMA1(VIF1)/DMA2(GIF), flush GS context, kick final GIF packet,
        // and flip double-buffer pointers.
        void hook249B80(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
        {
            const uint32_t doPreFlush = getRegU32(ctx, 4);
            const uint32_t fieldFlag = getRegU32(ctx, 5);
            const uint32_t doVsyncWait = getRegU32(ctx, 6);

            if (doPreFlush != 0u)
                callNoArg(0x251330u, rdram, ctx, runtime);

            callNoArg(0x251988u, rdram, ctx, runtime);
            call1Arg(0x251A40u, 0u, rdram, ctx, runtime);

            // Wait for VBlank clear flag at 0x32C18C when fieldFlag == 0.
            if (fieldFlag == 0u)
            {
                while (readU32(rdram, 0x0032C18Cu) != 0u && !runtime->isStopRequested())
                {
                    yieldGuestPoll(runtime);
                }
            }

            // Wait for DMA1 (VIF1, 0x10009000) and DMA2 (GIF, 0x1000A000) STR bit (0x100).
            // Must go through runtime->memory().read32() so MSAE_ASYNC_VIF1=1 completion works.
            while ((runtime->memory().read32(0x10009000u) & 0x100u) != 0u && !runtime->isStopRequested())
            {
                yieldGuestPoll(runtime);
            }
            while ((runtime->memory().read32(0x1000A000u) & 0x100u) != 0u && !runtime->isStopRequested())
            {
                yieldGuestPoll(runtime);
            }

            if (runtime->isStopRequested())
            {
                finishHookReturn(ctx);
                return;
            }

            // Check DMA buffer headroom (require >= 32 bytes after 1024-byte safety guard).
            const uint32_t dmaBuf = readU32(rdram, 0x0032C1ECu);
            if (dmaBuf == 0u)
            {
                finishHookReturn(ctx);
                return;
            }

            const uint32_t dmaBase = readU32(rdram, dmaBuf + 0x00u);
            const uint32_t dmaCur = readU32(rdram, dmaBuf + 0x10u);
            const uint32_t dmaCap = readU32(rdram, dmaBuf + 0x18u);
            if (computeDmaBufferAvailBytes(dmaBase, dmaCur, dmaCap) < 32u)
            {
                finishHookReturn(ctx);
                return;
            }

            flushVramRing289E68Inline(rdram, readU32(rdram, 0x0032C1F0u));

            const uint32_t gsCtx = readU32(rdram, 0x0032C1E8u);
            if (gsCtx != 0u)
            {
                const uint32_t clearPtr = readU32(rdram, gsCtx + 0x484u);
                if (clearPtr != 0u)
                    writeU32(rdram, clearPtr, 0u);
            }

            callNoArg(0x10A1A0u, rdram, ctx, runtime);

            if (readU32(rdram, 0x0032C188u) != 0u)
            {
                if (doVsyncWait != 0u)
                    call1Arg(0x28C7A0u, 0u, rdram, ctx, runtime);
                call2Arg(0x284C90u, readU32(rdram, 0x0032C1E4u), fieldFlag, rdram, ctx, runtime);
            }
            else
            {
                call1Arg(0x284BE0u, readU32(rdram, 0x0032C1E4u), rdram, ctx, runtime);
            }

            if (readU32(rdram, 0x0032D754u) != 0u && readU32(rdram, 0x0032D758u) != 0u)
            {
                callNoArg(0x251160u, rdram, ctx, runtime);
                call1Arg(0x2511B8u, 1u, rdram, ctx, runtime);
            }

            call1Arg(0x27FD38u, readU32(rdram, 0x0032C1ECu), rdram, ctx, runtime);
            call1Arg(0x27FC20u, readU32(rdram, 0x0032C1ECu), rdram, ctx, runtime);

            if (readU32(rdram, 0x0032C188u) != 0u)
            {
                call1Arg(0x27FD80u, readU32(rdram, 0x0032C1ECu), rdram, ctx, runtime);
                call2Arg(0x27FC78u, readU32(rdram, 0x0032C1ECu), fieldFlag ^ 1u, rdram, ctx, runtime);
            }

            if (readU32(rdram, 0x0032C198u) != 0u)
            {
                writeU32(rdram, 0x0032C198u, 0u);
            }
            else
            {
                const uint32_t curDmaBuf = readU32(rdram, 0x0032C1ECu);
                const uint32_t curGsCtx = readU32(rdram, 0x0032C1E8u);
                if (curDmaBuf != 0u && curGsCtx != 0u)
                {
                    const uint32_t dstUncached = readU32(rdram, curDmaBuf + 0x10u) | 0x20000000u;
                    copyGuestQword(rdram, dstUncached, curGsCtx + 0x640u);
                    copyGuestQword(rdram, dstUncached + 16u, curGsCtx + 0x650u);
                    writeU32(rdram, curGsCtx + 0x484u, dstUncached + 24u);

                    const uint32_t kickOk = dmaCheck0Inline(rdram, curDmaBuf, 32u) ? 1u : 0u;
                    if (kickOk == 0u)
                    {
                        call1Arg(0x2A4AE0u, 0x0031E9B8u, rdram, ctx, runtime);
                    }
                    else
                    {
                        const uint32_t base = readU32(rdram, curDmaBuf + 0x00u);
                        const uint32_t nextCur = readU32(rdram, curDmaBuf + 0x10u) + 32u;
                        const uint32_t cap = readU32(rdram, curDmaBuf + 0x18u);
                        const uint32_t used = nextCur - base;
                        writeU32(rdram, curDmaBuf + 0x10u, nextCur);
                        if (cap < used)
                        {
                            call1Arg(0x2A4AE0u, 0x0031EA00u, rdram, ctx, runtime);
                            const uint32_t curNow = readU32(rdram, curDmaBuf + 0x10u);
                            const uint32_t baseNow = readU32(rdram, curDmaBuf + 0x00u);
                            const uint32_t capNow = readU32(rdram, curDmaBuf + 0x18u);
                            call3ArgRet(0x2987C8u, 0x0031EA40u, curNow - baseNow, capNow, rdram, ctx, runtime);
                        }
                    }

                    const uint32_t gsCtxNow = readU32(rdram, 0x0032C1E8u);
                    // Inline 1:1 port of sub_002BABF8 (reset GS dirty flags).
                    writeU16(rdram, gsCtxNow + 0x45Cu, 0xFFFFu);
                    writeU32(rdram, gsCtxNow + 0x458u, 0xFFFFFFFFu);

                    const uint16_t flags = readU16(rdram, gsCtxNow + 0x45Eu);
                    writeU16(rdram, gsCtxNow + 0x45Eu, static_cast<uint16_t>(flags | 0x2u));

                    const uint32_t gsCtxPost = readU32(rdram, 0x0032C1E8u);
                    writeU8(rdram, gsCtxPost + 0x545u, 1u);
                    writeU8(rdram, readU32(rdram, 0x0032C1E8u) + 0x546u, 0u);
                    writeU32(rdram, 0x0032C1F8u, 1u);
                }
            }

            // Double-buffer pointer swap.
            const uint32_t nextIdx = flipDoubleBufferIndex(readU32(rdram, 0x0032D990u));
            writeU32(rdram, 0x0032C184u, readU32(rdram, 0x0032C178u));
            writeU32(rdram, 0x0032C17Cu, readU32(rdram, 0x0032C170u + (nextIdx << 2)));
            writeU32(rdram, 0x0032C180u, readU32(rdram, 0x0032C170u + ((nextIdx ^ 1u) << 2)));
            writeU32(rdram, 0x0032D990u, nextIdx);
            call1Arg(0x251328u, nextIdx, rdram, ctx, runtime);

            writeU32(rdram, 0x0032C1E0u, readU32(rdram, 0x0032C1E0u) + 1u);
            writeU32(rdram, 0x0032C18Cu, 1u);

            if (readU32(rdram, 0x0032C190u) == 0u)
                call2Arg(0x249EE8u, 0u, 0u, rdram, ctx, runtime);

            finishHookReturn(ctx);
        }
    } // namespace

    bool isEnabled()
    {
        static const bool enabled = moduleToggleEnabled("MSAE_DECOMP_FRAMEPACING");
        return enabled;
    }

    uint32_t computeAlarmHsyncTicks(uint32_t rawTicks)
    {
        return (rawTicks << 4) & 0xFFF0u;
    }

    uint32_t computeDmaBufferAvailBytes(uint32_t baseAddr, uint32_t curAddr, uint32_t capBytes)
    {
        const uint32_t reserved = (curAddr - baseAddr) + 1024u;
        const uint32_t avail = capBytes - reserved;
        return ((avail & 0xF0000000u) != 0u) ? 0u : avail;
    }

    uint32_t flipDoubleBufferIndex(uint32_t currentIdx)
    {
        return (currentIdx + 1u) & 1u;
    }

    void installHooks(PS2Runtime &runtime)
    {
        if (!isEnabled())
            return;

        if (subToggleEnabled("MSAE_DECOMP_FRAMEPACING_ALARM", true))
        {
            if (runtime.hasFunction(0x2841E0u))
            {
                runtime.replaceFunction(0x2841E0u, hook2841E0);
            }
            if (runtime.hasFunction(0x284208u))
            {
                runtime.replaceFunction(0x284208u, hook284208);
            }
        }
        if (subToggleEnabled("MSAE_DECOMP_FRAMEPACING_SYNC", true) && runtime.hasFunction(0x249B80u))
        {
            runtime.replaceFunction(0x249B80u, hook249B80);
        }
    }
} // namespace msae::decomp::framepacing
