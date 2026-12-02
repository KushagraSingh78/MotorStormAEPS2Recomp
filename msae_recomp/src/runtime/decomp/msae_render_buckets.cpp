#include "msae_render_buckets.h"
#include "msae_decomp_common.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstring>
#include <type_traits>
#include <utility>
#include <vector>

namespace msae::decomp::buckets
{
    namespace
    {
        PS2Runtime::RecompiledFunction g_orig23E6E0 = nullptr;
        PS2Runtime::RecompiledFunction g_orig23E710 = nullptr;
        PS2Runtime::RecompiledFunction g_orig23E870 = nullptr;
        PS2Runtime::RecompiledFunction g_orig23E988 = nullptr;
        PS2Runtime::RecompiledFunction g_orig281830 = nullptr;
        PS2Runtime::RecompiledFunction g_orig282168 = nullptr;
        PS2Runtime::RecompiledFunction g_orig289E88 = nullptr;
        PS2Runtime::RecompiledFunction g_orig289FF0 = nullptr;

        // Inline 1:1 port of sub_002BAAD0 (DMA buffer headroom check).
        bool dmaCommitCheckInline(const uint8_t *rdram, uint32_t dmaObj, uint32_t idx, uint32_t addBytes)
        {
            if (idx >= 2u || (addBytes & 0xFu) != 0u)
                return false;
            if (idx == 0u)
            {
                const uint32_t base = readU32(rdram, dmaObj + 0x00u);
                const uint32_t cur = readU32(rdram, dmaObj + 0x10u);
                const uint32_t cap = readU32(rdram, dmaObj + 0x18u);
                const uint32_t used = cur - base;
                if ((cap - 0x400u) < used)
                    return false;
            }
            else
            {
                const uint32_t slot = dmaObj + (idx << 2);
                const uint32_t base = readU32(rdram, slot + 0x00u);
                const uint32_t cur = readU32(rdram, slot + 0x10u);
                const uint32_t cap = readU32(rdram, slot + 0x18u);
                const uint32_t used = cur - base;
                if ((cap - 0x400u) < used)
                    return false;
            }
            if (addBytes == 0u)
                return true;
            const uint32_t slot = dmaObj + (idx << 2);
            const uint32_t base = readU32(rdram, slot + 0x00u);
            const uint32_t cur = readU32(rdram, slot + 0x10u) + addBytes;
            const uint32_t cap = readU32(rdram, slot + 0x18u);
            return (cur - base) <= cap;
        }

