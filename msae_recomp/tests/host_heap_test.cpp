#include "host_heap.h"

#include <atomic>
#include <cassert>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <iostream>
#include <random>
#include <thread>
#include <vector>

namespace
{
    constexpr uint32_t kRamSize = msae::HostHeapManager::kDefaultRamSize;
    constexpr uint32_t kMainSelf = 0x00398800u;
    constexpr uint32_t kMainStart = 0x00398890u;
    constexpr uint32_t kMainSize = 0x01BF4CE0u;

    void writeU32(std::vector<uint8_t> &rdram, uint32_t addr, uint32_t value)
    {
        std::memcpy(rdram.data() + addr, &value, sizeof(value));
    }

    uint32_t readU32(const std::vector<uint8_t> &rdram, uint32_t addr)
    {
        uint32_t value = 0u;
        std::memcpy(&value, rdram.data() + addr, sizeof(value));
        return value;
    }

    void initGuestHeapControl(std::vector<uint8_t> &rdram,
                              uint32_t self,
                              uint32_t start,
                              uint32_t size,
                              uint32_t flags = 0x40000000u)
    {
        writeU32(rdram, self + 0x38u, start);
        writeU32(rdram, self + 0x40u, (size & 0x0FFFFFFFu) | (flags & 0xF0000000u));
    }

    void require(bool cond, const char *msg)
    {
        if (!cond)
        {
            std::fprintf(stderr, "FAIL: %s\n", msg);
            std::abort();
        }
    }

