#include "runtime/gs/gs_cpu_backend.h"
#include "runtime/gs/ps2_gs_common.h"
#include "runtime/gs/ps2_gs_psmct16.h"
#include "runtime/gs/ps2_gs_psmct32.h"
#include "runtime/gs/ps2_gs_psmt4.h"
#include "runtime/gs/ps2_gs_psmt8.h"
#include "runtime/gs/ps2_gs_memory.h"
#include "ps2_log.h"
#include <atomic>
#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <iostream>
#include <stdexcept>
#include <type_traits>
#if defined(_M_X64) || defined(__x86_64__) || defined(_M_IX86) || defined(__i386__)
#include <emmintrin.h>
#endif

namespace msae_perf
{
    bool enabled();
    void recordGsDraw(double ms, uint32_t primType, uint32_t pixels);
    void recordGsDrawBatch(double ms, uint32_t prims, uint32_t tris, uint32_t sprites, uint32_t pixels, bool parallel, uint8_t reason);
    void recordGsUpload(double ms);
    void recordGsPresent(double ms);
}

using namespace GSInternal;

namespace
{
    thread_local uint32_t t_batchPixels = 0u;
    thread_local uint8_t t_backendThreadTag = 0u;
    thread_local uint32_t t_packetLockDepth = 0u;
    thread_local const GSDrawState *t_lastFastStatePtr = nullptr;
    thread_local uint32_t t_lastFastStateIdx = 0u;
    thread_local int32_t t_lastFastClutIdx = -1;
    std::atomic<uint64_t> s_workerWakeSeq{0u};
    std::atomic<uint64_t> s_triFastPx{0u};
    std::atomic<uint64_t> s_triGenPx{0u};
    std::atomic<uint64_t> s_sprFastPx{0u};
    std::atomic<uint64_t> s_sprGenPx{0u};
    constexpr uint32_t kActiveRasterThreads = 12u;
    std::array<std::vector<uint32_t>, 32> s_stripBins{};
    std::array<uint32_t, 32> s_activeStrips{};
    uint32_t s_activeStripCount = 0u;

    inline uint32_t clampU8Pos(uint32_t v)
    {
        return (v > 255u) ? 255u : v;
    }

    inline int fastFloorInt(float x)
    {
        int i = static_cast<int>(x);
        return (x < static_cast<float>(i)) ? (i - 1) : i;
    }

    inline int fastCeilInt(float x)
    {
        int i = static_cast<int>(x);
        return (x > static_cast<float>(i)) ? (i + 1) : i;
    }

    struct CompactPrim
    {
        GSVertex v[3];
        uint32_t stateIdx = 0u;
        int16_t minY = 0;
        int16_t maxY = -1;
        int16_t clutIndex = -1;
        uint8_t vertexCount = 0u;
    };
    std::vector<CompactPrim> s_compactPrims;
    std::vector<GSDrawState> s_batchStates;
    uint32_t s_batchTriCount = 0u;
    uint32_t s_batchSprCount = 0u;
    std::atomic<uint64_t> s_vramWriteGen{1u};

    struct PresentCache
    {
        bool valid = false;
        uint64_t vramGen = 0u;
        uint64_t pmode = 0u;
        uint64_t smode2 = 0u;
        uint64_t dispfb1 = 0u;
        uint64_t display1 = 0u;
        uint64_t dispfb2 = 0u;
        uint64_t display2 = 0u;
        uint64_t bgcolor = 0u;
        uint64_t fieldBit = 0u;
        bool hasPreferredSource = false;
        uint32_t preferredDestFbp = 0u;
        uint32_t preferredSourceFbp = 0u;
        uint32_t preferredSourceFbw = 0u;
        uint8_t preferredSourcePsm = 0u;
        uint32_t ctx0Fbp = 0u;
        uint32_t ctx1Fbp = 0u;
        PresentationFrame frame{};
    };
    std::mutex s_presentCacheMutex;
    PresentCache s_presentCache{};

    inline bool drawStateEquals(const GSDrawState &a, const GSDrawState &b)
    {
        const auto &ac = a.context;
        const auto &bc = b.context;
        return ac.frame.fbp == bc.frame.fbp &&
               ac.frame.fbw == bc.frame.fbw &&
               ac.frame.psm == bc.frame.psm &&
               ac.frame.fbmsk == bc.frame.fbmsk &&
               ac.scissor.x0 == bc.scissor.x0 &&
               ac.scissor.x1 == bc.scissor.x1 &&
               ac.scissor.y0 == bc.scissor.y0 &&
               ac.scissor.y1 == bc.scissor.y1 &&
               ac.xyoffset.ofx == bc.xyoffset.ofx &&
               ac.xyoffset.ofy == bc.xyoffset.ofy &&
               ac.zbuf.zbp == bc.zbuf.zbp &&
               ac.zbuf.psm == bc.zbuf.psm &&
               ac.zbuf.zmask == bc.zbuf.zmask &&
               ac.tex0.tbp0 == bc.tex0.tbp0 &&
               ac.tex0.tbw == bc.tex0.tbw &&
               ac.tex0.psm == bc.tex0.psm &&
               ac.tex0.tw == bc.tex0.tw &&
               ac.tex0.th == bc.tex0.th &&
               ac.tex0.tcc == bc.tex0.tcc &&
               ac.tex0.tfx == bc.tex0.tfx &&
               ac.tex0.cbp == bc.tex0.cbp &&
               ac.tex0.cpsm == bc.tex0.cpsm &&
               ac.tex0.csm == bc.tex0.csm &&
               ac.tex0.csa == bc.tex0.csa &&
               ac.tex1 == bc.tex1 &&
               ac.clamp == bc.clamp &&
               ac.alpha == bc.alpha &&
               ac.test == bc.test &&
               ac.fba == bc.fba &&
               a.prim.type == b.prim.type &&
               a.prim.iip == b.prim.iip &&
               a.prim.tme == b.prim.tme &&
               a.prim.fge == b.prim.fge &&
               a.prim.abe == b.prim.abe &&
               a.prim.fst == b.prim.fst &&
               a.prim.ctxt == b.prim.ctxt &&
               a.prim.fix == b.prim.fix &&
               a.texa.ta0 == b.texa.ta0 &&
               a.texa.aem == b.texa.aem &&
               a.texa.ta1 == b.texa.ta1 &&
               a.texclut.cbw == b.texclut.cbw &&
               a.texclut.cou == b.texclut.cou &&
               a.texclut.cov == b.texclut.cov &&
               a.pabe == b.pabe &&
               a.scanmsk == b.scanmsk &&
               a.dimx == b.dimx &&
               a.dthe == b.dthe &&
               a.colclamp == b.colclamp &&
               a.fogR == b.fogR &&
               a.fogG == b.fogG &&
               a.fogB == b.fogB &&
               a.textureWidth == b.textureWidth &&
               a.textureHeight == b.textureHeight &&
               a.linearFilter == b.linearFilter;
    }

    struct SubmitStateCache
    {
        bool valid = false;
        uint32_t fbp = 0u;
        uint32_t zbp = 0u;
        bool zWrite = false;
        bool tme = false;
        uint32_t tbp0 = 0u;
        uint32_t cbp = 0u;
        uint8_t psm = 0u;
        uint8_t cpsm = 0u;
        uint8_t csa = 0u;
        uint8_t csm = 0u;
        uint32_t texW = 0u;
        uint32_t texH = 0u;
        uint32_t texaPacked = 0u;
        uint32_t texclutPacked = 0u;
        int32_t clutIndex = -1;
    } s_submitCache{};

    inline uintptr_t backendThreadTag()
    {
        return reinterpret_cast<uintptr_t>(&t_backendThreadTag);
    }

    struct OptionalBackendLock
    {
        std::unique_lock<std::mutex> lock;
        OptionalBackendLock(std::mutex &m, const std::atomic<uintptr_t> &ownerTag)
            : lock(m, std::defer_lock)
        {
            if (ownerTag.load(std::memory_order_relaxed) != backendThreadTag())
                lock.lock();
        }
    };

    constexpr uint32_t kVramMask32 = static_cast<uint32_t>(GSMem::MEMORY_SIZE - 4u);
    constexpr uint32_t kVramMask8 = static_cast<uint32_t>(GSMem::MEMORY_SIZE - 1u);

    static constexpr uint8_t kBlockTableZ32[4][8] = {
        {24, 25, 28, 29, 8, 9, 12, 13},
        {26, 27, 30, 31, 10, 11, 14, 15},
        {16, 17, 20, 21, 0, 1, 4, 5},
        {18, 19, 22, 23, 2, 3, 6, 7},
    };

    inline uint32_t addrPSMCT32Fast(uint32_t block, uint32_t bw, uint32_t x, uint32_t y)
    {
        const uint32_t page = (block >> 5u) + (y >> 5u) * bw + (x >> 6u);
        const uint32_t blockId = (block & 0x1Fu) + GSPSMCT32::blockTable32[(y >> 3u) & 3u][(x >> 3u) & 7u];
        const uint32_t pageOffset = (blockId >> 5u) << 13u;
        const uint32_t localBlock = blockId & 0x1Fu;
        return ((page << 13u) + pageOffset + localBlock * 256u +
                static_cast<uint32_t>(GSPSMCT32::columnTable32[y & 0x7u][x & 0x7u]) * 4u) &
               kVramMask32;
    }

    inline uint32_t addrPSMZ32Fast(uint32_t block, uint32_t bw, uint32_t x, uint32_t y)
    {
        const uint32_t page = (block >> 5u) + (y >> 5u) * bw + (x >> 6u);
        const uint32_t blockId = (block & 0x1Fu) + kBlockTableZ32[(y >> 3u) & 3u][(x >> 3u) & 7u];
        const uint32_t pageOffset = (blockId >> 5u) << 13u;
        const uint32_t localBlock = blockId & 0x1Fu;
        return ((page << 13u) + pageOffset + localBlock * 256u +
                static_cast<uint32_t>(GSPSMCT32::columnTable32[y & 0x7u][x & 0x7u]) * 4u) &
               kVramMask32;
    }

    inline uint32_t addrPSMT8Fast(uint32_t block, uint32_t bw, uint32_t x, uint32_t y)
    {
        const uint32_t pagesPerRow = bw >> 1u;
        const uint32_t page = (block >> 5u) + (y >> 6u) * pagesPerRow + (x >> 7u);
        const uint32_t blockId = (block & 0x1Fu) + GSPSMT8::blockTable8[(y >> 4u) & 3u][(x >> 4u) & 7u];
        const uint32_t pageOffset = (blockId >> 5u) << 13u;
        const uint32_t localBlock = blockId & 0x1Fu;
        return ((page << 13u) + pageOffset + localBlock * 256u +
                static_cast<uint32_t>(GSPSMT8::columnTable8[y & 0x0Fu][x & 0x0Fu])) &
               kVramMask8;
    }

    inline uint32_t addrPSMT4NibbleFast(uint32_t block, uint32_t bw, uint32_t x, uint32_t y)
    {
        const uint32_t pagesPerRow = bw >> 1u;
        const uint32_t page = (block >> 5u) + (y >> 7u) * pagesPerRow + (x >> 7u);
        const uint32_t blockId = (block & 0x1Fu) + GSPSMT4::blockTable4[(y >> 4u) & 7u][(x >> 5u) & 3u];
        const uint32_t pageOffset = (blockId >> 5u) << 14u;
        const uint32_t localBlock = blockId & 0x1Fu;
        return (page << 14u) + pageOffset + localBlock * 512u +
               static_cast<uint32_t>(GSPSMT4::columnTable4[y & 0x0Fu][x & 0x1Fu]);
    }

    struct RowAddr32
    {
        uint32_t pageRow;
        uint32_t blockOff;
        const uint8_t *blockRow;
        const uint8_t *colRow;

        static inline RowAddr32 makeCT32(uint32_t block, uint32_t bw, uint32_t y)
        {
            return {
                (block >> 5u) + (y >> 5u) * bw,
                block & 0x1Fu,
                GSPSMCT32::blockTable32[(y >> 3u) & 3u],
                GSPSMCT32::columnTable32[y & 7u]};
        }

        static inline RowAddr32 makeZ32(uint32_t block, uint32_t bw, uint32_t y)
        {
            return {
                (block >> 5u) + (y >> 5u) * bw,
                block & 0x1Fu,
                kBlockTableZ32[(y >> 3u) & 3u],
                GSPSMCT32::columnTable32[y & 7u]};
        }

        inline uint32_t addrAtX(uint32_t x) const
        {
            const uint32_t page = pageRow + (x >> 6u);
            const uint32_t blockId = blockOff + blockRow[(x >> 3u) & 7u];
            return (((page << 13u) + ((blockId >> 5u) << 13u) + (blockId & 0x1Fu) * 256u +
                     static_cast<uint32_t>(colRow[x & 7u]) * 4u) &
                    kVramMask32);
        }
    };

    struct RowAddrT8
    {
        uint32_t pageRow;
        uint32_t blockOff;
        const uint8_t *blockRow;
        const uint8_t *colRow;

        static inline RowAddrT8 make(uint32_t block, uint32_t bw, uint32_t y)
        {
            const uint32_t pagesPerRow = bw >> 1u;
            return {
                (block >> 5u) + (y >> 6u) * pagesPerRow,
                block & 0x1Fu,
                GSPSMT8::blockTable8[(y >> 4u) & 3u],
                GSPSMT8::columnTable8[y & 0x0Fu]};
        }

        inline uint32_t addrAtX(uint32_t x) const
        {
            const uint32_t page = pageRow + (x >> 7u);
            const uint32_t blockId = blockOff + blockRow[(x >> 4u) & 7u];
            return (((page << 13u) + ((blockId >> 5u) << 13u) + (blockId & 0x1Fu) * 256u +
                     static_cast<uint32_t>(colRow[x & 0x0Fu])) &
                    kVramMask8);
        }

        inline void addrPairAtX(uint32_t x0, uint32_t x1, uint32_t &a0, uint32_t &a1) const
        {
            const uint32_t page0 = pageRow + (x0 >> 7u);
            const uint32_t blockId0 = blockOff + blockRow[(x0 >> 4u) & 7u];
            const uint32_t base0 = (page0 << 13u) + ((blockId0 >> 5u) << 13u) + (blockId0 & 0x1Fu) * 256u;
            a0 = (base0 + static_cast<uint32_t>(colRow[x0 & 0x0Fu])) & kVramMask8;
            if (((x0 ^ x1) & ~0x0Fu) == 0u)
                a1 = (base0 + static_cast<uint32_t>(colRow[x1 & 0x0Fu])) & kVramMask8;
            else
                a1 = addrAtX(x1);
        }
    };

    struct RowAddrT4
    {
        uint32_t pageRow;
        uint32_t blockOff;
        const uint8_t *blockRow;
        const uint16_t *colRow;

        static inline RowAddrT4 make(uint32_t block, uint32_t bw, uint32_t y)
        {
            const uint32_t pagesPerRow = bw >> 1u;
            return {
                (block >> 5u) + (y >> 7u) * pagesPerRow,
                block & 0x1Fu,
                GSPSMT4::blockTable4[(y >> 4u) & 7u],
                GSPSMT4::columnTable4[y & 0x0Fu]};
        }

        inline uint32_t nibbleAtX(uint32_t x) const
        {
            const uint32_t page = pageRow + (x >> 7u);
            const uint32_t blockId = blockOff + blockRow[(x >> 5u) & 3u];
            return (page << 14u) + ((blockId >> 5u) << 14u) + (blockId & 0x1Fu) * 512u +
                   static_cast<uint32_t>(colRow[x & 0x1Fu]);
        }

        inline void nibblePairAtX(uint32_t x0, uint32_t x1, uint32_t &n0, uint32_t &n1) const
        {
            const uint32_t page0 = pageRow + (x0 >> 7u);
            const uint32_t blockId0 = blockOff + blockRow[(x0 >> 5u) & 3u];
            const uint32_t base0 = (page0 << 14u) + ((blockId0 >> 5u) << 14u) + (blockId0 & 0x1Fu) * 512u;
            n0 = base0 + static_cast<uint32_t>(colRow[x0 & 0x1Fu]);
            if (((x0 ^ x1) & ~0x1Fu) == 0u)
                n1 = base0 + static_cast<uint32_t>(colRow[x1 & 0x1Fu]);
            else
                n1 = nibbleAtX(x1);
        }
    };

    inline uint16_t read16At(const uint8_t *vram, uint32_t byteAddr)
    {
        uint16_t v;
        std::memcpy(&v, vram + byteAddr, 2u);
        return v;
    }

    inline void write16At(uint8_t *vram, uint32_t byteAddr, uint16_t v)
    {
        std::memcpy(vram + byteAddr, &v, 2u);
    }

    struct RowAddr16
    {
        uint32_t pageRow;
        uint32_t blockOff;
        uint32_t colOff;
        const uint8_t *blockRow;
        const uint8_t *colRow;

        static inline RowAddr16 makeZ16(uint32_t block, uint32_t bw, uint32_t y, bool isS)
        {
            return {
                (block >> 5u) + (y >> 6u) * bw,
                block & 0x1Fu,
                ((y >> 1u) & 3u) * 64u,
                isS ? GSPSMCT16::blockTableZ16S[(y >> 3u) & 7u] : GSPSMCT16::blockTableZ16[(y >> 3u) & 7u],
                GSPSMCT16::columnTable16[y & 1u]};
        }

        static inline RowAddr16 makeCT16(uint32_t block, uint32_t bw, uint32_t y)
        {
            return {
                (block >> 5u) + (y >> 6u) * bw,
                block & 0x1Fu,
                ((y >> 1u) & 3u) * 64u,
                GSPSMCT16::blockTable16[(y >> 3u) & 7u],
                GSPSMCT16::columnTable16[y & 1u]};
        }

        inline uint32_t addrAtX(uint32_t x) const
        {
            const uint32_t page = pageRow + (x >> 6u);
            const uint32_t blockId = blockOff + blockRow[(x >> 4u) & 3u];
            return (((page << 13u) + ((blockId >> 5u) << 13u) + (blockId & 0x1Fu) * 256u +
                     colOff + static_cast<uint32_t>(colRow[x & 0x0Fu]) * 2u) &
                    static_cast<uint32_t>(GSMem::MEMORY_SIZE - 2u));
        }
    };

    inline uint32_t read32At(const uint8_t *vram, uint32_t byteAddr)
    {
        uint32_t v;
        std::memcpy(&v, vram + byteAddr, 4u);
        return v;
    }

    inline void write32At(uint8_t *vram, uint32_t byteAddr, uint32_t v)
    {
        std::memcpy(vram + byteAddr, &v, 4u);
    }

    inline int fastFloor256(float x, uint32_t &fracOut)
    {
        const float scaled = x * 256.0f;
        int i = static_cast<int>(scaled);
        if (static_cast<float>(i) > scaled)
            --i;
        fracOut = static_cast<uint32_t>(i & 255);
        return i >> 8;
    }

    inline uint32_t swarBilinear(uint32_t c00, uint32_t c10, uint32_t c01, uint32_t c11, uint32_t fx, uint32_t fy)
    {
#if defined(_M_X64) || defined(__x86_64__) || defined(_M_IX86) || defined(__i386__)
        const __m128i zero = _mm_setzero_si128();
        const __m128i p00_01 = _mm_unpacklo_epi8(_mm_set_epi32(0, 0, static_cast<int>(c01), static_cast<int>(c00)), zero);
        const __m128i p10_11 = _mm_unpacklo_epi8(_mm_set_epi32(0, 0, static_cast<int>(c11), static_cast<int>(c10)), zero);
        const __m128i vfx = _mm_set1_epi16(static_cast<short>(fx));
        const __m128i vwx0 = _mm_set1_epi16(static_cast<short>(256u - fx));
        const __m128i round = _mm_set1_epi16(128);
        const __m128i horiz = _mm_srli_epi16(_mm_add_epi16(_mm_add_epi16(_mm_mullo_epi16(p00_01, vwx0), _mm_mullo_epi16(p10_11, vfx)), round), 8);
        const __m128i bot = _mm_srli_si128(horiz, 8);
        const __m128i vfy = _mm_set1_epi16(static_cast<short>(fy));
        const __m128i vwy0 = _mm_set1_epi16(static_cast<short>(256u - fy));
        const __m128i vert = _mm_srli_epi16(_mm_add_epi16(_mm_add_epi16(_mm_mullo_epi16(horiz, vwy0), _mm_mullo_epi16(bot, vfy)), round), 8);
        return static_cast<uint32_t>(_mm_cvtsi128_si32(_mm_packus_epi16(vert, zero)));
#else
        const uint32_t wx0 = 256u - fx;
        const uint32_t wy0 = 256u - fy;
        const uint32_t rbTop = (((c00 & 0x00FF00FFu) * wx0 + (c10 & 0x00FF00FFu) * fx + 0x00800080u) >> 8u) & 0x00FF00FFu;
        const uint32_t agTop = ((((c00 >> 8u) & 0x00FF00FFu) * wx0 + ((c10 >> 8u) & 0x00FF00FFu) * fx + 0x00800080u) >> 8u) & 0x00FF00FFu;
        const uint32_t rbBot = (((c01 & 0x00FF00FFu) * wx0 + (c11 & 0x00FF00FFu) * fx + 0x00800080u) >> 8u) & 0x00FF00FFu;
        const uint32_t agBot = ((((c01 >> 8u) & 0x00FF00FFu) * wx0 + ((c11 >> 8u) & 0x00FF00FFu) * fx + 0x00800080u) >> 8u) & 0x00FF00FFu;
        const uint32_t rb = ((rbTop * wy0 + rbBot * fy + 0x00800080u) >> 8u) & 0x00FF00FFu;
        const uint32_t ag = ((agTop * wy0 + agBot * fy + 0x00800080u) >> 8u) & 0x00FF00FFu;
        return rb | (ag << 8u);
#endif
    }
    float fabsQ(float q)
    {
        return (std::fabs(q) > 1.0e-8f) ? q : 1.0f;
    }

    u16 Rgba8888ToRgba5551(u32 c)
    {
        uint32_t r = ((c >> 0) & 0xFF) >> 3;
        uint32_t g = ((c >> 8) & 0xFF) >> 3;
        uint32_t b = ((c >> 16) & 0xFF) >> 3;
        uint32_t a = ((c >> 24) & 0xFF) >> 7;

        return (r | (g << 5) | (b << 10) | (a << 15));
    }

    u32 Rgba5551ToRgba8888(u16 c)
    {
        u32 r = ((c >> 0) & 0x1F) << 3;
        u32 g = ((c >> 5) & 0x1F) << 3;
        u32 b = ((c >> 10) & 0x1F) << 3;
        u32 a = ((c >> 15) & 0x01) << 7;

        return (r | (g << 8) | (b << 16) | (a << 24));
    }

    u32 pack32(u8 r, u8 g, u8 b, u8 a)
    {
        return static_cast<u32>(r) | (g << 8) | (b << 16) | (a << 24);
    }

    uint32_t applyTexa(const GSTexaReg &texa, uint8_t psm, uint32_t texel)
    {
        if (psm == GS_PSM_CT32)
            return texel;

        const uint8_t r = static_cast<uint8_t>(texel & 0xFFu);
        const uint8_t g = static_cast<uint8_t>((texel >> 8) & 0xFFu);
        const uint8_t b = static_cast<uint8_t>((texel >> 16) & 0xFFu);
        const bool rgbZero = r == 0u && g == 0u && b == 0u;
        uint8_t a = static_cast<uint8_t>((texel >> 24) & 0xFFu);

        switch (psm)
        {
        case GS_PSM_CT24:
            a = (texa.aem && rgbZero) ? 0u : texa.ta0;
            break;
        case GS_PSM_CT16:
        case GS_PSM_CT16S:
            if ((a & 0x80u) != 0u)
                a = texa.ta1;
            else
                a = (texa.aem && rgbZero) ? 0u : texa.ta0;
            break;
        default:
            break;
        }

        return (texel & 0x00FFFFFFu) | (static_cast<uint32_t>(a) << 24);
    }

    uint32_t addrPSMCT16Family(uint32_t basePtr, uint32_t width, uint8_t psm, uint32_t x, uint32_t y)
    {
        switch (psm)
        {
        case GS_PSM_CT16:
            return GSPSMCT16::addrPSMCT16(basePtr, width, x, y);
        case GS_PSM_CT16S:
            return GSPSMCT16::addrPSMCT16S(basePtr, width, x, y);
        case GS_PSM_Z16:
            return GSPSMCT16::addrPSMZ16(basePtr, width, x, y);
        case GS_PSM_Z16S:
            return GSPSMCT16::addrPSMZ16S(basePtr, width, x, y);
        default:
            return 0u;
        }
    }

    std::atomic<uint32_t> s_debugPrimitiveCount{0};
    std::atomic<uint32_t> s_debugPixelCount{0};
    std::atomic<uint32_t> s_debugContext1PrimitiveCount{0};
    std::atomic<uint32_t> s_debugFbp150PixelCount{0};

    int wrapTextureCoordinate(int coordinate,
                              int textureSize,
                              uint8_t mode,
                              uint16_t regionMin,
                              uint16_t regionMax)
    {
        switch (mode & 0x3u)
        {
        case 0: // REPEAT
            return static_cast<int>(static_cast<uint32_t>(coordinate) & static_cast<uint32_t>(textureSize - 1));
        case 1: // CLAMP
            return clampInt(coordinate, 0, textureSize - 1);
        case 2: // REGION_CLAMP
            return std::min(std::max(coordinate, static_cast<int>(regionMin)), static_cast<int>(regionMax));
        case 3: // REGION_REPEAT
            return static_cast<int>((static_cast<uint32_t>(coordinate) & static_cast<uint32_t>(regionMin)) | static_cast<uint32_t>(regionMax));
        default:
            return coordinate;
        }
    }

    bool passesAlphaTest(uint64_t testReg, uint8_t alpha)
    {
        if ((testReg & 0x1u) == 0u)
            return true;

        const uint8_t atst = static_cast<uint8_t>((testReg >> 1) & 0x7u);
        const uint8_t aref = static_cast<uint8_t>((testReg >> 4) & 0xFFu);

        switch (atst)
        {
        case 0:
            return false;
        case 1:
            return true;
        case 2:
            return alpha < aref;
        case 3:
            return alpha <= aref;
        case 4:
            return alpha == aref;
        case 5:
            return alpha >= aref;
        case 6:
            return alpha > aref;
        case 7:
            return alpha != aref;
        default:
            return true;
        }
    }

    struct PixelWriteMask
    {
        bool writeRgb = true;
        bool writeAlpha = true;
        bool writeDepth = true;

        bool writesFramebuffer() const
        {
            return writeRgb || writeAlpha;
        }

        bool writesAnything() const
        {
            return writesFramebuffer() || writeDepth;
        }
    };

    PixelWriteMask classifyAlphaTest(uint64_t testReg, uint8_t alpha, uint8_t framePsm)
    {
        const bool pass = passesAlphaTest(testReg, alpha);
        if (pass)
            return {};

        // TEST.AFAIL controls what happens when the alpha comparison fails.
        switch (static_cast<uint8_t>((testReg >> 12) & 0x3u))
        {
        case 1: // FB_ONLY
            return {true, true, false};
        case 2: // ZB_ONLY
            return {false, false, true};
        case 3: // RGB_ONLY
            // RGB_ONLY is only distinct for RGBA32. The GS treats it as
            // FB_ONLY for RGB24 and RGBA16 framebuffers.
            if (framePsm == GS_PSM_CT32)
                return {true, false, false};
            return {true, true, false};
        case 0: // KEEP
        default:
            return {false, false, false};
        }
    }

    bool passesDestinationAlphaTest(uint64_t testReg, uint8_t framePsm, uint32_t rawFramebufferPixel)
    {
        const bool date = ((testReg >> 14) & 0x1u) != 0u;
        if (!date)
            return true;

        const bool datm = ((testReg >> 15) & 0x1u) != 0u;
        switch (framePsm)
        {
        case GS_PSM_CT32:
            return (((rawFramebufferPixel >> 31) & 0x1u) != 0u) == datm;
        case GS_PSM_CT16:
        case GS_PSM_CT16S:
            return (((rawFramebufferPixel >> 15) & 0x1u) != 0u) == datm;
        case GS_PSM_CT24:
            // RGB24 has no destination alpha, so DATE always passes.
            return true;
        default:
            return true;
        }
    }

    struct TextureCombineResult
    {
        uint8_t r;
        uint8_t g;
        uint8_t b;
        uint8_t a;
    };

    TextureCombineResult combineTexture(const GSTex0Reg &tex,
                                        uint8_t vr,
                                        uint8_t vg,
                                        uint8_t vb,
                                        uint8_t va,
                                        uint8_t tr,
                                        uint8_t tg,
                                        uint8_t tb,
                                        uint8_t ta)
    {
        const bool textureHasAlpha = tex.tcc != 0u;
        TextureCombineResult out{tr, tg, tb, textureHasAlpha ? ta : va};

        switch (tex.tfx)
        {
        case 0: // MODULATE
            out.r = clampU8((tr * vr) >> 7);
            out.g = clampU8((tg * vg) >> 7);
            out.b = clampU8((tb * vb) >> 7);
            out.a = textureHasAlpha ? clampU8((ta * va) >> 7) : va;
            break;
        case 1: // DECAL
            out.r = tr;
            out.g = tg;
            out.b = tb;
            out.a = textureHasAlpha ? ta : va;
            break;
        case 2: // HIGHLIGHT
            out.r = clampU8(((tr * vr) >> 7) + va);
            out.g = clampU8(((tg * vg) >> 7) + va);
            out.b = clampU8(((tb * vb) >> 7) + va);
            out.a = textureHasAlpha ? clampU8(ta + va) : va;
            break;
        case 3: // HIGHLIGHT2
            out.r = clampU8(((tr * vr) >> 7) + va);
            out.g = clampU8(((tg * vg) >> 7) + va);
            out.b = clampU8(((tb * vb) >> 7) + va);
            out.a = textureHasAlpha ? ta : va;
            break;
        default:
            out.r = tr;
            out.g = tg;
            out.b = tb;
            out.a = textureHasAlpha ? ta : va;
            break;
        }

        return out;
    }

    uint32_t swizzleClutIndexCSM1(uint32_t index)
    {
        // CSM1 swaps address bits 3 and 4. Preserve the remaining bits:
        // 16-bit CLUTs expose a ninth address bit through CSA[4].
        return (index & ~0x18u) | ((index & 0x08u) << 1u) | ((index & 0x10u) >> 1u);
    }

    bool isFourBitIndexedPsm(uint8_t psm)
    {
        return psm == GS_PSM_T4 || psm == GS_PSM_T4HL || psm == GS_PSM_T4HH;
    }

    bool isEightBitIndexedPsm(uint8_t psm)
    {
        return psm == GS_PSM_T8 || psm == GS_PSM_T8H;
    }

    uint8_t lerpChannel(uint8_t c00, uint8_t c10, uint8_t c01, uint8_t c11, float fx, float fy)
    {
        const float top = static_cast<float>(c00) + (static_cast<float>(c10) - static_cast<float>(c00)) * fx;
        const float bottom = static_cast<float>(c01) + (static_cast<float>(c11) - static_cast<float>(c01)) * fx;
        return clampU8(static_cast<int>(std::lround(top + (bottom - top) * fy)));
    }
}

namespace
{
    static constexpr uint32_t kDefaultDisplayWidth = 640u;
    static constexpr uint32_t kDefaultDisplayHeight = 448u;
    static constexpr uint32_t kHostFrameWidth = 640u;
    static constexpr uint32_t kHostFrameHeight = 512u;

    uint16_t encodeFramePixelPSMCT16(uint8_t r, uint8_t g, uint8_t b, uint8_t a)
    {
        return static_cast<uint16_t>(((r >> 3) & 0x1Fu) |
                                     (((g >> 3) & 0x1Fu) << 5) |
                                     (((b >> 3) & 0x1Fu) << 10) |
                                     ((a >= 0x40u) ? 0x8000u : 0u));
    }

    void decodeDisplaySize(uint64_t display64, uint32_t &outWidth, uint32_t &outHeight)
    {
        const uint32_t dw = static_cast<uint32_t>((display64 >> 32) & 0x0FFFu);
        const uint32_t dh = static_cast<uint32_t>((display64 >> 44) & 0x07FFu);
        const uint32_t magh = static_cast<uint32_t>((display64 >> 23) & 0x0Fu);

        outWidth = (dw + 1u) / (magh + 1u);
        outHeight = dh + 1u;
        if (outWidth < 64u || outHeight < 64u)
        {
            outWidth = kDefaultDisplayWidth;
            outHeight = kDefaultDisplayHeight;
        }
        outWidth = std::min<uint32_t>(outWidth, kHostFrameWidth);
        outHeight = std::min<uint32_t>(outHeight, kHostFrameHeight);
    }

