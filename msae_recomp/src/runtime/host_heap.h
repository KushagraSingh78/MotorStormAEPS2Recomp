#pragma once

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <map>
#include <mutex>
#include <utility>
#include <vector>

namespace msae
{
    struct HostHeapAllocInfo
    {
        uint32_t size = 0u;
        uint32_t ra = 0u;
    };

    struct HostHeapArena
    {
        uint32_t start = 0u;
        uint32_t end = 0u;
        std::map<uint32_t, uint32_t> freeBlocks;
        std::map<uint32_t, HostHeapAllocInfo> allocations;
    };

    // Host replacement for MotorStorm: Arctic Edge's guest Heap allocator
    // (0x233010 Heap::AllocAlign, 0x233348 Heap::AllocAlignFromEnd,
    // 0x233880 Heap::FreePrivate).
    //
    // Preserves first-fit ordering for bottom-up allocations (0x233010);
    // switching to best-fit previously exposed guest stack corruption at
    // 0xa476367f on DRIVERS UNLOCKED and must NOT be done.
    class HostHeapManager
    {
    public:
        static constexpr uint32_t kDefaultRamSize = 32u * 1024u * 1024u;
        static constexpr uint32_t kDefaultHeapStart = 0x398890u;
        static constexpr uint32_t kDefaultHeapSize = 0x1BF4CE0u;
        static constexpr uint32_t kGuestAddrMask = 0x1FFFFFFFu;
        static constexpr uint32_t kGuestSizeMask = 0x0FFFFFFFu;

        explicit HostHeapManager(bool fixEnabled = true,
                                 bool logToStderr = true,
                                 uint32_t ramSize = kDefaultRamSize,
                                 uint32_t defaultStart = kDefaultHeapStart,
                                 uint32_t defaultSize = kDefaultHeapSize)
            : m_fixEnabled(fixEnabled),
              m_logToStderr(logToStderr),
              m_ramSize(ramSize),
              m_defaultStart(defaultStart),
              m_defaultSize(defaultSize)
        {
        }

        void reset(bool fixEnabled)
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            m_heaps.clear();
            m_primaryHeapKey = 0u;
            m_primaryHeapReady = false;
            m_oomLogCount = 0u;
            m_fixEnabled = fixEnabled;
        }