    void testFirstFitAndTopDownAndFreeNulling()
    {
        std::vector<uint8_t> rdram(kRamSize, 0u);
        initGuestHeapControl(rdram, kMainSelf, kMainStart, kMainSize);
        msae::HostHeapManager mgr(true, false, kRamSize);

        // Allocate 3 blocks A(0x1000), B(0x200), C(0x400), D(0x200)
        const uint32_t a = mgr.alloc(rdram.data(), kMainSelf, 16u, 0x1000u, 0x2B8170u, false);
        const uint32_t b = mgr.alloc(rdram.data(), kMainSelf, 16u, 0x200u, 0x2B8170u, false);
        const uint32_t c = mgr.alloc(rdram.data(), kMainSelf, 16u, 0x400u, 0x2B8170u, false);
        const uint32_t d = mgr.alloc(rdram.data(), kMainSelf, 16u, 0x200u, 0x2B8170u, false);
        require(a != 0u && b != 0u && c != 0u && d != 0u, "initial bottom-up allocations must succeed");
        require(a < b && b < c && c < d, "bottom-up allocations must advance in ascending order");

        // Free A (0x1000 hole) and C (0x400 hole).
        // A 0x300 request MUST land in A (first-fit), NOT C (best-fit)!
        const uint32_t slot = 0x00100000u;
        writeU32(rdram, slot, a);
        require(mgr.freeSlot(rdram.data(), kMainSelf, slot) == 1u, "free A must succeed");
        require(readU32(rdram, slot) == 0u, "freeSlot must zero *pointerSlot (guest 0x233aac)");

        // Double-free of already-zeroed slot and manual restored slot both fail cleanly.
        require(mgr.freeSlot(rdram.data(), kMainSelf, slot) == 0u, "free of zeroed slot must return 0");
        writeU32(rdram, slot, a);
        require(mgr.freeSlot(rdram.data(), kMainSelf, slot) == 0u, "double-free must return 0");
        require(readU32(rdram, slot) == a, "failed free must leave *pointerSlot untouched");

        writeU32(rdram, slot, c);
        require(mgr.freeSlot(rdram.data(), kMainSelf, slot) == 1u, "free C must succeed");
        require(readU32(rdram, slot) == 0u, "free C must zero *pointerSlot");

        const uint32_t ff = mgr.alloc(rdram.data(), kMainSelf, 16u, 0x300u, 0x2B8170u, false);
        require(ff == a, "0x233010 must preserve first-fit ordering (must pick hole A, not smaller hole C)");

        // Top-down allocation from end (0x233348) with 4096-byte alignment.
        // kMainEnd = 0x1F8D570, so 4096-aligned hi1 lands at 0x1F7D000 leaving a 0x570 tail above it.
        const uint32_t hi1 = mgr.alloc(rdram.data(), kMainSelf, 4096u, 0x10000u, 0x13CFF8u, true);
        const uint32_t hi2 = mgr.alloc(rdram.data(), kMainSelf, 64u, 0x123u, 0x23AE40u, true);
        const uint32_t hi3 = mgr.alloc(rdram.data(), kMainSelf, 64u, 0x2000u, 0x23AE40u, true);
        require(hi1 != 0u && (hi1 & 4095u) == 0u, "hi1 must be 4096-byte aligned");
        require(hi2 != 0u && (hi2 & 63u) == 0u, "hi2 must be 64-byte aligned");
        require(hi3 != 0u && (hi3 & 63u) == 0u, "hi3 must be 64-byte aligned");
        require(hi1 + 0x10000u <= kMainStart + kMainSize, "hi1 must fit inside arena");
        require(hi1 > d, "fromEnd allocation must come from the high end of the arena");
        require(hi2 >= hi1 + 0x10000u && hi2 + 0x123u <= kMainStart + kMainSize,
                "small fromEnd allocation should reuse high-end alignment tail without wasting it");
        require(hi3 + 0x2000u <= hi1, "larger fromEnd allocation must sit strictly below hi1");

        // Edge cases: zero size, bad align (clamped to 4), out-of-bounds slot, benign huge OOM.
        require(mgr.alloc(rdram.data(), kMainSelf, 16u, 0u, 0x113688u, false) == 0u, "size=0 returns 0");
        const uint32_t badAlign = mgr.alloc(rdram.data(), kMainSelf, 3u, 0x20u, 0x2B8170u, false);
        require(badAlign != 0u && (badAlign & 3u) == 0u, "non-pow2 align clamps to 4");
        require(mgr.freeSlot(rdram.data(), kMainSelf, kRamSize - 2u) == 0u, "OOB pointerSlot rejected");
        require(mgr.alloc(rdram.data(), kMainSelf, 16u, kMainSize + 0x100u, 0x113688u, false) == 0u,
                "oversized probe OOM returns 0 cleanly");
        require(mgr.oomCount() == 1u, "OOM counter increments on OOM");

        // Free everything and verify 100% coalescing back to 1 contiguous block.
        for (uint32_t ptr : {ff, b, d, hi1, hi2, hi3, badAlign})
        {
            writeU32(rdram, slot, ptr);
            require(mgr.freeSlot(rdram.data(), kMainSelf, slot) == 1u, "cleanup free must succeed");
        }
        uint64_t totalFree = 0ull, totalLive = 0ull;
        size_t freeBlocks = 0u, liveAllocs = 0u;
        require(mgr.verifyArenaInvariants(kMainSelf, &totalFree, &totalLive, &freeBlocks, &liveAllocs),
                "main arena invariants must hold after full free");
        require(totalFree == kMainSize && totalLive == 0ull && freeBlocks == 1u && liveAllocs == 0u,
                "main arena must coalesce back to 1 contiguous block");
    }

