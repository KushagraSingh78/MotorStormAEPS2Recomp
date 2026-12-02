#include "msae_collision.h"
#include "msae_decomp_common.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstring>
#include <vector>
#if defined(_M_X64) || defined(__SSE2__)
#include <emmintrin.h>
#endif
#if defined(__AVX2__)
#include <immintrin.h>
#endif
#ifdef _MSC_VER
#include <intrin.h>
#endif

namespace msae::decomp::collision
{
    namespace
    {
        constexpr uint32_t kMaxActiveTris = 64u;
        constexpr uint32_t kInlinePolyVerts = 32u;
        constexpr float kSharedVertexDistSqEps = 1.0e-4f; // 0x38D1B717
        constexpr float kContactDepthEps = 1.0e-3f;       // 0x3A83126F
        constexpr uint32_t kSlabThicknessGpOffset = 0x1CF0u;

        PS2Runtime::RecompiledFunction g_orig264B30 = nullptr;

        struct ActiveTri
        {
            float facePlane[4];     // +0x00: transformed face plane (nx, ny, nz, d) in poly space
            float v[3][4];          // +0x10..+0x3F: original mesh-local triangle vertices
            float edgeNormal[3][4]; // +0x40..+0x6F: smoothed/face normal + d for edges 0..2
            float bevelPlane[3][4]; // +0x70..+0x9F: Voronoi/edge bevel planes for edges 0..2
            uint32_t sharedEdge[3]; // +0xA0..+0xA8: 1 if edge is shared with another active tri
            uint32_t hasAnyShared;  // +0xAC
        };

#if defined(_M_X64) || defined(__SSE2__)
        inline float dot3Sse(__m128 a, __m128 b) noexcept
        {
            // Matches VU0 vmul.xyz + vaddy.x + vaddz.x exact left-to-right addition order: (x + y) + z.
            const __m128 prod = _mm_mul_ps(a, b);
            const __m128 y = _mm_shuffle_ps(prod, prod, _MM_SHUFFLE(1, 1, 1, 1));
            const __m128 z = _mm_shuffle_ps(prod, prod, _MM_SHUFFLE(2, 2, 2, 2));
            return _mm_cvtss_f32(_mm_add_ss(_mm_add_ss(prod, y), z));
        }

        inline __m128 mat3MulVec3Sse(__m128 c0, __m128 c1, __m128 c2, __m128 v) noexcept
        {
            const __m128 vx = _mm_shuffle_ps(v, v, _MM_SHUFFLE(0, 0, 0, 0));
            const __m128 vy = _mm_shuffle_ps(v, v, _MM_SHUFFLE(1, 1, 1, 1));
            const __m128 vz = _mm_shuffle_ps(v, v, _MM_SHUFFLE(2, 2, 2, 2));
            return _mm_add_ps(_mm_add_ps(_mm_mul_ps(c0, vx), _mm_mul_ps(c1, vy)), _mm_mul_ps(c2, vz));
        }

        inline __m128 mat4MulPoint3Sse(__m128 c0, __m128 c1, __m128 c2, __m128 c3, __m128 v) noexcept
        {
            return _mm_add_ps(mat3MulVec3Sse(c0, c1, c2, v), c3);
        }

        inline __m128 cross3Sse(__m128 a, __m128 b) noexcept
        {
            // Matches VU0 vopmula.xyz ACC, a, b; vopmsub.xyz dst, b, a.
            const __m128 aYzx = _mm_shuffle_ps(a, a, _MM_SHUFFLE(3, 0, 2, 1));
            const __m128 bZxy = _mm_shuffle_ps(b, b, _MM_SHUFFLE(3, 1, 0, 2));
            const __m128 aZxy = _mm_shuffle_ps(a, a, _MM_SHUFFLE(3, 1, 0, 2));
            const __m128 bYzx = _mm_shuffle_ps(b, b, _MM_SHUFFLE(3, 0, 2, 1));
            return _mm_sub_ps(_mm_mul_ps(aYzx, bZxy), _mm_mul_ps(aZxy, bYzx));
        }

        inline __m128 normalize3Sse(__m128 v) noexcept
        {
            const float lenSq = dot3Sse(v, v);
            const float q = (lenSq != 0.0f) ? (1.0f / std::sqrt(std::fabs(lenSq))) : 0.0f;
            return _mm_mul_ps(v, _mm_set1_ps(q));
        }

        inline __m128 normalize3SseFast(__m128 v) noexcept
        {
            const float lenSq = std::fabs(dot3Sse(v, v));
            if (lenSq == 0.0f)
                return _mm_setzero_ps();
            const __m128 x = _mm_set_ss(lenSq);
            __m128 y = _mm_rsqrt_ss(x);
            const __m128 half = _mm_set_ss(0.5f);
            const __m128 threeHalf = _mm_set_ss(1.5f);
            const __m128 yy = _mm_mul_ss(y, y);
            const __m128 corr = _mm_sub_ss(threeHalf, _mm_mul_ss(half, _mm_mul_ss(x, yy)));
            y = _mm_mul_ss(y, corr);
            return _mm_mul_ps(v, _mm_shuffle_ps(y, y, 0x00));
        }

        inline void storeVec3ZeroW(float dst[4], __m128 v, float w) noexcept
        {
            alignas(16) float tmp[4];
            _mm_store_ps(tmp, v);
            dst[0] = tmp[0];
            dst[1] = tmp[1];
            dst[2] = tmp[2];
            dst[3] = w;
        }
#else
        inline float dot3Scalar(const float a[4], const float b[4]) noexcept
        {
            return (a[0] * b[0] + a[1] * b[1]) + a[2] * b[2];
        }

        inline void mat3MulVec3Scalar(const float m[16], const float v[4], float out[4]) noexcept
        {
            out[0] = (m[0] * v[0] + m[4] * v[1]) + m[8] * v[2];
            out[1] = (m[1] * v[0] + m[5] * v[1]) + m[9] * v[2];
            out[2] = (m[2] * v[0] + m[6] * v[1]) + m[10] * v[2];
            out[3] = 0.0f;
        }

        inline void mat4MulPoint3Scalar(const float m[16], const float v[4], float out[4]) noexcept
        {
            mat3MulVec3Scalar(m, v, out);
            out[0] += m[12];
            out[1] += m[13];
            out[2] += m[14];
        }

        inline void cross3Scalar(const float a[4], const float b[4], float out[4]) noexcept
        {
            out[0] = a[1] * b[2] - a[2] * b[1];
            out[1] = a[2] * b[0] - a[0] * b[2];
            out[2] = a[0] * b[1] - a[1] * b[0];
            out[3] = 0.0f;
        }