        uint32_t alloc(const uint8_t *rdram,
                       uint32_t self,
                       uint32_t align,
                       uint32_t size,
                       uint32_t ra,
                       bool fromEnd)
        {
            if (align < 4u || (align & (align - 1u)) != 0u)
            {
                align = 4u;
            }
            if (size == 0u || rdram == nullptr)
            {
                return 0u;
            }

            const uint32_t selfKey = self & kGuestAddrMask;
            std::lock_guard<std::mutex> lock(m_mutex);
            const bool effectiveFromEnd = fromEnd && m_fixEnabled;
            HostHeapArena &arena = ensureHeapLocked(rdram, selfKey);

            if (!effectiveFromEnd)
            {
                // Strictly preserve first-fit ordering for 0x233010.
                for (auto it = arena.freeBlocks.begin(); it != arena.freeBlocks.end(); ++it)
                {
                    const uint32_t blockStart = it->first;
                    const uint32_t blockSize = it->second;
                    const uint64_t blockEnd = static_cast<uint64_t>(blockStart) + blockSize;
                    const uint64_t alignMask = static_cast<uint64_t>(align) - 1ull;
                    const uint64_t aligned64 = (static_cast<uint64_t>(blockStart) + alignMask) & ~alignMask;
                    const uint64_t allocEnd = aligned64 + size;
                    if (allocEnd > blockEnd || aligned64 >= m_ramSize)
                    {
                        continue;
                    }

                    const uint32_t aligned = static_cast<uint32_t>(aligned64);
                    arena.freeBlocks.erase(it);
                    if (aligned > blockStart)
                    {
                        arena.freeBlocks[blockStart] = aligned - blockStart;
                    }
                    if (allocEnd < blockEnd)
                    {
                        arena.freeBlocks[static_cast<uint32_t>(allocEnd)] =
                            static_cast<uint32_t>(blockEnd - allocEnd);
                    }
                    arena.allocations[aligned] = HostHeapAllocInfo{size, ra};
                    return aligned;
                }
            }
            else
            {
                // Top-down allocation from the high end of the arena (0x233348),
                // matching guest Heap::AllocAlignFromEnd so high-end transient
                // buffers and the 11 MiB sub-heap stay packed at the top.
                for (auto rit = arena.freeBlocks.rbegin(); rit != arena.freeBlocks.rend(); ++rit)
                {
                    const uint32_t blockStart = rit->first;
                    const uint32_t blockSize = rit->second;
                    if (blockSize < size)
                    {
                        continue;
                    }
                    const uint64_t blockEnd = static_cast<uint64_t>(blockStart) + blockSize;
                    const uint64_t alignMask = static_cast<uint64_t>(align) - 1ull;
                    const uint64_t aligned64 = (blockEnd - size) & ~alignMask;
                    if (aligned64 < static_cast<uint64_t>(blockStart))
                    {
                        continue;
                    }
                    const uint64_t allocEnd = aligned64 + size;
                    const uint32_t aligned = static_cast<uint32_t>(aligned64);
                    auto forwardIt = std::next(rit).base();
                    arena.freeBlocks.erase(forwardIt);
                    if (aligned > blockStart)
                    {
                        arena.freeBlocks[blockStart] = aligned - blockStart;
                    }
                    if (allocEnd < blockEnd)
                    {
                        arena.freeBlocks[static_cast<uint32_t>(allocEnd)] =
                            static_cast<uint32_t>(blockEnd - allocEnd);
                    }
                    arena.allocations[aligned] = HostHeapAllocInfo{size, ra};
                    return aligned;
                }
            }

            logOomLocked(selfKey, arena, size, align, ra, effectiveFromEnd);
            return 0u;
        }

        uint32_t freeSlot(uint8_t *rdram, uint32_t self, uint32_t pointerSlotRaw)
        {
            if (rdram == nullptr)
            {
                return 0u;
            }
            const uint32_t selfKey = self & kGuestAddrMask;
            const uint32_t pointerSlot = pointerSlotRaw & kGuestAddrMask;
            if (pointerSlot > m_ramSize - static_cast<uint32_t>(sizeof(uint32_t)))
            {
                return 0u;
            }
            uint32_t rawPointer = 0u;
            std::memcpy(&rawPointer, rdram + pointerSlot, sizeof(rawPointer));
            const uint32_t pointer = rawPointer & kGuestAddrMask;
            if (pointer == 0u)
            {
                return 0u;
            }

            std::lock_guard<std::mutex> lock(m_mutex);
            if (!m_primaryHeapReady)
            {
                return 0u;
            }

            const uint32_t targetKey = m_fixEnabled ? selfKey : m_primaryHeapKey;
            auto targetIt = m_heaps.find(targetKey);
            if (targetIt != m_heaps.end())
            {
                if (m_fixEnabled && isInGuestGuardRangeLocked(rdram, targetKey, pointer))
                {
                    return 0u;
                }
                auto allocation = targetIt->second.allocations.find(pointer);
                if (allocation != targetIt->second.allocations.end())
                {
                    freeBlockLocked(rdram, targetIt->first, targetIt->second, allocation, m_fixEnabled);
                    if (m_fixEnabled)
                    {
                        // Guest Heap::FreePrivate (0x233880) clears *pointerSlot at 0x233aac.
                        const uint32_t zero = 0u;
                        std::memcpy(rdram + pointerSlot, &zero, sizeof(zero));
                    }
                    return 1u;
                }
            }

            if (m_fixEnabled)
            {
                // A sub-heap's first allocation has address == subHeap.start, which
                // matches the sub-heap's backing buffer in the parent heap. Never fall
                // back to another heap when pointer lies inside self's own arena.
                const bool insideTargetArena =
                    (targetIt != m_heaps.end() &&
                     pointer >= targetIt->second.start && pointer < targetIt->second.end);
                if (!insideTargetArena)
                {
                    for (auto it = m_heaps.begin(); it != m_heaps.end(); ++it)
                    {
                        if (it->first == targetKey)
                        {
                            continue;
                        }
                        if (isInGuestGuardRangeLocked(rdram, it->first, pointer))
                        {
                            continue;
                        }
                        auto allocation = it->second.allocations.find(pointer);
                        if (allocation == it->second.allocations.end())
                        {
                            continue;
                        }
                        if (targetIt != m_heaps.end())
                        {
                            const uint64_t candStart = allocation->first;
                            const uint64_t candEnd = candStart + allocation->second.size;
                            if (candStart < static_cast<uint64_t>(targetIt->second.end) &&
                                candEnd > static_cast<uint64_t>(targetIt->second.start))
                            {
                                continue;
                            }
                        }
                        freeBlockLocked(rdram, it->first, it->second, allocation, true);
                        const uint32_t zero = 0u;
                        std::memcpy(rdram + pointerSlot, &zero, sizeof(zero));
                        return 1u;
                    }
                }
            }

            return 0u;
        }