    void testRaceLoadSubHeapLifecycleAndCollisionSafety()
    {
        std::vector<uint8_t> rdram(kRamSize, 0u);
        initGuestHeapControl(rdram, kMainSelf, kMainStart, kMainSize);
        msae::HostHeapManager mgr(true, false, kRamSize);
        const uint32_t slot = 0x00100010u;

        // Allocate some persistent main-heap objects before race-load transitions.
        std::vector<uint32_t> persistentMain;
        for (int i = 0; i < 64; ++i)
        {
            const uint32_t p = mgr.alloc(rdram.data(), kMainSelf, 16u, 0x1000u, 0x2B8170u, false);
            require(p != 0u, "persistent main alloc must succeed");
            persistentMain.push_back(p);
        }

        // Simulate 20 consecutive race-load transitions (each creates an 11 MiB
        // top-down sub-heap + a 3.5 MiB bottom-up sub-heap, allocates thousands
        // of 0x1a0 blocks without individually freeing them, then destroys both
        // sub-heaps in one shot via SubHeap::~SubHeap).
        for (int race = 0; race < 20; ++race)
        {
            // 11 MiB sub-heap (0x1fcdd8 -> 0x13CFB0 with fromEnd=1)
            const uint32_t bigBuf = mgr.alloc(rdram.data(), kMainSelf, 16u, 0xB00000u, 0x13CFF8u, true);
            const uint32_t bigSelf = mgr.alloc(rdram.data(), kMainSelf, 16u, 0x60u, 0x13D048u, false);
            require(bigBuf != 0u && bigSelf != 0u, "11 MiB sub-heap backing alloc must succeed");
            const uint32_t bigUsable = 0xB00000u - 0x20000u;
            initGuestHeapControl(rdram, bigSelf, bigBuf, bigUsable);

            // 3.5 MiB sub-heap (0x2215fc -> 0x13CFB0 with fromEnd=0)
            const uint32_t smallBuf = mgr.alloc(rdram.data(), kMainSelf, 16u, 0x380000u, 0x13D014u, false);
            const uint32_t smallSelf = mgr.alloc(rdram.data(), kMainSelf, 16u, 0x60u, 0x13D048u, false);
            require(smallBuf != 0u && smallSelf != 0u, "3.5 MiB sub-heap backing alloc must succeed");
            const uint32_t smallUsable = 0x380000u - 0x10000u;
            initGuestHeapControl(rdram, smallSelf, smallBuf, smallUsable);

            // Critical collision test: first allocation inside bigSelf returns address == bigBuf!
            const uint32_t firstSub = mgr.alloc(rdram.data(), bigSelf, 16u, 0x1A0u, 0x2B8170u, false);
            require(firstSub == bigBuf, "first sub-heap allocation starts at sub-heap base (== bigBuf)");
            // Free firstSub on bigSelf, then DOUBLE-FREE it on bigSelf.
            // It must NEVER fall back to mainHeap and free bigBuf!
            writeU32(rdram, slot, firstSub);
            require(mgr.freeSlot(rdram.data(), bigSelf, slot) == 1u, "free firstSub in bigSelf must succeed");
            require(readU32(rdram, slot) == 0u, "free firstSub must zero slot");
            writeU32(rdram, slot, firstSub);
            require(mgr.freeSlot(rdram.data(), bigSelf, slot) == 0u,
                    "double-free of firstSub (== bigBuf) must NOT free parent backing buffer");
            require(mgr.hasHeap(bigSelf), "bigSelf must still exist after double-free guard");

            // Cross-heap operator delete while bigSelf is active: allocate a transient block on
            // mainHeap, then free it passing self = bigSelf (simulating pushed SubHeap).
            const uint32_t mainObj = mgr.alloc(rdram.data(), kMainSelf, 16u, 0x400u, 0x2B8170u, false);
            require(mainObj != 0u, "mainObj alloc must succeed");
            writeU32(rdram, slot, mainObj);
            require(mgr.freeSlot(rdram.data(), bigSelf, slot) == 1u,
                    "cross-heap delete of mainObj via bigSelf must succeed");
            require(readU32(rdram, slot) == 0u, "cross-heap delete must zero slot");

            // Hammer 4,000 x 0x1a0 allocations in bigSelf and 1,000 x 0x1a0 in smallSelf
            // (across 20 races = 100,000 sub-heap allocations; old single-heap leaked ALL of them!).
            for (int i = 0; i < 4000; ++i)
            {
                const uint32_t p = mgr.alloc(rdram.data(), bigSelf, 16u, 0x1A0u, 0x2B8170u, false);
                require(p >= bigBuf && p + 0x1A0u <= bigBuf + bigUsable,
                        "bigSelf allocation must stay inside bigSelf arena");
            }
            for (int i = 0; i < 1000; ++i)
            {
                const uint32_t p = mgr.alloc(rdram.data(), smallSelf, 16u, 0x1A0u, 0x2B8170u, false);
                require(p >= smallBuf && p + 0x1A0u <= smallBuf + smallUsable,
                        "smallSelf allocation must stay inside smallSelf arena");
            }
            require(mgr.heapCount() == 3u, "main + 2 sub-heaps should be active");
            require(mgr.verifyArenaInvariants(kMainSelf), "main arena invariants during race");
            require(mgr.verifyArenaInvariants(bigSelf), "bigSelf invariants during race");
            require(mgr.verifyArenaInvariants(smallSelf), "smallSelf invariants during race");

            // SubHeap::~SubHeap (0x13D110) teardown order: free buf from mainHeap, then free self.
            writeU32(rdram, slot, bigBuf);
            require(mgr.freeSlot(rdram.data(), kMainSelf, slot) == 1u, "free bigBuf from mainHeap");
            require(!mgr.hasHeap(bigSelf), "freeing bigBuf must tear down bigSelf arena");
            writeU32(rdram, slot, bigSelf);
            require(mgr.freeSlot(rdram.data(), kMainSelf, slot) == 1u, "free bigSelf from mainHeap");

            writeU32(rdram, slot, smallBuf);
            require(mgr.freeSlot(rdram.data(), kMainSelf, slot) == 1u, "free smallBuf from mainHeap");
            require(!mgr.hasHeap(smallSelf), "freeing smallBuf must tear down smallSelf arena");
            writeU32(rdram, slot, smallSelf);
            require(mgr.freeSlot(rdram.data(), kMainSelf, slot) == 1u, "free smallSelf from mainHeap");

            require(mgr.heapCount() == 1u, "only main heap should remain after race teardown");
            require(mgr.verifyArenaInvariants(kMainSelf), "main arena invariants after race teardown");
        }

        for (uint32_t p : persistentMain)
        {
            writeU32(rdram, slot, p);
            require(mgr.freeSlot(rdram.data(), kMainSelf, slot) == 1u, "free persistentMain");
        }
        uint64_t totalFree = 0ull, totalLive = 0ull;
        size_t freeBlocks = 0u, liveAllocs = 0u;
        require(mgr.verifyArenaInvariants(kMainSelf, &totalFree, &totalLive, &freeBlocks, &liveAllocs),
                "main arena invariants after 20 races");
        require(totalFree == kMainSize && totalLive == 0ull && freeBlocks == 1u && liveAllocs == 0u,
                "zero byte leakage and 1 contiguous free block after 20 race transitions");
    }