        inline void normalize3Scalar(float v[4]) noexcept
        {
            const float lenSq = dot3Scalar(v, v);
            const float q = (lenSq != 0.0f) ? (1.0f / std::sqrt(std::fabs(lenSq))) : 0.0f;
            v[0] *= q;
            v[1] *= q;
            v[2] *= q;
        }
#endif

        inline bool diffContactBuffers(const char *tag,
                                       const ContactPoint *guestBuf,
                                       uint32_t guestCount,
                                       const ContactPoint *decompBuf,
                                       uint32_t decompCount)
        {
            if (guestCount != decompCount)
            {
                logDiffMismatch("collision_264B30", 0x264B30u, tag, guestCount, decompCount);
                return false;
            }
            for (uint32_t i = 0u; i < guestCount; ++i)
            {
                const ContactPoint &g = guestBuf[i];
                const ContactPoint &d = decompBuf[i];
                for (int c = 0; c < 3; ++c)
                {
                    if (!floatBitsNear(g.pos[c], d.pos[c], 4u))
                    {
                        logDiffMismatch("collision_264B30", 0x264B30u, tag,
                                        f32ToBits(g.pos[c]), f32ToBits(d.pos[c]));
                        return false;
                    }
                }
                for (int c = 0; c < 4; ++c)
                {
                    if (!floatBitsNear(g.normal[c], d.normal[c], 4u))
                    {
                        logDiffMismatch("collision_264B30", 0x264B30u, tag,
                                        f32ToBits(g.normal[c]), f32ToBits(d.normal[c]));
                        return false;
                    }
                }
                if (g.triIndex != d.triIndex || g.flags != d.flags)
                {
                    logDiffMismatch("collision_264B30", 0x264B30u, tag, g.triIndex, d.triIndex);
                    return false;
                }
            }
            return true;
        }

        // Guest hook for Card 5 (0x264B30).
        // Non-standard PS2 EE EABI register convention:
        //   $a1 = const TriMesh *mesh (+0x08 tris, +0x0C numTris)
        //   $a2 = const ConvexPoly *poly (+0x10 numVerts, +0x18 verts, +0x20 adj)
        //   $a3 = const float meshToPoly[16]
        //   $t0 = const float polyToWorld[16]
        //   $t1 = ContactPoint *rawContacts
        //   $t2 = uint32_t *outRawCount (live at entry!)
        //   $t3 = ContactPoint *finalContacts
        //   0($sp) = uint32_t *outFinalCount
        //   8($sp) = uint32_t maxContacts
        //   -0x1CF0($gp) = float slabThickness (0.1f)
        void hook264B30(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
        {
            const uint32_t meshAddr = getRegU32(ctx, 5);            // $a1
            const uint32_t polyAddr = getRegU32(ctx, 6);            // $a2
            const uint32_t meshToPolyAddr = getRegU32(ctx, 7);      // $a3
            const uint32_t polyToWorldAddr = getRegU32(ctx, 8);     // $t0
            const uint32_t rawContactsAddr = getRegU32(ctx, 9);     // $t1
            const uint32_t outRawCountAddr = getRegU32(ctx, 10);    // $t2
            const uint32_t finalContactsAddr = getRegU32(ctx, 11);  // $t3
            const uint32_t sp = getRegU32(ctx, 29);                 // $sp
            const uint32_t gp = getRegU32(ctx, 28);                 // $gp
            const uint32_t outFinalCountAddr = readU32(rdram, sp);
            const uint32_t maxContacts = readU32(rdram, sp + 8u);
            const float slabThickness = readF32(rdram, gp - kSlabThicknessGpOffset);

            const uint32_t trisAddr = readU32(rdram, meshAddr + 0x08u);
            const uint32_t numTris = readU32(rdram, meshAddr + 0x0Cu);
            const uint32_t numPolyVerts = readU32(rdram, polyAddr + 0x10u);
            const uint32_t polyVertsAddr = readU32(rdram, polyAddr + 0x18u);
            const uint32_t polyAdjAddr = readU32(rdram, polyAddr + 0x20u);

            const auto *meshTris = (numTris > 0u && trisAddr != 0u)
                                       ? reinterpret_cast<const MeshTriangle *>(rdram + (trisAddr & kRdramMask))
                                       : nullptr;
            const auto *polyVerts = (numPolyVerts > 0u && polyVertsAddr != 0u)
                                        ? reinterpret_cast<const float (*)[4]>(rdram + (polyVertsAddr & kRdramMask))
                                        : nullptr;

            std::array<PolyAdjList, kInlinePolyVerts> inlineAdj{};
            std::vector<PolyAdjList> heapAdj;
            PolyAdjList *polyAdj = nullptr;
            if (numPolyVerts > 0u && polyAdjAddr != 0u)
            {
                if (numPolyVerts <= kInlinePolyVerts)
                {
                    polyAdj = inlineAdj.data();
                }
                else
                {
                    heapAdj.resize(numPolyVerts);
                    polyAdj = heapAdj.data();
                }
                for (uint32_t i = 0u; i < numPolyVerts; ++i)
                {
                    const uint32_t entryAddr = polyAdjAddr + i * 12u;
                    const uint32_t adjCount = readU32(rdram, entryAddr + 0x00u);
                    const uint32_t neighborsAddr = readU32(rdram, entryAddr + 0x04u);
                    polyAdj[i].count = adjCount;
                    polyAdj[i].neighbors = (adjCount > 0u && neighborsAddr != 0u)
                                               ? reinterpret_cast<const uint32_t *>(rdram + (neighborsAddr & kRdramMask))
                                               : nullptr;
                }
            }

            float meshToPoly[16];
            float polyToWorld[16];
            std::memcpy(meshToPoly, rdram + (meshToPolyAddr & kRdramMask), sizeof(meshToPoly));
            std::memcpy(polyToWorld, rdram + (polyToWorldAddr & kRdramMask), sizeof(polyToWorld));

            auto *rawContactsDst = (maxContacts > 0u && rawContactsAddr != 0u)
                                       ? reinterpret_cast<ContactPoint *>(rdram + (rawContactsAddr & kRdramMask))
                                       : nullptr;
            auto *finalContactsDst = (maxContacts > 0u && finalContactsAddr != 0u)
                                         ? reinterpret_cast<ContactPoint *>(rdram + (finalContactsAddr & kRdramMask))
                                         : nullptr;

            if (diffVerifyEnabled() && g_orig264B30)
            {
                globalDiffStats().checks.fetch_add(1u, std::memory_order_relaxed);

                std::vector<ContactPoint> preRaw(maxContacts);
                std::vector<ContactPoint> preFinal(maxContacts);
                if (rawContactsDst && maxContacts > 0u)
                    std::memcpy(preRaw.data(), rawContactsDst, static_cast<size_t>(maxContacts) * sizeof(ContactPoint));
                if (finalContactsDst && maxContacts > 0u)
                    std::memcpy(preFinal.data(), finalContactsDst, static_cast<size_t>(maxContacts) * sizeof(ContactPoint));

                // Run original lifted guest routine first.
                R5900Context origCtx = *ctx;
                callGuestFunction(g_orig264B30, 0x264B30u, rdram, &origCtx, runtime);
                const uint32_t guestRawCount = readU32(rdram, outRawCountAddr);
                const uint32_t guestFinalCount = readU32(rdram, outFinalCountAddr);

                std::vector<ContactPoint> guestRaw(std::min(guestRawCount, maxContacts));
                std::vector<ContactPoint> guestFinal(std::min(guestFinalCount, maxContacts));
                if (rawContactsDst && !guestRaw.empty())
                    std::memcpy(guestRaw.data(), rawContactsDst, guestRaw.size() * sizeof(ContactPoint));
                if (finalContactsDst && !guestFinal.empty())
                    std::memcpy(guestFinal.data(), finalContactsDst, guestFinal.size() * sizeof(ContactPoint));

                // Restore output buffers and execute clean-room decomp version.
                if (rawContactsDst && maxContacts > 0u)
                    std::memcpy(rawContactsDst, preRaw.data(), static_cast<size_t>(maxContacts) * sizeof(ContactPoint));
                if (finalContactsDst && maxContacts > 0u)
                    std::memcpy(finalContactsDst, preFinal.data(), static_cast<size_t>(maxContacts) * sizeof(ContactPoint));

                uint32_t decompRawCount = 0u;
                uint32_t decompFinalCount = 0u;
                evalMeshPolyCollision(meshTris, numTris, polyVerts, numPolyVerts, polyAdj,
                                      meshToPoly, polyToWorld, slabThickness,
                                      rawContactsDst, &decompRawCount,
                                      finalContactsDst, &decompFinalCount,
                                      maxContacts);
                writeU32(rdram, outRawCountAddr, decompRawCount);
                writeU32(rdram, outFinalCountAddr, decompFinalCount);

                diffContactBuffers("raw", guestRaw.data(), guestRawCount,
                                   rawContactsDst, decompRawCount);
                diffContactBuffers("final", guestFinal.data(), guestFinalCount,
                                   finalContactsDst, decompFinalCount);

                finishHookReturn(ctx);
                return;
            }

            uint32_t rawCount = 0u;
            uint32_t finalCount = 0u;
            evalMeshPolyCollision(meshTris, numTris, polyVerts, numPolyVerts, polyAdj,
                                  meshToPoly, polyToWorld, slabThickness,
                                  rawContactsDst, &rawCount,
                                  finalContactsDst, &finalCount,
                                  maxContacts);
            writeU32(rdram, outRawCountAddr, rawCount);
            writeU32(rdram, outFinalCountAddr, finalCount);
            finishHookReturn(ctx);
        }
    } // namespace

