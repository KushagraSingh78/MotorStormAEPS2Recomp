#include "msae_music_stream.h"
#include "msae_custom_music.h"
#include "msae_decomp_common.h"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <mutex>
#include <vector>

namespace msae::decomp::music
{
    namespace
    {
        PS2Runtime::RecompiledFunction g_orig12FDB8 = nullptr;
        PS2Runtime::RecompiledFunction g_orig12FD58 = nullptr;
        PS2Runtime::RecompiledFunction g_orig12FD88 = nullptr;
        PS2Runtime::RecompiledFunction g_orig241778 = nullptr;
        PS2Runtime::RecompiledFunction g_orig241848 = nullptr;
        PS2Runtime::RecompiledFunction g_orig241EA8 = nullptr;
        PS2Runtime::RecompiledFunction g_orig1083F0 = nullptr;
        PS2Runtime::RecompiledFunction g_orig10BB90 = nullptr;

        StreamWaitBoundState g_waitTracker{};
        bool g_hook241EA8Active = false;

        struct CachedTrack
        {
            std::string field0;
            std::string field1;
            std::string filename;
        };

        std::mutex g_trackCacheMutex;
        std::vector<CachedTrack> g_cachedTracks;
        bool g_loggedCacheOnce = false;
        std::atomic<bool> g_pauseMenuOpen{false};
        std::atomic<bool> g_pausePreviewActive{false};
        std::atomic<int32_t> g_pendingTrackIdx{-1};
        std::atomic<int32_t> g_activeCustomIdx{-1};
        bool g_customOnlyMode = false;
        int32_t g_nextAutoCustomIdx = 0;
        uint32_t g_mixCounter = 0u;

        std::string readGuestAscii(const uint8_t *rdram, uint32_t ptr, size_t maxLen = 128u)
        {
            if (!rdram || ptr == 0u)
                return {};
            const uint32_t addr = ptr & kRdramMask;
            if (addr >= PS2_RAM_SIZE)
                return {};
            std::string out;
            out.reserve(32u);
            const size_t limit = std::min<size_t>(maxLen, PS2_RAM_SIZE - addr);
            for (size_t i = 0; i < limit; ++i)
            {
                const uint8_t ch = rdram[addr + i];
                if (ch == 0u)
                    break;
                if (ch >= 0x20u && ch < 0x7Fu)
                    out.push_back(static_cast<char>(ch));
            }
            return out;
        }

        std::string prettifyFilename(const std::string &fn)
        {
            if (fn.empty())
                return {};
            size_t start = fn.find_last_of("\\/");
            start = (start == std::string::npos) ? 0u : (start + 1u);
            size_t end = fn.find_last_of('.');
            if (end == std::string::npos || end <= start)
                end = fn.size();
            std::string s = fn.substr(start, end - start);
            for (char &c : s)
            {
                if (c == '_')
                    c = ' ';
            }
            return s;
        }

        void cacheMusicList(const uint8_t *rdram, uint32_t musicListPtr)
        {
            if (!rdram || musicListPtr == 0u)
                return;
            const int32_t rawCount = readS32(rdram, musicListPtr + 0x08u);
            if (rawCount <= 0)
                return;
            const int32_t count = std::min<int32_t>(rawCount, 128);
            const uint32_t fileArr = readU32(rdram, musicListPtr + 0x00u);
            const uint32_t dataArr = readU32(rdram, musicListPtr + 0x04u);

            std::vector<CachedTrack> next;
            next.reserve(static_cast<size_t>(count));
            for (int32_t i = 0; i < count; ++i)
            {
                CachedTrack entry;
                if (fileArr != 0u)
                {
                    entry.filename = readGuestAscii(rdram, readU32(rdram, fileArr + static_cast<uint32_t>(i) * 4u));
                }
                if (dataArr != 0u)
                {
                    entry.field0 = readGuestAscii(rdram, readU32(rdram, dataArr + static_cast<uint32_t>(i) * 8u + 0u));
                    entry.field1 = readGuestAscii(rdram, readU32(rdram, dataArr + static_cast<uint32_t>(i) * 8u + 4u));
                }
                next.push_back(std::move(entry));
            }

            std::lock_guard<std::mutex> lock(g_trackCacheMutex);
            g_cachedTracks = std::move(next);
            if (!g_loggedCacheOnce && !g_cachedTracks.empty())
            {
                g_loggedCacheOnce = true;
                std::fprintf(stderr, "[msae][music] cached %zu tracks:\n", g_cachedTracks.size());
                const size_t preview = std::min<size_t>(3u, g_cachedTracks.size());
                for (size_t i = 0; i < preview; ++i)
                {
                    std::fprintf(stderr, "  [%zu] f0='%s' f1='%s' file='%s'\n",
                                 i,
                                 g_cachedTracks[i].field0.c_str(),
                                 g_cachedTracks[i].field1.c_str(),
                                 g_cachedTracks[i].filename.c_str());
                }
            }
        }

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

