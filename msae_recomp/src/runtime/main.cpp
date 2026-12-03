// msae_recomp — hand-written host entry point.
//
// Boots the PS2Recomp runtime against the SCES_555.73 (MotorStorm: Arctic
// Edge, PAL) recompiled image. Generated recompilation code lives in
// src/recompiled/ and self-registers through g_ps2RecompiledFunctionTable
// (see register_functions.cpp emitted by ps2xRecomp); nothing here touches
// generated files.
//
// Usage:
//   msae_recomp [path-to-SCES_555.73]
//
// If no path is given, the compiled-in default (MSAE_DEFAULT_GAME_ELF) is
// used. The runtime resolves cdrom0:\ relative to the ELF's directory, so
// the game finds FE.PAK / MAIN.PAK / IRX beside the ELF in game_data/.

#include "app_info.h"
#include "host_heap.h"
#include "texture_dumper.h"
#include "decomp/msae_decomp_common.h"
#include "decomp/msae_decomp_init.h"
#include "decomp/msae_music_stream.h"

#include "ps2_runtime.h"
#include "ps2_stubs.h"
#include "Stubs/Pad.h"
#include "runtime/ps2_frame_pacing.h"
#include "runtime/ps2_mouse_host.h"

#include <filesystem>
#include <iostream>
#include <string>
#include <exception>
#include <cstdlib>
#include <atomic>
#include <chrono>
#include <thread>
#include <cstdio>
#include <cstring>
#include <map>
#include <mutex>
#include <algorithm>
#include <vector>
#include <cmath>
#include <limits>
#include <immintrin.h>

// ps2_runtime.cpp (MSAE_ASYNC_VIF1): native INTC_VIF1 handler for the VIF1 worker.
void ps2InstallVif1AsyncIrqHandler(PS2Runtime *runtime, uint32_t handlerPc, bool (*fn)(PS2Memory &));

extern "C"
{
#include <libavcodec/avcodec.h>
#include <libavutil/imgutils.h>
#include <libswscale/swscale.h>
}

namespace
{
    std::filesystem::path resolveGuestElfPath(int argc, char *argv[])
    {
        if (argc >= 2 && argv[1] && argv[1][0] != '\0')
        {
            std::cout << "[msae] using argv boot path" << std::endl;
            return std::filesystem::path(argv[1]);
        }

#ifdef MSAE_DEFAULT_GAME_ELF
        const std::filesystem::path configuredPath{MSAE_DEFAULT_GAME_ELF};
        std::cout << "[msae] using default boot path" << std::endl;
        if (configuredPath.is_absolute())
        {
            return configuredPath;
        }
        return (std::filesystem::current_path() / configuredPath).lexically_normal();
#else
        throw std::runtime_error("No guest ELF path: pass SCES_555.73 as argv[1] or build with MSAE_DEFAULT_GAME_ELF.");
#endif
    }

    void installTerminateLogger()
    {
        std::set_terminate([]()
                            {
                                std::cerr << "[msae][terminate] unhandled exception" << std::endl;
                                if (const std::exception_ptr current = std::current_exception())
                                {
                                    try
                                    {
                                        std::rethrow_exception(current);
                                    }
                                    catch (const std::exception &e)
                                    {
                                        std::cerr << "[msae][terminate] " << e.what() << std::endl;
                                    }
                                    catch (...)
                                    {
                                        std::cerr << "[msae][terminate] non-std exception" << std::endl;
                                    }
                                }
                                std::abort();
                            });
    }
} // namespace

namespace
{
    PS2Runtime::RecompiledFunction g_originalSbrk = nullptr;
    PS2Runtime::RecompiledFunction g_originalMalloc = nullptr;
    PS2Runtime::RecompiledFunction g_originalPakOpen = nullptr;
    PS2Runtime::RecompiledFunction g_originalPakHash = nullptr;
    PS2Runtime::RecompiledFunction g_originalGameInit = nullptr;
    PS2Runtime::RecompiledFunction g_originalPakCtor = nullptr;
    PS2Runtime::RecompiledFunction g_originalMaterialInit = nullptr;
    PS2Runtime::RecompiledFunction g_originalCustomAlloc = nullptr;
    PS2Runtime::RecompiledFunction g_originalAllocCtor = nullptr;
    PS2Runtime::RecompiledFunction g_originalFreeNode = nullptr;

    template <uint32_t Begin, uint32_t End>
    void callGuestToCompletion(PS2Runtime::RecompiledFunction fn,
                               uint8_t *rdram,
                               R5900Context *ctx,
                               PS2Runtime *runtime)
    {
        if (!fn)
        {
            return;
        }
        do
        {
            fn(rdram, ctx, runtime);
        } while (ctx->pc >= Begin && ctx->pc < End);
    }

    std::string readGuestString(const uint8_t *rdram, uint32_t address, size_t maxLen = 128)
    {
        std::string result;
        address &= 0x1FFFFFFFu;
        for (size_t i = 0; i < maxLen; ++i)
        {
            const char c = static_cast<char>(rdram[address + i]);
            if (c == '\0')
            {
                break;
            }
            result.push_back(c);
        }
        return result;
    }

    void tracePakOpen(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        const uint32_t self = getRegU32(ctx, 4);
        const uint32_t name = getRegU32(ctx, 6);
        const uint32_t flags = getRegU32(ctx, 7);
        const uint32_t ra = getRegU32(ctx, 31);
        const uint32_t count = *reinterpret_cast<uint32_t *>(rdram + ((self + 0x2c) & 0x1FFFFFFF));
        const uint32_t table = *reinterpret_cast<uint32_t *>(rdram + ((self + 0x28) & 0x1FFFFFFF));
        std::fprintf(stderr, "[trace] pakOpen self=%08x name=%08x '%s' flags=%08x ra=%08x count=%08x table=%08x\n",
                     self, name, readGuestString(rdram, name).c_str(), flags, ra, count, table);
        if (g_originalPakOpen)
        {
            callGuestToCompletion<0x23AD00u, 0x23B198u>(g_originalPakOpen, rdram, ctx, runtime);
        }
        std::fprintf(stderr, "[trace] pakOpen returned %08x\n", getRegU32(ctx, 2));
    }

    void tracePakHash(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        const uint32_t name = getRegU32(ctx, 4);
        const uint32_t ra = getRegU32(ctx, 31);
        if (g_originalPakHash)
        {
            callGuestToCompletion<0x23A9B8u, 0x23AA78u>(g_originalPakHash, rdram, ctx, runtime);
        }
        std::fprintf(stderr, "[trace] pakHash '%s' ra=%08x -> %08x\n",
                     readGuestString(rdram, name).c_str(), ra, getRegU32(ctx, 2));
    }

    void traceSbrk(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        const uint32_t increment = getRegU32(ctx, 4);
        const uint32_t ra = getRegU32(ctx, 31);
        const uint32_t before = *reinterpret_cast<uint32_t *>(rdram + 0x2D5844u);
        if (g_originalSbrk)
        {
            callGuestToCompletion<0x2A2A70u, 0x2A2B20u>(g_originalSbrk, rdram, ctx, runtime);
        }
        const uint32_t after = *reinterpret_cast<uint32_t *>(rdram + 0x2D5844u);
        std::fprintf(stderr, "[trace] sbrk(%08x) ra=%08x break %08x -> %08x ret=%08x\n",
                     increment, ra, before, after, getRegU32(ctx, 2));
    }

    void traceMalloc(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        const uint32_t size = getRegU32(ctx, 4);
        const uint32_t ra = getRegU32(ctx, 31);

        // The game's bootstrap heap allocator is created with libc malloc, then
        // its constructor clears the entire region it manages. The control
        // object and its owner node must live outside that region, in the 64 KiB
        // the game itself reserves above EndOfHeap (0x1FF0000). On real hardware
        // these two small allocations end up there; with our upward-growing
        // newlib sbrk they land just below the region end and get wiped.
        if (size == 0x60u && ra == 0x234028u)
        {
            constexpr uint32_t kAllocatorControl = 0x1FF0000u;
            std::memset(rdram + kAllocatorControl, 0, 0x60u);
            setReturnU32(ctx, kAllocatorControl);
            std::fprintf(stderr, "[bringup] custom allocator control -> %08x\n", kAllocatorControl);
            return;
        }
        if (size == 0x08u && ra == 0x233C10u)
        {
            constexpr uint32_t kAllocatorOwner = 0x1FF0100u;
            std::memset(rdram + kAllocatorOwner, 0, 0x08u);
            setReturnU32(ctx, kAllocatorOwner);
            std::fprintf(stderr, "[bringup] custom allocator owner -> %08x\n", kAllocatorOwner);
            return;
        }

        if (g_originalMalloc)
        {
            callGuestToCompletion<0x2999C0u, 0x299A10u>(g_originalMalloc, rdram, ctx, runtime);
        }
        const uint32_t result = getRegU32(ctx, 2);
        if (size >= 0x10000u || result >= 0x1F00000u)
        {
            std::fprintf(stderr, "[trace] malloc(%08x) ra=%08x -> %08x\n", size, ra, result);
        }
    }

    void traceGameInit(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        std::fprintf(stderr, "[trace] gameInit enter pc=%08x ra=%08x\n", ctx->pc, getRegU32(ctx, 31));
        if (g_originalGameInit)
        {
            callGuestToCompletion<0x1388A8u, 0x138DA8u>(g_originalGameInit, rdram, ctx, runtime);
        }
        std::fprintf(stderr, "[trace] gameInit return pc=%08x 345008=%08x 34500c=%08x\n",
                     ctx->pc,
                     *reinterpret_cast<uint32_t *>(rdram + 0x345008u),
                     *reinterpret_cast<uint32_t *>(rdram + 0x34500Cu));
    }

    void tracePakCtor(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        const uint32_t self = getRegU32(ctx, 4);
        const uint32_t ra = getRegU32(ctx, 31);
        std::fprintf(stderr, "[trace] pakCtor self=%08x ra=%08x\n", self, ra);
        if (g_originalPakCtor)
        {
            callGuestToCompletion<0x23AC80u, 0x23AC90u>(g_originalPakCtor, rdram, ctx, runtime);
        }
        std::fprintf(stderr, "[trace] pakCtor -> %08x\n", getRegU32(ctx, 2));
    }

    void traceMaterialInit(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        std::fprintf(stderr, "[trace] materialInit enter pc=%08x ra=%08x\n", ctx->pc, getRegU32(ctx, 31));
        if (g_originalMaterialInit)
        {
            callGuestToCompletion<0x23FD40u, 0x2404C0u>(g_originalMaterialInit, rdram, ctx, runtime);
        }
        std::fprintf(stderr, "[trace] materialInit return pc=%08x\n", ctx->pc);
    }

    void traceCustomAlloc(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        const uint32_t self = getRegU32(ctx, 4);
        const uint32_t align = getRegU32(ctx, 5);
        const uint32_t size = getRegU32(ctx, 6);
        const uint32_t ra = getRegU32(ctx, 31);
        static int s_allocCalls = 0;
        if (size == 0x40000u)
        {
            std::fprintf(stderr, "[trace] before 0x40000: head=%08x cur=%08x root=%08x\n",
                         *reinterpret_cast<uint32_t *>(rdram + ((self + 0x24) & 0x1FFFFFFF)),
                         *reinterpret_cast<uint32_t *>(rdram + ((self + 0x2c) & 0x1FFFFFFF)),
                         *reinterpret_cast<uint32_t *>(rdram + ((self + 0x34) & 0x1FFFFFFF)));
            uint32_t node = *reinterpret_cast<uint32_t *>(rdram + ((self + 0x34) & 0x1FFFFFFF));
            for (int i = 0; i < 20 && node >= 0x100000u && node < 0x2000000u; ++i)
            {
                std::fprintf(stderr, "[trace]   block[%d] node=%08x next=%08x prev=%08x data=%08x size=%08x raw=%08x\n",
                             i, node,
                             *reinterpret_cast<uint32_t *>(rdram + node + 4),
                             *reinterpret_cast<uint32_t *>(rdram + node + 0),
                             *reinterpret_cast<uint32_t *>(rdram + node + 8),
                             *reinterpret_cast<uint32_t *>(rdram + node + 0x10) & 0x0FFFFFFFu,
                             *reinterpret_cast<uint32_t *>(rdram + node + 0x10));
                node = *reinterpret_cast<uint32_t *>(rdram + node + 4);
            }
        }
        if (s_allocCalls < 3)
        {
            const uint32_t head = *reinterpret_cast<uint32_t *>(rdram + ((self + 0x24) & 0x1FFFFFFF));
            const uint32_t cur = *reinterpret_cast<uint32_t *>(rdram + ((self + 0x2c) & 0x1FFFFFFF));
            std::fprintf(stderr, "[trace] allocState #%d head=%08x cur=%08x list=%08x regionStart=%08x size=%08x\n",
                         s_allocCalls, head, cur,
                         *reinterpret_cast<uint32_t *>(rdram + ((self + 0x20) & 0x1FFFFFFF)),
                         *reinterpret_cast<uint32_t *>(rdram + ((self + 0x38) & 0x1FFFFFFF)),
                         *reinterpret_cast<uint32_t *>(rdram + ((self + 0x40) & 0x1FFFFFFF)));
            for (uint32_t base : {head, cur})
            {
                if (base >= 0x100000u && base < 0x2000000u)
                {
                    std::fprintf(stderr, "[trace]   node %08x: +0=%08x +4=%08x +8=%08x +c=%08x +10=%08x\n",
                                 base,
                                 *reinterpret_cast<uint32_t *>(rdram + base),
                                 *reinterpret_cast<uint32_t *>(rdram + base + 4),
                                 *reinterpret_cast<uint32_t *>(rdram + base + 8),
                                 *reinterpret_cast<uint32_t *>(rdram + base + 0xc),
                                 *reinterpret_cast<uint32_t *>(rdram + base + 0x10));
                }
            }
            ++s_allocCalls;
        }
        if (g_originalCustomAlloc)
        {
            callGuestToCompletion<0x233010u, 0x233328u>(g_originalCustomAlloc, rdram, ctx, runtime);
        }
        const uint32_t result = getRegU32(ctx, 2);
        if (result == 0u)
        {
            static int s_failDumps = 0;
            if (s_failDumps < 2)
            {
                ++s_failDumps;
                std::fprintf(stderr, "[trace] alloc FAIL size=%08x align=%08x head=%08x cur=%08x root=%08x\n",
                             size, align,
                             *reinterpret_cast<uint32_t *>(rdram + ((self + 0x24) & 0x1FFFFFFF)),
                             *reinterpret_cast<uint32_t *>(rdram + ((self + 0x2c) & 0x1FFFFFFF)),
                             *reinterpret_cast<uint32_t *>(rdram + ((self + 0x34) & 0x1FFFFFFF)));
                uint32_t node = *reinterpret_cast<uint32_t *>(rdram + ((self + 0x34) & 0x1FFFFFFF));
                for (int i = 0; i < 12 && node >= 0x100000u && node < 0x2000000u; ++i)
                {
                    std::fprintf(stderr, "[trace]   free[%d] node=%08x next=%08x data=%08x size=%08x raw=%08x\n",
                                 i, node,
                                 *reinterpret_cast<uint32_t *>(rdram + node + 4),
                                 *reinterpret_cast<uint32_t *>(rdram + node + 8),
                                 *reinterpret_cast<uint32_t *>(rdram + node + 0x10) & 0x0FFFFFFFu,
                                 *reinterpret_cast<uint32_t *>(rdram + node + 0x10));
                    node = *reinterpret_cast<uint32_t *>(rdram + node + 4);
                }
            }
        }
        std::fprintf(stderr, "[trace] customAlloc(self=%08x, align=%08x, size=%08x) ra=%08x -> %08x\n",
                     self, align, size, ra, result);
    }