        // Called on guest Heap::Heap (0x233B70) to register or cleanly reset a heap
        // arena even when re-initialized at the exact same (self, start, size).
        void notifyHeapInit(const uint8_t *rdram, uint32_t self, uint32_t rawStart, uint32_t rawSize)
        {
            const uint32_t selfKey = self & kGuestAddrMask;
            if (selfKey == 0u)
            {
                return;
            }
            uint32_t start = rawStart & kGuestAddrMask;
            uint32_t size = (rawSize & kGuestSizeMask) & ~3u;
            std::lock_guard<std::mutex> lock(m_mutex);
            if (start < 0x100000u || start >= m_ramSize || size == 0u ||
                static_cast<uint64_t>(start) + static_cast<uint64_t>(size) > m_ramSize)
            {
                if (!rdram || !readGuestHeapBoundsLocked(rdram, selfKey, start, size))
                {
                    return;
                }
            }

            if (!m_primaryHeapReady)
            {
                m_primaryHeapKey = selfKey;
                m_primaryHeapReady = true;
                HostHeapArena &primary = m_heaps[selfKey];
                initArena(primary, start, size);
                if (m_logToStderr)
                {
                    std::fprintf(stderr, "[bringup] host heap init self=%08x [%08x, %08x) size=%08x\n",
                                 selfKey, primary.start, primary.end, size);
                }
                return;
            }

            if (!m_fixEnabled)
            {
                return;
            }

            if (selfKey == m_primaryHeapKey)
            {
                for (auto it = m_heaps.begin(); it != m_heaps.end();)
                {
                    if (it->first != m_primaryHeapKey)
                        it = m_heaps.erase(it);
                    else
                        ++it;
                }
                initArena(m_heaps[m_primaryHeapKey], start, size);
                return;
            }

            const uint64_t newStart = start;
            const uint64_t newEnd = static_cast<uint64_t>(start) + size;
            for (auto it = m_heaps.begin(); it != m_heaps.end();)
            {
                if (it->first == m_primaryHeapKey)
                {
                    ++it;
                    continue;
                }
                const bool sameSelf = (it->first == selfKey);
                const bool overlaps = (static_cast<uint64_t>(it->second.start) < newEnd &&
                                       static_cast<uint64_t>(it->second.end) > newStart);
                if (sameSelf ||
                    (overlaps && !isLiveParentArenaLocked(it->second, newStart, newEnd)))
                {
                    it = m_heaps.erase(it);
                }
                else
                {
                    ++it;
                }
            }

            HostHeapArena &subArena = m_heaps[selfKey];
            initArena(subArena, start, size);
        }