    GSFrameReg decodeDisplayFrame(uint64_t dispfb64)
    {
        GSFrameReg frame{};
        frame.fbp = static_cast<uint32_t>(dispfb64 & 0x1FFu);
        frame.fbw = static_cast<uint32_t>((dispfb64 >> 9) & 0x3Fu);
        frame.psm = static_cast<uint8_t>((dispfb64 >> 15) & 0x1Fu);
        return frame;
    }

    struct GSDisplayReadOrigin
    {
        uint32_t x = 0u;
        uint32_t y = 0u;
    };

    GSDisplayReadOrigin decodeDisplayReadOrigin(uint64_t dispfb64)
    {
        return {
            static_cast<uint32_t>((dispfb64 >> 32) & 0x7FFu),
            static_cast<uint32_t>((dispfb64 >> 43) & 0x7FFu)};
    }

    bool hasDisplaySetup(uint64_t display64, const GSFrameReg &frame)
    {
        const uint32_t dw = static_cast<uint32_t>((display64 >> 32) & 0x0FFFu);
        const uint32_t dh = static_cast<uint32_t>((display64 >> 44) & 0x07FFu);
        const uint32_t magh = static_cast<uint32_t>((display64 >> 23) & 0x0Fu);
        return frame.fbw != 0u || dw != 0u || dh != 0u || magh != 0u;
    }

    struct GSPmodeState
    {
        bool enableCrt1 = false;
        bool enableCrt2 = false;
        bool mmod = false;
        bool amod = false;
        bool slbg = false;
        uint8_t alp = 0u;
    };

    GSPmodeState decodePmode(uint64_t pmode64)
    {
        return {
            (pmode64 & 0x1ull) != 0ull,
            (pmode64 & 0x2ull) != 0ull,
            ((pmode64 >> 5) & 0x1ull) != 0ull,
            ((pmode64 >> 6) & 0x1ull) != 0ull,
            ((pmode64 >> 7) & 0x1ull) != 0ull,
            static_cast<uint8_t>((pmode64 >> 8) & 0xFFu)};
    }

    struct GSSmode2State
    {
        bool interlaced = false;
        bool frameMode = true;
    };

    GSSmode2State decodeSMode2(uint64_t smode2)
    {
        return {(smode2 & 0x1ull) != 0ull, ((smode2 >> 1) & 0x1ull) != 0ull};
    }

    void applyFieldPresentation(std::vector<uint8_t> &pixels, uint32_t width, uint32_t height, bool oddField)
    {
        if (pixels.empty() || width == 0u || height < 2u)
            return;
        const std::vector<uint8_t> source = pixels;
        for (uint32_t y = 0; y < height; ++y)
        {
            uint32_t sourceY = ((y >> 1u) << 1u) + (oddField ? 1u : 0u);
            if (sourceY >= height)
                sourceY = height - 1u;
            std::memcpy(pixels.data() + y * kHostFrameWidth * 4u,
                        source.data() + sourceY * kHostFrameWidth * 4u,
                        width * 4u);
        }
    }

    void normalizePresentationAlpha(std::vector<uint8_t> &pixels, uint32_t width, uint32_t height)
    {
        for (uint32_t y = 0; y < height; ++y)
        {
            uint8_t *row = pixels.data() + y * kHostFrameWidth * 4u;
            for (uint32_t x = 0; x < width; ++x)
                row[x * 4u + 3u] = 255u;
        }
    }

    uint8_t blendPresentationChannel(uint8_t src, uint8_t dst, uint32_t factor)
    {
        const int delta = static_cast<int>(src) - static_cast<int>(dst);
        return GSInternal::clampU8(static_cast<int>(dst) + ((delta * static_cast<int>(factor)) / 255));
    }

    uint32_t countNonBlackPixels(const std::vector<uint8_t> &pixels, uint32_t width, uint32_t height)
    {
        uint32_t count = 0u;
        for (uint32_t y = 0; y < height; ++y)
        {
            const uint8_t *row = pixels.data() + y * kHostFrameWidth * 4u;
            for (uint32_t x = 0; x < width; ++x)
            {
                if (row[x * 4u] != 0u || row[x * 4u + 1u] != 0u || row[x * 4u + 2u] != 0u)
                    ++count;
            }
        }
        return count;
    }
}

GSCpuBackend::GSCpuBackend()
{
    using namespace GSMem;
    static std::once_flag lookupTablesOnce;
    std::call_once(lookupTablesOnce, []()
                   { InitLookupTables(); });
    for (size_t i = 0; i < kPsmHandlerCount; ++i)
    {
        switch (i)
        {
        case GS_PSM_CT32:
            m_readVramFuncs[i] = ReadCT32;
            m_writeVramFuncs[i] = WriteCT32;
            break;
        case GS_PSM_CT24:
            m_readVramFuncs[i] = ReadCT24;
            m_writeVramFuncs[i] = WriteCT24;
            break;
        case GS_PSM_CT16:
            m_readVramFuncs[i] = ReadCT16;
            m_writeVramFuncs[i] = WriteCT16;
            break;
        case GS_PSM_CT16S:
            m_readVramFuncs[i] = ReadCT16S;
            m_writeVramFuncs[i] = WriteCT16S;
            break;
        case GS_PSM_T8:
            m_readVramFuncs[i] = ReadP8;
            m_writeVramFuncs[i] = WriteP8;
            break;
        case GS_PSM_T8H:
            m_readVramFuncs[i] = ReadP8H;
            m_writeVramFuncs[i] = WriteP8H;
            break;
        case GS_PSM_T4:
            m_readVramFuncs[i] = ReadP4;
            m_writeVramFuncs[i] = WriteP4;
            break;
        case GS_PSM_T4HH:
            m_readVramFuncs[i] = ReadP4HH;
            m_writeVramFuncs[i] = WriteP4HH;
            break;
        case GS_PSM_T4HL:
            m_readVramFuncs[i] = ReadP4HL;
            m_writeVramFuncs[i] = WriteP4HL;
            break;
        case GS_PSM_Z32:
            m_readVramFuncs[i] = ReadZ32;
            m_writeVramFuncs[i] = WriteZ32;
            break;
        case GS_PSM_Z24:
            m_readVramFuncs[i] = ReadZ24;
            m_writeVramFuncs[i] = WriteZ24;
            break;
        case GS_PSM_Z16:
            m_readVramFuncs[i] = ReadZ16;
            m_writeVramFuncs[i] = WriteZ16;
            break;
        case GS_PSM_Z16S:
            m_readVramFuncs[i] = ReadZ16S;
            m_writeVramFuncs[i] = WriteZ16S;
            break;
        default:
            m_readVramFuncs[i] = ReadNull;
            m_writeVramFuncs[i] = WriteNull;
            break;
        }
    }
    Reset();
}

GSCpuBackend::~GSCpuBackend()
{
    ShutdownWorkers();
}

void GSCpuBackend::Initialize(uint8_t *vram, uint32_t vramSize)
{
    if (vram && vramSize < GSMem::MEMORY_SIZE)
        throw std::invalid_argument("GS CPU backend requires at least 4 MiB of VRAM");

    std::lock_guard<std::mutex> lock(m_mutex);
    m_vram = vram;
    m_vramSize = vramSize;
    ResetUnlocked();
}

void GSCpuBackend::Reset()
{
    OptionalBackendLock lock(m_mutex, m_packetOwnerTag);
    ResetUnlocked();
}

namespace msae_gs
{
    void invalidateFastSubmit()
    {
        t_lastFastStatePtr = nullptr;
    }
}

void GSCpuBackend::BeginPacket()
{
    if (t_packetLockDepth++ == 0u)
    {
        t_lastFastStatePtr = nullptr;
        m_mutex.lock();
        m_packetOwnerTag.store(backendThreadTag(), std::memory_order_release);
    }
}

void GSCpuBackend::EndPacket()
{
    if (t_packetLockDepth > 0u && --t_packetLockDepth == 0u)
    {
        t_lastFastStatePtr = nullptr;
        m_packetOwnerTag.store(0u, std::memory_order_release);
        m_mutex.unlock();
    }
}

void GSCpuBackend::ResetUnlocked()
{
    t_lastFastStatePtr = nullptr;
    m_pendingBatches.clear();
    s_compactPrims.clear();
    s_batchStates.clear();
    s_batchTriCount = 0u;
    s_batchSprCount = 0u;
    s_vramWriteGen.fetch_add(1u, std::memory_order_release);
    m_batchCluts.clear();
    m_batchReadPages.fill(0ull);
    m_batchFbpPage = 0u;
    m_batchFbpSpanPages = 0u;
    m_batchZbpPage = 0u;
    m_batchHasTallPrim = false;
    m_lastBatchClutIndex = -1;
    m_lastBatchClutKey = 0u;
    m_batchWrittenFbpCount = 0u;
    m_batchOverflowWrite = false;
    s_submitCache.valid = false;
    t_lastFastStatePtr = nullptr;
    m_clut.fill(0u);
    m_clutCbp.fill(0u);
    m_clutDirty = true;
    m_decodedClutValid = false;
    m_decodedClutKey = 0u;
    m_texturePageCache.Invalidate();
    m_transfer = {};
    m_transfer.direction = 3u;
    m_transferState = {};
    m_transferState.direction = 3u;
    m_localToHostBuffer.clear();
    m_localToHostReadPos = 0u;
}

void GSCpuBackend::markBatchReadPages(uint32_t startPage, uint32_t pageCount)
{
    if (pageCount >= 512u)
    {
        m_batchReadPages.fill(~0ull);
        return;
    }
    for (uint32_t i = 0u; i < pageCount; ++i)
    {
        const uint32_t p = (startPage + i) & 511u;
        m_batchReadPages[p >> 6u] |= (1ull << (p & 63u));
    }
}

bool GSCpuBackend::batchPagesOverlap(uint32_t startPage, uint32_t pageCount) const
{
    if (pageCount >= 512u)
    {
        for (uint64_t w : m_batchReadPages)
        {
            if (w != 0ull)
                return true;
        }
        return false;
    }
    for (uint32_t i = 0u; i < pageCount; ++i)
    {
        const uint32_t p = (startPage + i) & 511u;
        if ((m_batchReadPages[p >> 6u] & (1ull << (p & 63u))) != 0ull)
            return true;
    }
    return false;
}

void GSCpuBackend::EnsureDecodedClutUnlocked(const GSDrawState &state)
{
    const GSTex0Reg &tex0 = state.context.tex0;
    const uint64_t key =
        static_cast<uint64_t>(tex0.cpsm & 0x3Fu) |
        (static_cast<uint64_t>(tex0.csm & 0x1u) << 6u) |
        (static_cast<uint64_t>(tex0.csa & 0x1Fu) << 7u) |
        (static_cast<uint64_t>(tex0.psm & 0x3Fu) << 12u) |
        (static_cast<uint64_t>(state.texa.ta0) << 18u) |
        (static_cast<uint64_t>(state.texa.ta1) << 26u) |
        (static_cast<uint64_t>(state.texa.aem ? 1u : 0u) << 34u);
    if (m_decodedClutValid && m_decodedClutKey == key)
        return;

    const uint32_t count = isFourBitIndexedPsm(tex0.psm) ? 16u : 256u;
    for (uint32_t i = 0u; i < count; ++i)
    {
        m_decodedClut[i] = LookupCLUT(state, static_cast<uint8_t>(i), tex0.cpsm, tex0.csm, tex0.csa, tex0.psm);
    }
    m_decodedClutKey = key;
    m_decodedClutValid = true;
}

void GSCpuBackend::EnsureWorkersStarted()
{
    if (m_workersStarted)
        return;
    m_workersStop = false;
    m_workers.reserve(kActiveRasterThreads - 1u);
    for (uint32_t w = 1u; w < kActiveRasterThreads; ++w)
    {
        const uint32_t workerSlot = w - 1u;
        m_workers.emplace_back([this, workerSlot]()
        {
            uint64_t seenGen = 0u;
            uint64_t seenWake = 0u;
            for (;;)
            {
#if defined(_M_X64) || defined(__x86_64__) || defined(_M_IX86) || defined(__i386__)
                for (int spin = 0; spin < 8192; ++spin)
                {
                    if (s_workerWakeSeq.load(std::memory_order_acquire) != seenWake)
                        break;
                    _mm_pause();
                }
#endif
                {
                    std::unique_lock<std::mutex> lock(m_workerMutex);
                    m_workerCv.wait(lock, [&]() { return m_workersStop || m_workerGen != seenGen; });
                    if (m_workersStop)
                        return;
                    seenGen = m_workerGen;
                    seenWake = s_workerWakeSeq.load(std::memory_order_relaxed);
                }
                const uint32_t activeCount = s_activeStripCount;
                const int stripH = m_stripHeight;
                const uint32_t stripCount = m_stripCount;
                uint32_t workerPx = 0u;
                uint32_t lastStateIdx = UINT32_MAX;
                GSPrimitiveBatch localBatch{};
                for (;;)
                {
                    const uint32_t sIdx = m_nextStrip.fetch_add(1u, std::memory_order_relaxed);
                    if (sIdx >= activeCount)
                        break;
                    const uint32_t s = s_activeStrips[sIdx];
                    const int stripY0 = static_cast<int>(s * static_cast<uint32_t>(stripH));
                    const int stripY1 = (s + 1u == stripCount) ? 4095 : (stripY0 + stripH - 1);
                    uint32_t px = 0u;
                    const auto &bin = s_stripBins[s];
                    for (uint32_t idx : bin)
                    {
                        const CompactPrim &cp = s_compactPrims[idx];
                        if (cp.stateIdx != lastStateIdx)
                        {
                            localBatch.state = s_batchStates[cp.stateIdx];
                            lastStateIdx = cp.stateIdx;
                        }
                        localBatch.vertices[0] = cp.v[0];
                        localBatch.vertices[1] = cp.v[1];
                        localBatch.vertices[2] = cp.v[2];
                        localBatch.vertexCount = cp.vertexCount;
                        const uint32_t *clut = (cp.clutIndex >= 0) ? m_batchCluts[static_cast<size_t>(cp.clutIndex)].data() : nullptr;
                        DrawPrimitiveStrip(localBatch, clut, stripY0, stripY1, px);
                    }
                    workerPx += px;
                }
                m_workerPixelCounts[workerSlot] = workerPx;
                if (m_workersDone.fetch_sub(1u, std::memory_order_acq_rel) == 1u)
                {
                    std::lock_guard<std::mutex> lock(m_workerMutex);
                    m_workerDoneCv.notify_one();
                }
            }
        });
    }
    m_workersStarted = true;
}

void GSCpuBackend::ShutdownWorkers()
{
    {
        std::lock_guard<std::mutex> lock(m_workerMutex);
        if (!m_workersStarted)
            return;
        m_workersStop = true;
    }
    m_workerCv.notify_all();
    for (std::thread &t : m_workers)
    {
        if (t.joinable())
            t.join();
    }
    m_workers.clear();
    m_workersStarted = false;
}

void GSCpuBackend::RasterizePendingRange(int stripY0, int stripY1, uint32_t &outPixels)
{
    outPixels = 0u;
    uint32_t lastStateIdx = UINT32_MAX;
    GSPrimitiveBatch localBatch{};
    for (const CompactPrim &cp : s_compactPrims)
    {
        if (cp.maxY < stripY0 || cp.minY > stripY1)
            continue;
        if (cp.stateIdx != lastStateIdx)
        {
            localBatch.state = s_batchStates[cp.stateIdx];
            lastStateIdx = cp.stateIdx;
        }
        localBatch.vertices[0] = cp.v[0];
        localBatch.vertices[1] = cp.v[1];
        localBatch.vertices[2] = cp.v[2];
        localBatch.vertexCount = cp.vertexCount;
        const uint32_t *clut = (cp.clutIndex >= 0) ? m_batchCluts[static_cast<size_t>(cp.clutIndex)].data() : nullptr;
        DrawPrimitiveStrip(localBatch, clut, stripY0, stripY1, outPixels);
    }
}

void GSCpuBackend::FlushPendingUnlocked(uint8_t reason)
{
    if (s_compactPrims.empty())
        return;

    const bool perfOn = msae_perf::enabled();
    const auto perfT0 = perfOn ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{};

    uint32_t totalPixels = 0u;
    const uint32_t prims = static_cast<uint32_t>(s_compactPrims.size());
    const uint32_t tris = s_batchTriCount;
    const uint32_t sprites = s_batchSprCount;

    bool usedParallel = (s_compactPrims.size() >= 64u || m_batchHasTallPrim);
    if (!usedParallel)
    {
        RasterizePendingRange(0, 4095, totalPixels);
    }
    else
    {
        const auto &firstCtx = s_batchStates[s_compactPrims[0].stateIdx].context;
        const uint8_t fpsm = firstCtx.frame.psm;
        const uint8_t zpsm = firstCtx.zbuf.psm;
        const bool useFineStrips =
            (fpsm == GS_PSM_CT32 || fpsm == GS_PSM_CT24) &&
            (zpsm == GS_PSM_Z32 || zpsm == GS_PSM_Z24 || zpsm == GS_PSM_Z16 || zpsm == GS_PSM_Z16S);
        m_stripHeight = useFineStrips ? 16 : 64;
        m_stripCount = useFineStrips ? 32u : 8u;
        for (uint32_t s = 0u; s < m_stripCount; ++s)
            s_stripBins[s].clear();
        const uint32_t binStripMax = m_stripCount - 1u;
        const int stripHVal = m_stripHeight;
        for (uint32_t idx = 0u; idx < prims; ++idx)
        {
            const CompactPrim &cp = s_compactPrims[idx];
            const uint32_t s0 = (cp.minY <= 0) ? 0u : std::min<uint32_t>(static_cast<uint32_t>(cp.minY / stripHVal), binStripMax);
            const uint32_t s1 = (cp.maxY <= 0) ? 0u : std::min<uint32_t>(static_cast<uint32_t>(cp.maxY / stripHVal), binStripMax);
            for (uint32_t s = s0; s <= s1; ++s)
                s_stripBins[s].push_back(idx);
        }
        s_activeStripCount = 0u;
        for (uint32_t s = 0u; s < m_stripCount; ++s)
        {
            if (!s_stripBins[s].empty())
                s_activeStrips[s_activeStripCount++] = s;
        }

        if (s_activeStripCount <= 1u)
        {
            usedParallel = false;
            if (s_activeStripCount == 1u)
            {
                const uint32_t s = s_activeStrips[0];
                const int stripY0 = static_cast<int>(s * static_cast<uint32_t>(m_stripHeight));
                const int stripY1 = (s + 1u == m_stripCount) ? 4095 : (stripY0 + m_stripHeight - 1);
                uint32_t lastStateIdx = UINT32_MAX;
                GSPrimitiveBatch localBatch{};
                for (uint32_t idx : s_stripBins[s])
                {
                    const CompactPrim &cp = s_compactPrims[idx];
                    if (cp.stateIdx != lastStateIdx)
                    {
                        localBatch.state = s_batchStates[cp.stateIdx];
                        lastStateIdx = cp.stateIdx;
                    }
                    localBatch.vertices[0] = cp.v[0];
                    localBatch.vertices[1] = cp.v[1];
                    localBatch.vertices[2] = cp.v[2];
                    localBatch.vertexCount = cp.vertexCount;
                    const uint32_t *clut = (cp.clutIndex >= 0) ? m_batchCluts[static_cast<size_t>(cp.clutIndex)].data() : nullptr;
                    DrawPrimitiveStrip(localBatch, clut, stripY0, stripY1, totalPixels);
                }
            }
        }
        else
        {
            for (uint32_t w = 0u; w < kActiveRasterThreads; ++w)
                m_workerPixelCounts[w] = 0u;
            EnsureWorkersStarted();
            {
                std::lock_guard<std::mutex> lock(m_workerMutex);
                m_nextStrip.store(0u, std::memory_order_release);
                m_workersDone.store(kActiveRasterThreads - 1u, std::memory_order_release);
                ++m_workerGen;
                s_workerWakeSeq.fetch_add(1u, std::memory_order_release);
            }
            m_workerCv.notify_all();

            const uint32_t activeCount = s_activeStripCount;
            const uint32_t stripCount = m_stripCount;
            const int stripH = m_stripHeight;
            uint32_t mainPx = 0u;
            uint32_t lastStateIdx = UINT32_MAX;
            GSPrimitiveBatch localBatch{};
            for (;;)
            {
                const uint32_t sIdx = m_nextStrip.fetch_add(1u, std::memory_order_relaxed);
                if (sIdx >= activeCount)
                    break;
                const uint32_t s = s_activeStrips[sIdx];
                const int stripY0 = static_cast<int>(s * static_cast<uint32_t>(stripH));
                const int stripY1 = (s + 1u == stripCount) ? 4095 : (stripY0 + stripH - 1);
                uint32_t px = 0u;
                const auto &bin = s_stripBins[s];
                for (uint32_t idx : bin)
                {
                    const CompactPrim &cp = s_compactPrims[idx];
                    if (cp.stateIdx != lastStateIdx)
                    {
                        localBatch.state = s_batchStates[cp.stateIdx];
                        lastStateIdx = cp.stateIdx;
                    }
                    localBatch.vertices[0] = cp.v[0];
                    localBatch.vertices[1] = cp.v[1];
                    localBatch.vertices[2] = cp.v[2];
                    localBatch.vertexCount = cp.vertexCount;
                    const uint32_t *clut = (cp.clutIndex >= 0) ? m_batchCluts[static_cast<size_t>(cp.clutIndex)].data() : nullptr;
                    DrawPrimitiveStrip(localBatch, clut, stripY0, stripY1, px);
                }
                mainPx += px;
            }
            m_workerPixelCounts[kActiveRasterThreads - 1u] = mainPx;

#if defined(_M_X64) || defined(__x86_64__) || defined(_M_IX86) || defined(__i386__)
            for (int spin = 0; spin < 8192; ++spin)
            {
                if (m_workersDone.load(std::memory_order_acquire) == 0u)
                    break;
                _mm_pause();
            }
#endif
            if (m_workersDone.load(std::memory_order_acquire) != 0u)
            {
                std::unique_lock<std::mutex> lock(m_workerMutex);
                m_workerDoneCv.wait(lock, [&]() { return m_workersDone.load(std::memory_order_acquire) == 0u; });
            }
            for (uint32_t w = 0u; w < kActiveRasterThreads; ++w)
                totalPixels += m_workerPixelCounts[w];
        }
    }

    s_vramWriteGen.fetch_add(1u, std::memory_order_release);
    s_compactPrims.clear();
    s_batchStates.clear();
    s_batchTriCount = 0u;
    s_batchSprCount = 0u;
    m_batchCluts.clear();
    m_batchReadPages.fill(0ull);
    m_batchFbpPage = 0u;
    m_batchFbpSpanPages = 0u;
    m_batchZbpPage = 0u;
    m_batchHasTallPrim = false;
    m_lastBatchClutIndex = -1;
    m_lastBatchClutKey = 0u;
    m_batchWrittenFbpCount = 0u;
    m_batchOverflowWrite = false;
    s_submitCache.valid = false;
    t_lastFastStatePtr = nullptr;

    if (perfOn)
    {
        const auto now = std::chrono::steady_clock::now();
        const double ms = std::chrono::duration<double, std::milli>(now - perfT0).count();
        msae_perf::recordGsDrawBatch(ms, prims, tris, sprites, totalPixels, usedParallel, reason);
        static auto s_lastPxPrint = std::chrono::steady_clock::now();
        if (std::chrono::duration<double>(now - s_lastPxPrint).count() >= 4.0)
        {
            s_lastPxPrint = now;
            const uint64_t triF = s_triFastPx.exchange(0u, std::memory_order_relaxed);
            const uint64_t triG = s_triGenPx.exchange(0u, std::memory_order_relaxed);
            const uint64_t sprF = s_sprFastPx.exchange(0u, std::memory_order_relaxed);
            const uint64_t sprG = s_sprGenPx.exchange(0u, std::memory_order_relaxed);
            std::fprintf(stderr, "[gs:px] triFast=%llu triGen=%llu sprFast=%llu sprGen=%llu\n",
                         static_cast<unsigned long long>(triF),
                         static_cast<unsigned long long>(triG),
                         static_cast<unsigned long long>(sprF),
                         static_cast<unsigned long long>(sprG));
            std::fflush(stderr);
        }
    }
}

void GSCpuBackend::Submit(const GSPrimitiveBatch &batch)
{
    OptionalBackendLock lock(m_mutex, m_packetOwnerTag);
    if (!m_vram || batch.vertexCount == 0u)
        return;

    const GSDrawState &state = batch.state;
    const auto &ctx = state.context;

    const bool zWriteActive = (((ctx.test >> 17) & 3u) != 0u) && !ctx.zbuf.zmask;

    int primMinY = ctx.scissor.y0;
    int primMaxY = ctx.scissor.y1;
    const int ofy = ctx.xyoffset.ofy >> 4;
    switch (state.prim.type)
    {
    case GS_PRIM_TRIANGLE:
    case GS_PRIM_TRISTRIP:
    case GS_PRIM_TRIFAN:
    {
        if (((ctx.test >> 17) & 3u) == 0u)
            return;
        if (ctx.frame.fbmsk == 0xFFFFFFFFu && !zWriteActive)
            return;
        const int ofx = ctx.xyoffset.ofx >> 4;
        const float fx0 = batch.vertices[0].x - static_cast<float>(ofx);
        const float fy0 = batch.vertices[0].y - static_cast<float>(ofy);
        const float fx1 = batch.vertices[1].x - static_cast<float>(ofx);
        const float fy1 = batch.vertices[1].y - static_cast<float>(ofy);
        const float fx2 = batch.vertices[2].x - static_cast<float>(ofx);
        const float fy2 = batch.vertices[2].y - static_cast<float>(ofy);
        const int minX = clampInt(fastFloorInt(std::min({fx0, fx1, fx2})), ctx.scissor.x0, ctx.scissor.x1);
        const int maxX = clampInt(fastCeilInt(std::max({fx0, fx1, fx2})), ctx.scissor.x0, ctx.scissor.x1);
        if (minX > maxX)
            return;
        primMinY = clampInt(fastFloorInt(std::min({fy0, fy1, fy2})), ctx.scissor.y0, ctx.scissor.y1);
        primMaxY = clampInt(fastCeilInt(std::max({fy0, fy1, fy2})), ctx.scissor.y0, ctx.scissor.y1);
        if (primMinY > primMaxY)
            return;
        const float denom = (fy1 - fy2) * (fx0 - fx2) + (fx2 - fx1) * (fy0 - fy2);
        if (std::fabs(denom) < 0.001f)
            return;
        break;
    }
    case GS_PRIM_SPRITE:
    {
        int y0 = static_cast<int>(batch.vertices[0].y) - ofy;
        int y1 = static_cast<int>(batch.vertices[1].y) - ofy;
        if (y0 > y1)
            std::swap(y0, y1);
        const int spanY = std::max(1, y1 - y0);
        const int uY1 = y0 + spanY - 1;
        if (uY1 < ctx.scissor.y0 || y0 > ctx.scissor.y1)
            return;
        primMinY = clampInt(y0, ctx.scissor.y0, ctx.scissor.y1);
        primMaxY = clampInt(uY1, ctx.scissor.y0, ctx.scissor.y1);
        break;
    }
    case GS_PRIM_LINE:
    case GS_PRIM_LINESTRIP:
    {
        int y0 = static_cast<int>(batch.vertices[0].y) - ofy;
        int y1 = static_cast<int>(batch.vertices[1].y) - ofy;
        if (y0 > y1)
            std::swap(y0, y1);
        primMinY = clampInt(y0, ctx.scissor.y0, ctx.scissor.y1);
        primMaxY = clampInt(y1, ctx.scissor.y0, ctx.scissor.y1);
        break;
    }
    case GS_PRIM_POINT:
    {
        int py = static_cast<int>(batch.vertices[0].y) - ofy;
        if (py < ctx.scissor.y0 || py > ctx.scissor.y1)
            return;
        primMinY = py;
        primMaxY = py;
        break;
    }
    default:
        return;
    }

    int32_t clutIndex = -1;
    uint32_t stateIdx = 0u;
    if (t_lastFastStatePtr == &state && !s_compactPrims.empty())
    {
        clutIndex = t_lastFastClutIdx;
        stateIdx = t_lastFastStateIdx;
    }
    else
    {
        const uint32_t texaPacked =
            static_cast<uint32_t>(state.texa.ta0) |
            (static_cast<uint32_t>(state.texa.ta1) << 8u) |
            (state.texa.aem ? 0x10000u : 0u);
        const uint32_t texclutPacked =
            static_cast<uint32_t>(state.texclut.cbw) |
            (static_cast<uint32_t>(state.texclut.cou) << 6u) |
            (static_cast<uint32_t>(state.texclut.cov) << 12u);

        const bool sameAsLastState =
            s_submitCache.valid &&
            !m_clutDirty &&
            !s_compactPrims.empty() &&
            !s_batchStates.empty() &&
            drawStateEquals(state, s_batchStates.back());

        if (sameAsLastState)
        {
            clutIndex = s_submitCache.clutIndex;
            stateIdx = static_cast<uint32_t>(s_batchStates.size() - 1u);
        }
        else
        {
            const bool fastCacheHit =
                s_submitCache.valid &&
                !m_clutDirty &&
                !s_compactPrims.empty() &&
                s_submitCache.fbp == ctx.frame.fbp &&
                s_submitCache.zbp == ctx.zbuf.zbp &&
                s_submitCache.zWrite == zWriteActive &&
                s_submitCache.tme == state.prim.tme &&
                (!state.prim.tme || (s_submitCache.tbp0 == ctx.tex0.tbp0 &&
                                     s_submitCache.cbp == ctx.tex0.cbp &&
                                     s_submitCache.psm == ctx.tex0.psm &&
                                     s_submitCache.cpsm == ctx.tex0.cpsm &&
                                     s_submitCache.csa == ctx.tex0.csa &&
                                     s_submitCache.csm == ctx.tex0.csm &&
                                     s_submitCache.texW == state.textureWidth &&
                                     s_submitCache.texH == state.textureHeight &&
                                     s_submitCache.texaPacked == texaPacked &&
                                     s_submitCache.texclutPacked == texclutPacked));

            if (fastCacheHit)
            {
                clutIndex = s_submitCache.clutIndex;
            }
            else
            {
                if ((isFourBitIndexedPsm(ctx.tex0.psm) || isEightBitIndexedPsm(ctx.tex0.psm)) && m_clutDirty)
                {
                    if (!s_compactPrims.empty())
                    {
                        const uint32_t cbpPage = ctx.tex0.cbp >> 5u;
                        if (cbpPage >= m_batchFbpPage && cbpPage < m_batchFbpPage + m_batchFbpSpanPages)
                            FlushPendingUnlocked(2u);
                    }
                    LoadClutUnlocked(ctx.tex0, state.texclut);
                    m_clutDirty = false;
                }

                // Flush before render-to-texture reads or framebuffer/depth target switches so
                // cross-target pages or RTT writes are never raced across worker strips.
                if (!s_compactPrims.empty())
                {
                    if (ctx.frame.fbp != m_batchFbpPage)
                    {
                        FlushPendingUnlocked(0u);
                    }
                    else if (zWriteActive && m_batchZbpPage != 0u && ctx.zbuf.zbp != m_batchZbpPage)
                    {
                        FlushPendingUnlocked(1u);
                    }
                    else if (state.prim.tme)
                    {
                        const uint32_t texPage = ctx.tex0.tbp0 >> 5u;
                        if ((texPage >= m_batchFbpPage && texPage < m_batchFbpPage + m_batchFbpSpanPages) ||
                            (m_batchZbpPage != 0u && texPage == m_batchZbpPage))
                        {
                            FlushPendingUnlocked(2u);
                        }
                    }
                }

                if (state.prim.tme && (isFourBitIndexedPsm(ctx.tex0.psm) || isEightBitIndexedPsm(ctx.tex0.psm)))
                {
                    EnsureDecodedClutUnlocked(state);
                    if (m_lastBatchClutIndex >= 0 && m_lastBatchClutKey == m_decodedClutKey)
                    {
                        clutIndex = m_lastBatchClutIndex;
                    }
                    else
                    {
                        clutIndex = static_cast<int32_t>(m_batchCluts.size());
                        m_batchCluts.push_back(m_decodedClut);
                        m_lastBatchClutIndex = clutIndex;
                        m_lastBatchClutKey = m_decodedClutKey;
                    }
                }

                if (s_compactPrims.empty())
                {
                    m_batchFbpPage = ctx.frame.fbp;
                    const uint32_t fbPageH = (ctx.frame.psm == GS_PSM_CT16 || ctx.frame.psm == GS_PSM_CT16S) ? 64u : 32u;
                    const uint32_t fbRowPages = (static_cast<uint32_t>(ctx.scissor.y1) + fbPageH) / fbPageH;
                    m_batchFbpSpanPages = std::max<uint32_t>(ctx.frame.fbw, 1u) * std::clamp<uint32_t>(fbRowPages, 1u, 16u);
                    m_batchZbpPage = zWriteActive ? ctx.zbuf.zbp : 0u;
                }
                else if (m_batchZbpPage == 0u && zWriteActive)
                {
                    m_batchZbpPage = ctx.zbuf.zbp;
                }
                if (state.prim.tme)
                {
                    const uint32_t startPage = ctx.tex0.tbp0 >> 5u;
                    const uint32_t bpp = GSInternal::bitsPerPixel(ctx.tex0.psm);
                    const uint64_t texBytes = (static_cast<uint64_t>(state.textureWidth) *
                                               static_cast<uint64_t>(state.textureHeight) * bpp + 7u) /
                                              8u;
                    const uint32_t texPages = std::max<uint32_t>(
                        1u,
                        static_cast<uint32_t>((texBytes + 8191u) / 8192u) + (((ctx.tex0.tbp0 & 31u) != 0u) ? 1u : 0u));
                    markBatchReadPages(startPage, texPages);
                }

                s_submitCache.valid = true;
                s_submitCache.fbp = ctx.frame.fbp;
                s_submitCache.zbp = ctx.zbuf.zbp;
                s_submitCache.zWrite = zWriteActive;
                s_submitCache.tme = state.prim.tme;
                s_submitCache.tbp0 = ctx.tex0.tbp0;
                s_submitCache.cbp = ctx.tex0.cbp;
                s_submitCache.psm = ctx.tex0.psm;
                s_submitCache.cpsm = ctx.tex0.cpsm;
                s_submitCache.csa = ctx.tex0.csa;
                s_submitCache.csm = ctx.tex0.csm;
                s_submitCache.texW = state.textureWidth;
                s_submitCache.texH = state.textureHeight;
                s_submitCache.texaPacked = texaPacked;
                s_submitCache.texclutPacked = texclutPacked;
                s_submitCache.clutIndex = clutIndex;
            }
            stateIdx = static_cast<uint32_t>(s_batchStates.size());
            s_batchStates.push_back(state);
        }
        t_lastFastStatePtr = &state;
        t_lastFastStateIdx = stateIdx;
        t_lastFastClutIdx = clutIndex;
    }
    if (primMaxY - primMinY >= 128)
        m_batchHasTallPrim = true;
    if (state.prim.type == GS_PRIM_TRIANGLE || state.prim.type == GS_PRIM_TRISTRIP || state.prim.type == GS_PRIM_TRIFAN)
        ++s_batchTriCount;
    else if (state.prim.type == GS_PRIM_SPRITE)
        ++s_batchSprCount;

    s_compactPrims.push_back(CompactPrim{
        {batch.vertices[0], batch.vertices[1], batch.vertices[2]},
        stateIdx,
        static_cast<int16_t>(primMinY),
        static_cast<int16_t>(primMaxY),
        static_cast<int16_t>(clutIndex),
        batch.vertexCount});
    if (s_compactPrims.size() >= 32768u)
    {
        FlushPendingUnlocked(4u);
    }
}