    void traceFreeNode(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        std::fprintf(stderr, "[trace] popFreeNode ra=%08x s3=%08x s4=%08x self=%08x\n",
                     getRegU32(ctx, 31), getRegU32(ctx, 19), getRegU32(ctx, 20), getRegU32(ctx, 4));
        if (g_originalFreeNode)
        {
            callGuestToCompletion<0x232F48u, 0x232FC0u>(g_originalFreeNode, rdram, ctx, runtime);
        }
        std::fprintf(stderr, "[trace] popFreeNode -> %08x\n", getRegU32(ctx, 2));
    }

    void traceAllocCtor(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)    {
        const uint32_t self = getRegU32(ctx, 4);
        std::fprintf(stderr, "[trace] allocCtor self=%08x a1=%08x a2=%08x a3=%08x t0=%08x t3=%08x\n",
                     self, getRegU32(ctx, 5), getRegU32(ctx, 6), getRegU32(ctx, 7),
                     getRegU32(ctx, 8), getRegU32(ctx, 11));
        if (g_originalAllocCtor)
        {
            callGuestToCompletion<0x233B70u, 0x233DD8u>(g_originalAllocCtor, rdram, ctx, runtime);
        }
        for (uint32_t off = 0; off <= 0x40; off += 4)
        {
            std::fprintf(stderr, "[trace] allocCtor+%02x = %08x\n", off,
                         *reinterpret_cast<uint32_t *>(rdram + ((self + off) & 0x1FFFFFFF)));
        }
        const uint32_t list = *reinterpret_cast<uint32_t *>(rdram + ((self + 0x24) & 0x1FFFFFFF));
        const uint32_t block = *reinterpret_cast<uint32_t *>(rdram + ((self + 0x2c) & 0x1FFFFFFF));
        std::fprintf(stderr, "[trace] allocCtor list=%08x block=%08x\n", list, block);
        for (uint32_t base : {list, block})
        {
            if (base >= 0x100000u && base < 0x2000000u)
            {
                for (uint32_t off = 0; off < 0x20; off += 4)
                {
                    std::fprintf(stderr, "[trace]   [%08x+%02x] = %08x\n", base, off,
                                 *reinterpret_cast<uint32_t *>(rdram + ((base + off) & 0x1FFFFFFF)));
                }
            }
        }
    }

    bool hostHeapFixEnabled()
    {
        static const bool enabled = []
        {
            const char *value = std::getenv("MSAE_HEAP_FIX");
            return value == nullptr || value[0] == '\0' || value[0] != '0';
        }();
        return enabled;
    }

    msae::HostHeapManager &hostHeapManager()
    {
        static msae::HostHeapManager s_manager(hostHeapFixEnabled(), true, PS2_RAM_SIZE);
        return s_manager;
    }

    void hostHeapAlloc(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        (void)runtime;
        const uint32_t ptr = hostHeapManager().alloc(
            rdram,
            getRegU32(ctx, 4),
            getRegU32(ctx, 5),
            getRegU32(ctx, 6),
            getRegU32(ctx, 31),
            false);
        setReturnU32(ctx, ptr);
        ctx->pc = getRegU32(ctx, 31);
    }

    void hostHeapAllocFromEnd(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        (void)runtime;
        const uint32_t ptr = hostHeapManager().alloc(
            rdram,
            getRegU32(ctx, 4),
            getRegU32(ctx, 5),
            getRegU32(ctx, 6),
            getRegU32(ctx, 31),
            true);
        setReturnU32(ctx, ptr);
        ctx->pc = getRegU32(ctx, 31);
    }

    void hostHeapFree(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        (void)runtime;
        const uint32_t freed = hostHeapManager().freeSlot(
            rdram,
            getRegU32(ctx, 4),
            getRegU32(ctx, 5));
        setReturnU32(ctx, freed);
        ctx->pc = getRegU32(ctx, 31);
    }

    PS2Runtime::RecompiledFunction g_originalHeapCtor = nullptr;
    PS2Runtime::RecompiledFunction g_originalHeapDtor = nullptr;

    void hostHeapResize(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        (void)runtime;
        const uint32_t ptr = hostHeapManager().resize(
            rdram,
            getRegU32(ctx, 4),
            getRegU32(ctx, 5),
            getRegU32(ctx, 6));
        setReturnU32(ctx, ptr);
        ctx->pc = getRegU32(ctx, 31);
    }

    void hostHeapGetFree(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        (void)runtime;
        const uint32_t freeBytes = hostHeapManager().totalFreeBytes(
            rdram,
            getRegU32(ctx, 4));
        setReturnU32(ctx, freeBytes);
        ctx->pc = getRegU32(ctx, 31);
    }

    void hostHeapCtor(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        const uint32_t self = getRegU32(ctx, 4);
        const uint32_t regionStart = getRegU32(ctx, 5);
        const uint32_t regionSize = getRegU32(ctx, 6);
        if (msae::decomp::shouldFallbackToGuestOnCrossThreadNest(runtime) && g_originalHeapCtor)
        {
            hostHeapManager().notifyHeapInit(rdram, self, regionStart, regionSize);
            g_originalHeapCtor(rdram, ctx, runtime);
            return;
        }
        if (g_originalHeapCtor)
        {
            msae::decomp::callGuestFunction(g_originalHeapCtor, 0x233B70u, rdram, ctx, runtime);
        }
        hostHeapManager().notifyHeapInit(rdram, self, regionStart, regionSize);
        ctx->pc = getRegU32(ctx, 31);
    }

    void hostHeapDtor(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        hostHeapManager().notifyHeapDestroy(getRegU32(ctx, 4));
        if (g_originalHeapDtor)
        {
            g_originalHeapDtor(rdram, ctx, runtime);
            return;
        }
        ctx->pc = getRegU32(ctx, 31);
    }

    void hostSifFreeIopHeap(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        ctx->pc = getRegU32(ctx, 31);
        ps2_stubs::sceSifFreeIopHeap(rdram, ctx, runtime);
    }

    // Bring-up shim: 0x241ea8 checks whether a MultiStream stereo audio stream
    // is still in state==1 (pre-buffering). When SPU2 stream buffering stalls on
    // the IOP side, 0x241778 spins forever waiting for state==2 (ready).
    // Bounding the wait lets the game proceed into the title screen and 3D menus.
    void boundedStreamWaitCheck(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        (void)runtime;
        const uint32_t obj = getRegU32(ctx, 4) & 0x1FFFFFFFu;
        const uint32_t state = *reinterpret_cast<uint32_t *>(rdram + ((obj + 0x14u) & 0x1FFFFFFFu));
        static uint32_t s_lastObj = 0u;
        static uint32_t s_pollCount = 0u;
        if (state == 1u)
        {
            if (obj == s_lastObj)
            {
                ++s_pollCount;
            }
            else
            {
                s_lastObj = obj;
                s_pollCount = 1u;
            }
            if (s_pollCount >= 8u)
            {
                *reinterpret_cast<uint32_t *>(rdram + ((obj + 0x14u) & 0x1FFFFFFFu)) = 2u;
                s_pollCount = 0u;
                setReturnU32(ctx, 0u);
                ctx->pc = getRegU32(ctx, 31);
                return;
            }
            setReturnU32(ctx, 1u);
            ctx->pc = getRegU32(ctx, 31);
            return;
        }
        s_pollCount = 0u;
        setReturnU32(ctx, 0u);
        ctx->pc = getRegU32(ctx, 31);
    }

    // ---------------------------------------------------------------------
    // Native qsort (0x299E38) with a zero-guest-reentry fast path for the
    // in-race render-bucket comparator (0x23E0A8).
    //
    // Guest ABI, confirmed against the lifted body and all 12 JAL call sites:
    //   void qsort(void *base, size_t nmemb, size_t size, int (*compar)(..))
    //   $a0 = base, $a1 = nmemb, $a2 = elemSize, $a3 = comparator guest PC
    //
    // 0x23E0A8 is `sltu`-based, so keys compare as uint32_t, and it returns -1
    // when the *first* key is larger:
    //   key(p) = *(uint32_t *)(*(uint32_t *)(*(uint32_t *)p + 0x40) + 0x1C)
    //   key(a) > key(b) -> -1, key(a) < key(b) -> 1, key(a) == key(b) -> 0
    // so these buckets end up sorted in DESCENDING key order. The lifted qsort
    // is the FreeBSD/OpenBSD med3 quicksort (qword/byte swaps, insertion sort
    // below 7 elements) and is not stable, so only the key sequence is well
    // defined; the native path reproduces that with a deterministic tie-break.
    //
    // Every other comparator / element size falls back to the lifted qsort.
    //
    // Env: MSAE_QSORT_NATIVE=0 -> keep the lifted qsort for A/B builds
    //      MSAE_QSORT_LOG=1    -> log comparator/element-size pairs in use
    //      MSAE_QSORT_DIFF=1   -> differential test against the lifted qsort
    // ---------------------------------------------------------------------
    constexpr uint32_t kQsortGuestPc = 0x299E38u;
    constexpr uint32_t kQsortGuestEndPc = 0x29A818u;

    PS2Runtime::RecompiledFunction g_originalQsort = nullptr;
    // Non-zero while the lifted qsort is on the stack: re-entered calls (its own
    // recursive rel32 call at 0x29A7B0 lands back on this hook) must go straight
    // to the lifted body instead of taking the native path.
    int g_qsortLiftedDepth = 0;

    // MSAE_QSORT_DIFF=1 tallies, reported once at exit.
    uint64_t g_qsortDiffCalls = 0u;
    uint64_t g_qsortDiffKeyMismatches = 0u;
    uint64_t g_qsortDiffTiePositions = 0u;

    bool envFlagSet(const char *name)
    {
        const char *value = std::getenv(name);
        return value != nullptr && value[0] != '\0' && value[0] != '0';
    }

    bool qsortNativeEnabled()
    {
        static const bool enabled = []
        {
            const char *value = std::getenv("MSAE_QSORT_NATIVE");
            return value == nullptr || value[0] == '\0' || value[0] != '0';
        }();
        return enabled;
    }

    bool qsortDiffEnabled()
    {
        static const bool enabled = envFlagSet("MSAE_QSORT_DIFF");
        return enabled;
    }

    bool qsortLogEnabled()
    {
        static const bool enabled = envFlagSet("MSAE_QSORT_LOG");
        return enabled;
    }

    // Verified render-bucket comparators. Each entry was decoded from the raw
    // MIPS of the comparator itself, then matched against its JAL site in the
    // guest, so the key chain, signedness/float-ness and sort direction are
    // facts rather than guesses:
    //
    //   0x0023E0A8  site 0x23E6F8  lw v0,0(a0); lw v0,0x40(v0); lw a0,0x1C(v0)
    //                               sltu-based 3-way, -1 when keyA > keyB
    //   0x0023E0D8  site 0x23E858  lwc1 f1,0x54(*(u32*)a0)
    //                               c.lt.s 3-way, -1 when keyA > keyB
    //   0x0023E118  site 0x23E964  lwc1 f1,0x54(*(u32*)a0)
    //                               c.lt.s 3-way, -1 when keyA < keyB
    //
    // Comparators deliberately left on the lifted path:
    //   0x0023D6E0 (site 0x23CEC4) returns -1 for equal keys, which is not a
    //     strict weak ordering, so no std::sort can reproduce its tie layout.
    //   0x0023FCF8 (site 0x240BC4) treats 0xFFFFFFFF at *(u32*)elem as a sentinel
    //     and short-circuits, i.e. it is not a pure key comparison.
    struct RenderBucketComparator
    {
        uint32_t comparPc;
        uint32_t chainOffset; // 0 = no intermediate deref
        uint32_t keyOffset;
        bool floatKey;
        bool descending;
        bool verifiedInDiff;
    };

    constexpr RenderBucketComparator kNativeBucketComparators[] = {
        // MSAE_QSORT_DIFF=1 runs both implementations in-race. 0x23E118 matched the
        // lifted qsort on every call it observed, so it is on by default. 0x23E0A8
        // and 0x23E0D8 still show a handful of key-order divergences on large
        // arrays, so they stay off until that is explained; set
        // MSAE_QSORT_EXPERIMENTAL=1 to bring them back for study.
        {0x0023E0A8u, 0x40u, 0x1Cu, false, true, false},
        {0x0023E0D8u, 0x00u, 0x54u, true, true, false},
        {0x0023E118u, 0x00u, 0x54u, true, false, true},
    };