        // Called on guest Heap::~Heap (0x233DD8) to tear down a sub-heap arena and
        // any nested child arenas even if its backing buffer was not freed via 0x233880.
        void notifyHeapDestroy(uint32_t self)
        {
            const uint32_t selfKey = self & kGuestAddrMask;
            std::lock_guard<std::mutex> lock(m_mutex);
            if (!m_fixEnabled || !m_primaryHeapReady || selfKey == m_primaryHeapKey)
            {
                return;
            }
            auto it = m_heaps.find(selfKey);
            if (it == m_heaps.end())
            {
                return;
            }
            const uint64_t deadStart = it->second.start;
            const uint64_t deadEnd = it->second.end;
            m_heaps.erase(it);
            teardownChildArenasLocked(selfKey, deadStart, deadEnd);
        }

        // Host replacement for guest Heap::Resize (0x233660): shrinks a live block
        // in place (16-byte rounded) and returns the unused tail to freeBlocks.
        uint32_t resize(uint8_t *rdram, uint32_t self, uint32_t ptrRaw, uint32_t newSize)
        {
            if (rdram == nullptr || !m_fixEnabled)
            {
                return ptrRaw;
            }
            const uint32_t pointer = ptrRaw & kGuestAddrMask;
            if (pointer == 0u || newSize > 0xFFFFFFF0u)
            {
                return ptrRaw;
            }
            const uint32_t alignedNewSize = std::max<uint32_t>(16u, (newSize + 15u) & ~15u);
            const uint32_t selfKey = self & kGuestAddrMask;

            std::lock_guard<std::mutex> lock(m_mutex);
            if (!m_primaryHeapReady)
            {
                return ptrRaw;
            }

            auto tryShrinkIn = [&](uint32_t arenaKey, HostHeapArena &arena) -> bool
            {
                auto it = arena.allocations.find(pointer);
                if (it == arena.allocations.end())
                {
                    return false;
                }
                const uint32_t oldSize = it->second.size;
                if (alignedNewSize < oldSize)
                {
                    const uint32_t tailStart = pointer + alignedNewSize;
                    const uint32_t tailSize = oldSize - alignedNewSize;
                    it->second.size = alignedNewSize;
                    insertAndCoalesceFreeBlockLocked(arena, tailStart, tailSize);
                    if (tailStart < m_ramSize)
                    {
                        const uint32_t zeroLen = std::min<uint32_t>(tailSize, m_ramSize - tailStart);
                        std::memset(rdram + tailStart, 0, zeroLen);
                    }
                    teardownChildArenasLocked(arenaKey, tailStart, static_cast<uint64_t>(tailStart) + tailSize);
                }
                return true;
            };

            auto targetIt = m_heaps.find(selfKey);
            if (targetIt != m_heaps.end() && tryShrinkIn(targetIt->first, targetIt->second))
            {
                return ptrRaw;
            }

            const bool insideTargetArena =
                (targetIt != m_heaps.end() &&
                 pointer >= targetIt->second.start && pointer < targetIt->second.end);
            if (!insideTargetArena)
            {
                for (auto it = m_heaps.begin(); it != m_heaps.end(); ++it)
                {
                    if (it->first == selfKey)
                    {
                        continue;
                    }
                    auto allocIt = it->second.allocations.find(pointer);
                    if (allocIt == it->second.allocations.end())
                    {
                        continue;
                    }
                    if (targetIt != m_heaps.end())
                    {
                        const uint64_t candStart = allocIt->first;
                        const uint64_t candEnd = candStart + allocIt->second.size;
                        if (candStart < static_cast<uint64_t>(targetIt->second.end) &&
                            candEnd > static_cast<uint64_t>(targetIt->second.start))
                        {
                            continue;
                        }
                    }
                    tryShrinkIn(it->first, it->second);
                    break;
                }
            }
            return ptrRaw;
        }