void GSCpuBackend::LoadClut(const GSTex0Reg &tex0, const GSTexClutReg &texclut)
{
    OptionalBackendLock lock(m_mutex, m_packetOwnerTag);
    if (!m_vram || (!isFourBitIndexedPsm(tex0.psm) && !isEightBitIndexedPsm(tex0.psm)))
        return;

    switch (tex0.cld)
    {
    case 0u:
    case 6u:
    case 7u:
        return;
    case 1u:
        break;
    case 2u:
        m_clutCbp[0] = tex0.cbp;
        break;
    case 3u:
        m_clutCbp[1] = tex0.cbp;
        break;
    case 4u:
        if (m_clutCbp[0] == tex0.cbp)
            return;
        m_clutCbp[0] = tex0.cbp;
        break;
    case 5u:
        if (m_clutCbp[1] == tex0.cbp)
            return;
        m_clutCbp[1] = tex0.cbp;
        break;
    default:
        return;
    }

    if (!s_compactPrims.empty())
    {
        const uint32_t cbpPage = tex0.cbp >> 5u;
        if (cbpPage >= m_batchFbpPage && cbpPage < m_batchFbpPage + m_batchFbpSpanPages)
        {
            FlushPendingUnlocked(2u);
        }
    }
    LoadClutUnlocked(tex0, texclut);
    m_clutDirty = false;
    m_decodedClutValid = false;
    m_lastBatchClutIndex = -1;
    s_submitCache.valid = false;
    t_lastFastStatePtr = nullptr;

    static int s_clutDebugCount = 0;
    if (s_clutDebugCount < 8)
    {
        ++s_clutDebugCount;
        std::cout << "[gs:clut] cbp=" << tex0.cbp
                  << " cpsm=0x" << std::hex << static_cast<uint32_t>(tex0.cpsm)
                  << " csm=" << static_cast<uint32_t>(tex0.csm)
                  << " csa=" << static_cast<uint32_t>(tex0.csa)
                  << std::dec << " entries=";
        for (int i = 0; i < 8; ++i)
        {
            std::cout << " " << std::hex << m_clut[i];
        }
        std::cout << std::dec << std::endl;
    }
}

void GSCpuBackend::LoadClutUnlocked(const GSTex0Reg &tex0, const GSTexClutReg &texclut)
{
    const bool fourBit = isFourBitIndexedPsm(tex0.psm);
    const bool sixteenBit = tex0.cpsm == GS_PSM_CT16 || tex0.cpsm == GS_PSM_CT16S;
    const bool thirtyTwoBit = tex0.cpsm == GS_PSM_CT32 || tex0.cpsm == GS_PSM_CT24;
    if (!sixteenBit && !thirtyTwoBit)
        return;

    const uint32_t entryCount = fourBit ? 16u : 256u;
    const uint32_t csaMask = sixteenBit ? 0x1Fu : 0x0Fu;
    const uint32_t destinationBase = (static_cast<uint32_t>(tex0.csa) & csaMask) << 4u;

    const bool loadCsm1Suffix = tex0.csm == 0u && thirtyTwoBit && !fourBit;
    const uint32_t firstEntry = loadCsm1Suffix ? destinationBase : 0u;

    for (uint32_t entry = firstEntry; entry < entryCount; ++entry)
    {
        uint32_t sourceX = 0u;
        uint32_t sourceY = 0u;
        uint32_t sourceWidth = 1u;

        if (tex0.csm == 0u)
        {
            const uint32_t sourceIndex = swizzleClutIndexCSM1(entry);
            sourceX = sourceIndex & 0x0Fu;
            sourceY = sourceIndex >> 4u;
        }
        else
        {
            sourceWidth = texclut.cbw != 0u ? static_cast<uint32_t>(texclut.cbw) : 1u;
            sourceX = (static_cast<uint32_t>(texclut.cou) << 4u) + entry;
            sourceY = static_cast<uint32_t>(texclut.cov);
        }

        const uint32_t raw = ReadTextureVramUnlocked(tex0.cpsm, tex0.cbp, sourceWidth, sourceX, sourceY); 
        const uint32_t destination = (loadCsm1Suffix ? entry : destinationBase + entry) & (sixteenBit ? 0x1FFu : 0x0FFu);
        if (sixteenBit)
        {
            m_clut[destination] = static_cast<uint16_t>(raw);
        }
        else
        {
            m_clut[destination] = static_cast<uint16_t>(raw & 0xFFFFu);
            m_clut[destination + 256u] = static_cast<uint16_t>(raw >> 16u);
        }
    }
}

void GSCpuBackend::Flush()
{
    OptionalBackendLock lock(m_mutex, m_packetOwnerTag);
    FlushPendingUnlocked();
}

void GSCpuBackend::TextureFlush()
{
    OptionalBackendLock lock(m_mutex, m_packetOwnerTag);
    m_texturePageCache.Invalidate();
}

void GSCpuBackend::Sync(GSSyncReason)
{
    OptionalBackendLock lock(m_mutex, m_packetOwnerTag);
    FlushPendingUnlocked();
}

uint32_t GSCpuBackend::ReadVram(uint32_t psm, uint32_t base, uint32_t bw, uint32_t x, uint32_t y) const
{
    std::lock_guard<std::mutex> lock(m_mutex);
    const_cast<GSCpuBackend *>(this)->FlushPendingUnlocked();
    return ReadVramUnlocked(psm, base, bw, x, y);
}

uint32_t GSCpuBackend::ReadVramUnlocked(uint32_t psm, uint32_t base, uint32_t bw, uint32_t x, uint32_t y) const
{
    if (!m_vram)
        return 0u;
    return m_readVramFuncs[psm & 0x3Fu](m_vram, base, bw, x, y);
}

uint32_t GSCpuBackend::ReadTextureVramUnlocked(uint32_t psm, uint32_t base, uint32_t bw, uint32_t x, uint32_t y)
{
    if (!m_vram)
        return 0u;

    return GSMem::ReadTexture(m_texturePageCache, m_vram, psm, base, bw, x, y);
}

void GSCpuBackend::WriteVram(uint32_t psm, uint32_t base, uint32_t bw, uint32_t x, uint32_t y, uint32_t value)
{
    std::lock_guard<std::mutex> lock(m_mutex);
    FlushPendingUnlocked();
    s_vramWriteGen.fetch_add(1u, std::memory_order_release);
    WriteVramUnlocked(psm, base, bw, x, y, value);
}

void GSCpuBackend::WriteVramUnlocked(uint32_t psm, uint32_t base, uint32_t bw, uint32_t x, uint32_t y, uint32_t value)
{
    if (!m_vram)
        return;
    m_writeVramFuncs[psm & 0x3Fu](m_vram, base, bw, x, y, value);
}

void GSCpuBackend::SnapshotVram(std::vector<uint8_t> &out) const
{
    std::lock_guard<std::mutex> lock(m_mutex);
    const_cast<GSCpuBackend *>(this)->FlushPendingUnlocked();
    if (!m_vram || m_vramSize == 0u)
    {
        out.clear();
        return;
    }
    out.resize(m_vramSize);
    std::memcpy(out.data(), m_vram, m_vramSize);
}

GSTransferSnapshot GSCpuBackend::GetTransferSnapshot() const
{
    std::lock_guard<std::mutex> lock(m_mutex);
    GSTransferSnapshot result = m_transferState;
    result.localToHostPendingBytes = m_localToHostReadPos < m_localToHostBuffer.size()
                                         ? m_localToHostBuffer.size() - m_localToHostReadPos
                                         : 0u;
    return result;
}

void GSCpuBackend::DrawPrimitive(const GSPrimitiveBatch &batch)
{
    const GSDrawState &state = batch.state;
    const auto &ctx = state.context;
    PS2_IF_AGRESSIVE_LOGS({
        const uint32_t primitiveIndex = s_debugPrimitiveCount.fetch_add(1u, std::memory_order_relaxed);
        if (primitiveIndex < 64u)
        {
            std::cout << "[gs:prim] idx=" << primitiveIndex
                      << " type=" << static_cast<uint32_t>(state.prim.type)
                      << " tme=" << static_cast<uint32_t>(state.prim.tme)
                      << " abe=" << static_cast<uint32_t>(state.prim.abe)
                      << " fst=" << static_cast<uint32_t>(state.prim.fst)
                      << " ctxt=" << static_cast<uint32_t>(state.prim.ctxt)
                      << " fbp=" << ctx.frame.fbp
                      << " fbw=" << ctx.frame.fbw
                      << " psm=0x" << std::hex << static_cast<uint32_t>(ctx.frame.psm) << std::dec
                      << " tex0=("
                      << "tbp0=" << ctx.tex0.tbp0
                      << " tbw=" << static_cast<uint32_t>(ctx.tex0.tbw)
                      << " psm=0x" << std::hex << static_cast<uint32_t>(ctx.tex0.psm) << std::dec
                      << " tw=" << static_cast<uint32_t>(ctx.tex0.tw)
                      << " th=" << static_cast<uint32_t>(ctx.tex0.th)
                      << " tcc=" << static_cast<uint32_t>(ctx.tex0.tcc)
                      << " tfx=" << static_cast<uint32_t>(ctx.tex0.tfx)
                      << " cbp=" << ctx.tex0.cbp
                      << " cpsm=0x" << std::hex << static_cast<uint32_t>(ctx.tex0.cpsm) << std::dec
                      << " csm=" << static_cast<uint32_t>(ctx.tex0.csm)
                      << " csa=" << static_cast<uint32_t>(ctx.tex0.csa)
                      << ")"
                      << " texclut=("
                      << "cbw=" << static_cast<uint32_t>(state.texclut.cbw)
                      << " cou=" << static_cast<uint32_t>(state.texclut.cou)
                      << " cov=" << state.texclut.cov
                      << ")"
                      << " ofx=" << (ctx.xyoffset.ofx >> 4)
                      << " ofy=" << (ctx.xyoffset.ofy >> 4)
                      << " scissor=(" << ctx.scissor.x0
                      << "," << ctx.scissor.y0
                      << ")-(" << ctx.scissor.x1
                      << "," << ctx.scissor.y1 << ")"
                      << " test=0x" << std::hex << ctx.test
                      << " alpha=0x" << ctx.alpha
                      << std::dec
                      << " v0=(" << batch.vertices[0].x << "," << batch.vertices[0].y << ")"
                      << " uv0=(" << (batch.vertices[0].u >> 4) << "," << (batch.vertices[0].v >> 4) << ")"
                      << " stq0=(" << batch.vertices[0].s << "," << batch.vertices[0].t << "," << batch.vertices[0].q << ")"
                      << " v1=(" << batch.vertices[1].x << "," << batch.vertices[1].y << ")"
                      << " uv1=(" << (batch.vertices[1].u >> 4) << "," << (batch.vertices[1].v >> 4) << ")"
                      << " stq1=(" << batch.vertices[1].s << "," << batch.vertices[1].t << "," << batch.vertices[1].q << ")"
                      << " v2=(" << batch.vertices[2].x << "," << batch.vertices[2].y << ")"
                      << " uv2=(" << (batch.vertices[2].u >> 4) << "," << (batch.vertices[2].v >> 4) << ")"
                      << " stq2=(" << batch.vertices[2].s << "," << batch.vertices[2].t << "," << batch.vertices[2].q << ")"
                      << " rgba0=(" << static_cast<uint32_t>(batch.vertices[0].r) << ","
                      << static_cast<uint32_t>(batch.vertices[0].g) << ","
                      << static_cast<uint32_t>(batch.vertices[0].b) << ","
                      << static_cast<uint32_t>(batch.vertices[0].a) << ")"
                      << " rgba1=(" << static_cast<uint32_t>(batch.vertices[1].r) << ","
                      << static_cast<uint32_t>(batch.vertices[1].g) << ","
                      << static_cast<uint32_t>(batch.vertices[1].b) << ","
                      << static_cast<uint32_t>(batch.vertices[1].a) << ")"
                      << " rgba2=(" << static_cast<uint32_t>(batch.vertices[2].r) << ","
                      << static_cast<uint32_t>(batch.vertices[2].g) << ","
                      << static_cast<uint32_t>(batch.vertices[2].b) << ","
                      << static_cast<uint32_t>(batch.vertices[2].a) << ")"
                      << std::endl;
        }
    });

    PS2_IF_AGRESSIVE_LOGS({
        if ((state.prim.ctxt != 0u || ctx.frame.fbp == 150u) &&
            s_debugContext1PrimitiveCount.fetch_add(1u, std::memory_order_relaxed) < 32u)
        {
            std::cout << "[gs:copy-prim]"
                      << " type=" << static_cast<uint32_t>(state.prim.type)
                      << " tme=" << static_cast<uint32_t>(state.prim.tme)
                      << " abe=" << static_cast<uint32_t>(state.prim.abe)
                      << " fst=" << static_cast<uint32_t>(state.prim.fst)
                      << " ctxt=" << static_cast<uint32_t>(state.prim.ctxt)
                      << " fbp=" << ctx.frame.fbp
                      << " fbw=" << ctx.frame.fbw
                      << " psm=0x" << std::hex << static_cast<uint32_t>(ctx.frame.psm) << std::dec
                      << " tex0=("
                      << "tbp0=" << ctx.tex0.tbp0
                      << " tbw=" << static_cast<uint32_t>(ctx.tex0.tbw)
                      << " psm=0x" << std::hex << static_cast<uint32_t>(ctx.tex0.psm) << std::dec
                      << " tcc=" << static_cast<uint32_t>(ctx.tex0.tcc)
                      << " tfx=" << static_cast<uint32_t>(ctx.tex0.tfx)
                      << " cbp=" << ctx.tex0.cbp
                      << " cpsm=0x" << std::hex << static_cast<uint32_t>(ctx.tex0.cpsm) << std::dec
                      << " csm=" << static_cast<uint32_t>(ctx.tex0.csm)
                      << " csa=" << static_cast<uint32_t>(ctx.tex0.csa)
                      << ")"
                      << " texclut=("
                      << "cbw=" << static_cast<uint32_t>(state.texclut.cbw)
                      << " cou=" << static_cast<uint32_t>(state.texclut.cou)
                      << " cov=" << state.texclut.cov
                      << ")"
                      << " ofx=" << (ctx.xyoffset.ofx >> 4)
                      << " ofy=" << (ctx.xyoffset.ofy >> 4)
                      << " scissor=(" << ctx.scissor.x0
                      << "," << ctx.scissor.y0
                      << ")-(" << ctx.scissor.x1
                      << "," << ctx.scissor.y1 << ")"
                      << " test=0x" << std::hex << ctx.test
                      << " alpha=0x" << ctx.alpha
                      << std::dec << std::endl;
        }
    });

    if ((isFourBitIndexedPsm(state.context.tex0.psm) || isEightBitIndexedPsm(state.context.tex0.psm)) && m_clutDirty)
    {
        LoadClutUnlocked(state.context.tex0, state.texclut);
        m_clutDirty = false;
        static int s_drawClutDebugCount = 0;
        if (s_drawClutDebugCount < 8)
        {
            ++s_drawClutDebugCount;
            std::cout << "[gs:draw-clut] cbp=" << state.context.tex0.cbp << " entries=";
            for (int i = 0; i < 8; ++i)
            {
                std::cout << " " << std::hex << m_clut[i];
            }
            std::cout << std::dec << std::endl;
        }
    }

    switch (state.prim.type)
    {
    case GS_PRIM_SPRITE:
        DrawSprite(batch);
        break;
    case GS_PRIM_TRIANGLE:
    case GS_PRIM_TRISTRIP:
    case GS_PRIM_TRIFAN:
        DrawTriangle(batch);
        break;
    case GS_PRIM_LINE:
    case GS_PRIM_LINESTRIP:
        DrawLine(batch);
        break;
    case GS_PRIM_POINT:
    {
        const GSVertex &v = batch.vertices[0];
        const auto &ctx = state.context;
        int px = static_cast<int>(v.x) - (ctx.xyoffset.ofx >> 4);
        int py = static_cast<int>(v.y) - (ctx.xyoffset.ofy >> 4);
        WritePixel(state, px, py, static_cast<u32>(v.z), v.r, v.g, v.b, v.a, v.fog);
        break;
    }
    default:
        break;
    }
}

void GSCpuBackend::WritePixel(const GSDrawState &state, int x, int y, int z, uint8_t r, uint8_t g, uint8_t b, uint8_t a, uint8_t fog)
{
    ++t_batchPixels;
    const auto &ctx = state.context;
    if (x < ctx.scissor.x0 || x > ctx.scissor.x1 || y < ctx.scissor.y0 || y > ctx.scissor.y1)
        return;

    if (state.prim.fge)
    {
        const uint32_t inverseFog = 255u - fog;
        auto applyFog = [&](uint8_t input, uint8_t fogColor) -> uint8_t
        {
            return static_cast<uint8_t>(((static_cast<uint32_t>(fog) * input) >> 8) + ((inverseFog * fogColor) >> 8));
        };

        r = applyFog(r, state.fogR);
        g = applyFog(g, state.fogG);
        b = applyFog(b, state.fogB);
    }

    const u32 fbp = GSInternal::framePageBaseToBlock(ctx.frame.fbp);
    const u32 fbw = std::max<u32>(ctx.frame.fbw, 1u);
    const u32 fpsm = ctx.frame.psm;
    const u32 zbp = GSInternal::framePageBaseToBlock(ctx.zbuf.zbp);
    const u32 zpsm = ctx.zbuf.psm;

    const PixelWriteMask writeMask = classifyAlphaTest(ctx.test, a, static_cast<uint8_t>(fpsm));
    if (!writeMask.writesAnything())
    {
        return;
    }

    const uint32_t ztestMethod = static_cast<uint32_t>((ctx.test >> 17) & 3u);
    const bool alphaBlendEnabled = state.prim.abe;
    const bool preserveDestinationAlpha = writeMask.writeRgb && !writeMask.writeAlpha && fpsm == GS_PSM_CT32;
    const bool destinationAlphaTestNeedsRead = ((ctx.test >> 14) & 0x1u) != 0u && (fpsm == GS_PSM_CT32 || fpsm == GS_PSM_CT16 || fpsm == GS_PSM_CT16S);

    // small optimization, avoid reading the framebuffer for simple draws
    // TODO: only one address lookup for rmw
    const bool frmw = destinationAlphaTestNeedsRead || (writeMask.writesFramebuffer() && ((ctx.frame.fbmsk != 0) || alphaBlendEnabled || preserveDestinationAlpha));

    u32 rawFramebufferPixel = 0;
    u32 fbrgba = 0;
    if (frmw)
    {
        rawFramebufferPixel = ReadVramUnlocked(fpsm, fbp, fbw, x, y);
        fbrgba = rawFramebufferPixel;

        if (bitsPerPixel(fpsm) == 16)
        {
            fbrgba = Rgba5551ToRgba8888(fbrgba);
        }
        else if (fpsm == GS_PSM_CT24)
        {
            // The GS supplies 0x80 as destination alpha for RGB24 blending.
            fbrgba |= 0x80000000u;
        }
    }

    if (!passesDestinationAlphaTest(ctx.test, static_cast<uint8_t>(fpsm), rawFramebufferPixel))
    {
        return;
    }

    bool zpass = false;
    uint32_t storedZ = 0u;
    switch (ztestMethod)
    {
    case 0:
        zpass = false;
        break;
    case 1:
        zpass = true;
        break;
    case 2:
        storedZ = ReadVramUnlocked(zpsm, zbp, fbw, x, y);
        zpass = static_cast<uint32_t>(z) >= storedZ;
        break;
    case 3:
        storedZ = ReadVramUnlocked(zpsm, zbp, fbw, x, y);
        zpass = static_cast<uint32_t>(z) > storedZ;
        break;
    }

    if (!zpass)
    {
        return;
    }

    if (writeMask.writesFramebuffer())
    {
        const u8 srcR = r;
        const u8 srcG = g;
        const u8 srcB = b;

        if (state.prim.abe)
        {
            uint8_t dr = fbrgba & 0xFF;
            uint8_t dg = (fbrgba >> 8) & 0xFF;
            uint8_t db = (fbrgba >> 16) & 0xFF;
            uint8_t da = (fbrgba >> 24) & 0xFF;

            // PABE disables alpha blending when the source alpha MSB is clear.
            if (!(state.pabe && (a & 0x80u) == 0u))
            {
                uint64_t alphaReg = ctx.alpha;
                uint8_t asel = alphaReg & 3;
                uint8_t bsel = (alphaReg >> 2) & 3;
                uint8_t csel = (alphaReg >> 4) & 3;
                uint8_t dsel = (alphaReg >> 6) & 3;
                uint8_t fix = static_cast<uint8_t>((alphaReg >> 32) & 0xFF);

                auto pickRGB = [&](uint8_t sel, int cs, int cd) -> int
                {
                    if (sel == 0)
                        return cs;
                    if (sel == 1)
                        return cd;
                    return 0;
                };
                int cAlpha = (csel == 0) ? a : (csel == 1) ? da
                                                           : fix;

                r = clampU8(((pickRGB(asel, r, dr) - pickRGB(bsel, r, dr)) * cAlpha >> 7) + pickRGB(dsel, r, dr));
                g = clampU8(((pickRGB(asel, g, dg) - pickRGB(bsel, g, dg)) * cAlpha >> 7) + pickRGB(dsel, g, dg));
                b = clampU8(((pickRGB(asel, b, db) - pickRGB(bsel, b, db)) * cAlpha >> 7) + pickRGB(dsel, b, db));
            }
            else
            {
                r = srcR;
                g = srcG;
                b = srcB;
            }
        }

        if (writeMask.writeAlpha && (ctx.fba & 0x1ull) != 0ull && ctx.frame.psm != GS_PSM_CT24)
        {
            a = static_cast<uint8_t>(a | 0x80u);
        }

        u32 pixel = pack32(r, g, b, a);

        if (ctx.frame.fbmsk != 0)
        {
            pixel = (pixel & ~ctx.frame.fbmsk) | (fbrgba & ctx.frame.fbmsk);
        }

        if (preserveDestinationAlpha)
        {
            pixel = (pixel & 0x00FFFFFFu) | (fbrgba & 0xFF000000u);
        }

        // format conversion
        if (bitsPerPixel(fpsm) == 16)
        {
            pixel = Rgba8888ToRgba5551(pixel);
        }

        WriteVramUnlocked(fpsm, fbp, fbw, x, y, pixel);
    }

    if (writeMask.writeDepth && !ctx.zbuf.zmask)
    {
        WriteVramUnlocked(zpsm, zbp, fbw, x, y, z);
    }
}

uint32_t GSCpuBackend::LookupCLUT(const GSDrawState &state,
                                  uint8_t index,
                                  uint8_t cpsm,
                                  uint8_t csm,
                                  uint8_t csa,
                                  uint8_t sourcePsm)
{
    const bool sixteenBit = cpsm == GS_PSM_CT16 || cpsm == GS_PSM_CT16S;
    const uint32_t csaMask = sixteenBit ? 0x1Fu : 0x0Fu;
    const uint32_t clutBase = (static_cast<uint32_t>(csa) & csaMask) << 4u;
    const uint32_t sourceIndex = isFourBitIndexedPsm(sourcePsm)
                                     ? (static_cast<uint32_t>(index) & 0x0Fu)
                                     : static_cast<uint32_t>(index);

    uint32_t clutIndex = (clutBase + sourceIndex) & (sixteenBit ? 0x1FFu : 0x0FFu);
    if (!sixteenBit && csm == 0u && isEightBitIndexedPsm(sourcePsm))
    {
        const uint32_t block = std::min((sourceIndex & 0xF0u) + clutBase, 240u);
        clutIndex = block + (sourceIndex & 0x0Fu);
    }

    switch (cpsm)
    {
    case GS_PSM_CT32:
    {
        const uint32_t raw = static_cast<uint32_t>(m_clut[clutIndex]) | (static_cast<uint32_t>(m_clut[clutIndex + 256u]) << 16u);
        return applyTexa(state.texa, cpsm, raw);
    }
    case GS_PSM_CT24:
    {
        const uint32_t raw = static_cast<uint32_t>(m_clut[clutIndex]) | (static_cast<uint32_t>(m_clut[clutIndex + 256u]) << 16u);
        return applyTexa(state.texa, cpsm, raw & 0x00FFFFFFu);
    }
    case GS_PSM_CT16:
    case GS_PSM_CT16S:
        return applyTexa(state.texa, cpsm, Rgba5551ToRgba8888(m_clut[clutIndex]));
    default:
        break;
    }

    return 0xFFFF00FFu;
}

uint32_t GSCpuBackend::SampleTexture(const GSDrawState &state, float s, float t, float q, uint16_t u, uint16_t v)
{
    const auto &ctx = state.context;
    const auto &tex = ctx.tex0;

    const int texW = state.textureWidth;
    const int texH = state.textureHeight;
    const uint64_t clamp = ctx.clamp;
    const uint8_t wrapU = static_cast<uint8_t>(clamp & 0x3u);
    const uint8_t wrapV = static_cast<uint8_t>((clamp >> 2) & 0x3u);
    const uint16_t minU = static_cast<uint16_t>((clamp >> 4) & 0x3FFu);
    const uint16_t maxU = static_cast<uint16_t>((clamp >> 14) & 0x3FFu);
    const uint16_t minV = static_cast<uint16_t>((clamp >> 24) & 0x3FFu);
    const uint16_t maxV = static_cast<uint16_t>((clamp >> 34) & 0x3FFu);

    float texUf, texVf;
    if (state.prim.fst)
    {
        texUf = static_cast<float>(u) / 16.0f;
        texVf = static_cast<float>(v) / 16.0f;
    }
    else
    {
        const float invQ = 1.0f / fabsQ(q);
        texUf = s * invQ * static_cast<float>(texW);
        texVf = t * invQ * static_cast<float>(texH);
    }

    auto samplePoint = [&](int sampleU, int sampleV) -> uint32_t
    {
        sampleU = wrapTextureCoordinate(sampleU, texW, wrapU, minU, maxU);
        sampleV = wrapTextureCoordinate(sampleV, texH, wrapV, minV, maxV);

        u32 out = ReadTextureVramUnlocked(tex.psm, tex.tbp0, tex.tbw, sampleU, sampleV);

        switch (tex.psm)
        {
        case GS_PSM_CT32:
        case GS_PSM_Z32:
        case GS_PSM_CT24:
        case GS_PSM_Z24:
            return applyTexa(state.texa, tex.psm, out);
        case GS_PSM_CT16:
        case GS_PSM_CT16S:
        case GS_PSM_Z16:
        case GS_PSM_Z16S:
            return applyTexa(state.texa, tex.psm, Rgba5551ToRgba8888(out));
        case GS_PSM_T8:
        case GS_PSM_T8H:
        case GS_PSM_T4:
        case GS_PSM_T4HL:
        case GS_PSM_T4HH:
            return LookupCLUT(state, static_cast<u8>(out), tex.cpsm, tex.csm, tex.csa, tex.psm);
        }

        return 0xFFFF00FFu;
    };

    if (!state.linearFilter)
    {
        return samplePoint(static_cast<int>(texUf), static_cast<int>(texVf));
    }

    const float sampleU = texUf - 0.5f;
    const float sampleV = texVf - 0.5f;
    const int u0 = static_cast<int>(std::floor(sampleU));
    const int v0 = static_cast<int>(std::floor(sampleV));
    const int u1 = u0 + 1;
    const int v1 = v0 + 1;
    const float fx = sampleU - static_cast<float>(u0);
    const float fy = sampleV - static_cast<float>(v0);

    const uint32_t c00 = samplePoint(u0, v0);
    const uint32_t c10 = samplePoint(u1, v0);
    const uint32_t c01 = samplePoint(u0, v1);
    const uint32_t c11 = samplePoint(u1, v1);

    const uint8_t r = lerpChannel(static_cast<uint8_t>(c00 & 0xFFu),
                                  static_cast<uint8_t>(c10 & 0xFFu),
                                  static_cast<uint8_t>(c01 & 0xFFu),
                                  static_cast<uint8_t>(c11 & 0xFFu),
                                  fx, fy);
    const uint8_t g = lerpChannel(static_cast<uint8_t>((c00 >> 8) & 0xFFu),
                                  static_cast<uint8_t>((c10 >> 8) & 0xFFu),
                                  static_cast<uint8_t>((c01 >> 8) & 0xFFu),
                                  static_cast<uint8_t>((c11 >> 8) & 0xFFu),
                                  fx, fy);
    const uint8_t b = lerpChannel(static_cast<uint8_t>((c00 >> 16) & 0xFFu),
                                  static_cast<uint8_t>((c10 >> 16) & 0xFFu),
                                  static_cast<uint8_t>((c01 >> 16) & 0xFFu),
                                  static_cast<uint8_t>((c11 >> 16) & 0xFFu),
                                  fx, fy);
    const uint8_t a = lerpChannel(static_cast<uint8_t>((c00 >> 24) & 0xFFu),
                                  static_cast<uint8_t>((c10 >> 24) & 0xFFu),
                                  static_cast<uint8_t>((c01 >> 24) & 0xFFu),
                                  static_cast<uint8_t>((c11 >> 24) & 0xFFu),
                                  fx, fy);

    return static_cast<uint32_t>(r) |
           (static_cast<uint32_t>(g) << 8) |
           (static_cast<uint32_t>(b) << 16) |
           (static_cast<uint32_t>(a) << 24);
}