    bool qsortExperimentalComparatorsEnabled()
    {
        static const bool enabled = envFlagSet("MSAE_QSORT_EXPERIMENTAL");
        return enabled;
    }

    const RenderBucketComparator *findNativeBucketComparator(uint32_t comparPc)
    {
        const bool includeUnverified = qsortExperimentalComparatorsEnabled();
        for (const RenderBucketComparator &candidate : kNativeBucketComparators)
        {
            if (candidate.comparPc == comparPc && (candidate.verifiedInDiff || includeUnverified))
            {
                return &candidate;
            }
        }
        return nullptr;
    }

    // Maps IEEE-754 bits onto an unsigned key that preserves the c.lt.s ordering,
    // including -0.0 == +0.0. NaN never reaches here: the gather step rejects it.
    uint32_t orderPreservingFloatKey(float value)
    {
        uint32_t bits = 0u;
        std::memcpy(&bits, &value, sizeof(bits));
        return (bits & 0x80000000u) != 0u ? ~bits : (bits | 0x80000000u);
    }

    // Reads one sort key, rejecting any pointer that is not plain RDRAM (uncached
    // mirrors and Scratchpad only look like RAM, and the fast path must never
    // fault the host process) and any NaN float key.
    bool readComparatorKey(const uint8_t *rdram, const RenderBucketComparator &comparator,
                           uint32_t element, uint32_t &key)
    {
        const auto inRdram = [](uint32_t ea, uint32_t size)
        {
            return ea < PS2_RAM_SIZE && static_cast<uint64_t>(ea) + size <= static_cast<uint64_t>(PS2_RAM_SIZE);
        };

        // qsort hands the comparator the address of the element, so the value read
        // from the guest array (lw v0,0(a0)) *is* the object pointer the comparator
        // then dereferences; no extra indirection here.
        uint32_t object = element;
        if (comparator.chainOffset != 0u)
        {
            if (!inRdram(object, comparator.chainOffset + 4u))
            {
                return false;
            }
            uint32_t chained = 0u;
            std::memcpy(&chained, rdram + object + comparator.chainOffset, sizeof(chained));
            object = chained;
        }
        if (!inRdram(object, comparator.keyOffset + 4u))
        {
            return false;
        }
        if (comparator.floatKey)
        {
            float value = 0.0f;
            std::memcpy(&value, rdram + object + comparator.keyOffset, sizeof(value));
            if (value != value)
            {
                return false; // NaN defeats any strict weak ordering; use the lifted qsort.
            }
            key = orderPreservingFloatKey(value);
        }
        else
        {
            std::memcpy(&key, rdram + object + comparator.keyOffset, sizeof(key));
        }
        return true;
    }

    struct RenderBucketEntry
    {
        uint32_t key;
        uint32_t element;
        uint32_t index;
    };

    // std::sort with a total order (key direction, then original index). That is
    // exactly std::stable_sort but without its per-call temporary allocation.
    void sortRenderBucketEntries(std::vector<RenderBucketEntry> &entries, bool descending)
    {
        std::sort(entries.begin(), entries.end(),
                  [descending](const RenderBucketEntry &lhs, const RenderBucketEntry &rhs)
                  {
                      if (lhs.key != rhs.key)
                      {
                          return descending ? (lhs.key > rhs.key) : (lhs.key < rhs.key);
                      }
                      return lhs.index < rhs.index;
                  });
    }

    bool gatherRenderBucketEntries(uint8_t *rdram, uint32_t base, uint32_t nmemb,
                                   const RenderBucketComparator &comparator,
                                   std::vector<RenderBucketEntry> &entries)
    {
        entries.clear();
        entries.reserve(nmemb);
        for (uint32_t i = 0; i < nmemb; ++i)
        {
            uint32_t element = 0u;
            std::memcpy(&element, rdram + base + 4u * i, sizeof(element));
            RenderBucketEntry entry{0u, element, i};
            if (!readComparatorKey(rdram, comparator, element, entry.key))
            {
                static uint32_t s_keyDetailLogs = 0u;
                if (s_keyDetailLogs < 6u)
                {
                    ++s_keyDetailLogs;
                    uint32_t objProbe = 0u;
                    if (element < PS2_RAM_SIZE)
                    {
                        std::memcpy(&objProbe, rdram + element, sizeof(objProbe));
                    }
                    std::fprintf(stderr,
                                 "[msae][qsort] key reject i=%u elem=0x%08x obj=0x%08x compar=0x%08x\n",
                                 i, element, objProbe, comparator.comparPc);
                }
                entries.clear();
                return false;
            }
            entries.push_back(entry);
        }
        return true;
    }

    void writeRenderBucketEntries(uint8_t *rdram, uint32_t base, uint32_t nmemb,
                                  const std::vector<RenderBucketEntry> &entries)
    {
        for (uint32_t i = 0; i < nmemb; ++i)
        {
            const uint32_t element = entries[i].element;
            std::memcpy(rdram + base + 4u * i, &element, sizeof(element));
        }
    }

    // Same convention as the lifted code's SET_GPR_U32: write the low 64 bits and
    // keep whatever the guest already had in the upper half of the 128-bit GPR.
    void setGuestRegisterLow64(R5900Context *ctx, int reg, int64_t value)
    {
        if (reg == 0)
        {
            return;
        }
        ctx->r[reg] = _mm_castpd_si128(_mm_move_sd(_mm_castsi128_pd(ctx->r[reg]),
                                                   _mm_castsi128_pd(_mm_cvtsi64_si128(value))));
    }

    // Runs the lifted qsort on the live array and leaves its result in place.
    void runLiftedQsort(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime,
                        uint32_t base, uint32_t nmemb, uint32_t elemSize, uint32_t compar)
    {
        const uint32_t savedPc = ctx->pc;
        const __m128i savedArgs[8] = {ctx->r[2], ctx->r[3], ctx->r[4], ctx->r[5],
                                      ctx->r[6], ctx->r[7], ctx->r[29], ctx->r[31]};

        setGuestRegisterLow64(ctx, 4, static_cast<int32_t>(base));
        setGuestRegisterLow64(ctx, 5, static_cast<int32_t>(nmemb));
        setGuestRegisterLow64(ctx, 6, static_cast<int32_t>(elemSize));
        setGuestRegisterLow64(ctx, 7, static_cast<int32_t>(compar));
        // Return address outside [kQsortGuestPc, kQsortGuestEndPc) so the
        // completion loop stops at the lifted body's final `jr $ra`.
        setGuestRegisterLow64(ctx, 31, static_cast<int32_t>(kQsortGuestEndPc));
        ctx->pc = kQsortGuestPc;

        ++g_qsortLiftedDepth;
        callGuestToCompletion<kQsortGuestPc, kQsortGuestEndPc>(g_originalQsort, rdram, ctx, runtime);
        --g_qsortLiftedDepth;

        ctx->r[2] = savedArgs[0];
        ctx->r[3] = savedArgs[1];
        ctx->r[4] = savedArgs[2];
        ctx->r[5] = savedArgs[3];
        ctx->r[6] = savedArgs[4];
        ctx->r[7] = savedArgs[5];
        ctx->r[29] = savedArgs[6];
        ctx->r[31] = savedArgs[7];
        ctx->pc = savedPc;
    }

    // MSAE_QSORT_DIFF=1: sort a scratch copy with the lifted qsort, restore the
    // input, and compare the resulting key sequence against `nativeEntries`.
    void qsortDifferentialCheck(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime,
                                uint32_t base, uint32_t nmemb,
                                const RenderBucketComparator &comparator,
                                const std::vector<RenderBucketEntry> &nativeEntries)
    {
        std::vector<uint32_t> input(nmemb);
        std::memcpy(input.data(), rdram + base, static_cast<size_t>(nmemb) * 4u);

        runLiftedQsort(rdram, ctx, runtime, base, nmemb, 4u, comparator.comparPc);

        std::vector<uint32_t> guestOrder(nmemb);
        std::memcpy(guestOrder.data(), rdram + base, static_cast<size_t>(nmemb) * 4u);
        std::vector<uint32_t> guestKeys(nmemb);
        for (uint32_t i = 0; i < nmemb; ++i)
        {
            if (!readComparatorKey(rdram, comparator, guestOrder[i], guestKeys[i]))
            {
                std::fprintf(stderr, "[msae][qsort-diff] nmemb=%u: lifted key re-read failed at %u\n", nmemb, i);
                guestKeys[i] = 0u;
            }
        }

        std::memcpy(rdram + base, input.data(), static_cast<size_t>(nmemb) * 4u);

        ++g_qsortDiffCalls;

        uint32_t firstMismatch = 0u;
        uint32_t tiedPositions = 0u;
        bool keysMatch = true;
        for (uint32_t i = 0; i < nmemb; ++i)
        {
            if (guestKeys[i] != nativeEntries[i].key)
            {
                if (keysMatch)
                {
                    firstMismatch = i;
                }
                keysMatch = false;
            }
            else if (nativeEntries[i].element != guestOrder[i])
            {
                // Same sort key, different element: legal for an unstable qsort,
                // tracked so tie-order churn is visible rather than assumed away.
                ++tiedPositions;
            }
        }
        g_qsortDiffTiePositions += tiedPositions;

        if (!keysMatch)
        {
            ++g_qsortDiffKeyMismatches;
            if (g_qsortDiffKeyMismatches <= 8u || (g_qsortDiffKeyMismatches % 1000u) == 0u)
            {
                std::fprintf(stderr,
                             "[msae][qsort-diff] KEY MISMATCH compar=0x%08x call=%llu nmemb=%u first_index=%u lifted_key=%08x native_key=%08x\n",
                             comparator.comparPc,
                             static_cast<unsigned long long>(g_qsortDiffCalls), nmemb, firstMismatch,
                             guestKeys[firstMismatch], nativeEntries[firstMismatch].key);
            }
        }
        else if (qsortLogEnabled())
        {
            std::fprintf(stderr,
                         "[msae][qsort-diff] keys match call=%llu nmemb=%u tied_positions=%u\n",
                         static_cast<unsigned long long>(g_qsortDiffCalls), nmemb, tiedPositions);
        }
    }

    void noteQsortCall(uint32_t compar, uint32_t elemSize)
    {
        static std::mutex mutex;
        static std::map<std::pair<uint32_t, uint32_t>, uint64_t> counts;

        const std::lock_guard<std::mutex> lock(mutex);
        const uint64_t calls = ++counts[std::make_pair(compar, elemSize)];
        if (calls == 1u)
        {
            std::fprintf(stderr, "[msae][qsort] comparator=0x%08x elem_size=%u (native=%s)\n",
                         compar, elemSize,
                         (elemSize == 4u && findNativeBucketComparator(compar) != nullptr)
                             ? "render-bucket fast path"
                             : "lifted fallback");
        }
    }

    void reportQsortDiffSummary()
    {
        if (g_qsortDiffCalls == 0u)
        {
            return;
        }
        std::fprintf(stderr,
                     "[msae][qsort-diff] summary calls=%llu key_mismatches=%llu tie_positions=%llu\n",
                     static_cast<unsigned long long>(g_qsortDiffCalls),
                     static_cast<unsigned long long>(g_qsortDiffKeyMismatches),
                     static_cast<unsigned long long>(g_qsortDiffTiePositions));
    }

    void hostQsort(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        const uint32_t base = getRegU32(ctx, 4);
        const uint32_t nmemb = getRegU32(ctx, 5);
        const uint32_t elemSize = getRegU32(ctx, 6);
        const uint32_t compar = getRegU32(ctx, 7);

        const auto returnToCaller = [ctx]()
        {
            ctx->pc = getRegU32(ctx, 31);
        };

        if (!g_originalQsort)
        {
            returnToCaller();
            return;
        }

        // Re-entered from the lifted qsort's own recursion: the outer frame owns
        // the sort, so hand the call straight back to the lifted body.
        if (g_qsortLiftedDepth > 0)
        {
            ++g_qsortLiftedDepth;
            g_originalQsort(rdram, ctx, runtime);
            --g_qsortLiftedDepth;
            return;
        }

        if (qsortLogEnabled())
        {
            noteQsortCall(compar, elemSize);
        }

        const RenderBucketComparator *const nativeComparator =
            (elemSize == 4u) ? findNativeBucketComparator(compar) : nullptr;
        const bool nativeWanted = qsortNativeEnabled() && nativeComparator != nullptr;

        // The guest array has to be plain, in-bounds, aligned RDRAM before any
        // native write; nmemb <= 1 needs no work at all and cannot touch memory.
        const bool arrayInRdram =
            base < PS2_RAM_SIZE && (base & 3u) == 0u &&
            static_cast<uint64_t>(base) + static_cast<uint64_t>(nmemb) * 4u <= static_cast<uint64_t>(PS2_RAM_SIZE);

        if (nativeWanted && arrayInRdram)
        {
            if (nmemb < 2u)
            {
                returnToCaller();
                return;
            }

            std::vector<RenderBucketEntry> entries;
            if (gatherRenderBucketEntries(rdram, base, nmemb, *nativeComparator, entries))
            {
                sortRenderBucketEntries(entries, nativeComparator->descending);
                if (qsortDiffEnabled())
                {
                    // Compares the lifted qsort against `entries` and restores the
                    // input array, so the write below still installs the native order.
                    qsortDifferentialCheck(rdram, ctx, runtime, base, nmemb, *nativeComparator, entries);
                }
                writeRenderBucketEntries(rdram, base, nmemb, entries);
                returnToCaller();
                return;
            }
            else if (qsortLogEnabled())
            {
                static uint32_t s_gatherFailLogs = 0u;
                if (s_gatherFailLogs < 4u)
                {
                    ++s_gatherFailLogs;
                    std::fprintf(stderr,
                                 "[msae][qsort] native gather rejected compar=0x%08x base=%08x nmemb=%u\n",
                                 compar, base, nmemb);
                }
            }
        }

        // Every other comparator/size, plus any address or element pointer that is
        // not plain RDRAM. ctx->pc is deliberately left alone: on a normal return
        // the lifted body already parked it on $ra, and on a mid-sort yield it
        // must stay inside [kQsortGuestPc, kQsortGuestEndPc) so this hook reports
        // the yield back and the EE scheduler resumes the lifted body from there.
        ++g_qsortLiftedDepth;
        g_originalQsort(rdram, ctx, runtime);
        --g_qsortLiftedDepth;
    }