        void stopNativeMusicStream(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
        {
            const int32_t active = readS32(rdram, 0x327CA4u);
            if (active >= 0)
            {
                const uint32_t pool = readU32(rdram, 0x330648u);
                if (pool != 0u)
                {
                    call2ArgRet(0x241D58u, pool + (static_cast<uint32_t>(active) << 5), 0u, rdram, ctx, runtime);
                }
                call1ArgRet(0x241CF8u, static_cast<uint32_t>(active), rdram, ctx, runtime);
                writeS32(rdram, 0x327CA4u, -1);
            }
            writeS32(rdram, 0x327CA8u, -1);
            writeS32(rdram, 0x327CACu, -1);
            writeU32(rdram, 0x327CA0u, 0u);
        }

        float customMusicMixScale()
        {
            static const float s_scale = []() {
                if (const char *env = std::getenv("MSAE_CUSTOM_MUSIC_GAIN"))
                {
                    char *end = nullptr;
                    const float parsed = std::strtof(env, &end);
                    if (end != env && std::isfinite(parsed))
                        return std::clamp(parsed, 0.0f, 2.0f);
                }
                return 0.50f;
            }();
            return s_scale;
        }

        float computeCustomMusicVolume(float gameVol32D584,
                                       uint32_t mutedFlag32D588,
                                       uint32_t fadeActive32D50C,
                                       float mixScale)
        {
            if (mutedFlag32D588 != 0u && fadeActive32D50C == 0u)
                return 0.0f;
            if (!std::isfinite(gameVol32D584) || gameVol32D584 <= 0.0f)
                return 0.0f;
            return std::clamp(gameVol32D584 * mixScale, 0.0f, 1.0f);
        }

        void syncCustomMusicVolume(const uint8_t *rdram)
        {
            const float gameVol = readF32(rdram, 0x32D584u);
            const uint32_t mutedFlag = readU32(rdram, 0x32D588u);
            const uint32_t fadeActive = readU32(rdram, 0x32D50Cu);
            custom_music::setVolume(computeCustomMusicVolume(gameVol, mutedFlag, fadeActive, customMusicMixScale()));
        }

        int32_t getBuiltInTrackCount(const uint8_t *rdram)
        {
            const uint32_t musicListPtr = readU32(rdram, 0x32D408u);
            int32_t totalTracks = (musicListPtr != 0u) ? readS32(rdram, musicListPtr + 0x08u) : 0;
            if (totalTracks <= 0)
            {
                std::lock_guard<std::mutex> lock(g_trackCacheMutex);
                totalTracks = static_cast<int32_t>(g_cachedTracks.size());
            }
            return totalTracks;
        }

        bool startCustomTrackIndex(int32_t customIdx, uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
        {
            if (customIdx < 0 || static_cast<size_t>(customIdx) >= custom_music::trackCount())
                return false;
            stopNativeMusicStream(rdram, ctx, runtime);
            g_pendingTrackIdx.store(-1, std::memory_order_release);
            g_activeCustomIdx.store(customIdx, std::memory_order_release);

            // Initialize game music volume via 0x12DEC8 only in the pre-first-call startup state
            // (never during a car wreck where 0x327B7C == 0.0f or a fade envelope is active).
            const uint32_t profile = readU32(rdram, 0x32692Cu);
            if (profile != 0u &&
                readU32(rdram, 0x32D588u) == 0u &&
                readU32(rdram, 0x32D50Cu) == 0u &&
                readU32(rdram, 0x32D570u) == 0u &&
                readU32(rdram, 0x32D574u) == 0u &&
                readF32(rdram, 0x32D584u) <= 0.0f &&
                readF32(rdram, 0x327B7Cu) > 0.0f)
            {
                const uint32_t volInt = readU32(rdram, profile + 0x28A4u);
                const float volF = u32ToF32Exact(volInt) * bitsToF32(0x3DCCCCCDu); // 0.1f
                R5900Context sub = *ctx;
                sub.f[12] = volF;
                callGuestAddress(0x12DEC8u, rdram, &sub, runtime);
            }

            syncCustomMusicVolume(rdram);
            if (!custom_music::playTrack(static_cast<size_t>(customIdx)))
            {
                g_activeCustomIdx.store(-1, std::memory_order_release);
                return false;
            }
            return true;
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

            const int32_t customCount = static_cast<int32_t>(custom_music::trackCount());
            if (!diffVerifyEnabled() && customCount > 0)
            {
                syncCustomMusicVolume(rdram);
                const int32_t activeCustom = g_activeCustomIdx.load(std::memory_order_acquire);
                if (activeCustom >= 0)
                {
                    if (readU32(rdram, 0x32D588u) != 0u && readU32(rdram, 0x32D50Cu) == 0u)
                    {
                        custom_music::stop();
                        g_activeCustomIdx.store(-1, std::memory_order_release);
                    }
                    else if (custom_music::consumeFinished())
                    {
                        stepTrack(rdram, &frameCtx, runtime, 1);
                    }
                    else if (readU32(rdram, 0x327CA0u) != 0u)
                    {
                        if (g_customOnlyMode)
                        {
                            const int32_t nextC = g_nextAutoCustomIdx % customCount;
                            g_nextAutoCustomIdx = (nextC + 1) % customCount;
                            startCustomTrackIndex(nextC, rdram, &frameCtx, runtime);
                        }
                        else
                        {
                            custom_music::stop();
                            g_activeCustomIdx.store(-1, std::memory_order_release);
                        }
                    }
                    if (g_activeCustomIdx.load(std::memory_order_acquire) >= 0)
                    {
                        finishHookReturn(ctx);
                        return;
                    }
                }
            }

            const uint32_t state = readU32(rdram, 0x327CA0u);
            if (!diffVerifyEnabled() && state == 4u && readU32(rdram, 0x32D588u) == 0u && customCount > 0)
            {
                const int32_t builtInCount = std::max<int32_t>(getBuiltInTrackCount(rdram), 1);
                const int32_t reqIdx = readS32(rdram, 0x327CACu);
                bool pickCustom = g_customOnlyMode;
                if (!pickCustom && reqIdx < 0)
                {
                    ++g_mixCounter;
                    const uint32_t total = static_cast<uint32_t>(builtInCount + customCount);
                    pickCustom = ((g_mixCounter % total) < static_cast<uint32_t>(customCount));
                }
                if (pickCustom)
                {
                    const int32_t nextC = g_nextAutoCustomIdx % customCount;
                    g_nextAutoCustomIdx = (nextC + 1) % customCount;
                    if (startCustomTrackIndex(nextC, rdram, &frameCtx, runtime))
                    {
                        finishHookReturn(ctx);
                        return;
                    }
                }
            }

            switch (state)
            {
            case 0u: // Idle / Playing
            {
                if (!diffVerifyEnabled())
                {
                    const int32_t pending = g_pendingTrackIdx.exchange(-1, std::memory_order_acq_rel);
                    if (pending >= 0)
                    {
                        call1ArgRet(0x130060u, static_cast<uint32_t>(pending), rdram, &frameCtx, runtime);
                        break;
                    }
                }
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

        // 0x10BB90: Load UMDMusic.PS2_MUSICLIST_DATA and resolve metadata pointers.
        void hook10BB90(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
        {
            const uint32_t musicListPtrArg = getRegU32(ctx, 4);
            if (g_orig10BB90)
                g_orig10BB90(rdram, ctx, runtime);

            const uint32_t listPtr = (musicListPtrArg != 0u) ? musicListPtrArg : readU32(rdram, 0x32D408u);
            cacheMusicList(rdram, listPtr);
        }

        // 0x12FD58: Pause active MultiStream music stream.
        // Skip pausing if the user is actively previewing/switching songs in the Pause Menu.
        void hook12FD58(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
        {
            if (!diffVerifyEnabled() &&
                g_pauseMenuOpen.load(std::memory_order_acquire) &&
                g_pausePreviewActive.load(std::memory_order_acquire))
            {
                finishHookReturn(ctx);
                return;
            }
            if (!diffVerifyEnabled() && g_activeCustomIdx.load(std::memory_order_acquire) >= 0)
            {
                custom_music::setPaused(true);
                finishHookReturn(ctx);
                return;
            }
            if (g_orig12FD58)
                g_orig12FD58(rdram, ctx, runtime);
        }

        // 0x12FD88: Resume active MultiStream music stream.
        void hook12FD88(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
        {
            if (!diffVerifyEnabled() && g_activeCustomIdx.load(std::memory_order_acquire) >= 0)
            {
                custom_music::setPaused(false);
                finishHookReturn(ctx);
                return;
            }
            if (g_orig12FD88)
                g_orig12FD88(rdram, ctx, runtime);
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

    void initCustomMusic(const std::string &exeDirFallback)
    {
        if (diffVerifyEnabled())
            return;
        if (const char *en = std::getenv("MSAE_CUSTOM_MUSIC"); en && en[0] == '0')
            return;

        if (const char *modeEnv = std::getenv("MSAE_CUSTOM_MUSIC_MODE"))
        {
            g_customOnlyMode = (std::strcmp(modeEnv, "custom_only") == 0);
        }
        else
        {
            g_customOnlyMode = false;
        }

        std::string dir;
        if (const char *dirEnv = std::getenv("MSAE_CUSTOM_MUSIC_DIR"); dirEnv && dirEnv[0] != '\0')
        {
            dir = dirEnv;
        }
        else
        {
            std::error_code ec;
            const std::filesystem::path exeMusic = std::filesystem::path(exeDirFallback) / "Music";
            const std::filesystem::path cwdMusic = std::filesystem::current_path(ec) / "Music";
            if (std::filesystem::exists(exeMusic, ec))
                dir = exeMusic.string();
            else if (std::filesystem::exists(cwdMusic, ec))
                dir = cwdMusic.string();
            else
                dir = exeMusic.string();
        }

        custom_music::init(dir);
    }

    void shutdownCustomMusic()
    {
        g_activeCustomIdx.store(-1, std::memory_order_release);
        custom_music::shutdown();
    }

    void setPauseMenuOpen(bool open)
    {
        g_pauseMenuOpen.store(open, std::memory_order_release);
        if (!open)
            g_pausePreviewActive.store(false, std::memory_order_release);
    }

    TrackInfo getCurrentTrackInfo(const uint8_t *rdram)
    {
        TrackInfo info{};
        if (!rdram)
            return info;

        const uint32_t musicListPtr = readU32(rdram, 0x32D408u);
        const uint32_t profile = readU32(rdram, 0x32692Cu);
        const uint32_t fsmState = readU32(rdram, 0x327CA0u);

        int32_t builtInTracks = (musicListPtr != 0u) ? readS32(rdram, musicListPtr + 0x08u) : 0;
        std::vector<CachedTrack> cachedCopy;
        {
            std::lock_guard<std::mutex> lock(g_trackCacheMutex);
            cachedCopy = g_cachedTracks;
        }
        if (builtInTracks <= 0)
            builtInTracks = static_cast<int32_t>(cachedCopy.size());

        const int32_t customCount = static_cast<int32_t>(custom_music::trackCount());
        const bool customOnly = g_customOnlyMode && (customCount > 0);
        const int32_t totalTracks = customOnly ? customCount : (builtInTracks + customCount);
        if (totalTracks <= 0)
            return info;

        info.totalTracks = totalTracks;

        const int32_t activeCustom = g_activeCustomIdx.load(std::memory_order_acquire);
        if (activeCustom >= 0 && activeCustom < customCount)
        {
            const custom_music::CustomTrackMeta meta = custom_music::getTrackMeta(static_cast<size_t>(activeCustom));
            info.index = customOnly ? activeCustom : (builtInTracks + activeCustom);
            info.title = meta.title;
            info.artist = meta.artist;
            info.isSwitching = false;
            info.isCustom = true;
            return info;
        }

        if (builtInTracks <= 0)
            return info;

        const int32_t pendingLocal = g_pendingTrackIdx.load(std::memory_order_acquire);
        const int32_t reqIdx = readS32(rdram, 0x327CACu);
        int32_t idx = -1;
        if (pendingLocal >= 0)
            idx = pendingLocal;
        else if (reqIdx >= 0)
            idx = reqIdx;
        else if (profile != 0u)
            idx = readS32(rdram, profile + 0x290Cu);

        if (idx < 0 || idx >= builtInTracks)
            idx = 0;

        info.index = idx;
        info.isSwitching = (fsmState != 0u) || (pendingLocal >= 0);
        info.isCustom = false;

        if (static_cast<size_t>(idx) < cachedCopy.size())
        {
            const CachedTrack &ct = cachedCopy[static_cast<size_t>(idx)];
            if (!ct.field0.empty() && !ct.field1.empty())
            {
                info.title = ct.field1;
                info.artist = ct.field0;
            }
            else if (!ct.field1.empty())
            {
                info.title = ct.field1;
            }
            else if (!ct.field0.empty())
            {
                info.title = ct.field0;
            }
            else if (!ct.filename.empty())
            {
                info.title = prettifyFilename(ct.filename);
            }
        }

        if (info.title.empty() && musicListPtr != 0u)
        {
            const uint32_t dataArr = readU32(rdram, musicListPtr + 0x04u);
            if (dataArr != 0u)
            {
                const std::string f0 = readGuestAscii(rdram, readU32(rdram, dataArr + static_cast<uint32_t>(idx) * 8u + 0u));
                const std::string f1 = readGuestAscii(rdram, readU32(rdram, dataArr + static_cast<uint32_t>(idx) * 8u + 4u));
                if (!f1.empty())
                {
                    info.title = f1;
                    info.artist = f0;
                }
                else
                {
                    info.title = f0;
                }
            }
            if (info.title.empty())
            {
                const uint32_t fileArr = readU32(rdram, musicListPtr + 0x00u);
                if (fileArr != 0u)
                {
                    info.title = prettifyFilename(readGuestAscii(rdram, readU32(rdram, fileArr + static_cast<uint32_t>(idx) * 4u)));
                }
            }
        }

        if (info.title.empty())
        {
            char buf[32];
            std::snprintf(buf, sizeof(buf), "TRACK %02d", idx + 1);
            info.title = buf;
        }
        return info;
    }

    bool stepTrack(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime, int32_t delta)
    {
        if (!rdram || !ctx || !runtime || delta == 0)
            return false;

        const uint32_t profile = readU32(rdram, 0x32692Cu);
        const int32_t builtInTracks = getBuiltInTrackCount(rdram);
        const int32_t customCount = static_cast<int32_t>(custom_music::trackCount());
        const bool customOnly = g_customOnlyMode && (customCount > 0);
        const int32_t totalTracks = customOnly ? customCount : (builtInTracks + customCount);
        if (totalTracks <= 0)
            return false;

        int32_t curIdx = -1;
        const int32_t activeCustom = g_activeCustomIdx.load(std::memory_order_acquire);
        if (activeCustom >= 0 && activeCustom < customCount)
        {
            curIdx = customOnly ? activeCustom : (builtInTracks + activeCustom);
        }
        else if (!customOnly)
        {
            curIdx = g_pendingTrackIdx.load(std::memory_order_acquire);
            if (curIdx < 0)
                curIdx = readS32(rdram, 0x327CACu);
            if (curIdx < 0 && profile != 0u)
                curIdx = readS32(rdram, profile + 0x290Cu);
            if (curIdx < 0 || curIdx >= builtInTracks)
                curIdx = 0;
        }
        else
        {
            curIdx = 0;
        }

        auto isTrackEnabled = [&](int32_t idx) -> bool {
            if (customOnly || idx >= builtInTracks)
                return true;
            if (profile == 0u || idx < 0 || idx >= 128)
                return true;
            const uint32_t word = readU32(rdram, profile + 0x2910u + static_cast<uint32_t>(idx >> 5) * 4u);
            return ((word >> (idx & 31)) & 1u) != 0u;
        };

        bool anyBuiltInEnabled = false;
        if (profile != 0u)
        {
            for (int32_t w = 0; w < 4; ++w)
            {
                if (readU32(rdram, profile + 0x2910u + static_cast<uint32_t>(w) * 4u) != 0u)
                {
                    anyBuiltInEnabled = true;
                    break;
                }
            }
        }

        const int32_t step = (delta > 0) ? 1 : -1;
        int32_t nextIdx = curIdx;
        for (int32_t tries = 0; tries < totalTracks; ++tries)
        {
            nextIdx = (nextIdx + step + totalTracks) % totalTracks;
            if (customOnly || nextIdx >= builtInTracks || !anyBuiltInEnabled || isTrackEnabled(nextIdx))
                break;
        }

        g_pausePreviewActive.store(true, std::memory_order_release);

        if (customOnly || nextIdx >= builtInTracks)
        {
            const int32_t customIdx = customOnly ? nextIdx : (nextIdx - builtInTracks);
            g_nextAutoCustomIdx = (customIdx + 1) % customCount;
            return startCustomTrackIndex(customIdx, rdram, ctx, runtime);
        }

        custom_music::stop();
        g_activeCustomIdx.store(-1, std::memory_order_release);
        if (readU32(rdram, 0x327CA0u) == 0u)
        {
            g_pendingTrackIdx.store(-1, std::memory_order_release);
            call1ArgRet(0x130060u, static_cast<uint32_t>(nextIdx), rdram, ctx, runtime);
        }
        else
        {
            g_pendingTrackIdx.store(nextIdx, std::memory_order_release);
        }
        return true;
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
            g_orig12FD58 = runtime.hasFunction(0x12FD58u) ? runtime.lookupFunction(0x12FD58u) : nullptr;
            if (g_orig12FD58)
                runtime.replaceFunction(0x12FD58u, hook12FD58);
            g_orig12FD88 = runtime.hasFunction(0x12FD88u) ? runtime.lookupFunction(0x12FD88u) : nullptr;
            if (g_orig12FD88)
                runtime.replaceFunction(0x12FD88u, hook12FD88);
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
            g_orig10BB90 = runtime.hasFunction(0x10BB90u) ? runtime.lookupFunction(0x10BB90u) : nullptr;
            if (g_orig10BB90)
                runtime.replaceFunction(0x10BB90u, hook10BB90);
        }
    }
} // namespace msae::decomp::music