namespace
{
    inline uint32_t readTexelFast(const uint8_t *vram,
                                  const uint32_t *clut,
                                  const GSTexaReg &texa,
                                  uint8_t tpsm,
                                  uint32_t tbp0,
                                  uint32_t tbw,
                                  uint32_t su,
                                  uint32_t sv)
    {
        switch (tpsm)
        {
        case GS_PSM_T8:
            return clut[vram[addrPSMT8Fast(tbp0, tbw, su, sv)]];
        case GS_PSM_T4:
        {
            const uint32_t nibbleAddr = addrPSMT4NibbleFast(tbp0, tbw, su, sv);
            const uint8_t packed = vram[(nibbleAddr >> 1u) & kVramMask8];
            return clut[(packed >> ((nibbleAddr & 1u) * 4u)) & 0x0Fu];
        }
        case GS_PSM_CT32:
            return read32At(vram, addrPSMCT32Fast(tbp0, tbw, su, sv));
        case GS_PSM_CT24:
            return applyTexa(texa, GS_PSM_CT24, read32At(vram, addrPSMCT32Fast(tbp0, tbw, su, sv)) & 0x00FFFFFFu);
        case GS_PSM_T8H:
            return clut[vram[(addrPSMCT32Fast(tbp0, tbw, su, sv) + 3u) & kVramMask8]];
        case GS_PSM_T4HL:
            return clut[vram[(addrPSMCT32Fast(tbp0, tbw, su, sv) + 3u) & kVramMask8] & 0x0Fu];
        case GS_PSM_T4HH:
            return clut[(vram[(addrPSMCT32Fast(tbp0, tbw, su, sv) + 3u) & kVramMask8] >> 4u) & 0x0Fu];
        case GS_PSM_CT16:
        {
            const uint32_t byteAddr = GSPSMCT16::addrPSMCT16(tbp0, tbw, su, sv) & static_cast<uint32_t>(GSMem::MEMORY_SIZE - 2u);
            uint16_t v = 0u;
            std::memcpy(&v, vram + byteAddr, 2u);
            return applyTexa(texa, GS_PSM_CT16, Rgba5551ToRgba8888(v));
        }
        case GS_PSM_CT16S:
        {
            const uint32_t byteAddr = GSPSMCT16::addrPSMCT16S(tbp0, tbw, su, sv) & static_cast<uint32_t>(GSMem::MEMORY_SIZE - 2u);
            uint16_t v = 0u;
            std::memcpy(&v, vram + byteAddr, 2u);
            return applyTexa(texa, GS_PSM_CT16S, Rgba5551ToRgba8888(v));
        }
        case GS_PSM_Z32:
            return read32At(vram, addrPSMZ32Fast(tbp0, tbw, su, sv));
        case GS_PSM_Z24:
            return read32At(vram, addrPSMZ32Fast(tbp0, tbw, su, sv)) & 0x00FFFFFFu;
        default:
            return 0xFFFF00FFu;
        }
    }

    inline uint32_t sampleTextureFast(const GSDrawState &state,
                                      const uint8_t *vram,
                                      const uint32_t *clut,
                                      float s,
                                      float t,
                                      float q,
                                      uint16_t u,
                                      uint16_t v)
    {
        const auto &ctx = state.context;
        const auto &tex = ctx.tex0;
        const int texW = state.textureWidth;
        const int texH = state.textureHeight;
        const uint64_t clamp = ctx.clamp;
        const uint8_t wrapU = static_cast<uint8_t>(clamp & 0x3u);
        const uint8_t wrapV = static_cast<uint8_t>((clamp >> 2) & 0x3u);
        const uint16_t minU = static_cast<uint16_t>((clamp >> 4) & 0x3FFu);
        const uint16_t maxU = static_cast<uint16_t>((clamp >> 14) & 0x3FFu);
        const uint16_t minV = static_cast<uint16_t>((clamp >> 24) & 0x3FFu);
        const uint16_t maxV = static_cast<uint16_t>((clamp >> 34) & 0x3FFu);
        const uint8_t tpsm = tex.psm;
        const uint32_t tbp0 = tex.tbp0;
        const uint32_t tbw = tex.tbw;

        float texUf, texVf;
        if (state.prim.fst)
        {
            texUf = static_cast<float>(u) * (1.0f / 16.0f);
            texVf = static_cast<float>(v) * (1.0f / 16.0f);
        }
        else
        {
            const float invQ = 1.0f / fabsQ(q);
            texUf = s * invQ * static_cast<float>(texW);
            texVf = t * invQ * static_cast<float>(texH);
        }

        if (!state.linearFilter)
        {
            const int su = wrapTextureCoordinate(static_cast<int>(texUf), texW, wrapU, minU, maxU);
            const int sv = wrapTextureCoordinate(static_cast<int>(texVf), texH, wrapV, minV, maxV);
            return readTexelFast(vram, clut, state.texa, tpsm, tbp0, tbw,
                                 static_cast<uint32_t>(su), static_cast<uint32_t>(sv));
        }

        const float sampleU = texUf - 0.5f;
        const float sampleV = texVf - 0.5f;
        uint32_t fx = 0u, fy = 0u;
        const int u0 = fastFloor256(sampleU, fx);
        const int v0 = fastFloor256(sampleV, fy);
        const int u1 = u0 + 1;
        const int v1 = v0 + 1;

        if (wrapU == 0u && wrapV == 0u)
        {
            const uint32_t maskU = static_cast<uint32_t>(texW - 1);
            const uint32_t maskV = static_cast<uint32_t>(texH - 1);
            const uint32_t su0 = static_cast<uint32_t>(u0) & maskU;
            const uint32_t su1 = static_cast<uint32_t>(u1) & maskU;
            const uint32_t sv0 = static_cast<uint32_t>(v0) & maskV;
            const uint32_t sv1 = static_cast<uint32_t>(v1) & maskV;
            const uint32_t c00 = readTexelFast(vram, clut, state.texa, tpsm, tbp0, tbw, su0, sv0);
            const uint32_t c10 = readTexelFast(vram, clut, state.texa, tpsm, tbp0, tbw, su1, sv0);
            const uint32_t c01 = readTexelFast(vram, clut, state.texa, tpsm, tbp0, tbw, su0, sv1);
            const uint32_t c11 = readTexelFast(vram, clut, state.texa, tpsm, tbp0, tbw, su1, sv1);
            return swarBilinear(c00, c10, c01, c11, fx, fy);
        }

        const uint32_t su0 = static_cast<uint32_t>(wrapTextureCoordinate(u0, texW, wrapU, minU, maxU));
        const uint32_t su1 = static_cast<uint32_t>(wrapTextureCoordinate(u1, texW, wrapU, minU, maxU));
        const uint32_t sv0 = static_cast<uint32_t>(wrapTextureCoordinate(v0, texH, wrapV, minV, maxV));
        const uint32_t sv1 = static_cast<uint32_t>(wrapTextureCoordinate(v1, texH, wrapV, minV, maxV));
        const uint32_t c00 = readTexelFast(vram, clut, state.texa, tpsm, tbp0, tbw, su0, sv0);
        const uint32_t c10 = readTexelFast(vram, clut, state.texa, tpsm, tbp0, tbw, su1, sv0);
        const uint32_t c01 = readTexelFast(vram, clut, state.texa, tpsm, tbp0, tbw, su0, sv1);
        const uint32_t c11 = readTexelFast(vram, clut, state.texa, tpsm, tbp0, tbw, su1, sv1);
        return swarBilinear(c00, c10, c01, c11, fx, fy);
    }
}

void GSCpuBackend::DrawPrimitiveStrip(const GSPrimitiveBatch &batch,
                                      const uint32_t *clut,
                                      int stripY0,
                                      int stripY1,
                                      uint32_t &outPixels)
{
    const GSDrawState &state = batch.state;
    switch (state.prim.type)
    {
    case GS_PRIM_SPRITE:
        DrawSpriteStrip(batch, clut, stripY0, stripY1, outPixels);
        break;
    case GS_PRIM_TRIANGLE:
    case GS_PRIM_TRISTRIP:
    case GS_PRIM_TRIFAN:
        DrawTriangleStrip(batch, clut, stripY0, stripY1, outPixels);
        break;
    case GS_PRIM_LINE:
    case GS_PRIM_LINESTRIP:
        DrawLineStrip(batch, stripY0, stripY1, outPixels);
        break;
    case GS_PRIM_POINT:
    {
        const GSVertex &v = batch.vertices[0];
        const auto &ctx = state.context;
        int px = static_cast<int>(v.x) - (ctx.xyoffset.ofx >> 4);
        int py = static_cast<int>(v.y) - (ctx.xyoffset.ofy >> 4);
        if (py >= stripY0 && py <= stripY1)
        {
            ++outPixels;
            WritePixel(state, px, py, static_cast<int>(v.z), v.r, v.g, v.b, v.a, v.fog);
        }
        break;
    }
    default:
        break;
    }
}

void GSCpuBackend::DrawSpriteStrip(const GSPrimitiveBatch &batch,
                                   const uint32_t *clut,
                                   int stripY0,
                                   int stripY1,
                                   uint32_t &outPixels)
{
    const GSDrawState &state = batch.state;
    const GSVertex &v0 = batch.vertices[0];
    const GSVertex &v1 = batch.vertices[1];
    const auto &ctx = state.context;

    const int ofx = ctx.xyoffset.ofx >> 4;
    const int ofy = ctx.xyoffset.ofy >> 4;

    int x0 = static_cast<int>(v0.x) - ofx;
    int y0 = static_cast<int>(v0.y) - ofy;
    int x1 = static_cast<int>(v1.x) - ofx;
    int y1 = static_cast<int>(v1.y) - ofy;
    const u32 z1 = static_cast<u32>(v1.z);

    if (x0 > x1)
        std::swap(x0, x1);
    if (y0 > y1)
        std::swap(y0, y1);

    const int unclippedX0 = x0;
    const int unclippedY0 = y0;
    const int spanX = std::max(1, x1 - x0);
    const int spanY = std::max(1, y1 - y0);
    const int unclippedX1 = unclippedX0 + spanX - 1;
    const int unclippedY1 = unclippedY0 + spanY - 1;

    if (unclippedX1 < ctx.scissor.x0 || unclippedX0 > ctx.scissor.x1 ||
        unclippedY1 < ctx.scissor.y0 || unclippedY0 > ctx.scissor.y1)
        return;

    const int drawX0 = clampInt(unclippedX0, ctx.scissor.x0, ctx.scissor.x1);
    const int drawY0 = std::max(clampInt(unclippedY0, ctx.scissor.y0, ctx.scissor.y1), stripY0);
    const int drawX1 = clampInt(unclippedX1, ctx.scissor.x0, ctx.scissor.x1);
    const int drawY1 = std::min(clampInt(unclippedY1, ctx.scissor.y0, ctx.scissor.y1), stripY1);
    if (drawX0 > drawX1 || drawY0 > drawY1)
        return;

    const uint8_t vr = v1.r, vg = v1.g, vb = v1.b, va = v1.a;
    const bool tme = state.prim.tme;
    const bool fst = state.prim.fst;
    const auto &tex = ctx.tex0;
    const int texW = state.textureWidth;
    const int texH = state.textureHeight;

    float u0f = 0.0f, v0f = 0.0f, u1f = 0.0f, v1f = 0.0f;
    float invSpriteW = 1.0f, invSpriteH = 1.0f;
    float invTexW = 1.0f, invTexH = 1.0f;
    if (tme)
    {
        if (fst)
        {
            u0f = static_cast<float>(v0.u >> 4);
            v0f = static_cast<float>(v0.v >> 4);
            u1f = static_cast<float>(v1.u >> 4);
            v1f = static_cast<float>(v1.v >> 4);
        }
        else
        {
            const float q0 = fabsQ(v0.q);
            const float q1 = fabsQ(v1.q);
            u0f = (v0.s / q0) * static_cast<float>(texW);
            v0f = (v0.t / q0) * static_cast<float>(texH);
            u1f = (v1.s / q1) * static_cast<float>(texW);
            v1f = (v1.t / q1) * static_cast<float>(texH);
        }
        invSpriteW = 1.0f / std::max(1.0f, static_cast<float>(spanX));
        invSpriteH = 1.0f / std::max(1.0f, static_cast<float>(spanY));
        invTexW = 1.0f / static_cast<float>(std::max(1, texW));
        invTexH = 1.0f / static_cast<float>(std::max(1, texH));
    }

    const u32 fbp = GSInternal::framePageBaseToBlock(ctx.frame.fbp);
    const u32 fbw = std::max<u32>(ctx.frame.fbw, 1u);
    const u32 fpsm = ctx.frame.psm;
    const bool fbIs32or24 = (fpsm == GS_PSM_CT32 || fpsm == GS_PSM_CT24);
    const bool fbIs16 = (fpsm == GS_PSM_CT16 || fpsm == GS_PSM_CT16S);
    const u32 zbp = GSInternal::framePageBaseToBlock(ctx.zbuf.zbp);
    const u32 zpsm = ctx.zbuf.psm;
    const bool zIs32or24 = (zpsm == GS_PSM_Z32 || zpsm == GS_PSM_Z24);
    const bool zIs16 = (zpsm == GS_PSM_Z16 || zpsm == GS_PSM_Z16S);
    const bool zIs16S = (zpsm == GS_PSM_Z16S);
    const uint32_t ztestMethod = static_cast<uint32_t>((ctx.test >> 17) & 3u);
    const bool alphaTestEnabled = (ctx.test & 0x1u) != 0u;
    const uint8_t atst = static_cast<uint8_t>((ctx.test >> 1) & 0x7u);
    const bool alphaTestAlways = !alphaTestEnabled || (atst == 1u);
    const bool dateEnabled = ((ctx.test >> 14) & 0x1u) != 0u;
    const bool dateApplicable = dateEnabled && (fpsm == GS_PSM_CT32 || fpsm == GS_PSM_CT16 || fpsm == GS_PSM_CT16S);
    const bool alphaBlendEnabled = state.prim.abe;
    const bool pabe = state.pabe;
    const uint64_t alphaReg = ctx.alpha;
    const uint8_t asel = static_cast<uint8_t>(alphaReg & 3u);
    const uint8_t bsel = static_cast<uint8_t>((alphaReg >> 2u) & 3u);
    const uint8_t csel = static_cast<uint8_t>((alphaReg >> 4u) & 3u);
    const uint8_t dsel = static_cast<uint8_t>((alphaReg >> 6u) & 3u);
    const uint8_t fix = static_cast<uint8_t>((alphaReg >> 32u) & 0xFFu);
    const uint32_t fbmsk = ctx.frame.fbmsk;
    const bool zWriteEnabled = !ctx.zbuf.zmask;
    const bool fbaSet = (ctx.fba & 0x1ull) != 0ull && fpsm != GS_PSM_CT24;
    const bool fge = state.prim.fge;

    if (!tme && fbIs32or24 && alphaTestAlways && !dateEnabled && !fge && !fbaSet && fbmsk == 0u &&
        !alphaBlendEnabled && ztestMethod == 1u && (!zWriteEnabled || zIs32or24 || zIs16))
    {
        const u32 solidPixel = pack32(vr, vg, vb, va);
        const bool fb32 = (fpsm == GS_PSM_CT32);
        const bool z32 = (zpsm == GS_PSM_Z32);
        const bool writeZ32 = zWriteEnabled && zIs32or24;
        const bool writeZ16 = zWriteEnabled && zIs16;
        uint32_t localPx = 0u;
        for (int y = drawY0; y <= drawY1; ++y)
        {
            const uint32_t uy = static_cast<uint32_t>(y);
            const RowAddr32 fbRow = RowAddr32::makeCT32(fbp, fbw, uy);
            const RowAddr32 zRow = writeZ32 ? RowAddr32::makeZ32(zbp, fbw, uy) : RowAddr32{};
            const RowAddr16 zRow16 = writeZ16 ? RowAddr16::makeZ16(zbp, fbw, uy, zIs16S) : RowAddr16{};
            for (int x = drawX0; x <= drawX1; ++x)
            {
                const uint32_t ux = static_cast<uint32_t>(x);
                const u32 fbAddr = fbRow.addrAtX(ux);
                if (fb32)
                    write32At(m_vram, fbAddr, solidPixel);
                else
                    write32At(m_vram, fbAddr, (read32At(m_vram, fbAddr) & 0xFF000000u) | (solidPixel & 0x00FFFFFFu));
                if (writeZ32)
                {
                    const u32 zAddr = zRow.addrAtX(ux);
                    if (z32)
                        write32At(m_vram, zAddr, z1);
                    else
                        write32At(m_vram, zAddr, (read32At(m_vram, zAddr) & 0xFF000000u) | (z1 & 0x00FFFFFFu));
                }
                else if (writeZ16)
                {
                    write16At(m_vram, zRow16.addrAtX(ux), static_cast<uint16_t>(z1));
                }
            }
            localPx += static_cast<uint32_t>(drawX1 - drawX0 + 1);
        }
        outPixels += localPx;
        s_sprFastPx.fetch_add(localPx, std::memory_order_relaxed);
        return;
    }

    const bool ate = alphaTestEnabled;
    const uint8_t afail = static_cast<uint8_t>((ctx.test >> 12u) & 3u);
    const uint8_t aref = static_cast<uint8_t>((ctx.test >> 4u) & 0xFFu);
    const uint8_t wms = static_cast<uint8_t>(ctx.clamp & 3u);
    const uint8_t wmt = static_cast<uint8_t>((ctx.clamp >> 2u) & 3u);
    const bool fastSprTex =
        (tex.psm == GS_PSM_T8 && clut != nullptr) ||
        (tex.psm == GS_PSM_T4 && clut != nullptr) ||
        (tex.psm == GS_PSM_CT32);
    const bool fastSprAlphaTest = alphaTestAlways || (ate && afail == 0u && (atst == 5u || atst == 6u || atst == 7u));
    const bool fastSprBlend = !alphaBlendEnabled || (!pabe && asel == 0u && (bsel == 1u || bsel == 2u) && csel == 0u && dsel == 1u);
    if (tme && fpsm == GS_PSM_CT32 && fastSprTex && (wms <= 1u && wmt <= 1u) && tex.tfx <= 1u &&
        !dateEnabled && !fge && !fbaSet && (fbmsk == 0u || fbmsk == 0xFF000000u) &&
        ztestMethod == 1u && fastSprAlphaTest && fastSprBlend && (!zWriteEnabled || zIs32or24 || zIs16))
    {
        const uint32_t tbp0 = tex.tbp0;
        const uint32_t tbw = tex.tbw;
        const uint8_t tpsm = tex.psm;
        const int texWm1 = texW - 1;
        const int texHm1 = texH - 1;
        const uint32_t maskU = static_cast<uint32_t>(texWm1);
        const uint32_t maskV = static_cast<uint32_t>(texHm1);
        const bool clampU = (wms == 1u);
        const bool clampV = (wmt == 1u);
        const bool lin = state.linearFilter;
        const bool isModulate = (tex.tfx == 0u);
        const bool tcc = tex.tcc != 0u;
        const bool keepDstAlpha = (fbmsk == 0xFF000000u);
        const bool writeZ32 = zWriteEnabled && zIs32or24;
        const bool writeZ16 = zWriteEnabled && zIs16;
        const bool z32 = (zpsm == GS_PSM_Z32);
        const float duDx = (u1f - u0f) * invSpriteW;
        const float uStart = u0f + (static_cast<float>(drawX0 - unclippedX0) + 0.5f) * duDx;

        uint32_t localPx = 0u;
        auto runSpr = [&](auto linFlag, auto psmVal)
        {
            constexpr bool kLin = decltype(linFlag)::value;
            constexpr uint8_t kPsm = decltype(psmVal)::value;
            for (int y = drawY0; y <= drawY1; ++y)
            {
                const uint32_t uy = static_cast<uint32_t>(y);
                const RowAddr32 fbRow = RowAddr32::makeCT32(fbp, fbw, uy);
                const RowAddr32 zRow = writeZ32 ? RowAddr32::makeZ32(zbp, fbw, uy) : RowAddr32{};
                const RowAddr16 zRow16 = writeZ16 ? RowAddr16::makeZ16(zbp, fbw, uy, zIs16S) : RowAddr16{};
                const float ty = (static_cast<float>(y - unclippedY0) + 0.5f) * invSpriteH;
                const float texVf = v0f + (v1f - v0f) * ty;
                const float useV = (fst && texVf < 0.0f) ? 0.0f : texVf;

                uint32_t fy = 0u;
                RowAddrT8 t8r0{}, t8r1{};
                RowAddrT4 t4r0{}, t4r1{};
                RowAddr32 c32r0{}, c32r1{};
                if constexpr (!kLin)
                {
                    const int pointV = static_cast<int>(useV);
                    const uint32_t sv = clampV ? static_cast<uint32_t>(std::clamp(pointV, 0, texHm1)) : (static_cast<uint32_t>(pointV) & maskV);
                    if constexpr (kPsm == GS_PSM_T8)
                        t8r0 = RowAddrT8::make(tbp0, tbw, sv);
                    else if constexpr (kPsm == GS_PSM_T4)
                        t4r0 = RowAddrT4::make(tbp0, tbw, sv);
                    else
                        c32r0 = RowAddr32::makeCT32(tbp0, tbw, sv);
                }
                else
                {
                    const int v0 = fastFloor256(useV - 0.5f, fy);
                    const int v1 = v0 + 1;
                    const uint32_t sv0 = clampV ? static_cast<uint32_t>(std::clamp(v0, 0, texHm1)) : (static_cast<uint32_t>(v0) & maskV);
                    const uint32_t sv1 = clampV ? static_cast<uint32_t>(std::clamp(v1, 0, texHm1)) : (static_cast<uint32_t>(v1) & maskV);
                    if constexpr (kPsm == GS_PSM_T8)
                    {
                        t8r0 = RowAddrT8::make(tbp0, tbw, sv0);
                        t8r1 = RowAddrT8::make(tbp0, tbw, sv1);
                    }
                    else if constexpr (kPsm == GS_PSM_T4)
                    {
                        t4r0 = RowAddrT4::make(tbp0, tbw, sv0);
                        t4r1 = RowAddrT4::make(tbp0, tbw, sv1);
                    }
                    else
                    {
                        c32r0 = RowAddr32::makeCT32(tbp0, tbw, sv0);
                        c32r1 = RowAddr32::makeCT32(tbp0, tbw, sv1);
                    }
                }

                float texUf = uStart;
                for (int x = drawX0; x <= drawX1; ++x, texUf += duDx)
                {
                    ++localPx;
                    uint32_t texel;
                    const float useU = (fst && texUf < 0.0f) ? 0.0f : texUf;
                    if constexpr (!kLin)
                    {
                        const int tx = static_cast<int>(useU);
                        const uint32_t su = clampU ? static_cast<uint32_t>(std::clamp(tx, 0, texWm1)) : (static_cast<uint32_t>(tx) & maskU);
                        if constexpr (kPsm == GS_PSM_T8)
                            texel = clut[m_vram[t8r0.addrAtX(su)]];
                        else if constexpr (kPsm == GS_PSM_T4)
                        {
                            const uint32_t na = t4r0.nibbleAtX(su);
                            const uint8_t packed = m_vram[(na >> 1u) & kVramMask8];
                            texel = clut[(packed >> ((na & 1u) * 4u)) & 0x0Fu];
                        }
                        else
                            texel = read32At(m_vram, c32r0.addrAtX(su));
                    }
                    else
                    {
                        uint32_t fx = 0u;
                        const int u0 = fastFloor256(useU - 0.5f, fx);
                        const int u1 = u0 + 1;
                        const uint32_t su0 = clampU ? static_cast<uint32_t>(std::clamp(u0, 0, texWm1)) : (static_cast<uint32_t>(u0) & maskU);
                        const uint32_t su1 = clampU ? static_cast<uint32_t>(std::clamp(u1, 0, texWm1)) : (static_cast<uint32_t>(u1) & maskU);
                        if constexpr (kPsm == GS_PSM_T8)
                        {
                            uint32_t a00, a10, a01, a11;
                            t8r0.addrPairAtX(su0, su1, a00, a10);
                            t8r1.addrPairAtX(su0, su1, a01, a11);
                            texel = swarBilinear(clut[m_vram[a00]], clut[m_vram[a10]], clut[m_vram[a01]], clut[m_vram[a11]], fx, fy);
                        }
                        else if constexpr (kPsm == GS_PSM_T4)
                        {
                            auto readT4 = [&](uint32_t na) -> uint32_t
                            {
                                const uint8_t packed = m_vram[(na >> 1u) & kVramMask8];
                                return clut[(packed >> ((na & 1u) * 4u)) & 0x0Fu];
                            };
                            uint32_t n00, n10, n01, n11;
                            t4r0.nibblePairAtX(su0, su1, n00, n10);
                            t4r1.nibblePairAtX(su0, su1, n01, n11);
                            texel = swarBilinear(readT4(n00), readT4(n10), readT4(n01), readT4(n11), fx, fy);
                        }
                        else
                        {
                            texel = swarBilinear(read32At(m_vram, c32r0.addrAtX(su0)),
                                                 read32At(m_vram, c32r0.addrAtX(su1)),
                                                 read32At(m_vram, c32r1.addrAtX(su0)),
                                                 read32At(m_vram, c32r1.addrAtX(su1)),
                                                 fx, fy);
                        }
                    }

                    uint32_t r = texel & 0xFFu;
                    uint32_t g = (texel >> 8u) & 0xFFu;
                    uint32_t b = (texel >> 16u) & 0xFFu;
                    const uint8_t ta = static_cast<uint8_t>((texel >> 24u) & 0xFFu);
                    uint8_t a;
                    if (isModulate)
                    {
                        r = clampU8Pos((r * vr) >> 7u);
                        g = clampU8Pos((g * vg) >> 7u);
                        b = clampU8Pos((b * vb) >> 7u);
                        a = tcc ? static_cast<uint8_t>(clampU8Pos((static_cast<uint32_t>(ta) * va) >> 7u)) : va;
                    }
                    else
                    {
                        a = tcc ? ta : va;
                    }

                    if (!alphaTestAlways)
                    {
                        const bool pass = (atst == 5u) ? (a >= aref) : (atst == 6u) ? (a > aref) : (a != aref);
                        if (!pass)
                            continue;
                    }

                    const uint32_t ux = static_cast<uint32_t>(x);
                    const u32 fbAddr = fbRow.addrAtX(ux);
                    const bool needFbRead = alphaBlendEnabled || keepDstAlpha;
                    const u32 fbrgba = needFbRead ? read32At(m_vram, fbAddr) : 0u;
                    if (alphaBlendEnabled)
                    {
                        const int dr = static_cast<int>(fbrgba & 0xFFu);
                        const int dg = static_cast<int>((fbrgba >> 8u) & 0xFFu);
                        const int db = static_cast<int>((fbrgba >> 16u) & 0xFFu);
                        const int ca = static_cast<int>(a);
                        if (bsel == 1u)
                        {
                            r = clampU8((((static_cast<int>(r) - dr) * ca) >> 7) + dr);
                            g = clampU8((((static_cast<int>(g) - dg) * ca) >> 7) + dg);
                            b = clampU8((((static_cast<int>(b) - db) * ca) >> 7) + db);
                        }
                        else
                        {
                            r = clampU8(((static_cast<int>(r) * ca) >> 7) + dr);
                            g = clampU8(((static_cast<int>(g) * ca) >> 7) + dg);
                            b = clampU8(((static_cast<int>(b) * ca) >> 7) + db);
                        }
                    }
                    const uint32_t outAlpha = keepDstAlpha ? (fbrgba & 0xFF000000u) : (static_cast<uint32_t>(a) << 24u);
                    write32At(m_vram, fbAddr, r | (g << 8u) | (b << 16u) | outAlpha);
                    if (writeZ32)
                    {
                        const u32 zAddr = zRow.addrAtX(ux);
                        if (z32)
                            write32At(m_vram, zAddr, z1);
                        else
                            write32At(m_vram, zAddr, (read32At(m_vram, zAddr) & 0xFF000000u) | (z1 & 0x00FFFFFFu));
                    }
                    else if (writeZ16)
                    {
                        write16At(m_vram, zRow16.addrAtX(ux), static_cast<uint16_t>(z1));
                    }
                }
            }
        };
        auto dispatchSpr = [&](auto linFlag)
        {
            if (tpsm == GS_PSM_T8)
                runSpr(linFlag, std::integral_constant<uint8_t, GS_PSM_T8>{});
            else if (tpsm == GS_PSM_T4)
                runSpr(linFlag, std::integral_constant<uint8_t, GS_PSM_T4>{});
            else
                runSpr(linFlag, std::integral_constant<uint8_t, GS_PSM_CT32>{});
        };
        if (lin)
            dispatchSpr(std::true_type{});
        else
            dispatchSpr(std::false_type{});
        outPixels += localPx;
        s_sprFastPx.fetch_add(localPx, std::memory_order_relaxed);
        return;
    }

    uint32_t genPx = 0u;
    for (int y = drawY0; y <= drawY1; ++y)
    {
        const float ty = (static_cast<float>(y - unclippedY0) + 0.5f) * invSpriteH;
        const float texVf = v0f + (v1f - v0f) * ty;
        const float stT = texVf * invTexH;
        const uint16_t sampleV = fst ? static_cast<uint16_t>(clampInt(static_cast<int>(texVf * 16.0f + 0.5f), 0, 0xFFFF)) : 0u;

        for (int x = drawX0; x <= drawX1; ++x)
        {
            ++genPx;
            uint8_t r = vr, g = vg, b = vb, a = va;
            if (tme)
            {
                const float tx = (static_cast<float>(x - unclippedX0) + 0.5f) * invSpriteW;
                const float texUf = u0f + (u1f - u0f) * tx;
                uint32_t texel;
                if (fst)
                {
                    const uint16_t sampleU = static_cast<uint16_t>(clampInt(static_cast<int>(texUf * 16.0f + 0.5f), 0, 0xFFFF));
                    texel = sampleTextureFast(state, m_vram, clut, 0.0f, 0.0f, 1.0f, sampleU, sampleV);
                }
                else
                {
                    texel = sampleTextureFast(state, m_vram, clut, texUf * invTexW, stT, 1.0f, 0u, 0u);
                }
                const uint8_t tr = static_cast<uint8_t>(texel & 0xFFu);
                const uint8_t tg = static_cast<uint8_t>((texel >> 8u) & 0xFFu);
                const uint8_t tb = static_cast<uint8_t>((texel >> 16u) & 0xFFu);
                const uint8_t ta = static_cast<uint8_t>((texel >> 24u) & 0xFFu);
                const TextureCombineResult color = combineTexture(tex, vr, vg, vb, va, tr, tg, tb, ta);
                r = color.r;
                g = color.g;
                b = color.b;
                a = color.a;
            }

            if (fge)
            {
                const uint32_t fog = v1.fog;
                const uint32_t inverseFog = 255u - fog;
                r = static_cast<uint8_t>(((fog * r) >> 8u) + ((inverseFog * state.fogR) >> 8u));
                g = static_cast<uint8_t>(((fog * g) >> 8u) + ((inverseFog * state.fogG) >> 8u));
                b = static_cast<uint8_t>(((fog * b) >> 8u) + ((inverseFog * state.fogB) >> 8u));
            }

            const PixelWriteMask writeMask = alphaTestAlways ? PixelWriteMask{} : classifyAlphaTest(ctx.test, a, static_cast<uint8_t>(fpsm));
            if (!writeMask.writesAnything())
                continue;

            const bool writesFb = writeMask.writesFramebuffer();
            const bool preserveDestinationAlpha = writeMask.writeRgb && !writeMask.writeAlpha && fpsm == GS_PSM_CT32;
            const bool frmw = dateApplicable || (writesFb && (fbmsk != 0u || alphaBlendEnabled || preserveDestinationAlpha));

            u32 fbAddr = 0u;
            u32 rawFramebufferPixel = 0u;
            u32 fbrgba = 0u;
            if (frmw)
            {
                if (fbIs32or24)
                {
                    fbAddr = addrPSMCT32Fast(fbp, fbw, static_cast<uint32_t>(x), static_cast<uint32_t>(y));
                    rawFramebufferPixel = read32At(m_vram, fbAddr);
                    if (fpsm == GS_PSM_CT24)
                    {
                        rawFramebufferPixel &= 0x00FFFFFFu;
                        fbrgba = rawFramebufferPixel | 0x80000000u;
                    }
                    else
                    {
                        fbrgba = rawFramebufferPixel;
                    }
                }
                else
                {
                    rawFramebufferPixel = ReadVramUnlocked(fpsm, fbp, fbw, x, y);
                    fbrgba = fbIs16 ? Rgba5551ToRgba8888(rawFramebufferPixel) : rawFramebufferPixel;
                }
                if (dateApplicable && !passesDestinationAlphaTest(ctx.test, static_cast<uint8_t>(fpsm), rawFramebufferPixel))
                    continue;
            }

            u32 zAddr = 0u;
            bool zpass = false;
            if (ztestMethod == 0u)
                zpass = false;
            else if (ztestMethod == 1u)
                zpass = true;
            else
            {
                u32 storedZ = 0u;
                if (zIs32or24)
                {
                    zAddr = addrPSMZ32Fast(zbp, fbw, static_cast<uint32_t>(x), static_cast<uint32_t>(y));
                    storedZ = read32At(m_vram, zAddr);
                    if (zpsm == GS_PSM_Z24)
                        storedZ &= 0x00FFFFFFu;
                }
                else
                {
                    storedZ = ReadVramUnlocked(zpsm, zbp, fbw, x, y);
                }
                zpass = (ztestMethod == 2u) ? (z1 >= storedZ) : (z1 > storedZ);
            }
            if (!zpass)
                continue;

            if (writesFb)
            {
                if (alphaBlendEnabled && !(pabe && (a & 0x80u) == 0u))
                {
                    const int dr = static_cast<int>(fbrgba & 0xFFu);
                    const int dg = static_cast<int>((fbrgba >> 8u) & 0xFFu);
                    const int db = static_cast<int>((fbrgba >> 16u) & 0xFFu);
                    const int da = static_cast<int>((fbrgba >> 24u) & 0xFFu);
                    const int cAlpha = (csel == 0u) ? static_cast<int>(a) : (csel == 1u) ? da : static_cast<int>(fix);
                    auto blendCh = [&](int cs, int cd) -> uint8_t
                    {
                        const int av = (asel == 0u) ? cs : (asel == 1u) ? cd : 0;
                        const int bv = (bsel == 0u) ? cs : (bsel == 1u) ? cd : 0;
                        const int dv = (dsel == 0u) ? cs : (dsel == 1u) ? cd : 0;
                        return clampU8((((av - bv) * cAlpha) >> 7) + dv);
                    };
                    r = blendCh(r, dr);
                    g = blendCh(g, dg);
                    b = blendCh(b, db);
                }

                if (writeMask.writeAlpha && fbaSet)
                    a = static_cast<uint8_t>(a | 0x80u);

                u32 pixel = pack32(r, g, b, a);
                if (fbmsk != 0u)
                    pixel = (pixel & ~fbmsk) | (fbrgba & fbmsk);
                if (preserveDestinationAlpha)
                    pixel = (pixel & 0x00FFFFFFu) | (fbrgba & 0xFF000000u);

                if (fpsm == GS_PSM_CT32)
                {
                    if (!frmw)
                        fbAddr = addrPSMCT32Fast(fbp, fbw, static_cast<uint32_t>(x), static_cast<uint32_t>(y));
                    write32At(m_vram, fbAddr, pixel);
                }
                else if (fpsm == GS_PSM_CT24)
                {
                    if (!frmw)
                        fbAddr = addrPSMCT32Fast(fbp, fbw, static_cast<uint32_t>(x), static_cast<uint32_t>(y));
                    const u32 oldWord = read32At(m_vram, fbAddr);
                    write32At(m_vram, fbAddr, (oldWord & 0xFF000000u) | (pixel & 0x00FFFFFFu));
                }
                else
                {
                    if (fbIs16)
                        pixel = Rgba8888ToRgba5551(pixel);
                    WriteVramUnlocked(fpsm, fbp, fbw, x, y, pixel);
                }
            }

            if (writeMask.writeDepth && zWriteEnabled)
            {
                if (zpsm == GS_PSM_Z32)
                {
                    if (ztestMethod < 2u)
                        zAddr = addrPSMZ32Fast(zbp, fbw, static_cast<uint32_t>(x), static_cast<uint32_t>(y));
                    write32At(m_vram, zAddr, z1);
                }
                else if (zpsm == GS_PSM_Z24)
                {
                    if (ztestMethod < 2u)
                        zAddr = addrPSMZ32Fast(zbp, fbw, static_cast<uint32_t>(x), static_cast<uint32_t>(y));
                    const u32 oldZ = read32At(m_vram, zAddr);
                    write32At(m_vram, zAddr, (oldZ & 0xFF000000u) | (z1 & 0x00FFFFFFu));
                }
                else
                {
                    WriteVramUnlocked(zpsm, zbp, fbw, x, y, z1);
                }
            }
        }
    }
    outPixels += genPx;
    s_sprGenPx.fetch_add(genPx, std::memory_order_relaxed);
}