    bool realtimeTimerEnabled()
    {
        const char *env = std::getenv("MSAE_REALTIME_TIMER");
        return !(env != nullptr && env[0] == '0' && env[1] == '\0');
    }

    // Replaces guest GetTimerSystemTime (0x2A8DD8), which feeds sub_0025C5B0 /
    // sub_0025BDD8 for physics dt and race clock. Returns monotonic 147.456 MHz
    // PS2 BUSCLK ticks in 64-bit $v0 so simulation speed stays 1:1 with wall time
    // even when EeScheduler clamps pacing lag below MSAE_MAX_FPS.
    // MSAE_ASYNC_VIF1 native INTC_VIF1 handler. The guest handler 0x27FA00 is:
    //   if (*(u32*)0x32CA10 == 0) {
    //       while (GIF_STAT & 0xC00) {}         // APATH idle
    //       D_STAT = 4;                          // ack GIF channel
    //       GIF_CHCR = 0x185;                    // resume the PATH3 chain at GIF_TADR (TIE)
    //       while (!(GIF_STAT & 0x200)) {}       // OPH
    //       while (!(GIF_STAT & 0xC00)) {}       // APATH
    //   }
    //   VIF1_FBRST = 8;                          // STC
    // The worker cannot run guest code, so it calls this instead. The polls only
    // consume the transient GIF_STAT reads the runtime models, so they reduce to
    // the register writes (FBRST STC clears the transient counter).
    constexpr uint32_t kVif1IrqHandlerPc = 0x27FA00u;
    constexpr uint32_t kVif1IrqHandlerCode[] = {0x3c020033u, 0x8c42ca10u, 0x1440001du, 0x3c021000u,
                                                0x34423020u, 0x8c420000u, 0x30420c00u};

    bool nativeVif1IrqHandler(PS2Memory &mem)
    {
        const uint8_t *rdram = mem.getRDRAM();
        uint32_t skip = 0u;
        std::memcpy(&skip, rdram + 0x32CA10u, sizeof(skip));
        if (skip == 0u)
        {
            mem.writeIORegister(0x1000E010u, 4u);
            mem.writeIORegister(0x1000A000u, 0x185u);
        }
        mem.writeIORegister(0x10003C10u, 8u);
        return true;
    }

    void installAsyncVif1IrqHandler(PS2Runtime &runtime)
    {
        const char *e = std::getenv("MSAE_ASYNC_VIF1");
        if (e && e[0] == '0' && e[1] == '\0')
            return;
        const uint8_t *rdram = runtime.memory().getRDRAM();
        for (uint32_t i = 0; i < sizeof(kVif1IrqHandlerCode) / sizeof(kVif1IrqHandlerCode[0]); ++i)
        {
            uint32_t w = 0u;
            std::memcpy(&w, rdram + kVif1IrqHandlerPc + i * 4u, sizeof(w));
            if (w != kVif1IrqHandlerCode[i])
            {
                std::cerr << "[msae] async VIF1 disabled: INTC_VIF1 handler code mismatch" << std::endl;
                return;
            }
        }
        ps2InstallVif1AsyncIrqHandler(&runtime, kVif1IrqHandlerPc, nativeVif1IrqHandler);
        std::cerr << "[msae] async VIF1 worker enabled (MSAE_ASYNC_VIF1=1)" << std::endl;
    }

    void hostGetTimerSystemTime(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        (void)rdram;
        (void)runtime;
        static const auto s_epoch = std::chrono::steady_clock::now();
        const uint64_t ns = static_cast<uint64_t>(
            std::chrono::duration_cast<std::chrono::nanoseconds>(
                std::chrono::steady_clock::now() - s_epoch)
                .count());
        const uint64_t busClk =
            (ns / 1000000ull) * 147456ull + ((ns % 1000000ull) * 147456ull) / 1000000ull;
        setGuestRegisterLow64(ctx, 2, static_cast<int64_t>(busClk));
        ctx->pc = getRegU32(ctx, 31);
    }

    PS2Runtime::RecompiledFunction g_originalSkinA = nullptr;
    PS2Runtime::RecompiledFunction g_originalSkinB = nullptr;

    bool skinAuditEnabled()
    {
        const char *env = std::getenv("MSAE_SKIN_AUDIT");
        return env != nullptr && env[0] != '\0' && env[0] != '0';
    }

    uint32_t readGuestU32(const uint8_t *rdram, uint32_t addr)
    {
        const uint32_t phys = addr & 0x1FFFFFFFu;
        if (phys > 0x2000000u - 4u)
        {
            return 0u;
        }
        uint32_t v = 0u;
        std::memcpy(&v, rdram + phys, sizeof(v));
        return v;
    }

    struct SkinBucket
    {
        char type = 'A';
        uint32_t kernelPc = 0u;
        uint32_t norm = 0u;
        uint32_t pack = 0u;
        uint32_t calls = 0u;
        uint64_t verts = 0ull;
        double ms = 0.0;
        uint32_t chunkVerts = 0u;
        uint32_t qwc = 0u;
        uint32_t vu0CodeAddr = 0u;
    };

    struct SkinAuditStats
    {
        bool init = false;
        std::chrono::steady_clock::time_point winStart{};
        uint32_t totalCallsA = 0u;
        uint64_t totalVertsA = 0ull;
        double totalMsA = 0.0;
        uint32_t totalCallsB = 0u;
        uint64_t totalVertsB = 0ull;
        double totalMsB = 0.0;
        std::map<uint64_t, SkinBucket> buckets;

        void record(char type, uint32_t norm, uint32_t pack, uint32_t kernelPc,
                    uint32_t verts, uint32_t chunkVerts, uint32_t qwc,
                    uint32_t vu0CodeAddr, double dtMs, bool fresh)
        {
            const auto now = std::chrono::steady_clock::now();
            if (!init)
            {
                init = true;
                winStart = now;
            }
            if (type == 'A')
            {
                if (fresh) { ++totalCallsA; totalVertsA += verts; }
                totalMsA += dtMs;
            }
            else
            {
                if (fresh) { ++totalCallsB; totalVertsB += verts; }
                totalMsB += dtMs;
            }
            const uint64_t key = (static_cast<uint64_t>(static_cast<uint8_t>(type)) << 48) |
                                 (static_cast<uint64_t>(norm & 1u) << 40) |
                                 (static_cast<uint64_t>(pack & 1u) << 32) |
                                 static_cast<uint64_t>(kernelPc);
            SkinBucket &b = buckets[key];
            b.type = type;
            b.kernelPc = kernelPc;
            b.norm = norm;
            b.pack = pack;
            if (fresh) { ++b.calls; b.verts += verts; }
            b.ms += dtMs;
            b.chunkVerts = chunkVerts;
            b.qwc = qwc;
            b.vu0CodeAddr = vu0CodeAddr;
            maybePrint(now);
        }

        void maybePrint(std::chrono::steady_clock::time_point now)
        {
            const double winSec = std::chrono::duration<double>(now - winStart).count();
            if (winSec < 2.0)
            {
                return;
            }
            const uint32_t totCalls = totalCallsA + totalCallsB;
            if (totCalls > 0u)
            {
                std::fprintf(stderr,
                             "[skin:audit] win=%.2fs A(calls=%u verts=%llu ms=%.2f) B(calls=%u verts=%llu ms=%.2f) | totMs=%.2f\n",
                             winSec,
                             totalCallsA, static_cast<unsigned long long>(totalVertsA), totalMsA,
                             totalCallsB, static_cast<unsigned long long>(totalVertsB), totalMsB,
                             totalMsA + totalMsB);
                for (const auto &kv : buckets)
                {
                    const SkinBucket &b = kv.second;
                    std::fprintf(stderr,
                                 "[skin:audit:k] type=%c kernel=0x%08x norm=%u pack=%u calls=%u verts=%llu ms=%.2f chunk=%u qwc=%u vu0=0x%08x\n",
                                 b.type, b.kernelPc, b.norm, b.pack, b.calls,
                                 static_cast<unsigned long long>(b.verts), b.ms,
                                 b.chunkVerts, b.qwc, b.vu0CodeAddr);
                }
                std::fflush(stderr);
            }
            winStart = now;
            totalCallsA = 0u; totalVertsA = 0ull; totalMsA = 0.0;
            totalCallsB = 0u; totalVertsB = 0ull; totalMsB = 0.0;
            buckets.clear();
        }
    };

    SkinAuditStats g_skinAuditStats;

    bool skinDiffEnabled()
    {
        static const bool enabled = []()
        {
            const char *env = std::getenv("MSAE_SKIN_DIFF");
            return env && env[0] != '\0' && std::strcmp(env, "0") != 0;
        }();
        return enabled;
    }

    bool skinNativeEnabled()
    {
        static const bool enabled = []()
        {
            const char *env = std::getenv("MSAE_SKIN_NATIVE");
            return !(env && env[0] != '\0' && std::strcmp(env, "0") == 0);
        }();
        return enabled;
    }

    inline __m128 loadInt16x4ToFloatDiv4096(const void *ptr)
    {
        uint64_t raw64 = 0ull;
        std::memcpy(&raw64, ptr, sizeof(raw64));
        const __m128i v16 = _mm_cvtsi64_si128(static_cast<long long>(raw64));
        const __m128i v32 = _mm_srai_epi32(_mm_unpacklo_epi16(v16, v16), 16);
        return _mm_mul_ps(_mm_cvtepi32_ps(v32), _mm_set1_ps(0.000244140625f));
    }

    inline __m128 loadUInt16x4ToFloatDiv4096(const void *ptr)
    {
        uint64_t raw64 = 0ull;
        std::memcpy(&raw64, ptr, sizeof(raw64));
        const __m128i v16 = _mm_cvtsi64_si128(static_cast<long long>(raw64));
        const __m128i v32 = _mm_unpacklo_epi16(v16, _mm_setzero_si128());
        return _mm_mul_ps(_mm_cvtepi32_ps(v32), _mm_set1_ps(0.000244140625f));
    }

    inline void storePackedPos(uint8_t *dstPos8, __m128 posF, uint16_t origW)
    {
        const __m128 scaled = _mm_mul_ps(posF, _mm_set1_ps(4096.0f));
        const __m128i i32 = _mm_srai_epi32(_mm_cvttps_epi32(scaled), 4);
        const __m128i ppachMask = _mm_setr_epi8(0, 1, 4, 5, 8, 9, 12, 13, -1, -1, -1, -1, -1, -1, -1, -1);
        const __m128i i16 = _mm_shuffle_epi8(i32, ppachMask);
        uint64_t packed = static_cast<uint64_t>(_mm_cvtsi128_si64(i16));
        packed = (packed & 0x0000FFFFFFFFFFFFull) | (static_cast<uint64_t>(origW) << 48);
        std::memcpy(dstPos8, &packed, sizeof(packed));
    }

    inline void storePackedNormFtoi0(uint8_t *dstNorm4, __m128 normXyzF, float wAsFloat)
    {
        const __m128i xyzI32 = _mm_cvttps_epi32(normXyzF);
        alignas(16) int32_t tmp[4];
        _mm_store_si128(reinterpret_cast<__m128i *>(tmp), xyzI32);
        uint32_t wBits = 0u;
        std::memcpy(&wBits, &wAsFloat, sizeof(wBits));
        const uint32_t packed =
            (static_cast<uint32_t>(tmp[0]) & 0xFFu) |
            ((static_cast<uint32_t>(tmp[1]) & 0xFFu) << 8) |
            ((static_cast<uint32_t>(tmp[2]) & 0xFFu) << 16) |
            ((wBits & 0xFFu) << 24);
        std::memcpy(dstNorm4, &packed, sizeof(packed));
    }

    // Kernel A: sub_002870D0 (2-pose morph/damage blend, 32B input -> 8B pos + 4B norm)
    inline float vuFastNorm(float value)
    {
        uint32_t bits = 0u;
        std::memcpy(&bits, &value, sizeof(bits));
        const uint32_t exp = bits & 0x7F800000u;
        if (exp != 0u && exp != 0x7F800000u)
            return value;
        bits = (exp == 0u) ? (bits & 0x80000000u) : ((bits & 0x80000000u) | 0x7F7FFFFFu);
        std::memcpy(&value, &bits, sizeof(value));
        return value;
    }

    void nativeSkinA_2870D0(const uint8_t *rdram, uint32_t jobAddr, uint32_t srcAddr,
                            uint32_t verts, uint8_t *dstPos, uint8_t *dstNorm)
    {
        float blendArr[4];
        std::memcpy(blendArr, rdram + jobAddr + 0x20u, sizeof(blendArr));
        for (int c = 0; c < 4; ++c)
            blendArr[c] = vuFastNorm(blendArr[c]);
        const __m128 blend = _mm_loadu_ps(blendArr);
        const __m128 c127 = _mm_set1_ps(127.0f);
        const uint8_t *src = rdram + srcAddr;

        for (uint32_t i = 0u; i < verts; ++i)
        {
            const uint8_t *v = src + static_cast<size_t>(i) * 32u;
            uint16_t origW = 0u;
            std::memcpy(&origW, v + 6, sizeof(origW));

            const __m128 pos0 = loadInt16x4ToFloatDiv4096(v + 0x00);
            const __m128 dpos = loadInt16x4ToFloatDiv4096(v + 0x08);
            const __m128 posOut = _mm_add_ps(pos0, _mm_mul_ps(blend, dpos));
            storePackedPos(dstPos + static_cast<size_t>(i) * 8u, posOut, origW);

            const __m128 n0 = loadInt16x4ToFloatDiv4096(v + 0x10);
            const __m128 dn = loadInt16x4ToFloatDiv4096(v + 0x18);
            const __m128 nSum = _mm_add_ps(n0, _mm_mul_ps(blend, dn));

            alignas(16) float nf[4];
            _mm_store_ps(nf, nSum);
            const float len2 = (nf[0] * nf[0] + nf[1] * nf[1]) + nf[2] * nf[2];
            const float den = std::sqrt(std::fabs(len2));
            const float q = (den != 0.0f) ? (1.0f / den) : std::numeric_limits<float>::max();
            const __m128 nScaled = _mm_mul_ps(_mm_mul_ps(nSum, _mm_set1_ps(q)), c127);
            storePackedNormFtoi0(dstNorm + static_cast<size_t>(i) * 4u, nScaled, 1.0f);
        }
    }