    bool isEnabled()
    {
        static const bool enabled = moduleToggleEnabled("MSAE_DECOMP_COLLISION", gfxEnhanceEnabled());
        return enabled;
    }

    void clipSegment5Planes(const float dA[5],
                            const float dB[5],
                            float outTNum[2],
                            float outTDen[2],
                            uint32_t outHitPlane[2])
    {
        // Phase 1: Trivial outside rejection against any of the 5 half-spaces.
#if defined(_M_X64) || defined(__SSE2__)
        const __m128 a4 = _mm_loadu_ps(dA);
        const __m128 b4 = _mm_loadu_ps(dB);
        const __m128 zero = _mm_setzero_ps();
        const int outMask4 = _mm_movemask_ps(_mm_and_ps(_mm_cmpgt_ps(a4, zero), _mm_cmpgt_ps(b4, zero)));
        if (outMask4 != 0 || (0.0f < dA[4] && 0.0f < dB[4]))
        {
            outHitPlane[1] = 0u;
            outHitPlane[0] = 0u;
            return;
        }
#else
        for (uint32_t p = 0u; p < 5u; ++p)
        {
            if (0.0f < dA[p] && 0.0f < dB[p])
            {
                outHitPlane[1] = 0u;
                outHitPlane[0] = 0u;
                return;
            }
        }
#endif

        // Phase 2: Initialize parametric interval [t0, 1 - t1] in rational form (num / den).
        outTNum[0] = 0.0f;
        outTNum[1] = 0.0f;
        outTDen[0] = 1.0f;
        outTDen[1] = 1.0f;
        outHitPlane[0] = (dA[0] < 0.0f) ? 6u : 0u;
        outHitPlane[1] = (dA[1] < 0.0f) ? 6u : 0u;

        // Phase 3: Clip against each crossing plane (strict sign change dA[p] * dB[p] < 0).
#if defined(_M_X64) || defined(__SSE2__)
        int crossMask = _mm_movemask_ps(_mm_cmplt_ps(_mm_mul_ps(a4, b4), zero)) |
                        ((dA[4] * dB[4] < 0.0f) ? 16 : 0);
        while (crossMask != 0)
        {
            unsigned long pIdx = 0;
#ifdef _MSC_VER
            _BitScanForward(&pIdx, static_cast<unsigned long>(crossMask));
#else
            pIdx = static_cast<unsigned long>(__builtin_ctz(static_cast<unsigned>(crossMask)));
#endif
            crossMask &= (crossMask - 1);
            const uint32_t p = static_cast<uint32_t>(pIdx);
            const float da = dA[p];
            const float db = dB[p];
            if (0.0f < da)
            {
                // Entering half-space (da > 0, db < 0) -> tighten entry parameter t0.
                const float den = da - db;
                if (outTNum[0] * den <= da * outTDen[0])
                {
                    outTNum[0] = da;
                    outTDen[0] = den;
                    outHitPlane[0] = p;
                }
            }
            else
            {
                // Exiting half-space (da < 0, db > 0) -> tighten exit parameter t1 (from B).
                const float den = db - da;
                if (outTNum[1] * den <= db * outTDen[1])
                {
                    outTNum[1] = db;
                    outTDen[1] = den;
                    outHitPlane[1] = p;
                }
            }
        }
#else
        for (uint32_t p = 0u; p < 5u; ++p)
        {
            const float da = dA[p];
            const float db = dB[p];
            if (da * db < 0.0f)
            {
                if (0.0f < da)
                {
                    // Entering half-space (da > 0, db < 0) -> tighten entry parameter t0.
                    const float den = da - db;
                    if (outTNum[0] * den <= da * outTDen[0])
                    {
                        outTNum[0] = da;
                        outTDen[0] = den;
                        outHitPlane[0] = p;
                    }
                }
                else
                {
                    // Exiting half-space (da < 0, db > 0) -> tighten exit parameter t1 (from B).
                    const float den = db - da;
                    if (outTNum[1] * den <= db * outTDen[1])
                    {
                        outTNum[1] = db;
                        outTDen[1] = den;
                        outHitPlane[1] = p;
                    }
                }
            }
        }
#endif

        // Phase 4: Reject empty clipped interval (t0 + t1 > 1).
        const float t0 = outTNum[0] / outTDen[0];
        const float t1 = outTNum[1] / outTDen[1];
        if (1.0f < (t0 + t1))
        {
            outHitPlane[1] = 0u;
            outHitPlane[0] = 0u;
        }
    }