void GSCpuBackend::DrawTriangleStrip(const GSPrimitiveBatch &batch,
                                     const uint32_t *clut,
                                     int stripY0,
                                     int stripY1,
                                     uint32_t &outPixels)
{
    const GSDrawState &state = batch.state;
    const GSVertex &v0 = batch.vertices[0];
    const GSVertex &v1 = batch.vertices[1];
    const GSVertex &v2 = batch.vertices[2];
    const auto &ctx = state.context;

    const int ofx = ctx.xyoffset.ofx >> 4;
    const int ofy = ctx.xyoffset.ofy >> 4;

    const float fx0 = v0.x - static_cast<float>(ofx);
    const float fy0 = v0.y - static_cast<float>(ofy);
    const float fx1 = v1.x - static_cast<float>(ofx);
    const float fy1 = v1.y - static_cast<float>(ofy);
    const float fx2 = v2.x - static_cast<float>(ofx);
    const float fy2 = v2.y - static_cast<float>(ofy);

    int minX = clampInt(fastFloorInt(std::min({fx0, fx1, fx2})), ctx.scissor.x0, ctx.scissor.x1);
    int maxX = clampInt(fastCeilInt(std::max({fx0, fx1, fx2})), ctx.scissor.x0, ctx.scissor.x1);
    int minY = std::max(clampInt(fastFloorInt(std::min({fy0, fy1, fy2})), ctx.scissor.y0, ctx.scissor.y1), stripY0);
    int maxY = std::min(clampInt(fastCeilInt(std::max({fy0, fy1, fy2})), ctx.scissor.y0, ctx.scissor.y1), stripY1);
    if (minX > maxX || minY > maxY)
        return;

    const float denom = (fy1 - fy2) * (fx0 - fx2) + (fx2 - fx1) * (fy0 - fy2);
    if (std::fabs(denom) < 0.001f)
        return;

    const u32 ztestMethod = static_cast<u32>((ctx.test >> 17) & 3u);
    if (ztestMethod == 0u)
        return;

    const u32 fbp = GSInternal::framePageBaseToBlock(ctx.frame.fbp);
    const u32 fbw = std::max<u32>(ctx.frame.fbw, 1u);
    const u32 fpsm = ctx.frame.psm;
    const bool fbIs32or24 = (fpsm == GS_PSM_CT32 || fpsm == GS_PSM_CT24);
    const bool fbIs16 = (fpsm == GS_PSM_CT16 || fpsm == GS_PSM_CT16S);
    const u32 zbp = GSInternal::framePageBaseToBlock(ctx.zbuf.zbp);
    const u32 zpsm = ctx.zbuf.psm;
    const bool zIs32or24 = (zpsm == GS_PSM_Z32 || zpsm == GS_PSM_Z24);
    const bool zIs16 = (zpsm == GS_PSM_Z16 || zpsm == GS_PSM_Z16S);
    const bool zIs16S = (zpsm == GS_PSM_Z16S);
    const bool alphaTestAlways = ((ctx.test & 1u) == 0u) || (((ctx.test >> 1) & 7u) == 1u);
    const bool dateEnabled = ((ctx.test >> 14) & 1u) != 0u;
    const bool dateApplicable = dateEnabled && (fpsm == GS_PSM_CT32 || fpsm == GS_PSM_CT16 || fpsm == GS_PSM_CT16S);
    const bool canEarlyZ = alphaTestAlways && !dateEnabled && (ztestMethod >= 2u);

    const float winding = (denom < 0.0f) ? -1.0f : 1.0f;
    const float invAbsDenom = 1.0f / std::fabs(denom);
    constexpr float kEdgeEpsilon = 1.0e-4f;

    const float a0 = (fy1 - fy2) * winding * invAbsDenom;
    const float b0 = (fx2 - fx1) * winding * invAbsDenom;
    const float a1 = (fy2 - fy0) * winding * invAbsDenom;
    const float b1 = (fx0 - fx2) * winding * invAbsDenom;

    const float px0 = static_cast<float>(minX) + 0.5f;
    const float py0 = static_cast<float>(minY) + 0.5f;
    float w0Row = a0 * (px0 - fx2) + b0 * (py0 - fy2);
    float w1Row = a1 * (px0 - fx2) + b1 * (py0 - fy2);

    const double dz0 = static_cast<double>(v0.z) - static_cast<double>(v2.z);
    const double dz1 = static_cast<double>(v1.z) - static_cast<double>(v2.z);
    const double zBase = static_cast<double>(v2.z) + 0.5;

    const bool iip = state.prim.iip;
    const bool tme = state.prim.tme;
    const bool fst = state.prim.fst;
    const bool fge = state.prim.fge;
    const auto &tex = ctx.tex0;
    const bool alphaBlendEnabled = state.prim.abe;
    const bool pabe = state.pabe;
    const uint64_t alphaReg = ctx.alpha;
    const uint8_t asel = static_cast<uint8_t>(alphaReg & 3u);
    const uint8_t bsel = static_cast<uint8_t>((alphaReg >> 2u) & 3u);
    const uint8_t csel = static_cast<uint8_t>((alphaReg >> 4u) & 3u);
    const uint8_t dsel = static_cast<uint8_t>((alphaReg >> 6u) & 3u);
    const uint8_t fix = static_cast<uint8_t>((alphaReg >> 32u) & 0xFFu);
    const uint32_t fbmsk = ctx.frame.fbmsk;
    const bool zWriteEnabled = !ctx.zbuf.zmask;
    const bool fbaSet = (ctx.fba & 0x1ull) != 0ull && fpsm != GS_PSM_CT24;

    const float dr0 = static_cast<float>(v0.r - v2.r), dr1 = static_cast<float>(v1.r - v2.r);
    const float dg0 = static_cast<float>(v0.g - v2.g), dg1 = static_cast<float>(v1.g - v2.g);
    const float db0 = static_cast<float>(v0.b - v2.b), db1 = static_cast<float>(v1.b - v2.b);
    const float da0 = static_cast<float>(v0.a - v2.a), da1 = static_cast<float>(v1.a - v2.a);
    const float ds0 = v0.s - v2.s, ds1 = v1.s - v2.s;
    const float dt0 = v0.t - v2.t, dt1 = v1.t - v2.t;
    const float dq0 = v0.q - v2.q, dq1 = v1.q - v2.q;
    const float du0 = static_cast<float>(static_cast<int>(v0.u) - static_cast<int>(v2.u));
    const float du1 = static_cast<float>(static_cast<int>(v1.u) - static_cast<int>(v2.u));
    const float dv0 = static_cast<float>(static_cast<int>(v0.v) - static_cast<int>(v2.v));
    const float dv1 = static_cast<float>(static_cast<int>(v1.v) - static_cast<int>(v2.v));
    const float dfog0 = static_cast<float>(v0.fog - v2.fog), dfog1 = static_cast<float>(v1.fog - v2.fog);

    const bool ate = (ctx.test & 1ull) != 0ull;
    const uint8_t atst = static_cast<uint8_t>((ctx.test >> 1u) & 7u);
    const uint8_t afail = static_cast<uint8_t>((ctx.test >> 12u) & 3u);
    const uint8_t wms = static_cast<uint8_t>(ctx.clamp & 3u);
    const uint8_t wmt = static_cast<uint8_t>((ctx.clamp >> 2u) & 3u);
    const bool clampU = (wms == 1u);
    const bool clampV = (wmt == 1u);
    const float a2 = -(a0 + a1);
    const float invA0 = (std::fabs(a0) > 1.0e-8f) ? (1.0f / a0) : 0.0f;
    const float invA1 = (std::fabs(a1) > 1.0e-8f) ? (1.0f / a1) : 0.0f;
    const float invA2 = (std::fabs(a2) > 1.0e-8f) ? (1.0f / a2) : 0.0f;
    const double dzdx = dz0 * static_cast<double>(a0) + dz1 * static_cast<double>(a1);

    auto clipEdgeSpan = [&](float val, float a, float invA, int &kMin, int &kMax) -> bool
    {
        if (invA == 0.0f)
            return val >= -kEdgeEpsilon;
        const float bound = (-kEdgeEpsilon - val) * invA;
        if (a > 0.0f)
        {
            const int bMin = fastFloorInt(bound);
            if (bMin > kMin)
                kMin = bMin;
        }
        else
        {
            const int bMax = fastCeilInt(bound);
            if (bMax < kMax)
                kMax = bMax;
        }
        return kMin <= kMax;
    };

    const bool fbOnlyNoZ = ate && atst == 0u && afail == 1u;
    const bool effAlphaAlways = alphaTestAlways || fbOnlyNoZ;
    const bool effZWrite = zWriteEnabled && !fbOnlyNoZ;
    const bool fastAlphaTest = effAlphaAlways || (ate && afail == 0u);
    const bool fastBlend = !alphaBlendEnabled || !pabe;
    const bool fastPaletted =
        tme && !fst && clut != nullptr && (tex.psm == GS_PSM_T8 || tex.psm == GS_PSM_T4) && tex.tfx <= 1u &&
        (wms <= 1u && wmt <= 1u) &&
        fbIs32or24 && (fbmsk == 0u || fbmsk == 0xFF000000u || (fpsm == GS_PSM_CT32 && fbmsk == 0x00FFFFFFu)) &&
        (zIs32or24 || zIs16) && ztestMethod >= 1u &&
        fastAlphaTest && !dateEnabled && fastBlend;

    if (fastPaletted)
    {
        const uint32_t tbp0 = tex.tbp0;
        const uint32_t tbw = tex.tbw;
        const int texW = state.textureWidth;
        const int texH = state.textureHeight;
        const uint32_t maskU = static_cast<uint32_t>(texW - 1);
        const uint32_t maskV = static_cast<uint32_t>(texH - 1);
        const int texWm1 = texW - 1;
        const int texHm1 = texH - 1;
        const float texWf = static_cast<float>(texW);
        const float texHf = static_cast<float>(texH);
        const bool isT8 = (tex.psm == GS_PSM_T8);
        const bool lin = state.linearFilter;
        const bool isModulate = (tex.tfx == 0u);
        const bool tcc = tex.tcc != 0u;
        const bool isCt24 = (fpsm == GS_PSM_CT24);
        const bool alphaOnlyWrite = (!isCt24 && fbmsk == 0x00FFFFFFu);
        const bool keepDstAlpha = isCt24 || (fbmsk == 0xFF000000u);
        const bool zAlways = (ztestMethod == 1u);
        const bool z32 = (zpsm == GS_PSM_Z32);
        const uint32_t fogR = state.fogR;
        const uint32_t fogG = state.fogG;
        const uint32_t fogB = state.fogB;

        const float sBase = v2.s * texWf;
        const float tBase = v2.t * texHf;
        const float ds0w = ds0 * texWf;
        const float ds1w = ds1 * texWf;
        const float dt0h = dt0 * texHf;
        const float dt1h = dt1 * texHf;
        const float dsdx = ds0w * a0 + ds1w * a1;
        const float dtdx = dt0h * a0 + dt1h * a1;
        const float dqdx = dq0 * a0 + dq1 * a1;
        const float drdx = dr0 * a0 + dr1 * a1;
        const float dgdx = dg0 * a0 + dg1 * a1;
        const float dbdx = db0 * a0 + db1 * a1;
        const float dadx = da0 * a0 + da1 * a1;
        const float dfogdx = dfog0 * a0 + dfog1 * a1;
        const bool affineQ = (std::fabs(dqdx) < 1.0e-7f);

        auto runFastLoop = [&](auto blendFlag, auto t8Flag, auto linFlag)
        {
            constexpr bool kBlend = decltype(blendFlag)::value;
            constexpr bool kIsT8 = decltype(t8Flag)::value;
            constexpr bool kLin = decltype(linFlag)::value;
            const int totalW = maxX - minX;
            uint32_t localPx = 0u;
            for (int y = minY; y <= maxY; ++y, w0Row += b0, w1Row += b1)
            {
                int kMin = 0;
                int kMax = totalW;
                if (!clipEdgeSpan(w0Row, a0, invA0, kMin, kMax) ||
                    !clipEdgeSpan(w1Row, a1, invA1, kMin, kMax) ||
                    !clipEdgeSpan(1.0f - w0Row - w1Row, a2, invA2, kMin, kMax))
                    continue;

                auto insideAt = [&](int k) -> bool
                {
                    const float fk = static_cast<float>(k);
                    const float tw0 = w0Row + a0 * fk;
                    const float tw1 = w1Row + a1 * fk;
                    const float tw2 = 1.0f - tw0 - tw1;
                    return tw0 >= -kEdgeEpsilon && tw1 >= -kEdgeEpsilon && tw2 >= -kEdgeEpsilon;
                };
                while (kMin <= kMax && !insideAt(kMin))
                    ++kMin;
                while (kMax >= kMin && !insideAt(kMax))
                    --kMax;
                if (kMin > kMax)
                    continue;

                const uint32_t uy = static_cast<uint32_t>(y);
                const RowAddr32 zRow = (zIs32or24 && (!zAlways || effZWrite)) ? RowAddr32::makeZ32(zbp, fbw, uy) : RowAddr32{};
                const RowAddr16 zRow16 = (zIs16 && (!zAlways || effZWrite)) ? RowAddr16::makeZ16(zbp, fbw, uy, zIs16S) : RowAddr16{};
                const RowAddr32 fbRow = RowAddr32::makeCT32(fbp, fbw, uy);

                const float fkMin = static_cast<float>(kMin);
                const float w0 = w0Row + a0 * fkMin;
                const float w1 = w1Row + a1 * fkMin;
                double zCur = zBase + dz0 * static_cast<double>(w0) + dz1 * static_cast<double>(w1);
                float is = sBase + ds0w * w0 + ds1w * w1;
                float it = tBase + dt0h * w0 + dt1h * w1;
                float iq = v2.q + dq0 * w0 + dq1 * w1;
                float rCur = static_cast<float>(v2.r) + dr0 * w0 + dr1 * w1;
                float gCur = static_cast<float>(v2.g) + dg0 * w0 + dg1 * w1;
                float bCur = static_cast<float>(v2.b) + db0 * w0 + db1 * w1;
                float aCur = static_cast<float>(v2.a) + da0 * w0 + da1 * w1;
                float fogCur = static_cast<float>(v2.fog) + dfog0 * w0 + dfog1 * w1;
                const int spanX0 = minX + kMin;
                const int spanX1 = minX + kMax;
                localPx += static_cast<uint32_t>(spanX1 - spanX0 + 1);
                const float spanInvQ = affineQ ? (1.0f / fabsQ(iq)) : 0.0f;

                uint32_t cachedSv0 = UINT32_MAX, cachedSv1 = UINT32_MAX;
                RowAddrT8 t8r0{}, t8r1{};
                RowAddrT4 t4r0{}, t4r1{};

                for (int x = spanX0; x <= spanX1;
                     ++x, is += dsdx, it += dtdx, iq += dqdx,
                         (!zAlways || effZWrite) ? (zCur += dzdx) : 0.0,
                         iip ? (rCur += drdx, gCur += dgdx, bCur += dbdx, aCur += dadx) : 0.0f,
                         fge ? (fogCur += dfogdx) : 0.0f)
                {
                    const uint32_t ux = static_cast<uint32_t>(x);
                    u32 zAddr = 0u;
                    u32 zi = 0u;
                    if (!zAlways || effZWrite)
                    {
                        zi = static_cast<u32>(zCur);
                        zAddr = zIs16 ? zRow16.addrAtX(ux) : zRow.addrAtX(ux);
                    }
                    if (!zAlways)
                    {
                        u32 storedZ;
                        if (zIs16)
                        {
                            storedZ = read16At(m_vram, zAddr);
                        }
                        else
                        {
                            storedZ = read32At(m_vram, zAddr);
                            if (!z32)
                                storedZ &= 0x00FFFFFFu;
                        }
                        if (ztestMethod == 2u ? (zi < storedZ) : (zi <= storedZ))
                            continue;
                    }

                    uint32_t vr = v2.r, vg = v2.g, vb = v2.b, va = v2.a;
                    if (iip)
                    {
                        vr = clampU8(static_cast<int>(rCur));
                        vg = clampU8(static_cast<int>(gCur));
                        vb = clampU8(static_cast<int>(bCur));
                        va = clampU8(static_cast<int>(aCur));
                    }

                    float invQ;
                    if (affineQ)
                    {
                        invQ = spanInvQ;
                    }
                    else
                    {
#if defined(_M_X64) || defined(__x86_64__) || defined(_M_IX86) || defined(__i386__)
                        const float aq = fabsQ(iq);
                        const __m128 qv = _mm_set_ss(aq);
                        __m128 rcp = _mm_rcp_ss(qv);
                        rcp = _mm_mul_ss(rcp, _mm_sub_ss(_mm_set_ss(2.0f), _mm_mul_ss(qv, rcp)));
                        invQ = _mm_cvtss_f32(rcp);
#else
                        invQ = 1.0f / fabsQ(iq);
#endif
                    }
                    const float texUf = is * invQ;
                    const float texVf = it * invQ;

                    uint32_t texel;
                    if constexpr (!kLin)
                    {
                        const int tx = static_cast<int>(texUf);
                        const int ty = static_cast<int>(texVf);
                        const uint32_t su = clampU ? static_cast<uint32_t>(std::clamp(tx, 0, texWm1)) : (static_cast<uint32_t>(tx) & maskU);
                        const uint32_t sv = clampV ? static_cast<uint32_t>(std::clamp(ty, 0, texHm1)) : (static_cast<uint32_t>(ty) & maskV);
                        if constexpr (kIsT8)
                        {
                            texel = clut[m_vram[addrPSMT8Fast(tbp0, tbw, su, sv)]];
                        }
                        else
                        {
                            const uint32_t na = addrPSMT4NibbleFast(tbp0, tbw, su, sv);
                            const uint8_t packed = m_vram[(na >> 1u) & kVramMask8];
                            texel = clut[(packed >> ((na & 1u) * 4u)) & 0x0Fu];
                        }
                    }
                    else
                    {
                        uint32_t fx = 0u, fy = 0u;
                        const int u0 = fastFloor256(texUf - 0.5f, fx);
                        const int v0 = fastFloor256(texVf - 0.5f, fy);
                        const int u1 = u0 + 1;
                        const int v1 = v0 + 1;
                        const uint32_t su0 = clampU ? static_cast<uint32_t>(std::clamp(u0, 0, texWm1)) : (static_cast<uint32_t>(u0) & maskU);
                        const uint32_t su1 = clampU ? static_cast<uint32_t>(std::clamp(u1, 0, texWm1)) : (static_cast<uint32_t>(u1) & maskU);
                        const uint32_t sv0 = clampV ? static_cast<uint32_t>(std::clamp(v0, 0, texHm1)) : (static_cast<uint32_t>(v0) & maskV);
                        const uint32_t sv1 = clampV ? static_cast<uint32_t>(std::clamp(v1, 0, texHm1)) : (static_cast<uint32_t>(v1) & maskV);
                        if constexpr (kIsT8)
                        {
                            if (sv0 != cachedSv0)
                            {
                                t8r0 = RowAddrT8::make(tbp0, tbw, sv0);
                                cachedSv0 = sv0;
                            }
                            if (sv1 != cachedSv1)
                            {
                                t8r1 = RowAddrT8::make(tbp0, tbw, sv1);
                                cachedSv1 = sv1;
                            }
                            uint32_t a00, a10, a01, a11;
                            t8r0.addrPairAtX(su0, su1, a00, a10);
                            t8r1.addrPairAtX(su0, su1, a01, a11);
                            const uint32_t c00 = clut[m_vram[a00]];
                            const uint32_t c10 = clut[m_vram[a10]];
                            const uint32_t c01 = clut[m_vram[a01]];
                            const uint32_t c11 = clut[m_vram[a11]];
                            texel = swarBilinear(c00, c10, c01, c11, fx, fy);
                        }
                        else
                        {
                            if (sv0 != cachedSv0)
                            {
                                t4r0 = RowAddrT4::make(tbp0, tbw, sv0);
                                cachedSv0 = sv0;
                            }
                            if (sv1 != cachedSv1)
                            {
                                t4r1 = RowAddrT4::make(tbp0, tbw, sv1);
                                cachedSv1 = sv1;
                            }
                            auto readT4 = [&](uint32_t na) -> uint32_t
                            {
                                const uint8_t packed = m_vram[(na >> 1u) & kVramMask8];
                                return clut[(packed >> ((na & 1u) * 4u)) & 0x0Fu];
                            };
                            uint32_t n00, n10, n01, n11;
                            t4r0.nibblePairAtX(su0, su1, n00, n10);
                            t4r1.nibblePairAtX(su0, su1, n01, n11);
                            const uint32_t c00 = readT4(n00);
                            const uint32_t c10 = readT4(n10);
                            const uint32_t c01 = readT4(n01);
                            const uint32_t c11 = readT4(n11);
                            texel = swarBilinear(c00, c10, c01, c11, fx, fy);
                        }
                    }

                    uint32_t r = 0u, g = 0u, b = 0u;
                    const uint8_t ta = static_cast<uint8_t>((texel >> 24u) & 0xFFu);
                    uint8_t a;
                    if (isModulate)
                    {
                        if (!alphaOnlyWrite)
                        {
                            r = clampU8Pos(((texel & 0xFFu) * vr) >> 7u);
                            g = clampU8Pos((((texel >> 8u) & 0xFFu) * vg) >> 7u);
                            b = clampU8Pos((((texel >> 16u) & 0xFFu) * vb) >> 7u);
                        }
                        a = tcc ? static_cast<uint8_t>(clampU8Pos((static_cast<uint32_t>(ta) * va) >> 7u)) : static_cast<uint8_t>(va);
                    }
                    else
                    {
                        if (!alphaOnlyWrite)
                        {
                            r = texel & 0xFFu;
                            g = (texel >> 8u) & 0xFFu;
                            b = (texel >> 16u) & 0xFFu;
                        }
                        a = tcc ? ta : static_cast<uint8_t>(va);
                    }

                    if (!effAlphaAlways && !passesAlphaTest(ctx.test, a))
                        continue;

                    const uint32_t fbAddr = fbRow.addrAtX(ux);
                    if (alphaOnlyWrite)
                    {
                        const uint8_t finalA = fbaSet ? static_cast<uint8_t>(a | 0x80u) : a;
                        m_vram[(fbAddr + 3u) & kVramMask8] = finalA;
                    }
                    else
                    {
                        if (fge)
                        {
                            const uint32_t fog = clampU8(static_cast<int>(fogCur));
                            const uint32_t invFog = 255u - fog;
                            r = ((fog * r) >> 8u) + ((invFog * fogR) >> 8u);
                            g = ((fog * g) >> 8u) + ((invFog * fogG) >> 8u);
                            b = ((fog * b) >> 8u) + ((invFog * fogB) >> 8u);
                        }

                        const bool needFbRead = kBlend || keepDstAlpha;
                        const uint32_t fbrgba = needFbRead ? read32At(m_vram, fbAddr) : 0u;
                        if constexpr (kBlend)
                        {
                            const int dr = static_cast<int>(fbrgba & 0xFFu);
                            const int dg = static_cast<int>((fbrgba >> 8u) & 0xFFu);
                            const int db = static_cast<int>((fbrgba >> 16u) & 0xFFu);
                            const int da = isCt24 ? 0x80 : static_cast<int>((fbrgba >> 24u) & 0xFFu);
                            const int cAlpha = (csel == 0u) ? static_cast<int>(a) : (csel == 1u) ? da : static_cast<int>(fix);
                            if (asel == 0u && bsel == 1u && dsel == 1u)
                            {
                                r = clampU8((((static_cast<int>(r) - dr) * cAlpha) >> 7) + dr);
                                g = clampU8((((static_cast<int>(g) - dg) * cAlpha) >> 7) + dg);
                                b = clampU8((((static_cast<int>(b) - db) * cAlpha) >> 7) + db);
                            }
                            else
                            {
                                auto blendCh = [&](int cs, int cd) -> uint32_t
                                {
                                    const int av = (asel == 0u) ? cs : (asel == 1u) ? cd : 0;
                                    const int bv = (bsel == 0u) ? cs : (bsel == 1u) ? cd : 0;
                                    const int dv = (dsel == 0u) ? cs : (dsel == 1u) ? cd : 0;
                                    return clampU8((((av - bv) * cAlpha) >> 7) + dv);
                                };
                                r = blendCh(static_cast<int>(r), dr);
                                g = blendCh(static_cast<int>(g), dg);
                                b = blendCh(static_cast<int>(b), db);
                            }
                        }

                        const uint8_t finalA = (!keepDstAlpha && fbaSet) ? static_cast<uint8_t>(a | 0x80u) : a;
                        const uint32_t outAlpha = keepDstAlpha ? (fbrgba & 0xFF000000u) : (static_cast<uint32_t>(finalA) << 24u);
                        write32At(m_vram, fbAddr, r | (g << 8u) | (b << 16u) | outAlpha);
                    }
                    if (effZWrite)
                    {
                        if (zIs16)
                            write16At(m_vram, zAddr, static_cast<uint16_t>(zi));
                        else if (z32)
                            write32At(m_vram, zAddr, zi);
                        else
                            write32At(m_vram, zAddr, (read32At(m_vram, zAddr) & 0xFF000000u) | (zi & 0x00FFFFFFu));
                    }
                }
            }
            outPixels += localPx;
            s_triFastPx.fetch_add(localPx, std::memory_order_relaxed);
        };

        auto dispatchLin = [&](auto blendFlag, auto t8Flag)
        {
            if (lin)
                runFastLoop(blendFlag, t8Flag, std::true_type{});
            else
                runFastLoop(blendFlag, t8Flag, std::false_type{});
        };
        auto dispatchT8 = [&](auto blendFlag)
        {
            if (isT8)
                dispatchLin(blendFlag, std::true_type{});
            else
                dispatchLin(blendFlag, std::false_type{});
        };
        if (!alphaBlendEnabled)
            dispatchT8(std::false_type{});
        else
            dispatchT8(std::true_type{});
        return;
    }

    const bool fastCt32ToCt16 =
        tme && !fst && tex.psm == GS_PSM_CT32 && tex.tfx <= 1u &&
        (wms <= 1u && wmt <= 1u) &&
        fpsm == GS_PSM_CT16 && (fbmsk & 0x00F8F8F8u) == 0u &&
        (zIs32or24 || zIs16) && ztestMethod >= 1u &&
        fastAlphaTest && !dateEnabled && fastBlend;

    if (fastCt32ToCt16)
    {
        const uint32_t tbp0 = tex.tbp0;
        const uint32_t tbw = tex.tbw;
        const int texW = state.textureWidth;
        const int texH = state.textureHeight;
        const uint32_t maskU = static_cast<uint32_t>(texW - 1);
        const uint32_t maskV = static_cast<uint32_t>(texH - 1);
        const int texWm1 = texW - 1;
        const int texHm1 = texH - 1;
        const float texWf = static_cast<float>(texW);
        const float texHf = static_cast<float>(texH);
        const bool lin = state.linearFilter;
        const bool isModulate = (tex.tfx == 0u);
        const bool tcc = tex.tcc != 0u;
        const bool zAlways = (ztestMethod == 1u);
        const bool z32 = (zpsm == GS_PSM_Z32);
        const uint32_t fogR = state.fogR;
        const uint32_t fogG = state.fogG;
        const uint32_t fogB = state.fogB;

        const float sBase = v2.s * texWf;
        const float tBase = v2.t * texHf;
        const float ds0w = ds0 * texWf;
        const float ds1w = ds1 * texWf;
        const float dt0h = dt0 * texHf;
        const float dt1h = dt1 * texHf;
        const float dsdx = ds0w * a0 + ds1w * a1;
        const float dtdx = dt0h * a0 + dt1h * a1;
        const float dqdx = dq0 * a0 + dq1 * a1;
        const float drdx = dr0 * a0 + dr1 * a1;
        const float dgdx = dg0 * a0 + dg1 * a1;
        const float dbdx = db0 * a0 + db1 * a1;
        const float dadx = da0 * a0 + da1 * a1;
        const float dfogdx = dfog0 * a0 + dfog1 * a1;
        const bool affineQ = (std::fabs(dqdx) < 1.0e-7f);

        auto runCt32To16Loop = [&](auto blendFlag, auto linFlag)
        {
            constexpr bool kBlend = decltype(blendFlag)::value;
            constexpr bool kLin = decltype(linFlag)::value;
            const int totalW = maxX - minX;
            uint32_t localPx = 0u;
            for (int y = minY; y <= maxY; ++y, w0Row += b0, w1Row += b1)
            {
                int kMin = 0;
                int kMax = totalW;
                if (!clipEdgeSpan(w0Row, a0, invA0, kMin, kMax) ||
                    !clipEdgeSpan(w1Row, a1, invA1, kMin, kMax) ||
                    !clipEdgeSpan(1.0f - w0Row - w1Row, a2, invA2, kMin, kMax))
                    continue;

                const uint32_t uy = static_cast<uint32_t>(y);
                const RowAddr32 zRow = (zIs32or24 && (!zAlways || effZWrite)) ? RowAddr32::makeZ32(zbp, fbw, uy) : RowAddr32{};
                const RowAddr16 zRow16 = (zIs16 && (!zAlways || effZWrite)) ? RowAddr16::makeZ16(zbp, fbw, uy, zIs16S) : RowAddr16{};
                const RowAddr16 fbRow = RowAddr16::makeCT16(fbp, fbw, uy);

                const float fkMin = static_cast<float>(kMin);
                float w0 = w0Row + a0 * fkMin;
                float w1 = w1Row + a1 * fkMin;
                double zCur = zBase + dz0 * static_cast<double>(w0) + dz1 * static_cast<double>(w1);
                float is = sBase + ds0w * w0 + ds1w * w1;
                float it = tBase + dt0h * w0 + dt1h * w1;
                float iq = v2.q + dq0 * w0 + dq1 * w1;
                float rCur = static_cast<float>(v2.r) + dr0 * w0 + dr1 * w1;
                float gCur = static_cast<float>(v2.g) + dg0 * w0 + dg1 * w1;
                float bCur = static_cast<float>(v2.b) + db0 * w0 + db1 * w1;
                float aCur = static_cast<float>(v2.a) + da0 * w0 + da1 * w1;
                float fogCur = static_cast<float>(v2.fog) + dfog0 * w0 + dfog1 * w1;
                const int spanX0 = minX + kMin;
                const int spanX1 = minX + kMax;
                const float spanInvQ = affineQ ? (1.0f / fabsQ(iq)) : 0.0f;

                for (int x = spanX0; x <= spanX1;
                     ++x, w0 += a0, w1 += a1, zCur += dzdx, is += dsdx, it += dtdx, iq += dqdx,
                         rCur += drdx, gCur += dgdx, bCur += dbdx, aCur += dadx, fogCur += dfogdx)
                {
                    const float w2 = 1.0f - w0 - w1;
                    if (w0 < -kEdgeEpsilon || w1 < -kEdgeEpsilon || w2 < -kEdgeEpsilon)
                        continue;
                    ++localPx;
                    const u32 zi = static_cast<u32>(zCur);
                    const uint32_t ux = static_cast<uint32_t>(x);
                    u32 zAddr = 0u;
                    if (!zAlways || effZWrite)
                        zAddr = zIs16 ? zRow16.addrAtX(ux) : zRow.addrAtX(ux);
                    if (!zAlways)
                    {
                        u32 storedZ;
                        if (zIs16)
                        {
                            storedZ = read16At(m_vram, zAddr);
                        }
                        else
                        {
                            storedZ = read32At(m_vram, zAddr);
                            if (!z32)
                                storedZ &= 0x00FFFFFFu;
                        }
                        if (ztestMethod == 2u ? (zi < storedZ) : (zi <= storedZ))
                            continue;
                    }

                    uint32_t vr = v2.r, vg = v2.g, vb = v2.b, va = v2.a;
                    if (iip)
                    {
                        vr = clampU8(static_cast<int>(rCur));
                        vg = clampU8(static_cast<int>(gCur));
                        vb = clampU8(static_cast<int>(bCur));
                        va = clampU8(static_cast<int>(aCur));
                    }

                    float invQ;
                    if (affineQ)
                    {
                        invQ = spanInvQ;
                    }
                    else
                    {
#if defined(_M_X64) || defined(__x86_64__) || defined(_M_IX86) || defined(__i386__)
                        const float aq = fabsQ(iq);
                        const __m128 qv = _mm_set_ss(aq);
                        __m128 rcp = _mm_rcp_ss(qv);
                        rcp = _mm_mul_ss(rcp, _mm_sub_ss(_mm_set_ss(2.0f), _mm_mul_ss(qv, rcp)));
                        invQ = _mm_cvtss_f32(rcp);
#else
                        invQ = 1.0f / fabsQ(iq);
#endif
                    }
                    const float texUf = is * invQ;
                    const float texVf = it * invQ;

                    uint32_t texel;
                    if constexpr (!kLin)
                    {
                        const int tx = static_cast<int>(texUf);
                        const int ty = static_cast<int>(texVf);
                        const uint32_t su = clampU ? static_cast<uint32_t>(std::clamp(tx, 0, texWm1)) : (static_cast<uint32_t>(tx) & maskU);
                        const uint32_t sv = clampV ? static_cast<uint32_t>(std::clamp(ty, 0, texHm1)) : (static_cast<uint32_t>(ty) & maskV);
                        texel = read32At(m_vram, addrPSMCT32Fast(tbp0, tbw, su, sv));
                    }
                    else
                    {
                        uint32_t fx = 0u, fy = 0u;
                        const int u0 = fastFloor256(texUf - 0.5f, fx);
                        const int v0 = fastFloor256(texVf - 0.5f, fy);
                        const int u1 = u0 + 1;
                        const int v1 = v0 + 1;
                        const uint32_t su0 = clampU ? static_cast<uint32_t>(std::clamp(u0, 0, texWm1)) : (static_cast<uint32_t>(u0) & maskU);
                        const uint32_t su1 = clampU ? static_cast<uint32_t>(std::clamp(u1, 0, texWm1)) : (static_cast<uint32_t>(u1) & maskU);
                        const uint32_t sv0 = clampV ? static_cast<uint32_t>(std::clamp(v0, 0, texHm1)) : (static_cast<uint32_t>(v0) & maskV);
                        const uint32_t sv1 = clampV ? static_cast<uint32_t>(std::clamp(v1, 0, texHm1)) : (static_cast<uint32_t>(v1) & maskV);
                        const RowAddr32 r0 = RowAddr32::makeCT32(tbp0, tbw, sv0);
                        const RowAddr32 r1 = RowAddr32::makeCT32(tbp0, tbw, sv1);
                        texel = swarBilinear(read32At(m_vram, r0.addrAtX(su0)),
                                             read32At(m_vram, r0.addrAtX(su1)),
                                             read32At(m_vram, r1.addrAtX(su0)),
                                             read32At(m_vram, r1.addrAtX(su1)),
                                             fx, fy);
                    }

                    uint32_t r, g, b;
                    const uint8_t ta = static_cast<uint8_t>((texel >> 24u) & 0xFFu);
                    uint8_t a;
                    if (isModulate)
                    {
                        r = clampU8(static_cast<int>(((texel & 0xFFu) * vr) >> 7u));
                        g = clampU8(static_cast<int>((((texel >> 8u) & 0xFFu) * vg) >> 7u));
                        b = clampU8(static_cast<int>((((texel >> 16u) & 0xFFu) * vb) >> 7u));
                        a = tcc ? clampU8(static_cast<int>((static_cast<uint32_t>(ta) * va) >> 7u)) : static_cast<uint8_t>(va);
                    }
                    else
                    {
                        r = texel & 0xFFu;
                        g = (texel >> 8u) & 0xFFu;
                        b = (texel >> 16u) & 0xFFu;
                        a = tcc ? ta : static_cast<uint8_t>(va);
                    }

                    if (!effAlphaAlways && !passesAlphaTest(ctx.test, a))
                        continue;

                    if (fge)
                    {
                        const uint32_t fog = clampU8(static_cast<int>(fogCur));
                        const uint32_t invFog = 255u - fog;
                        r = ((fog * r) >> 8u) + ((invFog * fogR) >> 8u);
                        g = ((fog * g) >> 8u) + ((invFog * fogG) >> 8u);
                        b = ((fog * b) >> 8u) + ((invFog * fogB) >> 8u);
                    }

                    const uint32_t fbAddr = fbRow.addrAtX(ux);
                    const bool needFbRead = kBlend || (fbmsk != 0u);
                    const uint32_t fbrgba = needFbRead ? Rgba5551ToRgba8888(read16At(m_vram, fbAddr)) : 0u;
                    if constexpr (kBlend)
                    {
                        const int dr = static_cast<int>(fbrgba & 0xFFu);
                        const int dg = static_cast<int>((fbrgba >> 8u) & 0xFFu);
                        const int db = static_cast<int>((fbrgba >> 16u) & 0xFFu);
                        const int da = static_cast<int>((fbrgba >> 24u) & 0xFFu);
                        const int cAlpha = (csel == 0u) ? static_cast<int>(a) : (csel == 1u) ? da : static_cast<int>(fix);
                        if (asel == 0u && bsel == 1u && dsel == 1u)
                        {
                            r = clampU8((((static_cast<int>(r) - dr) * cAlpha) >> 7) + dr);
                            g = clampU8((((static_cast<int>(g) - dg) * cAlpha) >> 7) + dg);
                            b = clampU8((((static_cast<int>(b) - db) * cAlpha) >> 7) + db);
                        }
                        else
                        {
                            auto blendCh = [&](int cs, int cd) -> uint32_t
                            {
                                const int av = (asel == 0u) ? cs : (asel == 1u) ? cd : 0;
                                const int bv = (bsel == 0u) ? cs : (bsel == 1u) ? cd : 0;
                                const int dv = (dsel == 0u) ? cs : (dsel == 1u) ? cd : 0;
                                return clampU8((((av - bv) * cAlpha) >> 7) + dv);
                            };
                            r = blendCh(static_cast<int>(r), dr);
                            g = blendCh(static_cast<int>(g), dg);
                            b = blendCh(static_cast<int>(b), db);
                        }
                    }

                    const uint8_t finalA = fbaSet ? static_cast<uint8_t>(a | 0x80u) : a;
                    uint32_t pixel = pack32(static_cast<uint8_t>(r), static_cast<uint8_t>(g), static_cast<uint8_t>(b), finalA);
                    if (fbmsk != 0u)
                        pixel = (pixel & ~fbmsk) | (fbrgba & fbmsk);
                    write16At(m_vram, fbAddr, static_cast<uint16_t>(Rgba8888ToRgba5551(pixel)));

                    if (effZWrite)
                    {
                        if (zIs16)
                            write16At(m_vram, zAddr, static_cast<uint16_t>(zi));
                        else if (z32)
                            write32At(m_vram, zAddr, zi);
                        else
                            write32At(m_vram, zAddr, (read32At(m_vram, zAddr) & 0xFF000000u) | (zi & 0x00FFFFFFu));
                    }
                }
            }
            outPixels += localPx;
            s_triFastPx.fetch_add(localPx, std::memory_order_relaxed);
        };

        auto dispatchLin16 = [&](auto blendFlag)
        {
            if (lin)
                runCt32To16Loop(blendFlag, std::true_type{});
            else
                runCt32To16Loop(blendFlag, std::false_type{});
        };
        if (!alphaBlendEnabled)
            dispatchLin16(std::false_type{});
        else
            dispatchLin16(std::true_type{});
        return;
    }

    const bool fastCt16ToCt32 =
        tme && !fst && tex.psm == GS_PSM_CT16 && tex.tfx <= 1u &&
        (wms <= 1u && wmt <= 1u) &&
        fbIs32or24 && (fbmsk == 0u || fbmsk == 0xFF000000u) &&
        (zIs32or24 || zIs16) && ztestMethod >= 1u &&
        fastAlphaTest && !dateEnabled && fastBlend;

    if (fastCt16ToCt32)
    {
        const uint32_t tbp0 = tex.tbp0;
        const uint32_t tbw = tex.tbw;
        const int texW = state.textureWidth;
        const int texH = state.textureHeight;
        const uint32_t maskU = static_cast<uint32_t>(texW - 1);
        const uint32_t maskV = static_cast<uint32_t>(texH - 1);
        const int texWm1 = texW - 1;
        const int texHm1 = texH - 1;
        const float texWf = static_cast<float>(texW);
        const float texHf = static_cast<float>(texH);
        const bool lin = state.linearFilter;
        const bool isModulate = (tex.tfx == 0u);
        const bool tcc = tex.tcc != 0u;
        const bool isCt24 = (fpsm == GS_PSM_CT24);
        const bool keepDstAlpha = isCt24 || (fbmsk == 0xFF000000u);
        const bool zAlways = (ztestMethod == 1u);
        const bool z32 = (zpsm == GS_PSM_Z32);
        const uint32_t fogR = state.fogR;
        const uint32_t fogG = state.fogG;
        const uint32_t fogB = state.fogB;

        const float sBase = v2.s * texWf;
        const float tBase = v2.t * texHf;
        const float ds0w = ds0 * texWf;
        const float ds1w = ds1 * texWf;
        const float dt0h = dt0 * texHf;
        const float dt1h = dt1 * texHf;
        const float dsdx = ds0w * a0 + ds1w * a1;
        const float dtdx = dt0h * a0 + dt1h * a1;
        const float dqdx = dq0 * a0 + dq1 * a1;
        const float drdx = dr0 * a0 + dr1 * a1;
        const float dgdx = dg0 * a0 + dg1 * a1;
        const float dbdx = db0 * a0 + db1 * a1;
        const float dadx = da0 * a0 + da1 * a1;
        const float dfogdx = dfog0 * a0 + dfog1 * a1;
        const bool affineQ = (std::fabs(dqdx) < 1.0e-7f);

        auto runCt16To32Loop = [&](auto blendFlag, auto linFlag)
        {
            constexpr bool kBlend = decltype(blendFlag)::value;
            constexpr bool kLin = decltype(linFlag)::value;
            const int totalW = maxX - minX;
            uint32_t localPx = 0u;
            for (int y = minY; y <= maxY; ++y, w0Row += b0, w1Row += b1)
            {
                int kMin = 0;
                int kMax = totalW;
                if (!clipEdgeSpan(w0Row, a0, invA0, kMin, kMax) ||
                    !clipEdgeSpan(w1Row, a1, invA1, kMin, kMax) ||
                    !clipEdgeSpan(1.0f - w0Row - w1Row, a2, invA2, kMin, kMax))
                    continue;

                const uint32_t uy = static_cast<uint32_t>(y);
                const RowAddr32 zRow = (zIs32or24 && (!zAlways || effZWrite)) ? RowAddr32::makeZ32(zbp, fbw, uy) : RowAddr32{};
                const RowAddr16 zRow16 = (zIs16 && (!zAlways || effZWrite)) ? RowAddr16::makeZ16(zbp, fbw, uy, zIs16S) : RowAddr16{};
                const RowAddr32 fbRow = RowAddr32::makeCT32(fbp, fbw, uy);

                const float fkMin = static_cast<float>(kMin);
                float w0 = w0Row + a0 * fkMin;
                float w1 = w1Row + a1 * fkMin;
                double zCur = zBase + dz0 * static_cast<double>(w0) + dz1 * static_cast<double>(w1);
                float is = sBase + ds0w * w0 + ds1w * w1;
                float it = tBase + dt0h * w0 + dt1h * w1;
                float iq = v2.q + dq0 * w0 + dq1 * w1;
                float rCur = static_cast<float>(v2.r) + dr0 * w0 + dr1 * w1;
                float gCur = static_cast<float>(v2.g) + dg0 * w0 + dg1 * w1;
                float bCur = static_cast<float>(v2.b) + db0 * w0 + db1 * w1;
                float aCur = static_cast<float>(v2.a) + da0 * w0 + da1 * w1;
                float fogCur = static_cast<float>(v2.fog) + dfog0 * w0 + dfog1 * w1;
                const int spanX0 = minX + kMin;
                const int spanX1 = minX + kMax;
                const float spanInvQ = affineQ ? (1.0f / fabsQ(iq)) : 0.0f;

                uint32_t cachedSv0 = UINT32_MAX, cachedSv1 = UINT32_MAX;
                RowAddr16 t16r0{}, t16r1{};

                for (int x = spanX0; x <= spanX1;
                     ++x, w0 += a0, w1 += a1, zCur += dzdx, is += dsdx, it += dtdx, iq += dqdx,
                         rCur += drdx, gCur += dgdx, bCur += dbdx, aCur += dadx, fogCur += dfogdx)
                {
                    const float w2 = 1.0f - w0 - w1;
                    if (w0 < -kEdgeEpsilon || w1 < -kEdgeEpsilon || w2 < -kEdgeEpsilon)
                        continue;
                    ++localPx;
                    const u32 zi = static_cast<u32>(zCur);
                    const uint32_t ux = static_cast<uint32_t>(x);
                    u32 zAddr = 0u;
                    if (!zAlways || effZWrite)
                        zAddr = zIs16 ? zRow16.addrAtX(ux) : zRow.addrAtX(ux);
                    if (!zAlways)
                    {
                        u32 storedZ;
                        if (zIs16)
                        {
                            storedZ = read16At(m_vram, zAddr);
                        }
                        else
                        {
                            storedZ = read32At(m_vram, zAddr);
                            if (!z32)
                                storedZ &= 0x00FFFFFFu;
                        }
                        if (ztestMethod == 2u ? (zi < storedZ) : (zi <= storedZ))
                            continue;
                    }

                    uint32_t vr = v2.r, vg = v2.g, vb = v2.b, va = v2.a;
                    if (iip)
                    {
                        vr = clampU8(static_cast<int>(rCur));
                        vg = clampU8(static_cast<int>(gCur));
                        vb = clampU8(static_cast<int>(bCur));
                        va = clampU8(static_cast<int>(aCur));
                    }

                    float invQ;
                    if (affineQ)
                    {
                        invQ = spanInvQ;
                    }
                    else
                    {
#if defined(_M_X64) || defined(__x86_64__) || defined(_M_IX86) || defined(__i386__)
                        const float aq = fabsQ(iq);
                        const __m128 qv = _mm_set_ss(aq);
                        __m128 rcp = _mm_rcp_ss(qv);
                        rcp = _mm_mul_ss(rcp, _mm_sub_ss(_mm_set_ss(2.0f), _mm_mul_ss(qv, rcp)));
                        invQ = _mm_cvtss_f32(rcp);
#else
                        invQ = 1.0f / fabsQ(iq);
#endif
                    }
                    const float texUf = is * invQ;
                    const float texVf = it * invQ;

                    uint32_t texel;
                    if constexpr (!kLin)
                    {
                        const int tx = static_cast<int>(texUf);
                        const int ty = static_cast<int>(texVf);
                        const uint32_t su = clampU ? static_cast<uint32_t>(std::clamp(tx, 0, texWm1)) : (static_cast<uint32_t>(tx) & maskU);
                        const uint32_t sv = clampV ? static_cast<uint32_t>(std::clamp(ty, 0, texHm1)) : (static_cast<uint32_t>(ty) & maskV);
                        if (sv != cachedSv0)
                        {
                            t16r0 = RowAddr16::makeCT16(tbp0, tbw, sv);
                            cachedSv0 = sv;
                        }
                        texel = applyTexa(state.texa, GS_PSM_CT16, Rgba5551ToRgba8888(read16At(m_vram, t16r0.addrAtX(su))));
                    }
                    else
                    {
                        uint32_t fx = 0u, fy = 0u;
                        const int u0 = fastFloor256(texUf - 0.5f, fx);
                        const int v0 = fastFloor256(texVf - 0.5f, fy);
                        const int u1 = u0 + 1;
                        const int v1 = v0 + 1;
                        const uint32_t su0 = clampU ? static_cast<uint32_t>(std::clamp(u0, 0, texWm1)) : (static_cast<uint32_t>(u0) & maskU);
                        const uint32_t su1 = clampU ? static_cast<uint32_t>(std::clamp(u1, 0, texWm1)) : (static_cast<uint32_t>(u1) & maskU);
                        const uint32_t sv0 = clampV ? static_cast<uint32_t>(std::clamp(v0, 0, texHm1)) : (static_cast<uint32_t>(v0) & maskV);
                        const uint32_t sv1 = clampV ? static_cast<uint32_t>(std::clamp(v1, 0, texHm1)) : (static_cast<uint32_t>(v1) & maskV);
                        if (sv0 != cachedSv0)
                        {
                            t16r0 = RowAddr16::makeCT16(tbp0, tbw, sv0);
                            cachedSv0 = sv0;
                        }
                        if (sv1 != cachedSv1)
                        {
                            t16r1 = RowAddr16::makeCT16(tbp0, tbw, sv1);
                            cachedSv1 = sv1;
                        }
                        auto readT16 = [&](uint32_t addr) -> uint32_t
                        {
                            return applyTexa(state.texa, GS_PSM_CT16, Rgba5551ToRgba8888(read16At(m_vram, addr)));
                        };
                        texel = swarBilinear(readT16(t16r0.addrAtX(su0)),
                                             readT16(t16r0.addrAtX(su1)),
                                             readT16(t16r1.addrAtX(su0)),
                                             readT16(t16r1.addrAtX(su1)),
                                             fx, fy);
                    }

                    uint32_t r, g, b;
                    const uint8_t ta = static_cast<uint8_t>((texel >> 24u) & 0xFFu);
                    uint8_t a;
                    if (isModulate)
                    {
                        r = clampU8(static_cast<int>(((texel & 0xFFu) * vr) >> 7u));
                        g = clampU8(static_cast<int>((((texel >> 8u) & 0xFFu) * vg) >> 7u));
                        b = clampU8(static_cast<int>((((texel >> 16u) & 0xFFu) * vb) >> 7u));
                        a = tcc ? clampU8(static_cast<int>((static_cast<uint32_t>(ta) * va) >> 7u)) : static_cast<uint8_t>(va);
                    }
                    else
                    {
                        r = texel & 0xFFu;
                        g = (texel >> 8u) & 0xFFu;
                        b = (texel >> 16u) & 0xFFu;
                        a = tcc ? ta : static_cast<uint8_t>(va);
                    }

                    if (!effAlphaAlways && !passesAlphaTest(ctx.test, a))
                        continue;

                    if (fge)
                    {
                        const uint32_t fog = clampU8(static_cast<int>(fogCur));
                        const uint32_t invFog = 255u - fog;
                        r = ((fog * r) >> 8u) + ((invFog * fogR) >> 8u);
                        g = ((fog * g) >> 8u) + ((invFog * fogG) >> 8u);
                        b = ((fog * b) >> 8u) + ((invFog * fogB) >> 8u);
                    }

                    const uint32_t fbAddr = fbRow.addrAtX(ux);
                    const bool needFbRead = kBlend || keepDstAlpha;
                    const uint32_t fbrgba = needFbRead ? read32At(m_vram, fbAddr) : 0u;
                    if constexpr (kBlend)
                    {
                        const int dr = static_cast<int>(fbrgba & 0xFFu);
                        const int dg = static_cast<int>((fbrgba >> 8u) & 0xFFu);
                        const int db = static_cast<int>((fbrgba >> 16u) & 0xFFu);
                        const int da = isCt24 ? 0x80 : static_cast<int>((fbrgba >> 24u) & 0xFFu);
                        const int cAlpha = (csel == 0u) ? static_cast<int>(a) : (csel == 1u) ? da : static_cast<int>(fix);
                        if (asel == 0u && bsel == 1u && dsel == 1u)
                        {
                            r = clampU8((((static_cast<int>(r) - dr) * cAlpha) >> 7) + dr);
                            g = clampU8((((static_cast<int>(g) - dg) * cAlpha) >> 7) + dg);
                            b = clampU8((((static_cast<int>(b) - db) * cAlpha) >> 7) + db);
                        }
                        else
                        {
                            auto blendCh = [&](int cs, int cd) -> uint32_t
                            {
                                const int av = (asel == 0u) ? cs : (asel == 1u) ? cd : 0;
                                const int bv = (bsel == 0u) ? cs : (bsel == 1u) ? cd : 0;
                                const int dv = (dsel == 0u) ? cs : (dsel == 1u) ? cd : 0;
                                return clampU8((((av - bv) * cAlpha) >> 7) + dv);
                            };
                            r = blendCh(static_cast<int>(r), dr);
                            g = blendCh(static_cast<int>(g), dg);
                            b = blendCh(static_cast<int>(b), db);
                        }
                    }

                    const uint8_t finalA = (!keepDstAlpha && fbaSet) ? static_cast<uint8_t>(a | 0x80u) : a;
                    const uint32_t outAlpha = keepDstAlpha ? (fbrgba & 0xFF000000u) : (static_cast<uint32_t>(finalA) << 24u);
                    write32At(m_vram, fbAddr, r | (g << 8u) | (b << 16u) | outAlpha);

                    if (effZWrite)
                    {
                        if (zIs16)
                            write16At(m_vram, zAddr, static_cast<uint16_t>(zi));
                        else if (z32)
                            write32At(m_vram, zAddr, zi);
                        else
                            write32At(m_vram, zAddr, (read32At(m_vram, zAddr) & 0xFF000000u) | (zi & 0x00FFFFFFu));
                    }
                }
            }
            outPixels += localPx;
            s_triFastPx.fetch_add(localPx, std::memory_order_relaxed);
        };

        auto dispatchLin16To32 = [&](auto blendFlag)
        {
            if (lin)
                runCt16To32Loop(blendFlag, std::true_type{});
            else
                runCt16To32Loop(blendFlag, std::false_type{});
        };
        if (!alphaBlendEnabled)
            dispatchLin16To32(std::false_type{});
        else
            dispatchLin16To32(std::true_type{});
        return;
    }

    const bool fastUntextured =
        !tme && fbIs32or24 && (zIs32or24 || zIs16) && ztestMethod >= 1u &&
        fastAlphaTest && !dateEnabled && fastBlend;

    if (fastUntextured)
    {
        const bool isCt24 = (fpsm == GS_PSM_CT24);
        const bool zAlways = (ztestMethod == 1u);
        const bool z32 = (zpsm == GS_PSM_Z32);
        const bool fbNoWrite = (fbmsk == 0xFFFFFFFFu) || (isCt24 && fbmsk == 0x00FFFFFFu);
        const bool fbAlphaOnly = (!alphaBlendEnabled && !isCt24 && fbmsk == 0x00FFFFFFu);
        const uint32_t fogR = state.fogR;
        const uint32_t fogG = state.fogG;
        const uint32_t fogB = state.fogB;

        auto runUntexLoop = [&](auto blendFlag)
        {
            constexpr bool kBlend = decltype(blendFlag)::value;
            const int totalW = maxX - minX;
            uint32_t localPx = 0u;
            for (int y = minY; y <= maxY; ++y, w0Row += b0, w1Row += b1)
            {
                int kMin = 0;
                int kMax = totalW;
                if (!clipEdgeSpan(w0Row, a0, invA0, kMin, kMax) ||
                    !clipEdgeSpan(w1Row, a1, invA1, kMin, kMax) ||
                    !clipEdgeSpan(1.0f - w0Row - w1Row, a2, invA2, kMin, kMax))
                    continue;

                const uint32_t uy = static_cast<uint32_t>(y);
                const RowAddr32 zRow = (zIs32or24 && (!zAlways || effZWrite)) ? RowAddr32::makeZ32(zbp, fbw, uy) : RowAddr32{};
                const RowAddr16 zRow16 = (zIs16 && (!zAlways || effZWrite)) ? RowAddr16::makeZ16(zbp, fbw, uy, zIs16S) : RowAddr16{};
                const RowAddr32 fbRow = !fbNoWrite ? RowAddr32::makeCT32(fbp, fbw, uy) : RowAddr32{};

                const float fkMin = static_cast<float>(kMin);
                float w0 = w0Row + a0 * fkMin;
                float w1 = w1Row + a1 * fkMin;
                double zCur = zBase + dz0 * static_cast<double>(w0) + dz1 * static_cast<double>(w1);
                const int spanX0 = minX + kMin;
                const int spanX1 = minX + kMax;

                for (int x = spanX0; x <= spanX1; ++x, w0 += a0, w1 += a1, zCur += dzdx)
                {
                    const float w2 = 1.0f - w0 - w1;
                    if (w0 < -kEdgeEpsilon || w1 < -kEdgeEpsilon || w2 < -kEdgeEpsilon)
                        continue;
                    ++localPx;
                    const u32 zi = static_cast<u32>(zCur);
                    const uint32_t ux = static_cast<uint32_t>(x);
                    u32 zAddr = 0u;
                    if (!zAlways || effZWrite)
                        zAddr = zIs16 ? zRow16.addrAtX(ux) : zRow.addrAtX(ux);
                    if (!zAlways)
                    {
                        u32 storedZ;
                        if (zIs16)
                        {
                            storedZ = read16At(m_vram, zAddr);
                        }
                        else
                        {
                            storedZ = read32At(m_vram, zAddr);
                            if (!z32)
                                storedZ &= 0x00FFFFFFu;
                        }
                        if (ztestMethod == 2u ? (zi < storedZ) : (zi <= storedZ))
                            continue;
                    }

                    uint32_t r = v2.r, g = v2.g, b = v2.b;
                    uint8_t a = v2.a;
                    if (iip)
                    {
                        if (!fbNoWrite && !fbAlphaOnly)
                        {
                            r = clampU8(static_cast<int>(static_cast<float>(v2.r) + dr0 * w0 + dr1 * w1));
                            g = clampU8(static_cast<int>(static_cast<float>(v2.g) + dg0 * w0 + dg1 * w1));
                            b = clampU8(static_cast<int>(static_cast<float>(v2.b) + db0 * w0 + db1 * w1));
                        }
                        if (!effAlphaAlways || !fbNoWrite)
                            a = clampU8(static_cast<int>(static_cast<float>(v2.a) + da0 * w0 + da1 * w1));
                    }

                    if (!effAlphaAlways && !passesAlphaTest(ctx.test, a))
                        continue;

                    if (!fbNoWrite)
                    {
                        if (fbAlphaOnly)
                        {
                            const uint8_t finalA = fbaSet ? static_cast<uint8_t>(a | 0x80u) : a;
                            m_vram[(fbRow.addrAtX(ux) + 3u) & kVramMask8] = finalA;
                        }
                        else
                        {
                            if (fge)
                            {
                                const uint32_t fog = clampU8(static_cast<int>(static_cast<float>(v2.fog) + dfog0 * w0 + dfog1 * w1));
                                const uint32_t invFog = 255u - fog;
                                r = ((fog * r) >> 8u) + ((invFog * fogR) >> 8u);
                                g = ((fog * g) >> 8u) + ((invFog * fogG) >> 8u);
                                b = ((fog * b) >> 8u) + ((invFog * fogB) >> 8u);
                            }

                            const uint32_t fbAddr = fbRow.addrAtX(ux);
                            const bool needFbRead = kBlend || isCt24 || fbmsk != 0u;
                            const uint32_t rawFb = needFbRead ? read32At(m_vram, fbAddr) : 0u;
                            const uint32_t fbrgba = isCt24 ? ((rawFb & 0x00FFFFFFu) | 0x80000000u) : rawFb;
                            if constexpr (kBlend)
                            {
                                const int dr = static_cast<int>(fbrgba & 0xFFu);
                                const int dg = static_cast<int>((fbrgba >> 8u) & 0xFFu);
                                const int db = static_cast<int>((fbrgba >> 16u) & 0xFFu);
                                const int da = static_cast<int>((fbrgba >> 24u) & 0xFFu);
                                const int cAlpha = (csel == 0u) ? static_cast<int>(a) : (csel == 1u) ? da : static_cast<int>(fix);
                                if (asel == 0u && bsel == 1u && dsel == 1u)
                                {
                                    r = clampU8((((static_cast<int>(r) - dr) * cAlpha) >> 7) + dr);
                                    g = clampU8((((static_cast<int>(g) - dg) * cAlpha) >> 7) + dg);
                                    b = clampU8((((static_cast<int>(b) - db) * cAlpha) >> 7) + db);
                                }
                                else
                                {
                                    auto blendCh = [&](int cs, int cd) -> uint32_t
                                    {
                                        const int av = (asel == 0u) ? cs : (asel == 1u) ? cd : 0;
                                        const int bv = (bsel == 0u) ? cs : (bsel == 1u) ? cd : 0;
                                        const int dv = (dsel == 0u) ? cs : (dsel == 1u) ? cd : 0;
                                        return clampU8((((av - bv) * cAlpha) >> 7) + dv);
                                    };
                                    r = blendCh(static_cast<int>(r), dr);
                                    g = blendCh(static_cast<int>(g), dg);
                                    b = blendCh(static_cast<int>(b), db);
                                }
                            }

                            const uint8_t finalA = (!isCt24 && fbaSet) ? static_cast<uint8_t>(a | 0x80u) : a;
                            uint32_t pixel = r | (g << 8u) | (b << 16u) | (static_cast<uint32_t>(finalA) << 24u);
                            if (fbmsk != 0u)
                                pixel = (pixel & ~fbmsk) | (fbrgba & fbmsk);
                            if (isCt24)
                                pixel = (pixel & 0x00FFFFFFu) | (rawFb & 0xFF000000u);
                            write32At(m_vram, fbAddr, pixel);
                        }
                    }

                    if (effZWrite)
                    {
                        if (zIs16)
                            write16At(m_vram, zAddr, static_cast<uint16_t>(zi));
                        else if (z32)
                            write32At(m_vram, zAddr, zi);
                        else
                            write32At(m_vram, zAddr, (read32At(m_vram, zAddr) & 0xFF000000u) | (zi & 0x00FFFFFFu));
                    }
                }
            }
            outPixels += localPx;
            s_triFastPx.fetch_add(localPx, std::memory_order_relaxed);
        };

        if (!alphaBlendEnabled)
            runUntexLoop(std::false_type{});
        else
            runUntexLoop(std::true_type{});
        return;
    }

    uint32_t genTriPx = 0u;
    const int totalW = maxX - minX;
    for (int y = minY; y <= maxY; ++y, w0Row += b0, w1Row += b1)
    {
        int kMin = 0;
        int kMax = totalW;
        if (!clipEdgeSpan(w0Row, a0, invA0, kMin, kMax) ||
            !clipEdgeSpan(w1Row, a1, invA1, kMin, kMax) ||
            !clipEdgeSpan(1.0f - w0Row - w1Row, a2, invA2, kMin, kMax))
            continue;

        const uint32_t uy = static_cast<uint32_t>(y);
        const RowAddr32 zRow = zIs32or24 ? RowAddr32::makeZ32(zbp, fbw, uy) : RowAddr32{};
        const RowAddr16 zRow16 = zIs16 ? RowAddr16::makeZ16(zbp, fbw, uy, zIs16S) : RowAddr16{};
        const RowAddr32 fbRow = fbIs32or24 ? RowAddr32::makeCT32(fbp, fbw, uy) : RowAddr32{};

        const float fkMin = static_cast<float>(kMin);
        float w0 = w0Row + a0 * fkMin;
        float w1 = w1Row + a1 * fkMin;
        double zCur = zBase + dz0 * static_cast<double>(w0) + dz1 * static_cast<double>(w1);
        const int spanX0 = minX + kMin;
        const int spanX1 = minX + kMax;

        for (int x = spanX0; x <= spanX1; ++x, w0 += a0, w1 += a1, zCur += dzdx)
        {
            const float w2 = 1.0f - w0 - w1;
            if (w0 < -kEdgeEpsilon || w1 < -kEdgeEpsilon || w2 < -kEdgeEpsilon)
                continue;

            ++genTriPx;
            const u32 zi = static_cast<u32>(zCur);
            const uint32_t ux = static_cast<uint32_t>(x);

            u32 zAddr = 0u;
            bool zAlreadyTested = false;
            if (canEarlyZ)
            {
                u32 storedZ;
                if (zIs32or24)
                {
                    zAddr = zRow.addrAtX(ux);
                    storedZ = read32At(m_vram, zAddr);
                    if (zpsm == GS_PSM_Z24)
                        storedZ &= 0x00FFFFFFu;
                }
                else if (zIs16)
                {
                    zAddr = zRow16.addrAtX(ux);
                    storedZ = read16At(m_vram, zAddr);
                }
                else
                {
                    storedZ = ReadVramUnlocked(zpsm, zbp, fbw, x, y);
                }
                if (ztestMethod == 2u ? (zi < storedZ) : (zi <= storedZ))
                    continue;
                zAlreadyTested = true;
            }

            uint8_t r, g, b, a;
            if (iip)
            {
                r = clampU8(static_cast<int>(static_cast<float>(v2.r) + dr0 * w0 + dr1 * w1));
                g = clampU8(static_cast<int>(static_cast<float>(v2.g) + dg0 * w0 + dg1 * w1));
                b = clampU8(static_cast<int>(static_cast<float>(v2.b) + db0 * w0 + db1 * w1));
                a = clampU8(static_cast<int>(static_cast<float>(v2.a) + da0 * w0 + da1 * w1));
            }
            else
            {
                r = v2.r;
                g = v2.g;
                b = v2.b;
                a = v2.a;
            }

            if (tme)
            {
                uint32_t texel;
                if (fst)
                {
                    const uint16_t iu = static_cast<uint16_t>(static_cast<float>(v2.u) + du0 * w0 + du1 * w1);
                    const uint16_t iv = static_cast<uint16_t>(static_cast<float>(v2.v) + dv0 * w0 + dv1 * w1);
                    texel = sampleTextureFast(state, m_vram, clut, 0.0f, 0.0f, 1.0f, iu, iv);
                }
                else
                {
                    const float is = v2.s + ds0 * w0 + ds1 * w1;
                    const float it = v2.t + dt0 * w0 + dt1 * w1;
                    const float iq = v2.q + dq0 * w0 + dq1 * w1;
                    texel = sampleTextureFast(state, m_vram, clut, is, it, iq, 0u, 0u);
                }
                const uint8_t tr = static_cast<uint8_t>(texel & 0xFFu);
                const uint8_t tg = static_cast<uint8_t>((texel >> 8u) & 0xFFu);
                const uint8_t tb = static_cast<uint8_t>((texel >> 16u) & 0xFFu);
                const uint8_t ta = static_cast<uint8_t>((texel >> 24u) & 0xFFu);
                const TextureCombineResult color = combineTexture(tex, r, g, b, a, tr, tg, tb, ta);
                r = color.r;
                g = color.g;
                b = color.b;
                a = color.a;
            }

            if (fge)
            {
                const uint32_t fog = clampU8(static_cast<int>(static_cast<float>(v2.fog) + dfog0 * w0 + dfog1 * w1));
                const uint32_t inverseFog = 255u - fog;
                r = static_cast<uint8_t>(((fog * r) >> 8u) + ((inverseFog * state.fogR) >> 8u));
                g = static_cast<uint8_t>(((fog * g) >> 8u) + ((inverseFog * state.fogG) >> 8u));
                b = static_cast<uint8_t>(((fog * b) >> 8u) + ((inverseFog * state.fogB) >> 8u));
            }

            const PixelWriteMask writeMask = alphaTestAlways ? PixelWriteMask{} : classifyAlphaTest(ctx.test, a, static_cast<uint8_t>(fpsm));
            if (!writeMask.writesAnything())
                continue;

            const bool writesFb = writeMask.writesFramebuffer();
            const bool preserveDestinationAlpha = writeMask.writeRgb && !writeMask.writeAlpha && fpsm == GS_PSM_CT32;
            const bool frmw = dateApplicable || (writesFb && (fbmsk != 0u || alphaBlendEnabled || preserveDestinationAlpha));

            u32 fbAddr = 0u;
            u32 rawFramebufferPixel = 0u;
            u32 fbrgba = 0u;
            if (frmw)
            {
                if (fbIs32or24)
                {
                    fbAddr = fbRow.addrAtX(ux);
                    rawFramebufferPixel = read32At(m_vram, fbAddr);
                    if (fpsm == GS_PSM_CT24)
                    {
                        rawFramebufferPixel &= 0x00FFFFFFu;
                        fbrgba = rawFramebufferPixel | 0x80000000u;
                    }
                    else
                    {
                        fbrgba = rawFramebufferPixel;
                    }
                }
                else
                {
                    rawFramebufferPixel = ReadVramUnlocked(fpsm, fbp, fbw, x, y);
                    fbrgba = fbIs16 ? Rgba5551ToRgba8888(rawFramebufferPixel) : rawFramebufferPixel;
                }
                if (dateApplicable && !passesDestinationAlphaTest(ctx.test, static_cast<uint8_t>(fpsm), rawFramebufferPixel))
                    continue;
            }

            if (!zAlreadyTested && ztestMethod >= 2u)
            {
                u32 storedZ;
                if (zIs32or24)
                {
                    zAddr = zRow.addrAtX(ux);
                    storedZ = read32At(m_vram, zAddr);
                    if (zpsm == GS_PSM_Z24)
                        storedZ &= 0x00FFFFFFu;
                }
                else if (zIs16)
                {
                    zAddr = zRow16.addrAtX(ux);
                    storedZ = read16At(m_vram, zAddr);
                }
                else
                {
                    storedZ = ReadVramUnlocked(zpsm, zbp, fbw, x, y);
                }
                if (ztestMethod == 2u ? (zi < storedZ) : (zi <= storedZ))
                    continue;
            }

            if (writesFb)
            {
                if (alphaBlendEnabled && !(pabe && (a & 0x80u) == 0u))
                {
                    const int dr = static_cast<int>(fbrgba & 0xFFu);
                    const int dg = static_cast<int>((fbrgba >> 8u) & 0xFFu);
                    const int db = static_cast<int>((fbrgba >> 16u) & 0xFFu);
                    const int da = static_cast<int>((fbrgba >> 24u) & 0xFFu);
                    const int cAlpha = (csel == 0u) ? static_cast<int>(a) : (csel == 1u) ? da : static_cast<int>(fix);
                    auto blendCh = [&](int cs, int cd) -> uint8_t
                    {
                        const int av = (asel == 0u) ? cs : (asel == 1u) ? cd : 0;
                        const int bv = (bsel == 0u) ? cs : (bsel == 1u) ? cd : 0;
                        const int dv = (dsel == 0u) ? cs : (dsel == 1u) ? cd : 0;
                        return clampU8((((av - bv) * cAlpha) >> 7) + dv);
                    };
                    r = blendCh(r, dr);
                    g = blendCh(g, dg);
                    b = blendCh(b, db);
                }

                if (writeMask.writeAlpha && fbaSet)
                    a = static_cast<uint8_t>(a | 0x80u);

                u32 pixel = pack32(r, g, b, a);
                if (fbmsk != 0u)
                    pixel = (pixel & ~fbmsk) | (fbrgba & fbmsk);
                if (preserveDestinationAlpha)
                    pixel = (pixel & 0x00FFFFFFu) | (fbrgba & 0xFF000000u);

                if (fpsm == GS_PSM_CT32)
                {
                    if (!frmw)
                        fbAddr = fbRow.addrAtX(ux);
                    write32At(m_vram, fbAddr, pixel);
                }
                else if (fpsm == GS_PSM_CT24)
                {
                    if (!frmw)
                        fbAddr = fbRow.addrAtX(ux);
                    const u32 oldWord = read32At(m_vram, fbAddr);
                    write32At(m_vram, fbAddr, (oldWord & 0xFF000000u) | (pixel & 0x00FFFFFFu));
                }
                else
                {
                    if (fbIs16)
                        pixel = Rgba8888ToRgba5551(pixel);
                    WriteVramUnlocked(fpsm, fbp, fbw, x, y, pixel);
                }
            }

            if (writeMask.writeDepth && zWriteEnabled)
            {
                if (zpsm == GS_PSM_Z32)
                {
                    if (!zAlreadyTested && ztestMethod < 2u)
                        zAddr = zRow.addrAtX(ux);
                    write32At(m_vram, zAddr, zi);
                }
                else if (zpsm == GS_PSM_Z24)
                {
                    if (!zAlreadyTested && ztestMethod < 2u)
                        zAddr = zRow.addrAtX(ux);
                    const u32 oldZ = read32At(m_vram, zAddr);
                    write32At(m_vram, zAddr, (oldZ & 0xFF000000u) | (zi & 0x00FFFFFFu));
                }
                else if (zIs16)
                {
                    if (!zAlreadyTested && ztestMethod < 2u)
                        zAddr = zRow16.addrAtX(ux);
                    write16At(m_vram, zAddr, static_cast<uint16_t>(zi));
                }
                else
                {
                    WriteVramUnlocked(zpsm, zbp, fbw, x, y, zi);
                }
            }
        }
    }
    if (genTriPx > 0u)
    {
        if (msae_perf::enabled())
        {
            static std::atomic<uint32_t> s_triGenStateLogs{0u};
            static const auto s_triGenStartT = std::chrono::steady_clock::now();
            if (genTriPx >= 64u &&
                s_triGenStateLogs.load(std::memory_order_relaxed) < 8u &&
                std::chrono::duration<double>(std::chrono::steady_clock::now() - s_triGenStartT).count() >= 45.0 &&
                s_triGenStateLogs.fetch_add(1u, std::memory_order_relaxed) < 8u)
            {
                std::fprintf(stderr,
                             "[gs:tri_gen] tme=%d fst=%d tpsm=0x%x tfx=%u clamp=0x%llx fpsm=0x%x fbmsk=0x%x zpsm=0x%x ztst=%u test=0x%llx fba=%d abe=%d alpha=0x%llx pabe=%d px=%u\n",
                             tme ? 1 : 0, fst ? 1 : 0, static_cast<unsigned>(tex.psm), static_cast<unsigned>(tex.tfx),
                             static_cast<unsigned long long>(ctx.clamp), static_cast<unsigned>(fpsm), fbmsk,
                             static_cast<unsigned>(zpsm), ztestMethod, static_cast<unsigned long long>(ctx.test),
                             fbaSet ? 1 : 0, alphaBlendEnabled ? 1 : 0, static_cast<unsigned long long>(ctx.alpha),
                             pabe ? 1 : 0, genTriPx);
            }
        }
        outPixels += genTriPx;
        s_triGenPx.fetch_add(genTriPx, std::memory_order_relaxed);
    }
}