    inline __m128 mulMat4Pos(const float *m, __m128 pos)
    {
        const __m128 c0 = _mm_loadu_ps(m + 0);
        const __m128 c1 = _mm_loadu_ps(m + 4);
        const __m128 c2 = _mm_loadu_ps(m + 8);
        const __m128 c3 = _mm_loadu_ps(m + 12);
        const __m128 px = _mm_shuffle_ps(pos, pos, _MM_SHUFFLE(0, 0, 0, 0));
        const __m128 py = _mm_shuffle_ps(pos, pos, _MM_SHUFFLE(1, 1, 1, 1));
        const __m128 pz = _mm_shuffle_ps(pos, pos, _MM_SHUFFLE(2, 2, 2, 2));
        __m128 acc = _mm_mul_ps(c0, px);
        acc = _mm_add_ps(acc, _mm_mul_ps(c1, py));
        acc = _mm_add_ps(acc, _mm_mul_ps(c2, pz));
        return _mm_add_ps(acc, c3);
    }

    inline __m128 mulMat3Norm(const float *m, __m128 n)
    {
        const __m128 c0 = _mm_loadu_ps(m + 0);
        const __m128 c1 = _mm_loadu_ps(m + 4);
        const __m128 c2 = _mm_loadu_ps(m + 8);
        const __m128 nx = _mm_shuffle_ps(n, n, _MM_SHUFFLE(0, 0, 0, 0));
        const __m128 ny = _mm_shuffle_ps(n, n, _MM_SHUFFLE(1, 1, 1, 1));
        const __m128 nz = _mm_shuffle_ps(n, n, _MM_SHUFFLE(2, 2, 2, 2));
        __m128 acc = _mm_mul_ps(c0, nx);
        acc = _mm_add_ps(acc, _mm_mul_ps(c1, ny));
        return _mm_add_ps(acc, _mm_mul_ps(c2, nz));
    }

    // Kernel B1: sub_002893B0 (2-bone skinning, 48B per 2 verts -> 8B pos + 4B norm each)
    void nativeSkinB_2893B0(const uint8_t *rdram, const float *vu0Data, uint32_t srcAddr,
                            uint32_t verts, uint8_t *dstPos, uint8_t *dstNorm)
    {
        const __m128 c127 = _mm_set1_ps(127.0f);
        const uint8_t *src = rdram + srcAddr;
        const uint32_t pairs = verts >> 1;

        for (uint32_t p = 0u; p < pairs; ++p)
        {
            const uint8_t *blk = src + static_cast<size_t>(p) * 48u;
            uint16_t origW0 = 0u, origW1 = 0u;
            int16_t normW0 = 0, normW1 = 0;
            std::memcpy(&origW0, blk + 0x06, sizeof(origW0));
            std::memcpy(&origW1, blk + 0x0E, sizeof(origW1));
            std::memcpy(&normW0, blk + 0x26, sizeof(normW0));
            std::memcpy(&normW1, blk + 0x2E, sizeof(normW1));

            const __m128 pos0 = loadInt16x4ToFloatDiv4096(blk + 0x00);
            const __m128 pos1 = loadInt16x4ToFloatDiv4096(blk + 0x08);
            const __m128 w01 = loadUInt16x4ToFloatDiv4096(blk + 0x10);
            const __m128 n0 = loadInt16x4ToFloatDiv4096(blk + 0x20);
            const __m128 n1 = loadInt16x4ToFloatDiv4096(blk + 0x28);

            const float *m0a = vu0Data + (static_cast<uint32_t>(blk[0x18]) << 2);
            const float *m0b = vu0Data + (static_cast<uint32_t>(blk[0x19]) << 2);
            const float *m1a = vu0Data + (static_cast<uint32_t>(blk[0x1A]) << 2);
            const float *m1b = vu0Data + (static_cast<uint32_t>(blk[0x1B]) << 2);

            const __m128 p0a = mulMat4Pos(m0a, pos0);
            const __m128 p0b = mulMat4Pos(m0b, pos0);
            const __m128 p1a = mulMat4Pos(m1a, pos1);
            const __m128 p1b = mulMat4Pos(m1b, pos1);

            const __m128 wx = _mm_shuffle_ps(w01, w01, _MM_SHUFFLE(0, 0, 0, 0));
            const __m128 wy = _mm_shuffle_ps(w01, w01, _MM_SHUFFLE(1, 1, 1, 1));
            const __m128 wz = _mm_shuffle_ps(w01, w01, _MM_SHUFFLE(2, 2, 2, 2));
            const __m128 ww = _mm_shuffle_ps(w01, w01, _MM_SHUFFLE(3, 3, 3, 3));

            const __m128 pos0Out = _mm_add_ps(_mm_mul_ps(p0a, wx), _mm_mul_ps(p0b, wy));
            const __m128 pos1Out = _mm_add_ps(_mm_mul_ps(p1a, wz), _mm_mul_ps(p1b, ww));

            const size_t idx0 = static_cast<size_t>(p) * 2u;
            storePackedPos(dstPos + idx0 * 8u, pos0Out, origW0);
            storePackedPos(dstPos + (idx0 + 1u) * 8u, pos1Out, origW1);

            const __m128 n0Out = _mm_mul_ps(mulMat3Norm(m0a, n0), c127);
            const __m128 n1Out = _mm_mul_ps(mulMat3Norm(m1a, n1), c127);
            storePackedNormFtoi0(dstNorm + idx0 * 4u, n0Out, static_cast<float>(normW0) * 0.000244140625f);
            storePackedNormFtoi0(dstNorm + (idx0 + 1u) * 4u, n1Out, static_cast<float>(normW1) * 0.000244140625f);
        }
    }

    // Kernel B2: sub_00289770 (4-bone skinning, 32B per vert -> 8B pos + 4B norm each)
    void nativeSkinB_289770(const uint8_t *rdram, const float *vu0Data, uint32_t srcAddr,
                            uint32_t verts, uint8_t *dstPos, uint8_t *dstNorm)
    {
        const __m128 c127 = _mm_set1_ps(127.0f);
        const uint8_t *src = rdram + srcAddr;

        for (uint32_t i = 0u; i < verts; ++i)
        {
            const uint8_t *v = src + static_cast<size_t>(i) * 32u;
            uint16_t origW = 0u;
            int16_t normW = 0;
            std::memcpy(&origW, v + 0x06, sizeof(origW));
            std::memcpy(&normW, v + 0x1E, sizeof(normW));

            const __m128 pos = loadInt16x4ToFloatDiv4096(v + 0x00);
            const __m128 w = loadUInt16x4ToFloatDiv4096(v + 0x08);
            const __m128 norm = loadInt16x4ToFloatDiv4096(v + 0x18);

            const float *m0 = vu0Data + (static_cast<uint32_t>(v[0x10]) << 2);
            const float *m1 = vu0Data + (static_cast<uint32_t>(v[0x11]) << 2);
            const float *m2 = vu0Data + (static_cast<uint32_t>(v[0x12]) << 2);
            const float *m3 = vu0Data + (static_cast<uint32_t>(v[0x13]) << 2);

            const __m128 wx = _mm_shuffle_ps(w, w, _MM_SHUFFLE(0, 0, 0, 0));
            const __m128 wy = _mm_shuffle_ps(w, w, _MM_SHUFFLE(1, 1, 1, 1));
            const __m128 wz = _mm_shuffle_ps(w, w, _MM_SHUFFLE(2, 2, 2, 2));
            const __m128 ww = _mm_shuffle_ps(w, w, _MM_SHUFFLE(3, 3, 3, 3));

            __m128 acc = _mm_mul_ps(mulMat4Pos(m0, pos), wx);
            acc = _mm_add_ps(acc, _mm_mul_ps(mulMat4Pos(m1, pos), wy));
            acc = _mm_add_ps(acc, _mm_mul_ps(mulMat4Pos(m2, pos), wz));
            acc = _mm_add_ps(acc, _mm_mul_ps(mulMat4Pos(m3, pos), ww));
            storePackedPos(dstPos + static_cast<size_t>(i) * 8u, acc, origW);

            const __m128 nOut = _mm_mul_ps(mulMat3Norm(m0, norm), c127);
            storePackedNormFtoi0(dstNorm + static_cast<size_t>(i) * 4u, nOut, static_cast<float>(normW) * 0.000244140625f);
        }
    }

    struct SkinDiffStats
    {
        std::atomic<uint64_t> callsA{0};
        std::atomic<uint64_t> callsB1{0};
        std::atomic<uint64_t> callsB2{0};
        std::atomic<uint64_t> vertsTotal{0};
        std::atomic<uint64_t> posByteMismatches{0};
        std::atomic<uint64_t> normByteMismatches{0};
        std::atomic<uint64_t> posGt1Count{0};
        std::atomic<uint64_t> normGt1Count{0};
        std::atomic<uint64_t> wMismatchCount{0};
        std::atomic<uint64_t> b3MismatchCount{0};
        std::atomic<int32_t> maxPosDelta{0};
        std::atomic<int32_t> maxNormDelta{0};
        std::atomic<uint32_t> printedSamples{0};
        std::mutex printMutex;
        std::chrono::steady_clock::time_point lastReport = std::chrono::steady_clock::now();

        void record(const char *tag, uint32_t kernelPc, uint32_t verts,
                    const uint8_t *origPos, const uint8_t *natPos,
                    const uint8_t *origNorm, const uint8_t *natNorm,
                    const float *extraF)
        {
            if (kernelPc == 0x2870D0u) callsA.fetch_add(1u, std::memory_order_relaxed);
            else if (kernelPc == 0x2893B0u) callsB1.fetch_add(1u, std::memory_order_relaxed);
            else callsB2.fetch_add(1u, std::memory_order_relaxed);
            vertsTotal.fetch_add(verts, std::memory_order_relaxed);

            uint64_t pm = 0u, nm = 0u, gt1P = 0u, gt1N = 0u, wBad = 0u, b3Bad = 0u;
            int32_t localMaxP = 0, localMaxN = 0;
            uint32_t firstBadV = 0u;
            bool hasGt1 = false;

            for (uint32_t v = 0u; v < verts; ++v)
            {
                int16_t op[4], np[4];
                std::memcpy(op, origPos + v * 8u, 8);
                std::memcpy(np, natPos + v * 8u, 8);
                for (int c = 0; c < 3; ++c)
                {
                    const int32_t d = std::abs(static_cast<int32_t>(op[c]) - static_cast<int32_t>(np[c]));
                    if (d > localMaxP) localMaxP = d;
                    if (d > 1) { ++gt1P; if (!hasGt1) { firstBadV = v; hasGt1 = true; } }
                }
                if (op[3] != np[3]) { ++wBad; if (!hasGt1) { firstBadV = v; hasGt1 = true; } }

                for (int c = 0; c < 3; ++c)
                {
                    const int8_t on = static_cast<int8_t>(origNorm[v * 4u + c]);
                    const int8_t nn = static_cast<int8_t>(natNorm[v * 4u + c]);
                    const int32_t d = std::abs(static_cast<int32_t>(on) - static_cast<int32_t>(nn));
                    if (d > localMaxN) localMaxN = d;
                    if (d > 1) { ++gt1N; if (!hasGt1) { firstBadV = v; hasGt1 = true; } }
                }
                if (origNorm[v * 4u + 3u] != natNorm[v * 4u + 3u])
                {
                    ++b3Bad;
                    if (!hasGt1) { firstBadV = v; hasGt1 = true; }
                }
            }

            for (uint32_t i = 0u; i < verts * 8u; ++i)
                if (origPos[i] != natPos[i]) ++pm;
            for (uint32_t i = 0u; i < verts * 4u; ++i)
                if (origNorm[i] != natNorm[i]) ++nm;

            if (pm > 0u) posByteMismatches.fetch_add(pm, std::memory_order_relaxed);
            if (nm > 0u) normByteMismatches.fetch_add(nm, std::memory_order_relaxed);
            if (gt1P > 0u) posGt1Count.fetch_add(gt1P, std::memory_order_relaxed);
            if (gt1N > 0u) normGt1Count.fetch_add(gt1N, std::memory_order_relaxed);
            if (wBad > 0u) wMismatchCount.fetch_add(wBad, std::memory_order_relaxed);
            if (b3Bad > 0u) b3MismatchCount.fetch_add(b3Bad, std::memory_order_relaxed);

            int32_t prevP = maxPosDelta.load(std::memory_order_relaxed);
            while (localMaxP > prevP && !maxPosDelta.compare_exchange_weak(prevP, localMaxP)) {}
            int32_t prevN = maxNormDelta.load(std::memory_order_relaxed);
            while (localMaxN > prevN && !maxNormDelta.compare_exchange_weak(prevN, localMaxN)) {}

            std::lock_guard<std::mutex> lock(printMutex);
            if (hasGt1 && printedSamples.load(std::memory_order_relaxed) < 16u)
            {
                const uint32_t sampleIdx = printedSamples.fetch_add(1u, std::memory_order_relaxed) + 1u;
                int16_t op[4], np[4];
                std::memcpy(op, origPos + firstBadV * 8u, 8);
                std::memcpy(np, natPos + firstBadV * 8u, 8);
                std::fprintf(stderr,
                             "[skin:diff:gt1 #%u] tag=%s k=0x%08x v=%u/%u b=(%.4g,%.4g,%.4g,%.4g) pos orig=(%d,%d,%d,%u) nat=(%d,%d,%d,%u) norm orig=(%d,%d,%d,0x%02x) nat=(%d,%d,%d,0x%02x)\n",
                             sampleIdx, tag, kernelPc, firstBadV, verts,
                             extraF[0], extraF[1], extraF[2], extraF[3],
                             op[0], op[1], op[2], static_cast<uint16_t>(op[3]),
                             np[0], np[1], np[2], static_cast<uint16_t>(np[3]),
                             static_cast<int8_t>(origNorm[firstBadV * 4u + 0u]),
                             static_cast<int8_t>(origNorm[firstBadV * 4u + 1u]),
                             static_cast<int8_t>(origNorm[firstBadV * 4u + 2u]),
                             origNorm[firstBadV * 4u + 3u],
                             static_cast<int8_t>(natNorm[firstBadV * 4u + 0u]),
                             static_cast<int8_t>(natNorm[firstBadV * 4u + 1u]),
                             static_cast<int8_t>(natNorm[firstBadV * 4u + 2u]),
                             natNorm[firstBadV * 4u + 3u]);
                std::fflush(stderr);
            }

            const auto now = std::chrono::steady_clock::now();
            if (std::chrono::duration<double>(now - lastReport).count() >= 2.0)
            {
                lastReport = now;
                std::fprintf(stderr,
                             "[skin:diff] A=%llu B1=%llu B2=%llu verts=%llu maxPosD=%d maxNormD=%d gt1(pos=%llu norm=%llu) wBad=%llu b3Bad=%llu byteDiff(pos=%llu norm=%llu)\n",
                             static_cast<unsigned long long>(callsA.load(std::memory_order_relaxed)),
                             static_cast<unsigned long long>(callsB1.load(std::memory_order_relaxed)),
                             static_cast<unsigned long long>(callsB2.load(std::memory_order_relaxed)),
                             static_cast<unsigned long long>(vertsTotal.load(std::memory_order_relaxed)),
                             maxPosDelta.load(std::memory_order_relaxed),
                             maxNormDelta.load(std::memory_order_relaxed),
                             static_cast<unsigned long long>(posGt1Count.load(std::memory_order_relaxed)),
                             static_cast<unsigned long long>(normGt1Count.load(std::memory_order_relaxed)),
                             static_cast<unsigned long long>(wMismatchCount.load(std::memory_order_relaxed)),
                             static_cast<unsigned long long>(b3MismatchCount.load(std::memory_order_relaxed)),
                             static_cast<unsigned long long>(posByteMismatches.load(std::memory_order_relaxed)),
                             static_cast<unsigned long long>(normByteMismatches.load(std::memory_order_relaxed)));
                std::fflush(stderr);
            }
        }
    };

