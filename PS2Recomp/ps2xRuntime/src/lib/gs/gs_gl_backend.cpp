#include "runtime/gs/gs_gl_backend.h"
#include "runtime/ps2_mouse_host.h"
#include "runtime/gs/gs_shadow_bridge.h"
#include "runtime/gs/gs_tex_replace.h"
#include "gs_gl_postprocess.h"
#include "runtime/gs/gs_frontend.h"
#include "runtime/gs/ps2_gs_common.h"
#include "runtime/gs/ps2_gs_memory.h"
#include "runtime/gs/ps2_gs_psmct16.h"
#include "runtime/gs/ps2_gs_psmct32.h"
#include "runtime/gs/ps2_gs_psmt4.h"
#include "runtime/gs/ps2_gs_psmt8.h"
#include "external/glad.h"
#include "ps2_tracy.h"

#include <raylib.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <mutex>
#include <stdexcept>
#include <thread>
#include <tuple>
#include <unordered_map>
#include <vector>
#if defined(_MSC_VER) || defined(__SSE4_2__)
#include <nmmintrin.h>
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
    constexpr uint32_t kVramMask32 = static_cast<uint32_t>(GSMem::MEMORY_SIZE - 4u);
    constexpr uint32_t kVramMask16 = static_cast<uint32_t>(GSMem::MEMORY_SIZE - 2u);
    constexpr uint32_t kVramMask8 = static_cast<uint32_t>(GSMem::MEMORY_SIZE - 1u);
    constexpr uint32_t kPageCount = 512u; // 4 MiB / 8 KiB
    constexpr uint32_t kDefaultDisplayWidth = 640u;
    constexpr uint32_t kDefaultDisplayHeight = 448u;
    constexpr uint32_t kMaxDisplayWidth = 1024u;
    constexpr uint32_t kMaxDisplayHeight = 1024u;

    std::atomic<int> g_hostBottomOverscan{0};

    // Power-of-2 ring capacities (zero per-draw allocations).
    constexpr size_t kCmdRingCapacity = 1u << 18u;     // 262,144 commands
    constexpr size_t kCmdRingMask = kCmdRingCapacity - 1u;
    constexpr size_t kVtxRingCapacity = 1u << 20u;     // 1,048,576 vertices (32 MiB)
    constexpr size_t kVtxRingMask = kVtxRingCapacity - 1u;
    constexpr size_t kStateRingCapacity = 1u << 16u;   // 65,536 states
    constexpr size_t kStateRingMask = kStateRingCapacity - 1u;
    constexpr size_t kUploadRingCapacity = 32u << 20u; // 32 MiB
    constexpr size_t kUploadRingMask = kUploadRingCapacity - 1u;
    constexpr size_t kRawGifByteRingCapacity = 32u << 20u; // 32 MiB async raw GIF packet ring
    constexpr size_t kRawGifByteRingMask = kRawGifByteRingCapacity - 1u;
    constexpr size_t kRawGifDescRingCapacity = 131072u; // 131,072 async raw GIF descriptors
    constexpr size_t kRawGifDescRingMask = kRawGifDescRingCapacity - 1u;
    constexpr size_t kGpuVboBytes = 32u << 20u;        // 32 MiB persistent streaming VBO
    constexpr size_t kGpuEboBytes = 8u << 20u;         // 8 MiB persistent streaming EBO (2M indices)
    constexpr size_t kGpuVu1VboBytes = 16u << 20u;     // 16 MiB persistent VU1 raw vertex VBO
    constexpr size_t kGpuStateUboBytes = 4u << 20u;    // 4 MiB persistent GS state UBO ring
    constexpr size_t kGpuVu1BatchUboBytes = 8u << 20u; // 8 MiB persistent VU1 batch UBO ring
    constexpr uint32_t kPrimRestartIdx = 0xFFFFFFFFu;
    constexpr uint32_t kGpuVu1MaxBatches = 96u;       // 96 * 160B = 15,360B (< 16 KiB GL 3.3 UBO min)
    constexpr uint32_t kMaxCoalescedVerts = 65532u;
    constexpr GLenum kGlTextureMaxAnisotropyExt = 0x84FE;
    constexpr GLenum kGlMaxTextureMaxAnisotropyExt = 0x84FF;
    constexpr size_t kHostRgbaTexCacheCapacity = 8192u;
    constexpr uint32_t kLruNull = UINT32_MAX;

    struct RawGifDesc
    {
        uint64_t byteOffset = 0ull;
        uint32_t sizeBytes = 0u;
        uint32_t paddedBytes = 0u;
        uint32_t u0 = 0u;
        uint32_t u1 = 0u;
        uint8_t kind = 0u;
    };

    struct GlVertex
    {
        float x;
        float y;
        float z;
        float s;
        float t;
        float q;
        uint8_t r;
        uint8_t g;
        uint8_t b;
        uint8_t a;
        uint8_t fog;
        uint8_t pad0;
        uint8_t pad1;
        uint8_t pad2;
    };
    static_assert(sizeof(GlVertex) == 32, "GlVertex must stay tightly packed at 32 bytes");

    struct GpuVu1Vertex
    {
        float px;
        float py;
        float pz;
        float u;
        float v;
        uint8_t r;
        uint8_t g;
        uint8_t b;
        uint8_t a;
        uint32_t batchIndex;
        uint32_t packedNormal;
    };
    static_assert(sizeof(GpuVu1Vertex) == 32, "GpuVu1Vertex must stay tightly packed at 32 bytes");

    struct alignas(16) GsStateUbo
    {
        float invFbSizeAndPad[4]{}; // .xy = uInvFbSize
        float fogColorAndPad[4]{};  // .xyz = uFogColor
        float texaParamsAndPad[4]{};// .xyz = uTexaParams
        int32_t texSizes[4]{};      // .xy = uTexSize, .zw = uActualTexSize
        int32_t clampBounds[4]{};   // minU, maxU, minV, maxV
        int32_t alphaParams[4]{};   // a, b, c, d
        int32_t wrapAndModes[4]{};  // .xy = uWrapMode, .z = uTme, .w = uFst
        int32_t texFlags[4]{};      // .x = uIsPaletted, .y = uLinearFilter, .z = uAnisoLevel, .w = uHwSample
        int32_t tfxFlags[4]{};      // .x = uTfx, .y = uTcc, .z = uFge, .w = uRttScale
        int32_t ateFlags[4]{};      // .x = uAte, .y = uAtst, .z = uAref, .w = uFba
        int32_t miscFlags[4]{};     // .x = uPabe, .y = uTexaMode, .z = uDate, .w = uDatm
        int32_t blendFlags[4]{};    // .x = uShaderBlend, .y = uAlphaFix, .z = uFpsmisCt24, .w = uPreScaleSrcMode
    };
    static_assert(sizeof(GsStateUbo) == 192u, "GsStateUbo must be 192 bytes (12 x vec4/ivec4)");

    struct alignas(16) Vu1BatchData
    {
        float mvp[16]{};
        float uvFog[4]{};       // .xy = uvBiasXY, .z = fogScale, .w = fogBias
        float gsOffsetZ[4]{};   // .xy = ofx/ofy, .z = invZMax, .w = isXyzf2
        float fogFallback[4]{}; // .x = curFogNorm, .yzw = worldCamPos
        float modelRow0[4]{};   // transposed row 0 of vehicle world model matrix
        float modelRow1[4]{};   // transposed row 1 of vehicle world model matrix
        float modelRow2[4]{};   // transposed row 2 of vehicle world model matrix
    };
    static_assert(sizeof(Vu1BatchData) == 160u, "Vu1BatchData must be 160 bytes (std140 mat4 + 6 vec4)");

    struct GlDrawKey
    {
        uint32_t fbp = 0u;
        uint32_t fbw = 1u;
        uint8_t fpsm = 0u;
        uint8_t zpsm = 0u;
        uint16_t pad0 = 0u;
        uint32_t fbmsk = 0u;
        uint32_t zbp = 0u;
        uint16_t scX0 = 0u;
        uint16_t scX1 = 0u;
        uint16_t scY0 = 0u;
        uint16_t scY1 = 0u;

        uint32_t tbp0 = 0u;
        uint32_t cbp = 0u;
        uint16_t texW = 1u;
        uint16_t texH = 1u;
        uint8_t tbw = 1u;
        uint8_t tpsm = 0u;
        uint8_t tcc = 0u;
        uint8_t tfx = 0u;
        uint8_t cpsm = 0u;
        uint8_t csm = 0u;
        uint8_t csa = 0u;
        uint8_t fst = 0u;
        uint8_t tme = 0u;
        uint8_t fge = 0u;
        uint8_t abe = 0u;
        uint8_t pabe = 0u;
        uint8_t zmask = 0u;
        uint8_t linearFilter = 0u;
        uint8_t fba = 0u;
        uint8_t ta0 = 0u;
        uint8_t ta1 = 0u;
        uint8_t aem = 0u;
        uint8_t fogR = 0u;
        uint8_t fogG = 0u;
        uint8_t fogB = 0u;
        uint8_t isEnvMapRefl = 0u;
        uint64_t clamp = 0ull;
        uint64_t alpha = 0ull;
        uint64_t test = 0ull;

        bool operator==(const GlDrawKey &o) const noexcept
        {
            return std::memcmp(this, &o, sizeof(*this)) == 0;
        }
    };

    inline bool isIndexedPsm(uint8_t psm);

    inline GlDrawKey makeDrawKey(const GSDrawState &s) noexcept
    {
        const GSContext &c = s.context;
        GlDrawKey k{};
        k.fbp = c.frame.fbp;
        k.fbw = std::max<uint32_t>(c.frame.fbw, 1u);
        k.fpsm = c.frame.psm;
        k.zpsm = c.zbuf.psm;
        k.fbmsk = c.frame.fbmsk;
        k.zbp = c.zbuf.zbp;
        k.scX0 = c.scissor.x0;
        k.scX1 = c.scissor.x1;
        k.scY0 = c.scissor.y0;
        k.scY1 = c.scissor.y1;

        k.tbp0 = c.tex0.tbp0;
        k.cbp = c.tex0.cbp;
        k.texW = s.textureWidth;
        k.texH = s.textureHeight;
        k.tbw = std::max<uint8_t>(c.tex0.tbw, 1u);
        k.tpsm = c.tex0.psm;
        k.tcc = c.tex0.tcc;
        k.tfx = c.tex0.tfx;
        k.cpsm = c.tex0.cpsm;
        k.csm = c.tex0.csm;
        k.csa = c.tex0.csa;
        k.fst = s.prim.fst ? 1u : 0u;
        k.tme = s.prim.tme ? 1u : 0u;
        k.fge = s.prim.fge ? 1u : 0u;
        k.abe = s.prim.abe ? 1u : 0u;
        k.pabe = s.pabe ? 1u : 0u;
        k.zmask = c.zbuf.zmask ? 1u : 0u;
        k.linearFilter = s.linearFilter ? 1u : 0u;
        k.fba = static_cast<uint8_t>(c.fba & 1ull);
        k.ta0 = s.texa.ta0;
        k.ta1 = s.texa.ta1;
        k.aem = s.texa.aem ? 1u : 0u;
        k.fogR = s.fogR;
        k.fogG = s.fogG;
        k.fogB = s.fogB;
        k.clamp = c.clamp;
        k.alpha = c.alpha;
        k.test = c.test;

        if (k.tme == 0u)
        {
            k.tbp0 = 0u;
            k.cbp = 0u;
            k.texW = 1u;
            k.texH = 1u;
            k.tbw = 1u;
            k.tpsm = 0u;
            k.tcc = 0u;
            k.tfx = 0u;
            k.cpsm = 0u;
            k.csm = 0u;
            k.csa = 0u;
            k.linearFilter = 0u;
            k.ta0 = 0u;
            k.ta1 = 0u;
            k.aem = 0u;
            k.clamp = 0ull;
        }
        else
        {
            if (!isIndexedPsm(k.tpsm))
            {
                k.cbp = 0u;
                k.cpsm = 0u;
                k.csm = 0u;
                k.csa = 0u;
            }
            if (k.tpsm == GS_PSM_CT32)
            {
                k.ta0 = 0u;
                k.ta1 = 0u;
                k.aem = 0u;
            }
            if ((k.clamp & 3u) <= 1u && ((k.clamp >> 2u) & 3u) <= 1u)
                k.clamp &= 0xFull;
        }
        if (k.abe == 0u)
        {
            k.alpha = 0ull;
            k.pabe = 0u;
        }
        if (k.fge == 0u)
        {
            k.fogR = 0u;
            k.fogG = 0u;
            k.fogB = 0u;
        }
        return k;
    }

    enum class GlCmdType : uint8_t
    {
        Draw = 0,
        DrawGpuVbo = 1,
        DrawGpuStrip = 2,
        DrawGpuVu1Strip = 3,
        LoadClut = 4,
        BeginTransfer = 5,
        UploadImage = 6,
        ClearFramebuffer = 7,
        TextureFlush = 8,
        Reset = 9,
    };

    struct GlCmd
    {
        GlCmdType type = GlCmdType::Draw;
        uint32_t u0 = 0u;
        uint32_t u1 = 0u;
        uint64_t uploadOffset = 0ull;
        union
        {
            struct
            {
                GSTex0Reg tex0;
                GSTexClutReg texclut;
            } clut;
            GSTransferCommand transfer;
            struct
            {
                GSContext context;
                uint32_t rgba;
            } clear;
            uint64_t vu1UboOffset;
        } payload{};

        GlCmd() noexcept {}
    };

    struct GSPmodeState
    {
        bool enableCrt1 = false;
        bool enableCrt2 = false;
        bool mmod = false;
        bool amod = false;
        bool slbg = false;
        uint8_t alp = 0u;
    };

    inline GSPmodeState decodePmode(uint64_t pmode64)
    {
        return {
            (pmode64 & 0x1ull) != 0ull,
            (pmode64 & 0x2ull) != 0ull,
            ((pmode64 >> 5) & 0x1ull) != 0ull,
            ((pmode64 >> 6) & 0x1ull) != 0ull,
            ((pmode64 >> 7) & 0x1ull) != 0ull,
            static_cast<uint8_t>((pmode64 >> 8) & 0xFFu)};
    }

    inline GSFrameReg decodeDisplayFrame(uint64_t dispfb64)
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

    inline GSDisplayReadOrigin decodeDisplayReadOrigin(uint64_t dispfb64)
    {
        return {
            static_cast<uint32_t>((dispfb64 >> 32) & 0x7FFu),
            static_cast<uint32_t>((dispfb64 >> 43) & 0x7FFu)};
    }

    inline void decodeDisplaySize(uint64_t display64, uint32_t &outWidth, uint32_t &outHeight)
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
        outWidth = std::min<uint32_t>(outWidth, kMaxDisplayWidth);
        outHeight = std::min<uint32_t>(outHeight, kMaxDisplayHeight);
    }

    inline bool hasDisplaySetup(uint64_t display64, const GSFrameReg &frame)
    {
        const uint32_t dw = static_cast<uint32_t>((display64 >> 32) & 0x0FFFu);
        const uint32_t dh = static_cast<uint32_t>((display64 >> 44) & 0x07FFu);
        const uint32_t magh = static_cast<uint32_t>((display64 >> 23) & 0x0Fu);
        return frame.fbw != 0u || dw != 0u || dh != 0u || magh != 0u;
    }

    inline bool isFourBitIndexedPsm(uint8_t psm)
    {
        return psm == GS_PSM_T4 || psm == GS_PSM_T4HL || psm == GS_PSM_T4HH;
    }

    inline bool isEightBitIndexedPsm(uint8_t psm)
    {
        return psm == GS_PSM_T8 || psm == GS_PSM_T8H;
    }

    inline bool isIndexedPsm(uint8_t psm)
    {
        return isFourBitIndexedPsm(psm) || isEightBitIndexedPsm(psm);
    }

    inline uint32_t swizzleClutIndexCSM1(uint32_t index)
    {
        return (index & ~0x18u) | ((index & 0x08u) << 1u) | ((index & 0x10u) >> 1u);
    }

    inline uint32_t Rgba5551ToRgba8888(uint16_t c)
    {
        const uint32_t r = ((c >> 0) & 0x1Fu) << 3u;
        const uint32_t g = ((c >> 5) & 0x1Fu) << 3u;
        const uint32_t b = ((c >> 10) & 0x1Fu) << 3u;
        const uint32_t a = ((c >> 15) & 0x01u) << 7u;
        return r | (g << 8u) | (b << 16u) | (a << 24u);
    }

    inline uint32_t Rgba5551ToRgba8888Expanded(uint16_t c)
    {
        const uint32_t r = c & 0x1Fu;
        const uint32_t g = (c >> 5u) & 0x1Fu;
        const uint32_t b = (c >> 10u) & 0x1Fu;
        return ((r << 3u) | (r >> 2u)) |
               (((g << 3u) | (g >> 2u)) << 8u) |
               (((b << 3u) | (b >> 2u)) << 16u) |
               ((c & 0x8000u) ? 0xFF000000u : 0x00000000u);
    }

    inline uint16_t Rgba8888ToRgba5551(uint32_t c)
    {
        const uint32_t r = ((c >> 0) & 0xFFu) >> 3u;
        const uint32_t g = ((c >> 8) & 0xFFu) >> 3u;
        const uint32_t b = ((c >> 16) & 0xFFu) >> 3u;
        const uint32_t a = ((c >> 24) & 0xFFu) >> 7u;
        return static_cast<uint16_t>(r | (g << 5u) | (b << 10u) | (a << 15u));
    }

    inline uint32_t applyTexa(const GSTexaReg &texa, uint8_t psm, uint32_t texel)
    {
        if (psm == GS_PSM_CT32)
            return texel;
        const uint8_t r = static_cast<uint8_t>(texel & 0xFFu);
        const uint8_t g = static_cast<uint8_t>((texel >> 8) & 0xFFu);
        const uint8_t b = static_cast<uint8_t>((texel >> 16) & 0xFFu);
        const bool rgbZero = r == 0u && g == 0u && b == 0u;
        uint8_t a = static_cast<uint8_t>((texel >> 24) & 0xFFu);
        if (psm == GS_PSM_CT24)
        {
            a = (texa.aem && rgbZero) ? 0u : texa.ta0;
        }
        else if (psm == GS_PSM_CT16 || psm == GS_PSM_CT16S)
        {
            if ((a & 0x80u) != 0u)
                a = texa.ta1;
            else
                a = (texa.aem && rgbZero) ? 0u : texa.ta0;
        }
        return (texel & 0x00FFFFFFu) | (static_cast<uint32_t>(a) << 24u);
    }

    inline float normalizeZ(double z, uint8_t zpsm)
    {
        double maxZ = 16777215.0; // Z24 default
        switch (zpsm)
        {
        case GS_PSM_Z16:
        case GS_PSM_Z16S:
            maxZ = 65535.0;
            break;
        case GS_PSM_Z32:
            maxZ = 4294967295.0;
            break;
        case GS_PSM_Z24:
        default:
            maxZ = 16777215.0;
            break;
        }
        const double norm = z / maxZ;
        if (norm <= 0.0)
            return 0.0f;
        if (norm >= 1.0)
            return 1.0f;
        return static_cast<float>(norm);
    }

    inline void calcPageSpan(uint32_t basePtrBlock, uint32_t bw, uint8_t psm, uint32_t w, uint32_t h, uint32_t &outStartPage, uint32_t &outPageCount)
    {
        outStartPage = (basePtrBlock >> 5u) & (kPageCount - 1u);
        const uint32_t effectiveBw = std::max<uint32_t>(bw, 1u);
        uint32_t pagesX = 1u;
        uint32_t pagesY = 1u;
        switch (psm)
        {
        case GS_PSM_T4:
            pagesX = std::max<uint32_t>(1u, (w + 127u) >> 7u);
            pagesY = std::max<uint32_t>(1u, (h + 127u) >> 7u);
            outPageCount = std::max<uint32_t>(1u, (pagesY - 1u) * std::max<uint32_t>(1u, effectiveBw >> 1u) + pagesX + (((basePtrBlock & 31u) != 0u) ? 1u : 0u));
            break;
        case GS_PSM_T8:
            pagesX = std::max<uint32_t>(1u, (w + 127u) >> 7u);
            pagesY = std::max<uint32_t>(1u, (h + 63u) >> 6u);
            outPageCount = std::max<uint32_t>(1u, (pagesY - 1u) * std::max<uint32_t>(1u, effectiveBw >> 1u) + pagesX + (((basePtrBlock & 31u) != 0u) ? 1u : 0u));
            break;
        case GS_PSM_CT16:
        case GS_PSM_CT16S:
        case GS_PSM_Z16:
        case GS_PSM_Z16S:
            pagesX = std::max<uint32_t>(1u, (w + 63u) >> 6u);
            pagesY = std::max<uint32_t>(1u, (h + 63u) >> 6u);
            outPageCount = std::max<uint32_t>(1u, (pagesY - 1u) * effectiveBw + pagesX + (((basePtrBlock & 31u) != 0u) ? 1u : 0u));
            break;
        default:
            pagesX = std::max<uint32_t>(1u, (w + 63u) >> 6u);
            pagesY = std::max<uint32_t>(1u, (h + 31u) >> 5u);
            outPageCount = std::max<uint32_t>(1u, (pagesY - 1u) * effectiveBw + pagesX + (((basePtrBlock & 31u) != 0u) ? 1u : 0u));
            break;
        }
        outPageCount = std::min<uint32_t>(outPageCount, kPageCount);
    }

    GLuint compileShader(GLenum type, const char *src, const char *label)
    {
        const GLuint sh = glCreateShader(type);
        glShaderSource(sh, 1, &src, nullptr);
        glCompileShader(sh);
        GLint ok = 0;
        glGetShaderiv(sh, GL_COMPILE_STATUS, &ok);
        if (!ok)
        {
            char log[1024]{};
            glGetShaderInfoLog(sh, sizeof(log) - 1, nullptr, log);
            std::fprintf(stderr, "[gs_gl] shader compile error (%s): %s\n", label, log);
            glDeleteShader(sh);
            return 0u;
        }
        return sh;
    }

    constexpr const char *kGsVertexShader = R"GLSL(
#version 330 core
layout(location = 0) in vec3 aPos;
layout(location = 1) in vec3 aSTQ;
layout(location = 2) in vec4 aColor;
layout(location = 3) in float aFog;

layout(std140) uniform GsStateBlock
{
    vec4 uInvFbSizeAndPad;
    vec4 uFogColorAndPad;
    vec4 uTexaParamsAndPad;
    ivec4 uTexSizes;
    ivec4 uClampBounds;
    ivec4 uAlphaParams;
    ivec4 uWrapAndModes;
    ivec4 uTexFlags;
    ivec4 uTfxFlags;
    ivec4 uAteFlags;
    ivec4 uMiscFlags;
    ivec4 uBlendFlags;
};

out vec3 vSTQ;
out vec4 vColor;
out float vFog;

void main()
{
    vec2 ndc = aPos.xy * uInvFbSizeAndPad.xy * 2.0 - 1.0;
    gl_Position = vec4(ndc, aPos.z * 2.0 - 1.0, 1.0);
    vSTQ = aSTQ;
    vColor = aColor;
    vFog = aFog;
}
)GLSL";

    constexpr const char *kGsVu1VertexShader = R"GLSL(
#version 330 core
layout(location = 0) in vec3 aPos;
layout(location = 1) in vec2 aUV;
layout(location = 2) in vec4 aColor;
layout(location = 3) in uint aBatchIndex;

layout(std140) uniform GsStateBlock
{
    vec4 uInvFbSizeAndPad;
    vec4 uFogColorAndPad;
    vec4 uTexaParamsAndPad;
    ivec4 uTexSizes;
    ivec4 uClampBounds;
    ivec4 uAlphaParams;
    ivec4 uWrapAndModes;
    ivec4 uTexFlags;
    ivec4 uTfxFlags;
    ivec4 uAteFlags;
    ivec4 uMiscFlags;
    ivec4 uBlendFlags;
};

struct Vu1BatchData
{
    mat4 mvp;
    vec4 uvFog;       // xy = uvBiasXY, z = fogScale, w = fogBias
    vec4 gsOffsetZ;   // xy = ofx/ofy, z = invZMax, w = isXyzf2
    vec4 fogFallback; // x = curFogNorm, yzw = worldCamPos
    vec4 modelRow0;
    vec4 modelRow1;
    vec4 modelRow2;
};

layout(std140) uniform Vu1BatchBlock
{
    Vu1BatchData uBatches[96];
};

out vec3 vSTQ;
out vec4 vColor;
out float vFog;

void main()
{
    Vu1BatchData b = uBatches[aBatchIndex];
    vec4 clip = b.mvp * vec4(aPos, 1.0);
    float q;
    if (clip.w == 0.0)
    {
        q = ((floatBitsToUint(clip.w) & 0x80000000u) != 0u) ? -3.402823466e+38 : 3.402823466e+38;
    }
    else
    {
        q = 1.0 / clip.w;
    }
    vec2 scFloat = clamp(clip.xy * q * 16.0, vec2(-2147483520.0), vec2(2147483520.0));
    ivec2 sc16 = ivec2(trunc(scFloat)) & 0xFFFF;
    vec2 posXY = vec2(sc16) * (1.0 / 16.0) - b.gsOffsetZ.xy;
    float zFloat = clamp(clip.z * q * 16.0, -2147483520.0, 2147483520.0);
    uint rawZ = uint(int(trunc(zFloat)));
    uint zInt = (b.gsOffsetZ.w > 0.5) ? ((rawZ >> 4u) & 0xFFFFFFu) : rawZ;
    float zNorm = clamp(float(zInt) * b.gsOffsetZ.z, 0.0, 1.0);
    vec2 ndc = posXY * uInvFbSizeAndPad.xy * 2.0 - 1.0;
    gl_Position = vec4(ndc, zNorm * 2.0 - 1.0, 1.0);
    float qSafe = (q == 0.0) ? 1.0 : q;
    vSTQ = vec3((aUV + b.uvFog.xy) * q, qSafe);
    vColor = aColor;
    if (b.gsOffsetZ.w > 0.5)
    {
        float fogRaw = clamp((clip.w - b.uvFog.w) * b.uvFog.z, 0.0, 0.99609375);
        uint fog12 = uint(int(trunc(fogRaw * 4096.0)));
        vFog = float((fog12 >> 4u) & 0xFFu) * (1.0 / 255.0);
    }
    else
    {
        vFog = b.fogFallback.x;
    }
}
)GLSL";

    constexpr const char *kShadowDepthVertexShader = R"GLSL(
#version 330 core
layout(location = 0) in vec3 aPos;
uniform mat4 uLightVp;
void main()
{
    gl_Position = uLightVp * vec4(aPos, 1.0);
}
)GLSL";

    constexpr const char *kShadowDepthFragmentShader = R"GLSL(
#version 330 core
void main()
{
}
)GLSL";

    constexpr const char *kShadowReceiveVertexShader = R"GLSL(
#version 330 core
out vec2 vUv;
void main()
{
    vec2 p = vec2((gl_VertexID == 1) ? 3.0 : -1.0, (gl_VertexID == 2) ? 3.0 : -1.0);
    vUv = p * 0.5 + 0.5;
    gl_Position = vec4(p, 0.0, 1.0);
}
)GLSL";

    constexpr const char *kShadowReceiveFragmentShader = R"GLSL(
#version 330 core
in vec2 vUv;
out vec4 fragColor;

uniform sampler2D uSceneDepth;
uniform sampler2DShadow uShadowMap;
uniform mat4 uInvVp;
uniform mat4 uLightVp;
uniform vec2 uFbSize;
uniform vec2 uOfxy;
uniform float uZMax;
uniform float uIsXyzf2;
uniform vec3 uSunDir;
uniform vec3 uAmbientRgb;
uniform float uShadowStrength;
uniform float uShadowTexelSize;

const vec2 kPoisson16[16] = vec2[16](
    vec2(-0.94201624, -0.39906216),
    vec2( 0.94558609, -0.76890725),
    vec2(-0.09418410, -0.92938870),
    vec2( 0.34495938,  0.29387760),
    vec2(-0.91588581,  0.45771432),
    vec2(-0.81544232, -0.87912464),
    vec2(-0.38277543,  0.27676845),
    vec2( 0.97484398,  0.75648379),
    vec2( 0.44323325, -0.97511554),
    vec2( 0.53742981, -0.47373420),
    vec2(-0.26496911, -0.41893023),
    vec2( 0.79197514,  0.19090188),
    vec2(-0.24188840,  0.99706507),
    vec2(-0.81409955,  0.91437590),
    vec2( 0.19984126,  0.78641367),
    vec2( 0.14383161, -0.14100790)
);

void main()
{
    float d = texture(uSceneDepth, vUv).r;
    if (d <= 0.00001)
        discard;

    vec2 posXY = vUv * uFbSize;
    float clipZOverW = (uIsXyzf2 > 0.5) ? (d * uZMax) : (d * uZMax * (1.0 / 16.0));
    vec4 worldH = uInvVp * vec4(posXY + uOfxy, clipZOverW, 1.0);
    if (abs(worldH.w) < 1e-6)
        discard;
    vec3 worldPos = worldH.xyz / worldH.w;

    vec3 dpdx_unused = vec3(0.0);
    vec4 sc = uLightVp * vec4(worldPos - uSunDir * 0.14, 1.0);
    vec3 proj = sc.xyz / sc.w;
    vec2 sUv = proj.xy * 0.5 + 0.5;
    float sDepth = proj.z * 0.5 + 0.5;

    if (sUv.x <= 0.0 || sUv.x >= 1.0 || sUv.y <= 0.0 || sUv.y >= 1.0 || sDepth <= 0.0 || sDepth >= 1.0)
        discard;

    float ign = fract(52.9829189 * fract(dot(gl_FragCoord.xy, vec2(0.06711056, 0.00583715))));
    float angle = ign * 6.2831853;
    float ca = cos(angle);
    float sa = sin(angle);
    mat2 rot = mat2(ca, sa, -sa, ca);

    float filterRadius = uShadowTexelSize * 2.0;
    float depthBias = 0.0018;
    float refDepth = sDepth - depthBias;

    float lit = 0.0;
    for (int i = 0; i < 16; ++i)
    {
        vec2 off = (rot * kPoisson16[i]) * filterRadius;
        lit += texture(uShadowMap, vec3(sUv + off, refDepth));
    }
    lit *= (1.0 / 16.0);

    float shadowAmt = 1.0 - lit;
    float edgeDist = max(abs(proj.x), abs(proj.y));
    float edgeFade = smoothstep(0.76, 0.98, edgeDist);
    shadowAmt *= (1.0 - edgeFade);
    if (shadowAmt <= 0.002)
        discard;

    vec3 shadowTint = mix(uAmbientRgb * 0.45, vec3(0.06, 0.11, 0.20), 0.55);
    fragColor = vec4(shadowTint, clamp(shadowAmt * uShadowStrength, 0.0, 0.82));
}
)GLSL";

    constexpr const char *kGsFragmentShader = R"GLSL(
#version 330 core
in vec3 vSTQ;
in vec4 vColor;
in float vFog;

uniform usampler2D uTexIdx;
uniform sampler2D uClut;
uniform sampler2D uTexColor;
uniform sampler2D uDateCopy;
uniform int uAteDiscardMode; // 0 = off, 1 = discard on fail (normal / pass 1), 2 = discard on pass (pass 2)

layout(std140) uniform GsStateBlock
{
    vec4 uInvFbSizeAndPad;
    vec4 uFogColorAndPad;
    vec4 uTexaParamsAndPad;
    ivec4 uTexSizes;       // xy = uTexSize, zw = uActualTexSize
    ivec4 uClampBounds;    // minU, maxU, minV, maxV
    ivec4 uAlphaParams;    // a, b, c, d
    ivec4 uWrapAndModes;   // xy = uWrapMode, z = uTme, w = uFst
    ivec4 uTexFlags;       // x = uIsPaletted, y = uLinearFilter, z = uAnisoLevel, w = uHwSample
    ivec4 uTfxFlags;       // x = uTfx, y = uTcc, z = uFge, w = uRttScale
    ivec4 uAteFlags;       // x = uAte, y = uAtst, z = uAref, w = uFba
    ivec4 uMiscFlags;      // x = uPabe, y = uTexaMode, z = uDate, w = uDatm
    ivec4 uBlendFlags;     // x = uShaderBlend, y = uAlphaFix, z = uFpsmisCt24, w = uPreScaleSrcMode
};

#define uInvFbSize (uInvFbSizeAndPad.xy)
#define uFogColor (uFogColorAndPad.rgb)
#define uTexaParams (uTexaParamsAndPad.xyz)
#define uTexSize (uTexSizes.xy)
#define uActualTexSize (uTexSizes.zw)
#define uWrapMode (uWrapAndModes.xy)
#define uTme (uWrapAndModes.z)
#define uFst (uWrapAndModes.w)
#define uIsPaletted (uTexFlags.x)
#define uLinearFilter (uTexFlags.y)
#define uAnisoLevel (uTexFlags.z)
#define uHwSample (uTexFlags.w)
#define uTfx (uTfxFlags.x)
#define uTcc (uTfxFlags.y)
#define uFge (uTfxFlags.z)
#define uRttScale (uTfxFlags.w)
#define uAte (uAteFlags.x)
#define uAtst (uAteFlags.y)
#define uAref (uAteFlags.z)
#define uFba (uAteFlags.w)
#define uPabe (uMiscFlags.x)
#define uTexaMode (uMiscFlags.y)
#define uDate (uMiscFlags.z)
#define uDatm (uMiscFlags.w)
#define uShaderBlend (uBlendFlags.x)
#define uAlphaFix (uBlendFlags.y)
#define uFpsmisCt24 (uBlendFlags.z)
#define uPreScaleSrcMode (uBlendFlags.w)

layout(location = 0, index = 0) out vec4 fragColor;
layout(location = 0, index = 1) out vec4 fragAlpha;

int wrapCoord(int c, int size, int mode, int cmin, int cmax)
{
    if (mode == 0)
    {
        return c & (size - 1);
    }
    if (mode == 1)
    {
        return clamp(c, 0, size - 1);
    }
    if (mode == 2)
    {
        return clamp(clamp(c, cmin, cmax), 0, size - 1);
    }
    return ((c & cmin) | cmax) & (size - 1);
}

int wrapCoordScaled(int c, int size, int mode, int cmin, int cmax, int rs)
{
    if (rs <= 1)
        return wrapCoord(c, size, mode, cmin, cmax);
    int scaledSize = max(size * rs, 1);
    if (mode == 0)
    {
        int m = c % scaledSize;
        return (m < 0) ? (m + scaledSize) : m;
    }
    if (mode == 1)
    {
        return clamp(c, 0, scaledSize - 1);
    }
    if (mode == 2)
    {
        return clamp(clamp(c, cmin * rs, (cmax + 1) * rs - 1), 0, scaledSize - 1);
    }
    int baseC = (c >= 0) ? (c / rs) : ((c - rs + 1) / rs);
    int sub = c - baseC * rs;
    int wrappedBase = wrapCoord(baseC, size, 3, cmin, cmax);
    return clamp(wrappedBase * rs + sub, 0, scaledSize - 1);
}

vec4 fetchTexel(ivec2 coord)
{
    if (uIsPaletted != 0)
    {
        ivec2 pCoord = ivec2(clamp(coord.x, 0, uActualTexSize.x - 1), clamp(coord.y, 0, uActualTexSize.y - 1));
        uint idx = texelFetch(uTexIdx, pCoord, 0).r;
        return texelFetch(uClut, ivec2(int(idx), 0), 0);
    }
    ivec2 cCoord = ivec2(clamp(coord.x, 0, max(uActualTexSize.x - 1, 0)), clamp(coord.y, 0, max(uActualTexSize.y - 1, 0)));
    vec4 t = texelFetch(uTexColor, cCoord, 0);
    if (uTexaMode == 1)
    {
        bool rgbZero = (t.r < 0.002 && t.g < 0.002 && t.b < 0.002);
        t.a = (uTexaParams.z > 0.5 && rgbZero) ? 0.0 : uTexaParams.x;
    }
    else if (uTexaMode == 2)
    {
        bool rgbZero = (t.r < 0.002 && t.g < 0.002 && t.b < 0.002);
        if (t.a >= 0.49)
            t.a = uTexaParams.y;
        else
            t.a = (uTexaParams.z > 0.5 && rgbZero) ? 0.0 : uTexaParams.x;
    }
    return t;
}

vec4 sampleBilinear(vec2 tc, int rs)
{
    vec2 s = tc - 0.5;
    ivec2 p0 = ivec2(floor(s));
    vec2 f = s - vec2(p0);
    int u0 = wrapCoordScaled(p0.x,     uTexSize.x, uWrapMode.x, uClampBounds.x, uClampBounds.y, rs);
    int u1 = wrapCoordScaled(p0.x + 1, uTexSize.x, uWrapMode.x, uClampBounds.x, uClampBounds.y, rs);
    int v0 = wrapCoordScaled(p0.y,     uTexSize.y, uWrapMode.y, uClampBounds.z, uClampBounds.w, rs);
    int v1 = wrapCoordScaled(p0.y + 1, uTexSize.y, uWrapMode.y, uClampBounds.z, uClampBounds.w, rs);

    vec4 c00 = fetchTexel(ivec2(u0, v0));
    vec4 c10 = fetchTexel(ivec2(u1, v0));
    vec4 c01 = fetchTexel(ivec2(u0, v1));
    vec4 c11 = fetchTexel(ivec2(u1, v1));
    return mix(mix(c00, c10, f.x), mix(c01, c11, f.x), f.y);
}

vec4 sampleGsTexture()
{
    if (uHwSample != 0)
    {
        vec2 uv;
        if (uFst != 0)
        {
            uv = vSTQ.xy / max(vec2(uTexSize), vec2(1.0));
        }
        else
        {
            float q = (abs(vSTQ.z) > 1.0e-8) ? vSTQ.z : 1.0;
            uv = vSTQ.xy / q;
        }
        return texture(uTexColor, uv);
    }

    vec2 tc;
    if (uFst != 0)
    {
        tc = vSTQ.xy;
    }
    else
    {
        float q = (abs(vSTQ.z) > 1.0e-8) ? vSTQ.z : 1.0;
        tc = (vSTQ.xy / q) * vec2(uTexSize);
    }

    int rs = (uIsPaletted == 0) ? max(uRttScale, 1) : 1;
    if (rs > 1)
        tc *= float(rs);

    if (uLinearFilter == 0)
    {
        int iu = wrapCoordScaled(int(floor(tc.x)), uTexSize.x, uWrapMode.x, uClampBounds.x, uClampBounds.y, rs);
        int iv = wrapCoordScaled(int(floor(tc.y)), uTexSize.y, uWrapMode.y, uClampBounds.z, uClampBounds.w, rs);
        return fetchTexel(ivec2(iu, iv));
    }

    if (uAnisoLevel > 1 && uFst == 0 && rs == 1)
    {
        vec2 dx = dFdx(tc);
        vec2 dy = dFdy(tc);
        float lenX2 = dot(dx, dx);
        float lenY2 = dot(dy, dy);
        vec2 majorAxis = (lenX2 >= lenY2) ? dx : dy;
        float majorLen = sqrt(max(lenX2, lenY2));
        float minorLen = sqrt(max(min(lenX2, lenY2), 1.0e-6));
        int taps = clamp(int(ceil(majorLen / minorLen)), 1, uAnisoLevel);
        if (taps > 1 && majorLen > 1.0)
        {
            vec2 stepVec = majorAxis / float(taps);
            vec2 startTc = tc - 0.5 * stepVec * float(taps - 1);
            vec4 acc = vec4(0.0);
            for (int i = 0; i < taps; ++i)
            {
                acc += sampleBilinear(startTc + stepVec * float(i), rs);
            }
            return acc / float(taps);
        }
    }

    return sampleBilinear(tc, rs);
}

bool evalAlphaTest(int aInt)
{
    if (uAtst == 0) return false;
    if (uAtst == 1) return true;
    if (uAtst == 2) return aInt < uAref;
    if (uAtst == 3) return aInt <= uAref;
    if (uAtst == 4) return aInt == uAref;
    if (uAtst == 5) return aInt >= uAref;
    if (uAtst == 6) return aInt > uAref;
    if (uAtst == 7) return aInt != uAref;
    return true;
}

void main()
{
    if (uDate != 0)
    {
        float da = texelFetch(uDateCopy, ivec2(gl_FragCoord.xy), 0).a;
        int dBit = (da >= 0.499) ? 1 : 0;
        if (dBit != uDatm)
            discard;
    }

    vec4 col = vColor;
    if (uTme != 0)
    {
        vec4 tex = sampleGsTexture();
        if (uTfx == 0)
        {
            col.rgb = clamp(tex.rgb * vColor.rgb * (255.0 / 128.0), 0.0, 1.0);
            col.a = (uTcc != 0) ? clamp(tex.a * vColor.a * (255.0 / 128.0), 0.0, 1.0) : vColor.a;
        }
        else if (uTfx == 1)
        {
            col.rgb = tex.rgb;
            col.a = (uTcc != 0) ? tex.a : vColor.a;
        }
        else if (uTfx == 2)
        {
            col.rgb = clamp(tex.rgb * vColor.rgb * (255.0 / 128.0) + vColor.a, 0.0, 1.0);
            col.a = (uTcc != 0) ? clamp(tex.a + vColor.a, 0.0, 1.0) : vColor.a;
        }
        else
        {
            col.rgb = clamp(tex.rgb * vColor.rgb * (255.0 / 128.0) + vColor.a, 0.0, 1.0);
            col.a = (uTcc != 0) ? tex.a : vColor.a;
        }
    }

    if (uFge != 0)
    {
        col.rgb = mix(uFogColor, col.rgb, vFog);
    }

    int aInt = int(floor(col.a * 255.0 + 0.5));
    if (uAteDiscardMode != 0)
    {
        bool pass = evalAlphaTest(aInt);
        if (uAteDiscardMode == 1 && !pass) discard;
        if (uAteDiscardMode == 2 && pass) discard;
    }

    float rawA = col.a;
    if (uShaderBlend != 0)
    {
        if (uPabe == 0 || aInt >= 128)
        {
            vec4 dst = texelFetch(uDateCopy, ivec2(gl_FragCoord.xy), 0);
            vec3 Cs = floor(col.rgb * 255.0 + 0.5);
            vec3 Cd = floor(dst.rgb * 255.0 + 0.5);
            int daInt = (uFpsmisCt24 != 0) ? 128 : int(floor(dst.a * 255.0 + 0.5));
            int cAlpha = (uAlphaParams.z == 0) ? aInt : ((uAlphaParams.z == 1) ? daInt : uAlphaFix);
            vec3 Av = (uAlphaParams.x == 0) ? Cs : ((uAlphaParams.x == 1) ? Cd : vec3(0.0));
            vec3 Bv = (uAlphaParams.y == 0) ? Cs : ((uAlphaParams.y == 1) ? Cd : vec3(0.0));
            vec3 Dv = (uAlphaParams.w == 0) ? Cs : ((uAlphaParams.w == 1) ? Cd : vec3(0.0));
            vec3 res = clamp(floor(((Av - Bv) * float(cAlpha)) / 128.0) + Dv, 0.0, 255.0);
            col.rgb = res / 255.0;
        }
    }
    else if (uPreScaleSrcMode == 1)
    {
        col.rgb = clamp(col.rgb * (float(aInt) / 128.0), 0.0, 1.0);
    }
    else if (uPreScaleSrcMode == 2)
    {
        col.rgb = clamp(col.rgb * (float(uAlphaFix) / 128.0), 0.0, 1.0);
    }
    if (uFba != 0)
    {
        int fbaInt = aInt | 128;
        col.a = float(fbaInt) / 255.0;
    }

    fragColor = col;
    float blendA = (uPabe != 0 && aInt < 128) ? 1.0 : clamp(rawA * (255.0 / 128.0), 0.0, 1.0);
    fragAlpha = vec4(0.0, 0.0, 0.0, blendA);
}
)GLSL";

    constexpr const char *kGsVu1ReflVertexShader = R"GLSL(
#version 330 core
layout(location = 0) in vec3 aPos;
layout(location = 1) in vec2 aUV;
layout(location = 2) in vec4 aColor;
layout(location = 3) in uint aBatchIndex;
layout(location = 4) in uint aPackedNormal;

layout(std140) uniform GsStateBlock
{
    vec4 uInvFbSizeAndPad;
    vec4 uFogColorAndPad;
    vec4 uTexaParamsAndPad;
    ivec4 uTexSizes;
    ivec4 uClampBounds;
    ivec4 uAlphaParams;
    ivec4 uWrapAndModes;
    ivec4 uTexFlags;
    ivec4 uTfxFlags;
    ivec4 uAteFlags;
    ivec4 uMiscFlags;
    ivec4 uBlendFlags;
};

struct Vu1BatchData
{
    mat4 mvp;
    vec4 uvFog;       // xy = uvBiasXY, z = fogScale, w = fogBias
    vec4 gsOffsetZ;   // xy = ofx/ofy, z = invZMax, w = isXyzf2
    vec4 fogFallback; // x = curFogNorm, yzw = worldCamPos
    vec4 modelRow0;
    vec4 modelRow1;
    vec4 modelRow2;
};

layout(std140) uniform Vu1BatchBlock
{
    Vu1BatchData uBatches[96];
};

out vec3 vSTQ;
out vec4 vColor;
out float vFog;
out vec3 vWorldPos;
out vec3 vWorldNormal;
out vec3 vWorldCamPos;

vec3 unpackSnorm3x10(uint p)
{
    int ix = (int(p) << 22) >> 22;
    int iy = (int(p >> 10u) << 22) >> 22;
    int iz = (int(p >> 20u) << 22) >> 22;
    return vec3(float(ix), float(iy), float(iz)) * (1.0 / 511.0);
}

void main()
{
    Vu1BatchData b = uBatches[aBatchIndex];
    vec4 clip = b.mvp * vec4(aPos, 1.0);
    float q;
    if (clip.w == 0.0)
    {
        q = ((floatBitsToUint(clip.w) & 0x80000000u) != 0u) ? -3.402823466e+38 : 3.402823466e+38;
    }
    else
    {
        q = 1.0 / clip.w;
    }
    vec2 scFloat = clamp(clip.xy * q * 16.0, vec2(-2147483520.0), vec2(2147483520.0));
    ivec2 sc16 = ivec2(trunc(scFloat)) & 0xFFFF;
    vec2 posXY = vec2(sc16) * (1.0 / 16.0) - b.gsOffsetZ.xy;
    float zFloat = clamp(clip.z * q * 16.0, -2147483520.0, 2147483520.0);
    uint rawZ = uint(int(trunc(zFloat)));
    uint zInt = (b.gsOffsetZ.w > 0.5) ? ((rawZ >> 4u) & 0xFFFFFFu) : rawZ;
    float zNorm = clamp(float(zInt) * b.gsOffsetZ.z, 0.0, 1.0);
    vec2 ndc = posXY * uInvFbSizeAndPad.xy * 2.0 - 1.0;
    gl_Position = vec4(ndc, zNorm * 2.0 - 1.0, 1.0);
    float qSafe = (q == 0.0) ? 1.0 : q;
    vSTQ = vec3((aUV + b.uvFog.xy) * q, qSafe);
    vColor = aColor;
    if (b.gsOffsetZ.w > 0.5)
    {
        float fogRaw = clamp((clip.w - b.uvFog.w) * b.uvFog.z, 0.0, 0.99609375);
        uint fog12 = uint(int(trunc(fogRaw * 4096.0)));
        vFog = float((fog12 >> 4u) & 0xFFu) * (1.0 / 255.0);
    }
    else
    {
        vFog = b.fogFallback.x;
    }

    vec4 lp = vec4(aPos, 1.0);
    vWorldPos = vec3(dot(b.modelRow0, lp), dot(b.modelRow1, lp), dot(b.modelRow2, lp));
    vec3 ln = unpackSnorm3x10(aPackedNormal);
    vWorldNormal = vec3(dot(b.modelRow0.xyz, ln), dot(b.modelRow1.xyz, ln), dot(b.modelRow2.xyz, ln));
    vWorldCamPos = b.fogFallback.yzw;
}
)GLSL";

    constexpr const char *kGsVu1ReflFragmentShader = R"GLSL(
#version 330 core
in vec3 vSTQ;
in vec4 vColor;
in float vFog;
in vec3 vWorldPos;
in vec3 vWorldNormal;
in vec3 vWorldCamPos;

uniform usampler2D uTexIdx;
uniform sampler2D uClut;
uniform sampler2D uTexColor;
uniform sampler2D uDateCopy;
uniform int uAteDiscardMode;
uniform vec3 uSunDir;
uniform vec3 uAmbientRgb;

layout(std140) uniform GsStateBlock
{
    vec4 uInvFbSizeAndPad;
    vec4 uFogColorAndPad;
    vec4 uTexaParamsAndPad;
    ivec4 uTexSizes;
    ivec4 uClampBounds;
    ivec4 uAlphaParams;
    ivec4 uWrapAndModes;
    ivec4 uTexFlags;
    ivec4 uTfxFlags;
    ivec4 uAteFlags;
    ivec4 uMiscFlags;
    ivec4 uBlendFlags;
};

#define uInvFbSize (uInvFbSizeAndPad.xy)
#define uFogColor (uFogColorAndPad.rgb)
#define uTexaParams (uTexaParamsAndPad.xyz)
#define uTexSize (uTexSizes.xy)
#define uActualTexSize (uTexSizes.zw)
#define uWrapMode (uWrapAndModes.xy)
#define uTme (uWrapAndModes.z)
#define uFst (uWrapAndModes.w)
#define uIsPaletted (uTexFlags.x)
#define uLinearFilter (uTexFlags.y)
#define uAnisoLevel (uTexFlags.z)
#define uHwSample (uTexFlags.w)
#define uTfx (uTfxFlags.x)
#define uTcc (uTfxFlags.y)
#define uFge (uTfxFlags.z)
#define uRttScale (uTfxFlags.w)
#define uAte (uAteFlags.x)
#define uAtst (uAteFlags.y)
#define uAref (uAteFlags.z)
#define uFba (uAteFlags.w)
#define uPabe (uMiscFlags.x)
#define uTexaMode (uMiscFlags.y)
#define uDate (uMiscFlags.z)
#define uDatm (uMiscFlags.w)
#define uShaderBlend (uBlendFlags.x)
#define uAlphaFix (uBlendFlags.y)
#define uFpsmisCt24 (uBlendFlags.z)
#define uPreScaleSrcMode (uBlendFlags.w)

layout(location = 0, index = 0) out vec4 fragColor;
layout(location = 0, index = 1) out vec4 fragAlpha;

int wrapCoord(int c, int size, int mode, int cmin, int cmax)
{
    if (mode == 0)
        return c & (size - 1);
    if (mode == 1)
        return clamp(c, 0, size - 1);
    if (mode == 2)
        return clamp(clamp(c, cmin, cmax), 0, size - 1);
    return ((c & cmin) | cmax) & (size - 1);
}

int wrapCoordScaled(int c, int size, int mode, int cmin, int cmax, int rs)
{
    if (rs <= 1)
        return wrapCoord(c, size, mode, cmin, cmax);
    int scaledSize = max(size * rs, 1);
    if (mode == 0)
    {
        int m = c % scaledSize;
        return (m < 0) ? (m + scaledSize) : m;
    }
    if (mode == 1)
        return clamp(c, 0, scaledSize - 1);
    if (mode == 2)
        return clamp(clamp(c, cmin * rs, (cmax + 1) * rs - 1), 0, scaledSize - 1);
    int baseC = (c >= 0) ? (c / rs) : ((c - rs + 1) / rs);
    int sub = c - baseC * rs;
    int wrappedBase = wrapCoord(baseC, size, 3, cmin, cmax);
    return clamp(wrappedBase * rs + sub, 0, scaledSize - 1);
}

vec4 fetchTexel(ivec2 coord)
{
    if (uIsPaletted != 0)
    {
        ivec2 pCoord = ivec2(clamp(coord.x, 0, uActualTexSize.x - 1), clamp(coord.y, 0, uActualTexSize.y - 1));
        uint idx = texelFetch(uTexIdx, pCoord, 0).r;
        return texelFetch(uClut, ivec2(int(idx), 0), 0);
    }
    ivec2 cCoord = ivec2(clamp(coord.x, 0, max(uActualTexSize.x - 1, 0)), clamp(coord.y, 0, max(uActualTexSize.y - 1, 0)));
    vec4 t = texelFetch(uTexColor, cCoord, 0);
    if (uTexaMode == 1)
    {
        bool rgbZero = (t.r < 0.002 && t.g < 0.002 && t.b < 0.002);
        t.a = (uTexaParams.z > 0.5 && rgbZero) ? 0.0 : uTexaParams.x;
    }
    else if (uTexaMode == 2)
    {
        bool rgbZero = (t.r < 0.002 && t.g < 0.002 && t.b < 0.002);
        if (t.a >= 0.49)
            t.a = uTexaParams.y;
        else
            t.a = (uTexaParams.z > 0.5 && rgbZero) ? 0.0 : uTexaParams.x;
    }
    return t;
}

vec4 catmullRomWeights(float f)
{
    float f2 = f * f;
    float f3 = f2 * f;
    return vec4(
        -0.5 * f + f2 - 0.5 * f3,
         1.0 - 2.5 * f2 + 1.5 * f3,
         0.5 * f + 2.0 * f2 - 1.5 * f3,
        -0.5 * f2 + 0.5 * f3);
}

vec4 sampleBicubic(vec2 tc, int rs)
{
    vec2 s = tc - 0.5;
    ivec2 p0 = ivec2(floor(s));
    vec2 f = s - vec2(p0);
    vec4 wx = catmullRomWeights(f.x);
    vec4 wy = catmullRomWeights(f.y);

    int ux[4];
    int vy[4];
    for (int i = 0; i < 4; ++i)
    {
        ux[i] = wrapCoordScaled(p0.x + (i - 1), uTexSize.x, uWrapMode.x, uClampBounds.x, uClampBounds.y, rs);
        vy[i] = wrapCoordScaled(p0.y + (i - 1), uTexSize.y, uWrapMode.y, uClampBounds.z, uClampBounds.w, rs);
    }

    vec4 acc = vec4(0.0);
    for (int j = 0; j < 4; ++j)
    {
        vec4 row = fetchTexel(ivec2(ux[0], vy[j])) * wx.x
                 + fetchTexel(ivec2(ux[1], vy[j])) * wx.y
                 + fetchTexel(ivec2(ux[2], vy[j])) * wx.z
                 + fetchTexel(ivec2(ux[3], vy[j])) * wx.w;
        acc += row * wy[j];
    }
    return clamp(acc, 0.0, 1.0);
}

vec4 sampleGsTexture()
{
    if (uHwSample != 0)
    {
        vec2 uv;
        if (uFst != 0)
        {
            uv = vSTQ.xy / max(vec2(uTexSize), vec2(1.0));
        }
        else
        {
            float q = (abs(vSTQ.z) > 1.0e-8) ? vSTQ.z : 1.0;
            uv = vSTQ.xy / q;
        }
        return texture(uTexColor, uv);
    }

    vec2 tc;
    if (uFst != 0)
    {
        tc = vSTQ.xy;
    }
    else
    {
        float q = (abs(vSTQ.z) > 1.0e-8) ? vSTQ.z : 1.0;
        tc = (vSTQ.xy / q) * vec2(uTexSize);
    }

    int rs = (uIsPaletted == 0) ? max(uRttScale, 1) : 1;
    if (rs > 1)
        tc *= float(rs);

    if (uLinearFilter == 0)
    {
        int iu = wrapCoordScaled(int(floor(tc.x)), uTexSize.x, uWrapMode.x, uClampBounds.x, uClampBounds.y, rs);
        int iv = wrapCoordScaled(int(floor(tc.y)), uTexSize.y, uWrapMode.y, uClampBounds.z, uClampBounds.w, rs);
        return fetchTexel(ivec2(iu, iv));
    }

    return sampleBicubic(tc, rs);
}

bool evalAlphaTest(int aInt)
{
    if (uAtst == 0) return false;
    if (uAtst == 1) return true;
    if (uAtst == 2) return aInt < uAref;
    if (uAtst == 3) return aInt <= uAref;
    if (uAtst == 4) return aInt == uAref;
    if (uAtst == 5) return aInt >= uAref;
    if (uAtst == 6) return aInt > uAref;
    if (uAtst == 7) return aInt != uAref;
    return true;
}

void main()
{
    if (uDate != 0)
    {
        float da = texelFetch(uDateCopy, ivec2(gl_FragCoord.xy), 0).a;
        int dBit = (da >= 0.499) ? 1 : 0;
        if (dBit != uDatm)
            discard;
    }

    vec4 col = vColor;
    if (uTme != 0)
    {
        vec4 tex = sampleGsTexture();
        if (uTfx == 0)
        {
            col.rgb = clamp(tex.rgb * vColor.rgb * (255.0 / 128.0), 0.0, 1.0);
            col.a = (uTcc != 0) ? clamp(tex.a * vColor.a * (255.0 / 128.0), 0.0, 1.0) : vColor.a;
        }
        else if (uTfx == 1)
        {
            col.rgb = tex.rgb;
            col.a = (uTcc != 0) ? tex.a : vColor.a;
        }
        else if (uTfx == 2)
        {
            col.rgb = clamp(tex.rgb * vColor.rgb * (255.0 / 128.0) + vColor.a, 0.0, 1.0);
            col.a = (uTcc != 0) ? clamp(tex.a + vColor.a, 0.0, 1.0) : vColor.a;
        }
        else
        {
            col.rgb = clamp(tex.rgb * vColor.rgb * (255.0 / 128.0) + vColor.a, 0.0, 1.0);
            col.a = (uTcc != 0) ? tex.a : vColor.a;
        }
    }

    // Per-pixel automotive clear-coat Fresnel, Arctic horizon reflection & live sun specular.
    float nLen = length(vWorldNormal);
    float vLen = length(vWorldCamPos - vWorldPos);
    if (nLen > 1.0e-4 && vLen > 1.0e-4)
    {
        vec3 N = vWorldNormal / nLen;
        vec3 V = (vWorldCamPos - vWorldPos) / vLen;
        if (dot(N, V) < 0.0)
            N = -N;

        float NdotV = clamp(dot(N, V), 0.0, 1.0);
        vec3 R = reflect(-V, N);
        float fresnel = 0.08 + 0.92 * pow(1.0 - NdotV, 4.0);
        float envLum = dot(col.rgb, vec3(0.299, 0.587, 0.114));
        float matMask = smoothstep(0.02, 0.20, envLum + max(vColor.r, max(vColor.g, vColor.b)) * 0.25);

        float horizonT = smoothstep(-0.07, 0.05, R.y);
        vec3 groundBounce = mix(uAmbientRgb * 0.95, vec3(0.76, 0.83, 0.92), 0.35);
        vec3 skyZenith = mix(uAmbientRgb * 1.45 + vec3(0.10, 0.16, 0.24), vec3(0.58, 0.80, 1.0), 0.42);
        vec3 horizonGlow = exp(-abs(R.y) * 14.0) * mix(vec3(0.92, 0.96, 1.0), uAmbientRgb * 2.0 + vec3(0.35), 0.35) * 0.45;
        vec3 skyRefl = (mix(groundBounce, skyZenith, horizonT) + horizonGlow) * clamp(envLum * 1.65 + 0.25, 0.20, 1.25);

        vec3 L = normalize(-uSunDir);
        vec3 H = normalize(L + V);
        float NdotH = max(dot(N, H), 0.0);
        float NdotL = max(dot(N, L), 0.0);
        float specTight = pow(NdotH, 140.0) * 1.25;
        float specBroad = pow(NdotH, 24.0) * 0.28;
        vec3 sunTint = mix(vec3(1.0, 0.97, 0.92), uAmbientRgb * 1.6 + vec3(0.40), 0.20);
        vec3 sunSpec = sunTint * (specTight + specBroad) * smoothstep(0.0, 0.18, NdotL) * matMask;

        vec3 envPolished = pow(clamp(col.rgb, 0.0, 1.0), vec3(0.92)) * 1.12;
        vec3 reflRgb = mix(envPolished, mix(envPolished, skyRefl, 0.40), fresnel) + sunSpec * (0.45 + 0.55 * fresnel);
        col.rgb = clamp(reflRgb, 0.0, 1.0);
        col.a = clamp(col.a * (0.76 + 0.62 * fresnel), 0.0, 1.0);
    }

    if (uFge != 0)
    {
        col.rgb = mix(uFogColor, col.rgb, vFog);
    }

    int aInt = int(floor(col.a * 255.0 + 0.5));
    if (uAteDiscardMode != 0)
    {
        bool pass = evalAlphaTest(aInt);
        if (uAteDiscardMode == 1 && !pass) discard;
        if (uAteDiscardMode == 2 && pass) discard;
    }

    float rawA = col.a;
    if (uShaderBlend != 0)
    {
        if (uPabe == 0 || aInt >= 128)
        {
            vec4 dst = texelFetch(uDateCopy, ivec2(gl_FragCoord.xy), 0);
            vec3 Cs = floor(col.rgb * 255.0 + 0.5);
            vec3 Cd = floor(dst.rgb * 255.0 + 0.5);
            int daInt = (uFpsmisCt24 != 0) ? 128 : int(floor(dst.a * 255.0 + 0.5));
            int cAlpha = (uAlphaParams.z == 0) ? aInt : ((uAlphaParams.z == 1) ? daInt : uAlphaFix);
            vec3 Av = (uAlphaParams.x == 0) ? Cs : ((uAlphaParams.x == 1) ? Cd : vec3(0.0));
            vec3 Bv = (uAlphaParams.y == 0) ? Cs : ((uAlphaParams.y == 1) ? Cd : vec3(0.0));
            vec3 Dv = (uAlphaParams.w == 0) ? Cs : ((uAlphaParams.w == 1) ? Cd : vec3(0.0));
            vec3 res = clamp(floor(((Av - Bv) * float(cAlpha)) / 128.0) + Dv, 0.0, 255.0);
            col.rgb = res / 255.0;
        }
    }
    else if (uPreScaleSrcMode == 1)
    {
        col.rgb = clamp(col.rgb * (float(aInt) / 128.0), 0.0, 1.0);
    }
    else if (uPreScaleSrcMode == 2)
    {
        col.rgb = clamp(col.rgb * (float(uAlphaFix) / 128.0), 0.0, 1.0);
    }
    if (uFba != 0)
    {
        int fbaInt = aInt | 128;
        col.a = float(fbaInt) / 255.0;
    }

    fragColor = col;
    float blendA = (uPabe != 0 && aInt < 128) ? 1.0 : clamp(rawA * (255.0 / 128.0), 0.0, 1.0);
    fragAlpha = vec4(0.0, 0.0, 0.0, blendA);
}
)GLSL";

    constexpr const char *kPresentVertexShader = R"GLSL(
#version 330 core
out vec2 vUv;
void main()
{
    vec2 pos = vec2((gl_VertexID == 1) ? 3.0 : -1.0, (gl_VertexID == 2) ? 3.0 : -1.0);
    vUv = pos * 0.5 + 0.5;
    gl_Position = vec4(pos, 0.0, 1.0);
}
)GLSL";

    constexpr const char *kPresentFragmentShader = R"GLSL(
#version 330 core
in vec2 vUv;
uniform sampler2D uCrt1;
uniform sampler2D uCrt2;
uniform vec2 uScale1;
uniform vec2 uOffset1;
uniform vec2 uScale2;
uniform vec2 uOffset2;
uniform int uDualCrt;
uniform int uSlbg;
uniform int uMmod;
uniform float uAlp;
uniform vec3 uBgColor;
uniform int uFieldMode;
uniform int uOddField;
uniform float uDispHeight;
out vec4 outColor;

vec4 sampleCrt(sampler2D tex, vec2 scale, vec2 offset, vec2 uv)
{
    vec2 p = vec2(uv.x, 1.0 - uv.y);
    if (uFieldMode != 0)
    {
        float line = floor(p.y * uDispHeight);
        float fieldLine = floor(line * 0.5) * 2.0 + float(uOddField);
        p.y = (min(fieldLine, uDispHeight - 1.0) + 0.5) / uDispHeight;
    }
    return texture(tex, p * scale + offset);
}

void main()
{
    if (uDualCrt == 0)
    {
        vec4 c = sampleCrt(uCrt1, uScale1, uOffset1, vUv);
        outColor = vec4(c.rgb, 1.0);
        return;
    }
    vec3 bg = (uSlbg != 0) ? uBgColor : sampleCrt(uCrt2, uScale2, uOffset2, vUv).rgb;
    vec4 fg = sampleCrt(uCrt1, uScale1, uOffset1, vUv);
    float factor = (uMmod != 0) ? uAlp : clamp(fg.a * (255.0 / 128.0), 0.0, 1.0);
    outColor = vec4(mix(bg, fg.rgb, factor), 1.0);
}
)GLSL";

    struct FboKey
    {
        uint32_t fbp = 0u;
        uint32_t fbw = 1u;
        uint8_t psm = 0u;
        bool operator==(const FboKey &o) const noexcept
        {
            return fbp == o.fbp && fbw == o.fbw && psm == o.psm;
        }
    };
    struct FboKeyHash
    {
        size_t operator()(const FboKey &k) const noexcept
        {
            return (static_cast<size_t>(k.fbp) * 1315423911u) ^
                   (static_cast<size_t>(k.fbw) << 16u) ^
                   static_cast<size_t>(k.psm);
        }
    };

    struct DepthKey
    {
        uint32_t zbp = 0u;
        uint32_t width = 0u;
        uint32_t height = 0u;
        bool operator==(const DepthKey &o) const noexcept
        {
            return zbp == o.zbp && width == o.width && height == o.height;
        }
    };
    struct DepthKeyHash
    {
        size_t operator()(const DepthKey &k) const noexcept
        {
            return (static_cast<size_t>(k.zbp) * 2654435761u) ^
                   (static_cast<size_t>(k.width) << 12u) ^
                   static_cast<size_t>(k.height);
        }
    };

    struct FboEntry
    {
        GLuint colorTex = 0u;
        uint32_t width = 0u;
        uint32_t height = 0u;
        uint32_t scaledWidth = 0u;
        uint32_t scaledHeight = 0u;
        uint64_t lastGpuWriteGen = 0ull;
        uint64_t lastVramWriteGen = 0ull;
        bool needsVramResync = false;
        // Deferred VRAM->GL mirror (menu/intro FMV fix): video frames arrive as
        // ~2000 tiny image transfers per frame; mirroring each one into the GL
        // target immediately costs >1.8s of render-thread time per window (per
        // transfer GL upload + driver queue stalls at every FBO bind). Instead,
        // accumulate the touched rect per target and upload it once at the next
        // bind / texture-sample / present, so every pixel crosses the GL bus
        // exactly once.
        bool pendingMirror = false;
        uint8_t pmPsm = GS_PSM_CT32;
        uint32_t pmX0 = 0u, pmY0 = 0u, pmX1 = 0u, pmY1 = 0u;
        uint32_t spanStartPage = 0u;
        uint32_t spanPages = 0u;
    };

    struct GlFboPairKey
    {
        uint32_t fbp = 0u;
        uint32_t fbw = 1u;
        uint8_t fpsm = 0u;
        uint32_t zbp = 0u;
        uint32_t height = 0u;
        bool operator==(const GlFboPairKey &o) const noexcept
        {
            return fbp == o.fbp && fbw == o.fbw && fpsm == o.fpsm && zbp == o.zbp && height == o.height;
        }
    };
    struct GlFboPairHash
    {
        size_t operator()(const GlFboPairKey &k) const noexcept
        {
            size_t h = k.fbp;
            h = h * 1315423911u + k.fbw;
            h = h * 1315423911u + k.fpsm;
            h = h * 1315423911u + k.zbp;
            h = h * 1315423911u + k.height;
            return h;
        }
    };

    struct TexCacheKey
    {
        uint32_t tbp0 = 0u;
        uint8_t tbw = 1u;
        uint8_t psm = 0u;
        uint16_t texW = 1u;
        uint16_t texH = 1u;
        bool operator==(const TexCacheKey &o) const noexcept
        {
            return tbp0 == o.tbp0 && tbw == o.tbw && psm == o.psm && texW == o.texW && texH == o.texH;
        }
    };
    struct TexCacheHash
    {
        size_t operator()(const TexCacheKey &k) const noexcept
        {
            size_t h = k.tbp0;
            h = h * 1315423911u + k.tbw;
            h = h * 1315423911u + k.psm;
            h = h * 1315423911u + (static_cast<size_t>(k.texW) << 12u) + k.texH;
            return h;
        }
    };

    struct TexCacheEntry
    {
        GLuint glTex = 0u;
        uint32_t width = 0u;
        uint32_t height = 0u;
        uint64_t uploadedGen = 0ull;
        bool isPaletted = false;
        uint32_t pageStart = 0u;
        std::vector<uint64_t> pageHashes;
    };

    struct ClutKey
    {
        uint64_t contentHash = 0ull;
        uint8_t cpsm = 0u;
        uint8_t csm = 0u;
        uint8_t csa = 0u;
        uint8_t fourBit = 0u;
        uint8_t ta0 = 0u;
        uint8_t ta1 = 0u;
        uint8_t aem = 0u;
        bool operator==(const ClutKey &o) const noexcept
        {
            return contentHash == o.contentHash && cpsm == o.cpsm && csm == o.csm &&
                   csa == o.csa && fourBit == o.fourBit && ta0 == o.ta0 &&
                   ta1 == o.ta1 && aem == o.aem;
        }
    };
    struct ClutKeyHash
    {
        size_t operator()(const ClutKey &k) const noexcept
        {
            size_t h = static_cast<size_t>(k.contentHash);
            h = h * 1315423911u + (static_cast<size_t>(k.cpsm) | (static_cast<size_t>(k.csa) << 8u) | (static_cast<size_t>(k.fourBit) << 16u));
            h = h * 1315423911u + (static_cast<size_t>(k.ta0) | (static_cast<size_t>(k.ta1) << 8u) | (static_cast<size_t>(k.aem) << 16u));
            return h;
        }
    };

    struct ClutCacheEntry
    {
        ClutKey key{};
        GLuint glTex = 0u;
        uint32_t lruPrev = kLruNull;
        uint32_t lruNext = kLruNull;
    };

    struct HostRgbaTexKey
    {
        uint64_t vramHash = 0ull;
        uint64_t clutHash = 0ull;
        uint16_t texW = 1u;
        uint16_t texH = 1u;
        uint8_t tbw = 1u;
        uint8_t psm = 0u;
        uint8_t blockOff = 0u;
        uint8_t cpsm = 0u;
        uint8_t csm = 0u;
        uint8_t csa = 0u;
        uint8_t ta0 = 0u;
        uint8_t ta1 = 0u;
        uint8_t aem = 0u;
        bool operator==(const HostRgbaTexKey &o) const noexcept
        {
            return vramHash == o.vramHash && clutHash == o.clutHash &&
                   texW == o.texW && texH == o.texH && tbw == o.tbw &&
                   psm == o.psm && blockOff == o.blockOff &&
                   cpsm == o.cpsm && csm == o.csm && csa == o.csa &&
                   ta0 == o.ta0 && ta1 == o.ta1 && aem == o.aem;
        }
    };
    struct HostRgbaTexHash
    {
        size_t operator()(const HostRgbaTexKey &k) const noexcept
        {
            size_t h = static_cast<size_t>(k.vramHash ^ (k.clutHash * 0x9E3779B97F4A7C15ull));
            h = h * 1315423911u + (static_cast<size_t>(k.texW) | (static_cast<size_t>(k.texH) << 16u));
            h = h * 1315423911u + (static_cast<size_t>(k.tbw) | (static_cast<size_t>(k.psm) << 8u) | (static_cast<size_t>(k.blockOff) << 16u));
            h = h * 1315423911u + (static_cast<size_t>(k.cpsm) | (static_cast<size_t>(k.csm) << 8u) | (static_cast<size_t>(k.csa) << 16u));
            h = h * 1315423911u + (static_cast<size_t>(k.ta0) | (static_cast<size_t>(k.ta1) << 8u) | (static_cast<size_t>(k.aem) << 16u));
            return h;
        }
    };
    struct HostRgbaTexEntry
    {
        HostRgbaTexKey key{};
        GLuint glTex = 0u;
        uint32_t allocW = 0u;
        uint32_t allocH = 0u;
        uint8_t allocLevels = 0u;
        uint8_t lastWrapS = 0xFFu;
        uint8_t lastWrapT = 0xFFu;
        uint8_t lastHasMipmaps = 0xFFu;
        uint8_t lastLinear = 0xFFu;
        uint32_t lruPrev = kLruNull;
        uint32_t lruNext = kLruNull;
    };

    struct AsyncPboKey
    {
        uint32_t sbp = 0u;
        uint32_t sbw = 1u;
        uint8_t spsm = 0u;
        uint16_t rrw = 0u;
        uint16_t rrh = 0u;
        bool operator==(const AsyncPboKey &o) const noexcept
        {
            return sbp == o.sbp && sbw == o.sbw && spsm == o.spsm && rrw == o.rrw && rrh == o.rrh;
        }
    };
    struct AsyncPboKeyHash
    {
        size_t operator()(const AsyncPboKey &k) const noexcept
        {
            size_t h = k.sbp;
            h = h * 1315423911u + k.sbw;
            h = h * 1315423911u + k.spsm;
            h = h * 1315423911u + (static_cast<size_t>(k.rrw) | (static_cast<size_t>(k.rrh) << 16u));
            return h;
        }
    };
    struct AsyncPboReadbackSlot
    {
        GLuint pbo[2] = {0u, 0u};
        GLsync fence[2] = {nullptr, nullptr};
        size_t pboBytes = 0u;
        uint32_t copyW[2] = {0u, 0u};
        uint32_t copyH[2] = {0u, 0u};
        uint32_t writeIdx = 0u;
        std::vector<uint8_t> lastCompletedBytes;
    };

    struct RtStateCache
    {
        bool initialized = false;
        GLuint boundProgram = 0u;
        GLuint boundVao = 0u;
        GLuint boundFbo = 0u;
        uint32_t fbW = 0u;
        uint32_t fbH = 0u;
        uint32_t fbp = UINT32_MAX;
        uint32_t fbw = 0u;
        uint8_t fpsm = 0xFFu;
        uint32_t zbp = UINT32_MAX;
        FboEntry *colorTarget = nullptr;

        GLuint tex0 = UINT32_MAX;
        GLuint tex1 = UINT32_MAX;
        GLuint tex2 = UINT32_MAX;
        int sx0 = -1, sy0 = -1, sx1 = -1, sy1 = -1;
        uint8_t ztst = 0xFFu;
        uint8_t colorMaskBits = 0xFFu;
        uint8_t depthMaskVal = 0xFFu;
        uint8_t abe = 0xFFu;
        uint8_t pabe = 0xFFu;
        uint64_t alpha = UINT64_MAX;
        int lastAteMode[3]{-1, -1, -1}; // [0]=gsProgram, [1]=gsVu1Program, [2]=gsVu1ReflProgram

        int8_t cullFaceEnabled = -1;
        int8_t scissorTestEnabled = -1;
        int8_t depthTestEnabled = -1;
        int8_t primRestartEnabled = -1;
        int8_t blendEnabled = -1;
        GLenum blendEqRgb = 0u;
        GLenum blendEqAlpha = 0u;
        GLenum blendSrcRgb = 0u;
        GLenum blendDstRgb = 0u;
        GLenum blendSrcAlpha = 0u;
        GLenum blendDstAlpha = 0u;
        bool blendColorValid = false;
        float blendColorFix = -1.0f;
        bool reflLightingValid = false;
        float lastReflSunDir[3]{0.0f, 0.0f, 0.0f};
        float lastReflAmbientRgb[3]{0.0f, 0.0f, 0.0f};

        bool gsUboValid = false;
        GsStateUbo lastGsUbo{};
        uint64_t lastVu1UboOffset = UINT64_MAX;

        bool lastTexValid = false;
        uint32_t lastTexTbp0 = 0u;
        uint32_t lastTexCbp = 0u;
        uint16_t lastTexW = 0u;
        uint16_t lastTexH = 0u;
        uint8_t lastTexTbw = 0u;
        uint8_t lastTexTpsm = 0u;
        uint8_t lastTexCpsm = 0u;
        uint8_t lastTexCsm = 0u;
        uint8_t lastTexCsa = 0u;
        uint64_t lastTexClamp = 0ull;
        uint8_t lastTexTa0 = 0u;
        uint8_t lastTexTa1 = 0u;
        uint8_t lastTexAem = 0u;
        uint8_t lastTexFst = 0u;
        uint8_t lastTexLinearFilter = 0u;
        uint64_t lastTexVramEpoch = 0ull;
        uint64_t lastTexClutEpoch = 0ull;
        uint64_t lastTexHostEvictGen = 0ull;
        uint64_t lastTexFboGpuWrittenGen = 0ull;
        GLuint lastBoundTex = 0u;
        GLuint lastBoundClut = 0u;
        bool lastHwSample = false;
        bool lastIsPaletted = false;
        uint32_t lastActualW = 0u;
        uint32_t lastActualH = 0u;
        bool lastIsRtt = false;

        void invalidateTarget()
        {
            initialized = false;
            lastTexValid = false;
            boundProgram = 0u;
            boundVao = 0u;
            boundFbo = 0u;
            fbp = UINT32_MAX;
            colorTarget = nullptr;
            tex0 = tex1 = tex2 = UINT32_MAX;
            sx0 = sy0 = sx1 = sy1 = -1;
            ztst = colorMaskBits = depthMaskVal = abe = pabe = 0xFFu;
            alpha = UINT64_MAX;
            lastAteMode[0] = -1;
            lastAteMode[1] = -1;
            lastAteMode[2] = -1;
            cullFaceEnabled = -1;
            scissorTestEnabled = -1;
            depthTestEnabled = -1;
            primRestartEnabled = -1;
            blendEnabled = -1;
            blendEqRgb = blendEqAlpha = 0u;
            blendSrcRgb = blendDstRgb = blendSrcAlpha = blendDstAlpha = 0u;
            blendColorValid = false;
            blendColorFix = -1.0f;
            reflLightingValid = false;
            gsUboValid = false;
            lastVu1UboOffset = UINT64_MAX;
        }
    };
} // namespace

enum class OpenDrawMode : uint8_t
{
    None = 0,
    VtxRing = 1,
    GpuVbo = 2,
    GpuStrip = 3,
    GpuVu1Strip = 4,
};

struct GSGlBackend::Impl
{
    uint8_t *vram = nullptr;
    uint32_t vramSize = 0u;

    // Pre-allocated fixed rings (producer writes, render thread consumes)
    std::vector<GlCmd> cmdRing;
    std::vector<GlVertex> vtxRing;
    std::vector<GlDrawKey> stateRing;
    std::vector<uint8_t> uploadRing;
    std::vector<uint8_t> rawGifByteRing;
    std::vector<RawGifDesc> rawGifDescRing;

    alignas(64) std::atomic<uint64_t> cmdWrite{0ull};
    alignas(64) std::atomic<uint64_t> cmdRead{0ull};
    alignas(64) std::atomic<uint64_t> vtxWrite{0ull};
    alignas(64) std::atomic<uint64_t> vtxRead{0ull};
    alignas(64) std::atomic<uint64_t> stateWrite{0ull};
    alignas(64) std::atomic<uint64_t> stateRead{0ull};
    alignas(64) std::atomic<uint64_t> uploadWrite{0ull};
    alignas(64) std::atomic<uint64_t> uploadRead{0ull};
    alignas(64) std::atomic<uint64_t> rawGifDescWrite{0ull};
    alignas(64) std::atomic<uint64_t> rawGifDescRead{0ull};
    alignas(64) std::atomic<uint64_t> rawGifByteWrite{0ull};
    alignas(64) std::atomic<uint64_t> rawGifByteRead{0ull};
    alignas(64) uint64_t cachedRawGifDescRead{0ull};
    uint64_t cachedRawGifByteRead{0ull};

    using RawGifCallback = void (*)(void *ctx, uint8_t kind, const uint8_t *data, uint32_t sizeBytes, uint32_t u0, uint32_t u1);
    RawGifCallback rawGifCallback = nullptr;
    void *rawGifCallbackCtx = nullptr;
    msae_gs::DirectTriStripFrontendFn directTriStripFrontend;
    msae_gs::GpuVu1ChunkFrontendFn gpuVu1ChunkFrontend;
    const GS *registeredGs = nullptr;
    std::atomic<bool> directVboAsyncTestMode{false};
    std::atomic<uint64_t> directVboSubmissions{0ull};
    std::atomic<uint64_t> directVboAsyncEnqueues{0ull};
    std::atomic<uint64_t> directVboSyncSubmits{0ull};
    std::atomic<uint64_t> directVboVertices{0ull};
    std::atomic<uint64_t> directVboTriangles{0ull};
    std::atomic<uint64_t> directVboFallbacks{0ull};
    std::atomic<uint64_t> gpuVu1Submissions{0ull};
    std::atomic<uint64_t> gpuVu1Vertices{0ull};
    bool inRenderThreadRawGifDrain = false;
    std::atomic<uint64_t> asyncRingWaitNs{0ull};
    std::atomic<uint64_t> asyncDrainWaitNs{0ull};
    std::atomic<uint64_t> asyncDrainCalls{0ull};
    std::atomic<uint64_t> asyncScanNs{0ull};
    std::atomic<uint64_t> asyncEnqNs{0ull};
    std::atomic<uint64_t> asyncSyncFallbackNs{0ull};
    std::array<std::atomic<uint64_t>, 12> asyncDrainBySite{};

    std::atomic<bool> shuttingDown{false};
    std::atomic<bool> glInitialized{false};
    std::mutex consumerFallbackMutex;

    // Producer-only coalescing state (GameThread or RenderThread during raw-GIF drain)
    bool openDrawValid = false;
    OpenDrawMode openDrawMode = OpenDrawMode::None;
    GlDrawKey openDrawState{};
    uint64_t openDrawVtxStart = 0ull;
    uint32_t openDrawVtxCount = 0u;
    uint64_t openDrawFirstIndex = 0ull;
    uint32_t openDrawIndexCount = 0u;
    uint64_t openVu1UboOffset = 0ull;
    uint32_t openVu1BatchCount = 0u;
    uint64_t activeVu1UboOffset = UINT64_MAX;
    uint32_t activeVu1UboUsed = 0u;
    std::atomic<uint64_t> pendingVtxRingDraws{0ull};
    uint32_t packetDepth = 0u;
    std::array<uint32_t, 2> producerClutCbp{UINT32_MAX, UINT32_MAX};
    bool producerClutDirty = false;
    GSTex0Reg producerPendingClutTex0{};
    GSTexClutReg producerPendingTexclut{};
    uint64_t producerClutVramEpoch = 1ull;
    uint64_t producerLastEmittedClutEpoch = 0ull;
    uint32_t producerLastEmittedCbp = UINT32_MAX;
    uint8_t producerLastEmittedCpsm = 0xFFu;
    uint8_t producerLastEmittedCsm = 0xFFu;
    uint8_t producerLastEmittedCsa = 0xFFu;
    uint8_t producerLastEmittedFourBit = 0xFFu;
    uint32_t producerLastEmittedTexclut = UINT32_MAX;
    bool producerActiveUploadNearClut = false;
    GSTransferSnapshot producerTransferSnapshot{};

    struct LocalToHostKey
    {
        uint32_t sbp = 0u;
        uint32_t sbw = 1u;
        uint8_t spsm = 0u;
        uint16_t ssax = 0u;
        uint16_t ssay = 0u;
        uint16_t rrw = 0u;
        uint16_t rrh = 0u;
        bool operator==(const LocalToHostKey &o) const noexcept
        {
            return sbp == o.sbp && sbw == o.sbw && spsm == o.spsm &&
                   ssax == o.ssax && ssay == o.ssay && rrw == o.rrw && rrh == o.rrh;
        }
    };
    LocalToHostKey producerLastLocalToHostKey{};

    // Diagnostic counters (MSAE_PERF_DETAIL=1): primitive drop reasons, present source
    // selection, and per-window GL upload call counts.
    std::atomic<uint64_t> dgSubmitBatches{0ull};
    std::atomic<uint64_t> dgCullZtst{0ull};
    std::atomic<uint64_t> dgCullFbmsk{0ull};
    std::atomic<uint64_t> dgCullScissor{0ull};
    std::atomic<uint64_t> dgCullDegen{0ull};
    std::atomic<uint64_t> dgKeptPrims{0ull};
    uint64_t dgSkipAte = 0ull;
    uint64_t dgSkipScissor = 0ull;
    uint64_t dgDrawCalls = 0ull;
    uint64_t dgTwoPass = 0ull;
    uint64_t dgTexUploadCalls = 0ull;
    uint64_t dgClutUploadCalls = 0ull;
    uint64_t dgPresFbo = 0ull;
    uint64_t dgPresMain = 0ull;
    uint64_t dgPresPref = 0ull;
    uint64_t dgPresVram = 0ull;
    uint64_t dgPresNone = 0ull;
    uint64_t dgMirrorCalls = 0ull;
    uint64_t dgMirrorPixels = 0ull;

    // RenderThread perf breakdown (when MSAE_PERF_DETAIL=1)
    uint64_t rtDraws = 0ull;
    uint64_t rtVerts = 0ull;
    uint64_t rtCluts = 0ull;
    uint64_t rtClutLookups = 0ull;
    uint64_t rtUploads = 0ull;
    uint64_t rtTexMisses = 0ull;
    uint64_t rtDrawNs = 0ull;
    uint64_t rtTexUpNs = 0ull;
    uint64_t rtClutNs = 0ull;
    uint64_t rtUpImgNs = 0ull;
    uint64_t rtTransferNs = 0ull;
    uint64_t rtBlitNs = 0ull;
    uint64_t rtRawGifNs = 0ull;
    uint64_t rtRawGifPkts = 0ull;
    // MSAE_BLEND_AUDIT=1 -- why draws take the DATE / shader-blend slow path,
    // and what it costs (the menu/intro video was spending ~850ms/2s here).
    uint64_t rtDateCopyDraws = 0ull;
    uint64_t rtShaderBlendDraws = 0ull;
    uint64_t rtDateCopyNs = 0ull;
    uint64_t rtTexBindNs = 0ull;
    uint64_t rtTexBinds = 0ull;
    uint64_t rtFboBindNs = 0ull;
    uint64_t rtFboBinds = 0ull;
    uint64_t rtBlendHistogram[32] = {}; // index: date | ate-afail<<1 | a<<3 | b<<5 | c<<7 | d<<9
    std::chrono::steady_clock::time_point rtPerfWinStart = std::chrono::steady_clock::now();

    // Render-thread shadow state.
    //
    // A single monotonic write epoch is bumped by every VRAM page write *and* every
    // GPU render-target write, so per-page generations and per-framebuffer generations
    // live in the same counter space and can be compared directly ("which copy of this
    // region is newer?"). Using two independent counters made display-source selection
    // depend on the relative event rates (draws vs uploads) and froze presentation on
    // stale VRAM content.
    std::array<uint64_t, kPageCount> pageGen{};
    uint64_t writeEpoch = 1ull;

    // Lazily maintained per-page content hashes. A page hash is valid only for the page
    // generation it was computed at, which lets texture upload deduplication verify
    // "did this region actually change?" without re-decoding the texture.
    std::array<uint64_t, kPageCount> pageHash{};
    std::array<uint64_t, kPageCount> pageHashGen{};

    struct UploadContentCacheEntry
    {
        uint32_t dbp = 0u;
        uint32_t dbw = 0u;
        uint16_t dsax = 0u;
        uint16_t dsay = 0u;
        uint16_t rrw = 0u;
        uint16_t rrh = 0u;
        uint32_t usedBytes = 0u;
        uint8_t dpsm = 0u;
        bool valid = false;
        uint64_t payloadHash = 0ull;
        uint64_t maxPageGen = 0ull;
    };
    static constexpr size_t kUploadContentCacheSize = 256u;
    std::array<UploadContentCacheEntry, kUploadContentCacheSize> uploadContentCache{};
    uint32_t fboSpanMinPage = UINT32_MAX;
    uint32_t fboSpanMaxPage = 0u;

    std::array<uint16_t, 512> clut{};

    struct LocalToHostCacheEntry
    {
        LocalToHostKey key{};
        std::vector<uint8_t> data;
        uint64_t seq = 0ull;
    };

    GSTransferCommand activeTransfer{};
    GSTransferSnapshot activeTransferState{};
    std::vector<uint8_t> localToHostBuffer;
    std::vector<LocalToHostCacheEntry> l2hCache;
    uint64_t l2hCacheSeq = 0ull;
    size_t localToHostReadPos = 0u;
    std::mutex localToHostMutex;

    // OpenGL resources (Render Thread ONLY)
    GLuint gsProgram = 0u;
    GLuint gsVu1Program = 0u;
    GLuint gsVu1ReflProgram = 0u;
    GLuint presentProgram = 0u;
    GLuint shadowDepthProgram = 0u;
    GLuint shadowReceiveProgram = 0u;
    GLint locShadowLightVp = -1;
    GLint locShadowRecvSceneDepth = -1;
    GLint locShadowRecvMap = -1;
    GLint locShadowRecvInvVp = -1;
    GLint locShadowRecvLightVp = -1;
    GLint locShadowRecvFbSize = -1;
    GLint locShadowRecvOfxy = -1;
    GLint locShadowRecvZMax = -1;
    GLint locShadowRecvIsXyzf2 = -1;
    GLint locShadowRecvSunDir = -1;
    GLint locShadowRecvAmbientRgb = -1;
    GLint locShadowRecvStrength = -1;
    GLint locShadowRecvTexelSize = -1;
    GLuint shadowMapFbo = 0u;
    GLuint shadowMapTex = 0u;
    GLuint shadowReceiveFbo = 0u;
    GLuint shadowVao = 0u;
    GLuint shadowVbo = 0u;
    GLuint shadowEbo = 0u;
    uint32_t shadowMapRes = 2048u;
    bool shadowWorldCastersEnabled = false;

    struct ShadowFrameState
    {
        bool valid = false;
        bool hasVehicleCaster = false;
        bool shadowApplied = false;
        uint32_t fbp = 0u;
        uint32_t fbw = 0u;
        uint8_t psm = 0u;
        uint32_t zbp = 0u;
        float ofx = 0.0f;
        float ofy = 0.0f;
        float invZMax = 1.0f / 16777215.0f;
        bool isXyzf2 = true;
        float vp[16]{};
        uint64_t readyAfterCmd = 0ull;
        std::vector<float> casterVerts;
        std::vector<uint32_t> casterIndices;

        void reset()
        {
            valid = false;
            hasVehicleCaster = false;
            shadowApplied = false;
            readyAfterCmd = 0ull;
            casterVerts.clear();
            casterIndices.clear();
        }
    };
    std::unordered_map<uint32_t, ShadowFrameState> shadowFrames;
    uint64_t currentDrainCmdSeq = 0ull;

    std::mutex shadowLightingMutex;
    float latestShadowSunDir[3] = {0.35f, -0.82f, 0.45f};
    float latestShadowAmbient[3] = {0.18f, 0.22f, 0.30f};
    bool hasLatestShadowLighting = false;
    msae_gs::DynamicShadowParams latestShadowParams{};
    bool hasShadowParams = false;
    std::chrono::steady_clock::time_point lastShadowParamsTime{};

    msae_gs::GlPostProcessPipeline postProcess;
    GLuint vao = 0u;
    GLuint vu1Vao = 0u;
    GLuint vbo = 0u;
    GLuint ebo = 0u;
    GLuint vu1Vbo = 0u;
    GLuint stateUbo = 0u;
    GLuint vu1BatchUbo = 0u;
    GLuint emptyVao = 0u;
    size_t vboCursor = 0u;
    size_t eboCursor = 0u;
    size_t vu1VboCursor = 0u;
    size_t stateUboCursor = 0u;
    size_t vu1BatchUboCursor = 0u;
    size_t stateUboStride = 256u;
    size_t vu1BatchUboStride = 16384u;
    uint8_t *vboPersistentPtr = nullptr;
    uint8_t *eboPersistentPtr = nullptr;
    uint8_t *vu1VboPersistentPtr = nullptr;
    uint8_t *stateUboPersistentPtr = nullptr;
    uint8_t *vu1BatchUboPersistentPtr = nullptr;
    static constexpr size_t kPersistentRingSegments = 4u;
    GLsync vboHalfFence[kPersistentRingSegments]{};
    GLsync eboHalfFence[kPersistentRingSegments]{};
    GLsync vu1VboHalfFence[kPersistentRingSegments]{};
    GLsync stateUboHalfFence[kPersistentRingSegments]{};
    GLsync vu1BatchUboHalfFence[kPersistentRingSegments]{};

    bool uboStateEnabled = true;
    bool multiDrawEnabled = true;
    bool directStripEnabled = true;
    std::vector<GLint> mdaFirst;
    std::vector<GLsizei> mdaCount;
    std::vector<const void *> mdeIndices;
    std::vector<GLint> mdeBaseVertices;

    GLuint fallbackWhiteTex = 0u;
    GLuint fallbackIdxTex = 0u;
    GLuint fallbackClutTex = 0u;
    GLuint dateCopyTex = 0u;
    uint32_t dateCopyW = 0u;
    uint32_t dateCopyH = 0u;
    GLuint displayFallbackTex[2]{0u, 0u};
    uint32_t displayFallbackW[2]{0u, 0u};
    uint32_t displayFallbackH[2]{0u, 0u};
    GLuint mirrorUploadTex = 0u;
    uint32_t mirrorUploadW = 0u;
    uint32_t mirrorUploadH = 0u;
    GLuint mirrorReadFbo = 0u;
    GLuint mirrorDrawFbo = 0u;
    GLuint mirrorReadFboTex = 0u;
    GLuint mirrorDrawFboTex = 0u;
    GLuint l2hReadbackTex = 0u;
    GLuint l2hDepthReadFbo = 0u;
    uint32_t l2hReadbackW = 0u;
    uint32_t l2hReadbackH = 0u;
    std::vector<uint32_t> l2hPixelScratch;
    std::vector<float> l2hDepthScratch;
    uint32_t resScale = 1u;

    // Cached shader uniform locations (standalone uniforms only; draw state lives in GsStateBlock UBO)
    GLint locTexIdx = -1;
    GLint locClut = -1;
    GLint locTexColor = -1;
    GLint locDateCopy = -1;
    GLint locAteDiscardMode = -1;
    GLint locVu1TexIdx = -1;
    GLint locVu1Clut = -1;
    GLint locVu1TexColor = -1;
    GLint locVu1DateCopy = -1;
    GLint locVu1AteDiscardMode = -1;
    GLint locVu1ReflTexIdx = -1;
    GLint locVu1ReflClut = -1;
    GLint locVu1ReflTexColor = -1;
    GLint locVu1ReflDateCopy = -1;
    GLint locVu1ReflAteDiscardMode = -1;
    GLint locVu1ReflSunDir = -1;
    GLint locVu1ReflAmbientRgb = -1;
    int anisoLevel = 1;
    float maxGpuAniso = 1.0f;
    bool hwTexCacheEnabled = false;
    bool asyncReadbackEnabled = false;
    bool texReplaceEnabled = false;
    std::unordered_map<uint64_t, std::string> texReplacementPaths;
    uint32_t texReplaceLoadedCount = 0u;

    void initTextureReplacements(bool enabled)
    {
        texReplacementPaths.clear();
        texReplaceLoadedCount = 0u;

        const char *dirEnv = std::getenv("MSAE_TEX_REPLACE_DIR");
        const bool hasDir = (dirEnv && dirEnv[0] != '\0');
        texReplaceEnabled = enabled && hasDir;
        if (!texReplaceEnabled)
            return;

        std::error_code ec;
        const std::filesystem::path baseDir(dirEnv);
        if (!std::filesystem::exists(baseDir, ec) || !std::filesystem::is_directory(baseDir, ec))
            return;

        auto scanDir = [&](const std::filesystem::path &dir)
        {
            if (!std::filesystem::exists(dir, ec) || !std::filesystem::is_directory(dir, ec))
                return;
            for (const auto &entry : std::filesystem::recursive_directory_iterator(dir, ec))
            {
                if (ec || !entry.is_regular_file(ec))
                    continue;
                std::string ext = entry.path().extension().string();
                for (char &c : ext)
                    c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
                if (ext != ".png")
                    continue;
                uint64_t texHash = 0ull;
                if (gs_tex_replace::parseReplacementTexHash(entry.path().stem().string(), texHash))
                    texReplacementPaths[texHash] = entry.path().string();
            }
        };

        scanDir(baseDir);
        if (!texReplacementPaths.empty())
        {
            std::fprintf(stderr, "[gs_gl] texReplace: indexed %zu replacement texture(s) from %s\n",
                         texReplacementPaths.size(), dirEnv);
        }
    }

    GLint pLocCrt1 = -1;
    GLint pLocCrt2 = -1;
    GLint pLocScale1 = -1;
    GLint pLocOffset1 = -1;
    GLint pLocScale2 = -1;
    GLint pLocOffset2 = -1;
    GLint pLocDualCrt = -1;
    GLint pLocSlbg = -1;
    GLint pLocMmod = -1;
    GLint pLocAlp = -1;
    GLint pLocBgColor = -1;
    GLint pLocFieldMode = -1;
    GLint pLocOddField = -1;
    GLint pLocDispHeight = -1;

    static constexpr uint32_t kHwRgbaL1Size = 4096u;
    static constexpr uint32_t kHwRgbaL1Mask = kHwRgbaL1Size - 1u;
    struct HwRgbaL1Entry
    {
        uint32_t tbp0 = 0u;
        uint32_t cbp = 0u;
        uint16_t texW = 0u;
        uint16_t texH = 0u;
        uint8_t tbw = 0u;
        uint8_t tpsm = 0u;
        uint8_t cpsm = 0u;
        uint8_t csm = 0u;
        uint8_t csa = 0u;
        uint8_t ta0 = 0u;
        uint8_t ta1 = 0u;
        uint8_t aem = 0u;
        uint8_t regionStartBucket = 0u;
        uint8_t regionBucketCount = 1u;
        uint32_t cacheSlot = 0u;
        GLuint glTex = 0u;
        uint64_t pageGen = 0ull;
        uint64_t clutEpoch = 0ull;
        uint64_t hostCacheGen = 0ull;
        uint64_t clutHash = 0ull;
        uint64_t checkedRegionEpochSum = 0ull;
    };
    struct ClutHashMemoEntry
    {
        uint64_t clutEpoch = 0ull;
        uint8_t cpsm = 0xFFu;
        uint8_t csm = 0xFFu;
        uint8_t csa = 0xFFu;
        uint8_t fourBit = 0xFFu;
        uint8_t ta0 = 0u;
        uint8_t ta1 = 0u;
        uint8_t aem = 0u;
        uint64_t hash = 0ull;
    };
    std::array<ClutHashMemoEntry, 16> clutHashMemo{};
    uint64_t vramUploadEpoch = 1ull;
    std::array<uint64_t, 32> vramRegionEpoch{};
    uint64_t fboGpuWrittenGen = 1ull;
    std::array<uint64_t, 8> fboGpuWrittenPageBits{};
    struct PendingUploadDirty
    {
        bool active = false;
        uint32_t dbp = 0u;
        uint32_t dbw = 1u;
        uint8_t dpsm = 0u;
        uint16_t dsax = 0u;
        uint16_t dsay = 0u;
        uint16_t rrw = 0u;
        uint16_t rrh = 0u;
    };
    std::array<HwRgbaL1Entry, kHwRgbaL1Size> hwRgbaL1Cache{};
    uint64_t rtClutEpoch = 1ull;
    uint64_t hostRgbaCacheEvictGen = 1ull;
    PendingUploadDirty pendingUploadDirty{};

    struct PooledTexKey
    {
        uint32_t w = 0u;
        uint32_t h = 0u;
        uint8_t levels = 1u;
        bool operator==(const PooledTexKey &o) const noexcept { return w == o.w && h == o.h && levels == o.levels; }
    };
    struct PooledTexKeyHash
    {
        size_t operator()(const PooledTexKey &k) const noexcept
        {
            return (static_cast<size_t>(k.w) * 73856093u) ^ (static_cast<size_t>(k.h) * 19349663u) ^ (static_cast<size_t>(k.levels) * 83492791u);
        }
    };
    struct PooledTexItem
    {
        GLuint glTex = 0u;
        uint8_t lastWrapS = 0xFFu;
        uint8_t lastWrapT = 0xFFu;
        uint8_t lastHasMipmaps = 0xFFu;
        uint8_t lastLinear = 0xFFu;
    };
    struct DynTexTrack
    {
        uint32_t tbp0 = UINT32_MAX;
        uint16_t texW = 0u;
        uint16_t texH = 0u;
        uint64_t lastDirtyGen = 0ull;
        uint64_t lastFrame = 0ull;
        uint8_t updates = 0u;
    };

    std::unordered_map<FboKey, FboEntry, FboKeyHash> fboTargets;
    std::unordered_map<DepthKey, GLuint, DepthKeyHash> depthTargets;
    std::unordered_map<GlFboPairKey, GLuint, GlFboPairHash> fbos;
    std::unordered_map<TexCacheKey, TexCacheEntry, TexCacheHash> texCache;
    std::vector<HostRgbaTexEntry> hostRgbaTexCache;
    std::unordered_map<HostRgbaTexKey, size_t, HostRgbaTexHash> hostRgbaTexIndex;
    uint32_t hostRgbaLruHead = kLruNull;
    uint32_t hostRgbaLruTail = kLruNull;
    std::unordered_map<PooledTexKey, std::vector<PooledTexItem>, PooledTexKeyHash> hostRgbaTexPool;
    size_t hostRgbaTexPoolTotal = 0u;
    static constexpr size_t kHostRgbaTexPoolMaxPerBucket = 16u;
    static constexpr size_t kHostRgbaTexPoolMaxTotal = 256u;
    std::array<DynTexTrack, 512> dynTexTracker{};
    uint64_t rtFrameCounter = 0ull;
    std::unordered_map<AsyncPboKey, AsyncPboReadbackSlot, AsyncPboKeyHash> asyncPboSlots;
    std::vector<ClutCacheEntry> clutCache;
    std::unordered_map<ClutKey, size_t, ClutKeyHash> clutCacheIndex;
    uint32_t clutLruHead = kLruNull;
    uint32_t clutLruTail = kLruNull;

    static GLsizei calcMipLevels(uint32_t w, uint32_t h) noexcept
    {
        uint32_t m = std::max(w, h);
        GLsizei levels = 1;
        while (m > 1u)
        {
            m >>= 1u;
            ++levels;
        }
        return levels;
    }

    static void allocTex2DStorage(GLenum internalFmt, GLsizei levels, GLsizei w, GLsizei h, GLenum fallbackFmt, GLenum fallbackType)
    {
        if (glTexStorage2D)
        {
            glTexStorage2D(GL_TEXTURE_2D, levels, internalFmt, w, h);
        }
        else
        {
            glTexImage2D(GL_TEXTURE_2D, 0, static_cast<GLint>(internalFmt), w, h, 0, fallbackFmt, fallbackType, nullptr);
        }
    }

    template <typename EntryT>
    static void lruPushFront(std::vector<EntryT> &vec, uint32_t &head, uint32_t &tail, uint32_t idx) noexcept
    {
        vec[idx].lruPrev = kLruNull;
        vec[idx].lruNext = head;
        if (head != kLruNull)
            vec[head].lruPrev = idx;
        else
            tail = idx;
        head = idx;
    }

    template <typename EntryT>
    static void lruTouch(std::vector<EntryT> &vec, uint32_t &head, uint32_t &tail, uint32_t idx) noexcept
    {
        if (head == idx)
            return;
        const uint32_t p = vec[idx].lruPrev;
        const uint32_t n = vec[idx].lruNext;
        if (p != kLruNull)
            vec[p].lruNext = n;
        if (n != kLruNull)
            vec[n].lruPrev = p;
        else
            tail = p;
        vec[idx].lruPrev = kLruNull;
        vec[idx].lruNext = head;
        if (head != kLruNull)
            vec[head].lruPrev = idx;
        else
            tail = idx;
        head = idx;
    }

    void pushFrontHostRgbaLru(uint32_t idx) noexcept { lruPushFront(hostRgbaTexCache, hostRgbaLruHead, hostRgbaLruTail, idx); }
    void touchHostRgbaLru(uint32_t idx) noexcept { lruTouch(hostRgbaTexCache, hostRgbaLruHead, hostRgbaLruTail, idx); }
    void pushFrontClutLru(uint32_t idx) noexcept { lruPushFront(clutCache, clutLruHead, clutLruTail, idx); }
    void touchClutLru(uint32_t idx) noexcept { lruTouch(clutCache, clutLruHead, clutLruTail, idx); }

    void acquireImmutableRgbaTex(uint32_t w, uint32_t h, uint8_t levels, PooledTexItem &outItem)
    {
        const PooledTexKey pk{w, h, levels};
        auto it = hostRgbaTexPool.find(pk);
        if (it != hostRgbaTexPool.end() && !it->second.empty())
        {
            outItem = it->second.back();
            it->second.pop_back();
            --hostRgbaTexPoolTotal;
            return;
        }
        outItem = PooledTexItem{};
        glGenTextures(1, &outItem.glTex);
        glBindTexture(GL_TEXTURE_2D, outItem.glTex);
        allocTex2DStorage(GL_RGBA8, static_cast<GLsizei>(levels), static_cast<GLsizei>(w), static_cast<GLsizei>(h), GL_RGBA, GL_UNSIGNED_BYTE);
    }

    void recycleImmutableRgbaTex(uint32_t w, uint32_t h, uint8_t levels, const PooledTexItem &item)
    {
        if (item.glTex == 0u)
            return;
        if (hostRgbaTexPoolTotal < kHostRgbaTexPoolMaxTotal)
        {
            const PooledTexKey pk{w, h, levels};
            auto &bucket = hostRgbaTexPool[pk];
            if (bucket.size() < kHostRgbaTexPoolMaxPerBucket)
            {
                bucket.push_back(item);
                ++hostRgbaTexPoolTotal;
                return;
            }
        }
        glDeleteTextures(1, &item.glTex);
    }
    RtStateCache rtStateCache{};
    std::vector<uint8_t> texScratch;
    std::vector<uint8_t> presentScratch;
    std::vector<uint8_t> mirrorScratch;
    uint32_t lastWrittenMainFbp = UINT32_MAX;

    Impl()
        : cmdRing(kCmdRingCapacity),
          vtxRing(kVtxRingCapacity),
          stateRing(kStateRingCapacity),
          uploadRing(kUploadRingCapacity),
          rawGifByteRing(kRawGifByteRingCapacity),
          rawGifDescRing(kRawGifDescRingCapacity)
    {
        GSMem::InitLookupTables();
        vramRegionEpoch.fill(1ull);
        if (const char *env = std::getenv("MSAE_RES_SCALE"))
        {
            const int v = std::atoi(env);
            resScale = static_cast<uint32_t>(std::clamp(v, 1, 4));
        }
    }

    static std::mutex &gsRegistryMutex()
    {
        static std::mutex m;
        return m;
    }

    static std::unordered_map<const GS *, Impl *> &gsRegistryMap()
    {
        static std::unordered_map<const GS *, Impl *> map;
        return map;
    }

    static std::atomic<const GS *> &fastGsKey()
    {
        static std::atomic<const GS *> k{nullptr};
        return k;
    }

    static std::atomic<Impl *> &fastGsImpl()
    {
        static std::atomic<Impl *> p{nullptr};
        return p;
    }

    static void registerGlImplForGs(const GS *gs, Impl *impl)
    {
        std::lock_guard<std::mutex> lock(gsRegistryMutex());
        if (impl->registeredGs && impl->registeredGs != gs)
        {
            auto &m = gsRegistryMap();
            auto it = m.find(impl->registeredGs);
            if (it != m.end() && it->second == impl)
                m.erase(it);
            if (fastGsKey().load(std::memory_order_relaxed) == impl->registeredGs)
            {
                fastGsKey().store(nullptr, std::memory_order_release);
                fastGsImpl().store(nullptr, std::memory_order_release);
            }
        }
        impl->registeredGs = gs;
        if (gs)
        {
            gsRegistryMap()[gs] = impl;
            if (gsRegistryMap().size() == 1u)
            {
                fastGsImpl().store(impl, std::memory_order_release);
                fastGsKey().store(gs, std::memory_order_release);
            }
            else
            {
                fastGsKey().store(nullptr, std::memory_order_release);
                fastGsImpl().store(nullptr, std::memory_order_release);
            }
        }
    }

    static void unregisterGlImplForGs(Impl *impl)
    {
        std::lock_guard<std::mutex> lock(gsRegistryMutex());
        if (!impl->registeredGs)
            return;
        auto &m = gsRegistryMap();
        auto it = m.find(impl->registeredGs);
        if (it != m.end() && it->second == impl)
            m.erase(it);
        if (fastGsKey().load(std::memory_order_relaxed) == impl->registeredGs ||
            fastGsImpl().load(std::memory_order_relaxed) == impl)
        {
            fastGsKey().store(nullptr, std::memory_order_release);
            fastGsImpl().store(nullptr, std::memory_order_release);
        }
        impl->registeredGs = nullptr;
        if (m.size() == 1u)
        {
            auto only = m.begin();
            fastGsImpl().store(only->second, std::memory_order_release);
            fastGsKey().store(only->first, std::memory_order_release);
        }
    }

    static Impl *lookupGlImplForGs(const GS *gs)
    {
        if (!gs)
            return nullptr;
        if (fastGsKey().load(std::memory_order_acquire) == gs)
        {
            Impl *cached = fastGsImpl().load(std::memory_order_acquire);
            if (cached)
                return cached;
        }
        std::lock_guard<std::mutex> lock(gsRegistryMutex());
        auto &m = gsRegistryMap();
        auto it = m.find(gs);
        return (it != m.end()) ? it->second : nullptr;
    }

    ~Impl()
    {
        unregisterGlImplForGs(this);
        shuttingDown.store(true, std::memory_order_release);
        if (glInitialized.load(std::memory_order_acquire))
        {
            DestroyGlResources();
        }
    }

    void DestroyGlResources()
    {
        for (auto &kv : fbos)
            glDeleteFramebuffers(1, &kv.second);
        fbos.clear();
        for (auto &kv : fboTargets)
            glDeleteTextures(1, &kv.second.colorTex);
        fboTargets.clear();
        fboSpanMinPage = UINT32_MAX;
        fboSpanMaxPage = 0u;
        uploadContentCache.fill(UploadContentCacheEntry{});
        for (auto &kv : depthTargets)
            glDeleteTextures(1, &kv.second);
        depthTargets.clear();
        shadowFrames.clear();
        for (auto &kv : texCache)
            glDeleteTextures(1, &kv.second.glTex);
        texCache.clear();
        for (auto &e : hostRgbaTexCache)
            if (e.glTex) glDeleteTextures(1, &e.glTex);
        hostRgbaTexCache.clear();
        hostRgbaTexIndex.clear();
        hostRgbaLruHead = kLruNull;
        hostRgbaLruTail = kLruNull;
        for (auto &kv : hostRgbaTexPool)
        {
            for (auto &item : kv.second)
                if (item.glTex) glDeleteTextures(1, &item.glTex);
        }
        hostRgbaTexPool.clear();
        hostRgbaTexPoolTotal = 0u;
        dynTexTracker.fill({});
        hwRgbaL1Cache.fill({});
        dynTexTracker.fill({});
        clutHashMemo.fill({});
        fboGpuWrittenPageBits.fill(0ull);
        vramUploadEpoch = 1ull;
        vramRegionEpoch.fill(1ull);
        fboGpuWrittenGen = 1ull;
        ++rtClutEpoch;
        ++hostRgbaCacheEvictGen;
        pendingUploadDirty.active = false;
        for (auto &kv : asyncPboSlots)
        {
            for (int i = 0; i < 2; ++i)
            {
                if (kv.second.fence[i]) glDeleteSync(kv.second.fence[i]);
                if (kv.second.pbo[i]) glDeleteBuffers(1, &kv.second.pbo[i]);
            }
        }
        asyncPboSlots.clear();
        for (auto &c : clutCache)
            glDeleteTextures(1, &c.glTex);
        clutCache.clear();
        clutCacheIndex.clear();
        clutLruHead = kLruNull;
        clutLruTail = kLruNull;
        rtStateCache.invalidateTarget();
        activeVu1UboOffset = UINT64_MAX;
        activeVu1UboUsed = 0u;
        if (fallbackWhiteTex) glDeleteTextures(1, &fallbackWhiteTex);
        if (fallbackIdxTex) glDeleteTextures(1, &fallbackIdxTex);
        if (fallbackClutTex) glDeleteTextures(1, &fallbackClutTex);
        if (dateCopyTex) glDeleteTextures(1, &dateCopyTex);
        if (mirrorUploadTex) glDeleteTextures(1, &mirrorUploadTex);
        if (l2hReadbackTex) glDeleteTextures(1, &l2hReadbackTex);
        if (l2hDepthReadFbo) glDeleteFramebuffers(1, &l2hDepthReadFbo);
        if (mirrorReadFbo) glDeleteFramebuffers(1, &mirrorReadFbo);
        if (mirrorDrawFbo) glDeleteFramebuffers(1, &mirrorDrawFbo);
        for (GLuint &t : displayFallbackTex)
        {
            if (t) glDeleteTextures(1, &t);
            t = 0u;
        }
        auto freePersistentBuf = [](GLenum target, GLuint &buf, uint8_t *&ptr, GLsync fences[kPersistentRingSegments])
        {
            for (size_t i = 0u; i < kPersistentRingSegments; ++i)
            {
                if (fences[i]) glDeleteSync(fences[i]);
                fences[i] = nullptr;
            }
            if (buf && ptr)
            {
                glBindBuffer(target, buf);
                glUnmapBuffer(target);
                ptr = nullptr;
            }
            if (buf)
            {
                glDeleteBuffers(1, &buf);
                buf = 0u;
            }
        };
        freePersistentBuf(GL_ARRAY_BUFFER, vbo, vboPersistentPtr, vboHalfFence);
        freePersistentBuf(GL_ELEMENT_ARRAY_BUFFER, ebo, eboPersistentPtr, eboHalfFence);
        freePersistentBuf(GL_ARRAY_BUFFER, vu1Vbo, vu1VboPersistentPtr, vu1VboHalfFence);
        freePersistentBuf(GL_UNIFORM_BUFFER, stateUbo, stateUboPersistentPtr, stateUboHalfFence);
        freePersistentBuf(GL_UNIFORM_BUFFER, vu1BatchUbo, vu1BatchUboPersistentPtr, vu1BatchUboHalfFence);
        if (vao) glDeleteVertexArrays(1, &vao);
        if (vu1Vao) glDeleteVertexArrays(1, &vu1Vao);
        if (emptyVao) glDeleteVertexArrays(1, &emptyVao);
        if (gsProgram) glDeleteProgram(gsProgram);
        if (gsVu1Program) glDeleteProgram(gsVu1Program);
        if (gsVu1ReflProgram) glDeleteProgram(gsVu1ReflProgram);
        if (presentProgram) glDeleteProgram(presentProgram);
        if (shadowDepthProgram) glDeleteProgram(shadowDepthProgram);
        if (shadowReceiveProgram) glDeleteProgram(shadowReceiveProgram);
        if (shadowMapFbo) glDeleteFramebuffers(1, &shadowMapFbo);
        if (shadowMapTex) glDeleteTextures(1, &shadowMapTex);
        if (shadowReceiveFbo) glDeleteFramebuffers(1, &shadowReceiveFbo);
        if (shadowVao) glDeleteVertexArrays(1, &shadowVao);
        if (shadowVbo) glDeleteBuffers(1, &shadowVbo);
        if (shadowEbo) glDeleteBuffers(1, &shadowEbo);
        postProcess.shutdown();
        gsProgram = gsVu1Program = gsVu1ReflProgram = presentProgram = vao = vu1Vao = emptyVao = 0u;
        shadowDepthProgram = shadowReceiveProgram = shadowMapFbo = shadowMapTex = shadowReceiveFbo = shadowVao = shadowVbo = shadowEbo = 0u;
        shadowFrames.clear();
        fallbackWhiteTex = fallbackIdxTex = fallbackClutTex = dateCopyTex = 0u;
        mirrorUploadTex = l2hReadbackTex = l2hDepthReadFbo = mirrorReadFbo = mirrorDrawFbo = 0u;
        mirrorReadFboTex = mirrorDrawFboTex = 0u;
        mirrorUploadW = mirrorUploadH = 0u;
        clutHashMemo.fill({});
        fboGpuWrittenPageBits.fill(0ull);
        vramUploadEpoch = 1ull;
        vramRegionEpoch.fill(1ull);
        fboGpuWrittenGen = 1ull;
        l2hReadbackW = l2hReadbackH = 0u;
        if (s_activeGlImpl == this)
            s_activeGlImpl = nullptr;
        glInitialized.store(false, std::memory_order_release);
    }

    static inline Impl *s_activeGlImpl = nullptr;

    // -------------------------------------------------------------------------
    // Producer-side helpers (GameThread — ZERO OpenGL calls)
    // -------------------------------------------------------------------------

    void WaitForCmdSlot(uint64_t need = 1ull)
    {
        uint64_t w = cmdWrite.load(std::memory_order_relaxed);
        while (!shuttingDown.load(std::memory_order_relaxed) &&
               (w + need - cmdRead.load(std::memory_order_acquire)) > kCmdRingCapacity)
        {
            if (inRenderThreadRawGifDrain)
                DrainCommands(true);
            else
                std::this_thread::yield();
        }
    }

    uint64_t AllocStateSlot(const GlDrawKey &k)
    {
        uint64_t w = stateWrite.load(std::memory_order_relaxed);
        while (!shuttingDown.load(std::memory_order_relaxed) &&
               (w + 1ull - stateRead.load(std::memory_order_acquire)) > kStateRingCapacity)
        {
            if (inRenderThreadRawGifDrain)
                DrainCommands(true);
            else
                std::this_thread::yield();
        }
        stateRing[w & kStateRingMask] = k;
        stateWrite.store(w + 1ull, std::memory_order_release);
        return w;
    }

    uint64_t AllocContiguousVertices(uint32_t count)
    {
        for (;;)
        {
            uint64_t w = vtxWrite.load(std::memory_order_relaxed);
            const size_t offsetInRing = w & kVtxRingMask;
            size_t pad = 0u;
            if (offsetInRing + count > kVtxRingCapacity)
                pad = kVtxRingCapacity - offsetInRing;
            const uint64_t totalNeed = pad + count;
            if (shuttingDown.load(std::memory_order_relaxed) ||
                (w + totalNeed - vtxRead.load(std::memory_order_acquire)) <= kVtxRingCapacity)
            {
                const uint64_t start = w + pad;
                vtxWrite.store(start + count, std::memory_order_release);
                return start;
            }
            if (inRenderThreadRawGifDrain)
            {
                FlushOpenDraw();
                DrainCommands(true);
            }
            else
            {
                std::this_thread::yield();
            }
        }
    }

    uint64_t AllocUploadBytes(const uint8_t *data, uint32_t sizeBytes)
    {
        uint64_t w = uploadWrite.load(std::memory_order_relaxed);
        while (!shuttingDown.load(std::memory_order_relaxed) &&
               (w + sizeBytes - uploadRead.load(std::memory_order_acquire)) > kUploadRingCapacity)
        {
            if (inRenderThreadRawGifDrain)
            {
                FlushOpenDraw();
                DrainCommands(true);
            }
            else
            {
                std::this_thread::yield();
            }
        }
        const size_t idx = static_cast<size_t>(w & kUploadRingMask);
        const size_t firstChunk = std::min<size_t>(sizeBytes, kUploadRingCapacity - idx);
        std::memcpy(uploadRing.data() + idx, data, firstChunk);
        if (firstChunk < sizeBytes)
            std::memcpy(uploadRing.data(), data + firstChunk, sizeBytes - firstChunk);
        uploadWrite.store(w + sizeBytes, std::memory_order_release);
        return w;
    }

    bool waitRawGifDescSpace(uint64_t dw)
    {
        if (shuttingDown.load(std::memory_order_relaxed))
            return false;
        if ((dw + 1ull - cachedRawGifDescRead) > kRawGifDescRingCapacity)
        {
            cachedRawGifDescRead = rawGifDescRead.load(std::memory_order_acquire);
            if ((dw + 1ull - cachedRawGifDescRead) > kRawGifDescRingCapacity)
            {
                const bool perfOn = msae_perf::enabled();
                const auto wt0 = perfOn ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{};
                while (!shuttingDown.load(std::memory_order_relaxed) &&
                       (dw + 1ull - cachedRawGifDescRead) > kRawGifDescRingCapacity)
                {
                    std::this_thread::yield();
                    cachedRawGifDescRead = rawGifDescRead.load(std::memory_order_acquire);
                }
                if (perfOn)
                    asyncRingWaitNs.fetch_add(static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - wt0).count()), std::memory_order_relaxed);
            }
        }
        return !shuttingDown.load(std::memory_order_relaxed);
    }

    bool waitRawGifByteSpace(uint64_t bw, uint64_t totalNeed)
    {
        if (shuttingDown.load(std::memory_order_relaxed))
            return false;
        if ((bw + totalNeed - cachedRawGifByteRead) > kRawGifByteRingCapacity)
        {
            cachedRawGifByteRead = rawGifByteRead.load(std::memory_order_acquire);
            if ((bw + totalNeed - cachedRawGifByteRead) > kRawGifByteRingCapacity)
            {
                const bool perfOn = msae_perf::enabled();
                const auto wt0 = perfOn ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{};
                while (!shuttingDown.load(std::memory_order_relaxed) &&
                       (bw + totalNeed - cachedRawGifByteRead) > kRawGifByteRingCapacity)
                {
                    std::this_thread::yield();
                    cachedRawGifByteRead = rawGifByteRead.load(std::memory_order_acquire);
                }
                if (perfOn)
                    asyncRingWaitNs.fetch_add(static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - wt0).count()), std::memory_order_relaxed);
            }
        }
        return !shuttingDown.load(std::memory_order_relaxed);
    }

    bool isAsyncRawGifRingReady() const noexcept
    {
        return glInitialized.load(std::memory_order_acquire) ||
               directVboAsyncTestMode.load(std::memory_order_acquire);
    }

    bool TryEnqueueRawGif(const uint8_t *data, uint32_t sizeBytes)
    {
        if (!data || sizeBytes == 0u || sizeBytes > (kRawGifByteRingCapacity / 4u) ||
            !rawGifCallback || !isAsyncRawGifRingReady() ||
            shuttingDown.load(std::memory_order_relaxed))
        {
            return false;
        }

        const uint64_t dw = rawGifDescWrite.load(std::memory_order_relaxed);
        if (!waitRawGifDescSpace(dw))
            return false;

        const uint64_t bw = rawGifByteWrite.load(std::memory_order_relaxed);
        const size_t off = static_cast<size_t>(bw & kRawGifByteRingMask);
        const size_t pad = (off + sizeBytes > kRawGifByteRingCapacity) ? (kRawGifByteRingCapacity - off) : 0u;
        const uint64_t totalNeed = pad + sizeBytes;
        if (!waitRawGifByteSpace(bw, totalNeed))
            return false;

        const uint64_t byteOffset = bw + pad;
        std::memcpy(rawGifByteRing.data() + (byteOffset & kRawGifByteRingMask), data, sizeBytes);
        rawGifByteWrite.store(byteOffset + sizeBytes, std::memory_order_release);

        rawGifDescRing[dw & kRawGifDescRingMask] = RawGifDesc{byteOffset, sizeBytes, static_cast<uint32_t>(totalNeed), 0u, 0u, 0u};
        rawGifDescWrite.store(dw + 1ull, std::memory_order_release);
        return true;
    }

    bool TryEnqueueRawGifDirectTriStrip(const msae_gs::DirectTriStripHeader &hdr,
                                        const msae_gs::DirectStripVertex *verts)
    {
        if (!verts || hdr.vertexCount == 0u || !directTriStripFrontend ||
            !isAsyncRawGifRingReady() ||
            shuttingDown.load(std::memory_order_relaxed))
        {
            return false;
        }
        const uint64_t vtxBytes64 = static_cast<uint64_t>(hdr.vertexCount) * sizeof(msae_gs::DirectStripVertex);
        const uint64_t payloadBytes64 = 16ull + vtxBytes64;
        if (payloadBytes64 > (kRawGifByteRingCapacity / 4u))
            return false;
        const uint32_t totalBytes = static_cast<uint32_t>(payloadBytes64);

        const uint64_t dw = rawGifDescWrite.load(std::memory_order_relaxed);
        if (!waitRawGifDescSpace(dw))
            return false;

        const uint64_t bw = rawGifByteWrite.load(std::memory_order_relaxed);
        const size_t off = static_cast<size_t>(bw & kRawGifByteRingMask);
        // Ensure 16-byte alignment for DirectStripVertex array inside the ring buffer.
        const size_t alignPad = (off & 15u) ? (16u - (off & 15u)) : 0u;
        const size_t alignedOff = off + alignPad;
        const size_t wrapPad = (alignedOff + totalBytes > kRawGifByteRingCapacity)
                                   ? (kRawGifByteRingCapacity - off)
                                   : alignPad;
        const uint64_t totalNeed = wrapPad + totalBytes;
        if (!waitRawGifByteSpace(bw, totalNeed))
            return false;

        const uint64_t byteOffset = bw + wrapPad;
        uint8_t *dst = rawGifByteRing.data() + (byteOffset & kRawGifByteRingMask);
        std::memcpy(dst, &hdr, sizeof(hdr));
        std::memset(dst + sizeof(hdr), 0, 16u - sizeof(hdr));
        std::memcpy(dst + 16u, verts, static_cast<size_t>(vtxBytes64));
        rawGifByteWrite.store(byteOffset + totalBytes, std::memory_order_release);

        rawGifDescRing[dw & kRawGifDescRingMask] = RawGifDesc{byteOffset, totalBytes, static_cast<uint32_t>(totalNeed), 0u, 0u, 4u};
        rawGifDescWrite.store(dw + 1ull, std::memory_order_release);
        return true;
    }

    bool TryEnqueueRawGifGpuVu1Chunk(const msae_gs::GpuVu1ChunkHeader &hdr,
                                     const msae_gs::GpuVu1RawVertex *verts)
    {
        if (!verts || hdr.vertexCount == 0u || !gpuVu1ChunkFrontend ||
            !isAsyncRawGifRingReady() ||
            shuttingDown.load(std::memory_order_relaxed))
        {
            return false;
        }
        const uint64_t vtxBytes64 = static_cast<uint64_t>(hdr.vertexCount) * sizeof(msae_gs::GpuVu1RawVertex);
        constexpr size_t hdrPadded = (sizeof(msae_gs::GpuVu1ChunkHeader) + 15u) & ~15u; // 96 bytes
        const uint64_t payloadBytes64 = hdrPadded + vtxBytes64;
        if (payloadBytes64 > (kRawGifByteRingCapacity / 4u))
            return false;
        const uint32_t totalBytes = static_cast<uint32_t>(payloadBytes64);

        const uint64_t dw = rawGifDescWrite.load(std::memory_order_relaxed);
        if (!waitRawGifDescSpace(dw))
            return false;

        const uint64_t bw = rawGifByteWrite.load(std::memory_order_relaxed);
        const size_t off = static_cast<size_t>(bw & kRawGifByteRingMask);
        const size_t alignPad = (off & 15u) ? (16u - (off & 15u)) : 0u;
        const size_t alignedOff = off + alignPad;
        const size_t wrapPad = (alignedOff + totalBytes > kRawGifByteRingCapacity)
                                   ? (kRawGifByteRingCapacity - off)
                                   : alignPad;
        const uint64_t totalNeed = wrapPad + totalBytes;
        if (!waitRawGifByteSpace(bw, totalNeed))
            return false;

        const uint64_t byteOffset = bw + wrapPad;
        uint8_t *dst = rawGifByteRing.data() + (byteOffset & kRawGifByteRingMask);
        std::memcpy(dst, &hdr, sizeof(hdr));
        if (hdrPadded > sizeof(hdr))
            std::memset(dst + sizeof(hdr), 0, hdrPadded - sizeof(hdr));
        std::memcpy(dst + hdrPadded, verts, static_cast<size_t>(vtxBytes64));
        rawGifByteWrite.store(byteOffset + totalBytes, std::memory_order_release);

        rawGifDescRing[dw & kRawGifDescRingMask] = RawGifDesc{byteOffset, totalBytes, static_cast<uint32_t>(totalNeed), 0u, 0u, 5u};
        rawGifDescWrite.store(dw + 1ull, std::memory_order_release);
        return true;
    }

    bool TryEnqueueRawGifNativeUpload(uint64_t bitbltbuf,
                                      uint64_t trxpos,
                                      uint64_t trxreg,
                                      uint64_t trxdir,
                                      const uint8_t *data,
                                      uint32_t sizeBytes)
    {
        if (!data || sizeBytes == 0u || !rawGifCallback ||
            !isAsyncRawGifRingReady() ||
            shuttingDown.load(std::memory_order_relaxed))
        {
            return false;
        }
        const uint32_t totalBytes = 32u + sizeBytes;
        const uint32_t paddedBytes = (totalBytes + 15u) & ~15u;
        if (paddedBytes >= (kRawGifByteRingCapacity / 2u))
            return false;

        const uint64_t dw = rawGifDescWrite.load(std::memory_order_relaxed);
        if (!waitRawGifDescSpace(dw))
            return false;

        const uint64_t bw = rawGifByteWrite.load(std::memory_order_relaxed);
        const size_t off = static_cast<size_t>(bw & kRawGifByteRingMask);
        const size_t wrapPad = (off + paddedBytes > kRawGifByteRingCapacity) ? (kRawGifByteRingCapacity - off) : 0u;
        const uint64_t totalNeed = wrapPad + paddedBytes;
        if (!waitRawGifByteSpace(bw, totalNeed))
            return false;

        const uint64_t byteOffset = bw + wrapPad;
        uint8_t *dst = rawGifByteRing.data() + (byteOffset & kRawGifByteRingMask);
        const uint64_t regs[4]{bitbltbuf, trxpos, trxreg, trxdir};
        std::memcpy(dst, regs, sizeof(regs));
        std::memcpy(dst + 32u, data, sizeBytes);
        rawGifByteWrite.store(byteOffset + paddedBytes, std::memory_order_release);

        rawGifDescRing[dw & kRawGifDescRingMask] = RawGifDesc{byteOffset, totalBytes, static_cast<uint32_t>(totalNeed), 0u, 0u, 3u};
        rawGifDescWrite.store(dw + 1ull, std::memory_order_release);
        return true;
    }

    bool TryEnqueueRawGifClear(uint8_t kind, uint32_t u0, uint32_t u1)
    {
        if (kind == 0u || !rawGifCallback || !isAsyncRawGifRingReady() ||
            shuttingDown.load(std::memory_order_relaxed))
        {
            return false;
        }

        const uint64_t dw = rawGifDescWrite.load(std::memory_order_relaxed);
        if (!waitRawGifDescSpace(dw))
            return false;

        rawGifDescRing[dw & kRawGifDescRingMask] = RawGifDesc{0ull, 0u, 0u, u0, u1, kind};
        rawGifDescWrite.store(dw + 1ull, std::memory_order_release);
        return true;
    }

    void DrainRawGifOnRenderThread(uint64_t maxDescWrite = UINT64_MAX, bool flushAtTarget = true)
    {
        if (inRenderThreadRawGifDrain || (!rawGifCallback && !directTriStripFrontend && !gpuVu1ChunkFrontend))
            return;

        uint64_t r = rawGifDescRead.load(std::memory_order_relaxed);
        const uint64_t targetW = std::min(rawGifDescWrite.load(std::memory_order_acquire), maxDescWrite);
        if (r >= targetW)
        {
            if (flushAtTarget)
                FlushOpenDraw();
            return;
        }

        const bool perfOn = msae_perf::enabled();
        const auto t0 = perfOn ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{};
        struct DrainGuard
        {
            bool &flag;
            ~DrainGuard() { flag = false; }
        } guard{inRenderThreadRawGifDrain};
        inRenderThreadRawGifDrain = true;

        const bool hasGl = glInitialized.load(std::memory_order_acquire);
        uint64_t br = rawGifByteRead.load(std::memory_order_relaxed);
        uint64_t drained = 0ull;
        while (r < targetW && !shuttingDown.load(std::memory_order_relaxed))
        {
            const RawGifDesc desc = rawGifDescRing[r & kRawGifDescRingMask];
            if (desc.kind == 5u)
            {
                const uint8_t *ptr = rawGifByteRing.data() + (desc.byteOffset & kRawGifByteRingMask);
                constexpr size_t hdrPadded = (sizeof(msae_gs::GpuVu1ChunkHeader) + 15u) & ~15u;
                if (gpuVu1ChunkFrontend && desc.sizeBytes >= hdrPadded)
                {
                    msae_gs::GpuVu1ChunkHeader hdr{};
                    std::memcpy(&hdr, ptr, sizeof(hdr));
                    const uint64_t needBytes = hdrPadded + static_cast<uint64_t>(hdr.vertexCount) * sizeof(msae_gs::GpuVu1RawVertex);
                    if (hdr.vertexCount > 0u && needBytes <= desc.sizeBytes)
                    {
                        const auto *verts = reinterpret_cast<const msae_gs::GpuVu1RawVertex *>(ptr + hdrPadded);
                        (void)gpuVu1ChunkFrontend(hdr, verts, /*fromAsyncDrain=*/true);
                    }
                }
                br += desc.paddedBytes;
            }
            else if (desc.kind == 4u)
            {
                const uint8_t *ptr = rawGifByteRing.data() + (desc.byteOffset & kRawGifByteRingMask);
                if (directTriStripFrontend && desc.sizeBytes >= 16u)
                {
                    msae_gs::DirectTriStripHeader hdr{};
                    std::memcpy(&hdr, ptr, sizeof(hdr));
                    const uint64_t needBytes = 16ull + static_cast<uint64_t>(hdr.vertexCount) * sizeof(msae_gs::DirectStripVertex);
                    if (hdr.vertexCount > 0u && needBytes <= desc.sizeBytes)
                    {
                        const auto *verts = reinterpret_cast<const msae_gs::DirectStripVertex *>(ptr + 16u);
                        (void)directTriStripFrontend(hdr, verts, /*fromAsyncDrain=*/true);
                    }
                }
                br += desc.paddedBytes;
            }
            else if (desc.kind == 0u || desc.kind == 3u)
            {
                const uint8_t *ptr = rawGifByteRing.data() + (desc.byteOffset & kRawGifByteRingMask);
                if (rawGifCallback)
                    rawGifCallback(rawGifCallbackCtx, desc.kind, ptr, desc.sizeBytes, desc.u0, desc.u1);
                br += desc.paddedBytes;
            }
            else
            {
                if (rawGifCallback)
                    rawGifCallback(rawGifCallbackCtx, desc.kind, nullptr, 0u, desc.u0, desc.u1);
            }
            ++r;
            ++drained;

            if ((cmdWrite.load(std::memory_order_relaxed) - cmdRead.load(std::memory_order_relaxed)) >= (kCmdRingCapacity / 2u) ||
                (uploadWrite.load(std::memory_order_relaxed) - uploadRead.load(std::memory_order_relaxed)) >= (kUploadRingCapacity / 2u) ||
                (vtxWrite.load(std::memory_order_relaxed) - vtxRead.load(std::memory_order_relaxed)) >= (kVtxRingCapacity / 2u) ||
                (stateWrite.load(std::memory_order_relaxed) - stateRead.load(std::memory_order_relaxed)) >= (kStateRingCapacity / 2u))
            {
                FlushOpenDraw();
                DrainCommands(hasGl);
            }

            if ((drained & 63ull) == 0ull && r < targetW)
            {
                rawGifByteRead.store(br, std::memory_order_release);
                rawGifDescRead.store(r, std::memory_order_release);
            }
        }

        // If this reached targetW (and either caller asked to flush or queue is empty),
        // flush openDraw BEFORE advancing rawGifDescRead so WaitForRawGifDrain() never races.
        if (r == targetW && (flushAtTarget || r == rawGifDescWrite.load(std::memory_order_acquire)))
        {
            FlushOpenDraw();
            if (!hasGl)
                DrainCommands(false);
        }

        rawGifByteRead.store(br, std::memory_order_release);
        rawGifDescRead.store(r, std::memory_order_release);

        if (perfOn && drained > 0ull)
        {
            rtRawGifNs += static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - t0).count());
            rtRawGifPkts += drained;
        }
    }

    void WaitForRawGifDrain(uint32_t siteId = 0u)
    {
        if (!isAsyncRawGifRingReady())
            return;
        const uint64_t target = rawGifDescWrite.load(std::memory_order_acquire);
        if (rawGifDescRead.load(std::memory_order_acquire) >= target)
            return;
        const bool perfOn = msae_perf::enabled();
        const auto wt0 = perfOn ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{};
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(500);
        while (!shuttingDown.load(std::memory_order_acquire) &&
               rawGifDescRead.load(std::memory_order_acquire) < target &&
               std::chrono::steady_clock::now() < deadline)
        {
            std::this_thread::yield();
        }
        if (perfOn)
        {
            asyncDrainCalls.fetch_add(1ull, std::memory_order_relaxed);
            asyncDrainWaitNs.fetch_add(static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - wt0).count()), std::memory_order_relaxed);
            const uint32_t idx = (siteId < asyncDrainBySite.size()) ? siteId : 0u;
            asyncDrainBySite[idx].fetch_add(1ull, std::memory_order_relaxed);
        }
    }

    void PublishCmd(const GlCmd &cmd)
    {
        WaitForCmdSlot(1ull);
        const uint64_t w = cmdWrite.load(std::memory_order_relaxed);
        cmdRing[w & kCmdRingMask] = cmd;
        cmdWrite.store(w + 1ull, std::memory_order_release);
    }

    void EnsurePersistentBufSpace(size_t capacity, size_t &cursor, GLsync halfFence[kPersistentRingSegments], size_t needBytes, bool drainBeforeWrap)
    {
        const size_t segBytes = capacity / kPersistentRingSegments;
        const size_t curSeg = std::min(cursor / segBytes, kPersistentRingSegments - 1u);
        auto waitSegFence = [&](size_t seg)
        {
            if (halfFence[seg])
            {
                if (glClientWaitSync)
                    glClientWaitSync(halfFence[seg], GL_SYNC_FLUSH_COMMANDS_BIT, 100000000ull);
                glDeleteSync(halfFence[seg]);
                halfFence[seg] = nullptr;
            }
        };
        auto fenceSeg = [&](size_t seg)
        {
            if (halfFence[seg])
                glDeleteSync(halfFence[seg]);
            halfFence[seg] = glFenceSync ? glFenceSync(GL_SYNC_GPU_COMMANDS_COMPLETE, 0) : nullptr;
        };
        if (cursor + needBytes > capacity)
        {
            if (drainBeforeWrap)
            {
                if (openDrawValid)
                    FlushOpenDraw();
                if (cmdRead.load(std::memory_order_acquire) < cmdWrite.load(std::memory_order_acquire))
                    DrainCommands(true);
            }
            if (needBytes <= segBytes)
            {
                if (curSeg != 0u)
                {
                    fenceSeg(curSeg);
                    waitSegFence(0u);
                }
                else
                {
                    waitSegFence(0u);
                    fenceSeg(curSeg);
                }
            }
            else
            {
                const size_t endSeg = std::min(kPersistentRingSegments - 1u, (needBytes - 1u) / segBytes);
                for (size_t s = 0u; s <= endSeg; ++s)
                    waitSegFence(s);
                fenceSeg(curSeg);
            }
            cursor = 0u;
        }
        else if (cursor + needBytes > (curSeg + 1u) * segBytes)
        {
            const size_t nextSeg = curSeg + 1u;
            if (drainBeforeWrap)
            {
                if (openDrawValid)
                    FlushOpenDraw();
                if (cmdRead.load(std::memory_order_acquire) < cmdWrite.load(std::memory_order_acquire))
                    DrainCommands(true);
            }
            fenceSeg(curSeg);
            const size_t endSeg = (needBytes <= segBytes)
                                      ? nextSeg
                                      : std::min(kPersistentRingSegments - 1u, (cursor + needBytes - 1u) / segBytes);
            for (size_t s = nextSeg; s <= endSeg; ++s)
                waitSegFence(s);
            if (needBytes <= segBytes)
                cursor = nextSeg * segBytes;
        }
    }

    void EnsurePersistentVboSpace(size_t needBytes, bool drainBeforeWrap)
    {
        EnsurePersistentBufSpace(kGpuVboBytes, vboCursor, vboHalfFence, needBytes, drainBeforeWrap);
    }

    void EnsurePersistentEboSpace(size_t needBytes, bool drainBeforeWrap)
    {
        EnsurePersistentBufSpace(kGpuEboBytes, eboCursor, eboHalfFence, needBytes, drainBeforeWrap);
    }

    void EnsurePersistentVu1VboSpace(size_t needBytes, bool drainBeforeWrap)
    {
        EnsurePersistentBufSpace(kGpuVu1VboBytes, vu1VboCursor, vu1VboHalfFence, needBytes, drainBeforeWrap);
    }

    void EnsurePersistentStateUboSpace(size_t needBytes, bool drainBeforeWrap)
    {
        EnsurePersistentBufSpace(kGpuStateUboBytes, stateUboCursor, stateUboHalfFence, needBytes, drainBeforeWrap);
    }

    void EnsurePersistentVu1BatchUboSpace(size_t needBytes, bool drainBeforeWrap)
    {
        EnsurePersistentBufSpace(kGpuVu1BatchUboBytes, vu1BatchUboCursor, vu1BatchUboHalfFence, needBytes, drainBeforeWrap);
    }

    void FlushOpenDraw()
    {
        if (!openDrawValid)
        {
            openDrawMode = OpenDrawMode::None;
            openDrawVtxCount = 0u;
            openDrawIndexCount = 0u;
            openVu1BatchCount = 0u;
            return;
        }
        if ((openDrawMode == OpenDrawMode::GpuStrip || openDrawMode == OpenDrawMode::GpuVu1Strip) && openDrawIndexCount == 0u)
        {
            openDrawValid = false;
            openDrawMode = OpenDrawMode::None;
            openDrawVtxCount = 0u;
            openDrawIndexCount = 0u;
            openVu1BatchCount = 0u;
            return;
        }
        if ((openDrawMode == OpenDrawMode::VtxRing || openDrawMode == OpenDrawMode::GpuVbo) && openDrawVtxCount == 0u)
        {
            openDrawValid = false;
            openDrawMode = OpenDrawMode::None;
            openDrawVtxCount = 0u;
            openDrawIndexCount = 0u;
            openVu1BatchCount = 0u;
            return;
        }

        const uint64_t stIdx = AllocStateSlot(openDrawState);
        GlCmd cmd{};
        cmd.u1 = static_cast<uint32_t>(stIdx & kStateRingMask);
        switch (openDrawMode)
        {
        case OpenDrawMode::GpuVu1Strip:
            cmd.type = GlCmdType::DrawGpuVu1Strip;
            cmd.u0 = openDrawIndexCount;
            cmd.uploadOffset = openDrawFirstIndex;
            cmd.payload.vu1UboOffset = openVu1UboOffset;
            break;
        case OpenDrawMode::GpuStrip:
            cmd.type = GlCmdType::DrawGpuStrip;
            cmd.u0 = openDrawIndexCount;
            cmd.uploadOffset = openDrawFirstIndex;
            break;
        case OpenDrawMode::GpuVbo:
            cmd.type = GlCmdType::DrawGpuVbo;
            cmd.u0 = openDrawVtxCount;
            cmd.uploadOffset = openDrawVtxStart;
            break;
        case OpenDrawMode::VtxRing:
        default:
            cmd.type = GlCmdType::Draw;
            cmd.u0 = openDrawVtxCount;
            cmd.uploadOffset = openDrawVtxStart;
            pendingVtxRingDraws.fetch_add(1ull, std::memory_order_release);
            break;
        }
        const bool wasVu1Strip = (openDrawMode == OpenDrawMode::GpuVu1Strip);
        const uint32_t openFbp = openDrawState.fbp;
        PublishCmd(cmd);
        if (wasVu1Strip)
        {
            auto it = shadowFrames.find(openFbp);
            if (it != shadowFrames.end() && it->second.valid && !it->second.shadowApplied)
                it->second.readyAfterCmd = cmdWrite.load(std::memory_order_relaxed);
        }
        openDrawValid = false;
        openDrawMode = OpenDrawMode::None;
        openDrawVtxCount = 0u;
        openDrawIndexCount = 0u;
        openVu1BatchCount = 0u;
    }

    void DrainOnProducerIfNoGl()
    {
        if (glInitialized.load(std::memory_order_acquire))
            return;
        std::lock_guard<std::mutex> lock(consumerFallbackMutex);
        DrainCommands(false);
    }

    void WaitForRenderDrain()
    {
        FlushOpenDraw();
        if (!glInitialized.load(std::memory_order_acquire))
        {
            DrainOnProducerIfNoGl();
            return;
        }
        const uint64_t target = cmdWrite.load(std::memory_order_acquire);
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(500);
        while (!shuttingDown.load(std::memory_order_acquire) &&
               cmdRead.load(std::memory_order_acquire) < target &&
               std::chrono::steady_clock::now() < deadline)
        {
            std::this_thread::yield();
        }
    }

    // -------------------------------------------------------------------------
    // Shadow VRAM Read/Write Helpers
    // -------------------------------------------------------------------------

    uint32_t ReadVramPixel(uint32_t psm, uint32_t base, uint32_t bw, uint32_t x, uint32_t y) const
    {
        if (!vram)
            return 0u;
        const uint32_t effBw = std::max<uint32_t>(bw, 1u);
        switch (psm & 0x3Fu)
        {
        case GS_PSM_CT32: return GSMem::ReadCT32(vram, base, effBw, x, y);
        case GS_PSM_CT24: return GSMem::ReadCT24(vram, base, effBw, x, y);
        case GS_PSM_CT16: return GSMem::ReadCT16(vram, base, effBw, x, y);
        case GS_PSM_CT16S: return GSMem::ReadCT16S(vram, base, effBw, x, y);
        case GS_PSM_T8: return GSMem::ReadP8(vram, base, effBw, x, y);
        case GS_PSM_T8H: return GSMem::ReadP8H(vram, base, effBw, x, y);
        case GS_PSM_T4: return GSMem::ReadP4(vram, base, effBw, x, y);
        case GS_PSM_T4HL: return GSMem::ReadP4HL(vram, base, effBw, x, y);
        case GS_PSM_T4HH: return GSMem::ReadP4HH(vram, base, effBw, x, y);
        case GS_PSM_Z32: return GSMem::ReadZ32(vram, base, effBw, x, y);
        case GS_PSM_Z24: return GSMem::ReadZ24(vram, base, effBw, x, y);
        case GS_PSM_Z16: return GSMem::ReadZ16(vram, base, effBw, x, y);
        case GS_PSM_Z16S: return GSMem::ReadZ16S(vram, base, effBw, x, y);
        default: return 0u;
        }
    }

    void WriteVramPixel(uint32_t psm, uint32_t base, uint32_t bw, uint32_t x, uint32_t y, uint32_t value)
    {
        if (!vram)
            return;
        const uint32_t effBw = std::max<uint32_t>(bw, 1u);
        switch (psm & 0x3Fu)
        {
        case GS_PSM_CT32: GSMem::WriteCT32(vram, base, effBw, x, y, value); break;
        case GS_PSM_CT24: GSMem::WriteCT24(vram, base, effBw, x, y, value); break;
        case GS_PSM_CT16: GSMem::WriteCT16(vram, base, effBw, x, y, value); break;
        case GS_PSM_CT16S: GSMem::WriteCT16S(vram, base, effBw, x, y, value); break;
        case GS_PSM_T8: GSMem::WriteP8(vram, base, effBw, x, y, value); break;
        case GS_PSM_T8H: GSMem::WriteP8H(vram, base, effBw, x, y, value); break;
        case GS_PSM_T4: GSMem::WriteP4(vram, base, effBw, x, y, value); break;
        case GS_PSM_T4HL: GSMem::WriteP4HL(vram, base, effBw, x, y, value); break;
        case GS_PSM_T4HH: GSMem::WriteP4HH(vram, base, effBw, x, y, value); break;
        case GS_PSM_Z32: GSMem::WriteZ32(vram, base, effBw, x, y, value); break;
        case GS_PSM_Z24: GSMem::WriteZ24(vram, base, effBw, x, y, value); break;
        case GS_PSM_Z16: GSMem::WriteZ16(vram, base, effBw, x, y, value); break;
        case GS_PSM_Z16S: GSMem::WriteZ16S(vram, base, effBw, x, y, value); break;
        default: break;
        }
    }

    void MarkPagesDirty(uint32_t startPage, uint32_t count)
    {
        const uint64_t g = ++writeEpoch;
        ++vramUploadEpoch;
        const uint32_t n = std::min<uint32_t>(count, kPageCount);
        uint32_t bucketMask = 0u;
        for (uint32_t i = 0u; i < n; ++i)
        {
            const uint32_t p = (startPage + i) & (kPageCount - 1u);
            pageGen[p] = g;
            bucketMask |= (1u << (p >> 4u));
        }
        for (uint32_t b = 0u; bucketMask != 0u; ++b, bucketMask >>= 1u)
        {
            if (bucketMask & 1u)
                ++vramRegionEpoch[b];
        }
    }

    static uint64_t HashBytes(const uint8_t *data, size_t size)
    {
        uint64_t h = 0xcbf29ce484222325ull;
        size_t i = 0u;
        for (; i + 8u <= size; i += 8u)
        {
            uint64_t w;
            std::memcpy(&w, data + i, 8u);
            h = (h ^ w) * 0x100000001b3ull;
        }
        for (; i < size; ++i)
            h = (h ^ data[i]) * 0x100000001b3ull;
        return h;
    }

    uint64_t PageContentHash(uint32_t page)
    {
        const uint32_t masked = page & (kPageCount - 1u);
        if (pageHashGen[masked] != pageGen[masked])
        {
            const size_t offset = static_cast<size_t>(masked) * 8192u;
            pageHash[masked] = (vram && offset + 8192u <= vramSize) ? HashBytes(vram + offset, 8192u) : 0ull;
            pageHashGen[masked] = pageGen[masked];
        }
        return pageHash[masked];
    }

    uint64_t MaxPageGen(uint32_t startPage, uint32_t count) const
    {
        uint64_t mx = 0ull;
        const uint32_t n = std::min<uint32_t>(count, kPageCount);
        for (uint32_t i = 0u; i < n; ++i)
            mx = std::max(mx, pageGen[(startPage + i) & (kPageCount - 1u)]);
        return mx;
    }

    // -------------------------------------------------------------------------
    // Consumer Command Execution (Render Thread, or fallback if GL not yet up)
    // -------------------------------------------------------------------------

    void ExecuteReset()
    {
        pageGen.fill(0ull);
        pageHashGen.fill(0ull);
        writeEpoch = 1ull;
        clut.fill(0u);
        hwRgbaL1Cache.fill({});
        dynTexTracker.fill({});
        clutHashMemo.fill({});
        fboGpuWrittenPageBits.fill(0ull);
        vramUploadEpoch = 1ull;
        vramRegionEpoch.fill(1ull);
        fboGpuWrittenGen = 1ull;
        ++rtClutEpoch;
        ++hostRgbaCacheEvictGen;
        pendingUploadDirty.active = false;
        activeTransfer = {};
        activeTransfer.direction = 3u;
        activeTransferState = {};
        activeTransferState.direction = 3u;
        {
            std::lock_guard<std::mutex> lock(localToHostMutex);
            localToHostBuffer.clear();
            l2hCache.clear();
            l2hCacheSeq = 0ull;
            localToHostReadPos = 0u;
        }
        producerLastLocalToHostKey = {};
        lastWrittenMainFbp = UINT32_MAX;
        rtStateCache.invalidateTarget();
        activeVu1UboOffset = UINT64_MAX;
        activeVu1UboUsed = 0u;
        if (glInitialized.load(std::memory_order_relaxed))
        {
            for (auto &kv : fboTargets)
                kv.second.lastGpuWriteGen = 0ull;
            for (auto &kv : texCache)
                kv.second.uploadedGen = 0ull;
        }
    }

    void ExecuteLoadClut(const GSTex0Reg &tex0, const GSTexClutReg &texclut)
    {
        if (!vram)
            return;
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

        bool clutChanged = false;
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

            const uint32_t raw = ReadVramPixel(tex0.cpsm, tex0.cbp, sourceWidth, sourceX, sourceY);
            const uint32_t destination = (loadCsm1Suffix ? entry : destinationBase + entry) & (sixteenBit ? 0x1FFu : 0x0FFu);
            if (sixteenBit)
            {
                const uint16_t lo = static_cast<uint16_t>(raw);
                if (clut[destination] != lo)
                {
                    clut[destination] = lo;
                    clutChanged = true;
                }
            }
            else
            {
                const uint16_t lo = static_cast<uint16_t>(raw & 0xFFFFu);
                const uint16_t hi = static_cast<uint16_t>(raw >> 16u);
                if (clut[destination] != lo || clut[destination + 256u] != hi)
                {
                    clut[destination] = lo;
                    clut[destination + 256u] = hi;
                    clutChanged = true;
                }
            }
        }
        if (clutChanged)
            ++rtClutEpoch;
    }

    bool ExecuteLocalToLocal(bool useGl)
    {
        if (!vram)
            return false;
        const uint32_t rrw = activeTransfer.trxreg.rrw;
        const uint32_t rrh = activeTransfer.trxreg.rrh;
        const uint32_t total = rrw * rrh;
        if (total == 0u)
        {
            activeTransferState.direction = 3u;
            return false;
        }
        const uint32_t sbw = std::max<uint32_t>(activeTransfer.bitbltbuf.sbw, 1u);
        const uint32_t dbw = std::max<uint32_t>(activeTransfer.bitbltbuf.dbw, 1u);

        for (uint32_t pixel = 0u; pixel < total; ++pixel)
        {
            uint32_t x = pixel % rrw;
            uint32_t y = pixel / rrw;
            if ((activeTransfer.trxpos.dir & 0x2u) != 0u) x = rrw - x - 1u;
            if ((activeTransfer.trxpos.dir & 0x1u) != 0u) y = rrh - y - 1u;
            const uint32_t val = ReadVramPixel(activeTransfer.bitbltbuf.spsm, activeTransfer.bitbltbuf.sbp, sbw,
                                               x + activeTransfer.trxpos.ssax, y + activeTransfer.trxpos.ssay);
            WriteVramPixel(activeTransfer.bitbltbuf.dpsm, activeTransfer.bitbltbuf.dbp, dbw,
                           x + activeTransfer.trxpos.dsax, y + activeTransfer.trxpos.dsay, val);
        }

        uint32_t dstStartPage = 0u, dstPages = 1u;
        calcPageSpan(activeTransfer.bitbltbuf.dbp, dbw, activeTransfer.bitbltbuf.dpsm,
                     activeTransfer.trxpos.dsax + rrw, activeTransfer.trxpos.dsay + rrh, dstStartPage, dstPages);
        MarkPagesDirty(dstStartPage, dstPages);
        MirrorVramWriteToFramebuffers(activeTransfer.bitbltbuf.dbp, dbw, activeTransfer.bitbltbuf.dpsm,
                                      activeTransfer.trxpos.dsax, activeTransfer.trxpos.dsay, rrw, rrh);

        // If both source and destination map to live GPU FBOs, mirror the blit on GPU!
        bool didGlBlit = false;
        const bool dstIsColor = (activeTransfer.bitbltbuf.dpsm == GS_PSM_CT32 ||
                                 activeTransfer.bitbltbuf.dpsm == GS_PSM_CT24 ||
                                 activeTransfer.bitbltbuf.dpsm == GS_PSM_CT16 ||
                                 activeTransfer.bitbltbuf.dpsm == GS_PSM_CT16S);
        if (useGl && dstIsColor && (activeTransfer.bitbltbuf.sbp & 31u) == 0u && (activeTransfer.bitbltbuf.dbp & 31u) == 0u)
        {
            const uint8_t canonSrcPsm = canonicalColorPsm(activeTransfer.bitbltbuf.spsm);
            const uint8_t canonDstPsm = canonicalColorPsm(activeTransfer.bitbltbuf.dpsm);
            const uint32_t srcFbp = activeTransfer.bitbltbuf.sbp >> 5u;
            const uint32_t dstFbp = activeTransfer.bitbltbuf.dbp >> 5u;
            auto srcIt = fboTargets.find({srcFbp, sbw, canonSrcPsm});
            if (srcIt != fboTargets.end() &&
                (srcIt->second.lastGpuWriteGen > 0ull || srcIt->second.lastVramWriteGen > 0ull || srcIt->second.needsVramResync))
            {
                resyncFboFromVram(srcIt->first, srcIt->second);
                auto dstIt = fboTargets.find({dstFbp, dbw, canonDstPsm});
                FboEntry *dstEntry = nullptr;
                if (dstIt != fboTargets.end())
                {
                    resyncFboFromVram(dstIt->first, dstIt->second);
                    dstEntry = &dstIt->second;
                }
                else
                {
                    const uint32_t neededH = std::max<uint32_t>(512u, activeTransfer.trxpos.dsay + rrh);
                    dstEntry = &GetOrCreateColorTarget(dstFbp, dbw, canonDstPsm, neededH);
                }

                const GLint scale = std::max<GLint>(resScale, 1);
                if (mirrorReadFbo == 0u)
                    glGenFramebuffers(1, &mirrorReadFbo);
                if (mirrorDrawFbo == 0u)
                    glGenFramebuffers(1, &mirrorDrawFbo);

                glDisable(GL_SCISSOR_TEST);
                glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
                glBindFramebuffer(GL_READ_FRAMEBUFFER, mirrorReadFbo);
                glFramebufferTexture2D(GL_READ_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, srcIt->second.colorTex, 0);
                glBindFramebuffer(GL_DRAW_FRAMEBUFFER, mirrorDrawFbo);
                glFramebufferTexture2D(GL_DRAW_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, dstEntry->colorTex, 0);
                glBlitFramebuffer(static_cast<GLint>(activeTransfer.trxpos.ssax) * scale,
                                  static_cast<GLint>(activeTransfer.trxpos.ssay) * scale,
                                  static_cast<GLint>(activeTransfer.trxpos.ssax + rrw) * scale,
                                  static_cast<GLint>(activeTransfer.trxpos.ssay + rrh) * scale,
                                  static_cast<GLint>(activeTransfer.trxpos.dsax) * scale,
                                  static_cast<GLint>(activeTransfer.trxpos.dsay) * scale,
                                  static_cast<GLint>(activeTransfer.trxpos.dsax + rrw) * scale,
                                  static_cast<GLint>(activeTransfer.trxpos.dsay + rrh) * scale,
                                  GL_COLOR_BUFFER_BIT, GL_NEAREST);
                glBindFramebuffer(GL_FRAMEBUFFER, 0u);
                dstEntry->lastGpuWriteGen = ++writeEpoch;
                ++fboGpuWrittenGen;
                didGlBlit = true;
            }
        }

        activeTransferState.copiedPixels = total;
        activeTransferState.direction = 3u;
        return didGlBlit;
    }

    bool ExecuteLocalToHost(bool useGl)
    {
        bool didGlRead = false;
        std::vector<uint8_t> buf;
        const uint32_t rrw = activeTransfer.trxreg.rrw;
        const uint32_t rrh = activeTransfer.trxreg.rrh;
        const uint32_t sbp = activeTransfer.bitbltbuf.sbp;
        const uint32_t sbw = std::max<uint32_t>(activeTransfer.bitbltbuf.sbw, 1u);
        const uint8_t spsm = activeTransfer.bitbltbuf.spsm;
        const uint16_t ssax = activeTransfer.trxpos.ssax;
        const uint16_t ssay = activeTransfer.trxpos.ssay;
        const uint32_t bpp = bitsPerPixel(spsm);
        const uint32_t total = rrw * rrh;

        const bool isColorSrc = (spsm == GS_PSM_CT32 || spsm == GS_PSM_CT24 ||
                                 spsm == GS_PSM_CT16 || spsm == GS_PSM_CT16S);
        const bool isDepthSrc = (spsm == GS_PSM_Z32 || spsm == GS_PSM_Z24 ||
                                 spsm == GS_PSM_Z16 || spsm == GS_PSM_Z16S);
        if (useGl && glInitialized.load(std::memory_order_acquire) &&
            rrw > 0u && rrh > 0u && (sbp & 31u) == 0u && isDepthSrc)
        {
            const uint32_t zbp = sbp >> 5u;
            const uint32_t scale = std::max<uint32_t>(resScale, 1u);
            const uint32_t wantW = std::max<uint32_t>(64u, sbw * 64u) * scale;
            const DepthKey *bestDepthKey = nullptr;
            GLuint bestDepthRbo = 0u;
            for (const auto &kv : depthTargets)
            {
                if (kv.first.zbp == zbp && kv.first.width == wantW && kv.second != 0u)
                {
                    if (!bestDepthKey || kv.first.height > bestDepthKey->height)
                    {
                        bestDepthKey = &kv.first;
                        bestDepthRbo = kv.second;
                    }
                }
            }
            if (bestDepthKey && bestDepthRbo != 0u)
            {
                if (l2hDepthReadFbo == 0u)
                    glGenFramebuffers(1, &l2hDepthReadFbo);
                glDisable(GL_SCISSOR_TEST);
                glBindFramebuffer(GL_READ_FRAMEBUFFER, l2hDepthReadFbo);
                glFramebufferTexture2D(GL_READ_FRAMEBUFFER, GL_DEPTH_ATTACHMENT, GL_TEXTURE_2D, bestDepthRbo, 0);

                const uint32_t rx0 = std::min<uint32_t>(static_cast<uint32_t>(ssax) * scale, bestDepthKey->width);
                const uint32_t ry0 = std::min<uint32_t>(static_cast<uint32_t>(ssay) * scale, bestDepthKey->height);
                const uint32_t rx1 = std::min<uint32_t>(static_cast<uint32_t>(ssax + rrw) * scale, bestDepthKey->width);
                const uint32_t ry1 = std::min<uint32_t>(static_cast<uint32_t>(ssay + rrh) * scale, bestDepthKey->height);
                const uint32_t copyW = (rx1 > rx0) ? (rx1 - rx0) : 0u;
                const uint32_t copyH = (ry1 > ry0) ? (ry1 - ry0) : 0u;

                auto encodeDepth = [&](const float *depthPtr, uint32_t cw, uint32_t ch, std::vector<uint8_t> &out)
                {
                    out.clear();
                    out.reserve((static_cast<size_t>(total) * bpp + 7u) / 8u);
                    const double maxZ = (spsm == GS_PSM_Z16 || spsm == GS_PSM_Z16S)
                                            ? 65535.0
                                            : ((spsm == GS_PSM_Z32) ? 4294967295.0 : 16777215.0);
                    for (uint32_t y = 0u; y < rrh; ++y)
                    {
                        const uint32_t sy = std::min<uint32_t>(y * scale + scale / 2u, ch > 0u ? (ch - 1u) : 0u);
                        for (uint32_t x = 0u; x < rrw; ++x)
                        {
                            const uint32_t sx = std::min<uint32_t>(x * scale + scale / 2u, cw > 0u ? (cw - 1u) : 0u);
                            const float d = (cw > 0u && ch > 0u && depthPtr)
                                                ? depthPtr[static_cast<size_t>(sy) * cw + sx]
                                                : 0.0f;
                            const uint32_t zVal = static_cast<uint32_t>(std::llround(std::clamp(static_cast<double>(d), 0.0, 1.0) * maxZ));
                            if (bpp == 32u)
                            {
                                out.push_back(static_cast<uint8_t>(zVal));
                                out.push_back(static_cast<uint8_t>(zVal >> 8u));
                                out.push_back(static_cast<uint8_t>(zVal >> 16u));
                                out.push_back(static_cast<uint8_t>(zVal >> 24u));
                            }
                            else if (bpp == 24u)
                            {
                                out.push_back(static_cast<uint8_t>(zVal));
                                out.push_back(static_cast<uint8_t>(zVal >> 8u));
                                out.push_back(static_cast<uint8_t>(zVal >> 16u));
                            }
                            else
                            {
                                out.push_back(static_cast<uint8_t>(zVal));
                                out.push_back(static_cast<uint8_t>(zVal >> 8u));
                            }
                        }
                    }
                };

                if (asyncReadbackEnabled && glFenceSync && copyW > 0u && copyH > 0u)
                {
                    const AsyncPboKey pkey{sbp, sbw, spsm, static_cast<uint16_t>(rrw), static_cast<uint16_t>(rrh)};
                    AsyncPboReadbackSlot &slot = asyncPboSlots[pkey];
                    const size_t neededBytes = static_cast<size_t>(copyW) * copyH * sizeof(float);
                    if (slot.pbo[0] == 0u)
                        glGenBuffers(2, slot.pbo);
                    if (slot.pboBytes < neededBytes)
                    {
                        for (int i = 0; i < 2; ++i)
                        {
                            if (slot.fence[i]) { glDeleteSync(slot.fence[i]); slot.fence[i] = nullptr; }
                            glBindBuffer(GL_PIXEL_PACK_BUFFER, slot.pbo[i]);
                            glBufferData(GL_PIXEL_PACK_BUFFER, static_cast<GLsizeiptr>(neededBytes), nullptr, GL_STREAM_READ);
                        }
                        glBindBuffer(GL_PIXEL_PACK_BUFFER, 0);
                        slot.pboBytes = neededBytes;
                        slot.lastCompletedBytes.clear();
                    }
                    auto tryHarvestDepth = [&](uint32_t idx)
                    {
                        if (!slot.fence[idx])
                            return;
                        const GLenum wr = glClientWaitSync(slot.fence[idx], 0, 0);
                        if (wr == GL_ALREADY_SIGNALED || wr == GL_CONDITION_SATISFIED)
                        {
                            glDeleteSync(slot.fence[idx]);
                            slot.fence[idx] = nullptr;
                            const size_t bytes = static_cast<size_t>(slot.copyW[idx]) * slot.copyH[idx] * sizeof(float);
                            glBindBuffer(GL_PIXEL_PACK_BUFFER, slot.pbo[idx]);
                            const void *mapped = glMapBufferRange(GL_PIXEL_PACK_BUFFER, 0, static_cast<GLsizeiptr>(bytes), GL_MAP_READ_BIT);
                            if (mapped)
                            {
                                encodeDepth(static_cast<const float *>(mapped), slot.copyW[idx], slot.copyH[idx], slot.lastCompletedBytes);
                                glUnmapBuffer(GL_PIXEL_PACK_BUFFER);
                            }
                            glBindBuffer(GL_PIXEL_PACK_BUFFER, 0);
                        }
                    };
                    tryHarvestDepth(slot.writeIdx ^ 1u);
                    tryHarvestDepth(slot.writeIdx);

                    if (slot.fence[slot.writeIdx] == nullptr)
                    {
                        const uint32_t wi = slot.writeIdx;
                        slot.copyW[wi] = copyW;
                        slot.copyH[wi] = copyH;
                        glBindBuffer(GL_PIXEL_PACK_BUFFER, slot.pbo[wi]);
                        glPixelStorei(GL_PACK_ALIGNMENT, 4);
                        glReadPixels(static_cast<GLint>(rx0), static_cast<GLint>(ry0),
                                     static_cast<GLsizei>(copyW), static_cast<GLsizei>(copyH),
                                     GL_DEPTH_COMPONENT, GL_FLOAT, nullptr);
                        glBindBuffer(GL_PIXEL_PACK_BUFFER, 0);
                        slot.fence[wi] = glFenceSync(GL_SYNC_GPU_COMMANDS_COMPLETE, 0);
                        slot.writeIdx = wi ^ 1u;
                    }
                    if (slot.lastCompletedBytes.empty())
                    {
                        l2hDepthScratch.assign(static_cast<size_t>(copyW) * copyH, 0.0f);
                        glPixelStorei(GL_PACK_ALIGNMENT, 4);
                        glReadPixels(static_cast<GLint>(rx0), static_cast<GLint>(ry0),
                                     static_cast<GLsizei>(copyW), static_cast<GLsizei>(copyH),
                                     GL_DEPTH_COMPONENT, GL_FLOAT, l2hDepthScratch.data());
                        encodeDepth(l2hDepthScratch.data(), copyW, copyH, slot.lastCompletedBytes);
                    }
                    buf = slot.lastCompletedBytes;
                }
                else
                {
                    l2hDepthScratch.assign(static_cast<size_t>(copyW) * copyH, 0.0f);
                    if (copyW > 0u && copyH > 0u)
                    {
                        glPixelStorei(GL_PACK_ALIGNMENT, 4);
                        glReadPixels(static_cast<GLint>(rx0), static_cast<GLint>(ry0),
                                     static_cast<GLsizei>(copyW), static_cast<GLsizei>(copyH),
                                     GL_DEPTH_COMPONENT, GL_FLOAT, l2hDepthScratch.data());
                    }
                    encodeDepth(l2hDepthScratch.data(), copyW, copyH, buf);
                }
                glBindFramebuffer(GL_FRAMEBUFFER, 0u);
                didGlRead = true;
                activeTransferState.copiedPixels = total;
            }
        }
        if (!didGlRead && useGl && glInitialized.load(std::memory_order_acquire) &&
            rrw > 0u && rrh > 0u && (sbp & 31u) == 0u && isColorSrc)
        {
            uint32_t startPage = 0u, pages = 1u;
            calcPageSpan(sbp, sbw, spsm, static_cast<uint32_t>(ssax) + rrw, static_cast<uint32_t>(ssay) + rrh, startPage, pages);
            const uint64_t dirtyGen = MaxPageGen(startPage, pages);
            const uint32_t fbp = sbp >> 5u;
            const uint8_t canonPsm = canonicalColorPsm(spsm);
            auto fboIt = fboTargets.find(FboKey{fbp, sbw, canonPsm});
            if (fboIt != fboTargets.end() && fboIt->second.colorTex != 0u)
            {
                if (fboIt->second.needsVramResync)
                    resyncFboFromVram(fboIt->first, fboIt->second);
                const uint64_t freshGen = std::max(fboIt->second.lastGpuWriteGen, fboIt->second.lastVramWriteGen);
                if (fboIt->second.lastGpuWriteGen > 0ull && freshGen >= dirtyGen)
                {
                    const FboEntry &srcFbo = fboIt->second;
                    if (l2hReadbackTex == 0u || l2hReadbackW < rrw || l2hReadbackH < rrh)
                    {
                        if (l2hReadbackTex == 0u)
                            glGenTextures(1, &l2hReadbackTex);
                        l2hReadbackW = std::max(l2hReadbackW, rrw);
                        l2hReadbackH = std::max(l2hReadbackH, rrh);
                        glActiveTexture(GL_TEXTURE4);
                        glBindTexture(GL_TEXTURE_2D, l2hReadbackTex);
                        glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, static_cast<GLsizei>(l2hReadbackW),
                                     static_cast<GLsizei>(l2hReadbackH), 0, GL_RGBA, GL_UNSIGNED_BYTE, nullptr);
                        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
                        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
                        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
                        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
                    }
                    if (mirrorReadFbo == 0u)
                        glGenFramebuffers(1, &mirrorReadFbo);
                    if (mirrorDrawFbo == 0u)
                        glGenFramebuffers(1, &mirrorDrawFbo);

                    glDisable(GL_SCISSOR_TEST);
                    glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
                    glBindFramebuffer(GL_READ_FRAMEBUFFER, mirrorReadFbo);
                    glFramebufferTexture2D(GL_READ_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, srcFbo.colorTex, 0);
                    glBindFramebuffer(GL_DRAW_FRAMEBUFFER, mirrorDrawFbo);
                    glFramebufferTexture2D(GL_DRAW_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, l2hReadbackTex, 0);

                    const uint32_t srcX0 = std::min<uint32_t>(ssax, srcFbo.width);
                    const uint32_t srcY0 = std::min<uint32_t>(ssay, srcFbo.height);
                    const uint32_t srcX1 = std::min<uint32_t>(static_cast<uint32_t>(ssax) + rrw, srcFbo.width);
                    const uint32_t srcY1 = std::min<uint32_t>(static_cast<uint32_t>(ssay) + rrh, srcFbo.height);
                    const uint32_t copyW = (srcX1 > srcX0) ? (srcX1 - srcX0) : 0u;
                    const uint32_t copyH = (srcY1 > srcY0) ? (srcY1 - srcY0) : 0u;
                    if (copyW < rrw || copyH < rrh)
                    {
                        glClearColor(0.0f, 0.0f, 0.0f, 0.0f);
                        glClear(GL_COLOR_BUFFER_BIT);
                    }
                    if (copyW > 0u && copyH > 0u)
                    {
                        const GLint scale = std::max<GLint>(static_cast<GLint>(resScale), 1);
                        glBlitFramebuffer(static_cast<GLint>(srcX0) * scale, static_cast<GLint>(srcY0) * scale,
                                          static_cast<GLint>(srcX1) * scale, static_cast<GLint>(srcY1) * scale,
                                          0, 0, static_cast<GLint>(copyW), static_cast<GLint>(copyH),
                                          GL_COLOR_BUFFER_BIT, (scale > 1) ? GL_LINEAR : GL_NEAREST);
                    }

                    auto encodeColor = [&](const uint32_t *rgbaPtr, std::vector<uint8_t> &out)
                    {
                        out.clear();
                        out.reserve((static_cast<size_t>(total) * bpp + 7u) / 8u);
                        for (uint32_t pixel = 0u; pixel < total; ++pixel)
                        {
                            const uint32_t value = rgbaPtr[pixel];
                            switch (bpp)
                            {
                            case 32:
                                out.push_back(static_cast<uint8_t>(value));
                                out.push_back(static_cast<uint8_t>(value >> 8u));
                                out.push_back(static_cast<uint8_t>(value >> 16u));
                                out.push_back(static_cast<uint8_t>(value >> 24u));
                                break;
                            case 24:
                                out.push_back(static_cast<uint8_t>(value));
                                out.push_back(static_cast<uint8_t>(value >> 8u));
                                out.push_back(static_cast<uint8_t>(value >> 16u));
                                break;
                            case 16:
                            {
                                const uint16_t p16 = Rgba8888ToRgba5551(value);
                                out.push_back(static_cast<uint8_t>(p16));
                                out.push_back(static_cast<uint8_t>(p16 >> 8u));
                                break;
                            }
                            default:
                                break;
                            }
                        }
                    };

                    glBindFramebuffer(GL_READ_FRAMEBUFFER, mirrorDrawFbo);
                    if (asyncReadbackEnabled && glFenceSync)
                    {
                        const AsyncPboKey pkey{sbp, sbw, spsm, static_cast<uint16_t>(rrw), static_cast<uint16_t>(rrh)};
                        AsyncPboReadbackSlot &slot = asyncPboSlots[pkey];
                        const size_t neededBytes = static_cast<size_t>(total) * sizeof(uint32_t);
                        if (slot.pbo[0] == 0u)
                            glGenBuffers(2, slot.pbo);
                        if (slot.pboBytes < neededBytes)
                        {
                            for (int i = 0; i < 2; ++i)
                            {
                                if (slot.fence[i]) { glDeleteSync(slot.fence[i]); slot.fence[i] = nullptr; }
                                glBindBuffer(GL_PIXEL_PACK_BUFFER, slot.pbo[i]);
                                glBufferData(GL_PIXEL_PACK_BUFFER, static_cast<GLsizeiptr>(neededBytes), nullptr, GL_STREAM_READ);
                            }
                            glBindBuffer(GL_PIXEL_PACK_BUFFER, 0);
                            slot.pboBytes = neededBytes;
                            slot.lastCompletedBytes.clear();
                        }
                        auto tryHarvestColor = [&](uint32_t idx)
                        {
                            if (!slot.fence[idx])
                                return;
                            const GLenum wr = glClientWaitSync(slot.fence[idx], 0, 0);
                            if (wr == GL_ALREADY_SIGNALED || wr == GL_CONDITION_SATISFIED)
                            {
                                glDeleteSync(slot.fence[idx]);
                                slot.fence[idx] = nullptr;
                                glBindBuffer(GL_PIXEL_PACK_BUFFER, slot.pbo[idx]);
                                const void *mapped = glMapBufferRange(GL_PIXEL_PACK_BUFFER, 0, static_cast<GLsizeiptr>(neededBytes), GL_MAP_READ_BIT);
                                if (mapped)
                                {
                                    encodeColor(static_cast<const uint32_t *>(mapped), slot.lastCompletedBytes);
                                    glUnmapBuffer(GL_PIXEL_PACK_BUFFER);
                                }
                                glBindBuffer(GL_PIXEL_PACK_BUFFER, 0);
                            }
                        };
                        tryHarvestColor(slot.writeIdx ^ 1u);
                        tryHarvestColor(slot.writeIdx);

                        if (slot.fence[slot.writeIdx] == nullptr)
                        {
                            const uint32_t wi = slot.writeIdx;
                            glBindBuffer(GL_PIXEL_PACK_BUFFER, slot.pbo[wi]);
                            glPixelStorei(GL_PACK_ALIGNMENT, 4);
                            glReadPixels(0, 0, static_cast<GLsizei>(rrw), static_cast<GLsizei>(rrh),
                                         GL_RGBA, GL_UNSIGNED_BYTE, nullptr);
                            glBindBuffer(GL_PIXEL_PACK_BUFFER, 0);
                            slot.fence[wi] = glFenceSync(GL_SYNC_GPU_COMMANDS_COMPLETE, 0);
                            slot.writeIdx = wi ^ 1u;
                        }
                        if (slot.lastCompletedBytes.empty())
                        {
                            l2hPixelScratch.resize(total);
                            glPixelStorei(GL_PACK_ALIGNMENT, 4);
                            glReadPixels(0, 0, static_cast<GLsizei>(rrw), static_cast<GLsizei>(rrh),
                                         GL_RGBA, GL_UNSIGNED_BYTE, l2hPixelScratch.data());
                            encodeColor(l2hPixelScratch.data(), slot.lastCompletedBytes);
                        }
                        buf = slot.lastCompletedBytes;
                    }
                    else
                    {
                        l2hPixelScratch.resize(total);
                        glPixelStorei(GL_PACK_ALIGNMENT, 4);
                        glReadPixels(0, 0, static_cast<GLsizei>(rrw), static_cast<GLsizei>(rrh),
                                     GL_RGBA, GL_UNSIGNED_BYTE, l2hPixelScratch.data());
                        encodeColor(l2hPixelScratch.data(), buf);
                    }
                    glBindFramebuffer(GL_FRAMEBUFFER, 0u);
                    rtStateCache.invalidateTarget();
                    didGlRead = true;
                    activeTransferState.copiedPixels = total;
                }
            }
        }

        if (!didGlRead && vram)
        {
            buf.reserve((static_cast<size_t>(total) * bpp + 7u) / 8u);
            for (uint32_t pixel = 0u; pixel < total; ++pixel)
            {
                const uint32_t x = pixel % rrw;
                const uint32_t y = pixel / rrw;
                const uint32_t value = ReadVramPixel(spsm, sbp, sbw, x + ssax, y + ssay);
                switch (bpp)
                {
                case 32:
                    buf.push_back(static_cast<uint8_t>(value));
                    buf.push_back(static_cast<uint8_t>(value >> 8u));
                    buf.push_back(static_cast<uint8_t>(value >> 16u));
                    buf.push_back(static_cast<uint8_t>(value >> 24u));
                    break;
                case 24:
                    buf.push_back(static_cast<uint8_t>(value));
                    buf.push_back(static_cast<uint8_t>(value >> 8u));
                    buf.push_back(static_cast<uint8_t>(value >> 16u));
                    break;
                case 16:
                    buf.push_back(static_cast<uint8_t>(value));
                    buf.push_back(static_cast<uint8_t>(value >> 8u));
                    break;
                case 8:
                    buf.push_back(static_cast<uint8_t>(value));
                    break;
                case 4:
                    if ((pixel & 1u) == 0u)
                    {
                        uint32_t next = 0u;
                        if (pixel + 1u < total)
                        {
                            next = ReadVramPixel(spsm, sbp, sbw,
                                                 ((pixel + 1u) % rrw) + ssax,
                                                 ((pixel + 1u) / rrw) + ssay);
                        }
                        buf.push_back(static_cast<uint8_t>((value & 0x0Fu) | ((next & 0x0Fu) << 4u)));
                    }
                    break;
                default:
                    break;
                }
            }
            activeTransferState.copiedPixels = total;
        }
        const LocalToHostKey l2hKey{sbp, sbw, spsm, ssax, ssay,
                                    static_cast<uint16_t>(rrw), static_cast<uint16_t>(rrh)};
        std::lock_guard<std::mutex> lock(localToHostMutex);
        localToHostBuffer = std::move(buf);
        localToHostReadPos = 0u;
        {
            LocalToHostCacheEntry *slot = nullptr;
            for (auto &e : l2hCache)
            {
                if (e.key == l2hKey)
                {
                    slot = &e;
                    break;
                }
            }
            if (!slot)
            {
                if (l2hCache.size() < 8u)
                {
                    l2hCache.emplace_back();
                    slot = &l2hCache.back();
                }
                else
                {
                    slot = &*std::min_element(l2hCache.begin(), l2hCache.end(),
                                              [](const LocalToHostCacheEntry &a, const LocalToHostCacheEntry &b)
                                              { return a.seq < b.seq; });
                }
            }
            slot->key = l2hKey;
            slot->data = localToHostBuffer;
            slot->seq = ++l2hCacheSeq;
        }
        activeTransferState.localToHostPendingBytes = localToHostBuffer.size();
        return didGlRead;
    }

    void FlushPendingUploadTransferDirty()
    {
        if (!pendingUploadDirty.active)
            return;
        pendingUploadDirty.active = false;
        uint32_t startPage = 0u, pages = 1u;
        calcPageSpan(pendingUploadDirty.dbp, pendingUploadDirty.dbw, pendingUploadDirty.dpsm,
                     static_cast<uint32_t>(pendingUploadDirty.dsax) + pendingUploadDirty.rrw,
                     static_cast<uint32_t>(pendingUploadDirty.dsay) + pendingUploadDirty.rrh,
                     startPage, pages);
        MarkPagesDirty(startPage, pages);
        MirrorVramWriteToFramebuffers(pendingUploadDirty.dbp, pendingUploadDirty.dbw, pendingUploadDirty.dpsm,
                                      pendingUploadDirty.dsax, pendingUploadDirty.dsay,
                                      pendingUploadDirty.rrw, pendingUploadDirty.rrh);
    }

    bool ExecuteBeginTransfer(const GSTransferCommand &cmd, bool useGl)
    {
        if (pendingUploadDirty.active)
            FlushPendingUploadTransferDirty();
        activeTransfer = cmd;
        activeTransferState.x = cmd.trxpos.dsax;
        activeTransferState.y = cmd.trxpos.dsay;
        activeTransferState.totalPixels = static_cast<uint32_t>(cmd.trxreg.rrw) * static_cast<uint32_t>(cmd.trxreg.rrh);
        activeTransferState.copiedPixels = 0u;
        activeTransferState.direction = cmd.direction;
        activeTransferState.localToHostPendingBytes = 0u;

        if (cmd.direction == 2u)
            return ExecuteLocalToLocal(useGl);
        if (cmd.direction == 1u)
            return ExecuteLocalToHost(useGl);
        return false;
    }

    void ExecuteUploadImage(const uint8_t *data, uint32_t sizeBytes)
    {
        if (!data || sizeBytes == 0u || !vram || activeTransferState.direction != 0u)
            return;
        const uint32_t rrw = activeTransfer.trxreg.rrw;
        const uint32_t rrh = activeTransfer.trxreg.rrh;
        if (rrw == 0u || rrh == 0u || activeTransferState.totalPixels == 0u)
            return;

        const uint32_t dbp = activeTransfer.bitbltbuf.dbp;
        const uint32_t dbw = std::max<uint32_t>(activeTransfer.bitbltbuf.dbw, 1u);
        const uint8_t dpsm = activeTransfer.bitbltbuf.dpsm;
        const uint32_t dsax = activeTransfer.trxpos.dsax;
        const uint32_t dsay = activeTransfer.trxpos.dsay;

        // Fast-path dedup for single-call complete non-FBO texture/CLUT uploads:
        // if the exact same payload was already unswizzled to these VRAM pages and
        // no other write touched those pages since, skip unswizzle + MarkPagesDirty.
        uint32_t dedupUsedBytes = 0u;
        uint64_t dedupHash = 0ull;
        uint32_t dedupStartPage = 0u, dedupPages = 0u;
        size_t dedupSlot = 0u;
        bool dedupEligible = false;
        auto hashBytes64 = [](const uint8_t *p, uint32_t n) noexcept -> uint64_t
        {
#if defined(_MSC_VER) || defined(__SSE4_2__)
#if defined(_M_X64) || defined(__x86_64__)
            uint64_t h1 = 0x9E3779B97F4A7C15ull ^ n;
            uint64_t h2 = 0xBF58476D1CE4E5B9ull ^ n;
            uint32_t i = 0u;
            for (; i + 16u <= n; i += 16u)
            {
                uint64_t w0 = 0ull, w1 = 0ull;
                std::memcpy(&w0, p + i, 8u);
                std::memcpy(&w1, p + i + 8u, 8u);
                h1 = _mm_crc32_u64(h1, w0);
                h2 = _mm_crc32_u64(h2, w1);
            }
            for (; i + 8u <= n; i += 8u)
            {
                uint64_t w = 0ull;
                std::memcpy(&w, p + i, 8u);
                h1 = _mm_crc32_u64(h1, w);
            }
            for (; i < n; ++i)
                h1 = _mm_crc32_u8(static_cast<uint32_t>(h1), p[i]);
            uint64_t h = h1 ^ (h2 << 32u) ^ (h2 >> 32u);
            h ^= h >> 33u;
            h *= 0xff51afd7ed558ccdull;
            h ^= h >> 33u;
            return h;
#else
            uint32_t h1 = 0x9E3779B9u ^ n;
            uint32_t h2 = 0xBF58476Du ^ n;
            uint32_t i = 0u;
            for (; i + 8u <= n; i += 8u)
            {
                uint32_t w0 = 0u, w1 = 0u;
                std::memcpy(&w0, p + i, 4u);
                std::memcpy(&w1, p + i + 4u, 4u);
                h1 = _mm_crc32_u32(h1, w0);
                h2 = _mm_crc32_u32(h2, w1);
            }
            for (; i < n; ++i)
                h1 = _mm_crc32_u8(h1, p[i]);
            uint64_t h = (static_cast<uint64_t>(h2) << 32u) | h1;
            h ^= h >> 33u;
            h *= 0xff51afd7ed558ccdull;
            h ^= h >> 33u;
            return h;
#endif
#else
            uint64_t h = 0xcbf29ce484222325ull;
            uint32_t i = 0u;
            for (; i + 8u <= n; i += 8u)
            {
                uint64_t w = 0ull;
                std::memcpy(&w, p + i, 8u);
                h ^= w;
                h *= 0x100000001b3ull;
            }
            for (; i < n; ++i)
            {
                h ^= static_cast<uint64_t>(p[i]);
                h *= 0x100000001b3ull;
            }
            return h ^ (h >> 33u);
#endif
        };
        if (activeTransferState.copiedPixels == 0u &&
            (fboSpanMinPage > fboSpanMaxPage || activeTransfer.bitbltbuf.dbp == 0u || true))
        {
            uint64_t neededBytes = 0ull;
            switch (dpsm)
            {
            case GS_PSM_CT32:
            case GS_PSM_Z32:
                neededBytes = static_cast<uint64_t>(activeTransferState.totalPixels) * 4ull;
                break;
            case GS_PSM_CT24:
            case GS_PSM_Z24:
                neededBytes = static_cast<uint64_t>(activeTransferState.totalPixels) * 3ull;
                break;
            case GS_PSM_CT16:
            case GS_PSM_CT16S:
            case GS_PSM_Z16:
            case GS_PSM_Z16S:
                neededBytes = static_cast<uint64_t>(activeTransferState.totalPixels) * 2ull;
                break;
            case GS_PSM_T8:
            case GS_PSM_T8H:
                neededBytes = static_cast<uint64_t>(activeTransferState.totalPixels);
                break;
            case GS_PSM_T4:
            case GS_PSM_T4HL:
            case GS_PSM_T4HH:
                neededBytes = (static_cast<uint64_t>(activeTransferState.totalPixels) + 1ull) / 2ull;
                break;
            default:
                break;
            }
            if (neededBytes > 0ull && neededBytes <= static_cast<uint64_t>(sizeBytes))
            {
                calcPageSpan(dbp, dbw, dpsm, dsax + rrw, dsay + rrh, dedupStartPage, dedupPages);
                const bool wrapsVram = (fboSpanMaxPage > kPageCount) || ((dedupStartPage + dedupPages) > kPageCount);
                const bool overlapsFbo = wrapsVram ||
                                         ((fboSpanMinPage <= fboSpanMaxPage) &&
                                          (dedupStartPage < fboSpanMaxPage) &&
                                          ((dedupStartPage + dedupPages) > fboSpanMinPage));
                if (!overlapsFbo)
                {
                    dedupUsedBytes = static_cast<uint32_t>(neededBytes);
                    dedupHash = hashBytes64(data, dedupUsedBytes);
                    dedupSlot = static_cast<size_t>((dbp ^ (static_cast<uint32_t>(dpsm) << 8u) ^ dedupUsedBytes) &
                                                    (kUploadContentCacheSize - 1u));
                    const UploadContentCacheEntry &ce = uploadContentCache[dedupSlot];
                    const uint64_t curGen = MaxPageGen(dedupStartPage, dedupPages);
                    if (ce.valid &&
                        ce.dbp == dbp && ce.dbw == dbw && ce.dpsm == dpsm &&
                        ce.dsax == dsax && ce.dsay == dsay &&
                        ce.rrw == rrw && ce.rrh == rrh &&
                        ce.usedBytes == dedupUsedBytes &&
                        ce.payloadHash == dedupHash &&
                        ce.maxPageGen == curGen)
                    {
                        activeTransferState.copiedPixels = activeTransferState.totalPixels;
                        activeTransferState.direction = 3u;
                        activeTransferState.totalPixels = 0u;
                        return;
                    }
                    dedupEligible = true;
                }
            }
        }
        uint32_t curX = activeTransferState.x;
        uint32_t curY = activeTransferState.y;
        const uint32_t maxX = dsax + rrw;
        const uint32_t remaining = activeTransferState.totalPixels - activeTransferState.copiedPixels;
        uint32_t offset = 0u;

        auto stepXY = [&]()
        {
            if (++curX >= maxX)
            {
                curX = dsax;
                ++curY;
            }
        };

        switch (dpsm)
        {
        case GS_PSM_CT32:
        case GS_PSM_Z32:
        {
            const uint32_t pixels = std::min(remaining, sizeBytes / 4u);
            uint32_t left = pixels;
            const uint8_t (*bTable)[8] = (dpsm == GS_PSM_CT32) ? GSPSMCT32::blockTable32 : nullptr;
            if (bTable)
            {
                const uint32_t blockOff = dbp & 0x1Fu;
                while (left > 0u)
                {
                    const uint32_t pageRow = (dbp >> 5u) + (curY >> 5u) * dbw;
                    const uint8_t *blockRow = bTable[(curY >> 3u) & 3u];
                    const uint8_t *colRow = GSPSMCT32::columnTable32[curY & 7u];
                    const uint32_t run = std::min(left, maxX - curX);
                    uint32_t i = 0u;
                    while (i < run && ((curX + i) & 7u) != 0u)
                    {
                        const uint32_t x = curX + i;
                        const uint32_t page = pageRow + (x >> 6u);
                        const uint32_t blockId = blockOff + blockRow[(x >> 3u) & 7u];
                        const uint32_t addr = ((page << 13u) + ((blockId >> 5u) << 13u) + (blockId & 0x1Fu) * 256u +
                                               static_cast<uint32_t>(colRow[x & 7u]) * 4u) &
                                              kVramMask32;
                        std::memcpy(vram + addr, data + offset, 4u);
                        offset += 4u;
                        ++i;
                    }
                    while (i + 8u <= run)
                    {
                        const uint32_t x = curX + i;
                        const uint32_t page = pageRow + (x >> 6u);
                        const uint32_t blockId = blockOff + blockRow[(x >> 3u) & 7u];
                        const uint32_t blockBase = ((page << 13u) + ((blockId >> 5u) << 13u) + (blockId & 0x1Fu) * 256u +
                                                    static_cast<uint32_t>(colRow[0]) * 4u) &
                                                   kVramMask32;
                        uint8_t *dstBlk = vram + blockBase;
                        const uint8_t *src = data + offset;
                        std::memcpy(dstBlk + 0u, src + 0u, 8u);
                        std::memcpy(dstBlk + 16u, src + 8u, 8u);
                        std::memcpy(dstBlk + 32u, src + 16u, 8u);
                        std::memcpy(dstBlk + 48u, src + 24u, 8u);
                        offset += 32u;
                        i += 8u;
                    }
                    while (i < run)
                    {
                        const uint32_t x = curX + i;
                        const uint32_t page = pageRow + (x >> 6u);
                        const uint32_t blockId = blockOff + blockRow[(x >> 3u) & 7u];
                        const uint32_t addr = ((page << 13u) + ((blockId >> 5u) << 13u) + (blockId & 0x1Fu) * 256u +
                                               static_cast<uint32_t>(colRow[x & 7u]) * 4u) &
                                              kVramMask32;
                        std::memcpy(vram + addr, data + offset, 4u);
                        offset += 4u;
                        ++i;
                    }
                    curX += run;
                    if (curX >= maxX) { curX = dsax; ++curY; }
                    left -= run;
                }
            }
            else
            {
                for (uint32_t p = 0u; p < pixels; ++p)
                {
                    uint32_t v;
                    std::memcpy(&v, data + offset, 4u);
                    offset += 4u;
                    WriteVramPixel(dpsm, dbp, dbw, curX, curY, v);
                    stepXY();
                }
            }
            activeTransferState.copiedPixels += pixels;
            break;
        }
        case GS_PSM_T8:
        {
            const uint32_t pixels = std::min(remaining, sizeBytes);
            const uint32_t pagesPerRow = std::max<uint32_t>(1u, dbw >> 1u);
            uint32_t left = pixels;
            const uint32_t blockOff = dbp & 0x1Fu;
            while (left > 0u)
            {
                const uint32_t pageRow = (dbp >> 5u) + (curY >> 6u) * pagesPerRow;
                const uint8_t *blockRow = GSPSMT8::blockTable8[(curY >> 4u) & 3u];
                const uint8_t *colRow = GSPSMT8::columnTable8[curY & 0x0Fu];
                const uint32_t run = std::min(left, maxX - curX);
                uint32_t i = 0u;
                while (i < run && ((curX + i) & 15u) != 0u)
                {
                    const uint32_t x = curX + i;
                    const uint32_t page = pageRow + (x >> 7u);
                    const uint32_t blockId = blockOff + blockRow[(x >> 4u) & 7u];
                    const uint32_t addr = ((page << 13u) + ((blockId >> 5u) << 13u) + (blockId & 0x1Fu) * 256u +
                                           static_cast<uint32_t>(colRow[x & 0x0Fu])) &
                                          kVramMask8;
                    vram[addr] = data[offset++];
                    ++i;
                }
                while (i + 16u <= run)
                {
                    const uint32_t x = curX + i;
                    const uint32_t page = pageRow + (x >> 7u);
                    const uint32_t blockId = blockOff + blockRow[(x >> 4u) & 7u];
                    const uint32_t blockBase = ((page << 13u) + ((blockId >> 5u) << 13u) + (blockId & 0x1Fu) * 256u) & kVramMask8;
                    uint8_t *blk = vram + blockBase;
                    const uint8_t *src = data + offset;
                    for (uint32_t k = 0u; k < 16u; ++k)
                        blk[colRow[k]] = src[k];
                    offset += 16u;
                    i += 16u;
                }
                while (i < run)
                {
                    const uint32_t x = curX + i;
                    const uint32_t page = pageRow + (x >> 7u);
                    const uint32_t blockId = blockOff + blockRow[(x >> 4u) & 7u];
                    const uint32_t addr = ((page << 13u) + ((blockId >> 5u) << 13u) + (blockId & 0x1Fu) * 256u +
                                           static_cast<uint32_t>(colRow[x & 0x0Fu])) &
                                          kVramMask8;
                    vram[addr] = data[offset++];
                    ++i;
                }
                curX += run;
                if (curX >= maxX) { curX = dsax; ++curY; }
                left -= run;
            }
            activeTransferState.copiedPixels += pixels;
            break;
        }
        case GS_PSM_CT16:
        case GS_PSM_CT16S:
        case GS_PSM_Z16:
        case GS_PSM_Z16S:
        {
            const uint32_t pixels = std::min(remaining, sizeBytes / 2u);
            if (dpsm == GS_PSM_CT16)
            {
                const uint32_t blockOff = dbp & 0x1Fu;
                uint32_t left = pixels;
                while (left > 0u)
                {
                    const uint32_t pageRow = (dbp >> 5u) + (curY >> 6u) * dbw;
                    const uint32_t colOff = ((curY >> 1u) & 3u) * 64u;
                    const uint8_t *blockRow = GSPSMCT16::blockTable16[(curY >> 3u) & 7u];
                    const uint8_t *colRow = GSPSMCT16::columnTable16[curY & 1u];
                    const uint32_t run = std::min(left, maxX - curX);
                    uint32_t i = 0u;
                    while (i < run && ((curX + i) & 15u) != 0u)
                    {
                        const uint32_t x = curX + i;
                        const uint32_t page = pageRow + (x >> 6u);
                        const uint32_t blockId = blockOff + blockRow[(x >> 4u) & 3u];
                        const uint32_t addr = ((page << 13u) + ((blockId >> 5u) << 13u) + (blockId & 0x1Fu) * 256u +
                                               colOff + static_cast<uint32_t>(colRow[x & 0x0Fu]) * 2u) &
                                              kVramMask16;
                        std::memcpy(vram + addr, data + offset, 2u);
                        offset += 2u;
                        ++i;
                    }
                    while (i + 16u <= run)
                    {
                        const uint32_t x = curX + i;
                        const uint32_t page = pageRow + (x >> 6u);
                        const uint32_t blockId = blockOff + blockRow[(x >> 4u) & 3u];
                        const uint32_t blockBase = ((page << 13u) + ((blockId >> 5u) << 13u) + (blockId & 0x1Fu) * 256u + colOff) & kVramMask16;
                        uint8_t *blk = vram + blockBase;
                        const uint8_t *src = data + offset;
                        for (uint32_t k = 0u; k < 16u; ++k)
                            std::memcpy(blk + static_cast<uint32_t>(colRow[k]) * 2u, src + k * 2u, 2u);
                        offset += 32u;
                        i += 16u;
                    }
                    while (i < run)
                    {
                        const uint32_t x = curX + i;
                        const uint32_t page = pageRow + (x >> 6u);
                        const uint32_t blockId = blockOff + blockRow[(x >> 4u) & 3u];
                        const uint32_t addr = ((page << 13u) + ((blockId >> 5u) << 13u) + (blockId & 0x1Fu) * 256u +
                                               colOff + static_cast<uint32_t>(colRow[x & 0x0Fu]) * 2u) &
                                              kVramMask16;
                        std::memcpy(vram + addr, data + offset, 2u);
                        offset += 2u;
                        ++i;
                    }
                    curX += run;
                    if (curX >= maxX) { curX = dsax; ++curY; }
                    left -= run;
                }
            }
            else
            {
                for (uint32_t p = 0u; p < pixels; ++p)
                {
                    uint16_t v;
                    std::memcpy(&v, data + offset, 2u);
                    offset += 2u;
                    WriteVramPixel(dpsm, dbp, dbw, curX, curY, v);
                    stepXY();
                }
            }
            activeTransferState.copiedPixels += pixels;
            break;
        }
        case GS_PSM_T4:
        {
            const uint32_t pagesPerRow = std::max<uint32_t>(1u, dbw >> 1u);
            uint32_t done = 0u;
            auto makeT4Row = [&](uint32_t y)
            {
                return std::tuple<uint32_t, const uint8_t *, const uint16_t *>(
                    (dbp >> 5u) + (y >> 7u) * pagesPerRow,
                    GSPSMT4::blockTable4[(y >> 4u) & 7u],
                    GSPSMT4::columnTable4[y & 0x0Fu]);
            };
            auto [pRow, bRow, cRow] = makeT4Row(curY);
            const uint32_t blockOff = dbp & 0x1Fu;
            auto writeNibble = [&](uint8_t val)
            {
                const uint32_t page = pRow + (curX >> 7u);
                const uint32_t blockId = blockOff + bRow[(curX >> 5u) & 3u];
                const uint32_t na = (page << 14u) + ((blockId >> 5u) << 14u) + (blockId & 0x1Fu) * 512u +
                                    static_cast<uint32_t>(cRow[curX & 0x1Fu]);
                const uint32_t ba = (na >> 1u) & kVramMask8;
                const uint32_t sh = (na & 1u) * 4u;
                vram[ba] = static_cast<uint8_t>((vram[ba] & ~(0x0Fu << sh)) | (val << sh));
                if (++curX >= maxX)
                {
                    curX = dsax;
                    ++curY;
                    std::tie(pRow, bRow, cRow) = makeT4Row(curY);
                }
                ++done;
            };
            for (uint32_t p = 0u; p < sizeBytes && done < remaining; ++p)
            {
                const uint8_t packed = data[offset++];
                writeNibble(packed & 0x0Fu);
                if (done < remaining)
                    writeNibble((packed >> 4u) & 0x0Fu);
            }
            activeTransferState.copiedPixels += done;
            break;
        }
        case GS_PSM_T4HL:
        case GS_PSM_T4HH:
        {
            uint32_t done = 0u;
            for (uint32_t p = 0u; p < sizeBytes && done < remaining; ++p)
            {
                const uint8_t packed = data[offset++];
                WriteVramPixel(dpsm, dbp, dbw, curX, curY, packed & 0x0Fu);
                stepXY();
                ++done;
                if (done < remaining)
                {
                    WriteVramPixel(dpsm, dbp, dbw, curX, curY, (packed >> 4u) & 0x0Fu);
                    stepXY();
                    ++done;
                }
            }
            activeTransferState.copiedPixels += done;
            break;
        }
        case GS_PSM_CT24:
        case GS_PSM_Z24:
        {
            const uint32_t pixels = std::min(remaining, sizeBytes / 3u);
            for (uint32_t p = 0u; p < pixels; ++p)
            {
                const uint32_t v = static_cast<uint32_t>(data[offset]) |
                                   (static_cast<uint32_t>(data[offset + 1u]) << 8u) |
                                   (static_cast<uint32_t>(data[offset + 2u]) << 16u);
                offset += 3u;
                WriteVramPixel(dpsm, dbp, dbw, curX, curY, v);
                stepXY();
            }
            activeTransferState.copiedPixels += pixels;
            break;
        }
        case GS_PSM_T8H:
        {
            const uint32_t pixels = std::min(remaining, sizeBytes);
            for (uint32_t p = 0u; p < pixels; ++p)
            {
                GSMem::WriteP8H(vram, dbp, dbw, curX, curY, data[offset++]);
                stepXY();
            }
            activeTransferState.copiedPixels += pixels;
            break;
        }
        default:
            break;
        }

        pendingUploadDirty.active = true;
        pendingUploadDirty.dbp = dbp;
        pendingUploadDirty.dbw = dbw;
        pendingUploadDirty.dpsm = dpsm;
        pendingUploadDirty.dsax = activeTransfer.trxpos.dsax;
        pendingUploadDirty.dsay = activeTransfer.trxpos.dsay;
        pendingUploadDirty.rrw = static_cast<uint16_t>(rrw);
        pendingUploadDirty.rrh = static_cast<uint16_t>(rrh);

        if (activeTransferState.copiedPixels >= activeTransferState.totalPixels)
        {
            FlushPendingUploadTransferDirty();
            if (dedupEligible)
            {
                UploadContentCacheEntry &ce = uploadContentCache[dedupSlot];
                ce.dbp = dbp;
                ce.dbw = dbw;
                ce.dpsm = dpsm;
                ce.dsax = static_cast<uint16_t>(dsax);
                ce.dsay = static_cast<uint16_t>(dsay);
                ce.rrw = static_cast<uint16_t>(rrw);
                ce.rrh = static_cast<uint16_t>(rrh);
                ce.usedBytes = dedupUsedBytes;
                ce.payloadHash = dedupHash;
                ce.maxPageGen = MaxPageGen(dedupStartPage, dedupPages);
                ce.valid = true;
            }
            activeTransferState.direction = 3u;
            activeTransferState.totalPixels = 0u;
        }
        else
        {
            activeTransferState.x = curX;
            activeTransferState.y = curY;
        }
    }

    // -------------------------------------------------------------------------
    // OpenGL Initialization & Resource Managers (Render Thread)
    // -------------------------------------------------------------------------

    bool EnsureGlInitialized()
    {
        if (glInitialized.load(std::memory_order_acquire))
            return true;
        if (!glCreateProgram || !glGenFramebuffers || !glGenVertexArrays)
            return false;

        const GLuint gsVs = compileShader(GL_VERTEX_SHADER, kGsVertexShader, "gs_vs");
        const GLuint gsVu1Vs = compileShader(GL_VERTEX_SHADER, kGsVu1VertexShader, "gs_vu1_vs");
        const GLuint gsFs = compileShader(GL_FRAGMENT_SHADER, kGsFragmentShader, "gs_fs");
        if (!gsVs || !gsVu1Vs || !gsFs)
            return false;

        auto linkGsProgram = [&](GLuint vsShader, const char *label) -> GLuint
        {
            const GLuint prog = glCreateProgram();
            glAttachShader(prog, vsShader);
            glAttachShader(prog, gsFs);
            if (glBindFragDataLocationIndexed)
            {
                glBindFragDataLocationIndexed(prog, 0, 0, "fragColor");
                glBindFragDataLocationIndexed(prog, 0, 1, "fragAlpha");
            }
            glLinkProgram(prog);
            GLint progLinked = 0;
            glGetProgramiv(prog, GL_LINK_STATUS, &progLinked);
            if (!progLinked)
            {
                char log[1024]{};
                glGetProgramInfoLog(prog, sizeof(log) - 1, nullptr, log);
                std::fprintf(stderr, "[gs_gl] %s link error: %s\n", label, log);
                glDeleteProgram(prog);
                return 0u;
            }
            return prog;
        };

        gsProgram = linkGsProgram(gsVs, "gsProgram");
        gsVu1Program = linkGsProgram(gsVu1Vs, "gsVu1Program");
        glDeleteShader(gsVs);
        glDeleteShader(gsVu1Vs);
        glDeleteShader(gsFs);
        if (!gsProgram || !gsVu1Program)
            return false;

        // High-quality vehicle Pass-2 reflection shader program (optional, MSAE_HQ_REFLECTIONS)
        {
            const GLuint reflVs = compileShader(GL_VERTEX_SHADER, kGsVu1ReflVertexShader, "gs_vu1_refl_vs");
            const GLuint reflFs = compileShader(GL_FRAGMENT_SHADER, kGsVu1ReflFragmentShader, "gs_vu1_refl_fs");
            if (reflVs && reflFs)
            {
                const GLuint prog = glCreateProgram();
                glAttachShader(prog, reflVs);
                glAttachShader(prog, reflFs);
                if (glBindFragDataLocationIndexed)
                {
                    glBindFragDataLocationIndexed(prog, 0, 0, "fragColor");
                    glBindFragDataLocationIndexed(prog, 0, 1, "fragAlpha");
                }
                glLinkProgram(prog);
                GLint ok = 0;
                glGetProgramiv(prog, GL_LINK_STATUS, &ok);
                if (ok)
                {
                    gsVu1ReflProgram = prog;
                }
                else
                {
                    char log[1024]{};
                    glGetProgramInfoLog(prog, sizeof(log) - 1, nullptr, log);
                    std::fprintf(stderr, "[gs_gl] gsVu1ReflProgram link error: %s\n", log);
                    glDeleteProgram(prog);
                }
            }
            if (reflVs) glDeleteShader(reflVs);
            if (reflFs) glDeleteShader(reflFs);
        }

        // Shadow depth & deferred shadow receiver programs + 2048x2048 shadow map FBO
        {
            const GLuint sdVs = compileShader(GL_VERTEX_SHADER, kShadowDepthVertexShader, "shadow_depth_vs");
            const GLuint sdFs = compileShader(GL_FRAGMENT_SHADER, kShadowDepthFragmentShader, "shadow_depth_fs");
            const GLuint srVs = compileShader(GL_VERTEX_SHADER, kShadowReceiveVertexShader, "shadow_recv_vs");
            const GLuint srFs = compileShader(GL_FRAGMENT_SHADER, kShadowReceiveFragmentShader, "shadow_recv_fs");
            auto linkSimple = [&](GLuint vs, GLuint fs, const char *name) -> GLuint
            {
                if (!vs || !fs)
                    return 0u;
                GLuint p = glCreateProgram();
                glAttachShader(p, vs);
                glAttachShader(p, fs);
                glLinkProgram(p);
                GLint ok = GL_FALSE;
                glGetProgramiv(p, GL_LINK_STATUS, &ok);
                if (!ok)
                {
                    char log[1024]{};
                    glGetProgramInfoLog(p, sizeof(log), nullptr, log);
                    std::fprintf(stderr, "[gs_gl] %s link error: %s\n", name, log);
                    glDeleteProgram(p);
                    return 0u;
                }
                return p;
            };
            shadowDepthProgram = linkSimple(sdVs, sdFs, "shadowDepthProgram");
            shadowReceiveProgram = linkSimple(srVs, srFs, "shadowReceiveProgram");
            if (sdVs) glDeleteShader(sdVs);
            if (sdFs) glDeleteShader(sdFs);
            if (srVs) glDeleteShader(srVs);
            if (srFs) glDeleteShader(srFs);

            if (shadowDepthProgram)
            {
                locShadowLightVp = glGetUniformLocation(shadowDepthProgram, "uLightVp");
            }
            if (shadowReceiveProgram)
            {
                locShadowRecvSceneDepth = glGetUniformLocation(shadowReceiveProgram, "uSceneDepth");
                locShadowRecvMap = glGetUniformLocation(shadowReceiveProgram, "uShadowMap");
                locShadowRecvInvVp = glGetUniformLocation(shadowReceiveProgram, "uInvVp");
                locShadowRecvLightVp = glGetUniformLocation(shadowReceiveProgram, "uLightVp");
                locShadowRecvFbSize = glGetUniformLocation(shadowReceiveProgram, "uFbSize");
                locShadowRecvOfxy = glGetUniformLocation(shadowReceiveProgram, "uOfxy");
                locShadowRecvZMax = glGetUniformLocation(shadowReceiveProgram, "uZMax");
                locShadowRecvIsXyzf2 = glGetUniformLocation(shadowReceiveProgram, "uIsXyzf2");
                locShadowRecvSunDir = glGetUniformLocation(shadowReceiveProgram, "uSunDir");
                locShadowRecvAmbientRgb = glGetUniformLocation(shadowReceiveProgram, "uAmbientRgb");
                locShadowRecvStrength = glGetUniformLocation(shadowReceiveProgram, "uShadowStrength");
                locShadowRecvTexelSize = glGetUniformLocation(shadowReceiveProgram, "uShadowTexelSize");
            }
            if (const char *srEnv = std::getenv("MSAE_SHADOW_RES"))
            {
                const int sr = std::atoi(srEnv);
                if (sr == 1024 || sr == 2048 || sr == 4096)
                    shadowMapRes = static_cast<uint32_t>(sr);
            }
            if (const char *wcEnv = std::getenv("MSAE_SHADOW_WORLD"))
            {
                shadowWorldCastersEnabled = (wcEnv[0] != '\0' && wcEnv[0] != '0');
            }
            glGenTextures(1, &shadowMapTex);
            glBindTexture(GL_TEXTURE_2D, shadowMapTex);
            glTexImage2D(GL_TEXTURE_2D, 0, GL_DEPTH_COMPONENT32F,
                         static_cast<GLsizei>(shadowMapRes), static_cast<GLsizei>(shadowMapRes),
                         0, GL_DEPTH_COMPONENT, GL_FLOAT, nullptr);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_BORDER);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_BORDER);
            const float border[4] = {1.0f, 1.0f, 1.0f, 1.0f};
            glTexParameterfv(GL_TEXTURE_2D, GL_TEXTURE_BORDER_COLOR, border);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_COMPARE_MODE, GL_COMPARE_REF_TO_TEXTURE);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_COMPARE_FUNC, GL_LEQUAL);
            glBindTexture(GL_TEXTURE_2D, 0u);

            glGenFramebuffers(1, &shadowMapFbo);
            glBindFramebuffer(GL_FRAMEBUFFER, shadowMapFbo);
            glFramebufferTexture2D(GL_FRAMEBUFFER, GL_DEPTH_ATTACHMENT, GL_TEXTURE_2D, shadowMapTex, 0);
            glDrawBuffer(GL_NONE);
            glReadBuffer(GL_NONE);
            glBindFramebuffer(GL_FRAMEBUFFER, 0u);

            glGenFramebuffers(1, &shadowReceiveFbo);

            glGenVertexArrays(1, &shadowVao);
            glGenBuffers(1, &shadowVbo);
            glGenBuffers(1, &shadowEbo);
            glBindVertexArray(shadowVao);
            glBindBuffer(GL_ARRAY_BUFFER, shadowVbo);
            glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, shadowEbo);
            glEnableVertexAttribArray(0);
            glVertexAttribPointer(0, 3, GL_FLOAT, GL_FALSE, 3 * sizeof(float), nullptr);
            glBindVertexArray(0u);
            glBindBuffer(GL_ARRAY_BUFFER, 0u);
        }

        GLint linked = GL_TRUE;
        locTexIdx = glGetUniformLocation(gsProgram, "uTexIdx");
        locClut = glGetUniformLocation(gsProgram, "uClut");
        locTexColor = glGetUniformLocation(gsProgram, "uTexColor");
        locDateCopy = glGetUniformLocation(gsProgram, "uDateCopy");
        locAteDiscardMode = glGetUniformLocation(gsProgram, "uAteDiscardMode");

        locVu1TexIdx = glGetUniformLocation(gsVu1Program, "uTexIdx");
        locVu1Clut = glGetUniformLocation(gsVu1Program, "uClut");
        locVu1TexColor = glGetUniformLocation(gsVu1Program, "uTexColor");
        locVu1DateCopy = glGetUniformLocation(gsVu1Program, "uDateCopy");
        locVu1AteDiscardMode = glGetUniformLocation(gsVu1Program, "uAteDiscardMode");

        if (gsVu1ReflProgram)
        {
            locVu1ReflTexIdx = glGetUniformLocation(gsVu1ReflProgram, "uTexIdx");
            locVu1ReflClut = glGetUniformLocation(gsVu1ReflProgram, "uClut");
            locVu1ReflTexColor = glGetUniformLocation(gsVu1ReflProgram, "uTexColor");
            locVu1ReflDateCopy = glGetUniformLocation(gsVu1ReflProgram, "uDateCopy");
            locVu1ReflAteDiscardMode = glGetUniformLocation(gsVu1ReflProgram, "uAteDiscardMode");
            locVu1ReflSunDir = glGetUniformLocation(gsVu1ReflProgram, "uSunDir");
            locVu1ReflAmbientRgb = glGetUniformLocation(gsVu1ReflProgram, "uAmbientRgb");
        }

        if (glGetUniformBlockIndex && glUniformBlockBinding)
        {
            const GLuint gsBlock0 = glGetUniformBlockIndex(gsProgram, "GsStateBlock");
            if (gsBlock0 != GL_INVALID_INDEX)
                glUniformBlockBinding(gsProgram, gsBlock0, 0u);
            const GLuint gsBlock1 = glGetUniformBlockIndex(gsVu1Program, "GsStateBlock");
            if (gsBlock1 != GL_INVALID_INDEX)
                glUniformBlockBinding(gsVu1Program, gsBlock1, 0u);
            const GLuint vu1Block = glGetUniformBlockIndex(gsVu1Program, "Vu1BatchBlock");
            if (vu1Block != GL_INVALID_INDEX)
                glUniformBlockBinding(gsVu1Program, vu1Block, 1u);
            if (gsVu1ReflProgram)
            {
                const GLuint gsBlock2 = glGetUniformBlockIndex(gsVu1ReflProgram, "GsStateBlock");
                if (gsBlock2 != GL_INVALID_INDEX)
                    glUniformBlockBinding(gsVu1ReflProgram, gsBlock2, 0u);
                const GLuint vu1ReflBlock = glGetUniformBlockIndex(gsVu1ReflProgram, "Vu1BatchBlock");
                if (vu1ReflBlock != GL_INVALID_INDEX)
                    glUniformBlockBinding(gsVu1ReflProgram, vu1ReflBlock, 1u);
            }
        }

        auto parseBoolEnvLocal = [](const char *name, bool defaultVal) -> bool
        {
            const char *val = std::getenv(name);
            if (!val || val[0] == '\0')
                return defaultVal;
            if (val[0] == '0' && val[1] == '\0')
                return false;
            if (val[0] == '1' && val[1] == '\0')
                return true;
            if (std::strcmp(val, "false") == 0 || std::strcmp(val, "FALSE") == 0 ||
                std::strcmp(val, "off") == 0 || std::strcmp(val, "OFF") == 0)
                return false;
            if (std::strcmp(val, "true") == 0 || std::strcmp(val, "TRUE") == 0 ||
                std::strcmp(val, "on") == 0 || std::strcmp(val, "ON") == 0)
                return true;
            return std::atoi(val) != 0;
        };

        const bool diffActive = parseBoolEnvLocal("MSAE_DECOMP_DIFF", false);
        const bool gfxEnhActive = !diffActive && parseBoolEnvLocal("MSAE_GFX_ENHANCE", false);

        maxGpuAniso = 1.0f;
        glGetFloatv(kGlMaxTextureMaxAnisotropyExt, &maxGpuAniso);
        while (glGetError() != GL_NO_ERROR) {}
        if (!std::isfinite(maxGpuAniso) || maxGpuAniso < 1.0f)
            maxGpuAniso = 1.0f;

        anisoLevel = [&]() -> int
        {
            if (diffActive)
                return 1;
            int level = gfxEnhActive ? 16 : 1;
            if (const char *env = std::getenv("MSAE_ANISO"))
            {
                if (env[0] != '\0')
                {
                    char *end = nullptr;
                    const long parsed = std::strtol(env, &end, 10);
                    if (end != env)
                        level = std::max(1, std::min(16, static_cast<int>(parsed)));
                }
            }
            return std::min(level, static_cast<int>(maxGpuAniso));
        }();

        hwTexCacheEnabled = !diffActive && parseBoolEnvLocal("MSAE_HW_TEX_CACHE", gfxEnhActive || anisoLevel > 1);
        asyncReadbackEnabled = !diffActive && parseBoolEnvLocal("MSAE_ASYNC_READBACK", gfxEnhActive);
        uboStateEnabled = parseBoolEnvLocal("MSAE_GL_UBO_STATE", glBindBufferRange != nullptr && glUniformBlockBinding != nullptr && glGetUniformBlockIndex != nullptr);
        multiDrawEnabled = parseBoolEnvLocal("MSAE_GL_MULTIDRAW", glMultiDrawArrays != nullptr && (glMultiDrawElementsBaseVertex != nullptr || glMultiDrawElements != nullptr));
        directStripEnabled = parseBoolEnvLocal("MSAE_DIRECT_STRIP", glPrimitiveRestartIndex != nullptr);

        GLint uboAlign = 256;
        glGetIntegerv(GL_UNIFORM_BUFFER_OFFSET_ALIGNMENT, &uboAlign);
        while (glGetError() != GL_NO_ERROR) {}
        const size_t alignSz = std::max<size_t>(16u, static_cast<size_t>(uboAlign));
        auto alignUpSz = [alignSz](size_t sz) -> size_t
        {
            return ((sz + alignSz - 1u) / alignSz) * alignSz;
        };
        stateUboStride = alignUpSz(sizeof(GsStateUbo));
        vu1BatchUboStride = alignUpSz(static_cast<size_t>(kGpuVu1MaxBatches) * sizeof(Vu1BatchData));

        glUseProgram(gsProgram);
        glUniform1i(locTexIdx, 0);
        glUniform1i(locClut, 1);
        glUniform1i(locTexColor, 2);
        glUniform1i(locDateCopy, 3);
        glUniform1i(locAteDiscardMode, 0);

        glUseProgram(gsVu1Program);
        glUniform1i(locVu1TexIdx, 0);
        glUniform1i(locVu1Clut, 1);
        glUniform1i(locVu1TexColor, 2);
        glUniform1i(locVu1DateCopy, 3);
        glUniform1i(locVu1AteDiscardMode, 0);

        if (gsVu1ReflProgram)
        {
            glUseProgram(gsVu1ReflProgram);
            glUniform1i(locVu1ReflTexIdx, 0);
            glUniform1i(locVu1ReflClut, 1);
            glUniform1i(locVu1ReflTexColor, 2);
            glUniform1i(locVu1ReflDateCopy, 3);
            glUniform1i(locVu1ReflAteDiscardMode, 0);
            glUniform3f(locVu1ReflSunDir, 0.35f, -0.82f, 0.45f);
            glUniform3f(locVu1ReflAmbientRgb, 0.28f, 0.34f, 0.44f);
        }

        if (resScale > 1u || msae_perf::enabled())
            std::fprintf(stderr, "[gs_gl] resScale=%ux\n", resScale);
        if (anisoLevel > 1)
            std::fprintf(stderr, "[gs_gl] aniso=%dx\n", anisoLevel);
        if (hwTexCacheEnabled)
            std::fprintf(stderr, "[gs_gl] hwTexCache=on (maxAniso=%.0fx)\n", maxGpuAniso);
        initTextureReplacements(parseBoolEnvLocal("MSAE_TEX_REPLACE", true));
        if (asyncReadbackEnabled)
            std::fprintf(stderr, "[gs_gl] asyncReadback=on\n");
        if (msae_perf::enabled())
            std::fprintf(stderr, "[gs_gl] uboState=%d multiDraw=%d directStrip=%d uboAlign=%zu\n",
                         uboStateEnabled ? 1 : 0, multiDrawEnabled ? 1 : 0, directStripEnabled ? 1 : 0, alignSz);

        const GLuint pVs = compileShader(GL_VERTEX_SHADER, kPresentVertexShader, "present_vs");
        const GLuint pFs = compileShader(GL_FRAGMENT_SHADER, kPresentFragmentShader, "present_fs");
        if (!pVs || !pFs)
            return false;

        presentProgram = glCreateProgram();
        glAttachShader(presentProgram, pVs);
        glAttachShader(presentProgram, pFs);
        glLinkProgram(presentProgram);
        glDeleteShader(pVs);
        glDeleteShader(pFs);
        glGetProgramiv(presentProgram, GL_LINK_STATUS, &linked);
        if (!linked)
            return false;

        pLocCrt1 = glGetUniformLocation(presentProgram, "uCrt1");
        pLocCrt2 = glGetUniformLocation(presentProgram, "uCrt2");
        pLocScale1 = glGetUniformLocation(presentProgram, "uScale1");
        pLocOffset1 = glGetUniformLocation(presentProgram, "uOffset1");
        pLocScale2 = glGetUniformLocation(presentProgram, "uScale2");
        pLocOffset2 = glGetUniformLocation(presentProgram, "uOffset2");
        pLocDualCrt = glGetUniformLocation(presentProgram, "uDualCrt");
        pLocSlbg = glGetUniformLocation(presentProgram, "uSlbg");
        pLocMmod = glGetUniformLocation(presentProgram, "uMmod");
        pLocAlp = glGetUniformLocation(presentProgram, "uAlp");
        pLocBgColor = glGetUniformLocation(presentProgram, "uBgColor");
        pLocFieldMode = glGetUniformLocation(presentProgram, "uFieldMode");
        pLocOddField = glGetUniformLocation(presentProgram, "uOddField");
        pLocDispHeight = glGetUniformLocation(presentProgram, "uDispHeight");

        glUseProgram(presentProgram);
        glUniform1i(pLocCrt1, 0);
        glUniform1i(pLocCrt2, 1);

        postProcess.init();

        auto allocPersistentBuf = [&](GLenum target, size_t sizeBytes, GLenum fallbackUsage, GLuint &outBuf, uint8_t *&outPtr)
        {
            glGenBuffers(1, &outBuf);
            glBindBuffer(target, outBuf);
            outPtr = nullptr;
            if (glBufferStorage)
            {
                const GLbitfield flags = GL_MAP_WRITE_BIT | GL_MAP_PERSISTENT_BIT | GL_MAP_COHERENT_BIT;
                glBufferStorage(target, static_cast<GLsizeiptr>(sizeBytes), nullptr, flags);
                outPtr = static_cast<uint8_t *>(glMapBufferRange(target, 0, static_cast<GLsizeiptr>(sizeBytes), flags));
            }
            if (!outPtr)
            {
                glBufferData(target, static_cast<GLsizeiptr>(sizeBytes), nullptr, fallbackUsage);
            }
        };

        allocPersistentBuf(GL_ELEMENT_ARRAY_BUFFER, kGpuEboBytes, GL_STREAM_DRAW, ebo, eboPersistentPtr);
        eboCursor = 0u;
        allocPersistentBuf(GL_UNIFORM_BUFFER, kGpuStateUboBytes, GL_STREAM_DRAW, stateUbo, stateUboPersistentPtr);
        stateUboCursor = 0u;
        allocPersistentBuf(GL_UNIFORM_BUFFER, kGpuVu1BatchUboBytes, GL_STREAM_DRAW, vu1BatchUbo, vu1BatchUboPersistentPtr);
        vu1BatchUboCursor = 0u;
        glBindBuffer(GL_UNIFORM_BUFFER, 0);

        glGenVertexArrays(1, &vao);
        glBindVertexArray(vao);
        allocPersistentBuf(GL_ARRAY_BUFFER, kGpuVboBytes, GL_STREAM_DRAW, vbo, vboPersistentPtr);
        vboCursor = 0u;
        glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, ebo);

        glEnableVertexAttribArray(0);
        glVertexAttribPointer(0, 3, GL_FLOAT, GL_FALSE, sizeof(GlVertex), reinterpret_cast<void *>(offsetof(GlVertex, x)));
        glEnableVertexAttribArray(1);
        glVertexAttribPointer(1, 3, GL_FLOAT, GL_FALSE, sizeof(GlVertex), reinterpret_cast<void *>(offsetof(GlVertex, s)));
        glEnableVertexAttribArray(2);
        glVertexAttribPointer(2, 4, GL_UNSIGNED_BYTE, GL_TRUE, sizeof(GlVertex), reinterpret_cast<void *>(offsetof(GlVertex, r)));
        glEnableVertexAttribArray(3);
        glVertexAttribPointer(3, 1, GL_UNSIGNED_BYTE, GL_TRUE, sizeof(GlVertex), reinterpret_cast<void *>(offsetof(GlVertex, fog)));

        glGenVertexArrays(1, &vu1Vao);
        glBindVertexArray(vu1Vao);
        allocPersistentBuf(GL_ARRAY_BUFFER, kGpuVu1VboBytes, GL_STREAM_DRAW, vu1Vbo, vu1VboPersistentPtr);
        vu1VboCursor = 0u;
        glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, ebo);

        glEnableVertexAttribArray(0);
        glVertexAttribPointer(0, 3, GL_FLOAT, GL_FALSE, sizeof(GpuVu1Vertex), reinterpret_cast<void *>(offsetof(GpuVu1Vertex, px)));
        glEnableVertexAttribArray(1);
        glVertexAttribPointer(1, 2, GL_FLOAT, GL_FALSE, sizeof(GpuVu1Vertex), reinterpret_cast<void *>(offsetof(GpuVu1Vertex, u)));
        glEnableVertexAttribArray(2);
        glVertexAttribPointer(2, 4, GL_UNSIGNED_BYTE, GL_TRUE, sizeof(GpuVu1Vertex), reinterpret_cast<void *>(offsetof(GpuVu1Vertex, r)));
        if (glVertexAttribIPointer)
        {
            glEnableVertexAttribArray(3);
            glVertexAttribIPointer(3, 1, GL_UNSIGNED_INT, sizeof(GpuVu1Vertex), reinterpret_cast<void *>(offsetof(GpuVu1Vertex, batchIndex)));
            glEnableVertexAttribArray(4);
            glVertexAttribIPointer(4, 1, GL_UNSIGNED_INT, sizeof(GpuVu1Vertex), reinterpret_cast<void *>(offsetof(GpuVu1Vertex, packedNormal)));
        }
        glBindVertexArray(0);

        if (glPrimitiveRestartIndex)
        {
            glEnable(GL_PRIMITIVE_RESTART);
            glPrimitiveRestartIndex(kPrimRestartIdx);
        }
        mdaFirst.reserve(1024u);
        mdaCount.reserve(1024u);
        mdeIndices.reserve(1024u);
        mdeBaseVertices.reserve(1024u);
        activeVu1UboOffset = UINT64_MAX;
        activeVu1UboUsed = 0u;
        hostRgbaTexCache.reserve(kHostRgbaTexCacheCapacity);
        hostRgbaTexIndex.reserve(kHostRgbaTexCacheCapacity);

        glGenVertexArrays(1, &emptyVao);

        const uint32_t whitePixel = 0xFFFFFFFFu;
        glGenTextures(1, &fallbackWhiteTex);
        glBindTexture(GL_TEXTURE_2D, fallbackWhiteTex);
        glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, 1, 1, 0, GL_RGBA, GL_UNSIGNED_BYTE, &whitePixel);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);

        const uint8_t zeroIdx = 0u;
        glGenTextures(1, &fallbackIdxTex);
        glBindTexture(GL_TEXTURE_2D, fallbackIdxTex);
        glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
        glTexImage2D(GL_TEXTURE_2D, 0, GL_R8UI, 1, 1, 0, GL_RED_INTEGER, GL_UNSIGNED_BYTE, &zeroIdx);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);

        std::array<uint32_t, 256> whiteClut{};
        whiteClut.fill(0xFFFFFFFFu);
        glGenTextures(1, &fallbackClutTex);
        glBindTexture(GL_TEXTURE_2D, fallbackClutTex);
        glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, 256, 1, 0, GL_RGBA, GL_UNSIGNED_BYTE, whiteClut.data());
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);

        glPixelStorei(GL_UNPACK_ALIGNMENT, 4);
        glBindVertexArray(0);
        glUseProgram(0);

        s_activeGlImpl = this;
        glInitialized.store(true, std::memory_order_release);
        return true;
    }

    // Copy a pixel rectangle out of the VRAM shadow into a live render-target texture.
    // Draws only ever land in GPU render targets, while the game can also place content
    // into framebuffer memory directly (`sceGsExecLoadImage` / FMV frames / CPU-written
    // buffers). Mirroring those writes into the render target keeps a single authoritative
    // copy per framebuffer, so presentation never has to fall back to a stale VRAM readback.
    bool UploadVramRectToColorTarget(FboEntry &entry, uint8_t psm, uint32_t basePtrBlock, uint32_t bw,
                                     uint32_t x0, uint32_t y0, uint32_t w, uint32_t h)
    {
        if (entry.colorTex == 0u || !vram || w == 0u || h == 0u)
            return false;
        if (entry.width <= x0 || entry.height <= y0)
            return false;
        const uint32_t pw = std::min<uint32_t>(w, entry.width - x0);
        const uint32_t ph = std::min<uint32_t>(h, entry.height - y0);
        if (pw == 0u || ph == 0u)
            return false;

        mirrorScratch.resize(static_cast<size_t>(pw) * ph * 4u);
        uint32_t *dst = reinterpret_cast<uint32_t *>(mirrorScratch.data());
        const uint32_t effBw = std::max<uint32_t>(bw, 1u);
        for (uint32_t y = 0u; y < ph; ++y)
        {
            for (uint32_t x = 0u; x < pw; ++x)
            {
                const uint32_t raw = ReadVramPixel(psm, basePtrBlock, effBw, x0 + x, y0 + y);
                if (psm == GS_PSM_CT32)
                    dst[static_cast<size_t>(y) * pw + x] = raw;
                else if (psm == GS_PSM_CT24)
                    dst[static_cast<size_t>(y) * pw + x] = raw | 0xFF000000u;
                else
                    dst[static_cast<size_t>(y) * pw + x] = Rgba5551ToRgba8888Expanded(static_cast<uint16_t>(raw));
            }
        }

        if (resScale <= 1u)
        {
            glActiveTexture(GL_TEXTURE4);
            glBindTexture(GL_TEXTURE_2D, entry.colorTex);
            glPixelStorei(GL_UNPACK_ALIGNMENT, 4);
            glTexSubImage2D(GL_TEXTURE_2D, 0, static_cast<GLint>(x0), static_cast<GLint>(y0),
                            static_cast<GLsizei>(pw), static_cast<GLsizei>(ph), GL_RGBA, GL_UNSIGNED_BYTE, dst);
        }
        else
        {
            if (mirrorUploadTex == 0u || mirrorUploadW < pw || mirrorUploadH < ph)
            {
                if (mirrorUploadTex != 0u)
                {
                    glDeleteTextures(1, &mirrorUploadTex);
                    mirrorUploadTex = 0u;
                }
                glGenTextures(1, &mirrorUploadTex);
                mirrorUploadW = std::max(mirrorUploadW, pw);
                mirrorUploadH = std::max(mirrorUploadH, ph);
                glActiveTexture(GL_TEXTURE4);
                glBindTexture(GL_TEXTURE_2D, mirrorUploadTex);
                allocTex2DStorage(GL_RGBA8, 1, static_cast<GLsizei>(mirrorUploadW), static_cast<GLsizei>(mirrorUploadH),
                                  GL_RGBA, GL_UNSIGNED_BYTE);
                glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
                glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
                glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
                glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
            }
            glActiveTexture(GL_TEXTURE4);
            glBindTexture(GL_TEXTURE_2D, mirrorUploadTex);
            glPixelStorei(GL_UNPACK_ALIGNMENT, 4);
            glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, static_cast<GLsizei>(pw), static_cast<GLsizei>(ph),
                            GL_RGBA, GL_UNSIGNED_BYTE, dst);

            if (mirrorReadFbo == 0u)
                glGenFramebuffers(1, &mirrorReadFbo);
            if (mirrorDrawFbo == 0u)
                glGenFramebuffers(1, &mirrorDrawFbo);

            glDisable(GL_SCISSOR_TEST);
            glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);

            glBindFramebuffer(GL_READ_FRAMEBUFFER, mirrorReadFbo);
            if (mirrorReadFboTex != mirrorUploadTex)
            {
                glFramebufferTexture2D(GL_READ_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, mirrorUploadTex, 0);
                mirrorReadFboTex = mirrorUploadTex;
            }
            glBindFramebuffer(GL_DRAW_FRAMEBUFFER, mirrorDrawFbo);
            if (mirrorDrawFboTex != entry.colorTex)
            {
                glFramebufferTexture2D(GL_DRAW_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, entry.colorTex, 0);
                mirrorDrawFboTex = entry.colorTex;
            }
            glBlitFramebuffer(0, 0, static_cast<GLint>(pw), static_cast<GLint>(ph),
                              static_cast<GLint>(x0 * resScale), static_cast<GLint>(y0 * resScale),
                              static_cast<GLint>((x0 + pw) * resScale), static_cast<GLint>((y0 + ph) * resScale),
                              GL_COLOR_BUFFER_BIT, GL_LINEAR);

            const bool haveTarget = rtStateCache.initialized && rtStateCache.boundFbo != 0u;
            glBindFramebuffer(GL_FRAMEBUFFER, haveTarget ? rtStateCache.boundFbo : 0u);
            if (haveTarget)
            {
                glEnable(GL_SCISSOR_TEST);
                rtStateCache.scissorTestEnabled = 1;
                rtStateCache.colorMaskBits = 0x0Fu;
            }
            else
            {
                rtStateCache.scissorTestEnabled = 0;
                rtStateCache.colorMaskBits = 0xFFu;
            }
        }
        ++dgMirrorCalls;
        dgMirrorPixels += static_cast<uint64_t>(pw) * ph;
        return true;
    }

    static uint8_t canonicalColorPsm(uint8_t psm) noexcept
    {
        if (psm == GS_PSM_CT24)
            return GS_PSM_CT32;
        if (psm == GS_PSM_CT16S)
            return GS_PSM_CT16;
        return psm;
    }

    static bool areColorFormatsCompatible(uint8_t a, uint8_t b) noexcept
    {
        return canonicalColorPsm(a) == canonicalColorPsm(b);
    }

    static bool pageSpansOverlap(uint32_t s1, uint32_t c1, uint32_t s2, uint32_t c2) noexcept
    {
        if (c1 >= kPageCount || c2 >= kPageCount)
            return true;
        auto segOverlap = [](uint32_t a0, uint32_t a1, uint32_t b0, uint32_t b1) noexcept -> bool
        {
            return a0 < b1 && b0 < a1;
        };
        const uint32_t a1 = std::min(s1 + c1, kPageCount);
        const uint32_t aWrap = (s1 + c1 > kPageCount) ? (s1 + c1 - kPageCount) : 0u;
        const uint32_t b1 = std::min(s2 + c2, kPageCount);
        const uint32_t bWrap = (s2 + c2 > kPageCount) ? (s2 + c2 - kPageCount) : 0u;
        if (segOverlap(s1, a1, s2, b1))
            return true;
        if (aWrap > 0u && segOverlap(0u, aWrap, s2, b1))
            return true;
        if (bWrap > 0u && segOverlap(s1, a1, 0u, bWrap))
            return true;
        return (aWrap > 0u && bWrap > 0u);
    }

    // Upload the accumulated pending-mirror rect of a color target with a
    // row-hoisted CT32 unswizzle (the per-pixel ReadVramPixel path costs ~10x).
    void flushPendingMirror(const FboKey &k, FboEntry &entry)
    {
        if (!entry.pendingMirror)
            return;
        entry.pendingMirror = false;
        const uint8_t pmPsm = entry.pmPsm;
        const uint32_t x0 = entry.pmX0;
        const uint32_t y0 = entry.pmY0;
        const uint32_t w = entry.pmX1 > entry.pmX0 ? entry.pmX1 - entry.pmX0 : 0u;
        const uint32_t h = entry.pmY1 > entry.pmY0 ? entry.pmY1 - entry.pmY0 : 0u;
        entry.pmX0 = entry.pmY0 = entry.pmX1 = entry.pmY1 = 0u;
        if (!entry.colorTex || !vram || w == 0u || h == 0u)
            return;
        if (entry.width <= x0 || entry.height <= y0)
            return;
        const uint32_t pw = std::min<uint32_t>(w, entry.width - x0);
        const uint32_t ph = std::min<uint32_t>(h, entry.height - y0);
        if (pw == 0u || ph == 0u)
            return;

        const uint32_t block = framePageBaseToBlock(k.fbp);
        const uint32_t effBw = std::max<uint32_t>(k.fbw, 1u);
        if (pmPsm != GS_PSM_CT32 && pmPsm != GS_PSM_CT24 && pmPsm != GS_PSM_CT16 && pmPsm != GS_PSM_CT16S)
        {
            UploadVramRectToColorTarget(entry, pmPsm, block, effBw, x0, y0, pw, ph);
            return;
        }

        mirrorScratch.resize(static_cast<size_t>(pw) * ph * 4u);
        uint32_t *dst = reinterpret_cast<uint32_t *>(mirrorScratch.data());
        const uint32_t blockOff = block & 0x1Fu;
        if (pmPsm == GS_PSM_CT32 || pmPsm == GS_PSM_CT24)
        {
            const uint32_t alphaOr = (pmPsm == GS_PSM_CT24) ? 0xFF000000u : 0u;
            for (uint32_t y = 0u; y < ph; ++y)
            {
                const uint32_t pageRow = (block >> 5u) + ((y0 + y) >> 5u) * effBw;
                const uint8_t *blockRow = GSPSMCT32::blockTable32[((y0 + y) >> 3u) & 3u];
                const uint8_t *colRow = GSPSMCT32::columnTable32[(y0 + y) & 7u];
                uint32_t *dstRow = dst + static_cast<size_t>(y) * pw;
                uint32_t i = 0u;
                while (i < pw && ((x0 + i) & 7u) != 0u)
                {
                    const uint32_t x = x0 + i;
                    const uint32_t page = pageRow + (x >> 6u);
                    const uint32_t blockId = blockOff + blockRow[(x >> 3u) & 7u];
                    const uint32_t addr = ((page << 13u) + ((blockId >> 5u) << 13u) +
                                           (blockId & 0x1Fu) * 256u +
                                           static_cast<uint32_t>(colRow[x & 7u]) * 4u) &
                                          kVramMask32;
                    uint32_t px = 0u;
                    std::memcpy(&px, vram + addr, 4u);
                    dstRow[i] = px | alphaOr;
                    ++i;
                }
                while (i + 8u <= pw)
                {
                    const uint32_t x = x0 + i;
                    const uint32_t page = pageRow + (x >> 6u);
                    const uint32_t blockId = blockOff + blockRow[(x >> 3u) & 7u];
                    const uint32_t blockBase = ((page << 13u) + ((blockId >> 5u) << 13u) +
                                                (blockId & 0x1Fu) * 256u +
                                                static_cast<uint32_t>(colRow[0]) * 4u) &
                                               kVramMask32;
                    const uint8_t *srcBlk = vram + blockBase;
                    uint8_t *outPtr = reinterpret_cast<uint8_t *>(dstRow + i);
                    std::memcpy(outPtr + 0u, srcBlk + 0u, 8u);
                    std::memcpy(outPtr + 8u, srcBlk + 16u, 8u);
                    std::memcpy(outPtr + 16u, srcBlk + 32u, 8u);
                    std::memcpy(outPtr + 24u, srcBlk + 48u, 8u);
                    if (alphaOr != 0u)
                    {
                        for (uint32_t kPix = 0u; kPix < 8u; ++kPix)
                            dstRow[i + kPix] |= alphaOr;
                    }
                    i += 8u;
                }
                while (i < pw)
                {
                    const uint32_t x = x0 + i;
                    const uint32_t page = pageRow + (x >> 6u);
                    const uint32_t blockId = blockOff + blockRow[(x >> 3u) & 7u];
                    const uint32_t addr = ((page << 13u) + ((blockId >> 5u) << 13u) +
                                           (blockId & 0x1Fu) * 256u +
                                           static_cast<uint32_t>(colRow[x & 7u]) * 4u) &
                                          kVramMask32;
                    uint32_t px = 0u;
                    std::memcpy(&px, vram + addr, 4u);
                    dstRow[i] = px | alphaOr;
                    ++i;
                }
            }
        }
        else
        {
            const auto &bTable = (pmPsm == GS_PSM_CT16S) ? GSPSMCT16::blockTable16S : GSPSMCT16::blockTable16;
            for (uint32_t y = 0u; y < ph; ++y)
            {
                const uint32_t py = y0 + y;
                const uint32_t pageRow = (block >> 5u) + (py >> 6u) * effBw;
                const uint32_t colOff = ((py >> 1u) & 3u) * 64u;
                const uint8_t *blockRow = bTable[(py >> 3u) & 7u];
                const uint8_t *colRow = GSPSMCT16::columnTable16[py & 1u];
                uint32_t *dstRow = dst + static_cast<size_t>(y) * pw;
                for (uint32_t i = 0u; i < pw; ++i)
                {
                    const uint32_t x = x0 + i;
                    const uint32_t page = pageRow + (x >> 6u);
                    const uint32_t blockId = blockOff + blockRow[(x >> 4u) & 3u];
                    const uint32_t addr = ((page << 13u) + ((blockId >> 5u) << 13u) +
                                           (blockId & 0x1Fu) * 256u +
                                           colOff + static_cast<uint32_t>(colRow[x & 0x0Fu]) * 2u) &
                                          kVramMask16;
                    uint16_t raw = 0u;
                    std::memcpy(&raw, vram + addr, 2u);
                    dstRow[i] = Rgba5551ToRgba8888Expanded(raw);
                }
            }
        }

        if (resScale <= 1u)
        {
            glActiveTexture(GL_TEXTURE4);
            glBindTexture(GL_TEXTURE_2D, entry.colorTex);
            glPixelStorei(GL_UNPACK_ALIGNMENT, 4);
            glTexSubImage2D(GL_TEXTURE_2D, 0, static_cast<GLint>(x0), static_cast<GLint>(y0),
                            static_cast<GLsizei>(pw), static_cast<GLsizei>(ph), GL_RGBA, GL_UNSIGNED_BYTE, dst);
        }
        else
        {
            if (mirrorUploadTex == 0u || mirrorUploadW < pw || mirrorUploadH < ph)
            {
                if (mirrorUploadTex != 0u)
                {
                    glDeleteTextures(1, &mirrorUploadTex);
                    mirrorUploadTex = 0u;
                }
                glGenTextures(1, &mirrorUploadTex);
                mirrorUploadW = std::max(mirrorUploadW, pw);
                mirrorUploadH = std::max(mirrorUploadH, ph);
                glActiveTexture(GL_TEXTURE4);
                glBindTexture(GL_TEXTURE_2D, mirrorUploadTex);
                allocTex2DStorage(GL_RGBA8, 1, static_cast<GLsizei>(mirrorUploadW), static_cast<GLsizei>(mirrorUploadH),
                                  GL_RGBA, GL_UNSIGNED_BYTE);
                glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
                glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
                glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
                glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
            }
            glActiveTexture(GL_TEXTURE4);
            glBindTexture(GL_TEXTURE_2D, mirrorUploadTex);
            glPixelStorei(GL_UNPACK_ALIGNMENT, 4);
            glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, static_cast<GLsizei>(pw), static_cast<GLsizei>(ph),
                            GL_RGBA, GL_UNSIGNED_BYTE, dst);

            if (mirrorReadFbo == 0u)
                glGenFramebuffers(1, &mirrorReadFbo);
            if (mirrorDrawFbo == 0u)
                glGenFramebuffers(1, &mirrorDrawFbo);

            glDisable(GL_SCISSOR_TEST);
            glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);

            glBindFramebuffer(GL_READ_FRAMEBUFFER, mirrorReadFbo);
            if (mirrorReadFboTex != mirrorUploadTex)
            {
                glFramebufferTexture2D(GL_READ_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, mirrorUploadTex, 0);
                mirrorReadFboTex = mirrorUploadTex;
            }
            glBindFramebuffer(GL_DRAW_FRAMEBUFFER, mirrorDrawFbo);
            if (mirrorDrawFboTex != entry.colorTex)
            {
                glFramebufferTexture2D(GL_DRAW_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, entry.colorTex, 0);
                mirrorDrawFboTex = entry.colorTex;
            }
            glBlitFramebuffer(0, 0, static_cast<GLint>(pw), static_cast<GLint>(ph),
                              static_cast<GLint>(x0 * resScale), static_cast<GLint>(y0 * resScale),
                              static_cast<GLint>((x0 + pw) * resScale), static_cast<GLint>((y0 + ph) * resScale),
                              GL_COLOR_BUFFER_BIT, GL_LINEAR);

            const bool haveTarget = rtStateCache.initialized && rtStateCache.boundFbo != 0u;
            glBindFramebuffer(GL_FRAMEBUFFER, haveTarget ? rtStateCache.boundFbo : 0u);
            if (haveTarget)
            {
                glEnable(GL_SCISSOR_TEST);
                rtStateCache.scissorTestEnabled = 1;
                rtStateCache.colorMaskBits = 0x0Fu;
            }
            else
            {
                rtStateCache.scissorTestEnabled = 0;
                rtStateCache.colorMaskBits = 0xFFu;
            }
        }
        ++dgMirrorCalls;
        dgMirrorPixels += static_cast<uint64_t>(pw) * ph;
    }

    void resyncFboFromVram(const FboKey &k, FboEntry &entry)
    {
        if (entry.pendingMirror)
            flushPendingMirror(k, entry);
        if (!entry.needsVramResync)
            return;
        const uint32_t pageH = (k.psm == GS_PSM_CT16 || k.psm == GS_PSM_CT16S) ? 64u : 32u;
        const uint32_t pagesPerRow = std::max<uint32_t>(k.fbw, 1u);
        const uint32_t basePage = k.fbp & (kPageCount - 1u);
        const uint32_t totalRows = (entry.height + pageH - 1u) / pageH;
        const uint32_t basePtrBlock = framePageBaseToBlock(k.fbp);

        uint32_t bandStartRow = UINT32_MAX;
        uint64_t maxCopiedGen = entry.lastVramWriteGen;
        auto flushBand = [&](uint32_t endRow)
        {
            if (bandStartRow == UINT32_MAX)
                return;
            const uint32_t y0 = bandStartRow * pageH;
            const uint32_t y1 = std::min<uint32_t>(endRow * pageH, entry.height);
            if (y1 > y0)
                UploadVramRectToColorTarget(entry, k.psm, basePtrBlock, k.fbw, 0u, y0, entry.width, y1 - y0);
            bandStartRow = UINT32_MAX;
        };

        for (uint32_t row = 0u; row < totalRows; ++row)
        {
            const uint32_t rowStartPage = (basePage + row * pagesPerRow) & (kPageCount - 1u);
            const uint64_t rowGen = MaxPageGen(rowStartPage, pagesPerRow);
            if (rowGen > entry.lastGpuWriteGen && rowGen > entry.lastVramWriteGen)
            {
                maxCopiedGen = std::max(maxCopiedGen, rowGen);
                if (bandStartRow == UINT32_MAX)
                    bandStartRow = row;
            }
            else
            {
                flushBand(row);
            }
        }
        flushBand(totalRows);
        entry.lastVramWriteGen = maxCopiedGen;
        entry.needsVramResync = false;
    }

    // Mirror a VRAM write into every live render target that owns the destination region.
    void MirrorVramWriteToFramebuffers(uint32_t dbp, uint32_t dbw, uint8_t dpsm,
                                       uint32_t x0, uint32_t y0, uint32_t w, uint32_t h)
    {
        if (!glInitialized.load(std::memory_order_relaxed) || fboTargets.empty())
            return;
        const uint32_t effBw = std::max<uint32_t>(dbw, 1u);
        const bool isColorFormat = (dpsm == GS_PSM_CT32 || dpsm == GS_PSM_CT24 || dpsm == GS_PSM_CT16 || dpsm == GS_PSM_CT16S);
        const bool pageAligned = (dbp & 31u) == 0u;
        const uint32_t fbp = dbp >> 5u;
        uint32_t wStart = 0u, wPages = 1u;
        calcPageSpan(dbp, effBw, dpsm, x0 + w, y0 + h, wStart, wPages);
        if (fboSpanMinPage <= fboSpanMaxPage &&
            fboSpanMaxPage <= kPageCount &&
            (wStart + wPages) <= kPageCount &&
            (wStart >= fboSpanMaxPage || (wStart + wPages) <= fboSpanMinPage))
        {
            return;
        }

        for (auto &kv : fboTargets)
        {
            if (isColorFormat && pageAligned && kv.first.fbp == fbp && kv.first.fbw == effBw &&
                areColorFormatsCompatible(kv.first.psm, dpsm))
            {
                // Coalesce consecutive color transfers into the target's pending
                // rect and upload once at the next bind / sample / present (or skip
                // entirely if overwritten by a full clear).
                FboEntry &e = kv.second;
                if (e.pendingMirror && e.pmPsm != dpsm)
                    flushPendingMirror(kv.first, e);
                if (!e.pendingMirror)
                {
                    e.pendingMirror = true;
                    e.pmPsm = dpsm;
                    e.pmX0 = x0;
                    e.pmY0 = y0;
                    e.pmX1 = x0 + w;
                    e.pmY1 = y0 + h;
                }
                else
                {
                    e.pmX0 = std::min(e.pmX0, x0);
                    e.pmY0 = std::min(e.pmY0, y0);
                    e.pmX1 = std::max(e.pmX1, x0 + w);
                    e.pmY1 = std::max(e.pmY1, y0 + h);
                }
                e.lastVramWriteGen = writeEpoch;
                e.needsVramResync = false; // the pending flush carries the content
                continue;
            }
            uint32_t fStart = kv.second.spanStartPage;
            uint32_t fPages = kv.second.spanPages;
            if (fPages == 0u)
            {
                calcPageSpan(framePageBaseToBlock(kv.first.fbp), kv.first.fbw, kv.first.psm,
                             kv.second.width, kv.second.height, fStart, fPages);
                kv.second.spanStartPage = fStart;
                kv.second.spanPages = fPages;
            }
            if (pageSpansOverlap(wStart, wPages, fStart, fPages))
                kv.second.needsVramResync = true;
        }
    }

    FboEntry &GetOrCreateColorTarget(uint32_t fbp, uint32_t fbw, uint8_t psm, uint32_t neededHeight)
    {
        const uint32_t effBw = std::max<uint32_t>(fbw, 1u);
        const uint8_t canonPsm = canonicalColorPsm(psm);
        const uint32_t width = std::max<uint32_t>(64u, effBw * 64u);
        const uint32_t targetH = (neededHeight > 512u) ? 1024u : 512u;
        const uint32_t scaledW = width * resScale;
        const uint32_t scaledH = targetH * resScale;
        const FboKey key{fbp, effBw, canonPsm};
        FboEntry &entry = fboTargets[key];
        if (entry.colorTex == 0u || entry.height < targetH)
        {
            const GLuint oldTex = entry.colorTex;
            GLuint newTex = 0u;
            glGenTextures(1, &newTex);
            glBindTexture(GL_TEXTURE_2D, newTex);
            glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, static_cast<GLsizei>(scaledW), static_cast<GLsizei>(scaledH), 0, GL_RGBA, GL_UNSIGNED_BYTE, nullptr);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);

            // Seed the new render target from the VRAM shadow so content the game already
            // placed in that framebuffer region survives render-target creation.
            const uint32_t oldScaledW = entry.scaledWidth;
            const uint32_t oldScaledH = entry.scaledHeight;
            entry.colorTex = newTex;
            entry.width = width;
            entry.height = targetH;
            entry.scaledWidth = scaledW;
            entry.scaledHeight = scaledH;
            calcPageSpan(framePageBaseToBlock(fbp), effBw, canonPsm, width, targetH,
                         entry.spanStartPage, entry.spanPages);
            fboSpanMinPage = std::min(fboSpanMinPage, entry.spanStartPage);
            fboSpanMaxPage = std::max(fboSpanMaxPage, entry.spanStartPage + entry.spanPages);
            FboEntry seedEntry{};
            seedEntry.colorTex = newTex;
            seedEntry.width = width;
            seedEntry.height = targetH;
            seedEntry.scaledWidth = scaledW;
            seedEntry.scaledHeight = scaledH;
            if (!UploadVramRectToColorTarget(seedEntry, canonPsm, framePageBaseToBlock(fbp), effBw, 0u, 0u, width, targetH))
            {
                GLuint clearFbo = 0u;
                glGenFramebuffers(1, &clearFbo);
                glBindFramebuffer(GL_FRAMEBUFFER, clearFbo);
                glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, newTex, 0);
                glDisable(GL_SCISSOR_TEST);
                glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
                glClearColor(0.0f, 0.0f, 0.0f, 0.0f);
                glClear(GL_COLOR_BUFFER_BIT);
                glDeleteFramebuffers(1, &clearFbo);
            }
            entry.lastVramWriteGen = writeEpoch;
            entry.needsVramResync = false;
            entry.pendingMirror = false; // the seed above already carried current VRAM

            GLuint tmpFbo = 0u;
            glGenFramebuffers(1, &tmpFbo);
            glBindFramebuffer(GL_FRAMEBUFFER, tmpFbo);
            glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, newTex, 0);
            glDisable(GL_SCISSOR_TEST);
            glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
            if (oldTex != 0u)
            {
                GLuint oldFbo = 0u;
                glGenFramebuffers(1, &oldFbo);
                glBindFramebuffer(GL_READ_FRAMEBUFFER, oldFbo);
                glFramebufferTexture2D(GL_READ_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, oldTex, 0);
                glBindFramebuffer(GL_DRAW_FRAMEBUFFER, tmpFbo);
                glBlitFramebuffer(0, 0, static_cast<GLint>(oldScaledW), static_cast<GLint>(oldScaledH),
                                  0, 0, static_cast<GLint>(oldScaledW), static_cast<GLint>(oldScaledH),
                                  GL_COLOR_BUFFER_BIT, GL_NEAREST);
                glDeleteFramebuffers(1, &oldFbo);
                glDeleteTextures(1, &oldTex);
                fbos.clear();
            }
            glDeleteFramebuffers(1, &tmpFbo);
            rtStateCache.scissorTestEnabled = 0;
            rtStateCache.colorMaskBits = 0xFFu;
        }
        else if (entry.needsVramResync)
        {
            resyncFboFromVram(key, entry);
        }
        return entry;
    }

    GLuint GetOrCreateDepthTarget(uint32_t zbp, uint32_t width, uint32_t height)
    {
        const DepthKey key{zbp, width, height};
        auto it = depthTargets.find(key);
        if (it != depthTargets.end())
            return it->second;

        GLuint depthTex = 0u;
        glGenTextures(1, &depthTex);
        glActiveTexture(GL_TEXTURE4);
        glBindTexture(GL_TEXTURE_2D, depthTex);
        glTexImage2D(GL_TEXTURE_2D, 0, GL_DEPTH_COMPONENT32F, static_cast<GLsizei>(width), static_cast<GLsizei>(height),
                     0, GL_DEPTH_COMPONENT, GL_FLOAT, nullptr);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_COMPARE_MODE, GL_NONE);
        glBindTexture(GL_TEXTURE_2D, 0u);
        glActiveTexture(GL_TEXTURE0);

        GLuint tmpFbo = 0u;
        glGenFramebuffers(1, &tmpFbo);
        glBindFramebuffer(GL_FRAMEBUFFER, tmpFbo);
        glFramebufferTexture2D(GL_FRAMEBUFFER, GL_DEPTH_ATTACHMENT, GL_TEXTURE_2D, depthTex, 0);
        glDisable(GL_SCISSOR_TEST);
        glDepthMask(GL_TRUE);
        glClearDepth(0.0);
        glClear(GL_DEPTH_BUFFER_BIT);
        glDeleteFramebuffers(1, &tmpFbo);
        rtStateCache.scissorTestEnabled = 0;
        rtStateCache.depthMaskVal = 0xFFu;

        depthTargets.emplace(key, depthTex);
        return depthTex;
    }

    GLuint BindFbo(uint32_t fbp, uint32_t fbw, uint8_t fpsm, uint32_t zbp, uint32_t neededHeight, FboEntry *&outColorTarget)
    {
        const uint8_t canonPsm = canonicalColorPsm(fpsm);
        FboEntry &color = GetOrCreateColorTarget(fbp, fbw, canonPsm, neededHeight);
        flushPendingMirror(FboKey{fbp, std::max<uint32_t>(fbw, 1u), canonPsm}, color);
        outColorTarget = &color;
        const GlFboPairKey pairKey{fbp, std::max<uint32_t>(fbw, 1u), canonPsm, zbp, color.height};
        auto it = fbos.find(pairKey);
        GLuint fbo = 0u;
        if (it != fbos.end())
        {
            fbo = it->second;
            glBindFramebuffer(GL_FRAMEBUFFER, fbo);
        }
        else
        {
            const GLuint depthTex = GetOrCreateDepthTarget(zbp, color.scaledWidth, color.scaledHeight);
            glGenFramebuffers(1, &fbo);
            glBindFramebuffer(GL_FRAMEBUFFER, fbo);
            glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, color.colorTex, 0);
            glFramebufferTexture2D(GL_FRAMEBUFFER, GL_DEPTH_ATTACHMENT, GL_TEXTURE_2D, depthTex, 0);
            fbos.emplace(pairKey, fbo);
        }
        glViewport(0, 0, static_cast<GLsizei>(color.scaledWidth), static_cast<GLsizei>(color.scaledHeight));
        return fbo;
    }

    void computeClutParams(const GlDrawKey &k, bool &outFourBit, uint32_t &outCount, bool &outSixteenBit,
                           uint32_t &outClutBase, bool &outEightBitCsm1) const noexcept
    {
        outFourBit = isFourBitIndexedPsm(k.tpsm);
        outCount = outFourBit ? 16u : 256u;
        outSixteenBit = (k.cpsm == GS_PSM_CT16 || k.cpsm == GS_PSM_CT16S);
        const uint32_t csaMask = outSixteenBit ? 0x1Fu : 0x0Fu;
        outClutBase = (static_cast<uint32_t>(k.csa) & csaMask) << 4u;
        outEightBitCsm1 = !outSixteenBit && k.csm == 0u && isEightBitIndexedPsm(k.tpsm);
    }

    uint32_t resolveClutIndex(uint32_t srcIdx, bool sixteenBit, uint32_t clutBase, bool eightBitCsm1) const noexcept
    {
        if (eightBitCsm1)
        {
            const uint32_t block = std::min((srcIdx & 0xF0u) + clutBase, 240u);
            return block + (srcIdx & 0x0Fu);
        }
        return (clutBase + srcIdx) & (sixteenBit ? 0x1FFu : 0x0FFu);
    }

    uint64_t computeClutContentHash(const GlDrawKey &k, bool fourBit, uint32_t count, bool sixteenBit,
                                    uint32_t clutBase, bool eightBitCsm1) const noexcept
    {
        uint64_t contentHash = 0xcbf29ce484222325ull;
        for (uint32_t i = 0u; i < count; ++i)
        {
            const uint32_t srcIdx = fourBit ? (i & 0x0Fu) : i;
            const uint32_t clutIndex = resolveClutIndex(srcIdx, sixteenBit, clutBase, eightBitCsm1);
            const uint32_t lo = clut[clutIndex];
            contentHash = (contentHash ^ lo) * 0x100000001b3ull;
            if (!sixteenBit)
                contentHash = (contentHash ^ clut[clutIndex + 256u]) * 0x100000001b3ull;
        }
        return contentHash;
    }

    void decodeClutEntries(const GlDrawKey &k, bool fourBit, uint32_t count, bool sixteenBit,
                           uint32_t clutBase, bool eightBitCsm1, std::array<uint32_t, 256> &decoded) const noexcept
    {
        const GSTexaReg texa{k.ta0, k.aem != 0u, k.ta1};
        for (uint32_t i = 0u; i < count; ++i)
        {
            const uint32_t srcIdx = fourBit ? (i & 0x0Fu) : i;
            const uint32_t clutIndex = resolveClutIndex(srcIdx, sixteenBit, clutBase, eightBitCsm1);
            uint32_t rgba = 0xFFFF00FFu;
            switch (k.cpsm)
            {
            case GS_PSM_CT32:
            {
                const uint32_t raw = static_cast<uint32_t>(clut[clutIndex]) | (static_cast<uint32_t>(clut[clutIndex + 256u]) << 16u);
                rgba = applyTexa(texa, k.cpsm, raw);
                break;
            }
            case GS_PSM_CT24:
            {
                const uint32_t raw = static_cast<uint32_t>(clut[clutIndex]) | (static_cast<uint32_t>(clut[clutIndex + 256u]) << 16u);
                rgba = applyTexa(texa, k.cpsm, raw & 0x00FFFFFFu);
                break;
            }
            case GS_PSM_CT16:
            case GS_PSM_CT16S:
                rgba = applyTexa(texa, k.cpsm, Rgba5551ToRgba8888(clut[clutIndex]));
                break;
            default:
                break;
            }
            decoded[i] = rgba;
        }
    }

    GLuint GetOrUploadClut(const GlDrawKey &k)
    {
        bool fourBit = false, sixteenBit = false, eightBitCsm1 = false;
        uint32_t count = 0u, clutBase = 0u;
        computeClutParams(k, fourBit, count, sixteenBit, clutBase, eightBitCsm1);

        // Key the cache on the CLUT content actually consumed by this draw. Keying on a
        // global "a CLUT load happened" generation invalidated every cached palette on
        // every load, which forced one 256x1 re-upload per draw.
        const uint64_t contentHash = computeClutContentHash(k, fourBit, count, sixteenBit, clutBase, eightBitCsm1);

        const ClutKey ckey{contentHash, k.cpsm, k.csm, k.csa, static_cast<uint8_t>(fourBit ? 1u : 0u), k.ta0, k.ta1, k.aem};
        auto idxIt = clutCacheIndex.find(ckey);
        if (idxIt != clutCacheIndex.end())
        {
            const uint32_t slotIdx = static_cast<uint32_t>(idxIt->second);
            touchClutLru(slotIdx);
            return clutCache[slotIdx].glTex;
        }

        std::array<uint32_t, 256> decoded{};
        decodeClutEntries(k, fourBit, count, sixteenBit, clutBase, eightBitCsm1, decoded);

        GLuint tex = 0u;
        glActiveTexture(GL_TEXTURE4);
        if (clutCache.size() >= 512u)
        {
            const uint32_t slotIdx = clutLruTail;
            ClutCacheEntry &oldest = clutCache[slotIdx];
            clutCacheIndex.erase(oldest.key);
            tex = oldest.glTex;
            oldest.key = ckey;
            touchClutLru(slotIdx);
            clutCacheIndex.emplace(ckey, static_cast<size_t>(slotIdx));
        }
        else
        {
            glGenTextures(1, &tex);
            glBindTexture(GL_TEXTURE_2D, tex);
            allocTex2DStorage(GL_RGBA8, 1, 256, 1, GL_RGBA, GL_UNSIGNED_BYTE);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
            const uint32_t slotIdx = static_cast<uint32_t>(clutCache.size());
            clutCache.push_back({ckey, tex, kLruNull, kLruNull});
            pushFrontClutLru(slotIdx);
            clutCacheIndex.emplace(ckey, static_cast<size_t>(slotIdx));
        }
        glBindTexture(GL_TEXTURE_2D, tex);
        glPixelStorei(GL_UNPACK_ALIGNMENT, 4);
        glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, 256, 1, GL_RGBA, GL_UNSIGNED_BYTE, decoded.data());
        ++dgClutUploadCalls;
        return tex;
    }

    GLuint GetOrUploadHwRgbaTexture(const GlDrawKey &k)
    {
        if (!vram)
            return 0u;

        const bool paletted = isIndexedPsm(k.tpsm);
        const uint32_t effCbp = paletted ? k.cbp : 0u;
        const uint8_t effCpsm = paletted ? k.cpsm : 0u;
        const uint8_t effCsm = paletted ? k.csm : 0u;
        const uint8_t effCsa = paletted ? k.csa : 0u;
        const uint8_t wrapS = static_cast<uint8_t>(k.clamp & 0x3u);
        const uint8_t wrapT = static_cast<uint8_t>((k.clamp >> 2u) & 0x3u);

        const uint64_t l1Hash =
            (static_cast<uint64_t>(k.tbp0) * 0x9E3779B97F4A7C15ull) ^
            (static_cast<uint64_t>(effCbp) * 0xBF58476D1CE4E5B9ull) ^
            ((static_cast<uint64_t>(k.texW) | (static_cast<uint64_t>(k.texH) << 16u)) * 0x94D049BB133111EBull) ^
            ((static_cast<uint64_t>(k.tbw) |
              (static_cast<uint64_t>(k.tpsm) << 8u) |
              (static_cast<uint64_t>(effCpsm) << 16u) |
              (static_cast<uint64_t>(effCsm) << 24u) |
              (static_cast<uint64_t>(effCsa) << 32u) |
              (static_cast<uint64_t>(k.ta0) << 40u) |
              (static_cast<uint64_t>(k.ta1) << 48u) |
              (static_cast<uint64_t>(k.aem) << 56u)) *
             0xD6E8FEB86659FD93ull);
        const uint32_t l1Idx = static_cast<uint32_t>((l1Hash ^ (l1Hash >> 32u)) & kHwRgbaL1Mask);
        HwRgbaL1Entry &l1 = hwRgbaL1Cache[l1Idx];

        const uint32_t rttPage = (k.tbp0 >> 5u) & 511u;
        const bool maybeRtt = !paletted && (k.tbp0 & 31u) == 0u &&
                              (k.tpsm == GS_PSM_CT32 || k.tpsm == GS_PSM_CT24 || k.tpsm == GS_PSM_CT16 || k.tpsm == GS_PSM_CT16S) &&
                              ((fboGpuWrittenPageBits[rttPage >> 6u] & (1ull << (rttPage & 63u))) != 0ull);

        auto getMemoClutHash = [&](bool &outFourBit, uint32_t &outClutCount, bool &outSixteenBit,
                                   uint32_t &outClutBase, bool &outEightBitCsm1) -> uint64_t
        {
            const uint8_t fourBitFlag = isFourBitIndexedPsm(k.tpsm) ? 1u : 0u;
            const uint32_t memoIdx =
                (static_cast<uint32_t>(effCpsm) ^
                 (static_cast<uint32_t>(effCsm) << 2u) ^
                 (static_cast<uint32_t>(effCsa) << 3u) ^
                 (static_cast<uint32_t>(fourBitFlag) << 1u)) & 15u;
            ClutHashMemoEntry &m = clutHashMemo[memoIdx];
            if (m.clutEpoch == rtClutEpoch &&
                m.cpsm == effCpsm && m.csm == effCsm && m.csa == effCsa &&
                m.fourBit == fourBitFlag && m.ta0 == k.ta0 && m.ta1 == k.ta1 && m.aem == k.aem)
            {
                computeClutParams(k, outFourBit, outClutCount, outSixteenBit, outClutBase, outEightBitCsm1);
                return m.hash;
            }
            computeClutParams(k, outFourBit, outClutCount, outSixteenBit, outClutBase, outEightBitCsm1);
            const uint64_t h = computeClutContentHash(k, outFourBit, outClutCount, outSixteenBit, outClutBase, outEightBitCsm1);
            m = ClutHashMemoEntry{rtClutEpoch, effCpsm, effCsm, effCsa, fourBitFlag, k.ta0, k.ta1, k.aem, h};
            return h;
        };

        bool havePageSpan = false;
        uint32_t startPage = 0u, pages = 1u;
        uint64_t dirtyGen = 0ull;
        auto ensurePageSpan = [&]() noexcept
        {
            if (!havePageSpan)
            {
                calcPageSpan(k.tbp0, k.tbw, k.tpsm, k.texW, k.texH, startPage, pages);
                dirtyGen = MaxPageGen(startPage, pages);
                havePageSpan = true;
            }
        };
        auto computeRegionRange = [&](uint8_t &outStartBucket, uint8_t &outBucketCount) noexcept
        {
            const uint32_t n = std::min<uint32_t>(pages, kPageCount);
            if (n >= kPageCount)
            {
                outStartBucket = 0u;
                outBucketCount = 32u;
                return;
            }
            const uint32_t firstPage = startPage & (kPageCount - 1u);
            const uint32_t lastPage = (startPage + n - 1u) & (kPageCount - 1u);
            const uint8_t b0 = static_cast<uint8_t>(firstPage >> 4u);
            const uint8_t b1 = static_cast<uint8_t>(lastPage >> 4u);
            outStartBucket = b0;
            outBucketCount = (b1 >= b0) ? static_cast<uint8_t>(b1 - b0 + 1u) : static_cast<uint8_t>(32u - b0 + b1 + 1u);
        };
        auto computeRegionEpochSum = [&](uint8_t startBucket, uint8_t bucketCount) noexcept -> uint64_t
        {
            if (bucketCount == 1u)
                return vramRegionEpoch[startBucket & 31u];
            if (bucketCount == 2u)
                return vramRegionEpoch[startBucket & 31u] + vramRegionEpoch[(startBucket + 1u) & 31u];
            uint64_t sum = 0ull;
            for (uint8_t i = 0u; i < bucketCount; ++i)
                sum += vramRegionEpoch[(startBucket + i) & 31u];
            return sum;
        };

        if (!maybeRtt &&
            l1.glTex != 0u &&
            l1.tbp0 == k.tbp0 && l1.cbp == effCbp &&
            l1.texW == k.texW && l1.texH == k.texH &&
            l1.tbw == k.tbw && l1.tpsm == k.tpsm &&
            l1.cpsm == effCpsm && l1.csm == effCsm && l1.csa == effCsa &&
            l1.ta0 == k.ta0 && l1.ta1 == k.ta1 && l1.aem == k.aem &&
            l1.hostCacheGen == hostRgbaCacheEvictGen &&
            l1.cacheSlot < hostRgbaTexCache.size())
        {
            const uint64_t curRegionEpochSum = computeRegionEpochSum(l1.regionStartBucket, l1.regionBucketCount);
            bool vramFresh = (l1.checkedRegionEpochSum == curRegionEpochSum);
            if (!vramFresh)
            {
                ensurePageSpan();
                if (dirtyGen == l1.pageGen)
                {
                    uint8_t rb0 = 0u, rcnt = 1u;
                    computeRegionRange(rb0, rcnt);
                    l1.regionStartBucket = rb0;
                    l1.regionBucketCount = rcnt;
                    l1.checkedRegionEpochSum = computeRegionEpochSum(rb0, rcnt);
                    vramFresh = true;
                }
            }
            if (vramFresh)
            {
                bool clutFresh = (!paletted || l1.clutEpoch == rtClutEpoch);
                if (!clutFresh)
                {
                    bool fb = false, sb = false, c1 = false;
                    uint32_t cc = 0u, cb = 0u;
                    const uint64_t curClutHash = getMemoClutHash(fb, cc, sb, cb, c1);
                    if (curClutHash == l1.clutHash)
                    {
                        l1.clutEpoch = rtClutEpoch;
                        clutFresh = true;
                    }
                }
                if (clutFresh)
                {
                    HostRgbaTexEntry &entry = hostRgbaTexCache[l1.cacheSlot];
                    touchHostRgbaLru(l1.cacheSlot);
                    if (entry.lastWrapS != wrapS || entry.lastWrapT != wrapT)
                    {
                        glActiveTexture(GL_TEXTURE4);
                        glBindTexture(GL_TEXTURE_2D, entry.glTex);
                        if (entry.lastWrapS != wrapS)
                        {
                            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, (wrapS == 0u) ? GL_REPEAT : GL_CLAMP_TO_EDGE);
                            entry.lastWrapS = wrapS;
                        }
                        if (entry.lastWrapT != wrapT)
                        {
                            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, (wrapT == 0u) ? GL_REPEAT : GL_CLAMP_TO_EDGE);
                            entry.lastWrapT = wrapT;
                        }
                    }
                    return entry.glTex;
                }
            }
        }

        ensurePageSpan();

        // Defer live GPU render targets to GetOrUploadTexture().
        if (maybeRtt)
        {
            const uint32_t fbp = k.tbp0 >> 5u;
            const uint32_t effTbw = std::max<uint32_t>(k.tbw, 1u);
            for (auto &kv : fboTargets)
            {
                if (kv.first.fbp != fbp || kv.first.fbw != effTbw ||
                    !areColorFormatsCompatible(kv.first.psm, k.tpsm))
                    continue;
                if (kv.second.lastGpuWriteGen == 0ull)
                    continue;
                const uint64_t freshGen = std::max(kv.second.lastGpuWriteGen, kv.second.lastVramWriteGen);
                if (freshGen >= dirtyGen)
                    return 0u;
            }
        }

        uint64_t vramContentHash = 0xcbf29ce484222325ull;
        for (uint32_t i = 0u; i < pages; ++i)
            vramContentHash = (vramContentHash ^ PageContentHash(startPage + i)) * 0x100000001b3ull;

        bool fourBit = false, sixteenBit = false, eightBitCsm1 = false;
        uint32_t clutCount = 0u, clutBase = 0u;
        uint64_t clutHash = 0ull;
        if (paletted)
        {
            clutHash = getMemoClutHash(fourBit, clutCount, sixteenBit, clutBase, eightBitCsm1);
        }

        const HostRgbaTexKey key{
            vramContentHash,
            clutHash,
            k.texW,
            k.texH,
            k.tbw,
            k.tpsm,
            static_cast<uint8_t>(k.tbp0 & 31u),
            effCpsm,
            effCsm,
            effCsa,
            k.ta0,
            k.ta1,
            k.aem};

        auto fillL1 = [&](uint32_t slotIdx, GLuint resolvedTex)
        {
            uint8_t rb0 = 0u, rcnt = 1u;
            computeRegionRange(rb0, rcnt);
            l1.tbp0 = k.tbp0;
            l1.cbp = effCbp;
            l1.texW = k.texW;
            l1.texH = k.texH;
            l1.tbw = k.tbw;
            l1.tpsm = k.tpsm;
            l1.cpsm = effCpsm;
            l1.csm = effCsm;
            l1.csa = effCsa;
            l1.ta0 = k.ta0;
            l1.ta1 = k.ta1;
            l1.aem = k.aem;
            l1.regionStartBucket = rb0;
            l1.regionBucketCount = rcnt;
            l1.cacheSlot = slotIdx;
            l1.glTex = resolvedTex;
            l1.pageGen = dirtyGen;
            l1.clutEpoch = rtClutEpoch;
            l1.hostCacheGen = hostRgbaCacheEvictGen;
            l1.clutHash = clutHash;
            l1.checkedRegionEpochSum = computeRegionEpochSum(rb0, rcnt);
        };

        auto idxIt = hostRgbaTexIndex.find(key);
        if (idxIt != hostRgbaTexIndex.end())
        {
            const uint32_t slotIdx = static_cast<uint32_t>(idxIt->second);
            HostRgbaTexEntry &entry = hostRgbaTexCache[slotIdx];
            touchHostRgbaLru(slotIdx);
            if (entry.lastWrapS != wrapS || entry.lastWrapT != wrapT)
            {
                glActiveTexture(GL_TEXTURE4);
                glBindTexture(GL_TEXTURE_2D, entry.glTex);
                if (entry.lastWrapS != wrapS)
                {
                    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, (wrapS == 0u) ? GL_REPEAT : GL_CLAMP_TO_EDGE);
                    entry.lastWrapS = wrapS;
                }
                if (entry.lastWrapT != wrapT)
                {
                    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, (wrapT == 0u) ? GL_REPEAT : GL_CLAMP_TO_EDGE);
                    entry.lastWrapT = wrapT;
                }
            }
            fillL1(slotIdx, entry.glTex);
            return entry.glTex;
        }

        const uint32_t w = k.texW;
        const uint32_t h = k.texH;
        const uint32_t bw = k.tbw;
        const uint32_t tbp0 = k.tbp0;
        const GSTexaReg texa{k.ta0, k.aem != 0u, k.ta1};

        texScratch.resize(static_cast<size_t>(w) * h * 4u);
        uint32_t *dst = reinterpret_cast<uint32_t *>(texScratch.data());

        if (paletted)
        {
            std::array<uint32_t, 256> decoded{};
            decodeClutEntries(k, fourBit, clutCount, sixteenBit, clutBase, eightBitCsm1, decoded);
            if (k.tpsm == GS_PSM_T8)
            {
                const uint32_t pagesPerRow = std::max<uint32_t>(1u, bw >> 1u);
                for (uint32_t y = 0u; y < h; ++y)
                {
                    const uint32_t pageRow = (tbp0 >> 5u) + (y >> 6u) * pagesPerRow;
                    const uint32_t blockOff = tbp0 & 0x1Fu;
                    const uint8_t *blockRow = GSPSMT8::blockTable8[(y >> 4u) & 3u];
                    const uint8_t *colRow = GSPSMT8::columnTable8[y & 0x0Fu];
                    for (uint32_t x = 0u; x < w; ++x)
                    {
                        const uint32_t page = pageRow + (x >> 7u);
                        const uint32_t blockId = blockOff + blockRow[(x >> 4u) & 7u];
                        const uint32_t addr = ((page << 13u) + ((blockId >> 5u) << 13u) + (blockId & 0x1Fu) * 256u +
                                               static_cast<uint32_t>(colRow[x & 0x0Fu])) &
                                              kVramMask8;
                        dst[y * w + x] = decoded[vram[addr]];
                    }
                }
            }
            else if (k.tpsm == GS_PSM_T4)
            {
                const uint32_t pagesPerRow = std::max<uint32_t>(1u, bw >> 1u);
                for (uint32_t y = 0u; y < h; ++y)
                {
                    const uint32_t pageRow = (tbp0 >> 5u) + (y >> 7u) * pagesPerRow;
                    const uint32_t blockOff = tbp0 & 0x1Fu;
                    const uint8_t *blockRow = GSPSMT4::blockTable4[(y >> 4u) & 7u];
                    const uint16_t *colRow = GSPSMT4::columnTable4[y & 0x0Fu];
                    for (uint32_t x = 0u; x < w; ++x)
                    {
                        const uint32_t page = pageRow + (x >> 7u);
                        const uint32_t blockId = blockOff + blockRow[(x >> 5u) & 3u];
                        const uint32_t nibbleAddr = (page << 14u) + ((blockId >> 5u) << 14u) + (blockId & 0x1Fu) * 512u +
                                                    static_cast<uint32_t>(colRow[x & 0x1Fu]);
                        const uint8_t packed = vram[(nibbleAddr >> 1u) & kVramMask8];
                        dst[y * w + x] = decoded[(packed >> ((nibbleAddr & 1u) * 4u)) & 0x0Fu];
                    }
                }
            }
            else
            {
                for (uint32_t y = 0u; y < h; ++y)
                    for (uint32_t x = 0u; x < w; ++x)
                        dst[y * w + x] = decoded[ReadVramPixel(k.tpsm, tbp0, bw, x, y) & 0xFFu];
            }
        }
        else if (k.tpsm == GS_PSM_CT32 || k.tpsm == GS_PSM_CT24)
        {
            for (uint32_t y = 0u; y < h; ++y)
            {
                const uint32_t pageRow = (tbp0 >> 5u) + (y >> 5u) * bw;
                const uint32_t blockOff = tbp0 & 0x1Fu;
                const uint8_t *blockRow = GSPSMCT32::blockTable32[(y >> 3u) & 3u];
                const uint8_t *colRow = GSPSMCT32::columnTable32[y & 7u];
                for (uint32_t x = 0u; x < w; ++x)
                {
                    const uint32_t page = pageRow + (x >> 6u);
                    const uint32_t blockId = blockOff + blockRow[(x >> 3u) & 7u];
                    const uint32_t addr = ((page << 13u) + ((blockId >> 5u) << 13u) + (blockId & 0x1Fu) * 256u +
                                           static_cast<uint32_t>(colRow[x & 7u]) * 4u) &
                                          kVramMask32;
                    uint32_t px;
                    std::memcpy(&px, vram + addr, 4u);
                    if (k.tpsm == GS_PSM_CT24)
                        px = applyTexa(texa, GS_PSM_CT24, px & 0x00FFFFFFu);
                    dst[y * w + x] = px;
                }
            }
        }
        else if (k.tpsm == GS_PSM_CT16 || k.tpsm == GS_PSM_CT16S)
        {
            const auto &bTable = (k.tpsm == GS_PSM_CT16S) ? GSPSMCT16::blockTable16S : GSPSMCT16::blockTable16;
            for (uint32_t y = 0u; y < h; ++y)
            {
                const uint32_t pageRow = (tbp0 >> 5u) + (y >> 6u) * bw;
                const uint32_t blockOff = tbp0 & 0x1Fu;
                const uint32_t colOff = ((y >> 1u) & 3u) * 64u;
                const uint8_t *blockRow = bTable[(y >> 3u) & 7u];
                const uint8_t *colRow = GSPSMCT16::columnTable16[y & 1u];
                for (uint32_t x = 0u; x < w; ++x)
                {
                    const uint32_t page = pageRow + (x >> 6u);
                    const uint32_t blockId = blockOff + blockRow[(x >> 4u) & 3u];
                    const uint32_t addr = ((page << 13u) + ((blockId >> 5u) << 13u) + (blockId & 0x1Fu) * 256u +
                                           colOff + static_cast<uint32_t>(colRow[x & 0x0Fu]) * 2u) &
                                          kVramMask16;
                    uint16_t raw;
                    std::memcpy(&raw, vram + addr, 2u);
                    dst[y * w + x] = applyTexa(texa, k.tpsm, Rgba5551ToRgba8888(raw));
                }
            }
        }
        else
        {
            for (uint32_t y = 0u; y < h; ++y)
                for (uint32_t x = 0u; x < w; ++x)
                    dst[y * w + x] = applyTexa(texa, k.tpsm, ReadVramPixel(k.tpsm, tbp0, bw, x, y));
        }

        const uint32_t *uploadPixels = dst;
        uint32_t uploadW = w;
        uint32_t uploadH = h;
        bool replaced = false;
        Image replImg{};
        if (!texReplacementPaths.empty())
        {
            const uint64_t contentHash = gs_tex_replace::hashPs2RgbaPixels(w, h, dst);
            auto repIt = texReplacementPaths.find(contentHash);
            if (repIt != texReplacementPaths.end())
            {
                replImg = LoadImage(repIt->second.c_str());
                if (replImg.data != nullptr && replImg.width > 0 && replImg.height > 0)
                {
                    ImageFormat(&replImg, PIXELFORMAT_UNCOMPRESSED_R8G8B8A8);
                    uint8_t *rgbaBytes = static_cast<uint8_t *>(replImg.data);
                    const size_t pxCount = static_cast<size_t>(replImg.width) * static_cast<size_t>(replImg.height);
                    for (size_t i = 0u; i < pxCount; ++i)
                        rgbaBytes[i * 4u + 3u] = gs_tex_replace::pngAlphaToPs2Alpha(rgbaBytes[i * 4u + 3u]);
                    uploadPixels = static_cast<const uint32_t *>(replImg.data);
                    uploadW = static_cast<uint32_t>(replImg.width);
                    uploadH = static_cast<uint32_t>(replImg.height);
                    replaced = true;
                    ++texReplaceLoadedCount;
                    if (texReplaceLoadedCount <= 8u)
                    {
                        std::fprintf(stderr, "[gs_gl] texReplace: loaded %s (%ux%u -> %ux%u)\n",
                                     repIt->second.c_str(), w, h, uploadW, uploadH);
                    }
                }
                else if (replImg.data != nullptr)
                {
                    UnloadImage(replImg);
                    replImg.data = nullptr;
                }
            }
        }

        const uint32_t dtHash = (tbp0 * 2654435761u) ^ (static_cast<uint32_t>(k.texW) << 16u) ^ k.texH;
        DynTexTrack &dt = dynTexTracker[dtHash & 511u];
        if (dt.tbp0 == tbp0 && dt.texW == k.texW && dt.texH == k.texH)
        {
            if (dt.lastDirtyGen != dirtyGen)
            {
                if (rtFrameCounter - dt.lastFrame <= 16ull)
                    dt.updates = (dt.updates < 16u) ? static_cast<uint8_t>(dt.updates + 1u) : 16u;
                else
                    dt.updates = 1u;
                dt.lastDirtyGen = dirtyGen;
                dt.lastFrame = rtFrameCounter;
            }
        }
        else
        {
            dt.tbp0 = tbp0;
            dt.texW = k.texW;
            dt.texH = k.texH;
            dt.lastDirtyGen = dirtyGen;
            dt.lastFrame = rtFrameCounter;
            dt.updates = 1u;
        }
        const bool isDynamicTex = !replaced && (dt.updates >= 3u);
        const uint8_t ztst = static_cast<uint8_t>((k.test >> 17u) & 3u);
        const bool isUiOr2d = !replaced && (k.fst != 0u || (ztst == 1u && k.zmask != 0u && k.fge == 0u));
        const bool wantLinear = (replaced || k.linearFilter != 0u);
        const bool wantMipmaps = wantLinear && !isDynamicTex && !isUiOr2d && (uploadW > 16u && uploadH > 16u);
        const uint8_t wantLevels = static_cast<uint8_t>(wantMipmaps ? calcMipLevels(uploadW, uploadH) : 1);

        size_t resolvedSlotIdx = 0u;
        glActiveTexture(GL_TEXTURE4);
        if (hostRgbaTexCache.size() >= kHostRgbaTexCacheCapacity)
        {
            const uint32_t evictIdx = hostRgbaLruTail;
            resolvedSlotIdx = static_cast<size_t>(evictIdx);
            HostRgbaTexEntry &oldest = hostRgbaTexCache[evictIdx];
            hostRgbaTexIndex.erase(oldest.key);
            ++hostRgbaCacheEvictGen;

            if (oldest.allocW == uploadW && oldest.allocH == uploadH && oldest.allocLevels == wantLevels && oldest.glTex != 0u)
            {
                glBindTexture(GL_TEXTURE_2D, oldest.glTex);
            }
            else
            {
                PooledTexItem oldItem{oldest.glTex, oldest.lastWrapS, oldest.lastWrapT, oldest.lastHasMipmaps, oldest.lastLinear};
                recycleImmutableRgbaTex(oldest.allocW, oldest.allocH, oldest.allocLevels, oldItem);
                PooledTexItem newItem{};
                acquireImmutableRgbaTex(uploadW, uploadH, wantLevels, newItem);
                oldest.glTex = newItem.glTex;
                oldest.allocW = uploadW;
                oldest.allocH = uploadH;
                oldest.allocLevels = wantLevels;
                oldest.lastWrapS = newItem.lastWrapS;
                oldest.lastWrapT = newItem.lastWrapT;
                oldest.lastHasMipmaps = newItem.lastHasMipmaps;
                oldest.lastLinear = newItem.lastLinear;
                glBindTexture(GL_TEXTURE_2D, oldest.glTex);
            }
            oldest.key = key;
            touchHostRgbaLru(evictIdx);
            hostRgbaTexIndex.emplace(key, resolvedSlotIdx);
        }
        else
        {
            PooledTexItem newItem{};
            acquireImmutableRgbaTex(uploadW, uploadH, wantLevels, newItem);
            const uint32_t newIdx = static_cast<uint32_t>(hostRgbaTexCache.size());
            resolvedSlotIdx = static_cast<size_t>(newIdx);
            hostRgbaTexCache.push_back({
                key,
                newItem.glTex,
                uploadW,
                uploadH,
                wantLevels,
                newItem.lastWrapS,
                newItem.lastWrapT,
                newItem.lastHasMipmaps,
                newItem.lastLinear,
                kLruNull,
                kLruNull});
            pushFrontHostRgbaLru(newIdx);
            hostRgbaTexIndex.emplace(key, resolvedSlotIdx);
            glBindTexture(GL_TEXTURE_2D, newItem.glTex);
        }

        HostRgbaTexEntry &entry = hostRgbaTexCache[resolvedSlotIdx];
        glPixelStorei(GL_UNPACK_ALIGNMENT, 4);
        glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, static_cast<GLsizei>(uploadW), static_cast<GLsizei>(uploadH),
                        GL_RGBA, GL_UNSIGNED_BYTE, uploadPixels);
        if (replaced)
            UnloadImage(replImg);

        if (wantMipmaps)
            glGenerateMipmap(GL_TEXTURE_2D);

        const uint8_t wantMipFlag = wantMipmaps ? 1u : 0u;
        const uint8_t wantLinFlag = wantLinear ? 1u : 0u;
        if (entry.lastHasMipmaps != wantMipFlag || entry.lastLinear != wantLinFlag)
        {
            if (wantMipmaps)
            {
                glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR_MIPMAP_LINEAR);
                glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
                if (anisoLevel > 1)
                    glTexParameterf(GL_TEXTURE_2D, kGlTextureMaxAnisotropyExt, static_cast<float>(anisoLevel));
            }
            else if (wantLinear)
            {
                glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
                glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
                if (anisoLevel > 1)
                    glTexParameterf(GL_TEXTURE_2D, kGlTextureMaxAnisotropyExt, 1.0f);
            }
            else
            {
                glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
                glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
            }
            entry.lastHasMipmaps = wantMipFlag;
            entry.lastLinear = wantLinFlag;
        }
        if (entry.lastWrapS != wrapS)
        {
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, (wrapS == 0u) ? GL_REPEAT : GL_CLAMP_TO_EDGE);
            entry.lastWrapS = wrapS;
        }
        if (entry.lastWrapT != wrapT)
        {
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, (wrapT == 0u) ? GL_REPEAT : GL_CLAMP_TO_EDGE);
            entry.lastWrapT = wrapT;
        }
        ++dgTexUploadCalls;
        fillL1(static_cast<uint32_t>(resolvedSlotIdx), entry.glTex);
        return entry.glTex;
    }

    GLuint GetOrUploadTexture(const GlDrawKey &k, bool &outIsPaletted, uint32_t &outActualW, uint32_t &outActualH, bool &outIsRtt)
    {
        outIsRtt = false;
        const bool paletted = isIndexedPsm(k.tpsm);
        outIsPaletted = paletted;

        uint32_t startPage = 0u, pages = 1u;
        calcPageSpan(k.tbp0, k.tbw, k.tpsm, k.texW, k.texH, startPage, pages);
        const uint64_t dirtyGen = MaxPageGen(startPage, pages);

        // If sampling a non-paletted color texture that was rendered to an FBO on the GPU, bind the FBO texture directly!
        if (!paletted && (k.tbp0 & 31u) == 0u &&
            (k.tpsm == GS_PSM_CT32 || k.tpsm == GS_PSM_CT24 || k.tpsm == GS_PSM_CT16 || k.tpsm == GS_PSM_CT16S))
        {
            const uint32_t fbp = k.tbp0 >> 5u;
            const uint32_t effTbw = std::max<uint32_t>(k.tbw, 1u);
            FboEntry *bestFbo = nullptr;
            uint64_t bestGen = 0ull;
            for (auto &kv : fboTargets)
            {
                if (kv.first.fbp != fbp || kv.first.fbw != effTbw ||
                    !areColorFormatsCompatible(kv.first.psm, k.tpsm))
                    continue;
                if (kv.second.lastGpuWriteGen == 0ull)
                    continue;
                if (kv.second.needsVramResync)
                    resyncFboFromVram(kv.first, kv.second);
                const uint64_t freshGen = std::max(kv.second.lastGpuWriteGen, kv.second.lastVramWriteGen);
                if (freshGen >= dirtyGen && kv.second.lastGpuWriteGen > bestGen)
                {
                    bestGen = kv.second.lastGpuWriteGen;
                    bestFbo = &kv.second;
                }
            }
            if (bestFbo && bestGen > 0ull)
            {
                outActualW = bestFbo->scaledWidth;
                outActualH = bestFbo->scaledHeight;
                outIsRtt = true;
                return bestFbo->colorTex;
            }
        }

        const TexCacheKey tkey{k.tbp0, k.tbw, k.tpsm, k.texW, k.texH};
        TexCacheEntry &entry = texCache[tkey];
        const bool needCreate = (entry.glTex == 0u || entry.isPaletted != paletted || entry.width != k.texW || entry.height != k.texH);
        const bool needUpload = needCreate || entry.uploadedGen < dirtyGen;

        outActualW = k.texW;
        outActualH = k.texH;

        // A dirty page is only a hint that this region *may* have changed. Verify the page
        // contents before paying for a re-decode + upload: streaming VRAM traffic dirties the
        // same pages far more often than it changes the pixels a given texture samples, and
        // duplicate uploads dominated RenderThread time.
        if (needUpload && !needCreate && !entry.pageHashes.empty() && entry.pageHashes.size() == pages)
        {
            bool changed = false;
            for (uint32_t i = 0u; i < pages; ++i)
            {
                if (PageContentHash(startPage + i) != entry.pageHashes[i])
                {
                    changed = true;
                    break;
                }
            }
            if (!changed)
            {
                entry.uploadedGen = writeEpoch;
                return entry.glTex;
            }
        }

        if (!needUpload)
            return entry.glTex;

        const bool perfOn = msae_perf::enabled();
        const auto t0 = perfOn ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{};
        ++rtTexMisses;

        glActiveTexture(GL_TEXTURE4);
        if (needCreate)
        {
            if (entry.glTex != 0u)
                glDeleteTextures(1, &entry.glTex);
            glGenTextures(1, &entry.glTex);
            glBindTexture(GL_TEXTURE_2D, entry.glTex);
            if (paletted)
            {
                allocTex2DStorage(GL_R8UI, 1, static_cast<GLsizei>(k.texW), static_cast<GLsizei>(k.texH),
                                  GL_RED_INTEGER, GL_UNSIGNED_BYTE);
            }
            else
            {
                allocTex2DStorage(GL_RGBA8, 1, static_cast<GLsizei>(k.texW), static_cast<GLsizei>(k.texH),
                                  GL_RGBA, GL_UNSIGNED_BYTE);
            }
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
            entry.width = k.texW;
            entry.height = k.texH;
            entry.isPaletted = paletted;
        }
        else
        {
            glBindTexture(GL_TEXTURE_2D, entry.glTex);
        }

        if (vram)
        {
            const uint32_t w = k.texW;
            const uint32_t h = k.texH;
            const uint32_t bw = k.tbw;
            const uint32_t tbp0 = k.tbp0;

            if (paletted)
            {
                texScratch.resize(static_cast<size_t>(w) * h);
                uint8_t *dst = texScratch.data();
                if (k.tpsm == GS_PSM_T8)
                {
                    const uint32_t pagesPerRow = std::max<uint32_t>(1u, bw >> 1u);
                    for (uint32_t y = 0u; y < h; ++y)
                    {
                        const uint32_t pageRow = (tbp0 >> 5u) + (y >> 6u) * pagesPerRow;
                        const uint32_t blockOff = tbp0 & 0x1Fu;
                        const uint8_t *blockRow = GSPSMT8::blockTable8[(y >> 4u) & 3u];
                        const uint8_t *colRow = GSPSMT8::columnTable8[y & 0x0Fu];
                        for (uint32_t x = 0u; x < w; ++x)
                        {
                            const uint32_t page = pageRow + (x >> 7u);
                            const uint32_t blockId = blockOff + blockRow[(x >> 4u) & 7u];
                            const uint32_t addr = ((page << 13u) + ((blockId >> 5u) << 13u) + (blockId & 0x1Fu) * 256u +
                                                   static_cast<uint32_t>(colRow[x & 0x0Fu])) &
                                                  kVramMask8;
                            dst[y * w + x] = vram[addr];
                        }
                    }
                }
                else if (k.tpsm == GS_PSM_T4)
                {
                    const uint32_t pagesPerRow = std::max<uint32_t>(1u, bw >> 1u);
                    for (uint32_t y = 0u; y < h; ++y)
                    {
                        const uint32_t pageRow = (tbp0 >> 5u) + (y >> 7u) * pagesPerRow;
                        const uint32_t blockOff = tbp0 & 0x1Fu;
                        const uint8_t *blockRow = GSPSMT4::blockTable4[(y >> 4u) & 7u];
                        const uint16_t *colRow = GSPSMT4::columnTable4[y & 0x0Fu];
                        for (uint32_t x = 0u; x < w; ++x)
                        {
                            const uint32_t page = pageRow + (x >> 7u);
                            const uint32_t blockId = blockOff + blockRow[(x >> 5u) & 3u];
                            const uint32_t nibbleAddr = (page << 14u) + ((blockId >> 5u) << 14u) + (blockId & 0x1Fu) * 512u +
                                                        static_cast<uint32_t>(colRow[x & 0x1Fu]);
                            const uint8_t packed = vram[(nibbleAddr >> 1u) & kVramMask8];
                            dst[y * w + x] = static_cast<uint8_t>((packed >> ((nibbleAddr & 1u) * 4u)) & 0x0Fu);
                        }
                    }
                }
                else
                {
                    for (uint32_t y = 0u; y < h; ++y)
                        for (uint32_t x = 0u; x < w; ++x)
                            dst[y * w + x] = static_cast<uint8_t>(ReadVramPixel(k.tpsm, tbp0, bw, x, y));
                }
                glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
                glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, w, h, GL_RED_INTEGER, GL_UNSIGNED_BYTE, dst);
                glPixelStorei(GL_UNPACK_ALIGNMENT, 4);
                ++dgTexUploadCalls;
            }
            else
            {
                texScratch.resize(static_cast<size_t>(w) * h * 4u);
                uint32_t *dst = reinterpret_cast<uint32_t *>(texScratch.data());
                if (k.tpsm == GS_PSM_CT32 || k.tpsm == GS_PSM_CT24)
                {
                    for (uint32_t y = 0u; y < h; ++y)
                    {
                        const uint32_t pageRow = (tbp0 >> 5u) + (y >> 5u) * bw;
                        const uint32_t blockOff = tbp0 & 0x1Fu;
                        const uint8_t *blockRow = GSPSMCT32::blockTable32[(y >> 3u) & 3u];
                        const uint8_t *colRow = GSPSMCT32::columnTable32[y & 7u];
                        for (uint32_t x = 0u; x < w; ++x)
                        {
                            const uint32_t page = pageRow + (x >> 6u);
                            const uint32_t blockId = blockOff + blockRow[(x >> 3u) & 7u];
                            const uint32_t addr = ((page << 13u) + ((blockId >> 5u) << 13u) + (blockId & 0x1Fu) * 256u +
                                                   static_cast<uint32_t>(colRow[x & 7u]) * 4u) &
                                                  kVramMask32;
                            uint32_t px;
                            std::memcpy(&px, vram + addr, 4u);
                            if (k.tpsm == GS_PSM_CT24)
                                px &= 0x00FFFFFFu;
                            dst[y * w + x] = px;
                        }
                    }
                }
                else if (k.tpsm == GS_PSM_CT16 || k.tpsm == GS_PSM_CT16S)
                {
                    const auto &bTable = (k.tpsm == GS_PSM_CT16S) ? GSPSMCT16::blockTable16S : GSPSMCT16::blockTable16;
                    for (uint32_t y = 0u; y < h; ++y)
                    {
                        const uint32_t pageRow = (tbp0 >> 5u) + (y >> 6u) * bw;
                        const uint32_t blockOff = tbp0 & 0x1Fu;
                        const uint32_t colOff = ((y >> 1u) & 3u) * 64u;
                        const uint8_t *blockRow = bTable[(y >> 3u) & 7u];
                        const uint8_t *colRow = GSPSMCT16::columnTable16[y & 1u];
                        for (uint32_t x = 0u; x < w; ++x)
                        {
                            const uint32_t page = pageRow + (x >> 6u);
                            const uint32_t blockId = blockOff + blockRow[(x >> 4u) & 3u];
                            const uint32_t addr = ((page << 13u) + ((blockId >> 5u) << 13u) + (blockId & 0x1Fu) * 256u +
                                                   colOff + static_cast<uint32_t>(colRow[x & 0x0Fu]) * 2u) &
                                                  kVramMask16;
                            uint16_t raw;
                            std::memcpy(&raw, vram + addr, 2u);
                            dst[y * w + x] = Rgba5551ToRgba8888(raw);
                        }
                    }
                }
                else
                {
                    for (uint32_t y = 0u; y < h; ++y)
                        for (uint32_t x = 0u; x < w; ++x)
                            dst[y * w + x] = ReadVramPixel(k.tpsm, tbp0, bw, x, y);
                }
                glPixelStorei(GL_UNPACK_ALIGNMENT, 4);
                glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, w, h, GL_RGBA, GL_UNSIGNED_BYTE, dst);
                ++dgTexUploadCalls;
            }
        }
        entry.uploadedGen = writeEpoch;
        entry.pageStart = startPage;
        entry.pageHashes.resize(pages);
        for (uint32_t i = 0u; i < pages; ++i)
            entry.pageHashes[i] = PageContentHash(startPage + i);
        if (perfOn)
            rtTexUpNs += static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - t0).count());
        return entry.glTex;
    }

    static int getPreScaleSrcMode(uint8_t abe, uint64_t alpha, uint8_t pabe) noexcept
    {
        if (abe == 0u || pabe != 0u)
            return 0;
        const uint8_t a = static_cast<uint8_t>(alpha & 0x3u);
        const uint8_t b = static_cast<uint8_t>((alpha >> 2u) & 0x3u);
        const uint8_t c = static_cast<uint8_t>((alpha >> 4u) & 0x3u);
        const uint8_t d = static_cast<uint8_t>((alpha >> 6u) & 0x3u);
        if ((a == 0u && b == 2u && (d == 1u || d == 2u)) ||
            (a == 2u && b == 0u && d == 1u))
        {
            if (c == 0u) return 1;
            if (c == 2u) return 2;
        }
        return 0;
    }

    static bool isHardwareBlendSupported(uint8_t abe, uint64_t alpha, uint8_t pabe) noexcept
    {
        if (abe == 0u)
            return true;
        const uint8_t a = static_cast<uint8_t>(alpha & 0x3u);
        const uint8_t b = static_cast<uint8_t>((alpha >> 2u) & 0x3u);
        const uint8_t c = static_cast<uint8_t>((alpha >> 4u) & 0x3u);
        const uint8_t d = static_cast<uint8_t>((alpha >> 6u) & 0x3u);
        const uint8_t fix = static_cast<uint8_t>((alpha >> 32u) & 0xFFu);

        if (c == 1u) // Destination alpha scales by Ad / 128 (cannot use GL_DST_ALPHA = Ad / 255)
            return false;
        if (c == 2u && fix > 128u && getPreScaleSrcMode(abe, alpha, pabe) == 0)
            return false;
        if (pabe != 0u && !(a == 0u && b == 1u && c == 0u && d == 1u))
            return false;

        if (a == b)
            return true;
        return (a == 0u && b == 1u && d == 1u) ||
               (a == 0u && b == 2u && d == 1u) ||
               (a == 0u && b == 2u && d == 2u) ||
               (a == 2u && b == 0u && d == 1u) ||
               (a == 1u && b == 0u && d == 2u) ||
               (a == 0u && b == 1u && d == 2u) ||
               (a == 1u && b == 2u && d == 0u) ||
               (a == 1u && b == 2u && d == 2u) ||
               (a == 2u && b == 1u && d == 1u) ||
               (a == 1u && b == 0u && d == 0u) ||
               (a == 2u && b == 0u && d == 0u) ||
               (a == 2u && b == 1u && d == 0u) ||
               (a == 2u && b == 0u && d == 2u) ||
               (a == 2u && b == 1u && d == 2u);
    }

    void ApplyBlendState(const GlDrawKey &k, RtStateCache &sc)
    {
        if (k.abe == 0u)
        {
            if (sc.blendEnabled != 0)
            {
                glDisable(GL_BLEND);
                sc.blendEnabled = 0;
            }
            return;
        }
        if (sc.blendEnabled != 1)
        {
            glEnable(GL_BLEND);
            sc.blendEnabled = 1;
        }
        const uint8_t a = static_cast<uint8_t>(k.alpha & 0x3u);
        const uint8_t b = static_cast<uint8_t>((k.alpha >> 2u) & 0x3u);
        const uint8_t c = static_cast<uint8_t>((k.alpha >> 4u) & 0x3u);
        const uint8_t d = static_cast<uint8_t>((k.alpha >> 6u) & 0x3u);
        const uint8_t fix = static_cast<uint8_t>((k.alpha >> 32u) & 0xFFu);

        GLenum cSrc = GL_ONE;
        GLenum cOneMinus = GL_ZERO;
        if (getPreScaleSrcMode(k.abe, k.alpha, k.pabe) != 0)
        {
            cSrc = GL_ONE;
            cOneMinus = GL_ZERO;
        }
        else if (c == 0u)
        {
            cSrc = GL_SRC1_ALPHA;
            cOneMinus = GL_ONE_MINUS_SRC1_ALPHA;
        }
        else if (c == 1u)
        {
            cSrc = GL_DST_ALPHA;
            cOneMinus = GL_ONE_MINUS_DST_ALPHA;
        }
        else
        {
            const float fixF = std::clamp(static_cast<float>(fix) / 128.0f, 0.0f, 1.0f);
            if (!sc.blendColorValid || sc.blendColorFix != fixF)
            {
                glBlendColor(fixF, fixF, fixF, fixF);
                sc.blendColorFix = fixF;
                sc.blendColorValid = true;
            }
            cSrc = GL_CONSTANT_ALPHA;
            cOneMinus = GL_ONE_MINUS_CONSTANT_ALPHA;
        }

        GLenum eq = GL_FUNC_ADD;
        GLenum srcFactor = GL_ONE;
        GLenum dstFactor = GL_ZERO;

        if (a == b)
        {
            eq = GL_FUNC_ADD;
            srcFactor = (d == 0u) ? GL_ONE : GL_ZERO;
            dstFactor = (d == 1u) ? GL_ONE : GL_ZERO;
        }
        else if (a == 0u && b == 1u && d == 1u) // (Cs - Cd) * C + Cd
        {
            eq = GL_FUNC_ADD;
            srcFactor = cSrc;
            dstFactor = cOneMinus;
        }
        else if (a == 0u && b == 2u && d == 1u) // Cs * C + Cd
        {
            eq = GL_FUNC_ADD;
            srcFactor = cSrc;
            dstFactor = GL_ONE;
        }
        else if (a == 0u && b == 2u && d == 2u) // Cs * C
        {
            eq = GL_FUNC_ADD;
            srcFactor = cSrc;
            dstFactor = GL_ZERO;
        }
        else if (a == 2u && b == 0u && d == 1u) // Cd - Cs * C
        {
            eq = GL_FUNC_REVERSE_SUBTRACT;
            srcFactor = cSrc;
            dstFactor = GL_ONE;
        }
        else if (a == 1u && b == 0u && d == 2u) // (Cd - Cs) * C
        {
            eq = GL_FUNC_REVERSE_SUBTRACT;
            srcFactor = cSrc;
            dstFactor = cSrc;
        }
        else if (a == 0u && b == 1u && d == 2u) // (Cs - Cd) * C
        {
            eq = GL_FUNC_SUBTRACT;
            srcFactor = cSrc;
            dstFactor = cSrc;
        }
        else if (a == 1u && b == 2u && d == 0u) // Cd * C + Cs
        {
            eq = GL_FUNC_ADD;
            srcFactor = GL_ONE;
            dstFactor = cSrc;
        }
        else if (a == 1u && b == 2u && d == 2u) // Cd * C
        {
            eq = GL_FUNC_ADD;
            srcFactor = GL_ZERO;
            dstFactor = cSrc;
        }
        else if (a == 2u && b == 1u && d == 1u) // Cd * (1 - C)
        {
            eq = GL_FUNC_ADD;
            srcFactor = GL_ZERO;
            dstFactor = cOneMinus;
        }
        else if (a == 1u && b == 0u && d == 0u) // (Cd - Cs) * C + Cs = Cs * (1 - C) + Cd * C
        {
            eq = GL_FUNC_ADD;
            srcFactor = cOneMinus;
            dstFactor = cSrc;
        }
        else if (a == 2u && b == 0u && d == 0u) // -Cs * C + Cs = Cs * (1 - C)
        {
            eq = GL_FUNC_ADD;
            srcFactor = cOneMinus;
            dstFactor = GL_ZERO;
        }
        else if (a == 2u && b == 1u && d == 0u) // -Cd * C + Cs = Cs - Cd * C
        {
            eq = GL_FUNC_SUBTRACT;
            srcFactor = GL_ONE;
            dstFactor = cSrc;
        }
        else if (a == 2u && (b == 0u || b == 1u) && d == 2u) // -(Cs|Cd) * C <= 0 -> clamped to 0
        {
            eq = GL_FUNC_ADD;
            srcFactor = GL_ZERO;
            dstFactor = GL_ZERO;
        }
        else
        {
            eq = GL_FUNC_ADD;
            srcFactor = cSrc;
            dstFactor = cOneMinus;
        }

        if (sc.blendEqRgb != eq || sc.blendEqAlpha != GL_FUNC_ADD)
        {
            glBlendEquationSeparate(eq, GL_FUNC_ADD);
            sc.blendEqRgb = eq;
            sc.blendEqAlpha = GL_FUNC_ADD;
        }
        if (sc.blendSrcRgb != srcFactor || sc.blendDstRgb != dstFactor ||
            sc.blendSrcAlpha != GL_ONE || sc.blendDstAlpha != GL_ZERO)
        {
            glBlendFuncSeparate(srcFactor, dstFactor, GL_ONE, GL_ZERO);
            sc.blendSrcRgb = srcFactor;
            sc.blendDstRgb = dstFactor;
            sc.blendSrcAlpha = GL_ONE;
            sc.blendDstAlpha = GL_ZERO;
        }
    }

    void EnsurePipelineBound(RtStateCache &sc, GLuint wantProgram, GLuint wantVao)
    {
        if (sc.cullFaceEnabled != 0)
        {
            glDisable(GL_CULL_FACE);
            sc.cullFaceEnabled = 0;
        }
        if (sc.scissorTestEnabled != 1)
        {
            glEnable(GL_SCISSOR_TEST);
            sc.scissorTestEnabled = 1;
        }
        if (sc.depthTestEnabled != 1)
        {
            glEnable(GL_DEPTH_TEST);
            sc.depthTestEnabled = 1;
        }
        if (glPrimitiveRestartIndex && sc.primRestartEnabled != 1)
        {
            glEnable(GL_PRIMITIVE_RESTART);
            glPrimitiveRestartIndex(kPrimRestartIdx);
            sc.primRestartEnabled = 1;
        }
        sc.initialized = true;
        if (sc.boundVao != wantVao)
        {
            glBindVertexArray(wantVao);
            sc.boundVao = wantVao;
        }
        if (sc.boundProgram != wantProgram)
        {
            glUseProgram(wantProgram);
            sc.boundProgram = wantProgram;
        }
    }

    bool PrepareDrawState(const GlDrawKey &k,
                          GLuint wantProgram,
                          GLuint wantVao,
                          RtStateCache &sc,
                          bool &outDynamicAte,
                          uint8_t &outAfail,
                          bool &outWR,
                          bool &outWG,
                          bool &outWB,
                          bool &outWA,
                          bool &outZWrite,
                          GLint &outLocAteMode,
                          int &outProgIdx)
    {
        PS2_TRACY_ZONE_N("gs_PrepareDrawState");
        static thread_local const bool s_blendAuditOn = msae_perf::enabled();
        const uint8_t ate = static_cast<uint8_t>(k.test & 0x1u);
        const uint8_t atst = static_cast<uint8_t>((k.test >> 1u) & 0x7u);
        const uint8_t aref = static_cast<uint8_t>((k.test >> 4u) & 0xFFu);
        const uint8_t afail = static_cast<uint8_t>((k.test >> 12u) & 0x3u);

        if (ate && atst == 0u && afail == 0u)
        {
            ++dgSkipAte;
            return false;
        }

        if (wantProgram == gsProgram && k.tme != 0u && k.tbp0 != k.fbp)
        {
            auto it = shadowFrames.find(k.tbp0);
            if (it != shadowFrames.end() &&
                !it->second.shadowApplied &&
                it->second.valid &&
                it->second.hasVehicleCaster &&
                !it->second.casterIndices.empty() &&
                currentDrainCmdSeq >= it->second.readyAfterCmd)
            {
                TryRunDynamicShadowPass(it->second);
            }
        }

        const uint32_t neededH = std::max<uint32_t>(512u, static_cast<uint32_t>(k.scY1) + 1u);
        const auto tFbo0 = s_blendAuditOn ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{};
        if (!sc.colorTarget || sc.fbp != k.fbp || sc.fbw != k.fbw || sc.fpsm != k.fpsm || sc.zbp != k.zbp || sc.fbH < neededH)
        {
            FboEntry *colorTarget = nullptr;
            const GLuint fbo = BindFbo(k.fbp, k.fbw, k.fpsm, k.zbp, neededH, colorTarget);
            sc.boundFbo = fbo;
            sc.colorTarget = colorTarget;
            sc.fbp = k.fbp;
            sc.fbw = k.fbw;
            sc.fpsm = k.fpsm;
            sc.zbp = k.zbp;
            sc.fbW = colorTarget->width;
            sc.fbH = colorTarget->height;
            ++fboGpuWrittenGen;
            EnsurePipelineBound(sc, wantProgram, wantVao);
            if (s_blendAuditOn)
                ++rtFboBinds;
        }
        else
        {
            EnsurePipelineBound(sc, wantProgram, wantVao);
        }
        if (s_blendAuditOn)
            rtFboBindNs += static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(
                                                    std::chrono::steady_clock::now() - tFbo0)
                                                    .count());
        sc.colorTarget->lastGpuWriteGen = ++writeEpoch;
        {
            const uint32_t fbpBit = k.fbp & 511u;
            const uint64_t fbpMask = 1ull << (fbpBit & 63u);
            if ((fboGpuWrittenPageBits[fbpBit >> 6u] & fbpMask) == 0ull)
            {
                fboGpuWrittenPageBits[fbpBit >> 6u] |= fbpMask;
                ++fboGpuWrittenGen;
            }
            if (sc.lastTexValid && (sc.lastTexTbp0 >> 5u) == k.fbp)
                sc.lastTexValid = false;
        }
        if (k.fbw >= 8u)
            lastWrittenMainFbp = k.fbp;

        const uint8_t date = static_cast<uint8_t>((k.test >> 14u) & 0x1u);
        const uint8_t datm = static_cast<uint8_t>((k.test >> 15u) & 0x1u);
        const bool needDateTex = (date != 0u) && (k.fpsm == GS_PSM_CT32 || k.fpsm == GS_PSM_CT16 || k.fpsm == GS_PSM_CT16S);
        const bool useShaderBlend = (k.abe != 0u) && !isHardwareBlendSupported(k.abe, k.alpha, k.pabe);
        if (s_blendAuditOn)
        {
            if (needDateTex)
                ++rtDateCopyDraws;
            if (useShaderBlend)
                ++rtShaderBlendDraws;
            const uint8_t ba = static_cast<uint8_t>(k.alpha & 0x3u);
            const uint8_t bb = static_cast<uint8_t>((k.alpha >> 2u) & 0x3u);
            const uint8_t bc = static_cast<uint8_t>((k.alpha >> 4u) & 0x3u);
            const uint8_t bd = static_cast<uint8_t>((k.alpha >> 6u) & 0x3u);
            if (needDateTex || useShaderBlend)
            {
                const uint32_t idx = (date & 1u) | ((datm & 1u) << 1u) | (ba << 3u) | (bb << 5u) |
                                     (bc << 7u) | (bd << 9u) | ((k.pabe & 1u) << 11u);
                if (idx < 32u)
                    ++rtBlendHistogram[idx];
            }
        }
        const int sx0 = std::max<int>(0, static_cast<int>(k.scX0));
        const int sy0 = std::max<int>(0, static_cast<int>(k.scY0));
        const int sx1 = std::min<int>(static_cast<int>(sc.fbW) - 1, static_cast<int>(k.scX1));
        const int sy1 = std::min<int>(static_cast<int>(sc.fbH) - 1, static_cast<int>(k.scY1));
        if (sx1 < sx0 || sy1 < sy0)
        {
            ++dgSkipScissor;
            return false;
        }

        if (needDateTex || useShaderBlend)
        {
            const auto tCopy0 = s_blendAuditOn ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{};
            const uint32_t copyW = sc.fbW * resScale;
            const uint32_t copyH = sc.fbH * resScale;
            const int rs = static_cast<int>(resScale);
            const GLint copyX = static_cast<GLint>(sx0 * rs);
            const GLint copyY = static_cast<GLint>(sy0 * rs);
            const GLsizei subW = static_cast<GLsizei>((sx1 - sx0 + 1) * rs);
            const GLsizei subH = static_cast<GLsizei>((sy1 - sy0 + 1) * rs);
            glActiveTexture(GL_TEXTURE3);
            if (dateCopyTex == 0u || dateCopyW != copyW || dateCopyH != copyH)
            {
                if (dateCopyTex != 0u)
                    glDeleteTextures(1, &dateCopyTex);
                glGenTextures(1, &dateCopyTex);
                glBindTexture(GL_TEXTURE_2D, dateCopyTex);
                allocTex2DStorage(GL_RGBA8, 1, static_cast<GLsizei>(copyW), static_cast<GLsizei>(copyH),
                                  GL_RGBA, GL_UNSIGNED_BYTE);
                glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
                glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
                dateCopyW = copyW;
                dateCopyH = copyH;
            }
            glBindTexture(GL_TEXTURE_2D, dateCopyTex);
            glCopyTexSubImage2D(GL_TEXTURE_2D, 0, copyX, copyY, copyX, copyY, subW, subH);
            if (s_blendAuditOn)
                rtDateCopyNs += static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(
                                                        std::chrono::steady_clock::now() - tCopy0)
                                                        .count());
        }

        if (sc.sx0 != sx0 || sc.sy0 != sy0 || sc.sx1 != sx1 || sc.sy1 != sy1)
        {
            const int rs = static_cast<int>(resScale);
            glScissor(sx0 * rs, sy0 * rs, (sx1 - sx0 + 1) * rs, (sy1 - sy0 + 1) * rs);
            sc.sx0 = sx0; sc.sy0 = sy0; sc.sx1 = sx1; sc.sy1 = sy1;
        }

        const uint8_t ztst = static_cast<uint8_t>((k.test >> 17u) & 0x3u);
        if (sc.ztst != ztst)
        {
            static constexpr GLenum kDepthFuncs[4] = {GL_NEVER, GL_ALWAYS, GL_GEQUAL, GL_GREATER};
            glDepthFunc(kDepthFuncs[ztst & 3u]);
            sc.ztst = ztst;
        }

        bool wR = (k.fbmsk & 0x000000FFu) == 0u;
        bool wG = (k.fbmsk & 0x0000FF00u) == 0u;
        bool wB = (k.fbmsk & 0x00FF0000u) == 0u;
        bool wA = (k.fpsm != GS_PSM_CT24) && ((k.fbmsk & 0xFF000000u) == 0u);
        bool zWrite = (k.zmask == 0u);
        if (ate && atst == 0u)
        {
            if (afail == 1u) zWrite = false;
            else if (afail == 2u) wR = wG = wB = wA = false;
            else if (afail == 3u) { zWrite = false; if (k.fpsm == GS_PSM_CT32) wA = false; }
        }

        bool isPaletted = false;
        bool hwSample = false;
        uint32_t actualW = k.texW;
        uint32_t actualH = k.texH;
        bool isRtt = false;
        GLuint boundTex = fallbackWhiteTex;
        GLuint boundClut = fallbackClutTex;
        const auto tTex0 = s_blendAuditOn ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{};
        if (k.tme)
        {
            if (sc.lastTexValid &&
                sc.lastTexTbp0 == k.tbp0 &&
                sc.lastTexCbp == k.cbp &&
                sc.lastTexW == k.texW &&
                sc.lastTexH == k.texH &&
                sc.lastTexTbw == k.tbw &&
                sc.lastTexTpsm == k.tpsm &&
                sc.lastTexCpsm == k.cpsm &&
                sc.lastTexCsm == k.csm &&
                sc.lastTexCsa == k.csa &&
                sc.lastTexClamp == k.clamp &&
                sc.lastTexTa0 == k.ta0 &&
                sc.lastTexTa1 == k.ta1 &&
                sc.lastTexAem == k.aem &&
                sc.lastTexFst == k.fst &&
                sc.lastTexLinearFilter == k.linearFilter &&
                sc.lastTexVramEpoch == vramUploadEpoch &&
                sc.lastTexClutEpoch == rtClutEpoch &&
                sc.lastTexHostEvictGen == hostRgbaCacheEvictGen &&
                sc.lastTexFboGpuWrittenGen == fboGpuWrittenGen)
            {
                boundTex = sc.lastBoundTex;
                boundClut = sc.lastBoundClut;
                hwSample = sc.lastHwSample;
                isPaletted = sc.lastIsPaletted;
                actualW = sc.lastActualW;
                actualH = sc.lastActualH;
                isRtt = sc.lastIsRtt;
            }
            else
            {
                const uint32_t wrapS = static_cast<uint32_t>(k.clamp & 0x3u);
                const uint32_t wrapT = static_cast<uint32_t>((k.clamp >> 2u) & 0x3u);
                const bool allowHwSample = (hwTexCacheEnabled && k.fst == 0 && k.linearFilter != 0) ||
                                           !texReplacementPaths.empty();
                if (allowHwSample && wrapS <= 1u && wrapT <= 1u)
                {
                    const GLuint hwTex = GetOrUploadHwRgbaTexture(k);
                    if (hwTex != 0u)
                    {
                        boundTex = hwTex;
                        hwSample = true;
                    }
                }
                if (!hwSample)
                {
                    boundTex = GetOrUploadTexture(k, isPaletted, actualW, actualH, isRtt);
                    if (isPaletted)
                        boundClut = GetOrUploadClut(k);
                }
                sc.lastTexValid = true;
                sc.lastTexTbp0 = k.tbp0;
                sc.lastTexCbp = k.cbp;
                sc.lastTexW = k.texW;
                sc.lastTexH = k.texH;
                sc.lastTexTbw = k.tbw;
                sc.lastTexTpsm = k.tpsm;
                sc.lastTexCpsm = k.cpsm;
                sc.lastTexCsm = k.csm;
                sc.lastTexCsa = k.csa;
                sc.lastTexClamp = k.clamp;
                sc.lastTexTa0 = k.ta0;
                sc.lastTexTa1 = k.ta1;
                sc.lastTexAem = k.aem;
                sc.lastTexFst = k.fst;
                sc.lastTexLinearFilter = k.linearFilter;
                sc.lastTexVramEpoch = vramUploadEpoch;
                sc.lastTexClutEpoch = rtClutEpoch;
                sc.lastTexHostEvictGen = hostRgbaCacheEvictGen;
                sc.lastTexFboGpuWrittenGen = fboGpuWrittenGen;
                sc.lastBoundTex = boundTex;
                sc.lastBoundClut = boundClut;
                sc.lastHwSample = hwSample;
                sc.lastIsPaletted = isPaletted;
                sc.lastActualW = actualW;
                sc.lastActualH = actualH;
                sc.lastIsRtt = isRtt;
            }
        }
        if (s_blendAuditOn)
        {
            rtTexBindNs += static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(
                                                     std::chrono::steady_clock::now() - tTex0)
                                                     .count());
            if (k.tme)
                ++rtTexBinds;
        }

        const GLuint wantT0 = (k.tme && !hwSample && isPaletted) ? boundTex : fallbackIdxTex;
        const GLuint wantT1 = (!hwSample && isPaletted) ? boundClut : fallbackClutTex;
        const GLuint wantT2 = (k.tme && (hwSample || !isPaletted)) ? boundTex : fallbackWhiteTex;
        if (sc.tex0 != wantT0)
        {
            glActiveTexture(GL_TEXTURE0);
            glBindTexture(GL_TEXTURE_2D, wantT0);
            sc.tex0 = wantT0;
        }
        if (sc.tex1 != wantT1)
        {
            glActiveTexture(GL_TEXTURE1);
            glBindTexture(GL_TEXTURE_2D, wantT1);
            sc.tex1 = wantT1;
        }
        if (sc.tex2 != wantT2)
        {
            glActiveTexture(GL_TEXTURE2);
            glBindTexture(GL_TEXTURE_2D, wantT2);
            sc.tex2 = wantT2;
        }

        int texaMode = 0;
        if (!hwSample && !isPaletted && k.tme)
        {
            if (k.tpsm == GS_PSM_CT24) texaMode = 1;
            else if (k.tpsm == GS_PSM_CT16 || k.tpsm == GS_PSM_CT16S) texaMode = 2;
        }

        GsStateUbo ubo{};
        ubo.invFbSizeAndPad[0] = 1.0f / static_cast<float>(sc.fbW);
        ubo.invFbSizeAndPad[1] = 1.0f / static_cast<float>(sc.fbH);
        ubo.fogColorAndPad[0] = k.fogR / 255.0f;
        ubo.fogColorAndPad[1] = k.fogG / 255.0f;
        ubo.fogColorAndPad[2] = k.fogB / 255.0f;
        ubo.texaParamsAndPad[0] = k.ta0 / 255.0f;
        ubo.texaParamsAndPad[1] = k.ta1 / 255.0f;
        ubo.texaParamsAndPad[2] = k.aem ? 1.0f : 0.0f;
        ubo.texSizes[0] = static_cast<int32_t>(k.texW);
        ubo.texSizes[1] = static_cast<int32_t>(k.texH);
        ubo.texSizes[2] = static_cast<int32_t>(actualW);
        ubo.texSizes[3] = static_cast<int32_t>(actualH);
        ubo.clampBounds[0] = static_cast<int32_t>((k.clamp >> 4u) & 0x3FFu);
        ubo.clampBounds[1] = static_cast<int32_t>((k.clamp >> 14u) & 0x3FFu);
        ubo.clampBounds[2] = static_cast<int32_t>((k.clamp >> 24u) & 0x3FFu);
        ubo.clampBounds[3] = static_cast<int32_t>((k.clamp >> 34u) & 0x3FFu);
        ubo.alphaParams[0] = static_cast<int32_t>(k.alpha & 0x3u);
        ubo.alphaParams[1] = static_cast<int32_t>((k.alpha >> 2u) & 0x3u);
        ubo.alphaParams[2] = static_cast<int32_t>((k.alpha >> 4u) & 0x3u);
        ubo.alphaParams[3] = static_cast<int32_t>((k.alpha >> 6u) & 0x3u);
        ubo.wrapAndModes[0] = static_cast<int32_t>(k.clamp & 0x3u);
        ubo.wrapAndModes[1] = static_cast<int32_t>((k.clamp >> 2u) & 0x3u);
        ubo.wrapAndModes[2] = static_cast<int32_t>(k.tme);
        ubo.wrapAndModes[3] = static_cast<int32_t>(k.fst);
        ubo.texFlags[0] = isPaletted ? 1 : 0;
        ubo.texFlags[1] = static_cast<int32_t>(k.linearFilter);
        ubo.texFlags[2] = anisoLevel;
        ubo.texFlags[3] = hwSample ? 1 : 0;
        ubo.tfxFlags[0] = static_cast<int32_t>(k.tfx);
        ubo.tfxFlags[1] = static_cast<int32_t>(k.tcc);
        ubo.tfxFlags[2] = static_cast<int32_t>(k.fge);
        ubo.tfxFlags[3] = isRtt ? static_cast<int32_t>(resScale) : 1;
        ubo.ateFlags[0] = static_cast<int32_t>(ate);
        ubo.ateFlags[1] = static_cast<int32_t>(atst);
        ubo.ateFlags[2] = static_cast<int32_t>(aref);
        ubo.ateFlags[3] = static_cast<int32_t>(k.fba);
        ubo.miscFlags[0] = static_cast<int32_t>(k.pabe);
        ubo.miscFlags[1] = texaMode;
        ubo.miscFlags[2] = needDateTex ? 1 : 0;
        ubo.miscFlags[3] = static_cast<int32_t>(datm);
        ubo.blendFlags[0] = useShaderBlend ? 1 : 0;
        ubo.blendFlags[1] = static_cast<int32_t>((k.alpha >> 32u) & 0xFFu);
        ubo.blendFlags[2] = (k.fpsm == GS_PSM_CT24) ? 1 : 0;
        ubo.blendFlags[3] = getPreScaleSrcMode(k.abe, k.alpha, k.pabe);

        if (!sc.gsUboValid || std::memcmp(&ubo, &sc.lastGsUbo, sizeof(ubo)) != 0)
        {
            if (uboStateEnabled && stateUboPersistentPtr && glBindBufferRange)
            {
                EnsurePersistentStateUboSpace(stateUboStride, /*drainBeforeWrap=*/false);
                std::memcpy(stateUboPersistentPtr + stateUboCursor, &ubo, sizeof(ubo));
                glBindBufferRange(GL_UNIFORM_BUFFER, 0u, stateUbo,
                                  static_cast<GLintptr>(stateUboCursor),
                                  static_cast<GLsizeiptr>(sizeof(GsStateUbo)));
                stateUboCursor += stateUboStride;
            }
            else
            {
                glBindBuffer(GL_UNIFORM_BUFFER, stateUbo);
                glBufferSubData(GL_UNIFORM_BUFFER, 0, static_cast<GLsizeiptr>(sizeof(GsStateUbo)), &ubo);
                if (glBindBufferBase)
                    glBindBufferBase(GL_UNIFORM_BUFFER, 0u, stateUbo);
            }
            sc.lastGsUbo = ubo;
            sc.gsUboValid = true;
        }

        if (useShaderBlend)
        {
            if (sc.abe != 0u)
            {
                if (sc.blendEnabled != 0)
                {
                    glDisable(GL_BLEND);
                    sc.blendEnabled = 0;
                }
                sc.abe = 0u;
            }
        }
        else if (sc.abe != k.abe || (k.abe && (sc.alpha != k.alpha || sc.pabe != k.pabe)))
        {
            ApplyBlendState(k, sc);
            sc.abe = k.abe;
            sc.alpha = k.alpha;
            sc.pabe = k.pabe;
        }

        outDynamicAte = (ate != 0u) && (atst >= 2u);
        outAfail = afail;
        outWR = wR;
        outWG = wG;
        outWB = wB;
        outWA = wA;
        outZWrite = zWrite;
        outProgIdx = (wantProgram == gsVu1ReflProgram && gsVu1ReflProgram != 0u) ? 2 : ((wantProgram == gsVu1Program) ? 1 : 0);
        outLocAteMode = (outProgIdx == 2) ? locVu1ReflAteDiscardMode : ((outProgIdx == 1) ? locVu1AteDiscardMode : locAteDiscardMode);
        return true;
    }

    template <typename EmitPassFn>
    void EmitTwoPassOrSingle(const GlDrawKey &k,
                             RtStateCache &sc,
                             bool dynamicAte,
                             uint8_t afail,
                             bool wR,
                             bool wG,
                             bool wB,
                             bool wA,
                             bool zWrite,
                             GLint locAteMode,
                             int progIdx,
                             EmitPassFn &&emitPass)
    {
        auto setMasks = [&](bool mr, bool mg, bool mb, bool ma, bool mz)
        {
            const uint8_t cBits = (mr ? 1u : 0u) | (mg ? 2u : 0u) | (mb ? 4u : 0u) | (ma ? 8u : 0u);
            if (sc.colorMaskBits != cBits)
            {
                glColorMask(mr ? GL_TRUE : GL_FALSE, mg ? GL_TRUE : GL_FALSE, mb ? GL_TRUE : GL_FALSE, ma ? GL_TRUE : GL_FALSE);
                sc.colorMaskBits = cBits;
            }
            const uint8_t dVal = mz ? 1u : 0u;
            if (sc.depthMaskVal != dVal)
            {
                glDepthMask(mz ? GL_TRUE : GL_FALSE);
                sc.depthMaskVal = dVal;
            }
        };

        ++dgDrawCalls;
        if (dynamicAte && afail != 0u)
            ++dgTwoPass;
        if (!dynamicAte)
        {
            if (sc.lastAteMode[progIdx] != 0)
            {
                glUniform1i(locAteMode, 0);
                sc.lastAteMode[progIdx] = 0;
            }
            setMasks(wR, wG, wB, wA, zWrite);
            emitPass();
        }
        else if (afail == 0u)
        {
            if (sc.lastAteMode[progIdx] != 1)
            {
                glUniform1i(locAteMode, 1);
                sc.lastAteMode[progIdx] = 1;
            }
            setMasks(wR, wG, wB, wA, zWrite);
            emitPass();
        }
        else
        {
            if (sc.lastAteMode[progIdx] != 1)
            {
                glUniform1i(locAteMode, 1);
                sc.lastAteMode[progIdx] = 1;
            }
            setMasks(wR, wG, wB, wA, zWrite);
            emitPass();

            if (sc.lastAteMode[progIdx] != 2)
            {
                glUniform1i(locAteMode, 2);
                sc.lastAteMode[progIdx] = 2;
            }
            if (afail == 1u)
                setMasks(wR, wG, wB, wA, false);
            else if (afail == 2u)
                setMasks(false, false, false, false, zWrite);
            else
                setMasks(wR, wG, wB, (k.fpsm != GS_PSM_CT32) && wA, false);
            emitPass();
        }
    }

    void ExecuteDrawPreloaded(const GlDrawKey &k, GLint firstVtx, uint32_t vtxCount, RtStateCache &sc)
    {
        bool dynamicAte = false, wR = true, wG = true, wB = true, wA = true, zWrite = true;
        uint8_t afail = 0u;
        GLint locAteMode = -1;
        int progIdx = 0;
        if (!PrepareDrawState(k, gsProgram, vao, sc, dynamicAte, afail, wR, wG, wB, wA, zWrite, locAteMode, progIdx))
            return;
        EmitTwoPassOrSingle(k, sc, dynamicAte, afail, wR, wG, wB, wA, zWrite, locAteMode, progIdx, [&]()
        {
            glDrawArrays(GL_TRIANGLES, firstVtx, static_cast<GLsizei>(vtxCount));
        });
    }

    void ExecuteMultiDrawArrays(const GlDrawKey &k, const GLint *firsts, const GLsizei *counts, GLsizei drawCount, RtStateCache &sc)
    {
        if (drawCount <= 1 || !multiDrawEnabled || !glMultiDrawArrays)
        {
            for (GLsizei i = 0; i < drawCount; ++i)
                ExecuteDrawPreloaded(k, firsts[i], static_cast<uint32_t>(counts[i]), sc);
            return;
        }
        bool dynamicAte = false, wR = true, wG = true, wB = true, wA = true, zWrite = true;
        uint8_t afail = 0u;
        GLint locAteMode = -1;
        int progIdx = 0;
        if (!PrepareDrawState(k, gsProgram, vao, sc, dynamicAte, afail, wR, wG, wB, wA, zWrite, locAteMode, progIdx))
            return;
        EmitTwoPassOrSingle(k, sc, dynamicAte, afail, wR, wG, wB, wA, zWrite, locAteMode, progIdx, [&]()
        {
            glMultiDrawArrays(GL_TRIANGLES, firsts, counts, drawCount);
        });
    }

    void ExecuteMultiDrawStripElements(const GlDrawKey &k,
                                       GLuint wantProgram,
                                       GLuint wantVao,
                                       uint64_t vu1UboOffset,
                                       const GLsizei *counts,
                                       const void *const *indices,
                                       const GLint *baseVertices,
                                       GLsizei drawCount,
                                       RtStateCache &sc)
    {
        bool dynamicAte = false, wR = true, wG = true, wB = true, wA = true, zWrite = true;
        uint8_t afail = 0u;
        GLint locAteMode = -1;
        int progIdx = 0;
        if (!PrepareDrawState(k, wantProgram, wantVao, sc, dynamicAte, afail, wR, wG, wB, wA, zWrite, locAteMode, progIdx))
            return;
        const bool isVu1Prog = (wantProgram == gsVu1Program) || (gsVu1ReflProgram != 0u && wantProgram == gsVu1ReflProgram);
        if (isVu1Prog && vu1UboOffset != UINT64_MAX && sc.lastVu1UboOffset != vu1UboOffset)
        {
            if (glBindBufferRange)
            {
                glBindBufferRange(GL_UNIFORM_BUFFER, 1u, vu1BatchUbo,
                                  static_cast<GLintptr>(vu1UboOffset),
                                  static_cast<GLsizeiptr>(static_cast<size_t>(kGpuVu1MaxBatches) * sizeof(Vu1BatchData)));
            }
            sc.lastVu1UboOffset = vu1UboOffset;
        }
        if (gsVu1ReflProgram != 0u && wantProgram == gsVu1ReflProgram)
        {
            float sunDir[3] = {0.35f, -0.82f, 0.45f};
            float ambRgb[3] = {0.28f, 0.34f, 0.44f};
            {
                std::lock_guard<std::mutex> lock(shadowLightingMutex);
                if (hasLatestShadowLighting)
                {
                    std::memcpy(sunDir, latestShadowSunDir, sizeof(sunDir));
                    std::memcpy(ambRgb, latestShadowAmbient, sizeof(ambRgb));
                }
            }
            const bool sunChanged = !sc.reflLightingValid ||
                                    sunDir[0] != sc.lastReflSunDir[0] ||
                                    sunDir[1] != sc.lastReflSunDir[1] ||
                                    sunDir[2] != sc.lastReflSunDir[2];
            const bool ambChanged = !sc.reflLightingValid ||
                                    ambRgb[0] != sc.lastReflAmbientRgb[0] ||
                                    ambRgb[1] != sc.lastReflAmbientRgb[1] ||
                                    ambRgb[2] != sc.lastReflAmbientRgb[2];
            if (sunChanged && locVu1ReflSunDir >= 0)
            {
                glUniform3f(locVu1ReflSunDir, sunDir[0], sunDir[1], sunDir[2]);
                std::memcpy(sc.lastReflSunDir, sunDir, sizeof(sunDir));
            }
            if (ambChanged && locVu1ReflAmbientRgb >= 0)
            {
                glUniform3f(locVu1ReflAmbientRgb, ambRgb[0], ambRgb[1], ambRgb[2]);
                std::memcpy(sc.lastReflAmbientRgb, ambRgb, sizeof(ambRgb));
            }
            sc.reflLightingValid = true;
        }
        EmitTwoPassOrSingle(k, sc, dynamicAte, afail, wR, wG, wB, wA, zWrite, locAteMode, progIdx, [&]()
        {
            if (drawCount > 1 && multiDrawEnabled && glMultiDrawElementsBaseVertex && baseVertices)
            {
                glMultiDrawElementsBaseVertex(GL_TRIANGLE_STRIP, counts, GL_UNSIGNED_INT, indices, drawCount, baseVertices);
            }
            else if (drawCount > 1 && multiDrawEnabled && glMultiDrawElements)
            {
                glMultiDrawElements(GL_TRIANGLE_STRIP, counts, GL_UNSIGNED_INT, indices, drawCount);
            }
            else
            {
                for (GLsizei i = 0; i < drawCount; ++i)
                    glDrawElements(GL_TRIANGLE_STRIP, counts[i], GL_UNSIGNED_INT, indices[i]);
            }
        });
    }

    void ExecuteClearFramebuffer(const GSContext &ctx, uint32_t rgba)
    {
        if (!glInitialized.load(std::memory_order_relaxed) || ctx.frame.fbw == 0u)
            return;

        uint8_t r = static_cast<uint8_t>(rgba);
        uint8_t g = static_cast<uint8_t>(rgba >> 8u);
        uint8_t b = static_cast<uint8_t>(rgba >> 16u);
        uint8_t a = static_cast<uint8_t>(rgba >> 24u);
        if ((ctx.fba & 1ull) != 0ull && ctx.frame.psm != GS_PSM_CT24)
            a |= 0x80u;

        const uint32_t effBw = std::max<uint32_t>(ctx.frame.fbw, 1u);
        const bool fullColorMask = (ctx.frame.fbmsk & 0x00FFFFFFu) == 0u &&
                                   (ctx.frame.psm == GS_PSM_CT24 || (ctx.frame.fbmsk & 0xFF000000u) == 0u);
        if (fullColorMask)
        {
            const FboKey fkey{ctx.frame.fbp, effBw, canonicalColorPsm(ctx.frame.psm)};
            auto fit = fboTargets.find(fkey);
            if (fit != fboTargets.end())
            {
                FboEntry &fe = fit->second;
                const int csx0 = std::max<int>(0, static_cast<int>(ctx.scissor.x0));
                const int csy0 = std::max<int>(0, static_cast<int>(ctx.scissor.y0));
                const int csx1 = std::min<int>(static_cast<int>(fe.width) - 1, static_cast<int>(ctx.scissor.x1));
                const int csy1 = std::min<int>(static_cast<int>(fe.height) - 1, static_cast<int>(ctx.scissor.y1));
                if (csx1 >= csx0 && csy1 >= csy0)
                {
                    if (fe.pendingMirror &&
                        static_cast<uint32_t>(csx0) <= fe.pmX0 &&
                        static_cast<uint32_t>(csy0) <= fe.pmY0 &&
                        static_cast<uint32_t>(csx1) + 1u >= fe.pmX1 &&
                        static_cast<uint32_t>(csy1) + 1u >= fe.pmY1)
                    {
                        fe.pendingMirror = false;
                        fe.pmX0 = fe.pmY0 = fe.pmX1 = fe.pmY1 = 0u;
                    }
                    if (csx0 == 0 && csy0 == 0 &&
                        static_cast<uint32_t>(csx1) + 1u >= fe.width &&
                        static_cast<uint32_t>(csy1) + 1u >= fe.height)
                    {
                        fe.needsVramResync = false;
                    }
                }
            }
        }

        FboEntry *colorTarget = nullptr;
        const uint32_t neededH = std::max<uint32_t>(512u, static_cast<uint32_t>(ctx.scissor.y1) + 1u);
        BindFbo(ctx.frame.fbp, ctx.frame.fbw, ctx.frame.psm, ctx.zbuf.zbp, neededH, colorTarget);
        colorTarget->lastGpuWriteGen = ++writeEpoch;
        ++fboGpuWrittenGen;
        {
            const uint32_t fbpBit = ctx.frame.fbp & 511u;
            fboGpuWrittenPageBits[fbpBit >> 6u] |= (1ull << (fbpBit & 63u));
        }

        const int sx0 = std::max<int>(0, static_cast<int>(ctx.scissor.x0));
        const int sy0 = std::max<int>(0, static_cast<int>(ctx.scissor.y0));
        const int sx1 = std::min<int>(static_cast<int>(colorTarget->width) - 1, static_cast<int>(ctx.scissor.x1));
        const int sy1 = std::min<int>(static_cast<int>(colorTarget->height) - 1, static_cast<int>(ctx.scissor.y1));
        if (sx1 < sx0 || sy1 < sy0)
            return;

        const int rs = static_cast<int>(resScale);
        glEnable(GL_SCISSOR_TEST);
        glScissor(sx0 * rs, sy0 * rs, (sx1 - sx0 + 1) * rs, (sy1 - sy0 + 1) * rs);
        glColorMask((ctx.frame.fbmsk & 0x000000FFu) == 0u ? GL_TRUE : GL_FALSE,
                    (ctx.frame.fbmsk & 0x0000FF00u) == 0u ? GL_TRUE : GL_FALSE,
                    (ctx.frame.fbmsk & 0x00FF0000u) == 0u ? GL_TRUE : GL_FALSE,
                    (ctx.frame.psm != GS_PSM_CT24 && (ctx.frame.fbmsk & 0xFF000000u) == 0u) ? GL_TRUE : GL_FALSE);
        glClearColor(r / 255.0f, g / 255.0f, b / 255.0f, a / 255.0f);
        glClear(GL_COLOR_BUFFER_BIT);
    }

    void DrainCommands(bool useGl)
    {
        PS2_TRACY_ZONE_N("gs_DrainCommands");
        const bool perfOn = msae_perf::enabled();
        uint64_t r = cmdRead.load(std::memory_order_relaxed);
        const uint64_t w = cmdWrite.load(std::memory_order_acquire);
        while (r < w)
        {
            currentDrainCmdSeq = r;
            const GlCmd &cmd = cmdRing[r & kCmdRingMask];
            if (cmd.type != GlCmdType::UploadImage && pendingUploadDirty.active)
                FlushPendingUploadTransferDirty();
            if (cmd.type == GlCmdType::Draw)
            {
                // Bulk-upload all consecutive Draw vertices into the streaming VBO in one map/unmap!
                uint64_t endR = r;
                uint64_t totalVerts = 0ull;
                const uint64_t maxRunVerts = (kGpuVboBytes / 4u) / sizeof(GlVertex);
                while (endR < w && cmdRing[endR & kCmdRingMask].type == GlCmdType::Draw)
                {
                    const uint32_t vc = cmdRing[endR & kCmdRingMask].u0;
                    if (totalVerts + vc > maxRunVerts)
                        break;
                    totalVerts += vc;
                    ++endR;
                }

                if (useGl && totalVerts > 0ull)
                {
                    const auto t0 = perfOn ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{};
                    const size_t totalBytes = static_cast<size_t>(totalVerts) * sizeof(GlVertex);
                    GLint baseFirstVtx = 0;
                    if (vboPersistentPtr)
                    {
                        EnsurePersistentVboSpace(totalBytes, /*drainBeforeWrap=*/false);
                        baseFirstVtx = static_cast<GLint>(vboCursor / sizeof(GlVertex));
                        uint8_t *dst = vboPersistentPtr + vboCursor;
                        size_t copyOff = 0u;
                        for (uint64_t idx = r; idx < endR; ++idx)
                        {
                            const GlCmd &dc = cmdRing[idx & kCmdRingMask];
                            const size_t sliceBytes = static_cast<size_t>(dc.u0) * sizeof(GlVertex);
                            std::memcpy(dst + copyOff, vtxRing.data() + (dc.uploadOffset & kVtxRingMask), sliceBytes);
                            copyOff += sliceBytes;
                        }
                        vboCursor += totalBytes;
                    }
                    else
                    {
                        glBindBuffer(GL_ARRAY_BUFFER, vbo);
                        if (vboCursor + totalBytes > kGpuVboBytes)
                        {
                            glBufferData(GL_ARRAY_BUFFER, kGpuVboBytes, nullptr, GL_STREAM_DRAW);
                            vboCursor = 0u;
                        }
                        const GLintptr baseOffsetBytes = static_cast<GLintptr>(vboCursor);
                        baseFirstVtx = static_cast<GLint>(vboCursor / sizeof(GlVertex));
                        uint8_t *mapped = static_cast<uint8_t *>(glMapBufferRange(
                            GL_ARRAY_BUFFER, baseOffsetBytes, static_cast<GLsizeiptr>(totalBytes),
                            GL_MAP_WRITE_BIT | GL_MAP_INVALIDATE_RANGE_BIT | GL_MAP_UNSYNCHRONIZED_BIT));
                        size_t copyOff = 0u;
                        for (uint64_t idx = r; idx < endR; ++idx)
                        {
                            const GlCmd &dc = cmdRing[idx & kCmdRingMask];
                            const size_t sliceBytes = static_cast<size_t>(dc.u0) * sizeof(GlVertex);
                            if (mapped)
                                std::memcpy(mapped + copyOff, vtxRing.data() + (dc.uploadOffset & kVtxRingMask), sliceBytes);
                            else
                                glBufferSubData(GL_ARRAY_BUFFER, baseOffsetBytes + static_cast<GLintptr>(copyOff),
                                                static_cast<GLsizeiptr>(sliceBytes), vtxRing.data() + (dc.uploadOffset & kVtxRingMask));
                            copyOff += sliceBytes;
                        }
                        if (mapped)
                            glUnmapBuffer(GL_ARRAY_BUFFER);
                        vboCursor += totalBytes;
                    }

                    GLint curFirstVtx = baseFirstVtx;
                    uint64_t idx = r;
                    while (idx < endR)
                    {
                        const GlDrawKey &dk = stateRing[cmdRing[idx & kCmdRingMask].u1 & kStateRingMask];
                        mdaFirst.clear();
                        mdaCount.clear();
                        while (idx < endR)
                        {
                            const GlCmd &dc = cmdRing[idx & kCmdRingMask];
                            const GlDrawKey &nextK = stateRing[dc.u1 & kStateRingMask];
                            if (!(nextK == dk))
                                break;
                            mdaFirst.push_back(curFirstVtx);
                            mdaCount.push_back(static_cast<GLsizei>(dc.u0));
                            curFirstVtx += static_cast<GLint>(dc.u0);
                            ++rtDraws;
                            rtVerts += dc.u0;
                            ++idx;
                        }
                        ExecuteMultiDrawArrays(dk, mdaFirst.data(), mdaCount.data(), static_cast<GLsizei>(mdaFirst.size()), rtStateCache);
                    }
                    if (perfOn)
                        rtDrawNs += static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - t0).count());
                }

                const uint64_t runCount = endR - r;
                const GlCmd &lastCmd = cmdRing[(endR - 1ull) & kCmdRingMask];
                pendingVtxRingDraws.fetch_sub(runCount, std::memory_order_acq_rel);
                stateRead.store(stateRead.load(std::memory_order_relaxed) + runCount, std::memory_order_release);
                vtxRead.store(lastCmd.uploadOffset + lastCmd.u0, std::memory_order_release);
                r = endR;
                cmdRead.store(r, std::memory_order_release);
                continue;
            }
            if (cmd.type == GlCmdType::DrawGpuVbo)
            {
                const GlDrawKey &dk = stateRing[cmd.u1 & kStateRingMask];
                uint64_t endR = r;
                mdaFirst.clear();
                mdaCount.clear();
                while (endR < w)
                {
                    const GlCmd &dc = cmdRing[endR & kCmdRingMask];
                    if (dc.type != GlCmdType::DrawGpuVbo)
                        break;
                    if (!(stateRing[dc.u1 & kStateRingMask] == dk))
                        break;
                    if (useGl && dc.u0 > 0u)
                    {
                        mdaFirst.push_back(static_cast<GLint>(dc.uploadOffset));
                        mdaCount.push_back(static_cast<GLsizei>(dc.u0));
                        ++rtDraws;
                        rtVerts += dc.u0;
                    }
                    ++endR;
                }
                if (useGl && !mdaFirst.empty())
                {
                    const auto t0 = perfOn ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{};
                    ExecuteMultiDrawArrays(dk, mdaFirst.data(), mdaCount.data(), static_cast<GLsizei>(mdaFirst.size()), rtStateCache);
                    if (perfOn)
                        rtDrawNs += static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - t0).count());
                }
                const uint64_t runCount = endR - r;
                stateRead.store(stateRead.load(std::memory_order_relaxed) + runCount, std::memory_order_release);
                r = endR;
                cmdRead.store(r, std::memory_order_release);
                continue;
            }
            if (cmd.type == GlCmdType::DrawGpuStrip || cmd.type == GlCmdType::DrawGpuVu1Strip)
            {
                const GlCmdType runType = cmd.type;
                const GlDrawKey &dk = stateRing[cmd.u1 & kStateRingMask];
                const uint64_t runVu1Off = (runType == GlCmdType::DrawGpuVu1Strip) ? cmd.payload.vu1UboOffset : UINT64_MAX;
                uint64_t endR = r;
                mdaCount.clear();
                mdeIndices.clear();
                mdeBaseVertices.clear();
                while (endR < w)
                {
                    const GlCmd &dc = cmdRing[endR & kCmdRingMask];
                    if (dc.type != runType)
                        break;
                    if (!(stateRing[dc.u1 & kStateRingMask] == dk))
                        break;
                    if (runType == GlCmdType::DrawGpuVu1Strip && dc.payload.vu1UboOffset != runVu1Off)
                        break;
                    if (useGl && dc.u0 > 0u)
                    {
                        mdaCount.push_back(static_cast<GLsizei>(dc.u0));
                        mdeIndices.push_back(reinterpret_cast<const void *>(static_cast<uintptr_t>(dc.uploadOffset * sizeof(uint32_t))));
                        mdeBaseVertices.push_back(0);
                        ++rtDraws;
                        rtVerts += dc.u0;
                    }
                    ++endR;
                }
                if (useGl && !mdaCount.empty())
                {
                    const auto t0 = perfOn ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{};
                    const GLuint wantProg = (runType == GlCmdType::DrawGpuVu1Strip)
                                                ? ((dk.isEnvMapRefl != 0u && gsVu1ReflProgram != 0u) ? gsVu1ReflProgram : gsVu1Program)
                                                : gsProgram;
                    const GLuint wantVao = (runType == GlCmdType::DrawGpuVu1Strip) ? vu1Vao : vao;
                    ExecuteMultiDrawStripElements(dk, wantProg, wantVao, runVu1Off,
                                                  mdaCount.data(), mdeIndices.data(), mdeBaseVertices.data(),
                                                  static_cast<GLsizei>(mdaCount.size()), rtStateCache);
                    if (perfOn)
                        rtDrawNs += static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - t0).count());
                }
                const uint64_t runCount = endR - r;
                stateRead.store(stateRead.load(std::memory_order_relaxed) + runCount, std::memory_order_release);
                r = endR;
                cmdRead.store(r, std::memory_order_release);
                continue;
            }

            switch (cmd.type)
            {
            case GlCmdType::LoadClut:
            {
                const auto t0 = perfOn ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{};
                ExecuteLoadClut(cmd.payload.clut.tex0, cmd.payload.clut.texclut);
                ++rtCluts;
                if (perfOn)
                    rtClutNs += static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - t0).count());
                break;
            }
            case GlCmdType::BeginTransfer:
            {
                const auto t0 = perfOn ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{};
                if (ExecuteBeginTransfer(cmd.payload.transfer, useGl))
                    rtStateCache.invalidateTarget();
                if (perfOn)
                    rtTransferNs += static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - t0).count());
                break;
            }
            case GlCmdType::UploadImage:
            {
                const auto t0 = perfOn ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{};
                const size_t idx = static_cast<size_t>(cmd.uploadOffset & kUploadRingMask);
                const uint32_t sz = cmd.u0;
                const size_t firstChunk = std::min<size_t>(sz, kUploadRingCapacity - idx);
                if (firstChunk == sz)
                {
                    ExecuteUploadImage(uploadRing.data() + idx, sz);
                }
                else
                {
                    texScratch.resize(sz);
                    std::memcpy(texScratch.data(), uploadRing.data() + idx, firstChunk);
                    std::memcpy(texScratch.data() + firstChunk, uploadRing.data(), sz - firstChunk);
                    ExecuteUploadImage(texScratch.data(), sz);
                }
                uploadRead.store(cmd.uploadOffset + sz, std::memory_order_release);
                ++rtUploads;
                if (perfOn)
                    rtUpImgNs += static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - t0).count());
                break;
            }
            case GlCmdType::ClearFramebuffer:
                ExecuteClearFramebuffer(cmd.payload.clear.context, cmd.payload.clear.rgba);
                rtStateCache.invalidateTarget();
                break;
            case GlCmdType::TextureFlush:
                break;
            case GlCmdType::Reset:
                ExecuteReset();
                rtStateCache.invalidateTarget();
                break;
            default:
                break;
            }
            ++r;
            cmdRead.store(r, std::memory_order_release);
        }
    }

    GLuint UploadFallbackDisplayFrame(int slot, const GSFrameReg &frame, uint32_t originX, uint32_t originY, uint32_t width, uint32_t height, uint32_t &outTexW, uint32_t &outTexH)
    {
        if (!vram || vramSize == 0u)
            return fallbackWhiteTex;
        const uint32_t fbp = frame.fbp;
        const uint32_t fbw = frame.fbw ? frame.fbw : (kDefaultDisplayWidth / 64u);
        const uint32_t blockPtr = framePageBaseToBlock(fbp);

        presentScratch.resize(static_cast<size_t>(width) * height * 4u);
        uint32_t *dst = reinterpret_cast<uint32_t *>(presentScratch.data());
        for (uint32_t y = 0u; y < height; ++y)
        {
            const uint32_t sy = originY + y;
            for (uint32_t x = 0u; x < width; ++x)
            {
                const uint32_t sx = originX + x;
                if (frame.psm == GS_PSM_CT32 || frame.psm == GS_PSM_CT24)
                {
                    uint32_t col = GSMem::ReadCT32(vram, blockPtr, fbw, sx, sy);
                    dst[y * width + x] = col | 0xFF000000u;
                }
                else if (frame.psm == GS_PSM_CT16 || frame.psm == GS_PSM_CT16S)
                {
                    const uint16_t raw = static_cast<uint16_t>(ReadVramPixel(frame.psm, blockPtr, fbw, sx, sy));
                    dst[y * width + x] = Rgba5551ToRgba8888Expanded(raw) | 0xFF000000u;
                }
                else
                {
                    dst[y * width + x] = 0xFF000000u;
                }
            }
        }

        GLuint &tex = displayFallbackTex[slot & 1];
        if (tex == 0u || displayFallbackW[slot & 1] != width || displayFallbackH[slot & 1] != height)
        {
            if (tex != 0u)
                glDeleteTextures(1, &tex);
            glGenTextures(1, &tex);
            glBindTexture(GL_TEXTURE_2D, tex);
            allocTex2DStorage(GL_RGBA8, 1, static_cast<GLsizei>(width), static_cast<GLsizei>(height),
                              GL_RGBA, GL_UNSIGNED_BYTE);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
            displayFallbackW[slot & 1] = width;
            displayFallbackH[slot & 1] = height;
        }
        else
        {
            glBindTexture(GL_TEXTURE_2D, tex);
        }
        glPixelStorei(GL_UNPACK_ALIGNMENT, 4);
        glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, width, height, GL_RGBA, GL_UNSIGNED_BYTE, dst);
        outTexW = width;
        outTexH = height;
        return tex;
    }

    // Pick the texture the present pass should sample for one DISPLAY circuit.
    //
    // A render target is authoritative for its framebuffer region: draws write there, and
    // VRAM writes into framebuffer memory are mirrored into it (MirrorVramWriteToFramebuffers),
    // so the CPU readback path is only needed for regions that were never rendered to.
    GLuint ResolveDisplayTexture(int slot,
                                 const GSFrameReg &displayFrame,
                                 const GSDisplayReadOrigin &origin,
                                 uint32_t width,
                                 uint32_t height,
                                 const GSPresentationRequest &req,
                                 bool allowFallbackMain,
                                 float &outScaleX,
                                 float &outScaleY,
                                 float &outOffX,
                                 float &outOffY)
    {
        const uint32_t dispFbw = displayFrame.fbw ? static_cast<uint32_t>(displayFrame.fbw) : (kDefaultDisplayWidth / 64u);
        uint32_t dispStartPage = 0u, dispPages = 1u;
        calcPageSpan(framePageBaseToBlock(displayFrame.fbp), dispFbw, displayFrame.psm, width, height, dispStartPage, dispPages);
        const uint64_t dispDirtyGen = MaxPageGen(dispStartPage, dispPages);

        FboEntry *bestFbo = nullptr;
        uint64_t bestFreshGen = 0ull;
        for (auto &kv : fboTargets)
        {
            if (kv.first.fbp != displayFrame.fbp || kv.first.fbw != dispFbw ||
                !areColorFormatsCompatible(kv.first.psm, displayFrame.psm))
                continue;
            if (kv.second.needsVramResync)
                resyncFboFromVram(kv.first, kv.second);
            const uint64_t freshGen = std::max(kv.second.lastGpuWriteGen, kv.second.lastVramWriteGen);
            if (freshGen > 0ull && freshGen >= dispDirtyGen && freshGen > bestFreshGen)
            {
                bestFreshGen = freshGen;
                bestFbo = &kv.second;
            }
        }

        auto useTarget = [&](const FboEntry &entry, bool applyOrigin)
        {
            outScaleX = static_cast<float>(width) / static_cast<float>(entry.width);
            outScaleY = static_cast<float>(height) / static_cast<float>(entry.height);
            outOffX = applyOrigin ? static_cast<float>(origin.x) / static_cast<float>(entry.width) : 0.0f;
            outOffY = applyOrigin ? static_cast<float>(origin.y) / static_cast<float>(entry.height) : 0.0f;
            glBindTexture(GL_TEXTURE_2D, entry.colorTex);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
            return entry.colorTex;
        };

        if (bestFbo && bestFreshGen > 0ull)
        {
            ++dgPresFbo;
            return useTarget(*bestFbo, true);
        }

        if (allowFallbackMain && dispDirtyGen == 0ull && lastWrittenMainFbp != UINT32_MAX && lastWrittenMainFbp != displayFrame.fbp)
        {
            for (const auto &kv : fboTargets)
            {
                if (kv.first.fbp == lastWrittenMainFbp && kv.second.lastGpuWriteGen > 0ull)
                {
                    ++dgPresMain;
                    return useTarget(kv.second, false);
                }
            }
        }

        if (req.hasPreferredSource && req.preferredDestFbp == displayFrame.fbp)
        {
            const uint32_t prefFbp = req.preferredSource.fbp >> 5u;
            for (const auto &kv : fboTargets)
            {
                if (kv.first.fbp == prefFbp && kv.second.lastGpuWriteGen > 0ull)
                {
                    ++dgPresPref;
                    return useTarget(kv.second, false);
                }
            }
        }

        uint32_t texW = width, texH = height;
        GLuint fallback = UploadFallbackDisplayFrame(slot, displayFrame, origin.x, origin.y, width, height, texW, texH);
        ++dgPresVram;
        outScaleX = 1.0f;
        outScaleY = 1.0f;
        outOffX = 0.0f;
        outOffY = 0.0f;
        return fallback;
    }

    static bool invertMat4ColMajor(const float m[16], float out[16]) noexcept
    {
        float inv[16]{};
        inv[0] = m[5] * m[10] * m[15] - m[5] * m[11] * m[14] - m[9] * m[6] * m[15] + m[9] * m[7] * m[14] + m[13] * m[6] * m[11] - m[13] * m[7] * m[10];
        inv[4] = -m[4] * m[10] * m[15] + m[4] * m[11] * m[14] + m[8] * m[6] * m[15] - m[8] * m[7] * m[14] - m[12] * m[6] * m[11] + m[12] * m[7] * m[10];
        inv[8] = m[4] * m[9] * m[15] - m[4] * m[11] * m[13] - m[8] * m[5] * m[15] + m[8] * m[7] * m[13] + m[12] * m[5] * m[11] - m[12] * m[7] * m[9];
        inv[12] = -m[4] * m[9] * m[14] + m[4] * m[10] * m[13] + m[8] * m[5] * m[14] - m[8] * m[6] * m[13] - m[12] * m[5] * m[10] + m[12] * m[6] * m[9];
        inv[1] = -m[1] * m[10] * m[15] + m[1] * m[11] * m[14] + m[9] * m[2] * m[15] - m[9] * m[3] * m[14] - m[13] * m[2] * m[11] + m[13] * m[3] * m[10];
        inv[5] = m[0] * m[10] * m[15] - m[0] * m[11] * m[14] - m[8] * m[2] * m[15] + m[8] * m[3] * m[14] + m[12] * m[2] * m[11] - m[12] * m[3] * m[10];
        inv[9] = -m[0] * m[9] * m[15] + m[0] * m[11] * m[13] + m[8] * m[1] * m[15] - m[8] * m[3] * m[13] - m[12] * m[1] * m[11] + m[12] * m[3] * m[9];
        inv[13] = m[0] * m[9] * m[14] - m[0] * m[10] * m[13] - m[8] * m[1] * m[14] + m[8] * m[2] * m[13] + m[12] * m[1] * m[10] - m[12] * m[2] * m[9];
        inv[2] = m[1] * m[6] * m[15] - m[1] * m[7] * m[14] - m[5] * m[2] * m[15] + m[5] * m[3] * m[14] + m[13] * m[2] * m[7] - m[13] * m[3] * m[6];
        inv[6] = -m[0] * m[6] * m[15] + m[0] * m[7] * m[14] + m[4] * m[2] * m[15] - m[4] * m[3] * m[14] - m[12] * m[2] * m[7] + m[12] * m[3] * m[6];
        inv[10] = m[0] * m[5] * m[15] - m[0] * m[7] * m[13] - m[4] * m[1] * m[15] + m[4] * m[3] * m[13] + m[12] * m[1] * m[7] - m[12] * m[3] * m[5];
        inv[14] = -m[0] * m[5] * m[14] + m[0] * m[6] * m[13] + m[4] * m[1] * m[14] - m[4] * m[2] * m[13] - m[12] * m[1] * m[6] + m[12] * m[2] * m[5];
        inv[3] = -m[1] * m[6] * m[11] + m[1] * m[7] * m[10] + m[5] * m[2] * m[11] - m[5] * m[3] * m[10] - m[9] * m[2] * m[7] + m[9] * m[3] * m[6];
        inv[7] = m[0] * m[6] * m[11] - m[0] * m[7] * m[10] - m[4] * m[2] * m[11] + m[4] * m[3] * m[10] + m[8] * m[2] * m[7] - m[8] * m[3] * m[6];
        inv[11] = -m[0] * m[5] * m[11] + m[0] * m[7] * m[9] + m[4] * m[1] * m[11] - m[4] * m[3] * m[9] - m[8] * m[1] * m[7] + m[8] * m[3] * m[5];
        inv[15] = m[0] * m[5] * m[10] - m[0] * m[6] * m[9] - m[4] * m[1] * m[10] + m[4] * m[2] * m[9] + m[8] * m[1] * m[6] - m[8] * m[2] * m[5];

        float det = m[0] * inv[0] + m[1] * inv[4] + m[2] * inv[8] + m[3] * inv[12];
        if (std::fabs(det) < 1e-12f)
            return false;
        const float invDet = 1.0f / det;
        for (int i = 0; i < 16; ++i)
            out[i] = inv[i] * invDet;
        return true;
    }

    static void buildShadowLightVp(const float focusPos[3],
                                   const float inSunDir[3],
                                   float radius,
                                   uint32_t res,
                                   float outLightVp[16],
                                   float outRayDir[3]) noexcept
    {
        float ray[3] = {inSunDir[0], inSunDir[1], inSunDir[2]};
        float len = std::sqrt(ray[0] * ray[0] + ray[1] * ray[1] + ray[2] * ray[2]);
        if (len < 1e-4f)
        {
            ray[0] = 0.35f; ray[1] = -0.82f; ray[2] = 0.45f;
            len = std::sqrt(ray[0] * ray[0] + ray[1] * ray[1] + ray[2] * ray[2]);
        }
        ray[0] /= len; ray[1] /= len; ray[2] /= len;
        // Ensure light ray points downward toward the track.
        if (ray[1] > 0.0f)
        {
            ray[0] = -ray[0]; ray[1] = -ray[1]; ray[2] = -ray[2];
        }
        if (ray[1] > -0.32f)
        {
            ray[1] = -0.32f;
            const float l2 = std::sqrt(ray[0] * ray[0] + ray[1] * ray[1] + ray[2] * ray[2]);
            ray[0] /= l2; ray[1] /= l2; ray[2] /= l2;
        }
        outRayDir[0] = ray[0]; outRayDir[1] = ray[1]; outRayDir[2] = ray[2];

        // Forward axis in OpenGL view space (-Z is forward, so +Z points toward sun = -ray).
        const float zAxis[3] = {-ray[0], -ray[1], -ray[2]};
        const float upRefY = (std::fabs(zAxis[1]) > 0.95f) ? 0.0f : 1.0f;
        const float upRefZ = (std::fabs(zAxis[1]) > 0.95f) ? 1.0f : 0.0f;
        float xAxis[3] = {
            upRefY * zAxis[2] - upRefZ * zAxis[1],
            upRefZ * zAxis[0] - 0.0f * zAxis[2],
            0.0f * zAxis[1] - upRefY * zAxis[0]
        };
        const float xLen = std::sqrt(xAxis[0] * xAxis[0] + xAxis[1] * xAxis[1] + xAxis[2] * xAxis[2]);
        if (xLen > 1e-5f) { xAxis[0] /= xLen; xAxis[1] /= xLen; xAxis[2] /= xLen; }
        else { xAxis[0] = 1.0f; xAxis[1] = 0.0f; xAxis[2] = 0.0f; }

        const float yAxis[3] = {
            zAxis[1] * xAxis[2] - zAxis[2] * xAxis[1],
            zAxis[2] * xAxis[0] - zAxis[0] * xAxis[2],
            zAxis[0] * xAxis[1] - zAxis[1] * xAxis[0]
        };

        // Texel-snap focus center in light space to eliminate shadow shimmering.
        const float texelWorld = (2.0f * radius) / static_cast<float>(std::max<uint32_t>(res, 256u));
        const float lsX = focusPos[0] * xAxis[0] + focusPos[1] * xAxis[1] + focusPos[2] * xAxis[2];
        const float lsY = focusPos[0] * yAxis[0] + focusPos[1] * yAxis[1] + focusPos[2] * yAxis[2];
        const float lsZ = focusPos[0] * zAxis[0] + focusPos[1] * zAxis[1] + focusPos[2] * zAxis[2];
        const float snapX = std::floor(lsX / texelWorld) * texelWorld;
        const float snapY = std::floor(lsY / texelWorld) * texelWorld;
        const float snapZ = std::floor(lsZ * 2.0f) * 0.5f;

        // Column-major ortho(-R, R, -R, R, -140, 140) * lightView
        const float invR = 1.0f / radius;
        const float invZ = -2.0f / 280.0f; // near=-140, far=+140 -> -2/(far-near)

        outLightVp[0] = xAxis[0] * invR;
        outLightVp[1] = yAxis[0] * invR;
        outLightVp[2] = zAxis[0] * invZ;
        outLightVp[3] = 0.0f;

        outLightVp[4] = xAxis[1] * invR;
        outLightVp[5] = yAxis[1] * invR;
        outLightVp[6] = zAxis[1] * invZ;
        outLightVp[7] = 0.0f;

        outLightVp[8] = xAxis[2] * invR;
        outLightVp[9] = yAxis[2] * invR;
        outLightVp[10] = zAxis[2] * invZ;
        outLightVp[11] = 0.0f;

        outLightVp[12] = -snapX * invR;
        outLightVp[13] = -snapY * invR;
        outLightVp[14] = -snapZ * invZ;
        outLightVp[15] = 1.0f;
    }

    void TryRunDynamicShadowPass(ShadowFrameState &sf)
    {
        if (sf.shadowApplied || !sf.valid || !sf.hasVehicleCaster || sf.casterIndices.empty())
            return;
        static const bool s_shadowLog = []() -> bool
        {
            const char *v = std::getenv("MSAE_SHADOW_LOG");
            return v != nullptr && v[0] == '1';
        }();
        static uint32_t s_staleSkips = 0u;
        msae_gs::DynamicShadowParams params{};
        {
            std::lock_guard<std::mutex> lock(shadowLightingMutex);
            const auto now = std::chrono::steady_clock::now();
            const bool fresh = hasShadowParams &&
                               std::chrono::duration_cast<std::chrono::milliseconds>(now - lastShadowParamsTime).count() < 1500;
            if (!fresh)
            {
                if (s_shadowLog && (s_staleSkips++ % 120u) == 0u)
                    std::fprintf(stderr, "[shadow] skip reason=stale_params has=%d\n", hasShadowParams ? 1 : 0);
                sf.shadowApplied = true;
                sf.casterVerts.clear();
                sf.casterIndices.clear();
                return;
            }
            params = latestShadowParams;
        }
        ExecuteDynamicShadowPass(sf, params);
    }

    void ExecuteDynamicShadowPass(ShadowFrameState &sf, const msae_gs::DynamicShadowParams &params)
    {
        static const bool s_shadowLog = []() -> bool
        {
            const char *v = std::getenv("MSAE_SHADOW_LOG");
            return v != nullptr && v[0] == '1';
        }();
        static uint32_t s_shadowPassCount = 0u;
        static uint32_t s_shadowSkipCount = 0u;

        if (!msae_gs::glDynamicShadowsEnabled() ||
            !glInitialized.load(std::memory_order_relaxed) ||
            !shadowDepthProgram || !shadowReceiveProgram ||
            !shadowMapFbo || !shadowMapTex || !shadowReceiveFbo ||
            !shadowVao || !shadowVbo || !shadowEbo ||
            !sf.valid || sf.casterIndices.empty())
        {
            if (s_shadowLog && (s_shadowSkipCount++ % 120u) == 0u)
                std::fprintf(stderr, "[shadow] skip reason=unready valid=%d idx=%zu\n",
                             sf.valid ? 1 : 0, sf.casterIndices.size());
            sf.shadowApplied = true;
            sf.casterVerts.clear();
            sf.casterIndices.clear();
            return;
        }

        const FboKey colorKey{sf.fbp, std::max<uint32_t>(sf.fbw, 1u), sf.psm};
        auto colorIt = fboTargets.find(colorKey);
        if (colorIt == fboTargets.end() || colorIt->second.colorTex == 0u)
        {
            if (s_shadowLog && (s_shadowSkipCount++ % 120u) == 0u)
                std::fprintf(stderr, "[shadow] skip reason=no_color fbp=0x%x fbw=%u psm=0x%x\n",
                             sf.fbp, sf.fbw, sf.psm);
            sf.shadowApplied = true;
            sf.casterVerts.clear();
            sf.casterIndices.clear();
            return;
        }
        const FboEntry &colorEntry = colorIt->second;
        const DepthKey depthKey{sf.zbp, colorEntry.scaledWidth, colorEntry.scaledHeight};
        auto depthIt = depthTargets.find(depthKey);
        if (depthIt == depthTargets.end() || depthIt->second == 0u)
        {
            if (s_shadowLog && (s_shadowSkipCount++ % 120u) == 0u)
                std::fprintf(stderr, "[shadow] skip reason=no_depth zbp=0x%x size=%ux%u\n",
                             sf.zbp, colorEntry.scaledWidth, colorEntry.scaledHeight);
            sf.shadowApplied = true;
            sf.casterVerts.clear();
            sf.casterIndices.clear();
            return;
        }
        const GLuint sceneDepthTex = depthIt->second;

        float invVp[16]{};
        if (!invertMat4ColMajor(sf.vp, invVp))
        {
            if (s_shadowLog && (s_shadowSkipCount++ % 120u) == 0u)
                std::fprintf(stderr, "[shadow] skip reason=singular_vp\n");
            sf.shadowApplied = true;
            sf.casterVerts.clear();
            sf.casterIndices.clear();
            return;
        }

        float sunDir[3] = {params.sunDir[0], params.sunDir[1], params.sunDir[2]};
        float ambientRgb[3] = {params.ambientRgb[0], params.ambientRgb[1], params.ambientRgb[2]};
        {
            std::lock_guard<std::mutex> lock(shadowLightingMutex);
            if (hasLatestShadowLighting)
            {
                sunDir[0] = latestShadowSunDir[0];
                sunDir[1] = latestShadowSunDir[1];
                sunDir[2] = latestShadowSunDir[2];
                ambientRgb[0] = latestShadowAmbient[0];
                ambientRgb[1] = latestShadowAmbient[1];
                ambientRgb[2] = latestShadowAmbient[2];
            }
        }

        float focusPos[3] = {params.focusPos[0], params.focusPos[1], params.focusPos[2]};
        {
            auto unprojectCenter = [&](float dNorm, float outP[3]) -> bool {
                const float zMax = 1.0f / std::max(sf.invZMax, 1e-12f);
                const float cz = sf.isXyzf2 ? (dNorm * zMax) : (dNorm * zMax * (1.0f / 16.0f));
                const float cx = static_cast<float>(colorEntry.width) * 0.5f + sf.ofx;
                const float cy = static_cast<float>(colorEntry.height) * 0.5f + sf.ofy;
                const float wx = invVp[0] * cx + invVp[4] * cy + invVp[8] * cz + invVp[12];
                const float wy = invVp[1] * cx + invVp[5] * cy + invVp[9] * cz + invVp[13];
                const float wz = invVp[2] * cx + invVp[6] * cy + invVp[10] * cz + invVp[14];
                const float ww = invVp[3] * cx + invVp[7] * cy + invVp[11] * cz + invVp[15];
                if (std::fabs(ww) < 1e-6f || !std::isfinite(ww))
                    return false;
                const float invW = 1.0f / ww;
                outP[0] = wx * invW;
                outP[1] = wy * invW;
                outP[2] = wz * invW;
                return std::isfinite(outP[0]) && std::isfinite(outP[1]) && std::isfinite(outP[2]);
            };
            float pNear[3]{}, pFar[3]{};
            if (unprojectCenter(0.85f, pNear) && unprojectCenter(0.45f, pFar))
            {
                float dx = pFar[0] - pNear[0];
                float dy = pFar[1] - pNear[1];
                float dz = pFar[2] - pNear[2];
                const float dLen = std::sqrt(dx * dx + dy * dy + dz * dz);
                if (dLen > 1e-3f)
                {
                    dx /= dLen; dy /= dLen; dz /= dLen;
                    focusPos[0] = pNear[0] + dx * 14.0f;
                    focusPos[1] = pNear[1] + dy * 14.0f;
                    focusPos[2] = pNear[2] + dz * 14.0f;
                }
                else
                {
                    focusPos[0] = pFar[0];
                    focusPos[1] = pFar[1];
                    focusPos[2] = pFar[2];
                }
            }
        }

        float lightVp[16]{};
        float rayDir[3]{};
        const float radius = 36.0f;
        buildShadowLightVp(focusPos, sunDir, radius, shadowMapRes, lightVp, rayDir);

        // 1. Directional Shadow-Map Depth Pass (single draw from tightly packed world-space VBO/EBO)
        glBindFramebuffer(GL_FRAMEBUFFER, shadowMapFbo);
        glViewport(0, 0, static_cast<GLsizei>(shadowMapRes), static_cast<GLsizei>(shadowMapRes));
        glDisable(GL_SCISSOR_TEST);
        glDisable(GL_BLEND);
        glEnable(GL_DEPTH_TEST);
        glDepthFunc(GL_LESS);
        glDepthMask(GL_TRUE);
        glClearDepth(1.0);
        glClear(GL_DEPTH_BUFFER_BIT);
        glColorMask(GL_FALSE, GL_FALSE, GL_FALSE, GL_FALSE);
        glEnable(GL_POLYGON_OFFSET_FILL);
        glPolygonOffset(1.5f, 2.5f);

        glUseProgram(shadowDepthProgram);
        glUniformMatrix4fv(locShadowLightVp, 1, GL_FALSE, lightVp);
        glBindVertexArray(shadowVao);
        glBindBuffer(GL_ARRAY_BUFFER, shadowVbo);
        glBufferData(GL_ARRAY_BUFFER,
                     static_cast<GLsizeiptr>(sf.casterVerts.size() * sizeof(float)),
                     sf.casterVerts.data(),
                     GL_STREAM_DRAW);
        glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, shadowEbo);
        glBufferData(GL_ELEMENT_ARRAY_BUFFER,
                     static_cast<GLsizeiptr>(sf.casterIndices.size() * sizeof(uint32_t)),
                     sf.casterIndices.data(),
                     GL_STREAM_DRAW);
        glDrawElements(GL_TRIANGLES, static_cast<GLsizei>(sf.casterIndices.size()), GL_UNSIGNED_INT, nullptr);
        glBindVertexArray(0u);
        glBindBuffer(GL_ARRAY_BUFFER, 0u);
        glDisable(GL_POLYGON_OFFSET_FILL);

        // 2. Deferred Screen-Space Shadow Receiver Pass (color-only FBO, samples scene depth)
        glBindFramebuffer(GL_FRAMEBUFFER, shadowReceiveFbo);
        glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, colorEntry.colorTex, 0);
        glDrawBuffer(GL_COLOR_ATTACHMENT0);
        glViewport(0, 0, static_cast<GLsizei>(colorEntry.scaledWidth), static_cast<GLsizei>(colorEntry.scaledHeight));
        glDisable(GL_DEPTH_TEST);
        glDepthMask(GL_FALSE);
        glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_FALSE);
        glEnable(GL_BLEND);
        glBlendEquation(GL_FUNC_ADD);
        glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);

        glUseProgram(shadowReceiveProgram);
        glActiveTexture(GL_TEXTURE0);
        glBindTexture(GL_TEXTURE_2D, sceneDepthTex);
        glUniform1i(locShadowRecvSceneDepth, 0);
        glActiveTexture(GL_TEXTURE1);
        glBindTexture(GL_TEXTURE_2D, shadowMapTex);
        glUniform1i(locShadowRecvMap, 1);
        glActiveTexture(GL_TEXTURE0);

        glUniformMatrix4fv(locShadowRecvInvVp, 1, GL_FALSE, invVp);
        glUniformMatrix4fv(locShadowRecvLightVp, 1, GL_FALSE, lightVp);
        glUniform2f(locShadowRecvFbSize, static_cast<float>(colorEntry.width), static_cast<float>(colorEntry.height));
        glUniform2f(locShadowRecvOfxy, sf.ofx, sf.ofy);
        glUniform1f(locShadowRecvZMax, 1.0f / std::max(sf.invZMax, 1e-12f));
        glUniform1f(locShadowRecvIsXyzf2, sf.isXyzf2 ? 1.0f : 0.0f);
        glUniform3f(locShadowRecvSunDir, rayDir[0], rayDir[1], rayDir[2]);
        glUniform3f(locShadowRecvAmbientRgb, ambientRgb[0], ambientRgb[1], ambientRgb[2]);
        glUniform1f(locShadowRecvStrength, params.shadowStrength);
        glUniform1f(locShadowRecvTexelSize, 1.0f / static_cast<float>(shadowMapRes));

        glBindVertexArray(emptyVao);
        glDrawArrays(GL_TRIANGLES, 0, 3);
        glBindVertexArray(0u);
        glActiveTexture(GL_TEXTURE1);
        glBindTexture(GL_TEXTURE_2D, 0u);
        glActiveTexture(GL_TEXTURE0);
        glBindTexture(GL_TEXTURE_2D, 0u);

        glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
        glDisable(GL_BLEND);
        glClearDepth(0.0);
        glBindFramebuffer(GL_FRAMEBUFFER, 0u);
        rtStateCache.invalidateTarget();

        if (s_shadowLog && (s_shadowPassCount++ % 30u) == 0u)
        {
            std::fprintf(stderr,
                         "[shadow] pass fbp=0x%x tris=%zu focus=(%.1f,%.1f,%.1f) sun=(%.2f,%.2f,%.2f) amb=(%.2f,%.2f,%.2f) fb=%ux%u zbp=0x%x\n",
                         sf.fbp,
                         sf.casterIndices.size() / 3u,
                         focusPos[0], focusPos[1], focusPos[2],
                         rayDir[0], rayDir[1], rayDir[2],
                         ambientRgb[0], ambientRgb[1], ambientRgb[2],
                         colorEntry.width, colorEntry.height, sf.zbp);
        }

        sf.shadowApplied = true;
        sf.casterVerts.clear();
        sf.casterIndices.clear();
    }

    bool RenderPresent(const GSPresentationRequest &request, int hostWidth, int hostHeight)
    {
        if (!EnsureGlInitialized())
            return false;

        ++rtFrameCounter;

        const bool perfOn = msae_perf::enabled();
        const auto perfT0 = perfOn ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{};

        DrainCommands(true);
        if (pendingUploadDirty.active)
            FlushPendingUploadTransferDirty();

        const GSPmodeState pmode = decodePmode(request.pmode);
        static const bool s_allowInterlace = []() -> bool
        {
            const char *env = std::getenv("MSAE_INTERLACE");
            return env != nullptr && std::strcmp(env, "1") == 0;
        }();
        const bool interlaced = (request.smode2 & 0x1ull) != 0ull;
        const bool frameMode = ((request.smode2 >> 1u) & 0x1ull) != 0ull;
        const bool fieldMode = s_allowInterlace && interlaced && !frameMode;
        const bool oddField = fieldMode && ((request.vsyncTick & 1ull) != 0ull);

        const GSFrameReg df1 = decodeDisplayFrame(request.dispfb1);
        {
            auto it = shadowFrames.find(df1.fbp);
            if (it != shadowFrames.end() &&
                !it->second.shadowApplied &&
                it->second.valid &&
                it->second.hasVehicleCaster &&
                !it->second.casterIndices.empty())
            {
                TryRunDynamicShadowPass(it->second);
            }
        }
        const GSFrameReg df2 = decodeDisplayFrame(request.dispfb2);
        const GSDisplayReadOrigin org1 = decodeDisplayReadOrigin(request.dispfb1);
        const GSDisplayReadOrigin org2 = decodeDisplayReadOrigin(request.dispfb2);
        uint32_t w1 = 0u, h1 = 0u, w2 = 0u, h2 = 0u;
        decodeDisplaySize(request.display1, w1, h1);
        decodeDisplaySize(request.display2, w2, h2);
        const bool valid1 = pmode.enableCrt1 && hasDisplaySetup(request.display1, df1);
        const bool valid2 = pmode.enableCrt2 && hasDisplaySetup(request.display2, df2);

        glBindFramebuffer(GL_FRAMEBUFFER, 0);
        glDisable(GL_SCISSOR_TEST);
        glDisable(GL_DEPTH_TEST);
        glDisable(GL_BLEND);
        glDisable(GL_CULL_FACE);
        glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
        rtStateCache.invalidateTarget();

        if (valid1 || valid2)
        {
            const int bottomOverscan = std::clamp(
                g_hostBottomOverscan.load(std::memory_order_relaxed),
                0,
                std::max(0, hostHeight - 1));
            const float screenW = static_cast<float>(std::max(1, hostWidth));
            const float visibleH = static_cast<float>(std::max(1, hostHeight - bottomOverscan));
            static const float kConfiguredAspect = []() -> float
            {
                if (const char *env = std::getenv("MSAE_ASPECT"))
                {
                    if (std::strcmp(env, "auto") == 0 || std::strcmp(env, "AUTO") == 0)
                        return 0.0f;
                    if (env[0] != '\0')
                    {
                        char *end = nullptr;
                        const float w = std::strtof(env, &end);
                        if (end != env && std::isfinite(w) && w > 0.0f)
                        {
                            float ratio = w;
                            if (*end == ':')
                            {
                                char *endH = nullptr;
                                const float h = std::strtof(end + 1, &endH);
                                if (endH != end + 1 && std::isfinite(h) && h > 0.0f)
                                    ratio = w / h;
                            }
                            if (std::isfinite(ratio) && ratio > 0.0f)
                                return std::max(1.0f, std::min(4.0f, ratio));
                        }
                    }
                }
                return 16.0f / 9.0f;
            }();
            const float screenAspect = screenW / std::max(1.0f, visibleH);
            float targetAspect = (kConfiguredAspect > 0.0f) ? kConfiguredAspect : screenAspect;
            if (kConfiguredAspect > 0.0f &&
                std::fabs(screenAspect - targetAspect) / targetAspect <= 0.03f)
            {
                targetAspect = screenAspect;
            }
            float dstW = screenW;
            float dstH = screenW / targetAspect;
            if (dstH > visibleH)
            {
                dstH = visibleH;
                dstW = visibleH * targetAspect;
            }
            const GLint vpX = static_cast<GLint>((screenW - dstW) * 0.5f);
            const GLint vpY = static_cast<GLint>(bottomOverscan) +
                              static_cast<GLint>((visibleH - dstH) * 0.5f);

            const uint32_t dispW = valid1 && valid2 ? std::max(w1, w2) : (valid1 ? w1 : w2);
            const uint32_t dispH = valid1 && valid2 ? std::max(h1, h2) : (valid1 ? h1 : h2);
            const float topY = (visibleH - dstH) * 0.5f;
            ps2_mouse_host::setActiveDisplayAspect(dstW / std::max(1.0f, dstH));
            ps2_mouse_host::setPresentViewport(
                static_cast<float>(vpX),
                topY,
                dstW,
                dstH,
                static_cast<float>(std::max(1u, dispW)),
                static_cast<float>(std::max(1u, dispH)),
                screenW,
                static_cast<float>(std::max(1, hostHeight)));
            const int srcW = std::clamp<int>(static_cast<int>(std::max(1u, dispW) * resScale), 1, 4096);
            const int srcH = std::clamp<int>(static_cast<int>(std::max(1u, dispH) * resScale), 1, 4096);

            const bool usePostProcess = postProcess.isEnabled() &&
                                        (postProcess.beginSceneCapture(srcW, srcH) != 0u);
            if (!usePostProcess)
            {
                glBindFramebuffer(GL_FRAMEBUFFER, 0);
                glViewport(vpX, vpY, static_cast<GLsizei>(dstW), static_cast<GLsizei>(dstH));
            }

            float sx1 = 1.0f, sy1 = 1.0f, ox1 = 0.0f, oy1 = 0.0f;
            float sx2 = 1.0f, sy2 = 1.0f, ox2 = 0.0f, oy2 = 0.0f;

            glUseProgram(presentProgram);
            if (valid1 && valid2)
            {
                glActiveTexture(GL_TEXTURE0);
                GLuint t1 = ResolveDisplayTexture(0, df1, org1, w1, h1, request, false, sx1, sy1, ox1, oy1);
                glBindTexture(GL_TEXTURE_2D, t1);
                glActiveTexture(GL_TEXTURE1);
                GLuint t2 = ResolveDisplayTexture(1, df2, org2, w2, h2, request, false, sx2, sy2, ox2, oy2);
                glBindTexture(GL_TEXTURE_2D, t2);
                glUniform1i(pLocDualCrt, 1);
                glUniform1f(pLocDispHeight, static_cast<float>(std::max(h1, h2)));
            }
            else
            {
                const GSFrameReg &df = valid1 ? df1 : df2;
                const GSDisplayReadOrigin &org = valid1 ? org1 : org2;
                const uint32_t w = valid1 ? w1 : w2;
                const uint32_t h = valid1 ? h1 : h2;
                glActiveTexture(GL_TEXTURE0);
                GLuint t = ResolveDisplayTexture(0, df, org, w, h, request, true, sx1, sy1, ox1, oy1);
                glBindTexture(GL_TEXTURE_2D, t);
                glUniform1i(pLocDualCrt, 0);
                glUniform1f(pLocDispHeight, static_cast<float>(h));
            }

            glUniform2f(pLocScale1, sx1, sy1);
            glUniform2f(pLocOffset1, ox1, oy1);
            glUniform2f(pLocScale2, sx2, sy2);
            glUniform2f(pLocOffset2, ox2, oy2);
            glUniform1i(pLocSlbg, pmode.slbg ? 1 : 0);
            glUniform1i(pLocMmod, pmode.mmod ? 1 : 0);
            glUniform1f(pLocAlp, std::clamp(static_cast<float>(pmode.alp) / 128.0f, 0.0f, 1.0f));
            glUniform3f(pLocBgColor,
                        static_cast<uint8_t>(request.bgcolor) / 255.0f,
                        static_cast<uint8_t>(request.bgcolor >> 8u) / 255.0f,
                        static_cast<uint8_t>(request.bgcolor >> 16u) / 255.0f);
            glUniform1i(pLocFieldMode, (fieldMode && resScale == 1u) ? 1 : 0);
            glUniform1i(pLocOddField, oddField ? 1 : 0);

            glBindVertexArray(emptyVao);
            glDrawArrays(GL_TRIANGLES, 0, 3);

            if (usePostProcess)
            {
                postProcess.executeAndPresent(
                    emptyVao,
                    srcW,
                    srcH,
                    vpX,
                    vpY,
                    static_cast<int>(dstW),
                    static_cast<int>(dstH));
            }
        }
        else
        {
            ++dgPresNone;
        }

        // Restore clean GL state for Raylib / ImGui
        glBindFramebuffer(GL_FRAMEBUFFER, 0);
        glBindVertexArray(0);
        glUseProgram(0);
        glActiveTexture(GL_TEXTURE1);
        glBindTexture(GL_TEXTURE_2D, 0);
        glActiveTexture(GL_TEXTURE2);
        glBindTexture(GL_TEXTURE_2D, 0);
        glActiveTexture(GL_TEXTURE3);
        glBindTexture(GL_TEXTURE_2D, 0);
        glActiveTexture(GL_TEXTURE0);
        glBindTexture(GL_TEXTURE_2D, 0);
        glViewport(0, 0, std::max(1, hostWidth), std::max(1, hostHeight));
        glEnable(GL_BLEND);
        glBlendEquation(GL_FUNC_ADD);
        glBlendFuncSeparate(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA, GL_ONE, GL_ONE_MINUS_SRC_ALPHA);
        glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);

        if (perfOn)
        {
            const auto now = std::chrono::steady_clock::now();
            msae_perf::recordGsPresent(std::chrono::duration<double, std::milli>(now - perfT0).count());
            const double winSec = std::chrono::duration<double>(now - rtPerfWinStart).count();
            if (winSec >= 2.0)
            {
                std::fprintf(stderr,
                             "[gs_gl] win=%.2fs draws=%llu verts=%llu texMiss=%llu clut=%llu upImg=%llu rawPkts=%llu | "
                             "draw=%.1fms texUp=%.1fms clut=%.1fms upImg=%.1fms xfer=%.1fms rawGif=%.1fms | "
                             "ringWait=%.1fms drainWait=%.1fms(%llu) scan=%.1fms enq=%.1fms sync=%.1fms sites=[%llu,%llu,%llu,%llu,%llu,%llu,%llu,%llu,%llu] | "
                             "d1=%u(%d) d2=%u(%d) main=%u pvbo=%d\n",
                             winSec,
                             static_cast<unsigned long long>(rtDraws),
                             static_cast<unsigned long long>(rtVerts),
                             static_cast<unsigned long long>(rtTexMisses),
                             static_cast<unsigned long long>(rtCluts),
                             static_cast<unsigned long long>(rtUploads),
                             static_cast<unsigned long long>(rtRawGifPkts),
                             static_cast<double>(rtDrawNs) * 1.0e-6,
                             static_cast<double>(rtTexUpNs) * 1.0e-6,
                             static_cast<double>(rtClutNs) * 1.0e-6,
                             static_cast<double>(rtUpImgNs) * 1.0e-6,
                             static_cast<double>(rtTransferNs) * 1.0e-6,
                             static_cast<double>(rtRawGifNs) * 1.0e-6,
                             static_cast<double>(asyncRingWaitNs.exchange(0ull, std::memory_order_relaxed)) * 1.0e-6,
                             static_cast<double>(asyncDrainWaitNs.exchange(0ull, std::memory_order_relaxed)) * 1.0e-6,
                             static_cast<unsigned long long>(asyncDrainCalls.exchange(0ull, std::memory_order_relaxed)),
                             static_cast<double>(asyncScanNs.exchange(0ull, std::memory_order_relaxed)) * 1.0e-6,
                             static_cast<double>(asyncEnqNs.exchange(0ull, std::memory_order_relaxed)) * 1.0e-6,
                             static_cast<double>(asyncSyncFallbackNs.exchange(0ull, std::memory_order_relaxed)) * 1.0e-6,
                             static_cast<unsigned long long>(asyncDrainBySite[1].exchange(0ull, std::memory_order_relaxed)),
                             static_cast<unsigned long long>(asyncDrainBySite[2].exchange(0ull, std::memory_order_relaxed)),
                             static_cast<unsigned long long>(asyncDrainBySite[3].exchange(0ull, std::memory_order_relaxed)),
                             static_cast<unsigned long long>(asyncDrainBySite[4].exchange(0ull, std::memory_order_relaxed)),
                             static_cast<unsigned long long>(asyncDrainBySite[5].exchange(0ull, std::memory_order_relaxed)),
                             static_cast<unsigned long long>(asyncDrainBySite[6].exchange(0ull, std::memory_order_relaxed)),
                             static_cast<unsigned long long>(asyncDrainBySite[7].exchange(0ull, std::memory_order_relaxed)),
                             static_cast<unsigned long long>(asyncDrainBySite[8].exchange(0ull, std::memory_order_relaxed)),
                             static_cast<unsigned long long>(asyncDrainBySite[9].exchange(0ull, std::memory_order_relaxed)),
                             df1.fbp,
                             valid1 ? 1 : 0,
                             df2.fbp,
                             valid2 ? 1 : 0,
                             lastWrittenMainFbp == UINT32_MAX ? 0u : lastWrittenMainFbp,
                             vboPersistentPtr ? 1 : 0);
                std::fprintf(stderr,
                             "[gs_gl.diag] pres[fbo=%llu main=%llu pref=%llu vram=%llu none=%llu] "
                             "uplt[tex=%llu clut=%llu] mirror[calls=%llu px=%llu] "
                             "submit=%llu kept=%llu cull[ztst=%llu fbmsk=%llu scissor=%llu degen=%llu] "
                             "skip[ate=%llu scissor=%llu] glDraw=%llu twopass=%llu\n",
                             static_cast<unsigned long long>(dgPresFbo),
                             static_cast<unsigned long long>(dgPresMain),
                             static_cast<unsigned long long>(dgPresPref),
                             static_cast<unsigned long long>(dgPresVram),
                             static_cast<unsigned long long>(dgPresNone),
                             static_cast<unsigned long long>(dgTexUploadCalls),
                             static_cast<unsigned long long>(dgClutUploadCalls),
                             static_cast<unsigned long long>(dgMirrorCalls),
                             static_cast<unsigned long long>(dgMirrorPixels),
                             static_cast<unsigned long long>(dgSubmitBatches.load(std::memory_order_relaxed)),
                             static_cast<unsigned long long>(dgKeptPrims.load(std::memory_order_relaxed)),
                             static_cast<unsigned long long>(dgCullZtst.load(std::memory_order_relaxed)),
                             static_cast<unsigned long long>(dgCullFbmsk.load(std::memory_order_relaxed)),
                             static_cast<unsigned long long>(dgCullScissor.load(std::memory_order_relaxed)),
                             static_cast<unsigned long long>(dgCullDegen.load(std::memory_order_relaxed)),
                             static_cast<unsigned long long>(dgSkipAte),
                             static_cast<unsigned long long>(dgSkipScissor),
                             static_cast<unsigned long long>(dgDrawCalls),
                             static_cast<unsigned long long>(dgTwoPass));
                std::fprintf(stderr,
                             "[gs_gl.blend] dateDraws=%llu shBlendDraws=%llu dateCopy=%.1fms texBinds=%llu texBind=%.1fms fboBinds=%llu fboBind=%.1fms hist:",
                             static_cast<unsigned long long>(rtDateCopyDraws),
                             static_cast<unsigned long long>(rtShaderBlendDraws),
                             static_cast<double>(rtDateCopyNs) * 1.0e-6,
                             static_cast<unsigned long long>(rtTexBinds),
                             static_cast<double>(rtTexBindNs) * 1.0e-6,
                             static_cast<unsigned long long>(rtFboBinds),
                             static_cast<double>(rtFboBindNs) * 1.0e-6);
                for (uint32_t i = 0u; i < 32u; ++i)
                {
                    if (rtBlendHistogram[i] != 0u)
                        std::fprintf(stderr, " %u:%llu(date=%u,datm=%u,a=%u,b=%u,c=%u,d=%u,pabe=%u)",
                                     i, static_cast<unsigned long long>(rtBlendHistogram[i]),
                                     i & 1u, (i >> 1u) & 1u, (i >> 3u) & 3u, (i >> 5u) & 3u,
                                     (i >> 7u) & 3u, (i >> 9u) & 3u, (i >> 11u) & 1u);
                }
                std::fprintf(stderr, "\n");
                std::fflush(stderr);
                rtDraws = rtVerts = rtTexMisses = rtCluts = rtUploads = 0ull;
                rtDrawNs = rtTexUpNs = rtClutNs = rtUpImgNs = rtTransferNs = rtRawGifNs = rtRawGifPkts = 0ull;
                rtDateCopyDraws = rtShaderBlendDraws = rtDateCopyNs = 0ull;
                rtTexBindNs = rtTexBinds = rtFboBindNs = rtFboBinds = 0ull;
                for (uint32_t i = 0u; i < 32u; ++i)
                    rtBlendHistogram[i] = 0ull;
                dgSubmitBatches.store(0ull, std::memory_order_relaxed);
                dgKeptPrims.store(0ull, std::memory_order_relaxed);
                dgCullZtst.store(0ull, std::memory_order_relaxed);
                dgCullFbmsk.store(0ull, std::memory_order_relaxed);
                dgCullScissor.store(0ull, std::memory_order_relaxed);
                dgCullDegen.store(0ull, std::memory_order_relaxed);
                dgSkipAte = dgSkipScissor = dgDrawCalls = dgTwoPass = 0ull;
                dgMirrorCalls = dgMirrorPixels = 0ull;
                dgTexUploadCalls = dgClutUploadCalls = 0ull;
                dgPresFbo = dgPresMain = dgPresPref = dgPresVram = dgPresNone = 0ull;
                rtPerfWinStart = now;
            }
        }
        return true;
    }

    bool DrainPendingWorkOnRenderThread()
    {
        if (!glInitialized.load(std::memory_order_acquire) || shuttingDown.load(std::memory_order_relaxed))
            return false;
        const uint64_t descR = rawGifDescRead.load(std::memory_order_relaxed);
        const uint64_t descW = rawGifDescWrite.load(std::memory_order_acquire);
        const bool hasRawGif = descR < descW;
        const bool hasCmds = cmdRead.load(std::memory_order_acquire) < cmdWrite.load(std::memory_order_acquire);
        if (!hasRawGif && !hasCmds)
            return false;

        if (hasRawGif)
        {
            constexpr uint64_t kCoopRawGifChunk = 1024ull;
            const uint64_t chunkEnd = (descW - descR > kCoopRawGifChunk) ? (descR + kCoopRawGifChunk) : descW;
            DrainRawGifOnRenderThread(chunkEnd, /*flushAtTarget=*/false);
        }
        DrainCommands(true);
        return true;
    }

    void ResetGlStateForHostOnRenderThread()
    {
        if (!glInitialized.load(std::memory_order_acquire) || shuttingDown.load(std::memory_order_relaxed))
            return;
        glBindFramebuffer(GL_FRAMEBUFFER, 0);
        glDisable(GL_SCISSOR_TEST);
        glDisable(GL_PRIMITIVE_RESTART);
        glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
        glUseProgram(0);
        glBindVertexArray(0);
        rtStateCache.invalidateTarget();
    }
};

// =============================================================================
// Public GSGlBackend Interface
// =============================================================================

GSGlBackend::GSGlBackend()
    : m_impl(std::make_unique<Impl>())
{
}

GSGlBackend::~GSGlBackend() = default;

void GSGlBackend::Initialize(uint8_t *vram, uint32_t vramSize)
{
    if (vram && vramSize < GSMem::MEMORY_SIZE)
        throw std::invalid_argument("GS GL backend requires at least 4 MiB of VRAM");
    m_impl->WaitForRenderDrain();
    m_impl->vram = vram;
    m_impl->vramSize = vramSize;
    Reset();
}

void GSGlBackend::Reset()
{
    m_impl->FlushOpenDraw();
    m_impl->producerClutCbp.fill(UINT32_MAX);
    m_impl->producerClutDirty = false;
    m_impl->producerLastEmittedCbp = UINT32_MAX;
    ++m_impl->producerClutVramEpoch;
    GlCmd cmd{};
    cmd.type = GlCmdType::Reset;
    m_impl->PublishCmd(cmd);
    m_impl->producerTransferSnapshot = {};
    m_impl->producerTransferSnapshot.direction = 3u;
    if (!m_impl->glInitialized.load(std::memory_order_acquire))
        m_impl->DrainOnProducerIfNoGl();
}

void GSGlBackend::BeginPacket()
{
    ++m_impl->packetDepth;
}

void GSGlBackend::EndPacket()
{
    if (m_impl->packetDepth > 0u)
    {
        --m_impl->packetDepth;
    }
}

void GSGlBackend::Submit(const GSPrimitiveBatch &batch)
{
    const bool perfOn = msae_perf::enabled();
    const auto perfT0 = perfOn ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{};
    static const bool diagOn = msae_perf::enabled();
    if (diagOn)
        m_impl->dgSubmitBatches.fetch_add(1ull, std::memory_order_relaxed);

    const GSDrawState &s = batch.state;
    const GSContext &ctx = s.context;
    const float ofx = static_cast<float>(ctx.xyoffset.ofx >> 4);
    const float ofy = static_cast<float>(ctx.xyoffset.ofy >> 4);
    const uint8_t zpsm = ctx.zbuf.psm;
    const bool zWriteActive = (((ctx.test >> 17u) & 3u) != 0u) && !ctx.zbuf.zmask;
    const bool fst = s.prim.fst;
    const bool iip = s.prim.iip;

    GlVertex outVerts[6];
    uint32_t addCount = 0u;

    auto makeVert = [&](const GSVertex &src, const GSVertex &colorSrc) -> GlVertex
    {
        GlVertex v{};
        v.x = src.x - ofx;
        v.y = src.y - ofy;
        v.z = normalizeZ(src.z, zpsm);
        if (fst)
        {
            v.s = static_cast<float>(src.u) * (1.0f / 16.0f);
            v.t = static_cast<float>(src.v) * (1.0f / 16.0f);
            v.q = 1.0f;
        }
        else
        {
            v.s = src.s;
            v.t = src.t;
            v.q = src.q;
        }
        v.r = colorSrc.r;
        v.g = colorSrc.g;
        v.b = colorSrc.b;
        v.a = colorSrc.a;
        v.fog = src.fog;
        return v;
    };

    switch (s.prim.type)
    {
    case GS_PRIM_TRIANGLE:
    case GS_PRIM_TRISTRIP:
    case GS_PRIM_TRIFAN:
    {
        if (batch.vertexCount < 3u)
            return;
        if (((ctx.test >> 17u) & 3u) == 0u)
        {
            m_impl->dgCullZtst.fetch_add(1ull, std::memory_order_relaxed);
            return;
        }
        if (ctx.frame.fbmsk == 0xFFFFFFFFu && !zWriteActive)
        {
            m_impl->dgCullFbmsk.fetch_add(1ull, std::memory_order_relaxed);
            return;
        }
        const float fx0 = batch.vertices[0].x - ofx;
        const float fy0 = batch.vertices[0].y - ofy;
        const float fx1 = batch.vertices[1].x - ofx;
        const float fy1 = batch.vertices[1].y - ofy;
        const float fx2 = batch.vertices[2].x - ofx;
        const float fy2 = batch.vertices[2].y - ofy;
        const float minX = std::min({fx0, fx1, fx2});
        const float maxX = std::max({fx0, fx1, fx2});
        const float minY = std::min({fy0, fy1, fy2});
        const float maxY = std::max({fy0, fy1, fy2});
        if (maxX < static_cast<float>(ctx.scissor.x0) || minX > static_cast<float>(ctx.scissor.x1) ||
            maxY < static_cast<float>(ctx.scissor.y0) || minY > static_cast<float>(ctx.scissor.y1))
        {
            m_impl->dgCullScissor.fetch_add(1ull, std::memory_order_relaxed);
            return;
        }
        const float denom = (fy1 - fy2) * (fx0 - fx2) + (fx2 - fx1) * (fy0 - fy2);
        if (std::fabs(denom) < 0.001f)
        {
            m_impl->dgCullDegen.fetch_add(1ull, std::memory_order_relaxed);
            return;
        }
        const GSVertex &cSrc = iip ? batch.vertices[0] : batch.vertices[2];
        outVerts[0] = makeVert(batch.vertices[0], iip ? batch.vertices[0] : cSrc);
        outVerts[1] = makeVert(batch.vertices[1], iip ? batch.vertices[1] : cSrc);
        outVerts[2] = makeVert(batch.vertices[2], batch.vertices[2]);
        addCount = 3u;
        break;
    }
    case GS_PRIM_SPRITE:
    {
        if (batch.vertexCount < 2u)
            return;
        const GSVertex &v0 = batch.vertices[0];
        const GSVertex &v1 = batch.vertices[1];
        float x0 = v0.x - ofx;
        float y0 = v0.y - ofy;
        float x1 = v1.x - ofx;
        float y1 = v1.y - ofy;
        if (std::fabs(x1 - x0) < 0.0625f) x1 = x0 + 1.0f;
        if (std::fabs(y1 - y0) < 0.0625f) y1 = y0 + 1.0f;

        const float z1 = normalizeZ(v1.z, zpsm);
        float s0, t0, s1, t1;
        if (fst)
        {
            s0 = static_cast<float>(v0.u) * (1.0f / 16.0f);
            t0 = static_cast<float>(v0.v) * (1.0f / 16.0f);
            s1 = static_cast<float>(v1.u) * (1.0f / 16.0f);
            t1 = static_cast<float>(v1.v) * (1.0f / 16.0f);
        }
        else
        {
            const float q0 = (std::fabs(v0.q) > 1.0e-8f) ? v0.q : 1.0f;
            const float q1 = (std::fabs(v1.q) > 1.0e-8f) ? v1.q : 1.0f;
            s0 = v0.s / q0;
            t0 = v0.t / q0;
            s1 = v1.s / q1;
            t1 = v1.t / q1;
        }
        const GlVertex tl{x0, y0, z1, s0, t0, 1.0f, v1.r, v1.g, v1.b, v1.a, v1.fog, 0, 0, 0};
        const GlVertex tr{x1, y0, z1, s1, t0, 1.0f, v1.r, v1.g, v1.b, v1.a, v1.fog, 0, 0, 0};
        const GlVertex br{x1, y1, z1, s1, t1, 1.0f, v1.r, v1.g, v1.b, v1.a, v1.fog, 0, 0, 0};
        const GlVertex bl{x0, y1, z1, s0, t1, 1.0f, v1.r, v1.g, v1.b, v1.a, v1.fog, 0, 0, 0};
        outVerts[0] = tl;
        outVerts[1] = tr;
        outVerts[2] = br;
        outVerts[3] = tl;
        outVerts[4] = br;
        outVerts[5] = bl;
        addCount = 6u;
        break;
    }
    case GS_PRIM_LINE:
    case GS_PRIM_LINESTRIP:
    {
        if (batch.vertexCount < 2u)
            return;
        const GlVertex a = makeVert(batch.vertices[0], iip ? batch.vertices[0] : batch.vertices[1]);
        const GlVertex b = makeVert(batch.vertices[1], batch.vertices[1]);
        const float dx = b.x - a.x;
        const float dy = b.y - a.y;
        const float len = std::sqrt(dx * dx + dy * dy);
        float nx = 0.0f, ny = 0.5f;
        if (len > 1.0e-4f)
        {
            nx = -dy / len * 0.5f;
            ny = dx / len * 0.5f;
        }
        GlVertex a0 = a, a1 = a, b0 = b, b1 = b;
        a0.x -= nx; a0.y -= ny;
        a1.x += nx; a1.y += ny;
        b0.x -= nx; b0.y -= ny;
        b1.x += nx; b1.y += ny;
        outVerts[0] = a0; outVerts[1] = b0; outVerts[2] = b1;
        outVerts[3] = a0; outVerts[4] = b1; outVerts[5] = a1;
        addCount = 6u;
        break;
    }
    case GS_PRIM_POINT:
    {
        if (batch.vertexCount < 1u)
            return;
        GlVertex p = makeVert(batch.vertices[0], batch.vertices[0]);
        GlVertex tl = p, tr = p, br = p, bl = p;
        tr.x += 1.0f;
        br.x += 1.0f; br.y += 1.0f;
        bl.y += 1.0f;
        outVerts[0] = tl; outVerts[1] = tr; outVerts[2] = br;
        outVerts[3] = tl; outVerts[4] = br; outVerts[5] = bl;
        addCount = 6u;
        break;
    }
    default:
        return;
    }

    if (diagOn)
        m_impl->dgKeptPrims.fetch_add(1ull, std::memory_order_relaxed);

    if (m_impl->producerClutDirty && s.prim.tme && isIndexedPsm(ctx.tex0.psm))
    {
        const GSTex0Reg &pt = m_impl->producerPendingClutTex0;
        const GSTexClutReg &pc = m_impl->producerPendingTexclut;
        const uint8_t fourBit = isFourBitIndexedPsm(pt.psm) ? 1u : 0u;
        const uint32_t texclutPacked = static_cast<uint32_t>(pc.cbw) |
                                       (static_cast<uint32_t>(pc.cou) << 6u) |
                                       (static_cast<uint32_t>(pc.cov) << 12u);
        const bool changed =
            m_impl->producerLastEmittedCbp != pt.cbp ||
            m_impl->producerLastEmittedCpsm != pt.cpsm ||
            m_impl->producerLastEmittedCsm != pt.csm ||
            m_impl->producerLastEmittedCsa != pt.csa ||
            m_impl->producerLastEmittedFourBit != fourBit ||
            m_impl->producerLastEmittedTexclut != texclutPacked ||
            m_impl->producerLastEmittedClutEpoch != m_impl->producerClutVramEpoch;
        if (changed)
        {
            m_impl->FlushOpenDraw();
            GlCmd cmd{};
            cmd.type = GlCmdType::LoadClut;
            cmd.payload.clut.tex0 = pt;
            cmd.payload.clut.texclut = pc;
            m_impl->PublishCmd(cmd);
            if (!m_impl->glInitialized.load(std::memory_order_acquire))
                m_impl->DrainOnProducerIfNoGl();
            m_impl->producerLastEmittedCbp = pt.cbp;
            m_impl->producerLastEmittedCpsm = pt.cpsm;
            m_impl->producerLastEmittedCsm = pt.csm;
            m_impl->producerLastEmittedCsa = pt.csa;
            m_impl->producerLastEmittedFourBit = fourBit;
            m_impl->producerLastEmittedTexclut = texclutPacked;
            m_impl->producerLastEmittedClutEpoch = m_impl->producerClutVramEpoch;
        }
        m_impl->producerClutDirty = false;
    }

    const GlDrawKey key = makeDrawKey(s);
    const bool allowCoalesce = (key.abe == 0u) || Impl::isHardwareBlendSupported(key.abe, key.alpha, key.pabe);
    if (m_impl->openDrawValid &&
        !(allowCoalesce && m_impl->openDrawMode == OpenDrawMode::VtxRing && m_impl->openDrawState == key && m_impl->openDrawVtxCount + addCount <= kMaxCoalescedVerts))
    {
        m_impl->FlushOpenDraw();
    }

    const uint64_t vtxStart = m_impl->AllocContiguousVertices(addCount);
    std::memcpy(m_impl->vtxRing.data() + (vtxStart & kVtxRingMask), outVerts, addCount * sizeof(GlVertex));

    if (m_impl->openDrawValid && m_impl->openDrawMode == OpenDrawMode::VtxRing &&
        vtxStart == m_impl->openDrawVtxStart + m_impl->openDrawVtxCount)
    {
        m_impl->openDrawVtxCount += addCount;
    }
    else
    {
        if (m_impl->openDrawValid)
            m_impl->FlushOpenDraw();
        m_impl->openDrawValid = true;
        m_impl->openDrawMode = OpenDrawMode::VtxRing;
        m_impl->openDrawState = key;
        m_impl->openDrawVtxStart = vtxStart;
        m_impl->openDrawVtxCount = addCount;
    }
    if (!allowCoalesce)
        m_impl->FlushOpenDraw();

    if (perfOn)
    {
        const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - perfT0).count();
        msae_perf::recordGsDraw(ms, static_cast<uint32_t>(s.prim.type), 0u);
    }
}

void GSGlBackend::LoadClut(const GSTex0Reg &tex0, const GSTexClutReg &texclut)
{
    if (!m_impl->vram || (!isFourBitIndexedPsm(tex0.psm) && !isEightBitIndexedPsm(tex0.psm)))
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
        m_impl->producerClutCbp[0] = tex0.cbp;
        break;
    case 3u:
        m_impl->producerClutCbp[1] = tex0.cbp;
        break;
    case 4u:
        if (m_impl->producerClutCbp[0] == tex0.cbp && m_impl->producerClutVramEpoch == m_impl->producerLastEmittedClutEpoch)
            return;
        m_impl->producerClutCbp[0] = tex0.cbp;
        break;
    case 5u:
        if (m_impl->producerClutCbp[1] == tex0.cbp && m_impl->producerClutVramEpoch == m_impl->producerLastEmittedClutEpoch)
            return;
        m_impl->producerClutCbp[1] = tex0.cbp;
        break;
    default:
        return;
    }

    m_impl->producerPendingClutTex0 = tex0;
    m_impl->producerPendingTexclut = texclut;
    m_impl->producerClutDirty = true;
}

void GSGlBackend::BeginTransfer(const GSTransferCommand &command)
{
    m_impl->FlushOpenDraw();
    m_impl->producerActiveUploadNearClut = false;
    if (command.direction == 0u || command.direction == 2u)
    {
        const uint32_t dbp = command.bitbltbuf.dbp;
        if (command.bitbltbuf.dpsm == GS_PSM_CT32 || command.bitbltbuf.dpsm == GS_PSM_CT24 ||
            command.bitbltbuf.dpsm == GS_PSM_CT16 || command.bitbltbuf.dpsm == GS_PSM_CT16S)
        {
            ++m_impl->producerClutVramEpoch;
            m_impl->producerActiveUploadNearClut = true;
        }
        else if (m_impl->producerLastEmittedCbp != UINT32_MAX &&
                 std::abs(static_cast<int32_t>(dbp) - static_cast<int32_t>(m_impl->producerLastEmittedCbp)) < 64)
        {
            ++m_impl->producerClutVramEpoch;
            m_impl->producerActiveUploadNearClut = true;
        }
        for (uint32_t &cbp : m_impl->producerClutCbp)
        {
            if (cbp != UINT32_MAX && std::abs(static_cast<int32_t>(dbp) - static_cast<int32_t>(cbp)) < 64)
                cbp = UINT32_MAX;
        }
    }
    m_impl->producerTransferSnapshot.x = command.trxpos.dsax;
    m_impl->producerTransferSnapshot.y = command.trxpos.dsay;
    m_impl->producerTransferSnapshot.totalPixels = static_cast<uint32_t>(command.trxreg.rrw) * static_cast<uint32_t>(command.trxreg.rrh);
    m_impl->producerTransferSnapshot.copiedPixels = 0u;
    m_impl->producerTransferSnapshot.direction = command.direction;
    m_impl->producerTransferSnapshot.localToHostPendingBytes = 0u;
    if (command.direction == 1u)
    {
        std::lock_guard<std::mutex> lock(m_impl->localToHostMutex);
        m_impl->producerLastLocalToHostKey = GSGlBackend::Impl::LocalToHostKey{
            command.bitbltbuf.sbp,
            std::max<uint32_t>(command.bitbltbuf.sbw, 1u),
            command.bitbltbuf.spsm,
            command.trxpos.ssax,
            command.trxpos.ssay,
            command.trxreg.rrw,
            command.trxreg.rrh};
    }

    GlCmd cmd{};
    cmd.type = GlCmdType::BeginTransfer;
    cmd.payload.transfer = command;
    m_impl->PublishCmd(cmd);
    if (command.direction == 1u)
    {
        if (m_impl->inRenderThreadRawGifDrain)
            m_impl->DrainCommands(true);
        else
            m_impl->WaitForRenderDrain();
    }
    else if (!m_impl->glInitialized.load(std::memory_order_acquire))
    {
        m_impl->DrainOnProducerIfNoGl();
    }
}

void GSGlBackend::UploadImage(const uint8_t *data, uint32_t sizeBytes)
{
    if (!data || sizeBytes == 0u)
        return;
    const bool perfOn = msae_perf::enabled();
    const auto perfT0 = perfOn ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{};

    m_impl->FlushOpenDraw();
    uint32_t offset = 0u;
    while (offset < sizeBytes)
    {
        const uint32_t chunk = std::min<uint32_t>(sizeBytes - offset, static_cast<uint32_t>(kUploadRingCapacity / 2u));
        const uint64_t uploadOff = m_impl->AllocUploadBytes(data + offset, chunk);
        GlCmd cmd{};
        cmd.type = GlCmdType::UploadImage;
        cmd.u0 = chunk;
        cmd.uploadOffset = uploadOff;
        m_impl->PublishCmd(cmd);
        offset += chunk;
    }

    if (!m_impl->glInitialized.load(std::memory_order_acquire))
        m_impl->DrainOnProducerIfNoGl();

    if (perfOn)
        msae_perf::recordGsUpload(std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - perfT0).count());
}

void GSGlBackend::Flush()
{
    m_impl->FlushOpenDraw();
}

void GSGlBackend::TextureFlush()
{
    // VRAM dirty-page epochs drive texture cache invalidation; TEXFLUSH does not need to break batching.
}

void GSGlBackend::Sync(GSSyncReason reason)
{
    m_impl->FlushOpenDraw();
    // Only synchronous CPU readback / snapshot needs RenderThread drain;
    // Finish/Reset/Presentation proceed asynchronously in FIFO order.
    if (reason == GSSyncReason::LocalToHost || reason == GSSyncReason::DebugReadback)
        m_impl->WaitForRenderDrain();
}

PresentationFrame GSGlBackend::Present(const GSPresentationRequest &)
{
    // Direct GPU presentation path is active (RenderDirectHostPresent).
    return {};
}

bool GSGlBackend::RenderDirectHostPresent(const GSPresentationRequest &request, int hostWidth, int hostHeight)
{
    return m_impl->RenderPresent(request, hostWidth, hostHeight);
}

bool GSGlBackend::ClearFramebuffer(const GSContext &context, uint32_t rgba)
{
    m_impl->FlushOpenDraw();
    GlCmd cmd{};
    cmd.type = GlCmdType::ClearFramebuffer;
    cmd.payload.clear.context = context;
    cmd.payload.clear.rgba = rgba;
    m_impl->PublishCmd(cmd);
    if (!m_impl->glInitialized.load(std::memory_order_acquire))
        m_impl->DrainOnProducerIfNoGl();
    return true;
}

uint32_t GSGlBackend::ConsumeLocalToHostBytes(uint8_t *dst, uint32_t maxBytes)
{
    m_impl->WaitForRenderDrain();
    std::lock_guard<std::mutex> lock(m_impl->localToHostMutex);
    if (!dst || maxBytes == 0u || m_impl->localToHostReadPos >= m_impl->localToHostBuffer.size())
        return 0u;
    const size_t count = std::min<size_t>(maxBytes, m_impl->localToHostBuffer.size() - m_impl->localToHostReadPos);
    std::memcpy(dst, m_impl->localToHostBuffer.data() + m_impl->localToHostReadPos, count);
    m_impl->localToHostReadPos += count;
    m_impl->activeTransferState.localToHostPendingBytes = m_impl->localToHostBuffer.size() - m_impl->localToHostReadPos;
    return static_cast<uint32_t>(count);
}

uint32_t GSGlBackend::ReadVram(uint32_t psm, uint32_t base, uint32_t bw, uint32_t x, uint32_t y) const
{
    m_impl->WaitForRenderDrain();
    return m_impl->ReadVramPixel(psm, base, bw, x, y);
}

void GSGlBackend::WriteVram(uint32_t psm, uint32_t base, uint32_t bw, uint32_t x, uint32_t y, uint32_t value)
{
    m_impl->WaitForRenderDrain();
    m_impl->WriteVramPixel(psm, base, bw, x, y, value);
}

void GSGlBackend::SnapshotVram(std::vector<uint8_t> &out) const
{
    m_impl->WaitForRenderDrain();
    if (!m_impl->vram || m_impl->vramSize == 0u)
    {
        out.clear();
        return;
    }
    out.assign(m_impl->vram, m_impl->vram + m_impl->vramSize);
}

GSTransferSnapshot GSGlBackend::GetTransferSnapshot() const
{
    return m_impl->activeTransferState;
}

namespace msae_gs
{
    void glRegisterRawGifConsumer(GSRasterBackend *backend, void *ctx, void (*cb)(void *, uint8_t, const uint8_t *, uint32_t, uint32_t, uint32_t))
    {
        if (!backend || !backend->SupportsDirectHostPresent())
            return;
        auto *impl = static_cast<GSGlBackend *>(backend)->implPtr();
        if (!impl)
            return;
        impl->rawGifCallbackCtx = ctx;
        impl->rawGifCallback = cb;
    }

    bool glTryEnqueueRawGif(GSRasterBackend *backend, const uint8_t *data, uint32_t sizeBytes)
    {
        if (!backend || !backend->SupportsDirectHostPresent())
            return false;
        auto *impl = static_cast<GSGlBackend *>(backend)->implPtr();
        return impl && impl->TryEnqueueRawGif(data, sizeBytes);
    }

    bool glTryEnqueueRawGifNativeUpload(GSRasterBackend *backend,
                                        uint64_t bitbltbuf,
                                        uint64_t trxpos,
                                        uint64_t trxreg,
                                        uint64_t trxdir,
                                        const uint8_t *data,
                                        uint32_t sizeBytes)
    {
        if (!backend || !backend->SupportsDirectHostPresent())
            return false;
        auto *impl = static_cast<GSGlBackend *>(backend)->implPtr();
        return impl && impl->TryEnqueueRawGifNativeUpload(bitbltbuf, trxpos, trxreg, trxdir, data, sizeBytes);
    }

    bool glTryEnqueueRawGifClear(GSRasterBackend *backend, uint8_t kind, uint32_t u0, uint32_t u1)
    {
        if (!backend || !backend->SupportsDirectHostPresent())
            return false;
        auto *impl = static_cast<GSGlBackend *>(backend)->implPtr();
        return impl && impl->TryEnqueueRawGifClear(kind, u0, u1);
    }

    void glDrainRawGifOnRenderThread(GSRasterBackend *backend)
    {
        if (!backend || !backend->SupportsDirectHostPresent())
            return;
        auto *impl = static_cast<GSGlBackend *>(backend)->implPtr();
        if (impl)
            impl->DrainRawGifOnRenderThread();
    }

    uint64_t glGetRawGifWriteCursor(GSRasterBackend *backend)
    {
        if (!backend || !backend->SupportsDirectHostPresent())
            return 0ull;
        auto *impl = static_cast<GSGlBackend *>(backend)->implPtr();
        return impl ? impl->rawGifDescWrite.load(std::memory_order_acquire) : 0ull;
    }

    void glDrainRawGifUpToOnRenderThread(GSRasterBackend *backend, uint64_t targetWrite)
    {
        if (!backend || !backend->SupportsDirectHostPresent())
            return;
        auto *impl = static_cast<GSGlBackend *>(backend)->implPtr();
        if (impl)
            impl->DrainRawGifOnRenderThread(targetWrite);
    }

    bool glDrainActiveOnRenderThread()
    {
        auto *impl = GSGlBackend::Impl::s_activeGlImpl;
        return impl && impl->DrainPendingWorkOnRenderThread();
    }

    void glResetStateForHostOnRenderThread()
    {
        auto *impl = GSGlBackend::Impl::s_activeGlImpl;
        if (impl)
            impl->ResetGlStateForHostOnRenderThread();
    }

    void glSetHostBottomOverscan(int extraPx)
    {
        g_hostBottomOverscan.store(std::max(0, extraPx), std::memory_order_relaxed);
    }

    void glWaitForRawGifDrain(GSRasterBackend *backend, uint32_t siteId = 0u)
    {
        if (!backend || !backend->SupportsDirectHostPresent())
            return;
        auto *impl = static_cast<GSGlBackend *>(backend)->implPtr();
        if (impl)
            impl->WaitForRawGifDrain(siteId);
    }

    bool glTryConsumeLocalToHostAsync(GSRasterBackend *backend, uint8_t *dst, uint32_t maxBytes, uint32_t &outBytes)
    {
        if (!backend || !backend->SupportsDirectHostPresent() || !dst || maxBytes == 0u)
            return false;
        auto *impl = static_cast<GSGlBackend *>(backend)->implPtr();
        if (!impl || !impl->glInitialized.load(std::memory_order_acquire))
            return false;
        std::lock_guard<std::mutex> lock(impl->localToHostMutex);
        const GSGlBackend::Impl::LocalToHostCacheEntry *best = nullptr;
        for (const auto &e : impl->l2hCache)
        {
            if (e.data.size() != maxBytes)
                continue;
            if (e.key == impl->producerLastLocalToHostKey)
            {
                best = &e;
                break;
            }
            if (!best || e.seq > best->seq)
                best = &e;
        }
        if (!best || best->data.empty())
        {
            return false;
        }
        const uint32_t count = std::min<uint32_t>(maxBytes, static_cast<uint32_t>(best->data.size()));
        std::memcpy(dst, best->data.data(), count);
        outBytes = count;
        return true;
    }

    void glRecordAsyncGifProfile(GSRasterBackend *backend, uint64_t scanNs, uint64_t enqNs, uint64_t syncFallbackNs)
    {
        if (!backend || !backend->SupportsDirectHostPresent())
            return;
        auto *impl = static_cast<GSGlBackend *>(backend)->implPtr();
        if (!impl)
            return;
        if (scanNs)
            impl->asyncScanNs.fetch_add(scanNs, std::memory_order_relaxed);
        if (enqNs)
            impl->asyncEnqNs.fetch_add(enqNs, std::memory_order_relaxed);
        if (syncFallbackNs)
            impl->asyncSyncFallbackNs.fetch_add(syncFallbackNs, std::memory_order_relaxed);
    }

    bool glTrySubmitPackedTriStrip(
        GSRasterBackend *backend,
        const GSDrawState &state,
        const uint8_t *data,
        uint32_t nloop,
        bool isXyzf2,
        GSVertex *vtxQueue,
        int &vtxCount,
        int &vtxIndex,
        float &curS,
        float &curT,
        float &curQ,
        uint8_t &curR,
        uint8_t &curG,
        uint8_t &curB,
        uint8_t &curA,
        uint16_t curU,
        uint16_t curV,
        uint8_t curFog)
    {
        if (!backend || !backend->SupportsDirectHostPresent() || !data || !vtxQueue)
            return false;

        auto *impl = static_cast<GSGlBackend *>(backend)->implPtr();
        if (!impl)
            return false;

        const bool perfOn = msae_perf::enabled();
        const auto perfT0 = perfOn ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{};
        static const bool diagOn = msae_perf::enabled();

        const GSContext &ctx = state.context;
        const uint8_t primType = state.prim.type;
        const bool ztstZero = (((ctx.test >> 17u) & 3u) == 0u);
        const bool zWriteActive = !ztstZero && !ctx.zbuf.zmask;
        const bool fbmskCull = (ctx.frame.fbmsk == 0xFFFFFFFFu && !zWriteActive);
        const bool cullAll = ztstZero || fbmskCull;

        const float ofx = static_cast<float>(ctx.xyoffset.ofx >> 4);
        const float ofy = static_cast<float>(ctx.xyoffset.ofy >> 4);
        const float scX0 = static_cast<float>(ctx.scissor.x0);
        const float scX1 = static_cast<float>(ctx.scissor.x1);
        const float scY0 = static_cast<float>(ctx.scissor.y0);
        const float scY1 = static_cast<float>(ctx.scissor.y1);
        const uint8_t zpsm = ctx.zbuf.psm;
        const bool fst = state.prim.fst;
        const bool iip = state.prim.iip;

        thread_local std::vector<GlVertex> stripVerts;
        stripVerts.clear();
        if (!cullAll && nloop > 0u)
            stripVerts.reserve(static_cast<size_t>(nloop) * 3u);

        uint64_t localBatches = 0ull;
        uint64_t localZtst = 0ull;
        uint64_t localFbmsk = 0ull;
        uint64_t localScissor = 0ull;
        uint64_t localDegen = 0ull;
        uint64_t localKept = 0ull;

        auto toGlVert = [&](const GSVertex &src, const GSVertex &colorSrc, float fx, float fy) noexcept -> GlVertex
        {
            GlVertex gv{};
            gv.x = fx;
            gv.y = fy;
            gv.z = normalizeZ(src.z, zpsm);
            if (fst)
            {
                gv.s = static_cast<float>(src.u) * (1.0f / 16.0f);
                gv.t = static_cast<float>(src.v) * (1.0f / 16.0f);
                gv.q = 1.0f;
            }
            else
            {
                gv.s = src.s;
                gv.t = src.t;
                gv.q = src.q;
            }
            gv.r = colorSrc.r;
            gv.g = colorSrc.g;
            gv.b = colorSrc.b;
            gv.a = colorSrc.a;
            gv.fog = src.fog;
            return gv;
        };

        auto load64 = [](const uint8_t *p) noexcept -> uint64_t
        {
            uint64_t v;
            std::memcpy(&v, p, 8u);
            return v;
        };

        const uint8_t *ptr = data;
        for (uint32_t loop = 0u; loop < nloop; ++loop, ptr += 48u)
        {
            const uint64_t stLo = load64(ptr);
            const uint64_t stHi = load64(ptr + 8u);
            const uint64_t colLo = load64(ptr + 16u);
            const uint64_t colHi = load64(ptr + 24u);
            const uint64_t xyzLo = load64(ptr + 32u);
            const uint64_t xyzHi = load64(ptr + 40u);

            const uint32_t sBits = static_cast<uint32_t>(stLo & 0xFFFFFFFFu);
            const uint32_t tBits = static_cast<uint32_t>((stLo >> 32u) & 0xFFFFFFFFu);
            const uint32_t qBits = static_cast<uint32_t>(stHi & 0xFFFFFFFFu);
            std::memcpy(&curS, &sBits, 4u);
            std::memcpy(&curT, &tBits, 4u);
            std::memcpy(&curQ, &qBits, 4u);
            if (curQ == 0.0f)
                curQ = 1.0f;

            curR = static_cast<uint8_t>(colLo & 0xFFu);
            curG = static_cast<uint8_t>((colLo >> 32u) & 0xFFu);
            curB = static_cast<uint8_t>(colHi & 0xFFu);
            curA = static_cast<uint8_t>((colHi >> 32u) & 0xFFu);

            const uint16_t vx = static_cast<uint16_t>(xyzLo & 0xFFFFu);
            const uint16_t vy = static_cast<uint16_t>((xyzLo >> 32u) & 0xFFFFu);
            const uint32_t vz = isXyzf2
                                    ? static_cast<uint32_t>((xyzHi >> 4u) & 0xFFFFFFu)
                                    : static_cast<uint32_t>(xyzHi & 0xFFFFFFFFu);
            const uint8_t vfog = isXyzf2
                                     ? static_cast<uint8_t>((xyzHi >> 36u) & 0xFFu)
                                     : curFog;
            const bool drawing = ((xyzHi >> 47u) & 1u) == 0u;

            GSVertex &vtx = vtxQueue[vtxCount];
            vtx.x = static_cast<float>(vx) * (1.0f / 16.0f);
            vtx.y = static_cast<float>(vy) * (1.0f / 16.0f);
            vtx.z = static_cast<float>(vz);
            vtx.r = curR;
            vtx.g = curG;
            vtx.b = curB;
            vtx.a = curA;
            vtx.q = curQ;
            vtx.s = curS;
            vtx.t = curT;
            vtx.u = curU;
            vtx.v = curV;
            vtx.fog = vfog;

            ++vtxCount;
            ++vtxIndex;
            if (vtxCount >= 3)
            {
                if (drawing)
                {
                    ++localBatches;
                    if (ztstZero)
                    {
                        ++localZtst;
                    }
                    else if (fbmskCull)
                    {
                        ++localFbmsk;
                    }
                    else
                    {
                        const float fx0 = vtxQueue[0].x - ofx;
                        const float fy0 = vtxQueue[0].y - ofy;
                        const float fx1 = vtxQueue[1].x - ofx;
                        const float fy1 = vtxQueue[1].y - ofy;
                        const float fx2 = vtxQueue[2].x - ofx;
                        const float fy2 = vtxQueue[2].y - ofy;
                        const float minX = std::min({fx0, fx1, fx2});
                        const float maxX = std::max({fx0, fx1, fx2});
                        const float minY = std::min({fy0, fy1, fy2});
                        const float maxY = std::max({fy0, fy1, fy2});
                        if (maxX < scX0 || minX > scX1 || maxY < scY0 || minY > scY1)
                        {
                            ++localScissor;
                        }
                        else
                        {
                            const float denom = (fy1 - fy2) * (fx0 - fx2) + (fx2 - fx1) * (fy0 - fy2);
                            if (std::fabs(denom) < 0.001f)
                            {
                                ++localDegen;
                            }
                            else
                            {
                                ++localKept;
                                const GSVertex &cSrc = iip ? vtxQueue[0] : vtxQueue[2];
                                stripVerts.push_back(toGlVert(vtxQueue[0], iip ? vtxQueue[0] : cSrc, fx0, fy0));
                                stripVerts.push_back(toGlVert(vtxQueue[1], iip ? vtxQueue[1] : cSrc, fx1, fy1));
                                stripVerts.push_back(toGlVert(vtxQueue[2], vtxQueue[2], fx2, fy2));
                            }
                        }
                    }
                }

                if (primType == GS_PRIM_TRIANGLE)
                {
                    vtxCount = 0;
                }
                else if (primType == GS_PRIM_TRISTRIP)
                {
                    vtxQueue[0] = vtxQueue[1];
                    vtxQueue[1] = vtxQueue[2];
                    vtxCount = 2;
                }
                else
                {
                    vtxQueue[1] = vtxQueue[2];
                    vtxCount = 2;
                }
            }
        }

        if (diagOn && localBatches > 0ull)
        {
            impl->dgSubmitBatches.fetch_add(localBatches, std::memory_order_relaxed);
            if (localZtst) impl->dgCullZtst.fetch_add(localZtst, std::memory_order_relaxed);
            if (localFbmsk) impl->dgCullFbmsk.fetch_add(localFbmsk, std::memory_order_relaxed);
            if (localScissor) impl->dgCullScissor.fetch_add(localScissor, std::memory_order_relaxed);
            if (localDegen) impl->dgCullDegen.fetch_add(localDegen, std::memory_order_relaxed);
            if (localKept) impl->dgKeptPrims.fetch_add(localKept, std::memory_order_relaxed);
        }

        if (stripVerts.empty())
            return true;

        if (impl->producerClutDirty && state.prim.tme && isIndexedPsm(ctx.tex0.psm))
        {
            const GSTex0Reg &pt = impl->producerPendingClutTex0;
            const GSTexClutReg &pc = impl->producerPendingTexclut;
            const uint8_t fourBit = isFourBitIndexedPsm(pt.psm) ? 1u : 0u;
            const uint32_t texclutPacked = static_cast<uint32_t>(pc.cbw) |
                                           (static_cast<uint32_t>(pc.cou) << 6u) |
                                           (static_cast<uint32_t>(pc.cov) << 12u);
            const bool changed =
                impl->producerLastEmittedCbp != pt.cbp ||
                impl->producerLastEmittedCpsm != pt.cpsm ||
                impl->producerLastEmittedCsm != pt.csm ||
                impl->producerLastEmittedCsa != pt.csa ||
                impl->producerLastEmittedFourBit != fourBit ||
                impl->producerLastEmittedTexclut != texclutPacked ||
                impl->producerLastEmittedClutEpoch != impl->producerClutVramEpoch;
            if (changed)
            {
                impl->FlushOpenDraw();
                GlCmd cmd{};
                cmd.type = GlCmdType::LoadClut;
                cmd.payload.clut.tex0 = pt;
                cmd.payload.clut.texclut = pc;
                impl->PublishCmd(cmd);
                if (!impl->glInitialized.load(std::memory_order_acquire))
                    impl->DrainOnProducerIfNoGl();
                impl->producerLastEmittedCbp = pt.cbp;
                impl->producerLastEmittedCpsm = pt.cpsm;
                impl->producerLastEmittedCsm = pt.csm;
                impl->producerLastEmittedCsa = pt.csa;
                impl->producerLastEmittedFourBit = fourBit;
                impl->producerLastEmittedTexclut = texclutPacked;
                impl->producerLastEmittedClutEpoch = impl->producerClutVramEpoch;
            }
            impl->producerClutDirty = false;
        }

        GlDrawKey key = makeDrawKey(state);
        const bool allowCoalesce = (key.abe == 0u) || GSGlBackend::Impl::isHardwareBlendSupported(key.abe, key.alpha, key.pabe);
        const GlVertex *srcVerts = stripVerts.data();
        uint32_t remaining = static_cast<uint32_t>(stripVerts.size());
        uint32_t srcOffset = 0u;
        while (remaining > 0u)
        {
            if (impl->openDrawValid &&
                !(allowCoalesce && impl->openDrawMode == OpenDrawMode::VtxRing && impl->openDrawState == key && impl->openDrawVtxCount < kMaxCoalescedVerts))
            {
                impl->FlushOpenDraw();
            }

            const uint32_t availInOpen = impl->openDrawValid
                                             ? (kMaxCoalescedVerts - impl->openDrawVtxCount)
                                             : kMaxCoalescedVerts;
            const uint32_t chunk = std::min(remaining, availInOpen);
            const uint64_t vtxStart = impl->AllocContiguousVertices(chunk);
            std::memcpy(impl->vtxRing.data() + (vtxStart & kVtxRingMask),
                        srcVerts + srcOffset,
                        static_cast<size_t>(chunk) * sizeof(GlVertex));

            if (impl->openDrawValid && impl->openDrawMode == OpenDrawMode::VtxRing &&
                vtxStart == impl->openDrawVtxStart + impl->openDrawVtxCount)
            {
                impl->openDrawVtxCount += chunk;
            }
            else
            {
                if (impl->openDrawValid)
                    impl->FlushOpenDraw();
                impl->openDrawValid = true;
                impl->openDrawMode = OpenDrawMode::VtxRing;
                impl->openDrawState = key;
                impl->openDrawVtxStart = vtxStart;
                impl->openDrawVtxCount = chunk;
            }
            if (!allowCoalesce)
                impl->FlushOpenDraw();

            srcOffset += chunk;
            remaining -= chunk;
        }

        if (perfOn && !impl->inRenderThreadRawGifDrain)
        {
            const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - perfT0).count();
            msae_perf::recordGsDraw(ms, static_cast<uint32_t>(primType), 0u);
        }
        return true;
    }

    namespace
    {
        inline bool isAsyncGifEnabledInGl()
        {
            static const bool enabled = []()
            {
                const char *env = std::getenv("MSAE_ASYNC_GIF");
                return !env || std::atoi(env) != 0;
            }();
            return enabled;
        }
    } // namespace

    uint32_t buildPs2TriStripIndices(uint32_t baseVtx,
                                     const uint8_t *adcBytes,
                                     size_t adcStride,
                                     uint32_t vertexCount,
                                     bool prependRestart,
                                     uint32_t *outIndices,
                                     uint32_t maxIndices)
    {
        if (!adcBytes || !outIndices || vertexCount < 3u || maxIndices < 3u)
            return 0u;

        uint32_t outPos = 0u;
        uint32_t stripLen = 0u;
        uint32_t stripStartOut = 0u;
        if (prependRestart)
        {
            if (outPos >= maxIndices)
                return 0u;
            outIndices[outPos++] = kPrimRestartIdx;
            stripStartOut = outPos;
        }

        for (uint32_t i = 0u; i < vertexCount; ++i)
        {
            const uint8_t adc = adcBytes[static_cast<size_t>(i) * adcStride];
            if (i < 2u)
            {
                if (outPos >= maxIndices)
                    break;
                outIndices[outPos++] = baseVtx + i;
                ++stripLen;
            }
            else if (adc != 0u)
            {
                if (stripLen >= 3u)
                {
                    if (outPos + 3u > maxIndices)
                        break;
                    outIndices[outPos++] = kPrimRestartIdx;
                    stripStartOut = outPos;
                    outIndices[outPos++] = baseVtx + (i - 1u);
                    outIndices[outPos++] = baseVtx + i;
                    stripLen = 2u;
                }
                else if (stripLen == 2u)
                {
                    outIndices[outPos - 2u] = baseVtx + (i - 1u);
                    outIndices[outPos - 1u] = baseVtx + i;
                }
            }
            else
            {
                if (outPos >= maxIndices)
                    break;
                outIndices[outPos++] = baseVtx + i;
                ++stripLen;
            }
        }

        if (stripLen < 3u)
        {
            outPos = stripStartOut;
            if (outPos > 0u && outIndices[outPos - 1u] == kPrimRestartIdx)
                --outPos;
        }
        return outPos;
    }

    void glRegisterDirectTriStripFrontend(GSRasterBackend *backend,
                                          const GS *gs,
                                          DirectTriStripFrontendFn fn)
    {
        if (!backend || !backend->SupportsDirectHostPresent())
            return;
        auto *impl = static_cast<GSGlBackend *>(backend)->implPtr();
        if (!impl)
            return;
        impl->directTriStripFrontend = std::move(fn);
        GSGlBackend::Impl::registerGlImplForGs(gs, impl);
    }

    void glRegisterGpuVu1ChunkFrontend(GSRasterBackend *backend,
                                       const GS *gs,
                                       GpuVu1ChunkFrontendFn fn)
    {
        if (!backend || !backend->SupportsDirectHostPresent())
            return;
        auto *impl = static_cast<GSGlBackend *>(backend)->implPtr();
        if (!impl)
            return;
        impl->gpuVu1ChunkFrontend = std::move(fn);
        GSGlBackend::Impl::registerGlImplForGs(gs, impl);
    }

    bool glTrySubmitDirectTriStripFromVu1(GS *gs,
                                          const DirectTriStripHeader &hdr,
                                          const DirectStripVertex *verts)
    {
        if (!gs || !verts || hdr.vertexCount == 0u)
            return false;
        auto *impl = GSGlBackend::Impl::lookupGlImplForGs(gs);
        if (!impl || !impl->directTriStripFrontend ||
            impl->shuttingDown.load(std::memory_order_relaxed))
        {
            return false;
        }
        if (!gs->isDebugHistoryPaused())
        {
            impl->directVboFallbacks.fetch_add(1ull, std::memory_order_relaxed);
            return false;
        }

        const bool useAsyncRing = isAsyncGifEnabledInGl() && impl->isAsyncRawGifRingReady();
        if (useAsyncRing && impl->TryEnqueueRawGifDirectTriStrip(hdr, verts))
        {
            impl->directVboSubmissions.fetch_add(1ull, std::memory_order_relaxed);
            impl->directVboAsyncEnqueues.fetch_add(1ull, std::memory_order_relaxed);
            impl->directVboVertices.fetch_add(hdr.vertexCount, std::memory_order_relaxed);
            return true;
        }

        if (impl->directTriStripFrontend(hdr, verts, /*fromAsyncDrain=*/false))
        {
            impl->directVboSubmissions.fetch_add(1ull, std::memory_order_relaxed);
            impl->directVboSyncSubmits.fetch_add(1ull, std::memory_order_relaxed);
            impl->directVboVertices.fetch_add(hdr.vertexCount, std::memory_order_relaxed);
            return true;
        }

        impl->directVboFallbacks.fetch_add(1ull, std::memory_order_relaxed);
        return false;
    }

    bool glTrySubmitGpuVu1ChunkFromVu1(GS *gs,
                                       const GpuVu1ChunkHeader &hdr,
                                       const GpuVu1RawVertex *verts)
    {
        if (!gs || !verts || hdr.vertexCount == 0u)
            return false;
        auto *impl = GSGlBackend::Impl::lookupGlImplForGs(gs);
        if (!impl || !impl->gpuVu1ChunkFrontend ||
            impl->shuttingDown.load(std::memory_order_relaxed))
        {
            return false;
        }
        if (!gs->isDebugHistoryPaused())
        {
            impl->directVboFallbacks.fetch_add(1ull, std::memory_order_relaxed);
            return false;
        }

        const bool useAsyncRing = isAsyncGifEnabledInGl() && impl->isAsyncRawGifRingReady();
        if (useAsyncRing && impl->TryEnqueueRawGifGpuVu1Chunk(hdr, verts))
        {
            impl->gpuVu1Submissions.fetch_add(1ull, std::memory_order_relaxed);
            impl->gpuVu1Vertices.fetch_add(hdr.vertexCount, std::memory_order_relaxed);
            impl->directVboAsyncEnqueues.fetch_add(1ull, std::memory_order_relaxed);
            return true;
        }

        if (impl->gpuVu1ChunkFrontend(hdr, verts, /*fromAsyncDrain=*/false))
        {
            impl->gpuVu1Submissions.fetch_add(1ull, std::memory_order_relaxed);
            impl->gpuVu1Vertices.fetch_add(hdr.vertexCount, std::memory_order_relaxed);
            impl->directVboSyncSubmits.fetch_add(1ull, std::memory_order_relaxed);
            return true;
        }

        impl->directVboFallbacks.fetch_add(1ull, std::memory_order_relaxed);
        return false;
    }

    bool glSubmitDirectTriStrip(GSRasterBackend *backend,
                                const GSDrawState &state,
                                const DirectStripVertex *verts,
                                uint32_t vertexCount,
                                bool isXyzf2,
                                GSVertex *vtxQueue,
                                int &vtxCount,
                                int &vtxIndex,
                                float &curS,
                                float &curT,
                                float &curQ,
                                uint8_t &curR,
                                uint8_t &curG,
                                uint8_t &curB,
                                uint8_t &curA,
                                uint16_t curU,
                                uint16_t curV,
                                uint8_t curFog)
    {
        PS2_TRACY_ZONE_N("gs_SubmitDirectTriStrip");
        if (!backend || !backend->SupportsDirectHostPresent() || !verts || !vtxQueue)
            return false;

        auto *impl = static_cast<GSGlBackend *>(backend)->implPtr();
        if (!impl)
            return false;

        const bool perfOn = msae_perf::enabled();
        const auto perfT0 = perfOn ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{};
        static const bool diagOn = msae_perf::enabled();

        const GSContext &ctx = state.context;
        const uint8_t primType = state.prim.type;
        const bool ztstZero = (((ctx.test >> 17u) & 3u) == 0u);
        const bool zWriteActive = !ztstZero && !ctx.zbuf.zmask;
        const bool fbmskCull = (ctx.frame.fbmsk == 0xFFFFFFFFu && !zWriteActive);
        const bool cullAll = ztstZero || fbmskCull;

        const float ofx = static_cast<float>(ctx.xyoffset.ofx >> 4);
        const float ofy = static_cast<float>(ctx.xyoffset.ofy >> 4);
        const float scX0 = static_cast<float>(ctx.scissor.x0);
        const float scX1 = static_cast<float>(ctx.scissor.x1);
        const float scY0 = static_cast<float>(ctx.scissor.y0);
        const float scY1 = static_cast<float>(ctx.scissor.y1);
        const uint8_t zpsm = ctx.zbuf.psm;
        const bool fst = state.prim.fst;
        const bool iip = state.prim.iip;

        auto flushPendingClut = [&]()
        {
            if (!(impl->producerClutDirty && state.prim.tme && isIndexedPsm(ctx.tex0.psm)))
                return;
            const GSTex0Reg &pt = impl->producerPendingClutTex0;
            const GSTexClutReg &pc = impl->producerPendingTexclut;
            const uint8_t fourBit = isFourBitIndexedPsm(pt.psm) ? 1u : 0u;
            const uint32_t texclutPacked = static_cast<uint32_t>(pc.cbw) |
                                           (static_cast<uint32_t>(pc.cou) << 6u) |
                                           (static_cast<uint32_t>(pc.cov) << 12u);
            const bool changed =
                impl->producerLastEmittedCbp != pt.cbp ||
                impl->producerLastEmittedCpsm != pt.cpsm ||
                impl->producerLastEmittedCsm != pt.csm ||
                impl->producerLastEmittedCsa != pt.csa ||
                impl->producerLastEmittedFourBit != fourBit ||
                impl->producerLastEmittedTexclut != texclutPacked ||
                impl->producerLastEmittedClutEpoch != impl->producerClutVramEpoch;
            if (changed)
            {
                impl->FlushOpenDraw();
                GlCmd cmd{};
                cmd.type = GlCmdType::LoadClut;
                cmd.payload.clut.tex0 = pt;
                cmd.payload.clut.texclut = pc;
                impl->PublishCmd(cmd);
                if (!impl->glInitialized.load(std::memory_order_acquire))
                    impl->DrainOnProducerIfNoGl();
                impl->producerLastEmittedCbp = pt.cbp;
                impl->producerLastEmittedCpsm = pt.cpsm;
                impl->producerLastEmittedCsm = pt.csm;
                impl->producerLastEmittedCsa = pt.csa;
                impl->producerLastEmittedFourBit = fourBit;
                impl->producerLastEmittedTexclut = texclutPacked;
                impl->producerLastEmittedClutEpoch = impl->producerClutVramEpoch;
            }
            impl->producerClutDirty = false;
        };

        auto recordDiagCounters = [&](uint64_t batches, uint64_t ztst, uint64_t fbmsk,
                                      uint64_t scissor, uint64_t degen, uint64_t kept)
        {
            if (kept > 0ull)
                impl->directVboTriangles.fetch_add(kept, std::memory_order_relaxed);
            if (diagOn && batches > 0ull)
            {
                impl->dgSubmitBatches.fetch_add(batches, std::memory_order_relaxed);
                if (ztst) impl->dgCullZtst.fetch_add(ztst, std::memory_order_relaxed);
                if (fbmsk) impl->dgCullFbmsk.fetch_add(fbmsk, std::memory_order_relaxed);
                if (scissor) impl->dgCullScissor.fetch_add(scissor, std::memory_order_relaxed);
                if (degen) impl->dgCullDegen.fetch_add(degen, std::memory_order_relaxed);
                if (kept) impl->dgKeptPrims.fetch_add(kept, std::memory_order_relaxed);
            }
        };

        constexpr uint64_t kMaxDirectFastBytes = kGpuVboBytes / 8u;
        const bool canDirectGpuVbo =
            !cullAll &&
            impl->inRenderThreadRawGifDrain &&
            impl->glInitialized.load(std::memory_order_acquire) &&
            impl->vboPersistentPtr != nullptr &&
            primType == GS_PRIM_TRISTRIP &&
            vtxCount == 0 &&
            vertexCount >= 3u &&
            static_cast<uint64_t>(vertexCount - 2u) * 3ull * sizeof(GlVertex) <= kMaxDirectFastBytes;

        if (canDirectGpuVbo)
        {
            flushPendingClut();
            const GlDrawKey key = makeDrawKey(state);
            const bool allowCoalesce = (key.abe == 0u) || GSGlBackend::Impl::isHardwareBlendSupported(key.abe, key.alpha, key.pabe);
            const bool useNativeStrip =
                iip && !fst && impl->directStripEnabled &&
                (impl->eboPersistentPtr != nullptr) && (glPrimitiveRestartIndex != nullptr);

            auto fillQueueFromDirect = [&](uint32_t slot, const DirectStripVertex &dv) noexcept
            {
                GSVertex &qV = vtxQueue[slot];
                qV.x = dv.x;
                qV.y = dv.y;
                qV.z = static_cast<float>(dv.z);
                qV.r = dv.r;
                qV.g = dv.g;
                qV.b = dv.b;
                qV.a = dv.a;
                qV.q = (dv.q == 0.0f) ? 1.0f : dv.q;
                qV.s = dv.s;
                qV.t = dv.t;
                qV.u = curU;
                qV.v = curV;
                qV.fog = isXyzf2 ? dv.fog : curFog;
            };
            fillQueueFromDirect(0u, verts[vertexCount - 2u]);
            fillQueueFromDirect(1u, verts[vertexCount - 1u]);
            vtxCount = 2;
            vtxIndex += static_cast<int>(vertexCount);
            const DirectStripVertex &lastDv = verts[vertexCount - 1u];
            curS = lastDv.s;
            curT = lastDv.t;
            curQ = (lastDv.q == 0.0f) ? 1.0f : lastDv.q;
            curR = lastDv.r;
            curG = lastDv.g;
            curB = lastDv.b;
            curA = lastDv.a;

            if (impl->pendingVtxRingDraws.load(std::memory_order_acquire) > 0ull)
            {
                if (impl->openDrawValid)
                    impl->FlushOpenDraw();
                impl->DrainCommands(true);
            }

            if (useNativeStrip)
            {
                const uint32_t maxIndices = 2u * vertexCount + 2u;
                const size_t vtxBytes = static_cast<size_t>(vertexCount) * sizeof(GlVertex);
                const size_t idxBytes = static_cast<size_t>(maxIndices) * sizeof(uint32_t);
                if (impl->openDrawValid &&
                    (impl->openDrawMode != OpenDrawMode::GpuStrip ||
                     !(allowCoalesce && impl->openDrawState == key && impl->openDrawIndexCount + maxIndices <= kMaxCoalescedVerts)))
                {
                    impl->FlushOpenDraw();
                }

                impl->EnsurePersistentVboSpace(vtxBytes, /*drainBeforeWrap=*/true);
                impl->EnsurePersistentEboSpace(idxBytes, /*drainBeforeWrap=*/true);
                const bool prependRestart = (impl->openDrawValid && impl->openDrawMode == OpenDrawMode::GpuStrip);
                const uint32_t firstVtx = static_cast<uint32_t>(impl->vboCursor / sizeof(GlVertex));
                const uint64_t firstIdx = impl->eboCursor / sizeof(uint32_t);
                GlVertex *dst = reinterpret_cast<GlVertex *>(impl->vboPersistentPtr + impl->vboCursor);
                uint32_t *idxDst = reinterpret_cast<uint32_t *>(impl->eboPersistentPtr + impl->eboCursor);

                uint32_t emittedIdx = buildPs2TriStripIndices(
                    firstVtx, &verts[0].adc, sizeof(DirectStripVertex),
                    vertexCount, prependRestart, idxDst, maxIndices);
                if (emittedIdx == 0u)
                {
                    recordDiagCounters(static_cast<uint64_t>(vertexCount - 2u), 0ull, 0ull, 0ull, 0ull, 0ull);
                    return true;
                }

                uint64_t keptTris = 0ull;
                for (uint32_t i = 0u; i < vertexCount; ++i)
                {
                    const DirectStripVertex &src = verts[i];
                    if (i >= 2u && src.adc == 0u)
                        ++keptTris;
                    GlVertex &gv = dst[i];
                    gv.x = src.x - ofx;
                    gv.y = src.y - ofy;
                    gv.z = normalizeZ(static_cast<float>(src.z), zpsm);
                    gv.s = src.s;
                    gv.t = src.t;
                    gv.q = (src.q == 0.0f) ? 1.0f : src.q;
                    gv.r = src.r;
                    gv.g = src.g;
                    gv.b = src.b;
                    gv.a = src.a;
                    gv.fog = isXyzf2 ? src.fog : curFog;
                    gv.pad0 = 0u;
                    gv.pad1 = 0u;
                    gv.pad2 = 0u;
                }
                recordDiagCounters(keptTris, 0ull, 0ull, 0ull, 0ull, keptTris);

                impl->vboCursor += vtxBytes;
                impl->eboCursor += static_cast<size_t>(emittedIdx) * sizeof(uint32_t);
                if (prependRestart)
                {
                    impl->openDrawIndexCount += emittedIdx;
                }
                else
                {
                    if (impl->openDrawValid)
                        impl->FlushOpenDraw();
                    impl->openDrawValid = true;
                    impl->openDrawMode = OpenDrawMode::GpuStrip;
                    impl->openDrawState = key;
                    impl->openDrawFirstIndex = firstIdx;
                    impl->openDrawIndexCount = emittedIdx;
                }
                if (!allowCoalesce)
                    impl->FlushOpenDraw();
                return true;
            }

            const uint32_t maxTriVerts = (vertexCount - 2u) * 3u;
            const size_t maxBytes = static_cast<size_t>(maxTriVerts) * sizeof(GlVertex);
            if (impl->openDrawValid &&
                (impl->openDrawMode != OpenDrawMode::GpuVbo ||
                 !(allowCoalesce && impl->openDrawState == key && impl->openDrawVtxCount + maxTriVerts <= kMaxCoalescedVerts)))
            {
                impl->FlushOpenDraw();
            }

            impl->EnsurePersistentVboSpace(maxBytes, /*drainBeforeWrap=*/true);
            GlVertex *dst = reinterpret_cast<GlVertex *>(impl->vboPersistentPtr + impl->vboCursor);
            const uint64_t firstVtx = impl->vboCursor / sizeof(GlVertex);

            const float fstU = static_cast<float>(curU) * (1.0f / 16.0f);
            const float fstV = static_cast<float>(curV) * (1.0f / 16.0f);
            auto writeDirectGlVert = [&](GlVertex &gv, const DirectStripVertex &src, const DirectStripVertex &colorSrc,
                                         float fx, float fy) noexcept
            {
                gv.x = fx;
                gv.y = fy;
                gv.z = normalizeZ(static_cast<float>(src.z), zpsm);
                if (fst)
                {
                    gv.s = fstU;
                    gv.t = fstV;
                    gv.q = 1.0f;
                }
                else
                {
                    gv.s = src.s;
                    gv.t = src.t;
                    gv.q = (src.q == 0.0f) ? 1.0f : src.q;
                }
                gv.r = colorSrc.r;
                gv.g = colorSrc.g;
                gv.b = colorSrc.b;
                gv.a = colorSrc.a;
                gv.fog = isXyzf2 ? src.fog : curFog;
                gv.pad0 = 0u;
                gv.pad1 = 0u;
                gv.pad2 = 0u;
            };

            uint32_t emitted = 0u;
            uint64_t localBatches = 0ull;
            uint64_t localScissor = 0ull;
            uint64_t localDegen = 0ull;
            uint64_t localKept = 0ull;

            for (uint32_t i = 2u; i < vertexCount; ++i)
            {
                const DirectStripVertex &dv2 = verts[i];
                if (dv2.adc != 0u)
                    continue;
                ++localBatches;
                const DirectStripVertex &dv0 = verts[i - 2u];
                const DirectStripVertex &dv1 = verts[i - 1u];
                const float fx0 = dv0.x - ofx;
                const float fy0 = dv0.y - ofy;
                const float fx1 = dv1.x - ofx;
                const float fy1 = dv1.y - ofy;
                const float fx2 = dv2.x - ofx;
                const float fy2 = dv2.y - ofy;
                const float minX = std::min({fx0, fx1, fx2});
                const float maxX = std::max({fx0, fx1, fx2});
                const float minY = std::min({fy0, fy1, fy2});
                const float maxY = std::max({fy0, fy1, fy2});
                if (maxX < scX0 || minX > scX1 || maxY < scY0 || minY > scY1)
                {
                    ++localScissor;
                    continue;
                }
                const float denom = (fy1 - fy2) * (fx0 - fx2) + (fx2 - fx1) * (fy0 - fy2);
                if (std::fabs(denom) < 0.001f)
                {
                    ++localDegen;
                    continue;
                }
                ++localKept;
                const DirectStripVertex &cSrc = iip ? dv0 : dv2;
                writeDirectGlVert(dst[emitted + 0u], dv0, iip ? dv0 : cSrc, fx0, fy0);
                writeDirectGlVert(dst[emitted + 1u], dv1, iip ? dv1 : cSrc, fx1, fy1);
                writeDirectGlVert(dst[emitted + 2u], dv2, dv2, fx2, fy2);
                emitted += 3u;
            }

            recordDiagCounters(localBatches, 0ull, 0ull, localScissor, localDegen, localKept);
            if (emitted == 0u)
                return true;

            impl->vboCursor += static_cast<size_t>(emitted) * sizeof(GlVertex);

            if (impl->openDrawValid && impl->openDrawMode == OpenDrawMode::GpuVbo &&
                impl->openDrawState == key && allowCoalesce &&
                impl->openDrawVtxStart + impl->openDrawVtxCount == firstVtx &&
                impl->openDrawVtxCount + emitted <= kMaxCoalescedVerts)
            {
                impl->openDrawVtxCount += emitted;
            }
            else
            {
                if (impl->openDrawValid)
                    impl->FlushOpenDraw();
                impl->openDrawValid = true;
                impl->openDrawMode = OpenDrawMode::GpuVbo;
                impl->openDrawState = key;
                impl->openDrawVtxStart = firstVtx;
                impl->openDrawVtxCount = emitted;
            }
            if (!allowCoalesce)
                impl->FlushOpenDraw();
            return true;
        }

        thread_local std::vector<GlVertex> stripVerts;
        stripVerts.clear();
        if (!cullAll && vertexCount > 0u)
            stripVerts.reserve(static_cast<size_t>(vertexCount) * 3u);

        uint64_t localBatches = 0ull;
        uint64_t localZtst = 0ull;
        uint64_t localFbmsk = 0ull;
        uint64_t localScissor = 0ull;
        uint64_t localDegen = 0ull;
        uint64_t localKept = 0ull;

        auto toGlVert = [&](const GSVertex &src, const GSVertex &colorSrc, float fx, float fy) noexcept -> GlVertex
        {
            GlVertex gv{};
            gv.x = fx;
            gv.y = fy;
            gv.z = normalizeZ(src.z, zpsm);
            if (fst)
            {
                gv.s = static_cast<float>(src.u) * (1.0f / 16.0f);
                gv.t = static_cast<float>(src.v) * (1.0f / 16.0f);
                gv.q = 1.0f;
            }
            else
            {
                gv.s = src.s;
                gv.t = src.t;
                gv.q = src.q;
            }
            gv.r = colorSrc.r;
            gv.g = colorSrc.g;
            gv.b = colorSrc.b;
            gv.a = colorSrc.a;
            gv.fog = src.fog;
            return gv;
        };

        for (uint32_t i = 0u; i < vertexCount; ++i)
        {
            const DirectStripVertex &dv = verts[i];
            curS = dv.s;
            curT = dv.t;
            curQ = (dv.q == 0.0f) ? 1.0f : dv.q;
            curR = dv.r;
            curG = dv.g;
            curB = dv.b;
            curA = dv.a;

            const uint8_t vfog = isXyzf2 ? dv.fog : curFog;
            const bool drawing = (dv.adc == 0u);

            GSVertex &vtx = vtxQueue[vtxCount];
            vtx.x = dv.x;
            vtx.y = dv.y;
            vtx.z = static_cast<float>(dv.z);
            vtx.r = curR;
            vtx.g = curG;
            vtx.b = curB;
            vtx.a = curA;
            vtx.q = curQ;
            vtx.s = curS;
            vtx.t = curT;
            vtx.u = curU;
            vtx.v = curV;
            vtx.fog = vfog;

            ++vtxCount;
            ++vtxIndex;
            if (vtxCount >= 3)
            {
                if (drawing)
                {
                    ++localBatches;
                    if (ztstZero)
                    {
                        ++localZtst;
                    }
                    else if (fbmskCull)
                    {
                        ++localFbmsk;
                    }
                    else
                    {
                        const float fx0 = vtxQueue[0].x - ofx;
                        const float fy0 = vtxQueue[0].y - ofy;
                        const float fx1 = vtxQueue[1].x - ofx;
                        const float fy1 = vtxQueue[1].y - ofy;
                        const float fx2 = vtxQueue[2].x - ofx;
                        const float fy2 = vtxQueue[2].y - ofy;
                        const float minX = std::min({fx0, fx1, fx2});
                        const float maxX = std::max({fx0, fx1, fx2});
                        const float minY = std::min({fy0, fy1, fy2});
                        const float maxY = std::max({fy0, fy1, fy2});
                        if (maxX < scX0 || minX > scX1 || maxY < scY0 || minY > scY1)
                        {
                            ++localScissor;
                        }
                        else
                        {
                            const float denom = (fy1 - fy2) * (fx0 - fx2) + (fx2 - fx1) * (fy0 - fy2);
                            if (std::fabs(denom) < 0.001f)
                            {
                                ++localDegen;
                            }
                            else
                            {
                                ++localKept;
                                const GSVertex &cSrc = iip ? vtxQueue[0] : vtxQueue[2];
                                stripVerts.push_back(toGlVert(vtxQueue[0], iip ? vtxQueue[0] : cSrc, fx0, fy0));
                                stripVerts.push_back(toGlVert(vtxQueue[1], iip ? vtxQueue[1] : cSrc, fx1, fy1));
                                stripVerts.push_back(toGlVert(vtxQueue[2], vtxQueue[2], fx2, fy2));
                            }
                        }
                    }
                }

                if (primType == GS_PRIM_TRIANGLE)
                {
                    vtxCount = 0;
                }
                else if (primType == GS_PRIM_TRISTRIP)
                {
                    vtxQueue[0] = vtxQueue[1];
                    vtxQueue[1] = vtxQueue[2];
                    vtxCount = 2;
                }
                else
                {
                    vtxQueue[1] = vtxQueue[2];
                    vtxCount = 2;
                }
            }
        }

        if (localKept > 0ull)
            impl->directVboTriangles.fetch_add(localKept, std::memory_order_relaxed);

        if (diagOn && localBatches > 0ull)
        {
            impl->dgSubmitBatches.fetch_add(localBatches, std::memory_order_relaxed);
            if (localZtst) impl->dgCullZtst.fetch_add(localZtst, std::memory_order_relaxed);
            if (localFbmsk) impl->dgCullFbmsk.fetch_add(localFbmsk, std::memory_order_relaxed);
            if (localScissor) impl->dgCullScissor.fetch_add(localScissor, std::memory_order_relaxed);
            if (localDegen) impl->dgCullDegen.fetch_add(localDegen, std::memory_order_relaxed);
            if (localKept) impl->dgKeptPrims.fetch_add(localKept, std::memory_order_relaxed);
        }

        if (stripVerts.empty())
            return true;

        if (impl->producerClutDirty && state.prim.tme && isIndexedPsm(ctx.tex0.psm))
        {
            const GSTex0Reg &pt = impl->producerPendingClutTex0;
            const GSTexClutReg &pc = impl->producerPendingTexclut;
            const uint8_t fourBit = isFourBitIndexedPsm(pt.psm) ? 1u : 0u;
            const uint32_t texclutPacked = static_cast<uint32_t>(pc.cbw) |
                                           (static_cast<uint32_t>(pc.cou) << 6u) |
                                           (static_cast<uint32_t>(pc.cov) << 12u);
            const bool changed =
                impl->producerLastEmittedCbp != pt.cbp ||
                impl->producerLastEmittedCpsm != pt.cpsm ||
                impl->producerLastEmittedCsm != pt.csm ||
                impl->producerLastEmittedCsa != pt.csa ||
                impl->producerLastEmittedFourBit != fourBit ||
                impl->producerLastEmittedTexclut != texclutPacked ||
                impl->producerLastEmittedClutEpoch != impl->producerClutVramEpoch;
            if (changed)
            {
                impl->FlushOpenDraw();
                GlCmd cmd{};
                cmd.type = GlCmdType::LoadClut;
                cmd.payload.clut.tex0 = pt;
                cmd.payload.clut.texclut = pc;
                impl->PublishCmd(cmd);
                if (!impl->glInitialized.load(std::memory_order_acquire))
                    impl->DrainOnProducerIfNoGl();
                impl->producerLastEmittedCbp = pt.cbp;
                impl->producerLastEmittedCpsm = pt.cpsm;
                impl->producerLastEmittedCsm = pt.csm;
                impl->producerLastEmittedCsa = pt.csa;
                impl->producerLastEmittedFourBit = fourBit;
                impl->producerLastEmittedTexclut = texclutPacked;
                impl->producerLastEmittedClutEpoch = impl->producerClutVramEpoch;
            }
            impl->producerClutDirty = false;
        }

        GlDrawKey key = makeDrawKey(state);
        const bool allowCoalesce = (key.abe == 0u) || GSGlBackend::Impl::isHardwareBlendSupported(key.abe, key.alpha, key.pabe);
        const GlVertex *srcVerts = stripVerts.data();
        uint32_t remaining = static_cast<uint32_t>(stripVerts.size());
        uint32_t srcOffset = 0u;
        while (remaining > 0u)
        {
            if (impl->openDrawValid &&
                !(allowCoalesce && impl->openDrawMode == OpenDrawMode::VtxRing && impl->openDrawState == key && impl->openDrawVtxCount < kMaxCoalescedVerts))
            {
                impl->FlushOpenDraw();
            }

            const uint32_t availInOpen = impl->openDrawValid
                                             ? (kMaxCoalescedVerts - impl->openDrawVtxCount)
                                             : kMaxCoalescedVerts;
            const uint32_t chunk = std::min(remaining, availInOpen);
            const uint64_t vtxStart = impl->AllocContiguousVertices(chunk);
            std::memcpy(impl->vtxRing.data() + (vtxStart & kVtxRingMask),
                        srcVerts + srcOffset,
                        static_cast<size_t>(chunk) * sizeof(GlVertex));

            if (impl->openDrawValid && impl->openDrawMode == OpenDrawMode::VtxRing &&
                vtxStart == impl->openDrawVtxStart + impl->openDrawVtxCount)
            {
                impl->openDrawVtxCount += chunk;
            }
            else
            {
                if (impl->openDrawValid)
                    impl->FlushOpenDraw();
                impl->openDrawValid = true;
                impl->openDrawMode = OpenDrawMode::VtxRing;
                impl->openDrawState = key;
                impl->openDrawVtxStart = vtxStart;
                impl->openDrawVtxCount = chunk;
            }
            if (!allowCoalesce)
                impl->FlushOpenDraw();

            srcOffset += chunk;
            remaining -= chunk;
        }

        if (perfOn && !impl->inRenderThreadRawGifDrain)
        {
            const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - perfT0).count();
            msae_perf::recordGsDraw(ms, static_cast<uint32_t>(primType), 0u);
        }
        return true;
    }

    bool glSubmitGpuVu1Chunk(GSRasterBackend *backend,
                             const GSDrawState &state,
                             const GpuVu1ChunkHeader &hdr,
                             const GpuVu1RawVertex *verts,
                             GSVertex *vtxQueue,
                             int &vtxCount,
                             int &vtxIndex,
                             float &curS,
                             float &curT,
                             float &curQ,
                             uint8_t &curR,
                             uint8_t &curG,
                             uint8_t &curB,
                             uint8_t &curA,
                             uint16_t curU,
                             uint16_t curV,
                             uint8_t curFog)
    {
        PS2_TRACY_ZONE_N("gs_SubmitGpuVu1Chunk");
        if (!backend || !backend->SupportsDirectHostPresent() || !verts || !vtxQueue)
            return false;

        auto *impl = static_cast<GSGlBackend *>(backend)->implPtr();
        if (!impl || hdr.vertexCount == 0u)
            return false;

        const GSContext &ctx = state.context;
        const uint8_t primType = state.prim.type;
        const uint32_t vertexCount = hdr.vertexCount;
        const bool isXyzf2 = (hdr.isXyzf2 != 0u);
        const bool ztstZero = (((ctx.test >> 17u) & 3u) == 0u);
        const bool zWriteActive = !ztstZero && !ctx.zbuf.zmask;
        const bool fbmskCull = (ctx.frame.fbmsk == 0xFFFFFFFFu && !zWriteActive);
        const bool cullAll = ztstZero || fbmskCull;

        const bool canGpuVu1 =
            !cullAll &&
            impl->inRenderThreadRawGifDrain &&
            impl->glInitialized.load(std::memory_order_acquire) &&
            impl->vu1VboPersistentPtr != nullptr &&
            impl->eboPersistentPtr != nullptr &&
            impl->vu1BatchUboPersistentPtr != nullptr &&
            impl->gsVu1Program != 0u &&
            glBindBufferRange != nullptr &&
            glPrimitiveRestartIndex != nullptr &&
            primType == GS_PRIM_TRISTRIP &&
            state.prim.iip &&
            !state.prim.fst &&
            vtxCount == 0 &&
            vertexCount >= 3u &&
            static_cast<uint64_t>(vertexCount) * sizeof(GpuVu1Vertex) <= (kGpuVu1VboBytes / 8u);

        auto transformOneVertex = [&](const GpuVu1RawVertex &rv) noexcept -> DirectStripVertex
        {
            auto bitsToF32Local = [](uint32_t u) noexcept -> float
            {
                float f;
                std::memcpy(&f, &u, sizeof(f));
                return f;
            };
            auto f32ToBitsLocal = [](float f) noexcept -> uint32_t
            {
                uint32_t u;
                std::memcpy(&u, &f, sizeof(u));
                return u;
            };
            auto clampFinite = [&](float x) noexcept -> float
            {
                return std::min(std::max(x, bitsToF32Local(0xFF7FFFFFu)), bitsToF32Local(0x7F7FFFFFu));
            };
            const float px = clampFinite(rv.px);
            const float py = clampFinite(rv.py);
            const float pz = clampFinite(rv.pz);
            const float cx = hdr.mvp[0] * px + hdr.mvp[4] * py + hdr.mvp[8] * pz + hdr.mvp[12];
            const float cy = hdr.mvp[1] * px + hdr.mvp[5] * py + hdr.mvp[9] * pz + hdr.mvp[13];
            const float cz = hdr.mvp[2] * px + hdr.mvp[6] * py + hdr.mvp[10] * pz + hdr.mvp[14];
            const float cw = hdr.mvp[3] * px + hdr.mvp[7] * py + hdr.mvp[11] * pz + hdr.mvp[15];
            float qVal;
            if (cw == 0.0f)
            {
                const uint32_t sign = (0x3F800000u ^ f32ToBitsLocal(cw)) & 0x80000000u;
                qVal = bitsToF32Local(sign | 0x7F7FFFFFu);
            }
            else
            {
                qVal = 1.0f / cw;
            }
            const int32_t ix = static_cast<int32_t>(cx * qVal * 16.0f);
            const int32_t iy = static_cast<int32_t>(cy * qVal * 16.0f);
            const uint32_t iz = static_cast<uint32_t>(static_cast<int32_t>(cz * qVal * 16.0f));
            const float fogRaw = std::min(std::max((cw - hdr.fogBias) * hdr.fogScale, 0.0f), 0.99609375f);
            const uint32_t fog12 = static_cast<uint32_t>(static_cast<int32_t>(fogRaw * 4096.0f));
            DirectStripVertex dv{};
            dv.x = static_cast<float>(static_cast<uint16_t>(ix & 0xFFFF)) * (1.0f / 16.0f);
            dv.y = static_cast<float>(static_cast<uint16_t>(iy & 0xFFFF)) * (1.0f / 16.0f);
            dv.z = isXyzf2 ? ((iz >> 4u) & 0xFFFFFFu) : iz;
            dv.s = (rv.u + hdr.uvBiasX) * qVal;
            dv.t = (rv.v + hdr.uvBiasY) * qVal;
            dv.q = qVal;
            dv.r = rv.r;
            dv.g = rv.g;
            dv.b = rv.b;
            dv.a = rv.a;
            dv.fog = static_cast<uint8_t>((fog12 >> 4u) & 0xFFu);
            dv.adc = rv.adc;
            dv.pad = 0u;
            return dv;
        };

        if (!canGpuVu1)
        {
            thread_local std::vector<DirectStripVertex> fallbackVerts;
            fallbackVerts.resize(vertexCount);
            for (uint32_t i = 0u; i < vertexCount; ++i)
                fallbackVerts[i] = transformOneVertex(verts[i]);
            return glSubmitDirectTriStrip(backend, state, fallbackVerts.data(), vertexCount, isXyzf2,
                                          vtxQueue, vtxCount, vtxIndex,
                                          curS, curT, curQ, curR, curG, curB, curA, curU, curV, curFog);
        }

        // Flush pending CLUT updates first so openDrawValid state below is final.
        if (impl->producerClutDirty && state.prim.tme && isIndexedPsm(ctx.tex0.psm))
        {
            const GSTex0Reg &pt = impl->producerPendingClutTex0;
            const GSTexClutReg &pc = impl->producerPendingTexclut;
            const uint8_t fourBit = isFourBitIndexedPsm(pt.psm) ? 1u : 0u;
            const uint32_t texclutPacked = static_cast<uint32_t>(pc.cbw) |
                                           (static_cast<uint32_t>(pc.cou) << 6u) |
                                           (static_cast<uint32_t>(pc.cov) << 12u);
            const bool changed =
                impl->producerLastEmittedCbp != pt.cbp ||
                impl->producerLastEmittedCpsm != pt.cpsm ||
                impl->producerLastEmittedCsm != pt.csm ||
                impl->producerLastEmittedCsa != pt.csa ||
                impl->producerLastEmittedFourBit != fourBit ||
                impl->producerLastEmittedTexclut != texclutPacked ||
                impl->producerLastEmittedClutEpoch != impl->producerClutVramEpoch;
            if (changed)
            {
                impl->FlushOpenDraw();
                GlCmd cmd{};
                cmd.type = GlCmdType::LoadClut;
                cmd.payload.clut.tex0 = pt;
                cmd.payload.clut.texclut = pc;
                impl->PublishCmd(cmd);
                impl->producerLastEmittedCbp = pt.cbp;
                impl->producerLastEmittedCpsm = pt.cpsm;
                impl->producerLastEmittedCsm = pt.csm;
                impl->producerLastEmittedCsa = pt.csa;
                impl->producerLastEmittedFourBit = fourBit;
                impl->producerLastEmittedTexclut = texclutPacked;
                impl->producerLastEmittedClutEpoch = impl->producerClutVramEpoch;
            }
            impl->producerClutDirty = false;
        }

        const DirectStripVertex q0Dv = transformOneVertex(verts[vertexCount - 2u]);
        const DirectStripVertex q1Dv = transformOneVertex(verts[vertexCount - 1u]);
        auto fillQueueFromDirect = [&](uint32_t slot, const DirectStripVertex &dv) noexcept
        {
            GSVertex &qV = vtxQueue[slot];
            qV.x = dv.x;
            qV.y = dv.y;
            qV.z = static_cast<float>(dv.z);
            qV.r = dv.r;
            qV.g = dv.g;
            qV.b = dv.b;
            qV.a = dv.a;
            qV.q = (dv.q == 0.0f) ? 1.0f : dv.q;
            qV.s = dv.s;
            qV.t = dv.t;
            qV.u = curU;
            qV.v = curV;
            qV.fog = isXyzf2 ? dv.fog : curFog;
        };
        fillQueueFromDirect(0u, q0Dv);
        fillQueueFromDirect(1u, q1Dv);
        vtxCount = 2;
        vtxIndex += static_cast<int>(vertexCount);
        curS = q1Dv.s;
        curT = q1Dv.t;
        curQ = (q1Dv.q == 0.0f) ? 1.0f : q1Dv.q;
        curR = q1Dv.r;
        curG = q1Dv.g;
        curB = q1Dv.b;
        curA = q1Dv.a;

        if (impl->pendingVtxRingDraws.load(std::memory_order_acquire) > 0ull)
        {
            if (impl->openDrawValid)
                impl->FlushOpenDraw();
            impl->DrainCommands(true);
        }

        GlDrawKey key = makeDrawKey(state);
        const bool isEnvRefl = msae_gs::glHqReflectionsEnabled() &&
                               ((hdr.shadowFlags & 0x08u) != 0u) &&
                               (impl->gsVu1ReflProgram != 0u);
        key.isEnvMapRefl = isEnvRefl ? 1u : 0u;
        const bool allowCoalesce = (key.abe == 0u) || GSGlBackend::Impl::isHardwareBlendSupported(key.abe, key.alpha, key.pabe);
        const uint32_t maxIndices = 2u * vertexCount + 2u;
        const size_t vtxBytes = static_cast<size_t>(vertexCount) * sizeof(GpuVu1Vertex);
        const size_t idxBytes = static_cast<size_t>(maxIndices) * sizeof(uint32_t);

        const bool needNewUboSlice = (impl->activeVu1UboOffset == UINT64_MAX || impl->activeVu1UboUsed >= kGpuVu1MaxBatches);
        if (impl->openDrawValid &&
            (needNewUboSlice ||
             impl->openDrawMode != OpenDrawMode::GpuVu1Strip ||
             impl->openVu1UboOffset != impl->activeVu1UboOffset ||
             !(allowCoalesce && impl->openDrawState == key && impl->openDrawIndexCount + maxIndices <= kMaxCoalescedVerts)))
        {
            impl->FlushOpenDraw();
        }

        impl->EnsurePersistentVu1VboSpace(vtxBytes, /*drainBeforeWrap=*/true);
        impl->EnsurePersistentEboSpace(idxBytes, /*drainBeforeWrap=*/true);
        if (impl->activeVu1UboOffset == UINT64_MAX || impl->activeVu1UboUsed >= kGpuVu1MaxBatches)
        {
            if (impl->openDrawValid)
                impl->FlushOpenDraw();
            impl->EnsurePersistentVu1BatchUboSpace(impl->vu1BatchUboStride, /*drainBeforeWrap=*/true);
            impl->activeVu1UboOffset = static_cast<uint64_t>(impl->vu1BatchUboCursor);
            impl->vu1BatchUboCursor += impl->vu1BatchUboStride;
            impl->activeVu1UboUsed = 0u;
        }

        const bool coalescing = (impl->openDrawValid &&
                                 impl->openDrawMode == OpenDrawMode::GpuVu1Strip &&
                                 impl->openVu1UboOffset == impl->activeVu1UboOffset);
        const uint32_t firstVtx = static_cast<uint32_t>(impl->vu1VboCursor / sizeof(GpuVu1Vertex));
        const uint64_t firstIdx = impl->eboCursor / sizeof(uint32_t);

        uint32_t *idxDst = reinterpret_cast<uint32_t *>(impl->eboPersistentPtr + impl->eboCursor);
        const uint32_t emittedIdx = buildPs2TriStripIndices(
            firstVtx, &verts[0].adc, sizeof(GpuVu1RawVertex),
            vertexCount, /*prependRestart=*/coalescing, idxDst, maxIndices);
        if (emittedIdx == 0u)
            return true;

        const uint64_t uboOffset = impl->activeVu1UboOffset;
        const uint32_t batchSlot = impl->activeVu1UboUsed++;

        Vu1BatchData bd{};
        std::memcpy(bd.mvp, hdr.mvp, sizeof(hdr.mvp));
        bd.uvFog[0] = hdr.uvBiasX;
        bd.uvFog[1] = hdr.uvBiasY;
        bd.uvFog[2] = hdr.fogScale;
        bd.uvFog[3] = hdr.fogBias;
        bd.gsOffsetZ[0] = static_cast<float>(ctx.xyoffset.ofx >> 4);
        bd.gsOffsetZ[1] = static_cast<float>(ctx.xyoffset.ofy >> 4);
        bd.gsOffsetZ[2] = [&]() noexcept -> float
        {
            switch (ctx.zbuf.psm)
            {
            case GS_PSM_Z16:
            case GS_PSM_Z16S:
                return static_cast<float>(1.0 / 65535.0);
            case GS_PSM_Z32:
                return static_cast<float>(1.0 / 4294967295.0);
            case GS_PSM_Z24:
            default:
                return static_cast<float>(1.0 / 16777215.0);
            }
        }();
        bd.gsOffsetZ[3] = isXyzf2 ? 1.0f : 0.0f;
        bd.fogFallback[0] = curFog / 255.0f;
        if (isEnvRefl)
        {
            bd.fogFallback[1] = hdr.camWorldPos[0];
            bd.fogFallback[2] = hdr.camWorldPos[1];
            bd.fogFallback[3] = hdr.camWorldPos[2];
            bd.modelRow0[0] = hdr.model[0]; bd.modelRow0[1] = hdr.model[4]; bd.modelRow0[2] = hdr.model[8];  bd.modelRow0[3] = hdr.model[12];
            bd.modelRow1[0] = hdr.model[1]; bd.modelRow1[1] = hdr.model[5]; bd.modelRow1[2] = hdr.model[9];  bd.modelRow1[3] = hdr.model[13];
            bd.modelRow2[0] = hdr.model[2]; bd.modelRow2[1] = hdr.model[6]; bd.modelRow2[2] = hdr.model[10]; bd.modelRow2[3] = hdr.model[14];
        }
        std::memcpy(impl->vu1BatchUboPersistentPtr + uboOffset + static_cast<size_t>(batchSlot) * sizeof(Vu1BatchData),
                    &bd, sizeof(bd));

        GpuVu1Vertex *dst = reinterpret_cast<GpuVu1Vertex *>(impl->vu1VboPersistentPtr + impl->vu1VboCursor);
        uint64_t keptTris = 0ull;
        for (uint32_t i = 0u; i < vertexCount; ++i)
        {
            const GpuVu1RawVertex &rv = verts[i];
            if (i >= 2u && rv.adc == 0u)
                ++keptTris;
            GpuVu1Vertex &gv = dst[i];
            gv.px = rv.px;
            gv.py = rv.py;
            gv.pz = rv.pz;
            gv.u = rv.u;
            gv.v = rv.v;
            gv.r = rv.r;
            gv.g = rv.g;
            gv.b = rv.b;
            gv.a = rv.a;
            gv.batchIndex = batchSlot;
            gv.packedNormal = rv.packedNormal;
        }

        impl->directVboTriangles.fetch_add(keptTris, std::memory_order_relaxed);
        impl->vu1VboCursor += vtxBytes;
        impl->eboCursor += static_cast<size_t>(emittedIdx) * sizeof(uint32_t);
        if (msae_gs::glDynamicShadowsEnabled() && ctx.frame.fbw >= 8u)
        {
            GSGlBackend::Impl::ShadowFrameState &sf = impl->shadowFrames[ctx.frame.fbp];
            if (sf.shadowApplied)
            {
                sf.reset();
            }
            if ((hdr.shadowFlags & 0x04u) != 0u && !ctx.zbuf.zmask)
            {
                sf.valid = true;
                sf.fbp = ctx.frame.fbp;
                sf.fbw = ctx.frame.fbw;
                sf.psm = GSGlBackend::Impl::canonicalColorPsm(ctx.frame.psm);
                sf.zbp = ctx.zbuf.zbp;
                sf.ofx = bd.gsOffsetZ[0];
                sf.ofy = bd.gsOffsetZ[1];
                sf.invZMax = bd.gsOffsetZ[2];
                sf.isXyzf2 = isXyzf2;
                std::memcpy(sf.vp, hdr.vp, sizeof(hdr.vp));
                if ((hdr.shadowFlags & 0x01u) != 0u)
                    sf.hasVehicleCaster = true;
            }
            const bool isVeh = ((hdr.shadowFlags & 0x01u) != 0u) && ((hdr.shadowFlags & 0x08u) == 0u);
            const bool isWorld = ((hdr.shadowFlags & 0x02u) != 0u) && impl->shadowWorldCastersEnabled;
            if ((isVeh || isWorld) && vertexCount >= 3u)
            {
                const uint32_t baseVtx = static_cast<uint32_t>(sf.casterVerts.size() / 3u);
                sf.casterVerts.reserve(sf.casterVerts.size() + static_cast<size_t>(vertexCount) * 3u);
                for (uint32_t i = 0u; i < vertexCount; ++i)
                {
                    const float px = verts[i].px;
                    const float py = verts[i].py;
                    const float pz = verts[i].pz;
                    sf.casterVerts.push_back(hdr.model[0] * px + hdr.model[4] * py + hdr.model[8] * pz + hdr.model[12]);
                    sf.casterVerts.push_back(hdr.model[1] * px + hdr.model[5] * py + hdr.model[9] * pz + hdr.model[13]);
                    sf.casterVerts.push_back(hdr.model[2] * px + hdr.model[6] * py + hdr.model[10] * pz + hdr.model[14]);
                }
                for (uint32_t i = 2u; i < vertexCount; ++i)
                {
                    if (verts[i].adc == 0u)
                    {
                        sf.casterIndices.push_back(baseVtx + i - 2u);
                        sf.casterIndices.push_back(baseVtx + i - 1u);
                        sf.casterIndices.push_back(baseVtx + i);
                    }
                }
            }
        }
        if (!coalescing)
        {
            impl->openDrawValid = true;
            impl->openDrawMode = OpenDrawMode::GpuVu1Strip;
            impl->openDrawState = key;
            impl->openDrawFirstIndex = firstIdx;
            impl->openDrawIndexCount = emittedIdx;
            impl->openVu1UboOffset = uboOffset;
            impl->openVu1BatchCount = 1u;
        }
        else
        {
            impl->openDrawIndexCount += emittedIdx;
            ++impl->openVu1BatchCount;
        }
        if (!allowCoalesce)
            impl->FlushOpenDraw();
        return true;
    }

    void glGetDirectVboStats(GSRasterBackend *backend, DirectVboStats &outStats)
    {
        outStats = {};
        if (!backend || !backend->SupportsDirectHostPresent())
            return;
        auto *impl = static_cast<GSGlBackend *>(backend)->implPtr();
        if (!impl)
            return;
        outStats.submissions = impl->directVboSubmissions.load(std::memory_order_acquire);
        outStats.asyncEnqueues = impl->directVboAsyncEnqueues.load(std::memory_order_acquire);
        outStats.syncSubmits = impl->directVboSyncSubmits.load(std::memory_order_acquire);
        outStats.verticesSubmitted = impl->directVboVertices.load(std::memory_order_acquire);
        outStats.trianglesEmitted = impl->directVboTriangles.load(std::memory_order_acquire);
        outStats.fallbacks = impl->directVboFallbacks.load(std::memory_order_acquire);
        outStats.gpuVu1Submissions = impl->gpuVu1Submissions.load(std::memory_order_acquire);
        outStats.gpuVu1Vertices = impl->gpuVu1Vertices.load(std::memory_order_acquire);
    }

    void glResetDirectVboStats(GSRasterBackend *backend)
    {
        if (!backend || !backend->SupportsDirectHostPresent())
            return;
        auto *impl = static_cast<GSGlBackend *>(backend)->implPtr();
        if (!impl)
            return;
        impl->directVboSubmissions.store(0ull, std::memory_order_release);
        impl->directVboAsyncEnqueues.store(0ull, std::memory_order_release);
        impl->directVboSyncSubmits.store(0ull, std::memory_order_release);
        impl->directVboVertices.store(0ull, std::memory_order_release);
        impl->directVboTriangles.store(0ull, std::memory_order_release);
        impl->directVboFallbacks.store(0ull, std::memory_order_release);
        impl->gpuVu1Submissions.store(0ull, std::memory_order_release);
        impl->gpuVu1Vertices.store(0ull, std::memory_order_release);
    }

    void glSetDirectVboAsyncTestMode(GSRasterBackend *backend, bool enabled)
    {
        if (!backend || !backend->SupportsDirectHostPresent())
            return;
        auto *impl = static_cast<GSGlBackend *>(backend)->implPtr();
        if (impl)
            impl->directVboAsyncTestMode.store(enabled, std::memory_order_release);
    }

    void glDrainDirectVboAsyncTest(GSRasterBackend *backend)
    {
        if (!backend || !backend->SupportsDirectHostPresent())
            return;
        auto *impl = static_cast<GSGlBackend *>(backend)->implPtr();
        if (impl)
            impl->DrainRawGifOnRenderThread();
    }

    bool glDynamicShadowsEnabled()
    {
        static const bool s_on = []()
        {
            if (const char *v = std::getenv("MSAE_DYNAMIC_SHADOWS"))
            {
                return v[0] != '\0' && v[0] != '0';
            }
            return true;
        }();
        return s_on;
    }

    bool glHqReflectionsEnabled()
    {
        static const bool s_on = []()
        {
            if (const char *dd = std::getenv("MSAE_DECOMP_DIFF"))
            {
                if (dd[0] != '\0' && dd[0] != '0')
                    return false;
            }
            if (const char *v = std::getenv("MSAE_HQ_REFLECTIONS"))
            {
                if (v[0] == '\0')
                    return true;
                if (v[0] == '0' && v[1] == '\0')
                    return false;
                if (std::strcmp(v, "false") == 0 || std::strcmp(v, "FALSE") == 0 ||
                    std::strcmp(v, "off") == 0 || std::strcmp(v, "OFF") == 0)
                    return false;
                return true;
            }
            return true;
        }();
        return s_on;
    }

    void glUpdateShadowLighting(const float sunDir[3], const float ambientRgb[3])
    {
        auto *impl = GSGlBackend::Impl::s_activeGlImpl;
        if (!impl || !sunDir || !ambientRgb)
            return;
        const float lenSq = sunDir[0] * sunDir[0] + sunDir[1] * sunDir[1] + sunDir[2] * sunDir[2];
        const bool validSun = std::isfinite(lenSq) && lenSq >= 0.01f && lenSq <= 16.0f;
        const bool validAmb = std::isfinite(ambientRgb[0]) && std::isfinite(ambientRgb[1]) && std::isfinite(ambientRgb[2]);
        std::lock_guard<std::mutex> lock(impl->shadowLightingMutex);
        if (validSun)
        {
            impl->latestShadowSunDir[0] = sunDir[0];
            impl->latestShadowSunDir[1] = sunDir[1];
            impl->latestShadowSunDir[2] = sunDir[2];
            impl->hasLatestShadowLighting = true;
        }
        if (validAmb)
        {
            impl->latestShadowAmbient[0] = ambientRgb[0];
            impl->latestShadowAmbient[1] = ambientRgb[1];
            impl->latestShadowAmbient[2] = ambientRgb[2];
        }
    }

    bool glEnqueueDynamicShadowPass(GS *gs, const DynamicShadowParams &params)
    {
        if (!glDynamicShadowsEnabled() || !gs)
            return false;
        auto *impl = GSGlBackend::Impl::s_activeGlImpl;
        if (!impl || !impl->glInitialized.load(std::memory_order_acquire))
            return false;
        std::lock_guard<std::mutex> lock(impl->shadowLightingMutex);
        impl->latestShadowParams = params;
        impl->hasShadowParams = true;
        impl->lastShadowParamsTime = std::chrono::steady_clock::now();
        static const bool s_enqueueLog = []() -> bool
        {
            const char *v = std::getenv("MSAE_SHADOW_LOG");
            return v != nullptr && v[0] == '1';
        }();
        static uint32_t s_enqueueCount = 0u;
        if (s_enqueueLog && (s_enqueueCount++ % 120u) == 0u)
        {
            std::fprintf(stderr, "[shadow] enqueue veh=%u focus=(%.1f,%.1f,%.1f) sun=(%.2f,%.2f,%.2f)\n",
                         params.vehicleCount,
                         params.focusPos[0], params.focusPos[1], params.focusPos[2],
                         params.sunDir[0], params.sunDir[1], params.sunDir[2]);
        }
        return true;
    }
} // namespace msae_gs