void GSCpuBackend::DrawLineStrip(const GSPrimitiveBatch &batch,
                                 int stripY0,
                                 int stripY1,
                                 uint32_t &outPixels)
{
    const GSDrawState &state = batch.state;
    const GSVertex &v0 = batch.vertices[0];
    const GSVertex &v1 = batch.vertices[1];
    const auto &ctx = state.context;

    const int ofx = ctx.xyoffset.ofx >> 4;
    const int ofy = ctx.xyoffset.ofy >> 4;

    int x0 = static_cast<int>(v0.x) - ofx;
    int y0 = static_cast<int>(v0.y) - ofy;
    const int x1 = static_cast<int>(v1.x) - ofx;
    const int y1 = static_cast<int>(v1.y) - ofy;

    const int dx = std::abs(x1 - x0);
    const int dy = -std::abs(y1 - y0);
    const int sx = (x0 < x1) ? 1 : -1;
    const int sy = (y0 < y1) ? 1 : -1;
    int err = dx + dy;

    int totalSteps = std::max(std::abs(x1 - x0), std::abs(y1 - y0));
    if (totalSteps == 0)
        totalSteps = 1;
    int step = 0;

    for (;;)
    {
        if (y0 >= stripY0 && y0 <= stripY1)
        {
            const float t = static_cast<float>(step) / static_cast<float>(totalSteps);
            uint8_t r, g, b, a;
            if (state.prim.iip)
            {
                r = clampU8(static_cast<int>(v0.r + (v1.r - v0.r) * t));
                g = clampU8(static_cast<int>(v0.g + (v1.g - v0.g) * t));
                b = clampU8(static_cast<int>(v0.b + (v1.b - v0.b) * t));
                a = clampU8(static_cast<int>(v0.a + (v1.a - v0.a) * t));
            }
            else
            {
                r = v1.r;
                g = v1.g;
                b = v1.b;
                a = v1.a;
            }
            const double z = (v0.z + (v1.z - v0.z) * t);
            const uint8_t fog = clampU8(static_cast<int>(v0.fog + (v1.fog - v0.fog) * t));
            ++outPixels;
            WritePixel(state, x0, y0, static_cast<u32>(z), r, g, b, a, fog);
        }

        if (x0 == x1 && y0 == y1)
            break;

        const int e2 = 2 * err;
        if (e2 >= dy)
        {
            err += dy;
            x0 += sx;
        }
        if (e2 <= dx)
        {
            err += dx;
            y0 += sy;
        }
        ++step;
    }
}