    SkinDiffStats g_skinDiffStats;

    void skinHookA(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        const bool fresh = (ctx->pc == 0x286078u);
        const uint32_t job = getRegU32(ctx, 4) & 0x1FFFFFFFu;
        const uint32_t srcAddr = getRegU32(ctx, 5) & 0x1FFFFFFFu;
        const uint32_t dstPosAddr = getRegU32(ctx, 6) & 0x1FFFFFFFu;
        uint32_t isPacked = 0u, hasNorm = 0u, verts = 0u, chunkVerts = 0u, qwc = 0u, vu0Code = 0u, kernelPc = 0u;
        bool eligible = false;

        if (fresh && job + 0x68u <= PS2_RAM_SIZE)
        {
            const uint32_t hdrPtr = readGuestU32(rdram, job) & 0x1FFFFFFFu;
            isPacked = (hdrPtr != 0u && hdrPtr + 0x44u <= PS2_RAM_SIZE &&
                        (readGuestU32(rdram, hdrPtr + 0x40u) & 0x4000u) != 0u) ? 1u : 0u;
            hasNorm = (readGuestU32(rdram, job + 0x48u) != 0u) ? 1u : 0u;
            verts = readGuestU32(rdram, job + 0x4Cu);
            chunkVerts = readGuestU32(rdram, job + 0x50u);
            qwc = readGuestU32(rdram, job + 0x54u);
            vu0Code = readGuestU32(rdram, job + 0x5Cu);
            kernelPc = readGuestU32(rdram, job + 0x64u);
            const uint32_t dstNormAddr = dstPosAddr + (verts << 3);
            const uint32_t dstNormAlignedBytes = ((verts + 3u) & ~3u) * 4u;
            eligible = (hasNorm != 0u && isPacked != 0u && kernelPc == 0x2870D0u &&
                        verts > 0u && (verts & 1u) == 0u &&
                        srcAddr + verts * 32u <= PS2_RAM_SIZE &&
                        dstPosAddr + verts * 8u <= PS2_RAM_SIZE &&
                        dstNormAddr + dstNormAlignedBytes <= PS2_RAM_SIZE);
        }

        const bool doAudit = skinAuditEnabled();
        const bool doDiff = skinDiffEnabled() && eligible;
        const bool doNative = skinNativeEnabled() && eligible && !doDiff;

        const auto t0 = doAudit ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{};

        if (doNative)
        {
            nativeSkinA_2870D0(rdram, job, srcAddr, verts, rdram + dstPosAddr, rdram + dstPosAddr + (verts << 3));
            ctx->pc = getRegU32(ctx, 31);
        }
        else if (doDiff)
        {
            const uint32_t ra = getRegU32(ctx, 31);
            std::vector<uint8_t> natPos(static_cast<size_t>(verts) * 8u);
            std::vector<uint8_t> natNorm(static_cast<size_t>(verts) * 4u);
            nativeSkinA_2870D0(rdram, job, srcAddr, verts, natPos.data(), natNorm.data());
            if (g_originalSkinA)
            {
                g_originalSkinA(rdram, ctx, runtime);
            }
            if (ctx->pc == ra)
            {
                const float *blendF = reinterpret_cast<const float *>(rdram + job + 0x20u);
                g_skinDiffStats.record("A", kernelPc, verts,
                                       rdram + dstPosAddr, natPos.data(),
                                       rdram + dstPosAddr + (verts << 3), natNorm.data(), blendF);
            }
        }
        else
        {
            if (g_originalSkinA)
            {
                g_originalSkinA(rdram, ctx, runtime);
            }
        }

        if (doAudit)
        {
            const double dtMs = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
            g_skinAuditStats.record('A', hasNorm, isPacked, kernelPc, verts, chunkVerts, qwc, vu0Code, dtMs, fresh);
        }
    }

    void skinHookB(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        const bool fresh = (ctx->pc == 0x288718u);
        const uint32_t job = getRegU32(ctx, 4) & 0x1FFFFFFFu;
        const uint32_t srcAddr = getRegU32(ctx, 5) & 0x1FFFFFFFu;
        const uint32_t dstPosAddr = getRegU32(ctx, 6) & 0x1FFFFFFFu;
        uint32_t isPacked = 0u, hasNorm = 0u, verts = 0u, chunkVerts = 0u, qwc = 0u, vu0Code = 0u, kernelPc = 0u;
        uint32_t boneChainAddr = 0u;
        bool eligible = false;

        if (fresh && job + 0xACu <= PS2_RAM_SIZE)
        {
            boneChainAddr = readGuestU32(rdram, job + 0x48u);
            hasNorm = (readGuestU32(rdram, job + 0x84u) != 0u) ? 1u : 0u;
            isPacked = (readGuestU32(rdram, job + 0x88u) != 0u) ? 1u : 0u;
            verts = readGuestU32(rdram, job + 0x8Cu);
            chunkVerts = readGuestU32(rdram, job + 0x90u);
            qwc = readGuestU32(rdram, job + 0x94u);
            vu0Code = readGuestU32(rdram, job + 0x9Cu);
            kernelPc = readGuestU32(rdram, job + 0xA8u);
            const uint32_t srcBytes = (kernelPc == 0x2893B0u) ? (verts * 24u) : (verts * 32u);
            const uint32_t dstNormAddr = dstPosAddr + (verts << 3);
            const uint32_t dstNormAlignedBytes = ((verts + 3u) & ~3u) * 4u;
            eligible = (hasNorm != 0u && isPacked != 0u &&
                        (kernelPc == 0x2893B0u || kernelPc == 0x289770u) &&
                        verts > 0u && (verts & 1u) == 0u &&
                        boneChainAddr != 0u &&
                        srcAddr + srcBytes <= PS2_RAM_SIZE &&
                        dstPosAddr + verts * 8u <= PS2_RAM_SIZE &&
                        dstNormAddr + dstNormAlignedBytes <= PS2_RAM_SIZE);
        }

        const bool doAudit = skinAuditEnabled();
        const bool doDiff = skinDiffEnabled() && eligible;
        const bool doNative = skinNativeEnabled() && eligible && !doDiff;

        const auto t0 = doAudit ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{};

        if (doNative)
        {
            runtime->Store32(rdram, ctx, 0x10008020u, 0u);
            runtime->Store32(rdram, ctx, 0x10008030u, boneChainAddr);
            runtime->Store32(rdram, ctx, 0x10008000u, 0x104u);
            const float *vu0Data = reinterpret_cast<const float *>(runtime->memory().getVU0Data());
            uint8_t *dstPos = rdram + dstPosAddr;
            uint8_t *dstNorm = dstPos + (verts << 3);
            if (kernelPc == 0x2893B0u)
            {
                nativeSkinB_2893B0(rdram, vu0Data, srcAddr, verts, dstPos, dstNorm);
            }
            else
            {
                nativeSkinB_289770(rdram, vu0Data, srcAddr, verts, dstPos, dstNorm);
            }
            ctx->pc = getRegU32(ctx, 31);
        }
        else if (doDiff)
        {
            const uint32_t ra = getRegU32(ctx, 31);
            if (g_originalSkinB)
            {
                g_originalSkinB(rdram, ctx, runtime);
            }
            if (ctx->pc == ra)
            {
                const float *vu0Data = reinterpret_cast<const float *>(runtime->memory().getVU0Data());
                std::vector<uint8_t> natPos(static_cast<size_t>(verts) * 8u);
                std::vector<uint8_t> natNorm(static_cast<size_t>(verts) * 4u);
                if (kernelPc == 0x2893B0u)
                {
                    nativeSkinB_2893B0(rdram, vu0Data, srcAddr, verts, natPos.data(), natNorm.data());
                }
                else
                {
                    nativeSkinB_289770(rdram, vu0Data, srcAddr, verts, natPos.data(), natNorm.data());
                }
                static const float kZero4[4] = {0.0f, 0.0f, 0.0f, 0.0f};
                g_skinDiffStats.record("B", kernelPc, verts,
                                       rdram + dstPosAddr, natPos.data(),
                                       rdram + dstPosAddr + (verts << 3), natNorm.data(), kZero4);
            }
        }
        else
        {
            if (g_originalSkinB)
            {
                g_originalSkinB(rdram, ctx, runtime);
            }
        }

        if (doAudit)
        {
            const double dtMs = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
            g_skinAuditStats.record('B', hasNorm, isPacked, kernelPc, verts, chunkVerts, qwc, vu0Code, dtMs, fresh);
        }
    }

    struct HostIpuDecoder
    {
        AVCodecContext *codecCtx = nullptr;
        AVFrame *frame = nullptr;
        AVPacket *packet = nullptr;
        SwsContext *swsCtx = nullptr;
        int width = 0;
        int height = 0;
        std::vector<uint8_t> rgbaBuf;
        std::vector<uint8_t> frameBytes;

        bool ensureOpen(int w, int h)
        {
            if (codecCtx && width == w && height == h)
            {
                return true;
            }
            if (swsCtx)
            {
                sws_freeContext(swsCtx);
                swsCtx = nullptr;
            }
            if (codecCtx)
            {
                avcodec_free_context(&codecCtx);
            }
            if (!frame)
            {
                frame = av_frame_alloc();
            }
            if (!packet)
            {
                packet = av_packet_alloc();
            }
            const AVCodec *codec = avcodec_find_decoder(AV_CODEC_ID_IPU);
            if (!codec || !frame || !packet)
            {
                std::fprintf(stderr, "[ipu] AV_CODEC_ID_IPU decoder not available\n");
                return false;
            }
            codecCtx = avcodec_alloc_context3(codec);
            if (!codecCtx)
            {
                return false;
            }
            codecCtx->width = w;
            codecCtx->height = h;
            if (avcodec_open2(codecCtx, codec, nullptr) < 0)
            {
                avcodec_free_context(&codecCtx);
                std::fprintf(stderr, "[ipu] avcodec_open2 failed for %dx%d\n", w, h);
                return false;
            }
            width = w;
            height = h;
            rgbaBuf.resize(static_cast<size_t>(w) * static_cast<size_t>(h) * 4u);
            return true;
        }

        bool decodeToMacroblocks(const uint8_t *data, size_t size, int w, int h, uint8_t *dst)
        {
            if (!ensureOpen(w, h))
            {
                return false;
            }
            frameBytes.resize(size + AV_INPUT_BUFFER_PADDING_SIZE);
            std::memcpy(frameBytes.data(), data, size);
            std::memset(frameBytes.data() + size, 0, AV_INPUT_BUFFER_PADDING_SIZE);

            av_packet_unref(packet);
            packet->data = frameBytes.data();
            packet->size = static_cast<int>(size);

            int ret = avcodec_send_packet(codecCtx, packet);
            if (ret < 0)
            {
                avcodec_flush_buffers(codecCtx);
                return false;
            }
            ret = avcodec_receive_frame(codecCtx, frame);
            if (ret < 0)
            {
                return false;
            }

            const AVPixelFormat srcFmt = static_cast<AVPixelFormat>(frame->format);
            swsCtx = sws_getCachedContext(swsCtx,
                                          frame->width, frame->height, srcFmt,
                                          w, h, AV_PIX_FMT_RGBA,
                                          SWS_BILINEAR, nullptr, nullptr, nullptr);
            if (!swsCtx)
            {
                return false;
            }

            uint8_t *dstSlice[1] = {rgbaBuf.data()};
            int dstStride[1] = {w * 4};
            sws_scale(swsCtx, frame->data, frame->linesize, 0, frame->height, dstSlice, dstStride);

            // Pack linear RGBA into 16x16 macroblocks (PS2 IDEC OFM=0 RGBA32 format)
            // with PS2 GS opaque alpha (0x80).
            const int mbCols = (w + 15) / 16;
            const int mbRows = (h + 15) / 16;
            uint8_t *out = dst;
            for (int mbY = 0; mbY < mbRows; ++mbY)
            {
                for (int mbX = 0; mbX < mbCols; ++mbX)
                {
                    for (int py = 0; py < 16; ++py)
                    {
                        const int y = std::min(mbY * 16 + py, h - 1);
                        const uint8_t *srcRow = rgbaBuf.data() + static_cast<size_t>(y) * static_cast<size_t>(w) * 4u;
                        for (int px = 0; px < 16; ++px)
                        {
                            const int x = std::min(mbX * 16 + px, w - 1);
                            const uint8_t *p = srcRow + static_cast<size_t>(x) * 4u;
                            out[0] = p[0];
                            out[1] = p[1];
                            out[2] = p[2];
                            out[3] = 0x80u;
                            out += 4;
                        }
                    }
                }
            }
            return true;
        }
    };