    void test120kRandomizedStress()
    {
        std::vector<uint8_t> rdram(kRamSize, 0u);
        initGuestHeapControl(rdram, kMainSelf, kMainStart, kMainSize);
        msae::HostHeapManager mgr(true, false, kRamSize);
        const uint32_t slot = 0x00100020u;

        std::mt19937 rng(0x55573u);
        constexpr uint32_t kAligns[] = {4u, 8u, 16u, 32u, 64u, 128u, 256u, 1024u, 4096u};
        struct LiveBlock
        {
            uint32_t ptr;
            uint32_t size;
        };
        std::vector<LiveBlock> live;
        live.reserve(4096u);
        std::vector<uint32_t> recentlyFreed;
        recentlyFreed.reserve(256u);

        constexpr int kOps = 120000;
        for (int op = 0; op < kOps; ++op)
        {
            const uint32_t r = static_cast<uint32_t>(rng());
            const bool doFree = !live.empty() && ((r % 100u) < 48u || live.size() > 3000u);
            if (doFree)
            {
                const size_t idx = static_cast<size_t>(rng()) % live.size();
                const uint32_t ptr = live[idx].ptr;
                writeU32(rdram, slot, ptr);
                require(mgr.freeSlot(rdram.data(), kMainSelf, slot) == 1u, "randomized free must succeed");
                require(readU32(rdram, slot) == 0u, "randomized free must zero slot");
                if (recentlyFreed.size() < 256u)
                {
                    recentlyFreed.push_back(ptr);
                }
                else
                {
                    recentlyFreed[static_cast<size_t>(rng()) % recentlyFreed.size()] = ptr;
                }
                live[idx] = live.back();
                live.pop_back();
            }
            else if ((r % 100u) < 52u && !recentlyFreed.empty())
            {
                // Deliberate double-free / invalid-free probe.
                const uint32_t stale = recentlyFreed[static_cast<size_t>(rng()) % recentlyFreed.size()];
                bool stillLive = false;
                for (const auto &b : live)
                {
                    if (b.ptr == stale)
                    {
                        stillLive = true;
                        break;
                    }
                }
                if (!stillLive)
                {
                    writeU32(rdram, slot, stale);
                    require(mgr.freeSlot(rdram.data(), kMainSelf, slot) == 0u,
                            "stale double-free must return 0");
                }
            }
            else
            {
                const uint32_t align = kAligns[static_cast<size_t>(rng()) % (sizeof(kAligns) / sizeof(kAligns[0]))];
                uint32_t size = 0u;
                const uint32_t bucket = static_cast<uint32_t>(rng() % 100u);
                if (bucket < 60u)
                {
                    size = 16u + static_cast<uint32_t>(rng() % 512u);
                }
                else if (bucket < 92u)
                {
                    size = 512u + static_cast<uint32_t>(rng() % 8192u);
                }
                else
                {
                    size = 8192u + static_cast<uint32_t>(rng() % 131072u);
                }
                const bool fromEnd = (rng() % 4u) == 0u;
                const uint32_t ptr = mgr.alloc(rdram.data(), kMainSelf, align, size, 0x2B8170u, fromEnd);
                if (ptr != 0u)
                {
                    require((ptr & (align - 1u)) == 0u, "returned pointer must satisfy alignment");
                    require(ptr >= kMainStart && static_cast<uint64_t>(ptr) + size <= kMainStart + kMainSize,
                            "returned pointer must stay inside arena");
                    live.push_back(LiveBlock{ptr, size});
                }
            }

            if ((op % 5000) == 0)
            {
                require(mgr.verifyArenaInvariants(kMainSelf), "periodic invariant check during 120k stress");
            }
        }

        // Free all remaining live allocations and assert complete coalescing back to 1 block.
        for (const auto &b : live)
        {
            writeU32(rdram, slot, b.ptr);
            require(mgr.freeSlot(rdram.data(), kMainSelf, slot) == 1u, "final free must succeed");
        }
        uint64_t totalFree = 0ull, totalLive = 0ull;
        size_t freeBlocks = 0u, liveAllocs = 0u;
        require(mgr.verifyArenaInvariants(kMainSelf, &totalFree, &totalLive, &freeBlocks, &liveAllocs),
                "post-120k invariant check");
        require(totalFree == kMainSize && totalLive == 0ull && freeBlocks == 1u && liveAllocs == 0u,
                "post-120k full coalescing back to 1 contiguous free block");
    }