void GSCpuBackend::DrawSprite(const GSPrimitiveBatch &batch)
{
    const GSDrawState &state = batch.state;
    const GSVertex &v0 = batch.vertices[0];
    const GSVertex &v1 = batch.vertices[1];
    const auto &ctx = state.context;

    int ofx = ctx.xyoffset.ofx >> 4;
    int ofy = ctx.xyoffset.ofy >> 4;

    int x0 = static_cast<int>(v0.x) - ofx;
    int y0 = static_cast<int>(v0.y) - ofy;
    int x1 = static_cast<int>(v1.x) - ofx;
    int y1 = static_cast<int>(v1.y) - ofy;
    u32 z1 = static_cast<u32>(v1.z);

    if (x0 > x1)
        std::swap(x0, x1);
    if (y0 > y1)
        std::swap(y0, y1);

    const int unclippedX0 = x0;
    const int unclippedY0 = y0;
    const int spanX = std::max(1, x1 - x0);
    const int spanY = std::max(1, y1 - y0);
    const int unclippedX1 = unclippedX0 + spanX - 1;
    const int unclippedY1 = unclippedY0 + spanY - 1;

    // If the sprite rectangle is fully outside scissor, nothing should render.
    if (unclippedX1 < ctx.scissor.x0 || unclippedX0 > ctx.scissor.x1 ||
        unclippedY1 < ctx.scissor.y0 || unclippedY0 > ctx.scissor.y1)
        return;

    const int drawX0 = clampInt(unclippedX0, ctx.scissor.x0, ctx.scissor.x1);
    const int drawY0 = clampInt(unclippedY0, ctx.scissor.y0, ctx.scissor.y1);
    const int drawX1 = clampInt(unclippedX1, ctx.scissor.x0, ctx.scissor.x1);
    const int drawY1 = clampInt(unclippedY1, ctx.scissor.y0, ctx.scissor.y1);

    const uint64_t alphaReg = ctx.alpha;
    const uint8_t alphaMode = static_cast<uint8_t>(alphaReg & 0xFFu);
    const uint8_t alphaFix = static_cast<uint8_t>((alphaReg >> 32) & 0xFFu);

    uint8_t r = v1.r, g = v1.g, b = v1.b, a = v1.a;

    if (state.prim.tme)
    {
        const auto &tex = ctx.tex0;
        const int texW = state.textureWidth;
        const int texH = state.textureHeight;

        float u0f, v0f, u1f, v1f;
        if (state.prim.fst)
        {
            u0f = static_cast<float>(v0.u >> 4);
            v0f = static_cast<float>(v0.v >> 4);
            u1f = static_cast<float>(v1.u >> 4);
            v1f = static_cast<float>(v1.v >> 4);
        }
        else
        {
            const float q0 = fabsQ(v0.q);
            const float q1 = fabsQ(v1.q);
            u0f = (v0.s / q0) * static_cast<float>(texW);
            v0f = (v0.t / q0) * static_cast<float>(texH);
            u1f = (v1.s / q1) * static_cast<float>(texW);
            v1f = (v1.t / q1) * static_cast<float>(texH);
        }

        float spriteW = static_cast<float>(spanX);
        float spriteH = static_cast<float>(spanY);
        if (spriteW < 1.0f)
            spriteW = 1.0f;
        if (spriteH < 1.0f)
            spriteH = 1.0f;

        for (int y = drawY0; y <= drawY1; ++y)
        {
            float ty = (static_cast<float>(y - unclippedY0) + 0.5f) / spriteH;
            float texVf = v0f + (v1f - v0f) * ty;

            for (int x = drawX0; x <= drawX1; ++x)
            {
                float tx = (static_cast<float>(x - unclippedX0) + 0.5f) / spriteW;
                float texUf = u0f + (u1f - u0f) * tx;
                uint32_t texel = 0xFFFF00FFu;
                if (state.prim.fst)
                {
                    const int fixedU = static_cast<int>((texUf * 16.0f) + 0.5f);
                    const int fixedV = static_cast<int>((texVf * 16.0f) + 0.5f);
                    const uint16_t sampleU = static_cast<uint16_t>(clampInt(fixedU, 0, 0xFFFF));
                    const uint16_t sampleV = static_cast<uint16_t>(clampInt(fixedV, 0, 0xFFFF));
                    texel = SampleTexture(state, 0.0f, 0.0f, 1.0f, sampleU, sampleV);
                }
                else
                {
                    texel = SampleTexture(state, texUf / static_cast<float>(texW), texVf / static_cast<float>(texH), 1.0f, 0u, 0u);
                }

                uint8_t tr = static_cast<uint8_t>(texel & 0xFF);
                uint8_t tg = static_cast<uint8_t>((texel >> 8) & 0xFF);
                uint8_t tb = static_cast<uint8_t>((texel >> 16) & 0xFF);
                uint8_t ta = static_cast<uint8_t>((texel >> 24) & 0xFF);

                const TextureCombineResult color = combineTexture(tex, r, g, b, a, tr, tg, tb, ta);
                WritePixel(state, x, y, z1, color.r, color.g, color.b, color.a, v1.fog);
            }
        }
    }
    else
    {
        for (int y = drawY0; y <= drawY1; ++y)
            for (int x = drawX0; x <= drawX1; ++x)
                WritePixel(state, x, y, z1, r, g, b, a, v1.fog);
    }
}

void GSCpuBackend::DrawTriangle(const GSPrimitiveBatch &batch)
{
    const GSDrawState &state = batch.state;
    const GSVertex &v0 = batch.vertices[0];
    const GSVertex &v1 = batch.vertices[1];
    const GSVertex &v2 = batch.vertices[2];
    const auto &ctx = state.context;

    int ofx = ctx.xyoffset.ofx >> 4;
    int ofy = ctx.xyoffset.ofy >> 4;

    float fx0 = v0.x - static_cast<float>(ofx);
    float fy0 = v0.y - static_cast<float>(ofy);
    float fx1 = v1.x - static_cast<float>(ofx);
    float fy1 = v1.y - static_cast<float>(ofy);
    float fx2 = v2.x - static_cast<float>(ofx);
    float fy2 = v2.y - static_cast<float>(ofy);

    int minX = static_cast<int>(std::floor(std::min({fx0, fx1, fx2})));
    int maxX = static_cast<int>(std::ceil(std::max({fx0, fx1, fx2})));
    int minY = static_cast<int>(std::floor(std::min({fy0, fy1, fy2})));
    int maxY = static_cast<int>(std::ceil(std::max({fy0, fy1, fy2})));

    minX = clampInt(minX, ctx.scissor.x0, ctx.scissor.x1);
    maxX = clampInt(maxX, ctx.scissor.x0, ctx.scissor.x1);
    minY = clampInt(minY, ctx.scissor.y0, ctx.scissor.y1);
    maxY = clampInt(maxY, ctx.scissor.y0, ctx.scissor.y1);
    if (minX > maxX || minY > maxY)
        return;

    float denom = (fy1 - fy2) * (fx0 - fx2) + (fx2 - fx1) * (fy0 - fy2);
    if (std::fabs(denom) < 0.001f)
        return;

    const u32 ztestMethod = static_cast<u32>((ctx.test >> 17) & 3u);
    if (ztestMethod == 0u)
        return;

    const u32 fbw = std::max<u32>(ctx.frame.fbw, 1u);
    const u32 zbp = GSInternal::framePageBaseToBlock(ctx.zbuf.zbp);
    const u32 zpsm = ctx.zbuf.psm;
    const bool alphaTestAlways = ((ctx.test & 1u) == 0u) || (((ctx.test >> 1) & 7u) == 1u);
    const bool dateEnabled = ((ctx.test >> 14) & 1u) != 0u;
    const bool canEarlyZ = alphaTestAlways && !dateEnabled && (ztestMethod == 2u || ztestMethod == 3u);

    const float winding = (denom < 0.0f) ? -1.0f : 1.0f;
    const float invAbsDenom = 1.0f / std::fabs(denom);
    constexpr float kEdgeEpsilon = 1.0e-4f;

    const float a0 = (fy1 - fy2) * winding * invAbsDenom;
    const float b0 = (fx2 - fx1) * winding * invAbsDenom;
    const float a1 = (fy2 - fy0) * winding * invAbsDenom;
    const float b1 = (fx0 - fx2) * winding * invAbsDenom;

    const float px0 = static_cast<float>(minX) + 0.5f;
    const float py0 = static_cast<float>(minY) + 0.5f;
    float w0Row = a0 * (px0 - fx2) + b0 * (py0 - fy2);
    float w1Row = a1 * (px0 - fx2) + b1 * (py0 - fy2);

    for (int y = minY; y <= maxY; ++y, w0Row += b0, w1Row += b1)
    {
        float w0 = w0Row;
        float w1 = w1Row;
        for (int x = minX; x <= maxX; ++x, w0 += a0, w1 += a1)
        {
            const float w2 = 1.0f - w0 - w1;

            if (w0 < -kEdgeEpsilon || w1 < -kEdgeEpsilon || w2 < -kEdgeEpsilon)
                continue;

            const double z = v0.z * w0 + v1.z * w1 + v2.z * w2;
            const u32 zi = static_cast<u32>(z + 0.5);
            if (canEarlyZ)
            {
                const u32 storedZ = ReadVramUnlocked(zpsm, zbp, fbw, x, y);
                if (ztestMethod == 2u ? (zi < storedZ) : (zi <= storedZ))
                    continue;
            }

            uint8_t r, g, b, a;
            if (state.prim.iip)
            {
                r = clampU8(static_cast<int>(v0.r * w0 + v1.r * w1 + v2.r * w2));
                g = clampU8(static_cast<int>(v0.g * w0 + v1.g * w1 + v2.g * w2));
                b = clampU8(static_cast<int>(v0.b * w0 + v1.b * w1 + v2.b * w2));
                a = clampU8(static_cast<int>(v0.a * w0 + v1.a * w1 + v2.a * w2));
            }
            else
            {
                r = v2.r;
                g = v2.g;
                b = v2.b;
                a = v2.a;
            }

            if (state.prim.tme)
            {
                float is, it, iq;
                uint16_t iu, iv;
                if (state.prim.fst)
                {
                    iu = static_cast<uint16_t>(v0.u * w0 + v1.u * w1 + v2.u * w2);
                    iv = static_cast<uint16_t>(v0.v * w0 + v1.v * w1 + v2.v * w2);
                    is = 0.0f;
                    it = 0.0f;
                    iq = 1.0f;
                }
                else
                {
                    // The GS DDA interpolates the homogeneous S, T and Q
                    // values. Texel coordinates are calculated from S/Q and
                    // T/Q only after interpolation.
                    is = v0.s * w0 + v1.s * w1 + v2.s * w2;
                    it = v0.t * w0 + v1.t * w1 + v2.t * w2;
                    iq = v0.q * w0 + v1.q * w1 + v2.q * w2;
                    iu = 0;
                    iv = 0;
                }

                uint32_t texel = SampleTexture(state, is, it, iq, iu, iv);

                uint8_t tr = static_cast<uint8_t>(texel & 0xFF);
                uint8_t tg = static_cast<uint8_t>((texel >> 8) & 0xFF);
                uint8_t tb = static_cast<uint8_t>((texel >> 16) & 0xFF);
                uint8_t ta = static_cast<uint8_t>((texel >> 24) & 0xFF);

                const auto &tex = ctx.tex0;
                const uint8_t shadeR = r;
                const uint8_t shadeG = g;
                const uint8_t shadeB = b;
                const uint8_t shadeA = a;
                const TextureCombineResult color = combineTexture(tex, shadeR, shadeG, shadeB, shadeA, tr, tg, tb, ta);

                r = color.r;
                g = color.g;
                b = color.b;
                a = color.a;
            }

            const uint8_t fog = state.prim.fge ? clampU8(static_cast<int>(v0.fog * w0 + v1.fog * w1 + v2.fog * w2)) : 0u;
            WritePixel(state, x, y, zi, r, g, b, a, fog);
        }
    }
}

void GSCpuBackend::DrawLine(const GSPrimitiveBatch &batch)
{
    const GSDrawState &state = batch.state;
    const GSVertex &v0 = batch.vertices[0];
    const GSVertex &v1 = batch.vertices[1];
    const auto &ctx = state.context;

    int ofx = ctx.xyoffset.ofx >> 4;
    int ofy = ctx.xyoffset.ofy >> 4;

    int x0 = static_cast<int>(v0.x) - ofx;
    int y0 = static_cast<int>(v0.y) - ofy;
    int x1 = static_cast<int>(v1.x) - ofx;
    int y1 = static_cast<int>(v1.y) - ofy;

    int dx = std::abs(x1 - x0);
    int dy = -std::abs(y1 - y0);
    int sx = (x0 < x1) ? 1 : -1;
    int sy = (y0 < y1) ? 1 : -1;
    int err = dx + dy;

    int totalSteps = std::max(std::abs(x1 - x0), std::abs(y1 - y0));
    if (totalSteps == 0)
        totalSteps = 1;
    int step = 0;

    for (;;)
    {
        float t = static_cast<float>(step) / static_cast<float>(totalSteps);
        uint8_t r, g, b, a;
        if (state.prim.iip)
        {
            r = clampU8(static_cast<int>(v0.r + (v1.r - v0.r) * t));
            g = clampU8(static_cast<int>(v0.g + (v1.g - v0.g) * t));
            b = clampU8(static_cast<int>(v0.b + (v1.b - v0.b) * t));
            a = clampU8(static_cast<int>(v0.a + (v1.a - v0.a) * t));
        }
        else
        {
            r = v1.r;
            g = v1.g;
            b = v1.b;
            a = v1.a;
        }

        double z = (v0.z + (v1.z - v0.z) * t);
        const uint8_t fog = clampU8(static_cast<int>(v0.fog + (v1.fog - v0.fog) * t));
        WritePixel(state, x0, y0, static_cast<u32>(z), r, g, b, a, fog);

        if (x0 == x1 && y0 == y1)
            break;

        int e2 = 2 * err;
        if (e2 >= dy)
        {
            err += dy;
            x0 += sx;
        }
        if (e2 <= dx)
        {
            err += dx;
            y0 += sy;
        }
        ++step;
    }
}

void GSCpuBackend::BeginTransfer(const GSTransferCommand &command)
{
    OptionalBackendLock lock(m_mutex, m_packetOwnerTag);
    if (command.direction != 0u)
        FlushPendingUnlocked();
    m_transfer = command;
    m_transferState.x = command.trxpos.dsax;
    m_transferState.y = command.trxpos.dsay;
    m_transferState.totalPixels = static_cast<uint32_t>(command.trxreg.rrw) * static_cast<uint32_t>(command.trxreg.rrh);
    m_transferState.copiedPixels = 0u;
    m_transferState.direction = command.direction;
    m_transferState.localToHostPendingBytes = 0u;

    if (command.direction == 2u)
        PerformLocalToLocalTransfer();
    else if (command.direction == 1u)
        PerformLocalToHostTransfer();
}