    HostIpuDecoder g_hostIpuDecoder;
    PS2Runtime::RecompiledFunction g_guestIpuRefill = nullptr;

    void hostDecodeIpuFrame(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        const uint32_t callerRa = getRegU32(ctx, 31);
        const uint32_t s0 = getRegU32(ctx, 4) & 0x1FFFFFFFu;
        const uint32_t outBuf = getRegU32(ctx, 5) & 0x1FFFFFFFu;
        const int width = static_cast<int>(*reinterpret_cast<uint32_t *>(rdram + ((s0 + 0x3Cu) & 0x1FFFFFFFu)));
        const int height = static_cast<int>(*reinterpret_cast<uint32_t *>(rdram + ((s0 + 0x40u) & 0x1FFFFFFFu)));
        const uint32_t ringBase = *reinterpret_cast<uint32_t *>(rdram + ((s0 + 0x48u) & 0x1FFFFFFFu)) & 0x1FFFFFFFu;
        const uint32_t ringSize = *reinterpret_cast<uint32_t *>(rdram + ((s0 + 0x4Cu) & 0x1FFFFFFFu));

        if (width <= 0 || height <= 0 || width > 1024 || height > 1024 ||
            ringBase == 0u || ringSize == 0u || ringBase + ringSize > 0x2000000u ||
            outBuf == 0u || outBuf + static_cast<uint32_t>(((width + 15) / 16) * ((height + 15) / 16) * 1024) > 0x2000000u)
        {
            ctx->pc = callerRa;
            return;
        }

        uint32_t readPtr = *reinterpret_cast<uint32_t *>(rdram + ((s0 + 0x58u) & 0x1FFFFFFFu)) & 0x1FFFFFFFu;
        if (readPtr < ringBase || readPtr >= ringBase + ringSize)
        {
            readPtr = ringBase;
        }
        *reinterpret_cast<uint32_t *>(rdram + ((s0 + 0x54u) & 0x1FFFFFFFu)) = readPtr;

        std::vector<uint8_t> frameData;
        frameData.reserve(32768u);
        uint32_t cursor = readPtr;
        bool foundEnd = false;

        for (int attempt = 0; attempt < 32 && !foundEnd; ++attempt)
        {
            const uint32_t writePtr = *reinterpret_cast<uint32_t *>(rdram + ((s0 + 0x50u) & 0x1FFFFFFFu)) & 0x1FFFFFFFu;
            uint32_t avail = 0u;
            if (writePtr >= cursor)
            {
                avail = writePtr - cursor;
            }
            else if (writePtr >= ringBase && writePtr < ringBase + ringSize)
            {
                avail = (ringBase + ringSize - cursor) + (writePtr - ringBase);
            }

            while (avail > 0u)
            {
                const uint8_t b = rdram[cursor];
                frameData.push_back(b);
                ++cursor;
                if (cursor >= ringBase + ringSize)
                {
                    cursor = ringBase;
                }
                --avail;

                const size_t n = frameData.size();
                if (n >= 4u &&
                    frameData[n - 4u] == 0x00u &&
                    frameData[n - 3u] == 0x00u &&
                    frameData[n - 2u] == 0x01u &&
                    (frameData[n - 1u] == 0xB0u || frameData[n - 1u] == 0xB1u))
                {
                    foundEnd = true;
                    break;
                }
                if (n >= 256u * 1024u)
                {
                    break;
                }
            }

            if (foundEnd || frameData.size() >= 256u * 1024u)
            {
                break;
            }

            // Pull the next 32 KiB chunk into the guest ring buffer via 0x25EA98(s0, 1).
            *reinterpret_cast<uint32_t *>(rdram + ((s0 + 0x54u) & 0x1FFFFFFFu)) = cursor;
            *reinterpret_cast<uint32_t *>(rdram + ((s0 + 0x58u) & 0x1FFFFFFFu)) = cursor;
            if (!g_guestIpuRefill)
            {
                break;
            }
            R5900Context saved = *ctx;
            ctx->r[4] = _mm_set_epi32(0, 0, 0, static_cast<int>(s0));
            ctx->r[5] = _mm_set_epi32(0, 0, 0, 1);
            ctx->r[31] = _mm_setzero_si128();
            ctx->pc = 0x25EA98u;
            uint32_t steps = 0u;
            while (ctx->pc != 0u && steps < 65536u)
            {
                ++steps;
                auto fn = runtime->lookupFunction(ctx->pc);
                if (!fn)
                {
                    break;
                }
                fn(rdram, ctx, runtime);
            }
            const uint32_t refillRes = getRegU32(ctx, 2);
            *ctx = saved;
            if (refillRes == 0u)
            {
                break;
            }
        }

        *reinterpret_cast<uint32_t *>(rdram + ((s0 + 0x54u) & 0x1FFFFFFFu)) = cursor;
        *reinterpret_cast<uint32_t *>(rdram + ((s0 + 0x58u) & 0x1FFFFFFFu)) = cursor;

        if (!foundEnd || frameData.size() < 8u)
        {
            ctx->pc = callerRa;
            return;
        }

        const bool ok = g_hostIpuDecoder.decodeToMacroblocks(
            frameData.data(), frameData.size(), width, height, rdram + outBuf);

        static int s_ipuLogCount = 0;
        if (s_ipuLogCount < 8)
        {
            ++s_ipuLogCount;
            std::fprintf(stderr, "[ipu] frame #%d %dx%d bytes=%zu out=%08x ok=%d\n",
                         s_ipuLogCount, width, height, frameData.size(), outBuf, ok ? 1 : 0);
        }
        ctx->pc = callerRa;
    }
} // namespace

void startEeSamplerIfEnabled(std::atomic<bool> &stopFlag);
void joinEeSampler();