    void evalMeshPolyCollision(const MeshTriangle *meshTris,
                               uint32_t numTris,
                               const float (*polyVerts)[4],
                               uint32_t numPolyVerts,
                               const PolyAdjList *polyAdj,
                               const float meshToPoly[16],
                               const float polyToWorld[16],
                               float slabThickness,
                               ContactPoint *rawContacts,
                               uint32_t *outRawCount,
                               ContactPoint *finalContacts,
                               uint32_t *outFinalCount,
                               uint32_t maxContacts)
    {
        uint32_t rawCount = 0u;
        uint32_t finalCount = 0u;
        if (outRawCount)
            *outRawCount = 0u;
        if (outFinalCount)
            *outFinalCount = 0u;

        if (!meshTris || numTris == 0u || !polyVerts || numPolyVerts == 0u ||
            !meshToPoly || !polyToWorld)
        {
            return;
        }

#if defined(_M_X64) || defined(__SSE2__)
        const bool fastSimd = !diffVerifyEnabled();
        auto norm3 = [&](__m128 v) noexcept -> __m128
        {
            return fastSimd ? normalize3SseFast(v) : normalize3Sse(v);
        };

        const uint32_t paddedPolyVerts = (numPolyVerts + 7u) & ~7u;
        alignas(32) float inlinePolyX[kInlinePolyVerts]{};
        alignas(32) float inlinePolyY[kInlinePolyVerts]{};
        alignas(32) float inlinePolyZ[kInlinePolyVerts]{};
        std::vector<float> heapPolyX, heapPolyY, heapPolyZ;
        float *polyX = inlinePolyX;
        float *polyY = inlinePolyY;
        float *polyZ = inlinePolyZ;
        if (fastSimd)
        {
            if (paddedPolyVerts > kInlinePolyVerts)
            {
                heapPolyX.resize(paddedPolyVerts);
                heapPolyY.resize(paddedPolyVerts);
                heapPolyZ.resize(paddedPolyVerts);
                polyX = heapPolyX.data();
                polyY = heapPolyY.data();
                polyZ = heapPolyZ.data();
            }
            for (uint32_t v = 0u; v < numPolyVerts; ++v)
            {
                polyX[v] = polyVerts[v][0];
                polyY[v] = polyVerts[v][1];
                polyZ[v] = polyVerts[v][2];
            }
            const float padX = polyVerts[numPolyVerts - 1u][0];
            const float padY = polyVerts[numPolyVerts - 1u][1];
            const float padZ = polyVerts[numPolyVerts - 1u][2];
            for (uint32_t v = numPolyVerts; v < paddedPolyVerts; ++v)
            {
                polyX[v] = padX;
                polyY[v] = padY;
                polyZ[v] = padZ;
            }
        }

        const __m128 m2p0 = _mm_loadu_ps(meshToPoly + 0);
        const __m128 m2p1 = _mm_loadu_ps(meshToPoly + 4);
        const __m128 m2p2 = _mm_loadu_ps(meshToPoly + 8);
        const __m128 m2p3 = _mm_loadu_ps(meshToPoly + 12);

        const __m128 p2w0 = _mm_loadu_ps(polyToWorld + 0);
        const __m128 p2w1 = _mm_loadu_ps(polyToWorld + 4);
        const __m128 p2w2 = _mm_loadu_ps(polyToWorld + 8);
        const __m128 p2w3 = _mm_loadu_ps(polyToWorld + 12);
#endif

        // ------------------------------------------------------------------
        // Phase 1: Transform triangle planes into poly-local space and collect
        // up to 64 active triangles that have at least one poly vertex behind them.
        // ------------------------------------------------------------------
        ActiveTri active[kMaxActiveTris];
        uint32_t activeCount = 0u;

        for (uint32_t t = 0u; t < numTris; ++t)
        {
            const MeshTriangle &tri = meshTris[t];
            float planePoly[4];
#if defined(_M_X64) || defined(__SSE2__)
            const __m128 nLocal = _mm_loadu_ps(tri.plane);
            const __m128 nPoly = mat3MulVec3Sse(m2p0, m2p1, m2p2, nLocal);
            const float dPoly = dot3Sse(m2p3, nPoly) + tri.plane[3];
            storeVec3ZeroW(planePoly, nPoly, dPoly);
#else
            mat3MulVec3Scalar(meshToPoly, tri.plane, planePoly);
            planePoly[3] = dot3Scalar(meshToPoly + 12, planePoly) + tri.plane[3];
#endif

#if defined(_M_X64) || defined(__SSE2__)
            if (fastSimd)
            {
                bool hit = false;
#if defined(__AVX2__)
                const __m256 nx8 = _mm256_set1_ps(planePoly[0]);
                const __m256 ny8 = _mm256_set1_ps(planePoly[1]);
                const __m256 nz8 = _mm256_set1_ps(planePoly[2]);
                const __m256 d8 = _mm256_set1_ps(planePoly[3]);
                const __m256 zero8 = _mm256_setzero_ps();
                for (uint32_t v = 0u; v < numPolyVerts; v += 8u)
                {
                    const __m256 px = _mm256_loadu_ps(polyX + v);
                    const __m256 py = _mm256_loadu_ps(polyY + v);
                    const __m256 pz = _mm256_loadu_ps(polyZ + v);
                    const __m256 dot = _mm256_add_ps(_mm256_add_ps(_mm256_mul_ps(px, nx8), _mm256_mul_ps(py, ny8)), _mm256_mul_ps(pz, nz8));
                    const __m256 sd = _mm256_sub_ps(dot, d8);
                    if (_mm256_movemask_ps(_mm256_cmp_ps(sd, zero8, _CMP_LT_OQ)) != 0)
                    {
                        hit = true;
                        break;
                    }
                }
#else
                const __m128 nx4 = _mm_set1_ps(planePoly[0]);
                const __m128 ny4 = _mm_set1_ps(planePoly[1]);
                const __m128 nz4 = _mm_set1_ps(planePoly[2]);
                const __m128 d4 = _mm_set1_ps(planePoly[3]);
                const __m128 zero4 = _mm_setzero_ps();
                for (uint32_t v = 0u; v < numPolyVerts; v += 4u)
                {
                    const __m128 px = _mm_loadu_ps(polyX + v);
                    const __m128 py = _mm_loadu_ps(polyY + v);
                    const __m128 pz = _mm_loadu_ps(polyZ + v);
                    const __m128 dot = _mm_add_ps(_mm_add_ps(_mm_mul_ps(px, nx4), _mm_mul_ps(py, ny4)), _mm_mul_ps(pz, nz4));
                    const __m128 sd = _mm_sub_ps(dot, d4);
                    if (_mm_movemask_ps(_mm_cmplt_ps(sd, zero4)) != 0)
                    {
                        hit = true;
                        break;
                    }
                }
#endif
                if (hit && activeCount < kMaxActiveTris)
                {
                    ActiveTri &dst = active[activeCount++];
                    std::memcpy(dst.facePlane, planePoly, sizeof(planePoly));
                    std::memcpy(dst.v, tri.v, sizeof(dst.v));
                    dst.sharedEdge[0] = 0u;
                    dst.sharedEdge[1] = 0u;
                    dst.sharedEdge[2] = 0u;
                    dst.hasAnyShared = 0u;
                }
                continue;
            }
#endif
            for (uint32_t v = 0u; v < numPolyVerts; ++v)
            {
#if defined(_M_X64) || defined(__SSE2__)
                const __m128 pv = _mm_loadu_ps(polyVerts[v]);
                const float sd = dot3Sse(pv, nPoly) - planePoly[3];
#else
                const float sd = dot3Scalar(polyVerts[v], planePoly) - planePoly[3];
#endif
                if (sd < 0.0f)
                {
                    if (activeCount < kMaxActiveTris)
                    {
                        ActiveTri &dst = active[activeCount++];
                        std::memcpy(dst.facePlane, planePoly, sizeof(planePoly));
                        std::memcpy(dst.v, tri.v, sizeof(dst.v));
                        dst.sharedEdge[0] = 0u;
                        dst.sharedEdge[1] = 0u;
                        dst.sharedEdge[2] = 0u;
                        dst.hasAnyShared = 0u;
                    }
                    break;
                }
            }
        }

        if (activeCount == 0u)
            return;

        // ------------------------------------------------------------------
        // Phase 2: Detect shared reversed edges between pairs of active triangles
        // and build averaged edge-contact normals + opposing Voronoi bevel planes.
        // ------------------------------------------------------------------
        if (activeCount >= 2u)
        {
            for (uint32_t i = 0u; i + 1u < activeCount; ++i)
            {
                ActiveTri &triA = active[i];
                for (uint32_t j = i + 1u; j < activeCount; ++j)
                {
                    ActiveTri &triB = active[j];
                    bool foundShared = false;

                    for (uint32_t ea = 0u; ea < 3u && !foundShared; ++ea)
                    {
                        if (triA.sharedEdge[ea] != 0u)
                            continue;
                        const uint32_t eaNext = (ea + 1u) % 3u;

                        for (uint32_t eb = 0u; eb < 3u; ++eb)
                        {
                            if (triB.sharedEdge[eb] != 0u)
                                continue;
                            const uint32_t ebNext = (eb + 1u) % 3u;

#if defined(_M_X64) || defined(__SSE2__)
                            const __m128 a0 = _mm_loadu_ps(triA.v[ea]);
                            const __m128 a1 = _mm_loadu_ps(triA.v[eaNext]);
                            const __m128 b0 = _mm_loadu_ps(triB.v[eb]);
                            const __m128 b1 = _mm_loadu_ps(triB.v[ebNext]);

                            const __m128 diff0 = _mm_sub_ps(a0, b1);
                            if (kSharedVertexDistSqEps < dot3Sse(diff0, diff0))
                                continue;
                            const __m128 diff1 = _mm_sub_ps(a1, b0);
                            if (kSharedVertexDistSqEps < dot3Sse(diff1, diff1))
                                continue;

                            triA.sharedEdge[ea] = 1u;
                            triB.sharedEdge[eb] = 1u;
                            triA.hasAnyShared = 1u;
                            triB.hasAnyShared = 1u;

                            const __m128 nA = _mm_loadu_ps(triA.facePlane);
                            const __m128 nB = _mm_loadu_ps(triB.facePlane);
                            const __m128 avgN = norm3(_mm_add_ps(nA, nB));

                            // Exact match to 0x264F60..0x264FAC: edge = M_3x3 * (triB.v[eb] - triA.v[ea]).
                            const __m128 edgeLocal = _mm_sub_ps(b0, a0);
                            const __m128 edgePoly = mat3MulVec3Sse(m2p0, m2p1, m2p2, edgeLocal);
                            const __m128 bevelN = norm3(cross3Sse(edgePoly, avgN));
                            const __m128 pPoly = mat4MulPoint3Sse(m2p0, m2p1, m2p2, m2p3, a0);

                            const float avgD = dot3Sse(pPoly, avgN);
                            const float bevelD = dot3Sse(pPoly, bevelN);

                            storeVec3ZeroW(triA.edgeNormal[ea], avgN, avgD);
                            storeVec3ZeroW(triA.bevelPlane[ea], bevelN, bevelD);
#else
                            float diff0[4] = {triA.v[ea][0] - triB.v[ebNext][0],
                                              triA.v[ea][1] - triB.v[ebNext][1],
                                              triA.v[ea][2] - triB.v[ebNext][2], 0.0f};
                            if (kSharedVertexDistSqEps < dot3Scalar(diff0, diff0))
                                continue;
                            float diff1[4] = {triA.v[eaNext][0] - triB.v[eb][0],
                                              triA.v[eaNext][1] - triB.v[eb][1],
                                              triA.v[eaNext][2] - triB.v[eb][2], 0.0f};
                            if (kSharedVertexDistSqEps < dot3Scalar(diff1, diff1))
                                continue;

                            triA.sharedEdge[ea] = 1u;
                            triB.sharedEdge[eb] = 1u;
                            triA.hasAnyShared = 1u;
                            triB.hasAnyShared = 1u;

                            float avgN[4] = {triA.facePlane[0] + triB.facePlane[0],
                                             triA.facePlane[1] + triB.facePlane[1],
                                             triA.facePlane[2] + triB.facePlane[2], 0.0f};
                            normalize3Scalar(avgN);

                            float edgeLocal[4] = {triB.v[eb][0] - triA.v[ea][0],
                                                  triB.v[eb][1] - triA.v[ea][1],
                                                  triB.v[eb][2] - triA.v[ea][2], 0.0f};
                            float edgePoly[4];
                            mat3MulVec3Scalar(meshToPoly, edgeLocal, edgePoly);
                            float bevelN[4];
                            cross3Scalar(edgePoly, avgN, bevelN);
                            normalize3Scalar(bevelN);
                            float pPoly[4];
                            mat4MulPoint3Scalar(meshToPoly, triA.v[ea], pPoly);

                            avgN[3] = dot3Scalar(pPoly, avgN);
                            bevelN[3] = dot3Scalar(pPoly, bevelN);
                            std::memcpy(triA.edgeNormal[ea], avgN, sizeof(avgN));
                            std::memcpy(triA.bevelPlane[ea], bevelN, sizeof(bevelN));
#endif
                            std::memcpy(triB.edgeNormal[eb], triA.edgeNormal[ea], sizeof(triB.edgeNormal[eb]));
                            for (int c = 0; c < 4; ++c)
                                triB.bevelPlane[eb][c] = -triA.bevelPlane[ea][c];

                            foundShared = true;
                            break;
                        }
                    }
                }
            }
        }

        // Per-vertex 5-plane signed distance scratch buffer (inline for <= 32 verts).
        std::array<std::array<float, 5>, kInlinePolyVerts> inlineDists{};
        std::vector<std::array<float, 5>> heapDists;
        std::array<float, 5> *vertDists = nullptr;
        if (numPolyVerts <= kInlinePolyVerts)
        {
            vertDists = inlineDists.data();
        }
        else
        {
            heapDists.resize(numPolyVerts);
            vertDists = heapDists.data();
        }

        // ------------------------------------------------------------------
        // Phase 3: For each active triangle, finish unshared bevel planes,
        // evaluate 5-plane distances, clip all polyhedron edges, and emit
        // up to 4 deepest front-facing contacts transformed to world space.
        // ------------------------------------------------------------------
        for (uint32_t s0 = 0u; s0 < activeCount; ++s0)
        {
            ActiveTri &tri = active[s0];

            // Step 3a: Build bevel planes for unshared edges (edgeNormal = facePlane).
            for (uint32_t e = 0u; e < 3u; ++e)
            {
                if (tri.sharedEdge[e] != 0u)
                    continue;
                const uint32_t eNext = (e + 1u) % 3u;
#if defined(_M_X64) || defined(__SSE2__)
                const __m128 v0 = _mm_loadu_ps(tri.v[e]);
                const __m128 v1 = _mm_loadu_ps(tri.v[eNext]);
                const __m128 edgePoly = mat3MulVec3Sse(m2p0, m2p1, m2p2, _mm_sub_ps(v1, v0));
                const __m128 faceN = _mm_loadu_ps(tri.facePlane);
                const __m128 bevelN = norm3(cross3Sse(edgePoly, faceN));
                const __m128 pPoly = mat4MulPoint3Sse(m2p0, m2p1, m2p2, m2p3, v0);
                storeVec3ZeroW(tri.bevelPlane[e], bevelN, dot3Sse(pPoly, bevelN));
#else
                float edgeLocal[4] = {tri.v[eNext][0] - tri.v[e][0],
                                      tri.v[eNext][1] - tri.v[e][1],
                                      tri.v[eNext][2] - tri.v[e][2], 0.0f};
                float edgePoly[4];
                mat3MulVec3Scalar(meshToPoly, edgeLocal, edgePoly);
                float bevelN[4];
                cross3Scalar(edgePoly, tri.facePlane, bevelN);
                normalize3Scalar(bevelN);
                float pPoly[4];
                mat4MulPoint3Scalar(meshToPoly, tri.v[e], pPoly);
                bevelN[3] = dot3Scalar(pPoly, bevelN);
                std::memcpy(tri.bevelPlane[e], bevelN, sizeof(bevelN));
#endif
                std::memcpy(tri.edgeNormal[e], tri.facePlane, sizeof(tri.edgeNormal[e]));
            }

            // Step 3b: Reset 4 best-contact slots (0 = face, 1..3 = edges 0..2).
            float bestPos[4][4] = {};
            float bestNormal[4][4] = {};
            float bestDepth[4] = {0.0f, 0.0f, 0.0f, 0.0f};
            uint32_t bestTriIdx[4] = {0u, 0u, 0u, 0u};

            // Step 3c: Compute 5 signed plane distances for every poly vertex.
#if defined(_M_X64) || defined(__SSE2__)
            if (fastSimd)
            {
#if defined(__AVX2__)
                const __m256 fNx = _mm256_set1_ps(tri.facePlane[0]), fNy = _mm256_set1_ps(tri.facePlane[1]), fNz = _mm256_set1_ps(tri.facePlane[2]), fNd = _mm256_set1_ps(tri.facePlane[3]);
                const __m256 b0x = _mm256_set1_ps(tri.bevelPlane[0][0]), b0y = _mm256_set1_ps(tri.bevelPlane[0][1]), b0z = _mm256_set1_ps(tri.bevelPlane[0][2]), b0d = _mm256_set1_ps(tri.bevelPlane[0][3]);
                const __m256 b1x = _mm256_set1_ps(tri.bevelPlane[1][0]), b1y = _mm256_set1_ps(tri.bevelPlane[1][1]), b1z = _mm256_set1_ps(tri.bevelPlane[1][2]), b1d = _mm256_set1_ps(tri.bevelPlane[1][3]);
                const __m256 b2x = _mm256_set1_ps(tri.bevelPlane[2][0]), b2y = _mm256_set1_ps(tri.bevelPlane[2][1]), b2z = _mm256_set1_ps(tri.bevelPlane[2][2]), b2d = _mm256_set1_ps(tri.bevelPlane[2][3]);
                const __m256 slab8 = _mm256_set1_ps(slabThickness);
                const __m256 zero8 = _mm256_setzero_ps();
                for (uint32_t v = 0u; v < numPolyVerts; v += 8u)
                {
                    const __m256 px = _mm256_loadu_ps(polyX + v);
                    const __m256 py = _mm256_loadu_ps(polyY + v);
                    const __m256 pz = _mm256_loadu_ps(polyZ + v);
                    const __m256 d0v = _mm256_sub_ps(_mm256_add_ps(_mm256_add_ps(_mm256_mul_ps(px, fNx), _mm256_mul_ps(py, fNy)), _mm256_mul_ps(pz, fNz)), fNd);
                    const __m256 d1v = _mm256_sub_ps(_mm256_sub_ps(zero8, d0v), slab8);
                    const __m256 d2v = _mm256_sub_ps(_mm256_add_ps(_mm256_add_ps(_mm256_mul_ps(px, b0x), _mm256_mul_ps(py, b0y)), _mm256_mul_ps(pz, b0z)), b0d);
                    const __m256 d3v = _mm256_sub_ps(_mm256_add_ps(_mm256_add_ps(_mm256_mul_ps(px, b1x), _mm256_mul_ps(py, b1y)), _mm256_mul_ps(pz, b1z)), b1d);
                    const __m256 d4v = _mm256_sub_ps(_mm256_add_ps(_mm256_add_ps(_mm256_mul_ps(px, b2x), _mm256_mul_ps(py, b2y)), _mm256_mul_ps(pz, b2z)), b2d);

                    alignas(32) float d0a[8], d1a[8], d2a[8], d3a[8], d4a[8];
                    _mm256_store_ps(d0a, d0v);
                    _mm256_store_ps(d1a, d1v);
                    _mm256_store_ps(d2a, d2v);
                    _mm256_store_ps(d3a, d3v);
                    _mm256_store_ps(d4a, d4v);
                    const uint32_t laneCount = std::min(8u, numPolyVerts - v);
                    for (uint32_t j = 0u; j < laneCount; ++j)
                    {
                        vertDists[v + j][0] = d0a[j];
                        vertDists[v + j][1] = d1a[j];
                        vertDists[v + j][2] = d2a[j];
                        vertDists[v + j][3] = d3a[j];
                        vertDists[v + j][4] = d4a[j];
                    }
                }
#else
                const __m128 fNx = _mm_set1_ps(tri.facePlane[0]), fNy = _mm_set1_ps(tri.facePlane[1]), fNz = _mm_set1_ps(tri.facePlane[2]), fNd = _mm_set1_ps(tri.facePlane[3]);
                const __m128 b0x = _mm_set1_ps(tri.bevelPlane[0][0]), b0y = _mm_set1_ps(tri.bevelPlane[0][1]), b0z = _mm_set1_ps(tri.bevelPlane[0][2]), b0d = _mm_set1_ps(tri.bevelPlane[0][3]);
                const __m128 b1x = _mm_set1_ps(tri.bevelPlane[1][0]), b1y = _mm_set1_ps(tri.bevelPlane[1][1]), b1z = _mm_set1_ps(tri.bevelPlane[1][2]), b1d = _mm_set1_ps(tri.bevelPlane[1][3]);
                const __m128 b2x = _mm_set1_ps(tri.bevelPlane[2][0]), b2y = _mm_set1_ps(tri.bevelPlane[2][1]), b2z = _mm_set1_ps(tri.bevelPlane[2][2]), b2d = _mm_set1_ps(tri.bevelPlane[2][3]);
                const __m128 slab4 = _mm_set1_ps(slabThickness);
                const __m128 zero4 = _mm_setzero_ps();
                for (uint32_t v = 0u; v < numPolyVerts; v += 4u)
                {
                    const __m128 px = _mm_loadu_ps(polyX + v);
                    const __m128 py = _mm_loadu_ps(polyY + v);
                    const __m128 pz = _mm_loadu_ps(polyZ + v);
                    const __m128 d0v = _mm_sub_ps(_mm_add_ps(_mm_add_ps(_mm_mul_ps(px, fNx), _mm_mul_ps(py, fNy)), _mm_mul_ps(pz, fNz)), fNd);
                    const __m128 d1v = _mm_sub_ps(_mm_sub_ps(zero4, d0v), slab4);
                    const __m128 d2v = _mm_sub_ps(_mm_add_ps(_mm_add_ps(_mm_mul_ps(px, b0x), _mm_mul_ps(py, b0y)), _mm_mul_ps(pz, b0z)), b0d);
                    const __m128 d3v = _mm_sub_ps(_mm_add_ps(_mm_add_ps(_mm_mul_ps(px, b1x), _mm_mul_ps(py, b1y)), _mm_mul_ps(pz, b1z)), b1d);
                    const __m128 d4v = _mm_sub_ps(_mm_add_ps(_mm_add_ps(_mm_mul_ps(px, b2x), _mm_mul_ps(py, b2y)), _mm_mul_ps(pz, b2z)), b2d);

                    alignas(16) float d0a[4], d1a[4], d2a[4], d3a[4], d4a[4];
                    _mm_store_ps(d0a, d0v);
                    _mm_store_ps(d1a, d1v);
                    _mm_store_ps(d2a, d2v);
                    _mm_store_ps(d3a, d3v);
                    _mm_store_ps(d4a, d4v);
                    const uint32_t laneCount = std::min(4u, numPolyVerts - v);
                    for (uint32_t j = 0u; j < laneCount; ++j)
                    {
                        vertDists[v + j][0] = d0a[j];
                        vertDists[v + j][1] = d1a[j];
                        vertDists[v + j][2] = d2a[j];
                        vertDists[v + j][3] = d3a[j];
                        vertDists[v + j][4] = d4a[j];
                    }
                }
#endif
            }
            else
            {
                const __m128 faceN = _mm_loadu_ps(tri.facePlane);
                const __m128 bev0 = _mm_loadu_ps(tri.bevelPlane[0]);
                const __m128 bev1 = _mm_loadu_ps(tri.bevelPlane[1]);
                const __m128 bev2 = _mm_loadu_ps(tri.bevelPlane[2]);
                for (uint32_t v = 0u; v < numPolyVerts; ++v)
                {
                    const __m128 pv = _mm_loadu_ps(polyVerts[v]);
                    const float d0 = dot3Sse(pv, faceN) - tri.facePlane[3];
                    vertDists[v][0] = d0;
                    vertDists[v][1] = (-d0) - slabThickness;
                    vertDists[v][2] = dot3Sse(pv, bev0) - tri.bevelPlane[0][3];
                    vertDists[v][3] = dot3Sse(pv, bev1) - tri.bevelPlane[1][3];
                    vertDists[v][4] = dot3Sse(pv, bev2) - tri.bevelPlane[2][3];
                }
            }
#else
            for (uint32_t v = 0u; v < numPolyVerts; ++v)
            {
                const float d0 = dot3Scalar(polyVerts[v], tri.facePlane) - tri.facePlane[3];
                vertDists[v][0] = d0;
                vertDists[v][1] = (-d0) - slabThickness;
                for (uint32_t e = 0u; e < 3u; ++e)
                    vertDists[v][2u + e] = dot3Scalar(polyVerts[v], tri.bevelPlane[e]) - tri.bevelPlane[e][3];
            }
#endif

            auto recordCandidate = [&](const float pt[4], const float plane[4], uint32_t slot)
            {
                if (rawContacts && rawCount < maxContacts)
                {
                    ContactPoint &dst = rawContacts[rawCount++];
                    std::memcpy(dst.pos, pt, sizeof(dst.pos));
                    std::memcpy(dst.normal, plane, sizeof(dst.normal));
                    dst.triIndex = s0;
                    dst.flags = 0u;
                }
#if defined(_M_X64) || defined(__SSE2__)
                const float dist = dot3Sse(_mm_loadu_ps(pt), _mm_loadu_ps(plane)) - plane[3];
#else
                const float dist = dot3Scalar(pt, plane) - plane[3];
#endif
                const float depth = dist + kContactDepthEps;
                if (depth < 0.0f && depth < bestDepth[slot])
                {
                    bestDepth[slot] = depth;
                    std::memcpy(bestPos[slot], pt, sizeof(bestPos[slot]));
                    std::memcpy(bestNormal[slot], plane, sizeof(bestNormal[slot]));
                    bestTriIdx[slot] = s0;
                }
            };

            // Step 3d: Clip every directed polyhedron edge (s1 -> s4) against the 5-plane prism.
            if (polyAdj)
            {
                for (uint32_t s1 = 0u; s1 < numPolyVerts; ++s1)
                {
                    const uint32_t adjCount = polyAdj[s1].count;
                    const uint32_t *neighbors = polyAdj[s1].neighbors;
                    if (adjCount == 0u || !neighbors)
                        continue;

                    for (uint32_t s5 = 0u; s5 < adjCount; ++s5)
                    {
                        const uint32_t s4 = neighbors[s5];
                        if (s4 >= numPolyVerts)
                            continue;

                        float tNum[2] = {};
                        float tDen[2] = {};
                        uint32_t hitPlane[2] = {};
                        clipSegment5Planes(vertDists[s1].data(), vertDists[s4].data(),
                                           tNum, tDen, hitPlane);

                        // Endpoint 0 (entry or contained vertex s1).
                        const uint32_t hit0 = hitPlane[0];
                        if (hit0 != 0u)
                        {
                            if (hit0 == 6u)
                            {
                                recordCandidate(polyVerts[s1], tri.facePlane, 0u);
                            }
                            else
                            {
                                const float t = tNum[0] / tDen[0];
                                const float oneMinusT = 1.0f - t;
                                float pt[4];
#if defined(_M_X64) || defined(__SSE2__)
                                const __m128 vA = _mm_loadu_ps(polyVerts[s1]);
                                const __m128 vB = _mm_loadu_ps(polyVerts[s4]);
                                const __m128 lerpP = _mm_add_ps(_mm_mul_ps(vA, _mm_set1_ps(oneMinusT)),
                                                                _mm_mul_ps(vB, _mm_set1_ps(t)));
                                storeVec3ZeroW(pt, lerpP, 0.0f);
#else
                                pt[0] = polyVerts[s1][0] * oneMinusT + polyVerts[s4][0] * t;
                                pt[1] = polyVerts[s1][1] * oneMinusT + polyVerts[s4][1] * t;
                                pt[2] = polyVerts[s1][2] * oneMinusT + polyVerts[s4][2] * t;
                                pt[3] = 0.0f;
#endif
                                if (hit0 == 1u)
                                {
                                    recordCandidate(pt, tri.facePlane, 0u);
                                }
                                else
                                {
                                    const uint32_t e = hit0 - 2u;
                                    if (e < 3u)
                                        recordCandidate(pt, tri.edgeNormal[e], 1u + e);
                                }
                            }
                        }

                        // Endpoint 1 (exit across bevel plane 2..4, measured from s4).
                        const uint32_t e1 = hitPlane[1] - 2u;
                        if (e1 < 3u)
                        {
                            const float t = tNum[1] / tDen[1];
                            const float oneMinusT = 1.0f - t;
                            float pt[4];
#if defined(_M_X64) || defined(__SSE2__)
                            const __m128 vB = _mm_loadu_ps(polyVerts[s4]);
                            const __m128 vA = _mm_loadu_ps(polyVerts[s1]);
                            const __m128 lerpP = _mm_add_ps(_mm_mul_ps(vB, _mm_set1_ps(oneMinusT)),
                                                            _mm_mul_ps(vA, _mm_set1_ps(t)));
                            storeVec3ZeroW(pt, lerpP, 0.0f);
#else
                            pt[0] = polyVerts[s4][0] * oneMinusT + polyVerts[s1][0] * t;
                            pt[1] = polyVerts[s4][1] * oneMinusT + polyVerts[s1][1] * t;
                            pt[2] = polyVerts[s4][2] * oneMinusT + polyVerts[s1][2] * t;
                            pt[3] = 0.0f;
#endif
                            recordCandidate(pt, tri.edgeNormal[e1], 1u + e1);
                        }
                    }
                }
            }

            // Step 3e: Transform up to 4 surviving front-facing contacts to world space.
            for (uint32_t slot = 0u; slot < 4u; ++slot)
            {
                if (bestDepth[slot] < 0.0f && bestNormal[slot][3] < 0.0f)
                {
                    float worldPos[4];
                    float worldNormal[4];
#if defined(_M_X64) || defined(__SSE2__)
                    const __m128 wp = mat4MulPoint3Sse(p2w0, p2w1, p2w2, p2w3, _mm_loadu_ps(bestPos[slot]));
                    const __m128 wn = mat3MulVec3Sse(p2w0, p2w1, p2w2, _mm_loadu_ps(bestNormal[slot]));
                    storeVec3ZeroW(worldPos, wp, bestPos[slot][3]);
                    storeVec3ZeroW(worldNormal, wn, bestDepth[slot]);
#else
                    mat4MulPoint3Scalar(polyToWorld, bestPos[slot], worldPos);
                    worldPos[3] = bestPos[slot][3];
                    mat3MulVec3Scalar(polyToWorld, bestNormal[slot], worldNormal);
                    worldNormal[3] = bestDepth[slot];
#endif
                    if (finalContacts && finalCount < maxContacts)
                    {
                        ContactPoint &dst = finalContacts[finalCount++];
                        std::memcpy(dst.pos, worldPos, sizeof(dst.pos));
                        std::memcpy(dst.normal, worldNormal, sizeof(dst.normal));
                        dst.triIndex = bestTriIdx[slot];
                        dst.flags = 0u;
                    }
                }
            }
        }

        if (outRawCount)
            *outRawCount = rawCount;
        if (outFinalCount)
            *outFinalCount = finalCount;
    }

    void installHooks(PS2Runtime &runtime)
    {
        if (!isEnabled())
            return;

        g_orig264B30 = runtime.lookupFunction(0x264B30u);
        runtime.replaceFunction(0x264B30u, &hook264B30);
    }
} // namespace msae::decomp::collision