        // Host replacement for guest Heap::GetFree (0x233AE0).
        uint32_t totalFreeBytes(const uint8_t *rdram, uint32_t self)
        {
            const uint32_t selfKey = self & kGuestAddrMask;
            std::lock_guard<std::mutex> lock(m_mutex);
            if (!m_primaryHeapReady)
            {
                if (rdram == nullptr)
                    return 0u;
                uint32_t start = 0u;
                uint32_t size = 0u;
                return readGuestHeapBoundsLocked(rdram, selfKey, start, size) ? size : 0u;
            }
            const uint32_t targetKey = m_fixEnabled ? selfKey : m_primaryHeapKey;
            auto it = m_heaps.find(targetKey);
            if (it == m_heaps.end())
            {
                if (!rdram)
                    return 0u;
                uint32_t start = 0u;
                uint32_t size = 0u;
                if (m_fixEnabled && readGuestHeapBoundsLocked(rdram, selfKey, start, size))
                {
                    return size;
                }
                it = m_heaps.find(m_primaryHeapKey);
                if (it == m_heaps.end())
                    return 0u;
            }
            uint64_t total = 0ull;
            for (const auto &kv : it->second.freeBlocks)
            {
                total += kv.second;
            }
            return static_cast<uint32_t>(std::min<uint64_t>(total, 0xFFFFFFFFull));
        }