void GSCpuBackend::UploadImage(const uint8_t *data, uint32_t sizeBytes)
{
    OptionalBackendLock lock(m_mutex, m_packetOwnerTag);
    if (!data || sizeBytes == 0u || !m_vram || m_transferState.direction != 0u)
        return;
    if (m_transfer.trxreg.rrw == 0u || m_transfer.trxreg.rrh == 0u || m_transferState.totalPixels == 0u)
        return;
    if (!s_compactPrims.empty())
    {
        const uint32_t upStartPage = m_transfer.bitbltbuf.dbp >> 5u;
        const uint32_t upBpp = GSInternal::bitsPerPixel(m_transfer.bitbltbuf.dpsm);
        const uint64_t upBytes = (static_cast<uint64_t>(m_transfer.trxreg.rrw) *
                                  static_cast<uint64_t>(m_transfer.trxreg.rrh) * upBpp + 7u) /
                                 8u;
        const uint32_t upPages = std::max<uint32_t>(
            1u,
            static_cast<uint32_t>((upBytes + 8191u) / 8192u) + (((m_transfer.bitbltbuf.dbp & 31u) != 0u) ? 1u : 0u));
        const uint32_t upEndPage = upStartPage + upPages;
        const bool overlapsFb = (upStartPage < m_batchFbpPage + m_batchFbpSpanPages) && (m_batchFbpPage < upEndPage);
        const bool overlapsZb = (m_batchZbpPage != 0u) && (upStartPage == m_batchZbpPage);
        if (overlapsFb || overlapsZb || batchPagesOverlap(upStartPage, upPages))
            FlushPendingUnlocked(3u);
    }
    const bool perfOn = msae_perf::enabled();
    const auto perfT0 = perfOn ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{};

    const uint32_t dbp = m_transfer.bitbltbuf.dbp;
    const uint32_t dbw = std::max<uint32_t>(m_transfer.bitbltbuf.dbw, 1u);
    const uint8_t dpsm = m_transfer.bitbltbuf.dpsm;
    const uint32_t rrw = m_transfer.trxreg.rrw;
    const uint32_t dsax = m_transfer.trxpos.dsax;
    if (m_transferState.copiedPixels == 0u)
        m_texturePageCache.Invalidate();
    m_clutDirty = true;
    s_vramWriteGen.fetch_add(1u, std::memory_order_release);
    m_decodedClutValid = false;
    m_lastBatchClutIndex = -1;
    s_submitCache.valid = false;
    t_lastFastStatePtr = nullptr;

    uint32_t curX = m_transferState.x;
    uint32_t curY = m_transferState.y;
    const uint32_t maxX = dsax + rrw;
    uint32_t remaining = m_transferState.totalPixels - m_transferState.copiedPixels;
    uint32_t offset = 0u;

    auto stepXY = [&](uint32_t &x, uint32_t &y)
    {
        if (++x >= maxX)
        {
            x = dsax;
            ++y;
        }
    };

    switch (dpsm)
    {
    case GS_PSM_CT32:
    case GS_PSM_Z32:
    {
        const uint32_t pixels = std::min(remaining, (sizeBytes - offset) / 4u);
        uint32_t left = pixels;
        if (dpsm == GS_PSM_CT32)
        {
            while (left > 0u)
            {
                const RowAddr32 row = RowAddr32::makeCT32(dbp, dbw, curY);
                const uint32_t run = std::min(left, maxX - curX);
                for (uint32_t i = 0u; i < run; ++i)
                {
                    uint32_t v;
                    std::memcpy(&v, data + offset, 4u);
                    write32At(m_vram, row.addrAtX(curX + i), v);
                    offset += 4u;
                }
                curX += run;
                if (curX >= maxX)
                {
                    curX = dsax;
                    ++curY;
                }
                left -= run;
            }
        }
        else
        {
            while (left > 0u)
            {
                const RowAddr32 row = RowAddr32::makeZ32(dbp, dbw, curY);
                const uint32_t run = std::min(left, maxX - curX);
                for (uint32_t i = 0u; i < run; ++i)
                {
                    uint32_t v;
                    std::memcpy(&v, data + offset, 4u);
                    write32At(m_vram, row.addrAtX(curX + i), v);
                    offset += 4u;
                }
                curX += run;
                if (curX >= maxX)
                {
                    curX = dsax;
                    ++curY;
                }
                left -= run;
            }
        }
        m_transferState.copiedPixels += pixels;
        break;
    }
    case GS_PSM_T8:
    {
        const uint32_t pixels = std::min(remaining, sizeBytes - offset);
        uint32_t left = pixels;
        while (left > 0u)
        {
            const RowAddrT8 row = RowAddrT8::make(dbp, dbw, curY);
            const uint32_t run = std::min(left, maxX - curX);
            for (uint32_t i = 0u; i < run; ++i)
            {
                m_vram[row.addrAtX(curX + i)] = data[offset++];
            }
            curX += run;
            if (curX >= maxX)
            {
                curX = dsax;
                ++curY;
            }
            left -= run;
        }
        m_transferState.copiedPixels += pixels;
        break;
    }
    case GS_PSM_CT16:
    {
        const uint32_t pixels = std::min(remaining, (sizeBytes - offset) / 2u);
        uint32_t left = pixels;
        while (left > 0u)
        {
            const RowAddr16 row = RowAddr16::makeCT16(dbp, dbw, curY);
            const uint32_t run = std::min(left, maxX - curX);
            for (uint32_t i = 0u; i < run; ++i)
            {
                std::memcpy(m_vram + row.addrAtX(curX + i), data + offset, 2u);
                offset += 2u;
            }
            curX += run;
            if (curX >= maxX)
            {
                curX = dsax;
                ++curY;
            }
            left -= run;
        }
        m_transferState.copiedPixels += pixels;
        break;
    }
    case GS_PSM_T4:
    {
        const uint32_t maxPairs = (sizeBytes - offset);
        uint32_t done = 0u;
        RowAddrT4 row = RowAddrT4::make(dbp, dbw, curY);
        auto writeNibble = [&](uint8_t val)
        {
            const uint32_t na = row.nibbleAtX(curX);
            const uint32_t ba = (na >> 1u) & kVramMask8;
            const uint32_t sh = (na & 1u) * 4u;
            m_vram[ba] = static_cast<uint8_t>((m_vram[ba] & ~(0x0Fu << sh)) | (val << sh));
            if (++curX >= maxX)
            {
                curX = dsax;
                ++curY;
                row = RowAddrT4::make(dbp, dbw, curY);
            }
            ++done;
        };
        for (uint32_t p = 0u; p < maxPairs && done < remaining; ++p)
        {
            const uint8_t packed = data[offset++];
            writeNibble(packed & 0x0Fu);
            if (done < remaining)
                writeNibble((packed >> 4u) & 0x0Fu);
        }
        m_transferState.copiedPixels += done;
        break;
    }
    default:
    {
        const WriteVramFunc writeFn = m_writeVramFuncs[dpsm & 0x3Fu];
        while (offset < sizeBytes && m_transferState.copiedPixels < m_transferState.totalPixels)
        {
            switch (dpsm)
            {
            case GS_PSM_CT24:
            case GS_PSM_Z24:
                if (sizeBytes - offset < 3u)
                    goto upload_done;
                writeFn(m_vram, dbp, dbw, curX, curY,
                        static_cast<uint32_t>(data[offset]) |
                        (static_cast<uint32_t>(data[offset + 1u]) << 8u) |
                        (static_cast<uint32_t>(data[offset + 2u]) << 16u));
                offset += 3u;
                stepXY(curX, curY);
                ++m_transferState.copiedPixels;
                break;
            case GS_PSM_CT16S:
            case GS_PSM_Z16:
            case GS_PSM_Z16S:
            {
                if (sizeBytes - offset < 2u)
                    goto upload_done;
                uint16_t v = 0u;
                std::memcpy(&v, data + offset, 2u);
                writeFn(m_vram, dbp, dbw, curX, curY, v);
                offset += 2u;
                stepXY(curX, curY);
                ++m_transferState.copiedPixels;
                break;
            }
            case GS_PSM_T8H:
                writeFn(m_vram, dbp, dbw, curX, curY, data[offset++]);
                stepXY(curX, curY);
                ++m_transferState.copiedPixels;
                break;
            case GS_PSM_T4HL:
            case GS_PSM_T4HH:
            {
                const uint8_t packed = data[offset++];
                writeFn(m_vram, dbp, dbw, curX, curY, packed & 0x0Fu);
                stepXY(curX, curY);
                ++m_transferState.copiedPixels;
                if (m_transferState.copiedPixels < m_transferState.totalPixels)
                {
                    writeFn(m_vram, dbp, dbw, curX, curY, (packed >> 4u) & 0x0Fu);
                    stepXY(curX, curY);
                    ++m_transferState.copiedPixels;
                }
                break;
            }
            default:
                goto upload_done;
            }
        }
        break;
    }
    }

upload_done:
    s_vramWriteGen.fetch_add(1u, std::memory_order_release);
    if (m_transferState.copiedPixels >= m_transferState.totalPixels)
    {
        m_transferState.direction = 3u;
        m_transferState.totalPixels = 0u;
    }
    else
    {
        m_transferState.x = curX;
        m_transferState.y = curY;
    }
    if (perfOn)
        msae_perf::recordGsUpload(std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - perfT0).count());
}

void GSCpuBackend::PerformLocalToLocalTransfer()
{
    if (!m_vram)
        return;

    const uint32_t rrw = m_transfer.trxreg.rrw;
    const uint32_t rrh = m_transfer.trxreg.rrh;
    const uint32_t total = rrw * rrh;
    if (total == 0u)
    {
        m_transferState.direction = 3u;
        return;
    }

    m_texturePageCache.Invalidate();
    m_clutDirty = true;
    s_vramWriteGen.fetch_add(1u, std::memory_order_release);

    for (uint32_t pixel = 0; pixel < total; ++pixel)
    {
        uint32_t x = pixel % rrw;
        uint32_t y = pixel / rrw;
        if ((m_transfer.trxpos.dir & 0x2u) != 0u)
            x = rrw - x - 1u;
        if ((m_transfer.trxpos.dir & 0x1u) != 0u)
            y = rrh - y - 1u;

        const uint32_t value = ReadVramUnlocked(m_transfer.bitbltbuf.spsm,
                                                m_transfer.bitbltbuf.sbp,
                                                std::max<uint32_t>(m_transfer.bitbltbuf.sbw, 1u),
                                                x + m_transfer.trxpos.ssax,
                                                y + m_transfer.trxpos.ssay);
        WriteVramUnlocked(m_transfer.bitbltbuf.dpsm,
                          m_transfer.bitbltbuf.dbp,
                          std::max<uint32_t>(m_transfer.bitbltbuf.dbw, 1u),
                          x + m_transfer.trxpos.dsax,
                          y + m_transfer.trxpos.dsay,
                          value);
    }

    m_transferState.copiedPixels = total;
    m_transferState.direction = 3u;
}

void GSCpuBackend::PerformLocalToHostTransfer()
{
    m_localToHostBuffer.clear();
    m_localToHostReadPos = 0u;
    if (!m_vram)
        return;

    const uint32_t rrw = m_transfer.trxreg.rrw;
    const uint32_t rrh = m_transfer.trxreg.rrh;
    const uint32_t sbw = std::max<uint32_t>(m_transfer.bitbltbuf.sbw, 1u);
    const uint8_t spsm = m_transfer.bitbltbuf.spsm;
    const uint32_t bpp = static_cast<uint32_t>(GSMem::BitsPerPixel(static_cast<GSMem::PixelStorageMode>(spsm)));
    const uint32_t total = rrw * rrh;
    m_localToHostBuffer.reserve((static_cast<size_t>(total) * bpp + 7u) / 8u);

    for (uint32_t pixel = 0u; pixel < total; ++pixel)
    {
        const uint32_t x = pixel % rrw;
        const uint32_t y = pixel / rrw;
        const uint32_t value = ReadVramUnlocked(spsm,
                                                m_transfer.bitbltbuf.sbp,
                                                sbw,
                                                x + m_transfer.trxpos.ssax,
                                                y + m_transfer.trxpos.ssay);
        switch (bpp)
        {
        case 32:
            m_localToHostBuffer.push_back(static_cast<uint8_t>(value));
            m_localToHostBuffer.push_back(static_cast<uint8_t>(value >> 8u));
            m_localToHostBuffer.push_back(static_cast<uint8_t>(value >> 16u));
            m_localToHostBuffer.push_back(static_cast<uint8_t>(value >> 24u));
            break;
        case 24:
            m_localToHostBuffer.push_back(static_cast<uint8_t>(value));
            m_localToHostBuffer.push_back(static_cast<uint8_t>(value >> 8u));
            m_localToHostBuffer.push_back(static_cast<uint8_t>(value >> 16u));
            break;
        case 16:
            m_localToHostBuffer.push_back(static_cast<uint8_t>(value));
            m_localToHostBuffer.push_back(static_cast<uint8_t>(value >> 8u));
            break;
        case 8:
            m_localToHostBuffer.push_back(static_cast<uint8_t>(value));
            break;
        case 4:
        {
            if ((pixel & 1u) != 0u)
                break;
            uint32_t next = 0u;
            if (pixel + 1u < total)
            {
                const uint32_t nextPixel = pixel + 1u;
                const uint32_t nextX = nextPixel % rrw;
                const uint32_t nextY = nextPixel / rrw;
                next = ReadVramUnlocked(spsm, m_transfer.bitbltbuf.sbp, sbw,
                                        nextX + m_transfer.trxpos.ssax,
                                        nextY + m_transfer.trxpos.ssay);
            }
            m_localToHostBuffer.push_back(static_cast<uint8_t>((value & 0x0Fu) | ((next & 0x0Fu) << 4u)));
            break;
        }
        default:
            break;
        }
    }

    m_transferState.copiedPixels = total;
    m_transferState.localToHostPendingBytes = m_localToHostBuffer.size();
}

uint32_t GSCpuBackend::ConsumeLocalToHostBytes(uint8_t *dst, uint32_t maxBytes)
{
    OptionalBackendLock lock(m_mutex, m_packetOwnerTag);
    if (!dst || maxBytes == 0u || m_localToHostReadPos >= m_localToHostBuffer.size())
        return 0u;
    const size_t count = std::min<size_t>(maxBytes, m_localToHostBuffer.size() - m_localToHostReadPos);
    std::memcpy(dst, m_localToHostBuffer.data() + m_localToHostReadPos, count);
    m_localToHostReadPos += count;
    m_transferState.localToHostPendingBytes = m_localToHostBuffer.size() - m_localToHostReadPos;
    return static_cast<uint32_t>(count);
}

bool GSCpuBackend::ClearFramebuffer(const GSContext &context, uint32_t rgba)
{
    OptionalBackendLock lock(m_mutex, m_packetOwnerTag);
    FlushPendingUnlocked();
    if (!m_vram || context.frame.fbw == 0u)
        return false;
    s_vramWriteGen.fetch_add(1u, std::memory_order_release);

    const uint32_t x0 = context.scissor.x0;
    const uint32_t x1 = std::max<uint32_t>(x0, context.scissor.x1);
    const uint32_t y0 = context.scissor.y0;
    const uint32_t y1 = std::max<uint32_t>(y0, context.scissor.y1);
    uint8_t r = static_cast<uint8_t>(rgba);
    uint8_t g = static_cast<uint8_t>(rgba >> 8u);
    uint8_t b = static_cast<uint8_t>(rgba >> 16u);
    uint8_t a = static_cast<uint8_t>(rgba >> 24u);
    if ((context.fba & 1ull) != 0ull && context.frame.psm != GS_PSM_CT24)
        a |= 0x80u;

    const uint32_t fbp = GSInternal::framePageBaseToBlock(context.frame.fbp);
    const uint32_t fbw = std::max<uint32_t>(context.frame.fbw, 1u);
    if (context.frame.psm == GS_PSM_CT32 || context.frame.psm == GS_PSM_CT24)
    {
        const uint32_t source = static_cast<uint32_t>(r) |
                                (static_cast<uint32_t>(g) << 8u) |
                                (static_cast<uint32_t>(b) << 16u) |
                                (static_cast<uint32_t>(a) << 24u);
        for (uint32_t y = y0; y <= y1; ++y)
            for (uint32_t x = x0; x <= x1; ++x)
            {
                uint32_t pixel = source;
                if (context.frame.fbmsk != 0u)
                {
                    const uint32_t old = ReadVramUnlocked(context.frame.psm, fbp, fbw, x, y);
                    pixel = (pixel & ~context.frame.fbmsk) | (old & context.frame.fbmsk);
                }
                WriteVramUnlocked(context.frame.psm, fbp, fbw, x, y, pixel);
            }
        return true;
    }

    if (context.frame.psm == GS_PSM_CT16 || context.frame.psm == GS_PSM_CT16S)
    {
        const uint16_t source = encodeFramePixelPSMCT16(r, g, b, a);
        const uint16_t mask = static_cast<uint16_t>(context.frame.fbmsk);
        for (uint32_t y = y0; y <= y1; ++y)
            for (uint32_t x = x0; x <= x1; ++x)
            {
                uint16_t pixel = source;
                if (mask != 0u)
                {
                    const uint16_t old = static_cast<uint16_t>(ReadVramUnlocked(context.frame.psm, fbp, fbw, x, y));
                    pixel = static_cast<uint16_t>((pixel & ~mask) | (old & mask));
                }
                WriteVramUnlocked(context.frame.psm, fbp, fbw, x, y, pixel);
            }
        return true;
    }
    return false;
}

bool GSCpuBackend::CopyFrameToHostRgba(const GSFrameReg &frame,
                                       uint32_t width,
                                       uint32_t height,
                                       std::vector<uint8_t> &outPixels,
                                       bool preserveAlpha,
                                       bool useLocalMemoryLayout,
                                       bool frameBaseIsPages,
                                       uint32_t sourceOriginX,
                                       uint32_t sourceOriginY) const
{
    if (!m_vram || m_vramSize == 0u)
        return false;

    outPixels.assign(kHostFrameWidth * kHostFrameHeight * 4u, 0u);
    const uint32_t baseBytes = frameBaseIsPages ? frame.fbp * 8192u : frame.fbp * 256u;
    const uint32_t basePtr = frameBaseIsPages ? GSInternal::framePageBaseToBlock(frame.fbp) : frame.fbp;
    const uint32_t fbw = frame.fbw ? frame.fbw : kHostFrameWidth / 64u;
    const uint32_t bytesPerPixel = (frame.psm == GS_PSM_CT16 || frame.psm == GS_PSM_CT16S) ? 2u : 4u;
    const uint32_t stride = fbw * 64u * bytesPerPixel;

    for (uint32_t y = 0; y < height; ++y)
    {
        uint8_t *dst = outPixels.data() + y * kHostFrameWidth * 4u;
        const uint32_t sy = sourceOriginY + y;
        const RowAddr32 fbRow = (useLocalMemoryLayout && (frame.psm == GS_PSM_CT32 || frame.psm == GS_PSM_CT24))
                                    ? RowAddr32::makeCT32(basePtr, fbw, sy)
                                    : RowAddr32{};
        for (uint32_t x = 0; x < width; ++x)
        {
            const uint32_t sx = sourceOriginX + x;
            if (frame.psm == GS_PSM_CT32 || frame.psm == GS_PSM_CT24)
            {
                uint32_t color = 0u;
                if (useLocalMemoryLayout)
                {
                    color = read32At(m_vram, fbRow.addrAtX(sx));
                    if (frame.psm == GS_PSM_CT24)
                        color &= 0x00FFFFFFu;
                }
                else
                {
                    const uint32_t pixelBytes = frame.psm == GS_PSM_CT24 ? 3u : 4u;
                    const uint64_t offset = static_cast<uint64_t>(baseBytes) + static_cast<uint64_t>(sy) * stride + static_cast<uint64_t>(sx) * pixelBytes;
                    if (offset + pixelBytes > m_vramSize)
                        return false;
                    color = m_vram[offset] | (static_cast<uint32_t>(m_vram[offset + 1u]) << 8u) |
                            (static_cast<uint32_t>(m_vram[offset + 2u]) << 16u);
                    if (pixelBytes == 4u)
                        color |= static_cast<uint32_t>(m_vram[offset + 3u]) << 24u;
                }
                const uint32_t alphaOut = preserveAlpha && frame.psm != GS_PSM_CT24 ? (color & 0xFF000000u) : 0xFF000000u;
                const uint32_t outColor = (color & 0x00FFFFFFu) | alphaOut;
                std::memcpy(dst + x * 4u, &outColor, sizeof(outColor));
            }
            else if (frame.psm == GS_PSM_CT16 || frame.psm == GS_PSM_CT16S)
            {
                uint16_t color = 0u;
                if (useLocalMemoryLayout)
                    color = static_cast<uint16_t>(ReadVramUnlocked(frame.psm, basePtr, fbw, sx, sy));
                else
                {
                    const uint64_t offset = static_cast<uint64_t>(baseBytes) + static_cast<uint64_t>(sy) * stride + static_cast<uint64_t>(sx) * 2u;
                    if (offset + 2u > m_vramSize)
                        return false;
                    std::memcpy(&color, m_vram + offset, sizeof(color));
                }
                const uint32_t r = color & 31u;
                const uint32_t g = (color >> 5u) & 31u;
                const uint32_t b = (color >> 10u) & 31u;
                dst[x * 4u] = static_cast<uint8_t>((r << 3u) | (r >> 2u));
                dst[x * 4u + 1u] = static_cast<uint8_t>((g << 3u) | (g >> 2u));
                dst[x * 4u + 2u] = static_cast<uint8_t>((b << 3u) | (b >> 2u));
                dst[x * 4u + 3u] = preserveAlpha ? ((color & 0x8000u) ? 0x80u : 0u) : 255u;
            }
            else
            {
                outPixels.clear();
                return false;
            }
        }
    }
    return true;
}

PresentationFrame GSCpuBackend::Present(const GSPresentationRequest &request)
{
    const bool perfOn = msae_perf::enabled();
    const auto perfT0 = perfOn ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{};
    const GSPmodeState pmode = decodePmode(request.pmode);
    const GSFrameReg disp1 = decodeDisplayFrame(request.dispfb1);
    const GSFrameReg disp2 = decodeDisplayFrame(request.dispfb2);
    const bool valid1 = pmode.enableCrt1 && hasDisplaySetup(request.display1, disp1);
    const bool valid2 = pmode.enableCrt2 && hasDisplaySetup(request.display2, disp2);
    uint64_t gen = 0u;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        const bool pendingTouchesDisplay =
            !s_compactPrims.empty() &&
            (request.hasPreferredSource ||
             (valid1 && disp1.fbp >= m_batchFbpPage && disp1.fbp < m_batchFbpPage + m_batchFbpSpanPages) ||
             (valid2 && disp2.fbp >= m_batchFbpPage && disp2.fbp < m_batchFbpPage + m_batchFbpSpanPages));
        if (pendingTouchesDisplay)
            FlushPendingUnlocked();
        if (!m_vram || m_vramSize == 0u)
            return {};
        gen = s_vramWriteGen.load(std::memory_order_acquire);
    }

    static const bool s_allowInterlace = []() -> bool
    {
        const char *env = std::getenv("MSAE_INTERLACE");
        return env != nullptr && std::strcmp(env, "1") == 0;
    }();
    const GSSmode2State smode2 = decodeSMode2(request.smode2);
    const bool fieldMode = s_allowInterlace && smode2.interlaced && !smode2.frameMode;
    const uint64_t fieldBit = fieldMode ? (request.vsyncTick & 1ull) : 0ull;
    {
        std::lock_guard<std::mutex> cacheLock(s_presentCacheMutex);
        if (s_presentCache.valid &&
            s_presentCache.vramGen == gen &&
            s_presentCache.pmode == request.pmode &&
            s_presentCache.smode2 == request.smode2 &&
            s_presentCache.dispfb1 == request.dispfb1 &&
            s_presentCache.display1 == request.display1 &&
            s_presentCache.dispfb2 == request.dispfb2 &&
            s_presentCache.display2 == request.display2 &&
            s_presentCache.bgcolor == request.bgcolor &&
            s_presentCache.fieldBit == fieldBit &&
            s_presentCache.hasPreferredSource == request.hasPreferredSource &&
            s_presentCache.preferredDestFbp == request.preferredDestFbp &&
            s_presentCache.preferredSourceFbp == request.preferredSource.fbp &&
            s_presentCache.preferredSourceFbw == request.preferredSource.fbw &&
            s_presentCache.preferredSourcePsm == request.preferredSource.psm &&
            s_presentCache.ctx0Fbp == request.contextFrames[0].fbp &&
            s_presentCache.ctx1Fbp == request.contextFrames[1].fbp)
        {
            PresentationFrame cached = s_presentCache.frame;
            if (perfOn)
                msae_perf::recordGsPresent(std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - perfT0).count());
            return cached;
        }
    }

    PresentationFrame f = PresentFromLocalMemory(request);
    {
        std::lock_guard<std::mutex> cacheLock(s_presentCacheMutex);
        s_presentCache.valid = true;
        s_presentCache.vramGen = gen;
        s_presentCache.pmode = request.pmode;
        s_presentCache.smode2 = request.smode2;
        s_presentCache.dispfb1 = request.dispfb1;
        s_presentCache.display1 = request.display1;
        s_presentCache.dispfb2 = request.dispfb2;
        s_presentCache.display2 = request.display2;
        s_presentCache.bgcolor = request.bgcolor;
        s_presentCache.fieldBit = fieldBit;
        s_presentCache.hasPreferredSource = request.hasPreferredSource;
        s_presentCache.preferredDestFbp = request.preferredDestFbp;
        s_presentCache.preferredSourceFbp = request.preferredSource.fbp;
        s_presentCache.preferredSourceFbw = request.preferredSource.fbw;
        s_presentCache.preferredSourcePsm = request.preferredSource.psm;
        s_presentCache.ctx0Fbp = request.contextFrames[0].fbp;
        s_presentCache.ctx1Fbp = request.contextFrames[1].fbp;
        s_presentCache.frame = f;
    }
    if (perfOn)
        msae_perf::recordGsPresent(std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - perfT0).count());
    return f;
}

PresentationFrame GSCpuBackend::PresentFromLocalMemory(const GSPresentationRequest &request)
{
    PresentationFrame result{};
    const GSPmodeState pmode = decodePmode(request.pmode);
    static const bool s_allowInterlace = []() -> bool
    {
        const char *env = std::getenv("MSAE_INTERLACE");
        return env != nullptr && std::strcmp(env, "1") == 0;
    }();
    const GSSmode2State smode2 = decodeSMode2(request.smode2);
    const bool fieldMode = s_allowInterlace && smode2.interlaced && !smode2.frameMode;
    const bool oddField = (request.vsyncTick & 1ull) != 0ull;
    const GSFrameReg displayFrame1 = decodeDisplayFrame(request.dispfb1);
    const GSFrameReg displayFrame2 = decodeDisplayFrame(request.dispfb2);
    const GSDisplayReadOrigin origin1 = decodeDisplayReadOrigin(request.dispfb1);
    const GSDisplayReadOrigin origin2 = decodeDisplayReadOrigin(request.dispfb2);
    uint32_t width1 = 0u, height1 = 0u, width2 = 0u, height2 = 0u;
    decodeDisplaySize(request.display1, width1, height1);
    decodeDisplaySize(request.display2, width2, height2);
    const bool valid1 = pmode.enableCrt1 && hasDisplaySetup(request.display1, displayFrame1);
    const bool valid2 = pmode.enableCrt2 && hasDisplaySetup(request.display2, displayFrame2);
    if (!valid1 && !valid2)
        return result;

    auto copySource = [&](const GSFrameReg &displayFrame,
                          const GSDisplayReadOrigin &origin,
                          uint32_t width,
                          uint32_t height,
                          bool allowPreferred,
                          bool preserveAlpha,
                          GSFrameReg &selected,
                          std::vector<uint8_t> &pixels,
                          bool &usedPreferred) -> bool
    {
        selected = displayFrame;
        pixels.clear();
        usedPreferred = false;
        if (allowPreferred && request.hasPreferredSource && request.preferredDestFbp == displayFrame.fbp &&
            (request.preferredSource.fbw != 0u || request.preferredSource.fbp != displayFrame.fbp) &&
            CopyFrameToHostRgba(request.preferredSource, width, height, pixels, preserveAlpha, true, false, 0u, 0u))
        {
            selected = request.preferredSource;
            usedPreferred = true;
        }
        if (pixels.empty() && !CopyFrameToHostRgba(displayFrame, width, height, pixels, preserveAlpha, true, true, origin.x, origin.y))
            return false;

        if (!usedPreferred && displayFrame.fbp == 0u && countNonBlackPixels(pixels, width, height) == 0u)
        {
            for (const GSFrameReg &candidate : request.contextFrames)
            {
                if (candidate.fbp == selected.fbp && candidate.fbw == selected.fbw && candidate.psm == selected.psm)
                    continue;
                std::vector<uint8_t> candidatePixels;
                if (!CopyFrameToHostRgba(candidate, width, height, candidatePixels, preserveAlpha, true, true, 0u, 0u))
                    continue;
                if (countNonBlackPixels(candidatePixels, width, height) == 0u)
                    continue;
                selected = candidate;
                pixels.swap(candidatePixels);
                break;
            }
        }
        return true;
    };

    if (valid1 && valid2)
    {
        GSFrameReg selected1{}, selected2{};
        std::vector<uint8_t> crt1, crt2;
        bool preferred1 = false, preferred2 = false;
        if (copySource(displayFrame1, origin1, width1, height1, false, true, selected1, crt1, preferred1) &&
            copySource(displayFrame2, origin2, width2, height2, false, true, selected2, crt2, preferred2))
        {
            result.width = std::max(width1, width2);
            result.height = std::max(height1, height2);
            result.pixels.assign(kHostFrameWidth * kHostFrameHeight * 4u, 0u);
            const uint8_t bgR = static_cast<uint8_t>(request.bgcolor);
            const uint8_t bgG = static_cast<uint8_t>(request.bgcolor >> 8u);
            const uint8_t bgB = static_cast<uint8_t>(request.bgcolor >> 16u);
            for (uint32_t y = 0; y < result.height; ++y)
                for (uint32_t x = 0; x < result.width; ++x)
                {
                    uint8_t *dst = result.pixels.data() + (y * kHostFrameWidth + x) * 4u;
                    dst[0] = bgR;
                    dst[1] = bgG;
                    dst[2] = bgB;
                    dst[3] = pmode.alp;
                }
            if (!pmode.slbg)
                for (uint32_t y = 0; y < height2; ++y)
                    std::memcpy(result.pixels.data() + y * kHostFrameWidth * 4u, crt2.data() + y * kHostFrameWidth * 4u, width2 * 4u);
            for (uint32_t y = 0; y < height1; ++y)
                for (uint32_t x = 0; x < width1; ++x)
                {
                    const uint8_t *src = crt1.data() + (y * kHostFrameWidth + x) * 4u;
                    uint8_t *dst = result.pixels.data() + (y * kHostFrameWidth + x) * 4u;
                    const uint32_t factor = pmode.mmod ? pmode.alp : std::min<uint32_t>(255u, static_cast<uint32_t>(src[3]) * 2u);
                    dst[0] = blendPresentationChannel(src[0], dst[0], factor);
                    dst[1] = blendPresentationChannel(src[1], dst[1], factor);
                    dst[2] = blendPresentationChannel(src[2], dst[2], factor);
                    dst[3] = pmode.amod ? dst[3] : src[3];
                }
            normalizePresentationAlpha(result.pixels, result.width, result.height);
            if (fieldMode)
                applyFieldPresentation(result.pixels, result.width, result.height, oddField);
            result.displayFbp = displayFrame1.fbp;
            result.sourceFbp = selected1.fbp;
            return result;
        }
    }

    const GSFrameReg &displayFrame = valid1 ? displayFrame1 : displayFrame2;
    const GSDisplayReadOrigin &origin = valid1 ? origin1 : origin2;
    result.width = valid1 ? width1 : width2;
    result.height = valid1 ? height1 : height2;
    GSFrameReg selected = displayFrame;
    if (!copySource(displayFrame, origin, result.width, result.height, true, false, selected, result.pixels, result.usedPreferred))
        return {};
    if (fieldMode)
        applyFieldPresentation(result.pixels, result.width, result.height, oddField);
    result.displayFbp = displayFrame.fbp;
    result.sourceFbp = selected.fbp;
    return result;
}