int main(int argc, char *argv[])
{
    if (argc >= 2 && argv[1] && std::strcmp(argv[1], "--dump-textures") == 0)
    {
        if (argc < 4 || !argv[2] || !argv[3])
        {
            std::cerr << "Usage: msae_recomp --dump-textures <game_data_dir> <out_dir>" << std::endl;
            return 2;
        }
        return msaeDumpAllTexturesFromPaks(std::filesystem::path(argv[2]), std::filesystem::path(argv[3]));
    }

    installTerminateLogger();

    try
    {
        const std::filesystem::path guestElf = resolveGuestElfPath(argc, argv);

        if (!std::filesystem::exists(guestElf))
        {
            std::cerr << "[msae] guest ELF not found: " << guestElf.string() << std::endl;
            return 1;
        }

        const std::string windowTitle =
            std::string("PS2-Recomp | ") + msae::kGameTitle;

        std::cout << "[msae] " << msae::kProjectName << " v" << msae::kProjectVersion << std::endl;
        std::cout << "[msae] booting " << guestElf.string() << std::endl;

        PS2Runtime runtime;

        if (!runtime.initialize(windowTitle.c_str()))
        {
            std::cerr << "[msae] failed to initialize PS2 runtime" << std::endl;
            return 1;
        }

        ps2_frame_pacing::logConfiguration();

        if (!runtime.loadELF(guestElf.string()))
        {
            std::cerr << "[msae] failed to load guest ELF: " << guestElf.string() << std::endl;
            return 1;
        }

        // The game's PAK library reads asset payloads through cdvdman using
        // absolute disc sectors. Without a cdImage the IOP CDVD emulation
        // returns zero-filled sectors, which silently produces blank textures.
        // Point it at the ISO (or MSAE_CD_IMAGE override) before the game runs.
        {
            PS2Runtime::IoPaths io = PS2Runtime::getIoPaths();
            if (const char *cdOverride = std::getenv("MSAE_CD_IMAGE"))
            {
                io.cdImage = std::filesystem::path(cdOverride);
            }
            else if (io.cdImage.empty())
            {
                std::error_code ec;
                const std::filesystem::path searchDirs[] = {
                    guestElf.parent_path().parent_path(),
                    guestElf.parent_path(),
                };
                for (const auto &dir : searchDirs)
                {
                    if (dir.empty() || !std::filesystem::exists(dir, ec))
                    {
                        continue;
                    }
                    for (const auto &entry : std::filesystem::directory_iterator(dir, ec))
                    {
                        if (entry.is_regular_file(ec) && entry.path().extension() == ".iso")
                        {
                            io.cdImage = entry.path();
                            break;
                        }
                    }
                    if (!io.cdImage.empty())
                    {
                        break;
                    }
                }
            }
            // Memory card 1 (mc0) directory: prefer MSAE_MC_DIR (passed by the
            // launcher), otherwise <workspace>/saves/mc0 when booting from
            // game_data/SCES_555.73 or <elf_dir>/saves/mc0.
            if (const char *mcOverride = std::getenv("MSAE_MC_DIR"); mcOverride && mcOverride[0] != '\0')
            {
                io.mcRoot = std::filesystem::path(mcOverride);
            }
            else if (io.mcRoot.empty())
            {
                const std::filesystem::path elfDir = guestElf.parent_path();
                const std::filesystem::path baseDir =
                    (elfDir.filename() == "game_data") ? elfDir.parent_path() : elfDir;
                io.mcRoot = baseDir / "saves" / "mc0";
            }
            if (!io.mcRoot.empty())
            {
                std::error_code mcEc;
                std::filesystem::create_directories(io.mcRoot, mcEc);
                std::cout << "[msae] memory card (mc0): " << io.mcRoot.string() << std::endl;
            }

            PS2Runtime::setIoPaths(io);
            if (!io.cdImage.empty() && std::filesystem::exists(io.cdImage))
            {
                std::cout << "[msae] cd image: " << io.cdImage.string() << std::endl;
            }
            else
            {
                std::cerr << "[msae] warning: no ISO/CD image configured; CDVD sector reads will be zero-filled" << std::endl;
            }
        }

        // The game's own heap allocator (0x233010 / 0x233348 / 0x233880) is a
        // custom block allocator whose descriptor table overlaps libc's first
        // probe allocation and gets corrupted during boot. Replace its entry
        // points with a host free-list allocator over the same guest region; the
        // game's callers still see the original ABI.
        runtime.replaceFunction(0x233010u, hostHeapAlloc);
        runtime.replaceFunction(0x233348u, hostHeapAllocFromEnd);
        runtime.replaceFunction(0x233880u, hostHeapFree);
        if (hostHeapFixEnabled())
        {
            runtime.replaceFunction(0x233660u, hostHeapResize);
            runtime.replaceFunction(0x233AE0u, hostHeapGetFree);
            g_originalHeapCtor = runtime.hasFunction(0x233B70u) ? runtime.lookupFunction(0x233B70u) : nullptr;
            if (g_originalHeapCtor)
            {
                runtime.replaceFunction(0x233B70u, hostHeapCtor);
            }
            g_originalHeapDtor = runtime.hasFunction(0x233DD8u) ? runtime.lookupFunction(0x233DD8u) : nullptr;
            if (g_originalHeapDtor)
            {
                runtime.replaceFunction(0x233DD8u, hostHeapDtor);
            }
        }
        runtime.replaceFunction(0x2A7870u, hostSifFreeIopHeap);
        runtime.replaceFunction(0x2A78E8u, hostSifFreeIopHeap);
        runtime.replaceFunction(0x241EA8u, boundedStreamWaitCheck);
        // 0x295760 is sceMcRead (missed by static stub generation); sub_0025F760
        // calls it to read save files from mc0.
        runtime.replaceFunction(0x295760u, ps2_stubs::sceMcRead);
        g_guestIpuRefill = runtime.lookupFunction(0x25EA98u);
        runtime.replaceFunction(0x25E5E0u, hostDecodeIpuFrame);
        if (realtimeTimerEnabled())
        {
            runtime.replaceFunction(0x2A8DD8u, hostGetTimerSystemTime);
        }
        installAsyncVif1IrqHandler(runtime);
        if (!msae::decomp::moduleToggleEnabled("MSAE_DECOMP_VEHSKIN") &&
            (skinAuditEnabled() || skinDiffEnabled() || skinNativeEnabled()))
        {
            g_originalSkinA = runtime.lookupFunction(0x286078u);
            if (g_originalSkinA)
            {
                runtime.replaceFunction(0x286078u, skinHookA);
            }
            g_originalSkinB = runtime.lookupFunction(0x288718u);
            if (g_originalSkinB)
            {
                runtime.replaceFunction(0x288718u, skinHookB);
            }
        }

        // Native qsort: sorts the 0x23E0A8 render buckets in C++ with no guest
        // comparator re-entry, and forwards every other comparator/element size
        // to the lifted qsort it replaced.
        g_originalQsort = runtime.lookupFunction(0x299E38u);
        if (g_originalQsort && !runtime.replaceFunction(0x299E38u, hostQsort))
        {
            g_originalQsort = nullptr;
        }
        if (qsortDiffEnabled())
        {
            std::atexit(reportQsortDiffSummary);
        }

        // Strict 1:1 clean-room C++ decompiled Graphics & Audio EE pipeline hooks.
        // Default OFF unless MSAE_DECOMP_ALL=1 or individual MSAE_DECOMP_<MOD>=1 is set.
        msae::decomp::installAllHooks(runtime);
        {
            std::error_code exeEc;
            const std::string exeDir = (argc > 0 && argv && argv[0])
                                           ? std::filesystem::path(argv[0]).parent_path().string()
                                           : std::filesystem::current_path(exeEc).string();
            msae::decomp::music::initCustomMusic(exeDir);
        }

        // Required bring-up shim: keeps the bootstrap allocator control object
        // and owner node outside the region its constructor clears.
        if (std::getenv("MSAE_SHIM"))
        {
            g_originalMalloc = runtime.lookupFunction(0x2999C0u);
            runtime.replaceFunction(0x2999C0u, traceMalloc);
        }

        // TEMP bring-up hook (MSAE_TRACE=1): trace guest sbrk/malloc calls.
        if (std::getenv("MSAE_TRACE"))
        {
            g_originalSbrk = runtime.lookupFunction(0x2A2A70u);
            g_originalPakOpen = runtime.lookupFunction(0x23AD00u);
            g_originalPakHash = runtime.lookupFunction(0x23A9B8u);
            g_originalGameInit = runtime.lookupFunction(0x1388A8u);
            g_originalPakCtor = runtime.lookupFunction(0x23AC80u);
            g_originalMaterialInit = runtime.lookupFunction(0x23FD40u);
            g_originalCustomAlloc = runtime.lookupFunction(0x233010u);
            g_originalAllocCtor = runtime.lookupFunction(0x233B70u);
            g_originalFreeNode = runtime.lookupFunction(0x232F48u);
            runtime.replaceFunction(0x2A2A70u, traceSbrk);
            runtime.replaceFunction(0x23AD00u, tracePakOpen);
            runtime.replaceFunction(0x23A9B8u, tracePakHash);
            runtime.replaceFunction(0x1388A8u, traceGameInit);
            runtime.replaceFunction(0x23AC80u, tracePakCtor);
            runtime.replaceFunction(0x23FD40u, traceMaterialInit);
            runtime.replaceFunction(0x233010u, traceCustomAlloc);
            runtime.replaceFunction(0x233B70u, traceAllocCtor);
            runtime.replaceFunction(0x232F48u, traceFreeNode);
        }

        // TEMP bring-up watch (MSAE_WATCH=1): poll critical guest globals and log
        // every observed change together with the current guest PC. Used to find
        // who clears the game's custom allocator vtable during boot.
        std::atomic<bool> watchStop{false};
        std::thread watchThread;

        // Optional input exerciser for bring-up: pulses Cross/Start so screens
        // that wait for a button press can be advanced without focus issues.
        std::atomic<bool> padStop{false};
        std::thread padThread;
        std::thread heartbeatThread;
        if (std::getenv("MSAE_PC_HEARTBEAT"))
        {
            heartbeatThread = std::thread([&runtime, &watchStop]()
            {
                for (int i = 0; i < 60 && !watchStop.load(std::memory_order_relaxed); ++i)
                {
                    std::this_thread::sleep_for(std::chrono::seconds(2));
                    std::fprintf(stderr, "[hb] t=%ds pc=%08x ra=%08x dma=%llu gif=%llu vif=%llu\n",
                                 (i + 1) * 2,
                                 runtime.m_debugPc.load(),
                                 runtime.m_debugRa.load(),
                                 static_cast<unsigned long long>(runtime.memory().dmaStartCount()),
                                 static_cast<unsigned long long>(runtime.memory().gifCopyCount()),
                                 static_cast<unsigned long long>(runtime.memory().vifWriteCount()));
                    std::fflush(stderr);
                }
            });
        }
        if (std::getenv("MSAE_AUTOPAD"))
        {
            padThread = std::thread([&padStop]()
            {
                // Menu transitions advance per guest frame, so at a guest rate
                // below 60 every screen takes proportionally longer in wall time.
                // The schedule below is written for 60 guest fps and is stretched
                // to match, otherwise the presses land inside transitions and are
                // dropped, leaving the exerciser stuck in the menus.
                const int guestFps = ps2_frame_pacing::config().targetFps;
                const double scale = (guestFps > 0 && guestFps < 60)
                                         ? 60.0 / static_cast<double>(guestFps)
                                         : 1.0;
                const auto hold = [scale](int ms)
                {
                    return std::chrono::milliseconds(static_cast<int>(ms * scale));
                };
                const auto start = std::chrono::steady_clock::now();
                while (!padStop.load(std::memory_order_relaxed))
                {
                    const double sec = std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();
                    if (sec >= 8.0 * scale && sec < 23.0 * scale)
                    {
                        ps2_stubs::setPadOverrideState(0xBFFFu, 128, 128, 128, 128); // Cross
                        std::this_thread::sleep_for(hold(250));
                        ps2_stubs::clearPadOverrideState();
                        std::this_thread::sleep_for(hold(350));
                        ps2_stubs::setPadOverrideState(0xFFF7u, 128, 128, 128, 128); // Start (Intro/Title Screen)
                        std::this_thread::sleep_for(hold(250));
                        ps2_stubs::clearPadOverrideState();
                        std::this_thread::sleep_for(hold(350));
                    }
                    else if (sec < 65.0 * scale)
                    {
                        ps2_stubs::setPadOverrideState(0xBFFFu, 128, 128, 128, 128); // Cross
                        std::this_thread::sleep_for(hold(250));
                        ps2_stubs::clearPadOverrideState();
                        std::this_thread::sleep_for(hold(400));
                    }
                    else
                    {
                        double pauseAtSec = 0.0;
                        if (const char *pauseEnv = std::getenv("MSAE_AUTOPAD_PAUSE_SEC"))
                        {
                            pauseAtSec = std::atof(pauseEnv);
                        }
                        if (pauseAtSec > 0.0 && sec >= pauseAtSec)
                        {
                            ps2_stubs::setPadOverrideState(0xFFF7u, 128, 128, 128, 128); // Start -> Pause Menu
                            std::this_thread::sleep_for(std::chrono::milliseconds(220));
                            ps2_stubs::clearPadOverrideState();
                            if (const char *skipTest = std::getenv("MSAE_AUTOPAD_SKIP_TEST");
                                skipTest && skipTest[0] != '\0' && skipTest[0] != '0')
                            {
                                std::this_thread::sleep_for(std::chrono::milliseconds(3500));
                                ps2_mouse_host::injectMenuPadPulse(0x0800u, 180); // R1 -> Next track
                            }
                            break;
                        }
                        // In-race: hold R2 (accelerate) and tap Cross (boost), never press Start.
                        ps2_stubs::setPadOverrideState(0xBDFFu, 128, 128, 128, 128); // R2 + Cross
                        std::this_thread::sleep_for(hold(250));
                        ps2_stubs::setPadOverrideState(0xFDFFu, 128, 128, 128, 128); // R2
                        std::this_thread::sleep_for(hold(400));
                    }
                }
            });
        }
        if (std::getenv("MSAE_WATCH"))
        {
            watchThread = std::thread([&runtime, &watchStop]()
            {
                uint8_t *rdram = runtime.memory().getRDRAM();
                const uint32_t watchAddrs[] = {0x32BD40u, 0x2DB758u, 0x1ECD570u, 0x0032C774u, 0x002D5844u, 0x001FA0CD0u, 0x001FA0CD4u, 0x00345008u, 0x0034500Cu, 0x0034D674u, 0x0034D688u, 0x0034D570u, 0x0064A560u, 0x0064A564u, 0x0064A568u, 0x0064A56Cu, 0x0064A570u, 0x0064A574u, 0x0064A578u, 0x0064A57Cu, 0x0064A580u, 0x0064A584u, 0x0064A588u, 0x0064A58Cu, 0x0064A590u, 0x0064A594u};
                uint32_t last[std::size(watchAddrs)] = {};
                for (unsigned i = 0; i < std::size(watchAddrs); ++i)
                {
                    last[i] = rdram ? *reinterpret_cast<uint32_t *>(rdram + (watchAddrs[i] & 0x1FFFFFFFu)) : 0;
                }
                while (!watchStop.load(std::memory_order_relaxed))
                {
                    for (unsigned i = 0; i < std::size(watchAddrs); ++i)
                    {
                        const uint32_t v = *reinterpret_cast<uint32_t *>(rdram + (watchAddrs[i] & 0x1FFFFFFFu));
                        if (v != last[i])
                        {
                            std::fprintf(stderr, "[watch] [%08x] %08x -> %08x pc=%08x\n",
                                         watchAddrs[i], last[i], v, runtime.m_debugPc.load());
                            last[i] = v;
                        }
                    }
                    const uint32_t pc = runtime.m_debugPc.load();
                    static bool s_pakDumped = false;
                    const uint32_t pakObject = *reinterpret_cast<uint32_t *>(rdram + 0x345008u);
                    const uint32_t pakDir = (pakObject >= 0x100000u && pakObject < 0x2000000u)
                                                ? *reinterpret_cast<uint32_t *>(rdram + pakObject + 0x28u)
                                                : 0u;
                    if (!s_pakDumped && pakDir >= 0x100000u && pakDir < 0x2000000u)
                    {
                        s_pakDumped = true;
                        const uint32_t headerPtr = *reinterpret_cast<uint32_t *>(rdram + pakObject + 0x04u);
                        const uint32_t dataPtr = *reinterpret_cast<uint32_t *>(rdram + pakObject + 0x08u);
                        const uint32_t endPtr = *reinterpret_cast<uint32_t *>(rdram + pakObject + 0x0Cu);
                        std::fprintf(stderr, "[pak] obj=%08x header=%08x data=%08x end=%08x\n",
                                     pakObject, headerPtr, dataPtr, endPtr);
                        if (headerPtr >= 0x100000u && headerPtr < 0x2000000u)
                        {
                            std::fprintf(stderr, "[pak] header bytes:");
                            for (int i = 0; i < 32; ++i)
                            {
                                std::fprintf(stderr, " %02x", rdram[headerPtr + i]);
                            }
                            std::fprintf(stderr, "\n");
                        }
                        if (dataPtr >= 0x100000u && dataPtr < 0x2000000u)
                        {
                            std::fprintf(stderr, "[pak] data bytes:");
                            for (int i = 0; i < 32; ++i)
                            {
                                std::fprintf(stderr, " %02x", rdram[dataPtr + i]);
                            }
                            std::fprintf(stderr, "\n");
                        }
                        const uint32_t dirPtr = *reinterpret_cast<uint32_t *>(rdram + pakObject + 0x28u);
                        const uint32_t dirCount = *reinterpret_cast<uint32_t *>(rdram + pakObject + 0x2Cu);
                        std::fprintf(stderr, "[pak] dir=%08x count=%u\n", dirPtr, dirCount);
                        if (dirPtr >= 0x100000u && dirPtr < 0x2000000u)
                        {
                            for (uint32_t e = 0; e < 24 && e < dirCount; ++e)
                            {
                                const uint32_t entry = dirPtr + e * 16u;
                                std::fprintf(stderr, "[pak] entry %u:", e);
                                for (int i = 0; i < 16; ++i)
                                {
                                    std::fprintf(stderr, " %02x", rdram[entry + i]);
                                }
                                std::fprintf(stderr, "  |");
                                for (int i = 0; i < 16; ++i)
                                {
                                    const unsigned char c = rdram[entry + i];
                                    std::fprintf(stderr, "%c", (c >= 0x20 && c < 0x7F) ? c : '.');
                                }
                                std::fprintf(stderr, "|\n");
                            }
                        }
                    }
                    if (pc == 0x249C8Cu)
                    {
                        static int s_mainLoopDumps = 0;
                        if (s_mainLoopDumps < 2)
                        {
                            ++s_mainLoopDumps;
                            const R5900Context &c = runtime.cpu();
                            const uint32_t sp = getRegU32(&c, 29);
                            std::fprintf(stderr, "[stack] pc=%08x ra=%08x sp=%08x\n",
                                         pc, getRegU32(&c, 31), sp);
                            for (uint32_t off = 0; off < 0x200; off += 4)
                            {
                                const uint32_t value = *reinterpret_cast<uint32_t *>(rdram + ((sp + off) & 0x1FFFFFFF));
                                if (value >= 0x100000u && value < 0x32CA9Cu)
                                {
                                    std::fprintf(stderr, "[stack]   sp+%03x = %08x\n", off, value);
                                }
                            }
                        }
                    }
                    if (pc == 0x23B120u)
                    {
                        static int stuckDumps = 0;
                        if (stuckDumps < 5)
                        {
                            ++stuckDumps;
                            const R5900Context &c = runtime.cpu();
                            const uint32_t s1 = getRegU32(&c, 17);
                            const uint32_t count = *reinterpret_cast<uint32_t *>(rdram + ((s1 + 0x2c) & 0x1FFFFFFF));
                            const uint32_t table = *reinterpret_cast<uint32_t *>(rdram + ((s1 + 0x28) & 0x1FFFFFFF));
                            std::fprintf(stderr, "[stuck] pc=%08x s1=%08x count=%08x table=%08x a0=%08x a1=%08x a2=%08x a3=%08x lo=%08x hi=%08x a0v=%08x\n",
                                         pc, s1, count, table,
                                         getRegU32(&c, 4), getRegU32(&c, 5), getRegU32(&c, 6), getRegU32(&c, 7),
                                         static_cast<uint32_t>(c.lo), static_cast<uint32_t>(c.hi),
                                         getRegU32(&c, 4));
                            for (uint32_t k = 0; k < count && k < 32; ++k)
                            {
                                const uint32_t entry = *reinterpret_cast<uint32_t *>(rdram + ((table + 4 * k) & 0x1FFFFFFF));
                                std::fprintf(stderr, "[stuck]   [%02x] = %08x\n", k, entry);
                            }
                        }
                    }
                    std::this_thread::sleep_for(std::chrono::milliseconds(1));
                }
            });
        }

        startEeSamplerIfEnabled(watchStop);
        runtime.run();
        msae::decomp::music::shutdownCustomMusic();

        watchStop.store(true);
        joinEeSampler();
        if (watchThread.joinable())
        {
            watchThread.join();
        }
        padStop.store(true);
        if (padThread.joinable())
        {
            padThread.join();
        }
        if (heartbeatThread.joinable())
        {
            heartbeatThread.join();
        }

        std::cout.flush();
        std::cerr.flush();
        std::_Exit(0);
    }
    catch (const std::exception &e)
    {
        std::cerr << "[msae] fatal exception: " << e.what() << std::endl;
    }
    catch (...)
    {
        std::cerr << "[msae] fatal exception: unknown" << std::endl;
    }

    std::cout.flush();
    std::cerr.flush();
    std::_Exit(1);
}