        // Inline 1:1 port of sub_0028A288 (GS VRAM ring flush & epoch bump).
        void vramRingFlushInline(uint8_t *rdram, uint32_t vramRing)
        {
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

        struct VramResidencyTracker
        {
            static constexpr uint32_t kMaxPages = 512u;
            uint32_t lastVramRing = 0u;
            std::array<uint32_t, kMaxPages> ownerTex{};
            std::array<uint32_t, kMaxPages> ownerHdr{};

            void reset(uint32_t vramRing)
            {
                lastVramRing = vramRing;
                ownerTex.fill(0u);
                ownerHdr.fill(0u);
            }

            bool isResident(uint32_t vramRing, uint16_t pageBase, uint32_t pages, uint32_t tex, uint32_t hdr)
            {
                if (vramRing != lastVramRing)
                {
                    reset(vramRing);
                    return false;
                }
                if (pages == 0u || static_cast<uint32_t>(pageBase) + pages > kMaxPages)
                    return false;
                for (uint32_t p = 0u; p < pages; ++p)
                {
                    const uint32_t idx = static_cast<uint32_t>(pageBase) + p;
                    if (ownerTex[idx] != tex || ownerHdr[idx] != hdr)
                        return false;
                }
                return true;
            }

            void markResident(uint32_t vramRing, uint16_t pageBase, uint32_t pages, uint32_t tex, uint32_t hdr)
            {
                if (vramRing != lastVramRing)
                    reset(vramRing);
                if (pages == 0u || static_cast<uint32_t>(pageBase) + pages > kMaxPages)
                    return;
                for (uint32_t p = 0u; p < pages; ++p)
                {
                    const uint32_t idx = static_cast<uint32_t>(pageBase) + p;
                    ownerTex[idx] = tex;
                    ownerHdr[idx] = hdr;
                }
            }
        };

        VramResidencyTracker &vramResidency()
        {
            static VramResidencyTracker tracker;
            return tracker;
        }

        bool vramResidencyBypassEnabled()
        {
            static const bool enabled = !diffVerifyEnabled() && subToggleEnabled("MSAE_VRAM_RESIDENCY", false);
            return enabled;
        }

        void callGuestQsort(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime,
                            uint32_t baseAddr, uint32_t count, uint32_t elemSize, uint32_t cmpAddr)
        {
            R5900Context sub = *ctx;
            setRegU32(&sub, 4, baseAddr);
            setRegU32(&sub, 5, count);
            setRegU32(&sub, 6, elemSize);
            setRegU32(&sub, 7, cmpAddr);
            callGuestAddress(0x299E38u, rdram, &sub, runtime);
        }

        // 0x23E6E0: Sort opaque/solid render bucket by material/shader key (0x23E0A8).
        void hook23E6E0(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
        {
            const uint32_t bucket = getRegU32(ctx, 4);
            const uint32_t itemsAddr = readU32(rdram, bucket + 0x08u);
            const uint32_t count = readU32(rdram, bucket + 0x14u);
            if (count > 1u)
            {
                if (diffVerifyEnabled())
                {
                    callGuestQsort(rdram, ctx, runtime, itemsAddr, count, 4u, 0x23E0A8u);
                }
                else
                {
                    thread_local std::vector<uint32_t> tlsItems;
                    thread_local std::vector<uint32_t> tlsKeys;
                    tlsItems.resize(count);
                    tlsKeys.resize(count);
                    for (uint32_t i = 0u; i < count; ++i)
                    {
                        const uint32_t item = readU32(rdram, itemsAddr + (i << 2));
                        tlsItems[i] = item;
                        const uint32_t mat = (item != 0u) ? readU32(rdram, item + 0x40u) : 0u;
                        tlsKeys[i] = (mat != 0u) ? readU32(rdram, mat + 0x1Cu) : 0u;
                    }
                    sortBucketMaterialDesc(tlsItems.data(), tlsKeys.data(), count);
                    for (uint32_t i = 0u; i < count; ++i)
                        writeU32(rdram, itemsAddr + (i << 2), tlsItems[i]);
                }
            }
            finishHookReturn(ctx);
        }

        // 0x23E710: Compute camera distance + material bias and sort alpha bucket (0x23E0D8).
        void hook23E710(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
        {
            const uint32_t bucket = getRegU32(ctx, 4);
            const uint32_t camObj = readU32(rdram, 0x32C4E0u);
            const float camX = readF32(rdram, camObj + 0x70u);
            const float camY = readF32(rdram, camObj + 0x74u);
            const float camZ = readF32(rdram, camObj + 0x78u);

            const uint32_t count = readU32(rdram, bucket + 0x14u);
            const uint32_t itemsAddr = readU32(rdram, bucket + 0x08u);
            thread_local std::vector<uint32_t> tlsItems;
            thread_local std::vector<float> tlsDists;
            if (count != 0u)
            {
                if (!diffVerifyEnabled())
                {
                    tlsItems.resize(count);
                    tlsDists.resize(count);
                }
                for (uint32_t i = 0u; i < count; ++i)
                {
                    const uint32_t item = readU32(rdram, itemsAddr + (i << 2));
                    float dist = readF32(rdram, item + 0x54u);
                    if (dist == 0.0f)
                    {
                        const uint32_t xform = readU32(rdram, item + 0x44u);
                        const float dx = readF32(rdram, xform + 0x60u) - camX;
                        const float dy = readF32(rdram, xform + 0x64u) - camY;
                        const float dz = readF32(rdram, xform + 0x68u) - camZ;
                        dist = std::sqrt(dx * dx + dy * dy + dz * dz);
                        writeF32(rdram, item + 0x54u, dist);
                    }

                    const uint32_t mat = readU32(rdram, item + 0x40u);
                    const uint32_t matType = readU32(rdram, mat + 0x18u);
                    if (matType >= 0x65u)
                    {
                        dist -= 0.5f;
                        writeF32(rdram, item + 0x54u, dist);
                    }
                    else if (static_cast<uint32_t>(matType - 0x11u) < 5u)
                    {
                        dist -= 1.0f;
                        writeF32(rdram, item + 0x54u, dist);
                    }
                    if (!diffVerifyEnabled())
                    {
                        tlsItems[i] = item;
                        tlsDists[i] = dist;
                    }
                }
            }

            if (count > 1u)
            {
                if (diffVerifyEnabled())
                {
                    callGuestQsort(rdram, ctx, runtime, itemsAddr, count, 4u, 0x23E0D8u);
                }
                else
                {
                    sortBucketCamDistDesc(tlsItems.data(), tlsDists.data(), count);
                    for (uint32_t i = 0u; i < count; ++i)
                        writeU32(rdram, itemsAddr + (i << 2), tlsItems[i]);
                }
            }
            finishHookReturn(ctx);
        }

        // 0x23E870: Compute camera distance (no bias) and sort bucket (0x23E118).
        void hook23E870(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
        {
            const uint32_t bucket = getRegU32(ctx, 4);
            const uint32_t camObj = readU32(rdram, 0x32C4E0u);
            const float camX = readF32(rdram, camObj + 0x70u);
            const float camY = readF32(rdram, camObj + 0x74u);
            const float camZ = readF32(rdram, camObj + 0x78u);

            const uint32_t count = readU32(rdram, bucket + 0x14u);
            const uint32_t itemsAddr = readU32(rdram, bucket + 0x08u);
            thread_local std::vector<uint32_t> tlsItems;
            thread_local std::vector<float> tlsDists;
            if (count != 0u)
            {
                if (!diffVerifyEnabled())
                {
                    tlsItems.resize(count);
                    tlsDists.resize(count);
                }
                for (uint32_t i = 0u; i < count; ++i)
                {
                    const uint32_t item = readU32(rdram, itemsAddr + (i << 2));
                    float dist = readF32(rdram, item + 0x54u);
                    if (dist == 0.0f)
                    {
                        const uint32_t xform = readU32(rdram, item + 0x44u);
                        const float dx = readF32(rdram, xform + 0x60u) - camX;
                        const float dy = readF32(rdram, xform + 0x64u) - camY;
                        const float dz = readF32(rdram, xform + 0x68u) - camZ;
                        dist = std::sqrt(dx * dx + dy * dy + dz * dz);
                        writeF32(rdram, item + 0x54u, dist);
                    }
                    if (!diffVerifyEnabled())
                    {
                        tlsItems[i] = item;
                        tlsDists[i] = dist;
                    }
                }
            }

            if (count > 1u)
            {
                if (diffVerifyEnabled())
                {
                    callGuestQsort(rdram, ctx, runtime, itemsAddr, count, 4u, 0x23E118u);
                }
                else
                {
                    sortBucketCamDistAsc(tlsItems.data(), tlsDists.data(), count);
                    for (uint32_t i = 0u; i < count; ++i)
                        writeU32(rdram, itemsAddr + (i << 2), tlsItems[i]);
                }
            }
            finishHookReturn(ctx);
        }

        // 0x23E988: Render-bucket dispatch loop (environment, fog override, batch submission).
        void hook23E988(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
        {
            if (shouldFallbackToGuestOnCrossThreadNest(runtime) && g_orig23E988)
            {
                g_orig23E988(rdram, ctx, runtime);
                return;
            }

            const uint32_t bucket = getRegU32(ctx, 4);
            if (bucket == 0u || readU32(rdram, bucket + 0x14u) == 0u)
            {
                finishHookReturn(ctx);
                return;
            }

            // Keep loop index on guest stack inside our own frame so 0x23EB88 can advance it in place.
            const uint32_t savedSp = getRegU32(ctx, 29);
            const uint32_t frameBase = savedSp - 0x20u;
            const uint32_t idxAddr = frameBase + 0x10u;

            const uint32_t defaultEnv = readU32(rdram, 0x32C2E0u);
            if (defaultEnv != 0u)
            {
                R5900Context sub = *ctx;
                setRegU32(&sub, 29, frameBase);
                setRegU32(&sub, 4, defaultEnv);
                callGuestAddress(0x24DA18u, rdram, &sub, runtime);
            }

            const uint32_t gsCtx = readU32(rdram, 0x32C1E8u);
            uint32_t curEnv = 0u;
            int32_t envChanges = 0;
            uint32_t fogOverridden = 0u;

            writeU32(rdram, idxAddr, 0u);

            while (readU32(rdram, idxAddr) < readU32(rdram, bucket + 0x14u))
            {
                if (runtime && runtime->isStopRequested())
                    break;

                const uint32_t curIdx = readU32(rdram, idxAddr);
                const uint32_t items = readU32(rdram, bucket + 0x08u);
                if (items == 0u)
                    break;
                const uint32_t item = readU32(rdram, items + (curIdx << 2));
                const uint16_t flags = readU16(rdram, item + 0x4Cu);
                const uint32_t env = readU32(rdram, item + 0x58u);
                const uint32_t bit3 = (static_cast<uint32_t>(flags) >> 3) & 1u;

                if (env != 0u && env != curEnv)
                {
                    R5900Context sub = *ctx;
                    setRegU32(&sub, 29, frameBase);
                    setRegU32(&sub, 4, env);
                    callGuestAddress(0x24DA18u, rdram, &sub, runtime);
                    curEnv = env;
                    ++envChanges;
                }

                const uint32_t itemForFog = readU32(rdram, readU32(rdram, bucket + 0x08u) + (readU32(rdram, idxAddr) << 2));
                const uint8_t fogByte = readU8(rdram, itemForFog + 0x4Eu);
                if (fogByte < 0xFFu)
                {
                    R5900Context sub = *ctx;
                    setRegU32(&sub, 29, frameBase);
                    setRegU32(&sub, 4, gsCtx);
                    setRegU32(&sub, 5, 1u);
                    setRegU32(&sub, 6, fogByte);
                    callGuestAddress(0x2817E8u, rdram, &sub, runtime);
                    fogOverridden = 1u;
                }
                else if (fogOverridden != 0u)
                {
                    R5900Context sub = *ctx;
                    setRegU32(&sub, 29, frameBase);
                    setRegU32(&sub, 4, gsCtx);
                    setRegU32(&sub, 5, 0u);
                    setRegU32(&sub, 6, 0xFFu);
                    callGuestAddress(0x2817E8u, rdram, &sub, runtime);
                    fogOverridden = 0u;
                }

                if (bit3 != 0u)
                {
                    const uint32_t itemMat = readU32(
                        rdram,
                        readU32(rdram, readU32(rdram, bucket + 0x08u) + (readU32(rdram, idxAddr) << 2)) + 0x40u);
                    if (itemMat != 0u)
                    {
                        R5900Context sub = *ctx;
                        setRegU32(&sub, 29, frameBase);
                        setRegU32(&sub, 4, itemMat);
                        setRegU32(&sub, 5, 1u);
                        callGuestAddress(0x24E2F8u, rdram, &sub, runtime);
                    }
                    else
                    {
                        R5900Context sub = *ctx;
                        setRegU32(&sub, 29, frameBase);
                        setRegU32(&sub, 4, 1u);
                        setRegU32(&sub, 5, 0u);
                        setRegU32(&sub, 6, 0u);
                        setRegU32(&sub, 7, 0u);
                        callGuestAddress(0x24E760u, rdram, &sub, runtime);
                    }

                    writeU32(rdram, 0x32C314u, bit3);
                    writeU32(rdram, 0x32C318u, bit3 & ((static_cast<uint32_t>(flags) >> 4) & 1u));

                    {
                        R5900Context sub = *ctx;
                        setRegU32(&sub, 29, frameBase);
                        setRegU32(&sub, 4, bucket);
                        setRegU32(&sub, 5, idxAddr);
                        setRegU32(&sub, 6, readU32(rdram, bucket + 0x14u));
                        callGuestAddress(0x23EB88u, rdram, &sub, runtime);
                    }

                    writeU32(rdram, 0x32C314u, 0u);
                    writeU32(rdram, 0x32C318u, 0u);
                }
                else
                {
                    R5900Context sub = *ctx;
                    setRegU32(&sub, 29, frameBase);
                    setRegU32(&sub, 4, bucket);
                    setRegU32(&sub, 5, idxAddr);
                    setRegU32(&sub, 6, readU32(rdram, bucket + 0x14u));
                    callGuestAddress(0x23EB88u, rdram, &sub, runtime);
                }

                writeU32(rdram, idxAddr, readU32(rdram, idxAddr) + 1u);
            }

            if (fogOverridden != 0u)
            {
                R5900Context sub = *ctx;
                setRegU32(&sub, 29, frameBase);
                setRegU32(&sub, 4, gsCtx);
                setRegU32(&sub, 5, 0u);
                setRegU32(&sub, 6, 0xFFu);
                callGuestAddress(0x2817E8u, rdram, &sub, runtime);
            }
            if (envChanges > 0 && defaultEnv != 0u)
            {
                R5900Context sub = *ctx;
                setRegU32(&sub, 29, frameBase);
                setRegU32(&sub, 4, defaultEnv);
                callGuestAddress(0x24DA18u, rdram, &sub, runtime);
            }

            finishHookReturn(ctx);
        }

        void run281830Body(uint8_t *rdram, uint32_t gsCtx, uint32_t slot, uint32_t mat)
        {
            const uint32_t slotOff = slot * 0x48u;
            const uint32_t texSlot = readU32(rdram, mat + 0x40u + ((slot & 0xFFu) << 2));
            const uint32_t primAddr = gsCtx + slotOff + 0x380u;

            // Update PRIM TME bit (bit 4) and dirty flag (0x4000 << slot).
            if (texSlot != 0u)
            {
                const uint64_t prim = readU64(rdram, primAddr);
                if ((prim & 0x10ull) == 0ull)
                {
                    writeU64(rdram, primAddr, prim | 0x10ull);
                    writeU32(rdram, gsCtx + 0x458u, readU32(rdram, gsCtx + 0x458u) | (0x4000u << (slot & 31u)));
                }
            }
            else
            {
                const uint64_t prim = readU64(rdram, primAddr);
                if ((prim & 0x10ull) != 0ull)
                {
                    writeU64(rdram, primAddr, prim & ~0x10ull);
                    writeU32(rdram, gsCtx + 0x458u, readU32(rdram, gsCtx + 0x458u) | (0x4000u << (slot & 31u)));
                }
            }

            // Update diffuse RGBA at gsCtx + slotOff + 0x3B8 (alpha halved via >> 25 << 24).
            const uint32_t colorAddr = gsCtx + slotOff + 0x3B8u;
            const uint32_t matColor = readU32(rdram, mat + 0x20u);
            if (readU8(rdram, gsCtx + 0x4D4u) != 0u)
            {
                const uint32_t curAlpha = (readU32(rdram, colorAddr) >> 25) << 24;
                writeU32(rdram, colorAddr, (matColor & 0x00FFFFFFu) | curAlpha);
            }
            else
            {
                const uint32_t matAlpha = (matColor >> 25) << 24;
                writeU32(rdram, colorAddr, (matColor & 0x00FFFFFFu) | matAlpha);
            }

            if (texSlot == 0u)
                return;

            const uint32_t texHdr = readU32(rdram, texSlot + 0x14u);
            const uint16_t basePage = readU16(rdram, texSlot + 0x20u);
            const uint16_t hdrFlags = readU16(rdram, texHdr + 0x26u);
            const bool hasClut = (hdrFlags & 0x100u) != 0u;

            uint64_t tex0 = encodeGsTex0(
                basePage,
                readU16(rdram, texHdr + 0x46u),
                readU8(rdram, texHdr + 0x36u),
                readU8(rdram, texSlot + 0x26u),
                readU8(rdram, texSlot + 0x24u),
                readU8(rdram, texSlot + 0x25u),
                readU8(rdram, texSlot + 0x2Du),
                readU8(rdram, texSlot + 0x2Cu),
                hasClut,
                hasClut ? readU8(rdram, texHdr + 0x2Du) : 0u,
                hasClut ? readU8(rdram, texHdr + 0x2Eu) : 0u);

            const uint32_t tex0Addr = gsCtx + slotOff + 0x390u;
            writeU64(rdram, tex0Addr, tex0);

            // Check 64-bit state word at gsCtx+0x458 for override mask (0x8100ULL << 42).
            const uint64_t overriddenTex0 = applyGsTex0Override(tex0, readU64(rdram, gsCtx + 0x458u));
            if (overriddenTex0 != tex0)
            {
                tex0 = overriddenTex0;
                writeU64(rdram, tex0Addr, tex0);
            }
            writeU32(rdram, gsCtx + 0x458u, readU32(rdram, gsCtx + 0x458u) | (0x100u << (slot & 31u)));

            // TEX1_1 at gsCtx + slotOff + 0x398
            const uint32_t tex1Addr = gsCtx + slotOff + 0x398u;
            uint64_t tex1 = static_cast<uint64_t>(readU8(rdram, texSlot + 0x2Eu)) |
                            (static_cast<uint64_t>(readU8(rdram, texSlot + 0x2Bu)) << 5) |
                            (static_cast<uint64_t>(readU8(rdram, texSlot + 0x2Au)) << 6) |
                            (static_cast<uint64_t>(readU8(rdram, texSlot + 0x2Fu)) << 19) |
                            (static_cast<uint64_t>(static_cast<uint32_t>(static_cast<int32_t>(readS16(rdram, texSlot + 0x30u)))) << 32);
            if (readU32(rdram, 0x32C7E0u) != 0u)
            {
                const uint32_t hdr = readU32(rdram, texSlot + 0x14u);
                const uint64_t mxl = static_cast<uint64_t>(
                    static_cast<int64_t>(static_cast<int32_t>(readU8(rdram, hdr + 0x2Au)) - 1));
                tex1 |= (mxl << 2);
            }
            if (readU64(rdram, tex1Addr) != tex1)
            {
                writeU64(rdram, tex1Addr, tex1);
                writeU32(rdram, gsCtx + 0x458u, readU32(rdram, gsCtx + 0x458u) | (0x800u << (slot & 31u)));
            }

            // MIPTBP1_1 (when mipCount >= 2) and MIPTBP2_1 (when mipCount >= 5)
            auto packMiptbp = [&](uint32_t hdr, uint32_t off0, uint32_t off1, uint32_t off2,
                                  uint32_t bw0, uint32_t bw1, uint32_t bw2) -> uint64_t
            {
                if ((readU16(rdram, hdr + 0x26u) & 0x100u) == 0u)
                    return 0ull;
                const uint32_t baseBlock = static_cast<uint32_t>(readU16(rdram, texSlot + 0x20u)) << 5;
                const uint64_t tbp1 = static_cast<uint64_t>((readU16(rdram, hdr + off0) + baseBlock) & 0xFFFFu);
                const uint64_t tbw1 = static_cast<uint64_t>(readU8(rdram, hdr + bw0));
                const uint64_t tbp2 = static_cast<uint64_t>((readU16(rdram, hdr + off1) + baseBlock) & 0xFFFFu);
                const uint64_t tbw2 = static_cast<uint64_t>(readU8(rdram, hdr + bw1));
                const uint64_t tbp3 = static_cast<uint64_t>((readU16(rdram, hdr + off2) + baseBlock) & 0xFFFFu);
                const uint64_t tbw3 = static_cast<uint64_t>(readU8(rdram, hdr + bw2));
                return tbp1 | (tbw1 << 14) | (tbp2 << 20) | (tbw2 << 34) | (tbp3 << 40) | (tbw3 << 54);
            };

            const uint32_t hdrForMip1 = readU32(rdram, texSlot + 0x14u);
            const uint8_t mipCount1 = (hdrForMip1 != 0u) ? readU8(rdram, hdrForMip1 + 0x2Au) : 0u;
            if (mipCount1 >= 2u)
            {
                const uint32_t mip1Addr = gsCtx + slotOff + 0x3B0u;
                const uint64_t mip1 = packMiptbp(hdrForMip1, 0x48u, 0x4Au, 0x4Cu, 0x37u, 0x38u, 0x39u);
                if (readU64(rdram, mip1Addr) != mip1)
                {
                    writeU64(rdram, mip1Addr, mip1);
                    writeU32(rdram, gsCtx + 0x458u, readU32(rdram, gsCtx + 0x458u) | (0x02000000u << (slot & 31u)));
                }

                const uint32_t hdrForMip2 = readU32(rdram, texSlot + 0x14u);
                const uint8_t mipCount2 = (hdrForMip2 != 0u) ? readU8(rdram, hdrForMip2 + 0x2Au) : 0u;
                if (mipCount2 >= 5u)
                {
                    const uint32_t mip2Addr = gsCtx + slotOff + 0x3C0u;
                    const uint64_t mip2 = packMiptbp(hdrForMip2, 0x4Eu, 0x50u, 0x52u, 0x3Au, 0x3Bu, 0x3Cu);
                    if (readU64(rdram, mip2Addr) != mip2)
                    {
                        writeU64(rdram, mip2Addr, mip2);
                        writeU32(rdram, gsCtx + 0x458u, readU32(rdram, gsCtx + 0x458u) | (0x10000000u << (slot & 31u)));
                    }
                }
            }

            // CLAMP_1 at gsCtx + slotOff + 0x3A0
            const uint32_t clampAddr = gsCtx + slotOff + 0x3A0u;
            const uint64_t clampVal = static_cast<uint64_t>(readU8(rdram, texSlot + 0x28u)) |
                                      (static_cast<uint64_t>(readU8(rdram, texSlot + 0x29u)) << 2);
            if (readU64(rdram, clampAddr) != clampVal)
            {
                writeU64(rdram, clampAddr, clampVal);
                writeU32(rdram, gsCtx + 0x458u, readU32(rdram, gsCtx + 0x458u) | (0x00080000u << (slot & 31u)));
            }
        }

        // 0x281830: GS texture/material state register encoder (pure leaf).
        void hook281830(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
        {
            const uint32_t gsCtx = getRegU32(ctx, 4);
            const uint32_t slot = getRegU32(ctx, 5);
            const uint32_t mat = getRegU32(ctx, 6);

            if (diffVerifyEnabled() && g_orig281830)
            {
                globalDiffStats().checks.fetch_add(1u, std::memory_order_relaxed);
                constexpr uint32_t kSnapOff = 0x380u;
                constexpr uint32_t kSnapLen = 0xE8u;
                std::array<uint8_t, kSnapLen> preBuf{};
                std::memcpy(preBuf.data(), rdram + ((gsCtx + kSnapOff) & kRdramMask), kSnapLen);

                R5900Context origCtx = *ctx;
                callGuestFunction(g_orig281830, 0x281830u, rdram, &origCtx, runtime);
                std::array<uint8_t, kSnapLen> guestBuf{};
                std::memcpy(guestBuf.data(), rdram + ((gsCtx + kSnapOff) & kRdramMask), kSnapLen);

                std::memcpy(rdram + ((gsCtx + kSnapOff) & kRdramMask), preBuf.data(), kSnapLen);
                run281830Body(rdram, gsCtx, slot, mat);
                std::array<uint8_t, kSnapLen> decompBuf{};
                std::memcpy(decompBuf.data(), rdram + ((gsCtx + kSnapOff) & kRdramMask), kSnapLen);

                if (guestBuf != decompBuf)
                {
                    for (uint32_t i = 0u; i < kSnapLen; i += 4u)
                    {
                        uint32_t gw = 0u, dw = 0u;
                        std::memcpy(&gw, guestBuf.data() + i, 4u);
                        std::memcpy(&dw, decompBuf.data() + i, 4u);
                        if (gw != dw)
                        {
                            logDiffMismatch("mat_281830", 0x281830u, "gsCtx", gw, dw);
                            break;
                        }
                    }
                }
                finishHookReturn(ctx);
                return;
            }

            run281830Body(rdram, gsCtx, slot, mat);
            finishHookReturn(ctx);
        }

        uint32_t run282168Body(uint8_t *rdram, uint32_t gsCtx, uint32_t buf, uint32_t flagsArg)
        {
            uint32_t p = buf;
            if ((p & 0xFu) == 0u)
            {
                writeU32(rdram, p + 0u, 0u);
                writeU32(rdram, p + 4u, 0u);
                p += 8u;
            }
            const uint32_t unpackCmdAddr = p + 4u;
            writeU32(rdram, p + 0u, 0x01000404u); // VIF1 STCYCL WL=4, CL=4
            p += 8u;
            const uint32_t payloadStart = p;
            uint32_t vuDest = 0u;

            if ((readU16(rdram, gsCtx + 0x45Cu) & 0x10u) != 0u)
            {
                vuDest = 0x30u;
                copyGuestMatrix4x4(rdram, p, gsCtx + 0x2C0u);
                p += 0x40u;
            }
            if (vuDest == 0u)
                vuDest = 0x34u;

            // GIFtag (NLOOP=2, EOP=1, NREG=1, A+D=0xE) + TEX0_1(0x06) + PRIM(0x1B)
            const uint64_t tex0 = readU64(rdram, gsCtx + 0x390u);
            const uint64_t prim = readU64(rdram, gsCtx + 0x380u);
            writeU32(rdram, p + 0x00u, 0x00008002u);
            writeU32(rdram, p + 0x04u, 0x10000000u);
            writeU64(rdram, p + 0x08u, 0x000000000000000Eull);
            writeU64(rdram, p + 0x10u, tex0);
            writeU64(rdram, p + 0x18u, 0x0000000000000006ull);
            writeU64(rdram, p + 0x20u, prim);
            writeU64(rdram, p + 0x28u, 0x000000000000001Bull);
            p += 0x30u;

            // Unpack RGBA8 at gsCtx+0x3B8 -> 4x float32 (vitof0 of zero-extended u8 lanes)
            const uint32_t rgba = readU32(rdram, gsCtx + 0x3B8u);
            writeF32(rdram, p + 0x00u, static_cast<float>(rgba & 0xFFu));
            writeF32(rdram, p + 0x04u, static_cast<float>((rgba >> 8) & 0xFFu));
            writeF32(rdram, p + 0x08u, static_cast<float>((rgba >> 16) & 0xFFu));
            writeF32(rdram, p + 0x0Cu, static_cast<float>((rgba >> 24) & 0xFFu));
            p += 0x10u;

            if ((readU16(rdram, gsCtx + 0x45Cu) & 0x20u) != 0u)
            {
                copyGuestQword(rdram, p + 0x00u, gsCtx + 0x330u);
                writeU32(rdram, p + 0x08u, flagsArg);
                copyGuestQword(rdram, p + 0x10u, gsCtx + 0x300u);
                copyGuestQword(rdram, p + 0x20u, gsCtx + 0x310u);
                copyGuestQword(rdram, p + 0x30u, gsCtx + 0x320u);
                p += 0x40u;
            }
            else
            {
                writeU64(rdram, p + 0x00u, readU64(rdram, gsCtx + 0x330u));
                writeU32(rdram, p + 0x08u, flagsArg);
                p += 0x10u;
            }

            const uint32_t qCount = static_cast<uint32_t>(static_cast<int32_t>(p - payloadStart) >> 4);
            writeU32(rdram, unpackCmdAddr, encodeVif1UnpackHeader(qCount, vuDest));
            writeU32(rdram, gsCtx + 0x458u, readU32(rdram, gsCtx + 0x458u) & 0xFFFFBEFFu);
            writeU16(rdram, gsCtx + 0x45Cu, static_cast<uint16_t>(readU16(rdram, gsCtx + 0x45Cu) & 0xFFCFu));
            return p;
        }

        // 0x282168: VIF1 UNPACK material/lighting packet builder (pure leaf).
        void hook282168(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
        {
            const uint32_t gsCtx = getRegU32(ctx, 4);
            const uint32_t buf = getRegU32(ctx, 5);
            const uint32_t flagsArg = getRegU32(ctx, 6);

            if (diffVerifyEnabled() && g_orig282168)
            {
                globalDiffStats().checks.fetch_add(1u, std::memory_order_relaxed);
                constexpr uint32_t kMaxPacketBytes = 0x100u;
                std::array<uint8_t, kMaxPacketBytes> preOut{};
                std::memcpy(preOut.data(), rdram + (buf & kRdramMask), kMaxPacketBytes);
                const uint32_t pre458 = readU32(rdram, gsCtx + 0x458u);
                const uint16_t pre45C = readU16(rdram, gsCtx + 0x45Cu);

                R5900Context origCtx = *ctx;
                callGuestFunction(g_orig282168, 0x282168u, rdram, &origCtx, runtime);
                const uint32_t guestEnd = getRegU32(&origCtx, 2);
                const uint32_t guestLen = (guestEnd >= buf && (guestEnd - buf) <= kMaxPacketBytes) ? (guestEnd - buf) : 0u;
                std::array<uint8_t, kMaxPacketBytes> guestOut{};
                std::memcpy(guestOut.data(), rdram + (buf & kRdramMask), guestLen);
                const uint32_t guest458 = readU32(rdram, gsCtx + 0x458u);
                const uint16_t guest45C = readU16(rdram, gsCtx + 0x45Cu);

                std::memcpy(rdram + (buf & kRdramMask), preOut.data(), kMaxPacketBytes);
                writeU32(rdram, gsCtx + 0x458u, pre458);
                writeU16(rdram, gsCtx + 0x45Cu, pre45C);

                const uint32_t decompEnd = run282168Body(rdram, gsCtx, buf, flagsArg);
                if (guestEnd != decompEnd)
                {
                    logDiffMismatch("mat_282168", 0x282168u, "endPtr", guestEnd, decompEnd);
                }
                else if (guest458 != readU32(rdram, gsCtx + 0x458u) ||
                         guest45C != readU16(rdram, gsCtx + 0x45Cu))
                {
                    logDiffMismatch("mat_282168", 0x282168u, "dirty", guest458, readU32(rdram, gsCtx + 0x458u));
                }
                else if (guestLen > 0u &&
                         std::memcmp(guestOut.data(), rdram + (buf & kRdramMask), guestLen) != 0)
                {
                    logDiffMismatch("mat_282168", 0x282168u, "packetBytes", guestLen, decompEnd - buf);
                }

                setReturnU32(ctx, decompEnd);
                finishHookReturn(ctx);
                return;
            }

            const uint32_t endPtr = run282168Body(rdram, gsCtx, buf, flagsArg);
            setReturnU32(ctx, endPtr);
            finishHookReturn(ctx);
        }

        // 0x289FF0: Emit 128-byte GS texture/CLUT upload DMA packets into VRAM ring DMA buffer.
        void run289FF0Body(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime,
                           uint32_t vramRing, uint32_t texSlot)
        {
            if (vramRing == 0u || texSlot == 0u)
                return;

            const uint32_t dmaObj = readU32(rdram, vramRing + 0x24u);
            if (dmaObj == 0u)
                return;

            const uint32_t dmaCur = readU32(rdram, dmaObj + 0x14u);
            const uint32_t dmaBase = readU32(rdram, dmaObj + 0x04u);
            const uint32_t dmaCap = readU32(rdram, dmaObj + 0x1Cu);

            uint32_t avail = dmaCap - ((dmaCur - dmaBase) + 0x400u);
            if ((avail & 0xF0000000u) != 0u)
                avail = 0u;
            if (avail < 0x400u)
                return;

            const uint32_t texHdr = readU32(rdram, texSlot + 0x14u);
            if (texHdr == 0u)
                return;

            uint32_t dst = dmaCur | 0x20000000u; // uncached alias (masked on RDRAM access)
            const uint32_t frameSp = getRegU32(ctx, 29) - 0x40u;

            auto emitPatchedPacket = [&](uint32_t srcAddr, uint32_t dbp)
            {
                std::memcpy(rdram + (dst & kRdramMask), rdram + (srcAddr & kRdramMask), 128u);
                const uint64_t q2Lo = readU64(rdram, dst + 32u);
                const uint64_t patched = (q2Lo & ~0x0000FFFF00000000ull) |
                                         (static_cast<uint64_t>(dbp) << 32);
                writeU64(rdram, dst + 32u, patched);
                writeU32(rdram, vramRing + 0x18u, dst + 0x70u);
                writeU32(rdram, vramRing + 0x1Cu, dst + 0x60u);
                dst += 0x80u;
            };

            // Optional CLUT upload packet
            const uint16_t clutOff = readU16(rdram, texHdr + 0x44u);
            const uint16_t endOff = readU16(rdram, texHdr + 0x42u);
            if (clutOff != endOff)
            {
                const uint32_t clutSrc = readU32(rdram, texHdr + 0x14u) + clutOff;
                if (clutSrc != 0u)
                {
                    const uint32_t dbp = ((static_cast<uint32_t>(readU16(rdram, texSlot + 0x20u)) +
                                           static_cast<uint32_t>(readU8(rdram, texHdr + 0x2Du))) &
                                          0xFFFFu)
                                         << 5;
                    emitPatchedPacket(clutSrc, dbp);
                }
            }

            // Mip-level upload packets (0 .. mipUploadCount - 1)
            const uint32_t texHdr2 = readU32(rdram, texSlot + 0x14u);
            const uint32_t mipCount = (texHdr2 != 0u) ? static_cast<uint32_t>(readU8(rdram, texHdr2 + 0x2Bu)) : 0u;
            for (uint32_t m = 0u; m < mipCount; ++m)
            {
                const uint32_t hdr = readU32(rdram, texSlot + 0x14u);
                if (hdr == 0u)
                    break;
                const uint32_t src = readU32(rdram, hdr + 0x14u) + (m << 7);
                const uint32_t pageOff = readU8(rdram, hdr + 0x2Fu + m);
                const uint32_t dbp = (static_cast<uint32_t>(readU16(rdram, texSlot + 0x20u)) + pageOff) << 5;
                emitPatchedPacket(src, dbp);
            }

            const uint32_t curDmaObj = readU32(rdram, vramRing + 0x24u);
            const uint32_t startUncached = readU32(rdram, curDmaObj + 0x14u) | 0x20000000u;
            const uint32_t writtenBytes = dst - startUncached;

            const uint32_t commitOk = dmaCommitCheckInline(rdram, curDmaObj, 1u, writtenBytes) ? 1u : 0u;

            if (commitOk == 0u)
            {
                R5900Context sub = *ctx;
                setRegU32(&sub, 29, frameSp);
                setRegU32(&sub, 4, 0x003238D8u);
                callGuestAddress(0x2A4AE0u, rdram, &sub, runtime);
                writeU32(rdram, readU32(rdram, vramRing + 0x24u) + 0x2Cu, 0u);
                return;
            }

            const uint32_t newCur = readU32(rdram, curDmaObj + 0x14u) + writtenBytes;
            const uint32_t base = readU32(rdram, curDmaObj + 0x04u);
            const uint32_t cap = readU32(rdram, curDmaObj + 0x1Cu);
            writeU32(rdram, curDmaObj + 0x14u, newCur);
            if (cap < (newCur - base))
            {
                R5900Context sub = *ctx;
                setRegU32(&sub, 29, frameSp);
                setRegU32(&sub, 4, 0x00323940u);
                callGuestAddress(0x2A4AE0u, rdram, &sub, runtime);

                R5900Context sub2 = *ctx;
                setRegU32(&sub2, 29, frameSp);
                setRegU32(&sub2, 4, 0x00323960u);
                setRegU32(&sub2, 5, readU32(rdram, curDmaObj + 0x14u) - readU32(rdram, curDmaObj + 0x04u));
                setRegU32(&sub2, 6, readU32(rdram, curDmaObj + 0x1Cu));
                callGuestAddress(0x2987C8u, rdram, &sub2, runtime);
            }
            writeU32(rdram, readU32(rdram, vramRing + 0x24u) + 0x2Cu, 0u);
        }

        // 0x289E88: GS VRAM ring texture uploader & epoch manager.
        void hook289E88(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
        {
            if (shouldFallbackToGuestOnCrossThreadNest(runtime) && g_orig289E88)
            {
                g_orig289E88(rdram, ctx, runtime);
                return;
            }

            const uint32_t vramRing = getRegU32(ctx, 4);
            const uint32_t mat = getRegU32(ctx, 5);
            if (vramRing == 0u || mat == 0u)
            {
                setReturnU32(ctx, 0u);
                finishHookReturn(ctx);
                return;
            }

            const uint32_t frameSp = getRegU32(ctx, 29) - 0x30u;
            uint32_t flushed = 0u;
            uint32_t neededPages = 0u;

            const bool residencyOn = vramResidencyBypassEnabled();
            VramResidencyTracker &resTracker = vramResidency();
            const uint16_t curEpoch = readU16(rdram, vramRing + 0x20u);

            for (uint32_t s = 0u; s < 2u; ++s)
            {
                const uint32_t tex = readU32(rdram, mat + 0x40u + (s << 2));
                if (tex == 0u)
                    continue;
                if (readU16(rdram, tex + 0x22u) == curEpoch)
                    continue;
                const uint32_t hdr = readU32(rdram, tex + 0x14u);
                if (hdr == 0u)
                    continue;
                if ((readU16(rdram, hdr + 0x26u) & 0x100u) != 0u)
                {
                    const uint32_t texPages = static_cast<uint32_t>(readU8(rdram, hdr + 0x2Cu));
                    const uint16_t prevPageBase = readU16(rdram, tex + 0x20u);
                    if (residencyOn && resTracker.isResident(vramRing, prevPageBase, texPages, tex, hdr))
                    {
                        writeU16(rdram, tex + 0x22u, curEpoch);
                        continue;
                    }
                    neededPages += texPages;
                }
            }

            const uint32_t ringIdx = readU32(rdram, vramRing + 0x14u);
            const uint32_t ringBase = readU32(rdram, vramRing + 0x04u + (ringIdx << 2));
            const uint32_t ringSize = readU32(rdram, vramRing + 0x10u);
            const uint32_t ringCursor = readU32(rdram, vramRing + 0x0Cu);
            if ((ringBase + ringSize - ringCursor) < neededPages)
            {
                vramRingFlushInline(rdram, vramRing);
                flushed = 1u;
            }

            const uint16_t postEpoch = readU16(rdram, vramRing + 0x20u);
            for (uint32_t s = 0u; s < 2u; ++s)
            {
                const uint32_t tex = readU32(rdram, mat + 0x40u + (s << 2));
                if (tex == 0u)
                    continue;
                if (readU16(rdram, tex + 0x22u) == postEpoch)
                    continue;
                const uint32_t hdr = readU32(rdram, tex + 0x14u);
                if (hdr == 0u)
                    continue;
                if ((readU16(rdram, hdr + 0x26u) & 0x100u) != 0u)
                {
                    const uint16_t newPageBase = readU16(rdram, vramRing + 0x0Cu);
                    writeU16(rdram, tex + 0x22u, postEpoch);
                    writeU16(rdram, tex + 0x20u, newPageBase);
                    R5900Context sub = *ctx;
                    setRegU32(&sub, 29, frameSp);
                    run289FF0Body(rdram, &sub, runtime, vramRing, tex);

                    const uint32_t hdrAfter = readU32(rdram, tex + 0x14u);
                    const uint32_t pages = (hdrAfter != 0u && (readU16(rdram, hdrAfter + 0x26u) & 0x100u) != 0u)
                                               ? static_cast<uint32_t>(readU8(rdram, hdrAfter + 0x2Cu))
                                               : 0u;
                    if (residencyOn && pages > 0u)
                    {
                        resTracker.markResident(vramRing, newPageBase, pages, tex, hdrAfter);
                    }
                    writeU32(rdram, vramRing + 0x0Cu, readU32(rdram, vramRing + 0x0Cu) + pages);
                }
            }

            setReturnU32(ctx, flushed);
            finishHookReturn(ctx);
        }

        void hook289FF0(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
        {
            if (shouldFallbackToGuestOnCrossThreadNest(runtime) && g_orig289FF0)
            {
                g_orig289FF0(rdram, ctx, runtime);
                return;
            }

            run289FF0Body(rdram, ctx, runtime, getRegU32(ctx, 4), getRegU32(ctx, 5));
            finishHookReturn(ctx);
        }

        template <typename KeyT, bool Descending>
        void sortBucketImpl(uint32_t *items, const KeyT *keys, uint32_t count)
        {
            if (!items || !keys || count < 2u)
                return;

            auto makeSortKey = [](KeyT k) noexcept -> uint32_t
            {
                if constexpr (std::is_floating_point_v<KeyT>)
                {
                    if (std::isnan(k))
                        return Descending ? 0u : 0xFFFFFFFFu;
                    uint32_t bits = 0u;
                    std::memcpy(&bits, &k, sizeof(bits));
                    const uint32_t mask = (bits & 0x80000000u) ? 0xFFFFFFFFu : 0x80000000u;
                    uint32_t ordered = bits ^ mask;
                    return Descending ? ~ordered : ordered;
                }
                else
                {
                    const uint32_t u = static_cast<uint32_t>(k);
                    return Descending ? ~u : u;
                }
            };

            struct SortEntry
            {
                uint32_t item;
                uint32_t sortKey;
            };
            thread_local std::vector<SortEntry> entries;
            thread_local std::vector<SortEntry> scratch;
            entries.resize(count);
            for (uint32_t i = 0u; i < count; ++i)
                entries[i] = SortEntry{items[i], makeSortKey(keys[i])};

            if (count <= 24u)
            {
                for (uint32_t i = 1u; i < count; ++i)
                {
                    const SortEntry cur = entries[i];
                    uint32_t j = i;
                    while (j > 0u && entries[j - 1u].sortKey > cur.sortKey)
                    {
                        entries[j] = entries[j - 1u];
                        --j;
                    }
                    entries[j] = cur;
                }
            }
            else
            {
                scratch.resize(count);
                SortEntry *src = entries.data();
                SortEntry *dst = scratch.data();
                for (uint32_t shift = 0u; shift < 32u; shift += 8u)
                {
                    uint32_t counts[256]{};
                    for (uint32_t i = 0u; i < count; ++i)
                        ++counts[(src[i].sortKey >> shift) & 0xFFu];
                    uint32_t offsets[256];
                    uint32_t sum = 0u;
                    for (uint32_t b = 0u; b < 256u; ++b)
                    {
                        offsets[b] = sum;
                        sum += counts[b];
                    }
                    for (uint32_t i = 0u; i < count; ++i)
                    {
                        const uint32_t bucket = (src[i].sortKey >> shift) & 0xFFu;
                        dst[offsets[bucket]++] = src[i];
                    }
                    std::swap(src, dst);
                }
            }

            for (uint32_t i = 0u; i < count; ++i)
                items[i] = entries[i].item;
        }
    } // namespace

    bool isEnabled()
    {
        static const bool enabled = moduleToggleEnabled("MSAE_DECOMP_BUCKETS", gfxEnhanceEnabled());
        return enabled;
    }

    void sortBucketMaterialDesc(uint32_t *items, const uint32_t *keys, uint32_t count)
    {
        sortBucketImpl<uint32_t, true>(items, keys, count);
    }

    void sortBucketCamDistDesc(uint32_t *items, const float *camDists, uint32_t count)
    {
        sortBucketImpl<float, true>(items, camDists, count);
    }

    void sortBucketCamDistAsc(uint32_t *items, const float *camDists, uint32_t count)
    {
        sortBucketImpl<float, false>(items, camDists, count);
    }

    uint64_t encodeGsTex0(uint16_t basePage,
                          uint16_t tbpOffset,
                          uint8_t tbw,
                          uint8_t psm,
                          uint8_t tw,
                          uint8_t th,
                          uint8_t tcc,
                          uint8_t tfx,
                          bool hasClut,
                          uint8_t clutPageOff,
                          uint8_t clutBlockOff)
    {
        const uint64_t tbp0 = static_cast<uint64_t>((tbpOffset + (static_cast<uint32_t>(basePage) << 5)) & 0xFFFFu);
        uint64_t val = tbp0 |
                       (static_cast<uint64_t>(tbw) << 14) |
                       (static_cast<uint64_t>(psm) << 20) |
                       (static_cast<uint64_t>(tw) << 26) |
                       (static_cast<uint64_t>(th) << 30) |
                       (static_cast<uint64_t>(tcc) << 34) |
                       (static_cast<uint64_t>(tfx) << 35);

        if (hasClut)
        {
            const uint64_t cbp = static_cast<uint64_t>(
                (clutBlockOff + ((static_cast<uint32_t>(basePage) + clutPageOff) << 5)) & 0xFFFFu);
            val |= (cbp << 37);
        }

        // PSMT8 (0x13) and PSMT4 (0x14) set CLD = 1 (bit 61 = 0x8000 << 46).
        if (static_cast<uint32_t>(psm - 0x13u) < 2u)
        {
            val |= (0x8000ull << 46);
        }

        return val;
    }

    uint64_t applyGsTex0Override(uint64_t tex0, uint64_t gsState458)
    {
        // Matches 0x2819E4..0x281A1C:
        //   lui v0, 0x9fff (sign-extended to 0xFFFFFFFF9FFF0000); ori 0xffff; dsll 6; ori 0x3f
        //   -> 0xFFFFFFE7FFFFFFFF (clears only TFX bits [36:35], preserving CBP/CPSM/CSM/CSA/CLD).
        constexpr uint64_t kOverrideMask = 0x8100ull << 42;
        if ((gsState458 & kOverrideMask) == kOverrideMask)
        {
            constexpr uint64_t kClearMask = 0xFFFFFFE7FFFFFFFFull;
            constexpr uint64_t kSetBits = 0xC000ull << 21; // bits [36:35] = 3
            return (tex0 & kClearMask) | kSetBits;
        }
        return tex0;
    }

    uint32_t encodeVif1UnpackHeader(uint32_t qwordCount, uint32_t vuDestAddr)
    {
        return 0x6C000000u | ((qwordCount & 0xFFu) << 16) | (vuDestAddr & 0x3FFu);
    }

    void installHooks(PS2Runtime &runtime)
    {
        if (!isEnabled())
            return;

        const bool fullBuckets = moduleToggleEnabled("MSAE_DECOMP_BUCKETS", false);
        const bool sortEnabled = subToggleEnabled("MSAE_DECOMP_BUCKETS_SORT", true);
        const bool dispatchEnabled = subToggleEnabled("MSAE_DECOMP_BUCKETS_DISPATCH", fullBuckets);
        const bool matEnabled = subToggleEnabled("MSAE_DECOMP_BUCKETS_MAT", fullBuckets);
        const bool vramEnabled = subToggleEnabled("MSAE_DECOMP_BUCKETS_VRAM", fullBuckets);

        if (sortEnabled)
        {
            g_orig23E6E0 = runtime.hasFunction(0x23E6E0u) ? runtime.lookupFunction(0x23E6E0u) : nullptr;
            g_orig23E710 = runtime.hasFunction(0x23E710u) ? runtime.lookupFunction(0x23E710u) : nullptr;
            g_orig23E870 = runtime.hasFunction(0x23E870u) ? runtime.lookupFunction(0x23E870u) : nullptr;

            if (g_orig23E6E0)
                runtime.replaceFunction(0x23E6E0u, hook23E6E0);
            if (g_orig23E710)
                runtime.replaceFunction(0x23E710u, hook23E710);
            if (g_orig23E870)
                runtime.replaceFunction(0x23E870u, hook23E870);
        }

        if (dispatchEnabled)
        {
            g_orig23E988 = runtime.hasFunction(0x23E988u) ? runtime.lookupFunction(0x23E988u) : nullptr;
            if (g_orig23E988)
                runtime.replaceFunction(0x23E988u, hook23E988);
        }

        if (matEnabled)
        {
            g_orig281830 = runtime.hasFunction(0x281830u) ? runtime.lookupFunction(0x281830u) : nullptr;
            g_orig282168 = runtime.hasFunction(0x282168u) ? runtime.lookupFunction(0x282168u) : nullptr;
            if (g_orig281830)
                runtime.replaceFunction(0x281830u, hook281830);
            if (g_orig282168)
                runtime.replaceFunction(0x282168u, hook282168);
        }

        if (vramEnabled)
        {
            g_orig289E88 = runtime.hasFunction(0x289E88u) ? runtime.lookupFunction(0x289E88u) : nullptr;
            g_orig289FF0 = runtime.hasFunction(0x289FF0u) ? runtime.lookupFunction(0x289FF0u) : nullptr;
            if (g_orig289E88)
                runtime.replaceFunction(0x289E88u, hook289E88);
            if (g_orig289FF0)
                runtime.replaceFunction(0x289FF0u, hook289FF0);
        }
    }
} // namespace msae::decomp::buckets