    void testConcurrentMultiThreadStress()
    {
        std::vector<uint8_t> rdram(kRamSize, 0u);
        initGuestHeapControl(rdram, kMainSelf, kMainStart, kMainSize);
        msae::HostHeapManager mgr(true, false, kRamSize);

        // Prime primary heap before spawning threads.
        const uint32_t prime = mgr.alloc(rdram.data(), kMainSelf, 16u, 64u, 0x2B8170u, false);
        require(prime != 0u, "prime alloc must succeed");
        writeU32(rdram, 0x00100040u, prime);
        require(mgr.freeSlot(rdram.data(), kMainSelf, 0x00100040u) == 1u, "prime free must succeed");

        constexpr int kThreads = 8;
        constexpr int kOpsPerThread = 5000;
        std::vector<std::thread> workers;
        workers.reserve(kThreads);
        for (int tid = 0; tid < kThreads; ++tid)
        {
            workers.emplace_back([&, tid]()
            {
                const uint32_t mySlot = 0x00101000u + static_cast<uint32_t>(tid) * 16u;
                std::mt19937 rng(0x1000u + static_cast<uint32_t>(tid) * 977u);
                std::vector<uint32_t> owned;
                owned.reserve(256u);
                for (int i = 0; i < kOpsPerThread; ++i)
                {
                    if (!owned.empty() && ((rng() & 1u) == 0u || owned.size() > 128u))
                    {
                        const size_t idx = rng() % owned.size();
                        writeU32(rdram, mySlot, owned[idx]);
                        const uint32_t ok = mgr.freeSlot(rdram.data(), kMainSelf, mySlot);
                        require(ok == 1u, "concurrent free must succeed");
                        require(readU32(rdram, mySlot) == 0u, "concurrent free must zero slot");
                        owned[idx] = owned.back();
                        owned.pop_back();
                    }
                    else
                    {
                        const uint32_t align = 1u << (2u + static_cast<uint32_t>(rng() % 7u)); // 4..256
                        const uint32_t size = 16u + static_cast<uint32_t>(rng() % 4096u);
                        const bool fromEnd = (rng() % 3u) == 0u;
                        const uint32_t ptr = mgr.alloc(rdram.data(), kMainSelf, align, size, 0x2B8170u, fromEnd);
                        if (ptr != 0u)
                        {
                            require((ptr & (align - 1u)) == 0u, "concurrent alloc alignment");
                            owned.push_back(ptr);
                        }
                    }
                }
                for (uint32_t ptr : owned)
                {
                    writeU32(rdram, mySlot, ptr);
                    require(mgr.freeSlot(rdram.data(), kMainSelf, mySlot) == 1u, "concurrent final free");
                }
            });
        }
        for (auto &th : workers)
        {
            th.join();
        }

        uint64_t totalFree = 0ull, totalLive = 0ull;
        size_t freeBlocks = 0u, liveAllocs = 0u;
        require(mgr.verifyArenaInvariants(kMainSelf, &totalFree, &totalLive, &freeBlocks, &liveAllocs),
                "post-concurrent invariants");
        require(totalFree == kMainSize && totalLive == 0ull && freeBlocks == 1u && liveAllocs == 0u,
                "post-concurrent full coalescing back to 1 block");
    }

