#include "msae_music_stream.h"
#include "msae_decomp_common.h"

#include <cstring>

namespace msae::decomp::music
{
    namespace
    {
        PS2Runtime::RecompiledFunction g_orig12FDB8 = nullptr;
        PS2Runtime::RecompiledFunction g_orig241778 = nullptr;
        PS2Runtime::RecompiledFunction g_orig241848 = nullptr;
        PS2Runtime::RecompiledFunction g_orig241EA8 = nullptr;
        PS2Runtime::RecompiledFunction g_orig1083F0 = nullptr;

        StreamWaitBoundState g_waitTracker{};
        bool g_hook241EA8Active = false;

        void callNoArg(uint32_t addr, uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
        {
            R5900Context sub = *ctx;
            callGuestAddress(addr, rdram, &sub, runtime);
        }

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

        uint32_t call2ArgRet(uint32_t addr, uint32_t a0, uint32_t a1, uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
        {
            R5900Context sub = *ctx;
            setRegU32(&sub, 4, a0);
            setRegU32(&sub, 5, a1);
            callGuestAddress(addr, rdram, &sub, runtime);
            return getRegU32(&sub, 2);
        }

        // 0x241EA8: Check whether stream object is in state==1 (pre-buffering),
        // preserving main.cpp's 8-poll safety bound against IOP stall.
        uint32_t run241EA8Body(uint8_t *rdram, uint32_t streamObj)
        {
            if (streamObj == 0u)
                return 0u;
            const uint32_t normObj = streamObj & kRdramMask;
            uint32_t state = readU32(rdram, normObj + 0x14u);
            const uint32_t ret = checkPrebufferingBounded(normObj, state, g_waitTracker);
            writeU32(rdram, normObj + 0x14u, state);
            return ret;
        }

        uint32_t checkStreamPrebuffering(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime, uint32_t streamObj)
        {
            if (g_hook241EA8Active)
                return run241EA8Body(rdram, streamObj);
            // Delegate through 0x241EA8 so main.cpp::boundedStreamWaitCheck stays authoritative
            // when MSAE_DECOMP_MUSIC_WAIT=0.
            return call1ArgRet(0x241EA8u, streamObj, rdram, ctx, runtime);
        }

        void hook241EA8(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
        {
            (void)runtime;
            setReturnU32(ctx, run241EA8Body(rdram, getRegU32(ctx, 4)));
            finishHookReturn(ctx);
        }

        // 0x241848: MultiStream stereo stream command pump.
        void run241848Body(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime, uint32_t streamObj)
        {
            if (streamObj == 0u)
                return;
            const int32_t leftId = readS32(rdram, streamObj + 0x0Cu);
            if (leftId < 0)
                return;
            const int32_t rightId = readS32(rdram, streamObj + 0x10u);
            if (rightId < 0)
                return;

            const uint32_t savedSp = getRegU32(ctx, 29);
            const uint32_t frameBase = savedSp - 0xD0u; // 208 bytes, matching MIPS 0x241848
            const uint32_t infoL = frameBase + 0x10u;   // 0x50 bytes
            const uint32_t infoR = frameBase + 0x60u;   // 0x50 bytes

            auto callSub = [&](uint32_t addr, uint32_t a0, uint32_t a1 = 0u, uint32_t a2 = 0u,
                               uint32_t a3 = 0u, uint32_t t0 = 0u, uint32_t t1 = 0u,
                               uint32_t t2 = 0u, uint32_t t3 = 0u) -> uint32_t
            {
                R5900Context sub = *ctx;
                setRegU32(&sub, 29, frameBase);
                setRegU32(&sub, 4, a0);
                setRegU32(&sub, 5, a1);
                setRegU32(&sub, 6, a2);
                setRegU32(&sub, 7, a3);
                setRegU32(&sub, 8, t0);
                setRegU32(&sub, 9, t1);
                setRegU32(&sub, 10, t2);
                setRegU32(&sub, 11, t3);
                callGuestAddress(addr, rdram, &sub, runtime);
                return getRegU32(&sub, 2);
            };

            callSub(0x257D30u, static_cast<uint32_t>(leftId), infoL);
            callSub(0x257D30u, static_cast<uint32_t>(rightId), infoR);

            const uint32_t cmd = readU32(rdram, streamObj + 0x18u);
            switch (cmd)
            {
            case 1u: // Start pre-buffering stereo L+R streams
            {
                const uint32_t voiceL = callSub(0x256DD8u, 0x2Cu, 0x2Fu);
                const uint32_t pitch = callSub(0x257478u, 0xAC44u);
                const uint32_t loopFlag = (readU32(rdram, streamObj + 0x04u) == 0u) ? 1u : 0u;
                writeU32(rdram, frameBase + 0x00u, 0u); // 9th stack arg
                callSub(0x255720u, 1u, readU32(rdram, streamObj + 0x0Cu), voiceL, 0u, 0u, pitch, loopFlag, 0u);
                callSub(0x2578D8u, readU32(rdram, streamObj + 0x0Cu), 0u, 0x8000u);
                callSub(0x2572F8u, voiceL);
                if (readU32(rdram, streamObj + 0x08u) != 0u)
                {
                    callSub(0x257AB8u, 0u, readU32(rdram, streamObj + 0x1Cu));
                }

                const uint32_t voiceR = callSub(0x256DD8u, 0x2Cu, 0x2Fu);
                callSub(0x257960u, readU32(rdram, streamObj + 0x10u), readU32(rdram, streamObj + 0x0Cu),
                        voiceR, 1u, 0u, 0u, 0xD010u);
                callSub(0x2572F8u, voiceR);
                if (readU32(rdram, streamObj + 0x08u) != 0u)
                {
                    callSub(0x257AB8u, 1u, readU32(rdram, streamObj + 0x1Cu));
                }
                callSub(0x257CC0u, readU32(rdram, streamObj + 0x10u));
                callSub(0x257CC0u, readU32(rdram, streamObj + 0x0Cu));
                writeU32(rdram, streamObj + 0x14u, 1u);
                break;
            }
            case 2u: // Unmute / begin audible playback
                callSub(0x257C58u, readU32(rdram, streamObj + 0x0Cu));
                callSub(0x257C58u, readU32(rdram, streamObj + 0x10u));
                writeU32(rdram, streamObj + 0x14u, 3u);
                break;
            case 3u: // Pause
            {
                const uint32_t chR = readU8(rdram, infoR + 0x13u);
                const uint32_t chL = readU8(rdram, infoL + 0x13u);
                callSub(0x258738u, chR, chR);
                callSub(0x258738u, chL, chL);
                writeU32(rdram, streamObj + 0x14u, 4u);
                break;
            }
            case 4u: // Resume
            {
                const uint32_t chR = readU8(rdram, infoR + 0x13u);
                const uint32_t chL = readU8(rdram, infoL + 0x13u);
                callSub(0x2587D0u, chR, chR);
                callSub(0x2587D0u, chL, chL);
                writeU32(rdram, streamObj + 0x14u, 3u);
                break;
            }
            case 5u: // Stop
                callSub(0x255C98u, readU32(rdram, streamObj + 0x10u));
                callSub(0x255C98u, readU32(rdram, streamObj + 0x0Cu));
                writeU32(rdram, streamObj + 0x14u, 5u);
                break;
            default:
                break;
            }

            // Sync stereo volume (0x241AB8)
            callSub(0x241AB8u, streamObj);

            const uint32_t curState = readU32(rdram, streamObj + 0x14u);
            if (curState == 1u)
            {
                callSub(0x256DB8u, 0u);
                if (readU8(rdram, infoL + 0x12u) == 1u && readU8(rdram, infoR + 0x12u) == 1u)
                {
                    writeU32(rdram, streamObj + 0x14u, 2u);
                }
                const uint32_t ev = callSub(0x258680u, 0u);
                callSub(0x255DC8u, ev, 0u);
                callSub(0x258118u, 0u);
                writeU32(rdram, streamObj + 0x18u, 0u);
            }
            else if (curState == 3u)
            {
                const uint32_t chL = readU8(rdram, infoL + 0x13u);
                if (callSub(0x2584E0u, chL) != 0u)
                {
                    callSub(0x255C98u, readU32(rdram, streamObj + 0x10u));
                    callSub(0x255C98u, readU32(rdram, streamObj + 0x0Cu));
                    writeU32(rdram, streamObj + 0x14u, 5u);
                }
                const uint32_t ev = callSub(0x258680u, 0u);
                callSub(0x255DC8u, ev, 0u);
                callSub(0x258118u, 0u);
                writeU32(rdram, streamObj + 0x18u, 0u);
            }
            else
            {
                writeU32(rdram, streamObj + 0x18u, 0u);
            }
        }

        void hook241848(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
        {
            if (shouldFallbackToGuestOnCrossThreadNest(runtime) && g_orig241848)
            {
                g_orig241848(rdram, ctx, runtime);
                return;
            }
            run241848Body(rdram, ctx, runtime, getRegU32(ctx, 4));
            finishHookReturn(ctx);
        }

        // 0x241778: Blocking MultiStream pre-buffer wait pump.
        void hook241778(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
        {
            if (shouldFallbackToGuestOnCrossThreadNest(runtime) && g_orig241778)
            {
                g_orig241778(rdram, ctx, runtime);
                return;
            }

            const uint32_t streamObj = getRegU32(ctx, 4);
            R5900Context frameCtx = *ctx;
            setRegU32(&frameCtx, 29, getRegU32(ctx, 29) - 0x10u);

            callNoArg(0x258410u, rdram, &frameCtx, runtime);
            run241848Body(rdram, &frameCtx, runtime, streamObj);
            call1ArgRet(0x256F70u, 0u, rdram, &frameCtx, runtime);
            callNoArg(0x2583B8u, rdram, &frameCtx, runtime);

            while (!runtime || !runtime->isStopRequested())
            {
                while (callNoArgRet(0x2583D8u, rdram, &frameCtx, runtime) == 0u)
                {
                    if (runtime && runtime->isStopRequested())
                        break;
                    // Cooperatively yield to EeScheduler on every poll so IOP/DMA/VBlank
                    // events and peer EE threads can advance the MultiStream tick at 0x336080.
                    yieldGuestPoll(runtime);
                }
                if (runtime && runtime->isStopRequested())
                    break;
                if (checkStreamPrebuffering(rdram, &frameCtx, runtime, streamObj) == 0u)
                    break;
                run241848Body(rdram, &frameCtx, runtime, streamObj);
                call1ArgRet(0x256F70u, 0u, rdram, &frameCtx, runtime);
            }

            callNoArg(0x258450u, rdram, &frameCtx, runtime);
            call1ArgRet(0x256F70u, 0u, rdram, &frameCtx, runtime);
            finishHookReturn(ctx);
        }

        // 0x12FDB8: 6-state MultiStream music playback state machine.
        void hook12FDB8(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
        {
            if (shouldFallbackToGuestOnCrossThreadNest(runtime) && g_orig12FDB8)
            {
                g_orig12FDB8(rdram, ctx, runtime);
                return;
            }

            const uint32_t savedSp = getRegU32(ctx, 29);
            const uint32_t frame = savedSp - 0x120u; // 288 bytes, matching MIPS 0x12FDB8
            R5900Context frameCtx = *ctx;
            setRegU32(&frameCtx, 29, frame);

            // Step fade envelope first (0x1301B8).
            callNoArg(0x1301B8u, rdram, &frameCtx, runtime);

            const uint32_t state = readU32(rdram, 0x327CA0u);
            switch (state)
            {
            case 0u: // Idle / Playing
            {
                const int32_t active = readS32(rdram, 0x327CA4u);
                if (active < 0)
                    break;
                const uint32_t pool = readU32(rdram, 0x330648u);
                if (pool == 0u)
                    break;
                const uint32_t streamAddr = pool + (static_cast<uint32_t>(active) << 5);
                if (call1ArgRet(0x241EB8u, streamAddr, rdram, &frameCtx, runtime) != 0u)
                {
                    writeU32(rdram, 0x327CA0u, 3u);
                }
                else
                {
                    const uint32_t curActive = readU32(rdram, 0x327CA4u);
                    const uint32_t curPool = readU32(rdram, 0x330648u);
                    const uint32_t curStream = curPool + (curActive << 5);
                    if (curPool != 0u && call1ArgRet(0x241EC8u, curStream, rdram, &frameCtx, runtime) != 0u)
                    {
                        writeU32(rdram, 0x327CA0u, 3u);
                    }
                }
                if (readU32(rdram, 0x32D588u) != 0u && readU32(rdram, 0x32D50Cu) == 0u)
                {
                    writeU32(rdram, 0x327CA0u, 2u);
                }
                break;
            }
            case 1u: // Track switch requested
            {
                const int32_t active = readS32(rdram, 0x327CA4u);
                writeU32(rdram, 0x327CA0u, nextStateOnSwitchRequest(active));
                break;
            }
            case 2u: // Issue stop command on active stream
            {
                const int32_t active = readS32(rdram, 0x327CA4u);
                if (active >= 0)
                {
                    const uint32_t pool = readU32(rdram, 0x330648u);
                    if (pool != 0u)
                        call2ArgRet(0x241D58u, pool + (static_cast<uint32_t>(active) << 5), 0u, rdram, &frameCtx, runtime);
                }
                writeU32(rdram, 0x327CA0u, 3u);
                break;
            }
            case 3u: // Close/release active stream handle
            {
                const int32_t active = readS32(rdram, 0x327CA4u);
                if (active >= 0)
                {
                    call1ArgRet(0x241CF8u, static_cast<uint32_t>(active), rdram, &frameCtx, runtime);
                    writeS32(rdram, 0x327CA4u, -1);
                }
                if (readU32(rdram, 0x32D588u) != 0u)
                    writeU32(rdram, 0x327CA0u, 0u);
                else
                    writeU32(rdram, 0x327CA0u, 4u);
                break;
            }
            case 4u: // Select next track and open MultiStream handle
            {
                if (readU32(rdram, 0x32D588u) != 0u)
                {
                    writeU32(rdram, 0x327CA0u, 0u);
                    break;
                }

                const uint32_t pathBuf = frame + 0x00u;
                const uint32_t trackNameSlot = frame + 0x100u;
                const uint32_t isCustomSlot = frame + 0x104u;
                writeU32(rdram, isCustomSlot, 0u);

                const int32_t reqIdx = readS32(rdram, 0x327CACu);
                if (reqIdx >= 0)
                {
                    R5900Context sub = frameCtx;
                    setRegU32(&sub, 4, static_cast<uint32_t>(reqIdx));
                    setRegU32(&sub, 5, trackNameSlot);
                    setRegU32(&sub, 6, isCustomSlot);
                    callGuestAddress(0x108FC8u, rdram, &sub, runtime);
                    writeS32(rdram, 0x327CACu, -1);
                }
                else
                {
                    R5900Context sub = frameCtx;
                    setRegU32(&sub, 4, trackNameSlot);
                    setRegU32(&sub, 5, isCustomSlot);
                    callGuestAddress(0x109068u, rdram, &sub, runtime);
                }

                const uint32_t trackNamePtr = readU32(rdram, trackNameSlot);
                if (trackNamePtr == 0u)
                {
                    writeU32(rdram, 0x327CA0u, 0u);
                    break;
                }

                uint32_t openMode = 2u;
                uint32_t pakPtr = 0u;
                if (readU32(rdram, isCustomSlot) != 0u)
                {
                    std::memcpy(rdram + (pathBuf & kRdramMask), rdram + 0x327CB0u, 7u); // "MUSIC\"
                    R5900Context sub = frameCtx;
                    setRegU32(&sub, 4, pathBuf);
                    setRegU32(&sub, 5, trackNamePtr);
                    callGuestAddress(0x297C04u, rdram, &sub, runtime); // strcat
                    openMode = 3u;
                    pakPtr = 0u;
                }
                else
                {
                    std::memcpy(rdram + (pathBuf & kRdramMask), rdram + 0x2EBD18u, 13u); // "Audio\Music\"
                    R5900Context sub = frameCtx;
                    setRegU32(&sub, 4, pathBuf);
                    setRegU32(&sub, 5, trackNamePtr);
                    callGuestAddress(0x297C04u, rdram, &sub, runtime); // strcat
                    openMode = 2u;
                    pakPtr = readU32(rdram, 0x345008u);
                }

                int32_t newHandle = -1;
                {
                    R5900Context sub = frameCtx;
                    setRegU32(&sub, 4, pathBuf);
                    setRegU32(&sub, 5, openMode);
                    setRegU32(&sub, 6, pakPtr);
                    setRegU32(&sub, 7, 0u);
                    setRegU32(&sub, 8, 0u);
                    setRegU32(&sub, 9, 0u);
                    callGuestAddress(0x241B88u, rdram, &sub, runtime);
                    newHandle = static_cast<int32_t>(getRegU32(&sub, 2));
                }

                writeS32(rdram, 0x327CA8u, newHandle);
                writeU32(rdram, 0x327CA0u, (newHandle < 0) ? 0u : 5u);
                break;
            }
            case 5u: // Poll pre-buffer completion and promote pending -> active
            {
                const uint32_t pending = readU32(rdram, 0x327CA8u);
                const uint32_t pool = readU32(rdram, 0x330648u);
                if (pool == 0u)
                {
                    writeU32(rdram, 0x327CA0u, 0u);
                    break;
                }
                const uint32_t streamAddr = pool + (pending << 5);
                if (checkStreamPrebuffering(rdram, &frameCtx, runtime, streamAddr) != 0u)
                    break;

                const uint32_t promoted = readU32(rdram, 0x327CA8u);
                writeU32(rdram, 0x327CA4u, promoted);
                writeS32(rdram, 0x327CA8u, -1);

                if (readU32(rdram, 0x32D588u) == 0u)
                {
                    const uint32_t profile = readU32(rdram, 0x32692Cu);
                    if (profile != 0u)
                    {
                        const uint32_t volInt = readU32(rdram, profile + 0x28A4u);
                        const float volF = u32ToF32Exact(volInt) * bitsToF32(0x3DCCCCCDu); // 0.1f

                        R5900Context sub = frameCtx;
                        sub.f[12] = volF;
                        callGuestAddress(0x12DEC8u, rdram, &sub, runtime);
                    }
                    const uint32_t active = readU32(rdram, 0x327CA4u);
                    const uint32_t activePool = readU32(rdram, 0x330648u);
                    if (activePool != 0u)
                    {
                        const uint32_t activeStream = activePool + (active << 5);
                        call1ArgRet(0x241D48u, activeStream, rdram, &frameCtx, runtime);
                    }
                }
                writeU32(rdram, 0x327CA0u, 0u);
                break;
            }
            default:
                break;
            }

            finishHookReturn(ctx);
        }

        // 0x1083F0 (enclosing 0x108498): Profile init & UMDMusic.PS2_MUSICLIST_MAIN loader.
        void hook1083F0(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
        {
            if (shouldFallbackToGuestOnCrossThreadNest(runtime) && g_orig1083F0)
            {
                g_orig1083F0(rdram, ctx, runtime);
                return;
            }

            R5900Context frameCtx = *ctx;
            setRegU32(&frameCtx, 29, getRegU32(ctx, 29) - 0x30u);

            writeU32(rdram, 0x326928u, 0u);
            writeU32(rdram, 0x32692Cu, 0u);
            callNoArg(0x108918u, rdram, &frameCtx, runtime);

            writeU32(rdram, 0x326928u, 0x2AF8u);
            const uint32_t heapObj = readU32(rdram, 0x32BEACu);
            const uint32_t profileMem = call2ArgRet(0x232FF0u, heapObj, 0x2AF8u, rdram, &frameCtx, runtime);
            writeU32(rdram, 0x32692Cu, profileMem);
            call1ArgRet(0x113A20u, profileMem, rdram, &frameCtx, runtime);

            const uint32_t profile = readU32(rdram, 0x32692Cu);
            if (profile != 0u)
            {
                writeU32(rdram, profile + 0x28B0u, 0u);
                call1ArgRet(0x139F00u, readU32(rdram, profile + 0x28D4u), rdram, &frameCtx, runtime);
            }

            const uint32_t tmpBuf = call1ArgRet(0x25BDC0u, 0u, rdram, &frameCtx, runtime);
            const uint32_t langByte = call1ArgRet(0x108CF8u, tmpBuf, rdram, &frameCtx, runtime);
            writeU8(rdram, 0x32D404u, static_cast<uint8_t>(langByte));
            call1ArgRet(0x25BDC8u, tmpBuf, rdram, &frameCtx, runtime);

            // Load "Audio\Music\UMDMusic.PS2_MUSICLIST_MAIN" (0x2DE798)
            uint32_t musicListPtr = 0u;
            {
                R5900Context sub = frameCtx;
                setRegU32(&sub, 4, 0x002DE798u);
                setRegU32(&sub, 5, 0u);
                setRegU32(&sub, 6, 0x8000u);
                setRegU32(&sub, 7, 0u);
                setRegU32(&sub, 8, 0u);
                setRegU32(&sub, 9, 0u);
                setRegU32(&sub, 10, 0u);
                setRegU32(&sub, 11, 0u);
                callGuestAddress(0x1127C8u, rdram, &sub, runtime);
                musicListPtr = getRegU32(&sub, 2);
            }
            writeU32(rdram, 0x32D408u, musicListPtr);
            call1ArgRet(0x10BB08u, musicListPtr, rdram, &frameCtx, runtime);

            const uint32_t profileAfter = readU32(rdram, 0x32692Cu);
            if (profileAfter != 0u)
                writeU32(rdram, profileAfter + 0x290Cu, 0u);
            callNoArg(0x108FA0u, rdram, &frameCtx, runtime);

            // Populate default rider/livery strings & availability flags
            call2ArgRet(0x298020u, 0x003450A0u, 0x002DE7C0u, rdram, &frameCtx, runtime); // "FemaleMotorcross"
            writeU32(rdram, 0x32D410u, 1u);
            call2ArgRet(0x298020u, 0x00345120u, 0x002DE7D8u, rdram, &frameCtx, runtime); // "Player01"
            writeU32(rdram, 0x32D418u, 1u);
            call2ArgRet(0x298020u, 0x003451A0u, 0x002DE7E8u, rdram, &frameCtx, runtime); // "FMX_Player_Liv01"
            writeU32(rdram, 0x32D420u, 1u);
            call2ArgRet(0x298020u, 0x003450E0u, 0x002DE800u, rdram, &frameCtx, runtime); // "MaleMotorcross"
            writeU32(rdram, 0x32D414u, 1u);
            call2ArgRet(0x298020u, 0x00345160u, 0x002DE7D8u, rdram, &frameCtx, runtime); // "Player01"
            writeU32(rdram, 0x32D41Cu, 1u);
            call2ArgRet(0x298020u, 0x003451E0u, 0x002DE810u, rdram, &frameCtx, runtime); // "MMX_Player_Liv07"
            writeU32(rdram, 0x32D424u, 1u);

            finishHookReturn(ctx);
        }
    } // namespace

    bool isEnabled()
    {
        static const bool enabled = moduleToggleEnabled("MSAE_DECOMP_MUSIC");
        return enabled;
    }

    uint32_t checkPrebufferingBounded(uint32_t objAddr, uint32_t &inOutState, StreamWaitBoundState &tracker)
    {
        if (inOutState == 1u)
        {
            if (objAddr == tracker.lastObj)
            {
                ++tracker.pollCount;
            }
            else
            {
                tracker.lastObj = objAddr;
                tracker.pollCount = 1u;
            }
            if (tracker.pollCount >= 8u)
            {
                inOutState = 2u;
                tracker.pollCount = 0u;
                return 0u;
            }
            return 1u;
        }
        tracker.pollCount = 0u;
        return 0u;
    }

    void resetWaitBoundTracker()
    {
        g_waitTracker = StreamWaitBoundState{};
    }

    uint32_t nextStateOnSwitchRequest(int32_t activeHandle)
    {
        return (activeHandle >= 0) ? 2u : 4u;
    }

    void installHooks(PS2Runtime &runtime)
    {
        if (!isEnabled())
            return;

        const bool fsmEnabled = subToggleEnabled("MSAE_DECOMP_MUSIC_FSM", true);
        const bool pumpEnabled = subToggleEnabled("MSAE_DECOMP_MUSIC_PUMP", true);
        const bool waitEnabled = subToggleEnabled("MSAE_DECOMP_MUSIC_WAIT", true);
        const bool loaderEnabled = subToggleEnabled("MSAE_DECOMP_MUSIC_LOADER", true);

        g_hook241EA8Active = false;

        if (fsmEnabled)
        {
            g_orig12FDB8 = runtime.hasFunction(0x12FDB8u) ? runtime.lookupFunction(0x12FDB8u) : nullptr;
            if (g_orig12FDB8)
                runtime.replaceFunction(0x12FDB8u, hook12FDB8);
        }

        if (pumpEnabled)
        {
            g_orig241778 = runtime.hasFunction(0x241778u) ? runtime.lookupFunction(0x241778u) : nullptr;
            g_orig241848 = runtime.hasFunction(0x241848u) ? runtime.lookupFunction(0x241848u) : nullptr;
            if (g_orig241778)
                runtime.replaceFunction(0x241778u, hook241778);
            if (g_orig241848)
                runtime.replaceFunction(0x241848u, hook241848);
        }

        if (waitEnabled)
        {
            g_orig241EA8 = runtime.hasFunction(0x241EA8u) ? runtime.lookupFunction(0x241EA8u) : nullptr;
            // Always preserve 0x241EA8 bounded wait behavior when music wait hook is enabled.
            if (runtime.replaceFunction(0x241EA8u, hook241EA8))
                g_hook241EA8Active = true;
        }

        if (loaderEnabled)
        {
            g_orig1083F0 = runtime.hasFunction(0x1083F0u) ? runtime.lookupFunction(0x1083F0u) : nullptr;
            if (g_orig1083F0)
                runtime.replaceFunction(0x1083F0u, hook1083F0);
        }
    }
} // namespace msae::decomp::music