        // Diagnostic/test inspection helpers.
        size_t heapCount() const
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            return m_heaps.size();
        }

        bool hasHeap(uint32_t self) const
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            return m_heaps.find(self & kGuestAddrMask) != m_heaps.end();
        }

        uint32_t oomCount() const
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            return m_oomLogCount;
        }

        bool verifyArenaInvariants(uint32_t self,
                                   uint64_t *outTotalFree = nullptr,
                                   uint64_t *outTotalLive = nullptr,
                                   size_t *outFreeBlockCount = nullptr,
                                   size_t *outLiveAllocCount = nullptr) const
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            const auto it = m_heaps.find(self & kGuestAddrMask);
            if (it == m_heaps.end())
            {
                return false;
            }
            const HostHeapArena &arena = it->second;
            if (arena.end < arena.start)
            {
                return false;
            }
            const uint64_t regionSize = static_cast<uint64_t>(arena.end) - arena.start;

            // Collect and verify non-overlapping, in-bounds, fully coalesced intervals.
            struct Span
            {
                uint64_t start;
                uint64_t end;
                bool isFree;
            };
            std::vector<Span> spans;
            spans.reserve(arena.freeBlocks.size() + arena.allocations.size());

            uint64_t totalFree = 0ull;
            uint64_t prevFreeEnd = 0ull;
            bool hasPrevFree = false;
            for (const auto &kv : arena.freeBlocks)
            {
                if (kv.second == 0u)
                {
                    return false;
                }
                const uint64_t s = kv.first;
                const uint64_t e = s + kv.second;
                if (s < arena.start || e > arena.end)
                {
                    return false;
                }
                if (hasPrevFree && s <= prevFreeEnd)
                {
                    // Overlapping or uncoalesced adjacent free blocks!
                    return false;
                }
                prevFreeEnd = e;
                hasPrevFree = true;
                totalFree += kv.second;
                spans.push_back(Span{s, e, true});
            }

            uint64_t totalLive = 0ull;
            for (const auto &kv : arena.allocations)
            {
                if (kv.second.size == 0u)
                {
                    return false;
                }
                const uint64_t s = kv.first;
                const uint64_t e = s + kv.second.size;
                if (s < arena.start || e > arena.end)
                {
                    return false;
                }
                totalLive += kv.second.size;
                spans.push_back(Span{s, e, false});
            }

            if (totalFree + totalLive != regionSize)
            {
                return false;
            }

            std::sort(spans.begin(), spans.end(), [](const Span &a, const Span &b)
            {
                return a.start < b.start;
            });

            uint64_t cursor = arena.start;
            for (const Span &sp : spans)
            {
                if (sp.start != cursor)
                {
                    return false;
                }
                cursor = sp.end;
            }
            if (cursor != arena.end)
            {
                return false;
            }

            if (outTotalFree)
            {
                *outTotalFree = totalFree;
            }
            if (outTotalLive)
            {
                *outTotalLive = totalLive;
            }
            if (outFreeBlockCount)
            {
                *outFreeBlockCount = arena.freeBlocks.size();
            }
            if (outLiveAllocCount)
            {
                *outLiveAllocCount = arena.allocations.size();
            }
            return true;
        }

    private:
        bool readGuestHeapBoundsLocked(const uint8_t *rdram,
                                       uint32_t selfKey,
                                       uint32_t &outStart,
                                       uint32_t &outSize) const
        {
            if (selfKey == 0u || selfKey > m_ramSize - 0x44u)
            {
                return false;
            }
            uint32_t rawStart = 0u;
            uint32_t rawSize = 0u;
            std::memcpy(&rawStart, rdram + selfKey + 0x38u, sizeof(rawStart));
            std::memcpy(&rawSize, rdram + selfKey + 0x40u, sizeof(rawSize));
            const uint32_t start = rawStart & kGuestAddrMask;
            const uint32_t size = rawSize & kGuestSizeMask;
            if (start < 0x100000u || start >= m_ramSize || size == 0u ||
                static_cast<uint64_t>(start) + static_cast<uint64_t>(size) > m_ramSize)
            {
                return false;
            }
            outStart = start;
            outSize = size;
            return true;
        }

        static void initArena(HostHeapArena &arena, uint32_t start, uint32_t size)
        {
            arena.start = start;
            arena.end = start + size;
            arena.freeBlocks.clear();
            arena.allocations.clear();
            arena.freeBlocks[start] = size;
        }

        HostHeapArena &ensureHeapLocked(const uint8_t *rdram, uint32_t selfKey)
        {
            if (!m_primaryHeapReady)
            {
                uint32_t start = 0u;
                uint32_t size = 0u;
                if (!readGuestHeapBoundsLocked(rdram, selfKey, start, size))
                {
                    start = m_defaultStart;
                    size = m_defaultSize;
                }
                m_primaryHeapKey = selfKey;
                m_primaryHeapReady = true;
                HostHeapArena &primary = m_heaps[selfKey];
                initArena(primary, start, size);
                if (m_logToStderr)
                {
                    std::fprintf(stderr, "[bringup] host heap self=%08x [%08x, %08x) size=%08x\n",
                                 selfKey, primary.start, primary.end, size);
                }
                return primary;
            }

            if (!m_fixEnabled || selfKey == m_primaryHeapKey)
            {
                return m_heaps[m_primaryHeapKey];
            }

            uint32_t start = 0u;
            uint32_t size = 0u;
            const bool validBounds = readGuestHeapBoundsLocked(rdram, selfKey, start, size);

            auto existing = m_heaps.find(selfKey);
            if (existing != m_heaps.end())
            {
                if (validBounds && (existing->second.start != start || existing->second.end != start + size))
                {
                    initArena(existing->second, start, size);
                }
                return existing->second;
            }

            if (!validBounds)
            {
                return m_heaps[m_primaryHeapKey];
            }

            const uint64_t newStart = start;
            const uint64_t newEnd = static_cast<uint64_t>(start) + size;
            for (auto it = m_heaps.begin(); it != m_heaps.end();)
            {
                if (it->first != m_primaryHeapKey &&
                    static_cast<uint64_t>(it->second.start) < newEnd &&
                    static_cast<uint64_t>(it->second.end) > newStart &&
                    !isLiveParentArenaLocked(it->second, newStart, newEnd))
                {
                    it = m_heaps.erase(it);
                }
                else
                {
                    ++it;
                }
            }

            HostHeapArena &subArena = m_heaps[selfKey];
            initArena(subArena, start, size);
            return subArena;
        }

        static bool isLiveParentArenaLocked(const HostHeapArena &candidate,
                                            uint64_t childStart,
                                            uint64_t childEnd)
        {
            if (static_cast<uint64_t>(candidate.start) == childStart &&
                static_cast<uint64_t>(candidate.end) == childEnd)
            {
                return false;
            }
            if (childStart < static_cast<uint64_t>(candidate.start) ||
                childEnd > static_cast<uint64_t>(candidate.end))
            {
                return false;
            }
            auto it = candidate.allocations.upper_bound(static_cast<uint32_t>(childStart));
            if (it == candidate.allocations.begin())
            {
                return false;
            }
            --it;
            const uint64_t allocStart = it->first;
            const uint64_t allocEnd = allocStart + it->second.size;
            return allocStart <= childStart && allocEnd >= childEnd;
        }

        bool isInGuestGuardRangeLocked(const uint8_t *rdram, uint32_t selfKey, uint32_t pointer) const
        {
            if (rdram == nullptr || selfKey == 0u || selfKey > m_ramSize - 0x10u)
            {
                return false;
            }
            uint32_t guardStart = 0u;
            uint32_t guardEnd = 0u;
            std::memcpy(&guardStart, rdram + selfKey + 0x08u, sizeof(guardStart));
            std::memcpy(&guardEnd, rdram + selfKey + 0x0Cu, sizeof(guardEnd));
            guardStart &= kGuestAddrMask;
            guardEnd &= kGuestAddrMask;
            return guardStart < guardEnd && pointer >= guardStart && pointer < guardEnd;
        }

        static void insertAndCoalesceFreeBlockLocked(HostHeapArena &arena, uint32_t pointer, uint32_t origSize)
        {
            const uint64_t freedStart = pointer;
            uint64_t mergedSize = origSize;
            auto next = arena.freeBlocks.lower_bound(pointer);
            if (next != arena.freeBlocks.end() &&
                freedStart + mergedSize == static_cast<uint64_t>(next->first))
            {
                mergedSize += next->second;
                arena.freeBlocks.erase(next);
            }
            auto prev = arena.freeBlocks.lower_bound(pointer);
            if (prev != arena.freeBlocks.begin())
            {
                --prev;
                if (static_cast<uint64_t>(prev->first) + prev->second == freedStart)
                {
                    prev->second = static_cast<uint32_t>(static_cast<uint64_t>(prev->second) + mergedSize);
                }
                else
                {
                    arena.freeBlocks[pointer] = static_cast<uint32_t>(mergedSize);
                }
            }
            else
            {
                arena.freeBlocks[pointer] = static_cast<uint32_t>(mergedSize);
            }
        }

        void teardownChildArenasLocked(uint32_t skipKey, uint64_t freedStart, uint64_t freedEnd)
        {
            for (auto it = m_heaps.begin(); it != m_heaps.end();)
            {
                if (it->first == skipKey || it->first == m_primaryHeapKey)
                {
                    ++it;
                    continue;
                }
                const uint64_t childKey = it->first;
                const uint64_t childStart = it->second.start;
                const uint64_t childEnd = it->second.end;
                const bool controlInside = (childKey >= freedStart && childKey < freedEnd);
                const bool regionInside = (childStart >= freedStart && childEnd <= freedEnd);
                if (controlInside || regionInside)
                {
                    it = m_heaps.erase(it);
                }
                else
                {
                    ++it;
                }
            }
        }

        void freeBlockLocked(uint8_t *rdram,
                             uint32_t arenaKey,
                             HostHeapArena &arena,
                             std::map<uint32_t, HostHeapAllocInfo>::iterator allocation,
                             bool teardownChildren)
        {
            const uint32_t pointer = allocation->first;
            const uint32_t origSize = allocation->second.size;
            const uint64_t freedStart = pointer;
            const uint64_t freedEnd = freedStart + origSize;
            arena.allocations.erase(allocation);

            // Guest Heap::FreePrivate (0x233880) zeroes freed blocks when (self->flags & 2) != 0,
            // which SubHeap::SubHeap (0x13D080) sets so reused sub-heap memory is always zeroed.
            if (m_fixEnabled && rdram != nullptr && arenaKey != 0u && arenaKey <= m_ramSize - 0x40u)
            {
                uint32_t heapFlags = 0u;
                std::memcpy(&heapFlags, rdram + arenaKey + 0x3Cu, sizeof(heapFlags));
                if ((heapFlags & 2u) != 0u && pointer < m_ramSize)
                {
                    const uint32_t zeroLen = std::min<uint32_t>(origSize, m_ramSize - pointer);
                    std::memset(rdram + pointer, 0, zeroLen);
                }
            }

            insertAndCoalesceFreeBlockLocked(arena, pointer, origSize);

            if (teardownChildren)
            {
                teardownChildArenasLocked(arenaKey, freedStart, freedEnd);
            }
        }

        void logOomLocked(uint32_t selfKey,
                          const HostHeapArena &arena,
                          uint32_t size,
                          uint32_t align,
                          uint32_t ra,
                          bool fromEnd)
        {
            ++m_oomLogCount;
            if (!m_logToStderr || m_oomLogCount > 10u)
            {
                return;
            }

            uint64_t totalFree = 0ull;
            uint32_t largestFree = 0u;
            for (const auto &entry : arena.freeBlocks)
            {
                totalFree += entry.second;
                if (entry.second > largestFree)
                {
                    largestFree = entry.second;
                }
            }

            uint64_t totalLive = 0ull;
            std::map<uint32_t, std::pair<uint32_t, uint64_t>> bySize;
            std::map<uint32_t, std::pair<uint32_t, uint64_t>> byRa;
            for (const auto &entry : arena.allocations)
            {
                const uint32_t allocSize = entry.second.size;
                const uint32_t allocRa = entry.second.ra;
                totalLive += allocSize;
                auto &szStat = bySize[allocSize];
                ++szStat.first;
                szStat.second += allocSize;
                auto &raStat = byRa[allocRa];
                ++raStat.first;
                raStat.second += allocSize;
            }

            std::fprintf(stderr,
                         "[bringup] host heap OOM self=%08x [%08x,%08x) fromEnd=%u size=%08x align=%08x ra=%08x "
                         "totalFree=%08llx largestFree=%08x liveBytes=%08llx freeBlocks=%zu liveAllocs=%zu heaps=%zu\n",
                         selfKey, arena.start, arena.end, fromEnd ? 1u : 0u, size, align, ra,
                         static_cast<unsigned long long>(totalFree), largestFree,
                         static_cast<unsigned long long>(totalLive),
                         arena.freeBlocks.size(), arena.allocations.size(), m_heaps.size());

            struct TopEntry
            {
                uint32_t key;
                uint32_t count;
                uint64_t bytes;
            };
            auto dumpTop = [](const char *label, const std::map<uint32_t, std::pair<uint32_t, uint64_t>> &table)
            {
                std::vector<TopEntry> items;
                items.reserve(table.size());
                for (const auto &kv : table)
                {
                    items.push_back(TopEntry{kv.first, kv.second.first, kv.second.second});
                }
                std::sort(items.begin(), items.end(), [](const TopEntry &a, const TopEntry &b)
                {
                    if (a.bytes != b.bytes)
                    {
                        return a.bytes > b.bytes;
                    }
                    return a.count > b.count;
                });
                const size_t limit = std::min<size_t>(items.size(), 5u);
                if (limit == 0u)
                {
                    return;
                }
                std::fprintf(stderr, "[bringup]   top %s:", label);
                for (size_t i = 0u; i < limit; ++i)
                {
                    std::fprintf(stderr, " %08x(n=%u,bytes=%08llx)",
                                 items[i].key, items[i].count,
                                 static_cast<unsigned long long>(items[i].bytes));
                }
                std::fprintf(stderr, "\n");
            };
            dumpTop("sizes", bySize);
            dumpTop("ra", byRa);
        }

        mutable std::mutex m_mutex;
        std::map<uint32_t, HostHeapArena> m_heaps;
        uint32_t m_primaryHeapKey = 0u;
        bool m_primaryHeapReady = false;
        uint32_t m_oomLogCount = 0u;
        bool m_fixEnabled = true;
        bool m_logToStderr = true;
        uint32_t m_ramSize = kDefaultRamSize;
        uint32_t m_defaultStart = kDefaultHeapStart;
        uint32_t m_defaultSize = kDefaultHeapSize;
    };
}