    void testKillSwitchLegacyMode()
    {
        std::vector<uint8_t> rdram(kRamSize, 0u);
        initGuestHeapControl(rdram, kMainSelf, kMainStart, kMainSize);
        msae::HostHeapManager mgr(false, false, kRamSize);
        const uint32_t slot = 0x00100080u;

        // Legacy mode (MSAE_HEAP_FIX=0): fromEnd behaves bottom-up, single heap, does not zero slot.
        const uint32_t p1 = mgr.alloc(rdram.data(), kMainSelf, 16u, 0x100u, 0x2B8170u, true);
        require(p1 == kMainStart, "legacy mode allocates fromEnd at bottom of heap");
        writeU32(rdram, slot, p1);
        require(mgr.freeSlot(rdram.data(), kMainSelf, slot) == 1u, "legacy free succeeds");
        require(readU32(rdram, slot) == p1, "legacy free preserves *pointerSlot");
    }
}

int main()
{
    testFirstFitAndTopDownAndFreeNulling();
    testRaceLoadSubHeapLifecycleAndCollisionSafety();
    test120kRandomizedStress();
    testConcurrentMultiThreadStress();
    testKillSwitchLegacyMode();
    std::cout << "[host_heap_test] ALL TESTS PASSED (first-fit, fromEnd, sub-heaps x20 races, 120k stress, 8-thread concurrency, kill-switch)"
              << std::endl;
    return 0;
}
