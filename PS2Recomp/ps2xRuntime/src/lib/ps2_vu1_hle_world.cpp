#include "runtime/ps2_vu1_hle.h"

#include "ps2_tracy.h"
#include "runtime/gs/gs_gl_backend.h"
#include "runtime/ps2_vu1.h"

#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <cstring>

#if defined(_M_X64) || defined(__x86_64__) || defined(_M_IX86) || defined(__i386__)
#include <emmintrin.h>
#include <xmmintrin.h>
#if defined(__AVX2__)
#include <immintrin.h>
#endif
#endif

namespace ps2_vu1_hle
{
    namespace
    {
        // Active prefix hashes of the remaining 3D world/terrain/foliage VU1 overlays
        // (prefix-only so stale tail bytes left after switching from a larger overlay
        // never invalidate matching, identical to Overlay A & B).
        //
        // Slot 3 (Overlay D — Two-Pass Terrain/World Detail Mesh):
        //   DMA 0x002C7CD0, size 0x2370, loader 0x1DD8, batch 0x1F08.
        constexpr uint32_t kOverlayDCodeBytes = 0x2370u;
        constexpr uint64_t kOverlayDPrefixHash = 0xf4e9419be162c927ull;

        // Slot 5 (Overlay F — 2-Mode 3D World/Foliage/Prop/Shadow Unlit Mesh):
        //   DMA 0x002CBC00, size 0x1E90, loader 0x1340, Mode 0 0x1440, Mode 1 0x14E0.
        constexpr uint32_t kOverlayFCodeBytes = 0x1E90u;
        constexpr uint64_t kOverlayFPrefixHash = 0x9b049c27e8531a19ull;

        thread_local float t_worldVp[16] = {};
        thread_local float t_worldModel[16] = {};
        thread_local bool t_hasWorldShadowMatrices = false;

        struct ScopedMxcsrRtz
        {
#if defined(_M_X64) || defined(__x86_64__) || defined(_M_IX86) || defined(__i386__)
            uint32_t prev = 0u;
            ScopedMxcsrRtz() : prev(_mm_getcsr())
            {
                _mm_setcsr((prev & ~0x6000u) | 0x6000u);
            }
            ~ScopedMxcsrRtz()
            {
                _mm_setcsr(prev);
            }
#endif
        };

        uint64_t fnv1a64(const uint8_t *data, size_t size)
        {
            uint64_t hash = 0xcbf29ce484222325ull;
            for (size_t i = 0; i < size; ++i)
            {
                hash ^= static_cast<uint64_t>(data[i]);
                hash *= 0x100000001b3ull;
            }
            return hash;
        }

        inline float bitsToF32(uint32_t b)
        {
            float f = 0.0f;
            std::memcpy(&f, &b, sizeof(f));
            return f;
        }

        inline uint32_t f32ToBits(float f)
        {
            uint32_t b = 0u;
            std::memcpy(&b, &f, sizeof(b));
            return b;
        }

        inline int32_t s16(uint32_t v)
        {
            return static_cast<int32_t>(static_cast<int16_t>(v & 0xFFFFu));
        }

        inline float fastNorm(float f)
        {
            const uint32_t b = f32ToBits(f);
            const uint32_t exp = b & 0x7F800000u;
            if (exp == 0u)
                return bitsToF32(b & 0x80000000u);
            if (exp == 0x7F800000u)
                return bitsToF32((b & 0x80000000u) | 0x7F7FFFFFu);
            return f;
        }

        inline uint16_t readU16(const uint8_t *vuData, uint32_t qword, uint32_t lane)
        {
            const uint32_t off = (qword & 0x3FFu) * 16u + (lane & 3u) * 4u;
            uint16_t v = 0u;
            std::memcpy(&v, vuData + off, sizeof(v));
            return v;
        }

        inline void writeIswU16(uint8_t *vuData, uint32_t qword, uint32_t lane, uint16_t val)
        {
            // Exact VU1 ISW: zero-extended 16-bit integer written to full 32-bit lane.
            const uint32_t off = (qword & 0x3FFu) * 16u + (lane & 3u) * 4u;
            const uint32_t word = static_cast<uint32_t>(val);
            std::memcpy(vuData + off, &word, sizeof(word));
        }

        inline void writeMfirS16(uint8_t *vuData, uint32_t qword, uint32_t lane, int32_t val)
        {
            // Exact VU1 MFIR + SQ: sign-extended 16-bit integer written to full 32-bit lane.
            const uint32_t off = (qword & 0x3FFu) * 16u + (lane & 3u) * 4u;
            const uint32_t word = static_cast<uint32_t>(s16(static_cast<uint32_t>(val)));
            std::memcpy(vuData + off, &word, sizeof(word));
        }

        inline __m128 loadQ(const uint8_t *vuData, uint32_t qword)
        {
            return _mm_loadu_ps(reinterpret_cast<const float *>(vuData + (qword & 0x3FFu) * 16u));
        }

        inline void storeQ(uint8_t *vuData, uint32_t qword, __m128 v)
        {
            _mm_storeu_ps(reinterpret_cast<float *>(vuData + (qword & 0x3FFu) * 16u), v);
        }

        inline void storeQ_xyz(uint8_t *vuData, uint32_t qword, __m128 v)
        {
            const __m128 old = loadQ(vuData, qword);
            const __m128i xyzMask = _mm_set_epi32(0, -1, -1, -1);
            const __m128 merged = _mm_castsi128_ps(_mm_or_si128(
                _mm_and_si128(_mm_castps_si128(v), xyzMask),
                _mm_andnot_si128(xyzMask, _mm_castps_si128(old))));
            storeQ(vuData, qword, merged);
        }

        inline __m128 moveXY(__m128 dst, __m128 src)
        {
            return _mm_castpd_ps(_mm_move_sd(_mm_castps_pd(dst), _mm_castps_pd(src)));
        }

        inline __m128 clampFltMax(__m128 v)
        {
            const __m128 hi = _mm_castsi128_ps(_mm_set1_epi32(0x7F7FFFFFu));
            const __m128 lo = _mm_castsi128_ps(_mm_set1_epi32(static_cast<int>(0xFF7FFFFFu)));
            return _mm_max_ps(_mm_min_ps(v, hi), lo);
        }

        inline __m128 mat4Mul4(__m128 c0, __m128 c1, __m128 c2, __m128 c3, __m128 v)
        {
            const __m128 vx = clampFltMax(_mm_shuffle_ps(v, v, 0x00));
            const __m128 vy = clampFltMax(_mm_shuffle_ps(v, v, 0x55));
            const __m128 vz = clampFltMax(_mm_shuffle_ps(v, v, 0xAA));
            const __m128 vw = clampFltMax(_mm_shuffle_ps(v, v, 0xFF));
            __m128 acc = _mm_mul_ps(clampFltMax(c0), vx);
            acc = _mm_add_ps(_mm_mul_ps(clampFltMax(c1), vy), acc);
            acc = _mm_add_ps(_mm_mul_ps(clampFltMax(c2), vz), acc);
            return _mm_add_ps(_mm_mul_ps(clampFltMax(c3), vw), acc);
        }

        inline __m128 mat4Mul3PlusW(__m128 c0, __m128 c1, __m128 c2, __m128 c3, __m128 v)
        {
            const __m128 vx = clampFltMax(_mm_shuffle_ps(v, v, 0x00));
            const __m128 vy = clampFltMax(_mm_shuffle_ps(v, v, 0x55));
            const __m128 vz = clampFltMax(_mm_shuffle_ps(v, v, 0xAA));
            __m128 acc = _mm_mul_ps(clampFltMax(c0), vx);
            acc = _mm_add_ps(_mm_mul_ps(clampFltMax(c1), vy), acc);
            acc = _mm_add_ps(_mm_mul_ps(clampFltMax(c2), vz), acc);
            return _mm_add_ps(clampFltMax(c3), acc);
        }

        inline void clipStep(uint32_t &clip, __m128 vec, float wVal)
        {
            alignas(16) float f[4];
            _mm_store_ps(f, vec);
            const float w = std::fabs(fastNorm(wVal));
            const float x = fastNorm(f[0]);
            const float y = fastNorm(f[1]);
            const float z = fastNorm(f[2]);
            uint32_t bits = 0u;
            if (x > w)
                bits |= 0x01u;
            if (x < -w)
                bits |= 0x02u;
            if (y > w)
                bits |= 0x04u;
            if (y < -w)
                bits |= 0x08u;
            if (z > w)
                bits |= 0x10u;
            if (z < -w)
                bits |= 0x20u;
            clip = ((clip << 6) | bits) & 0x00FFFFFFu;
        }

        inline bool isOverlayDCode(const Vu1HleLegContext &ctx)
        {
            if (ctx.codeSize < kOverlayDCodeBytes || ctx.vuCode == nullptr)
                return false;
            thread_local uint64_t t_lastGen = ~0ull;
            thread_local const uint8_t *t_lastCode = nullptr;
            thread_local bool t_match = false;
            if (ctx.codeGeneration != t_lastGen || ctx.vuCode != t_lastCode || ctx.codeGeneration == 0ull)
            {
                t_lastGen = ctx.codeGeneration;
                t_lastCode = ctx.vuCode;
                t_match = (fnv1a64(ctx.vuCode, kOverlayDCodeBytes) == kOverlayDPrefixHash);
            }
            return t_match;
        }

        inline bool isOverlayFCode(const Vu1HleLegContext &ctx)
        {
            if (ctx.codeSize < kOverlayFCodeBytes || ctx.vuCode == nullptr)
                return false;
            thread_local uint64_t t_lastGen = ~0ull;
            thread_local const uint8_t *t_lastCode = nullptr;
            thread_local bool t_match = false;
            if (ctx.codeGeneration != t_lastGen || ctx.vuCode != t_lastCode || ctx.codeGeneration == 0ull)
            {
                t_lastGen = ctx.codeGeneration;
                t_lastCode = ctx.vuCode;
                t_match = (fnv1a64(ctx.vuCode, kOverlayFCodeBytes) == kOverlayFPrefixHash);
            }
            return t_match;
        }

        // Shared 0x0000 DMA-to-ring-and-XGKICK helper (identical in Overlay A, D, F).
        void runShared0000Kick(uint8_t *vuData,
                               Vu1HleLegContext &ctx,
                               int32_t &vi01,
                               int32_t &vi02,
                               int32_t &vi05,
                               int32_t &vi06,
                               int32_t &vi08)
        {
            uint16_t dstBlock = readU16(vuData, 32u, 0u);
            const uint16_t kickBlock = dstBlock;
            storeQ(vuData, dstBlock, loadQ(vuData, static_cast<uint32_t>(vi01)));
            vi01 = s16(static_cast<uint32_t>(vi01 + 1));
            dstBlock = static_cast<uint16_t>(dstBlock + 1u);
            vi05 = 0x7FFF;
            vi08 &= vi05;
            vi06 = s16(kickBlock);
            do
            {
                const __m128 q0 = loadQ(vuData, static_cast<uint32_t>(vi01));
                vi01 = s16(static_cast<uint32_t>(vi01 + 1));
                vi08 = s16(static_cast<uint32_t>(vi08 - 2));
                const __m128 q1 = loadQ(vuData, static_cast<uint32_t>(vi01));
                vi01 = s16(static_cast<uint32_t>(vi01 + 1));
                storeQ(vuData, dstBlock, q0);
                dstBlock = static_cast<uint16_t>(dstBlock + 1u);
                storeQ(vuData, dstBlock, q1);
                dstBlock = static_cast<uint16_t>(dstBlock + 1u);
            } while (vi08 > 0);

            const uint16_t oldY = readU16(vuData, 32u, 1u);
            vi08 = s16(oldY);
            ctx.xgkick(ctx.xgkickUser, kickBlock & 0x3FFu);
            writeIswU16(vuData, 32u, 1u, kickBlock);
            writeIswU16(vuData, 32u, 0u, oldY);
            vi02 = s16(dstBlock);
        }

        // Shared 0x0480 (full 4x4) and 0x06A8 (translation-only) matrix concat (identical in Overlay A, D, F).
        void runSharedMatrixConcat(uint8_t *vuData, VU1State *st, bool translationOnly)
        {
            const __m128 v20 = loadQ(vuData, 51u);
            const __m128 m12 = loadQ(vuData, 12u), m13 = loadQ(vuData, 13u), m14 = loadQ(vuData, 14u), m15 = loadQ(vuData, 15u);
            const __m128 m8 = loadQ(vuData, 8u), m9 = loadQ(vuData, 9u), m10 = loadQ(vuData, 10u), m11 = loadQ(vuData, 11u);
            const __m128 m16 = loadQ(vuData, 16u), m17 = loadQ(vuData, 17u), m18 = loadQ(vuData, 18u), m19 = loadQ(vuData, 19u);
            const __m128 m4 = loadQ(vuData, 4u), m5 = loadQ(vuData, 5u), m6 = loadQ(vuData, 6u), m7 = loadQ(vuData, 7u);

            _mm_storeu_ps(&t_worldVp[0], m4);
            _mm_storeu_ps(&t_worldVp[4], m5);
            _mm_storeu_ps(&t_worldVp[8], m6);
            _mm_storeu_ps(&t_worldVp[12], m7);

            if (translationOnly)
            {
                _mm_storeu_ps(&t_worldModel[0], _mm_set_ps(0.0f, 0.0f, 0.0f, 1.0f));
                _mm_storeu_ps(&t_worldModel[4], _mm_set_ps(0.0f, 0.0f, 1.0f, 0.0f));
                _mm_storeu_ps(&t_worldModel[8], _mm_set_ps(0.0f, 1.0f, 0.0f, 0.0f));
                _mm_storeu_ps(&t_worldModel[12], v20);
                t_hasWorldShadowMatrices = true;
                storeQ(vuData, 84u, m12);
                storeQ(vuData, 85u, m13);
                storeQ(vuData, 86u, m14);
                storeQ(vuData, 87u, mat4Mul4(m12, m13, m14, m15, v20));

                storeQ(vuData, 80u, m8);
                storeQ(vuData, 81u, m9);
                storeQ(vuData, 82u, m10);
                storeQ(vuData, 83u, mat4Mul4(m8, m9, m10, m11, v20));

                storeQ(vuData, 88u, m16);
                storeQ(vuData, 89u, m17);
                storeQ(vuData, 90u, m18);
                storeQ(vuData, 91u, mat4Mul4(m16, m17, m18, m19, v20));

                _mm_storeu_ps(st->vf[1], m4);
                _mm_storeu_ps(st->vf[2], m5);
                _mm_storeu_ps(st->vf[3], m6);
                _mm_storeu_ps(st->vf[4], mat4Mul4(m4, m5, m6, m7, v20));
            }
            else
            {
                const __m128 v17 = loadQ(vuData, 48u), v18 = loadQ(vuData, 49u), v19 = loadQ(vuData, 50u);
                _mm_storeu_ps(&t_worldModel[0], v17);
                _mm_storeu_ps(&t_worldModel[4], v18);
                _mm_storeu_ps(&t_worldModel[8], v19);
                _mm_storeu_ps(&t_worldModel[12], v20);
                t_hasWorldShadowMatrices = true;

                storeQ(vuData, 84u, mat4Mul4(m12, m13, m14, m15, v17));
                storeQ(vuData, 85u, mat4Mul4(m12, m13, m14, m15, v18));
                storeQ(vuData, 86u, mat4Mul4(m12, m13, m14, m15, v19));
                storeQ(vuData, 87u, mat4Mul4(m12, m13, m14, m15, v20));

                storeQ(vuData, 80u, mat4Mul4(m8, m9, m10, m11, v17));
                storeQ(vuData, 81u, mat4Mul4(m8, m9, m10, m11, v18));
                storeQ(vuData, 82u, mat4Mul4(m8, m9, m10, m11, v19));
                storeQ(vuData, 83u, mat4Mul4(m8, m9, m10, m11, v20));

                storeQ(vuData, 88u, mat4Mul4(m16, m17, m18, m19, v17));
                storeQ(vuData, 89u, mat4Mul4(m16, m17, m18, m19, v18));
                storeQ(vuData, 90u, mat4Mul4(m16, m17, m18, m19, v19));
                storeQ(vuData, 91u, mat4Mul4(m16, m17, m18, m19, v20));

                _mm_storeu_ps(st->vf[1], mat4Mul4(m4, m5, m6, m7, v17));
                _mm_storeu_ps(st->vf[2], mat4Mul4(m4, m5, m6, m7, v18));
                _mm_storeu_ps(st->vf[3], mat4Mul4(m4, m5, m6, m7, v19));
                _mm_storeu_ps(st->vf[4], mat4Mul4(m4, m5, m6, m7, v20));
            }
        }

        // Shared 0x0870 AABB frustum cull (identical in Overlay A & Slot 3 Overlay D).
        int32_t runShared0870Cull(uint8_t *vuData, uint32_t top, uint32_t &clip, int32_t &vi01Out)
        {
            const __m128 vf9 = loadQ(vuData, top);
            const __m128 vf5 = loadQ(vuData, 88u);
            const __m128 vf6 = loadQ(vuData, 89u);
            const __m128 vf7 = loadQ(vuData, 90u);
            const __m128 vf8 = loadQ(vuData, 91u);
            const __m128 vf11 = loadQ(vuData, 22u);
            const __m128 vf12 = loadQ(vuData, 23u);
            const __m128 vf13 = loadQ(vuData, 24u);
            __m128 vf19 = loadQ(vuData, 28u);
            const __m128 vf14 = loadQ(vuData, 25u);
            const __m128 vf15 = loadQ(vuData, 26u);
            const __m128 vf16 = loadQ(vuData, 27u);

            const __m128 vf10 = mat4Mul3PlusW(vf5, vf6, vf7, vf8, vf9);
            const __m128 z10 = _mm_shuffle_ps(vf10, vf10, 0xAA);
            __m128 vf20 = _mm_setzero_ps();
            vf20 = moveXY(vf20, _mm_add_ps(vf19, z10));

            const __m128 vx = clampFltMax(_mm_shuffle_ps(vf10, vf10, 0x00));
            const __m128 vy = clampFltMax(_mm_shuffle_ps(vf10, vf10, 0x55));
            const __m128 vz = clampFltMax(_mm_shuffle_ps(vf10, vf10, 0xAA));

            const __m128 vf17 = _mm_add_ps(
                _mm_mul_ps(clampFltMax(vf13), vz),
                _mm_add_ps(_mm_mul_ps(clampFltMax(vf12), vy), _mm_mul_ps(clampFltMax(vf11), vx)));
            const __m128 vf18 = _mm_add_ps(
                _mm_mul_ps(clampFltMax(vf16), vz),
                _mm_add_ps(_mm_mul_ps(clampFltMax(vf15), vy), _mm_mul_ps(clampFltMax(vf14), vx)));

            vf19 = moveXY(vf19, _mm_add_ps(vf19, z10));
            {
                alignas(16) float f17[4], f18[4], f19[4], f20[4];
                _mm_store_ps(f17, vf17);
                _mm_store_ps(f18, vf18);
                _mm_store_ps(f19, vf19);
                _mm_store_ps(f20, vf20);
                f20[2] = f17[3];
                f19[2] = f18[3];
                vf20 = _mm_load_ps(f20);
                vf19 = _mm_load_ps(f19);
            }

            alignas(16) float f9[4];
            _mm_store_ps(f9, vf9);
            clipStep(clip, vf17, f9[3]);
            clipStep(clip, vf20, f9[3]);
            clipStep(clip, vf18, f9[3]);
            clipStep(clip, vf19, f9[3]);

            int32_t status = 2;
            if ((clip & 0xAA9000u) != 0u)
            {
                vi01Out = 1;
                status = 1;
            }
            else
            {
                vi01Out = ((clip | 0xFFFAA9u) == 0xFFFFFFu) ? 1 : 0;
                status = (vi01Out != 0) ? 0 : 2;
            }
            writeIswU16(vuData, 92u, 0u, static_cast<uint16_t>(status));
            return status;
        }

        // Pure guard-band clip scanner matching Slot 3 0x0ED0 and Slot 5 0x0870 1:1.
        // Computes per-vertex ADC overrides (setting bit 15 on vertices 0, 1 and on
        // fully-outside triangles) WITHOUT mutating vuData. Returns false if ANY
        // triangle requires the rare polygon-splitting clipper so the caller can fall
        // back cleanly to VU1 JIT before mutating any state or issuing XGKICK.
        bool preflightGuardBandClip(const uint8_t *vuData,
                                    const __m128 *positions,
                                    uint32_t count,
                                    uint16_t *adcOut,
                                    uint32_t &clipRegInOut,
                                    bool *iswTouchedOut = nullptr)
        {
            if (count < 2u)
                return false;

            const __m128 m5 = loadQ(vuData, 80u);
            const __m128 m6 = loadQ(vuData, 81u);
            const __m128 m7 = loadQ(vuData, 82u);
            const __m128 m8 = loadQ(vuData, 83u);
            const __m128 m9 = loadQ(vuData, 84u);
            const __m128 m10 = loadQ(vuData, 85u);
            const __m128 m11 = loadQ(vuData, 86u);
            const __m128 m12 = loadQ(vuData, 87u);

            uint32_t clip = clipRegInOut;
            adcOut[0] |= 0x8000u;
            adcOut[1] |= 0x8000u;
            if (iswTouchedOut != nullptr)
            {
                iswTouchedOut[0] = true;
                iswTouchedOut[1] = true;
            }

            __m128 v14 = mat4Mul3PlusW(m5, m6, m7, m8, positions[0]);
            __m128 v17 = positions[0];

            for (uint32_t k = 0u; k < count; ++k)
            {
                alignas(16) float f14[4];
                _mm_store_ps(f14, v14);
                clipStep(clip, v14, f14[3]);

                const int32_t curAdcSigned = s16(adcOut[k]);
                const __m128 nextPos = (k + 1u < count) ? positions[k + 1u] : positions[count - 1u];
                const __m128 nextV14 = mat4Mul3PlusW(m5, m6, m7, m8, nextPos);

                if (curAdcSigned >= 0 && k >= 2u)
                {
                    if ((clip & 0x03FFFFu) != 0u)
                    {
                        const bool allOutsideOnePlane =
                            ((clip | 0xFFEFBEu) == 0xFFFFFFu) ||
                            ((clip | 0xFFDF7Du) == 0xFFFFFFu) ||
                            ((clip | 0xFFBEFBu) == 0xFFFFFFu) ||
                            ((clip | 0xFF7DF7u) == 0xFFFFFFu) ||
                            ((clip | 0xFEFBEFu) == 0xFFFFFFu) ||
                            ((clip | 0xFDF7DFu) == 0xFFFFFFu);

                        if (allOutsideOnePlane)
                        {
                            adcOut[k] |= 0x8000u;
                            if (iswTouchedOut != nullptr)
                                iswTouchedOut[k] = true;
                        }
                        else
                        {
                            // Test guard-band frustum (84..87) on the 3 triangle vertices.
                            const __m128 p0 = positions[k - 2u];
                            const __m128 p1 = positions[k - 1u];
                            const __m128 p2 = v17;
                            const __m128 g0 = mat4Mul3PlusW(m9, m10, m11, m12, p0);
                            const __m128 g1 = mat4Mul3PlusW(m9, m10, m11, m12, p1);
                            const __m128 g2 = mat4Mul3PlusW(m9, m10, m11, m12, p2);
                            alignas(16) float fg0[4], fg1[4], fg2[4];
                            _mm_store_ps(fg0, g0);
                            _mm_store_ps(fg1, g1);
                            _mm_store_ps(fg2, g2);
                            clipStep(clip, g0, fg0[3]);
                            clipStep(clip, g1, fg1[3]);
                            clipStep(clip, g2, fg2[3]);

                            if ((clip & 0x03FFFFu) != 0u)
                            {
                                // Rare polygon-split clip: cleanly hand off entire leg to VU1 JIT.
                                return false;
                            }

                            // Re-seed clip history with frustum planes for p1, p2 (matching 0x0e68..0x0e78).
                            const __m128 r1 = mat4Mul3PlusW(m5, m6, m7, m8, p1);
                            const __m128 r2 = mat4Mul3PlusW(m5, m6, m7, m8, p2);
                            alignas(16) float fr1[4], fr2[4];
                            _mm_store_ps(fr1, r1);
                            _mm_store_ps(fr2, r2);
                            clipStep(clip, r1, fr1[3]);
                            clipStep(clip, r2, fr2[3]);
                        }
                    }
                }

                v14 = nextV14;
                v17 = nextPos;
            }

            clipRegInOut = clip;
            return true;
        }

        // Check whether a staged GIFtag at (top + 1) matches standard 3-reg STQ/RGBAQ/XYZF2(or XYZ2)
        // strip layout compatible with MSAE_DIRECT_VBO=1 / MSAE_GPU_VU1_HLE=1.
        bool parseDirectGifTag(const uint8_t *vuData,
                               uint32_t top,
                               uint32_t count,
                               msae_gs::DirectTriStripHeader &directHdr,
                               msae_gs::GpuVu1ChunkHeader &gpuHdr)
        {
            if (count < 3u || count > 64u)
                return false;
            const uint32_t tagOff = ((top + 1u) & 0x3FFu) * 16u;
            uint64_t tagLo = 0ull, tagHi = 0ull;
            std::memcpy(&tagLo, vuData + tagOff, 8u);
            std::memcpy(&tagHi, vuData + tagOff + 8u, 8u);
            const uint32_t tagNloop = static_cast<uint32_t>(tagLo & 0x7FFFu);
            const bool tagEop = ((tagLo >> 15u) & 1u) != 0u;
            const bool tagPre = ((tagLo >> 46u) & 1u) != 0u;
            const uint16_t tagPrim = static_cast<uint16_t>((tagLo >> 47u) & 0x7FFu);
            const uint32_t tagFlg = static_cast<uint32_t>((tagLo >> 58u) & 0x3u);
            const uint32_t tagNreg = static_cast<uint32_t>((tagLo >> 60u) & 0xFu);
            const uint32_t r0 = static_cast<uint32_t>(tagHi & 0xFu);
            const uint32_t r1 = static_cast<uint32_t>((tagHi >> 4u) & 0xFu);
            const uint32_t r2 = static_cast<uint32_t>((tagHi >> 8u) & 0xFu);
            const uint32_t primType = tagPrim & 0x7u;
            const bool primOk = !tagPre || (primType == 3u || primType == 4u || primType == 5u);
            if (!(tagNloop == count && tagEop && tagFlg == 0u && tagNreg == 3u &&
                  r0 == 0x02u && r1 == 0x01u && (r2 == 0x04u || r2 == 0x05u) && primOk))
            {
                return false;
            }
            directHdr.vertexCount = count;
            directHdr.primReg = tagPrim;
            directHdr.pre = tagPre ? 1u : 0u;
            directHdr.isXyzf2 = (r2 == 0x04u) ? 1u : 0u;

            gpuHdr.vertexCount = count;
            gpuHdr.primReg = tagPrim;
            gpuHdr.pre = tagPre ? 1u : 0u;
            gpuHdr.isXyzf2 = (r2 == 0x04u) ? 1u : 0u;
            return true;
        }

        // =====================================================================
        // Slot 3 (Overlay D — Two-Pass Terrain/World Detail Mesh)
        // =====================================================================

        bool runOverlayDLoader1dd8(Vu1HleLegContext &ctx)
        {
            VU1State *st = ctx.state;
            uint8_t *vuData = ctx.vuData;

            const int32_t vi04 = s16(readU16(vuData, 55u, 2u));
            // Bit 5 (0x20) invokes 0x0098 (rare); fall back cleanly to JIT before mutating.
            if ((vi04 & 0x20) != 0)
                return false;

            const uint32_t top = st->top & 0x3FFu;
            int32_t vi01 = static_cast<int32_t>(top);
            int32_t vi02 = 0;
            int32_t vi03 = 2;
            int32_t vi05 = s16(static_cast<uint32_t>(st->vi[5]));
            int32_t vi06 = s16(static_cast<uint32_t>(st->vi[6]));
            int32_t vi08 = s16(readU16(vuData, top, 0u));
            int32_t vi15 = s16(static_cast<uint32_t>(st->vi[15]));

            vi02 = vi04 & vi03;
            vi03 = 32;
            if (vi02 != 0)
            {
                vi15 = 963; // 0x1E18 / 8
                runShared0000Kick(vuData, ctx, vi01, vi02, vi05, vi06, vi08);
            }

            vi02 = vi04 & vi03;
            vi03 = 1;
            vi01 = static_cast<int32_t>(top);

            vi02 = vi04 & vi03;
            vi15 = 973; // 0x1E68 / 8
            runSharedMatrixConcat(vuData, st, vi02 != 0);

            const __m128 vf29 = _mm_set_ps(1.0f, 0.0f, 0.0f, 1.0f);
            const __m128 vf30 = _mm_set_ps(1.0f, 0.0f, 1.0f, 0.0f);
            const __m128 vf31 = _mm_set_ps(1.0f, 1.0f, 0.0f, 0.0f);
            _mm_storeu_ps(st->vf[29], vf29);
            _mm_storeu_ps(st->vf[30], vf30);
            _mm_storeu_ps(st->vf[31], vf31);

            if ((vi04 & 512) == 0)
            {
                storeQ(vuData, 56u, vf29);
                storeQ(vuData, 57u, vf30);
                storeQ(vuData, 58u, vf31);
            }
            if ((vi04 & 1024) == 0)
            {
                storeQ(vuData, 63u, vf29);
                storeQ(vuData, 64u, vf30);
                storeQ(vuData, 65u, vf31);
            }

            // 0x1ED0..0x1EF8: stage Pass 1 header (q52) & UV bias (q55 -> q93), set vi05 = 1, E-stop.
            const __m128 vf05 = loadQ(vuData, 55u);
            _mm_storeu_ps(st->vf[5], vf05);
            writeIswU16(vuData, 92u, 1u, 52u);
            storeQ(vuData, 93u, vf05);

            st->vi[1] = vi01;
            st->vi[2] = 52;
            st->vi[3] = 1024;
            st->vi[4] = vi04;
            st->vi[5] = 1;
            st->vi[6] = vi06;
            st->vi[8] = vi08;
            st->vi[15] = vi15;
            st->pc = 0x1F08u;
            ctx.cyclesExecuted = 115ull;
            return true;
        }

        bool runOverlayDBody1f08(Vu1HleLegContext &ctx)
        {
            VU1State *st = ctx.state;
            uint8_t *vuData = ctx.vuData;

            const int32_t vi04 = s16(static_cast<uint32_t>(st->vi[4]));
            const int32_t vi05Entry = s16(static_cast<uint32_t>(st->vi[5]));
            const uint32_t top = st->top & 0x3FFu;
            const int32_t vi07Raw = s16(readU16(vuData, top + 1u, 0u));
            const uint32_t count = static_cast<uint32_t>(vi07Raw) & 0x7FFFu;

            // Slot 3 buffers hold up to 56 vertices per chunk (pos:+2, col:+58, uv1:+114, uv2:+170).
            if (count == 0u || count > 56u)
                return false;

            uint32_t clip = st->clip;
            int32_t vi01 = s16(static_cast<uint32_t>(st->vi[1]));
            int32_t clipStatus = 2;

            if ((vi04 & 4) != 0)
            {
                clipStatus = 2;
            }
            else
            {
                // Run 0x0870 cull check cleanly (writes g92.x = status).
                clipStatus = runShared0870Cull(vuData, top, clip, vi01);
                if (vi05Entry == clipStatus)
                {
                    // Culled -> 0x20A0 -> 0x1ED0 -> 0x1EF8[E] -> 0x1F08
                    const int32_t nextVi04 = s16(readU16(vuData, 55u, 2u));
                    const __m128 vf05 = loadQ(vuData, 55u);
                    _mm_storeu_ps(st->vf[5], vf05);
                    writeIswU16(vuData, 92u, 1u, 52u);
                    storeQ(vuData, 93u, vf05);
                    st->vi[1] = vi01;
                    st->vi[2] = 52;
                    st->vi[3] = 0x7FFF;
                    st->vi[4] = nextVi04;
                    st->vi[5] = 1;
                    st->vi[6] = static_cast<int32_t>(top);
                    st->vi[7] = vi07Raw;
                    st->vi[15] = 0x1F60 / 8;
                    st->clip = clip;
                    st->pc = 0x1F08u;
                    ctx.cyclesExecuted = 60ull;
                    return true;
                }
            }

            // Compute unpacked positions and both UV streams into local arrays BEFORE mutating vuData.
            const __m128 scaleItof12 = _mm_set1_ps(1.0f / 4096.0f);
            const __m128 imm16 = _mm_set1_ps(16.0f);
            const __m128 g56 = loadQ(vuData, 56u);
            const __m128 g57 = loadQ(vuData, 57u);
            const __m128 g63 = loadQ(vuData, 63u);
            const __m128 g64 = loadQ(vuData, 64u);
            const bool unpackFixedPos = ((vi04 & 16) == 0);

            __m128 posArr[56];
            __m128 uv1Arr[56];
            __m128 uv2Arr[56];
            uint16_t rawAdc[56];
            __m128 curUv1 = _mm_loadu_ps(st->vf[10]);
            __m128 curUv2 = _mm_loadu_ps(st->vf[13]);

            for (uint32_t k = 0u; k < count; ++k)
            {
                const uint32_t pq = (top + 2u + k) & 0x3FFu;
                const __m128 rawP = loadQ(vuData, pq);
                rawAdc[k] = readU16(vuData, pq, 3u);
                if (unpackFixedPos)
                {
                    const __m128 pF = _mm_mul_ps(_mm_mul_ps(_mm_cvtepi32_ps(_mm_castps_si128(rawP)), scaleItof12), imm16);
                    const __m128i xyzMask = _mm_set_epi32(0, -1, -1, -1);
                    posArr[k] = _mm_castsi128_ps(_mm_or_si128(
                        _mm_and_si128(_mm_castps_si128(pF), xyzMask),
                        _mm_andnot_si128(xyzMask, _mm_castps_si128(rawP))));
                }
                else
                {
                    posArr[k] = rawP;
                }

                const __m128 rawU1 = loadQ(vuData, (top + 114u + k) & 0x3FFu);
                const __m128 u1F = _mm_mul_ps(_mm_cvtepi32_ps(_mm_castps_si128(rawU1)), scaleItof12);
                curUv1 = moveXY(curUv1, _mm_add_ps(_mm_mul_ps(u1F, g57), _mm_mul_ps(u1F, g56)));
                uv1Arr[k] = curUv1;

                const __m128 rawU2 = loadQ(vuData, (top + 170u + k) & 0x3FFu);
                const __m128 u2F = _mm_mul_ps(_mm_cvtepi32_ps(_mm_castps_si128(rawU2)), scaleItof12);
                curUv2 = moveXY(curUv2, _mm_add_ps(_mm_mul_ps(u2F, g64), _mm_mul_ps(u2F, g63)));
                uv2Arr[k] = curUv2;
            }

            // Preflight guard-band clip (0x0ED0) BEFORE mutating vuData or kicking either pass!
            const bool runClipper = ((vi04 & 128) == 0) && (clipStatus != 0);
            uint16_t effAdc[56];
            bool iswTouched[56] = {};
            std::memcpy(effAdc, rawAdc, count * sizeof(uint16_t));
            uint32_t postClipReg = clip;
            if (runClipper)
            {
                if (!preflightGuardBandClip(vuData, posArr, count, effAdc, postClipReg, iswTouched))
                {
                    // Rare polygon-split clip: fall back cleanly to VU1 JIT untouched!
                    return false;
                }
                // Pass 2 runs 0x0ED0 identically on the same positions & clip matrices.
                uint16_t pass2Adc[56];
                std::memcpy(pass2Adc, rawAdc, count * sizeof(uint16_t));
                if (!preflightGuardBandClip(vuData, posArr, count, pass2Adc, postClipReg))
                {
                    return false;
                }
            }

            // Commit g92.x (if skipped 0x0870) and unpacked streams to vuData.
            if ((vi04 & 4) != 0)
            {
                writeIswU16(vuData, 92u, 0u, 2u);
            }
            for (uint32_t k = 0u; k < count; ++k)
            {
                if (unpackFixedPos)
                    storeQ_xyz(vuData, (top + 2u + k) & 0x3FFu, posArr[k]);
                storeQ(vuData, (top + 114u + k) & 0x3FFu, uv1Arr[k]);
                storeQ(vuData, (top + 170u + k) & 0x3FFu, uv2Arr[k]);
            }

            const __m128 c0 = clampFltMax(_mm_loadu_ps(st->vf[1]));
            const __m128 c1 = clampFltMax(_mm_loadu_ps(st->vf[2]));
            const __m128 c2 = clampFltMax(_mm_loadu_ps(st->vf[3]));
            const __m128 c3 = clampFltMax(_mm_loadu_ps(st->vf[4]));
            const __m128 g28 = loadQ(vuData, 28u);
            const float fogScale = _mm_cvtss_f32(_mm_shuffle_ps(g28, g28, 0xAA));
            const float fogBias = _mm_cvtss_f32(_mm_shuffle_ps(g28, g28, 0xFF));
            const __m128 g28z = _mm_shuffle_ps(g28, g28, 0xAA);
            const __m128 g28w = _mm_shuffle_ps(g28, g28, 0xFF);
            const __m128 fogMax = _mm_set1_ps(0.99609375f);
            const __m128 immFtoi4 = _mm_set1_ps(16.0f);
            const __m128 immFtoi12 = _mm_set1_ps(4096.0f);
            const __m128 zero = _mm_setzero_ps();

            uint16_t lastPassRingA = 0u;
            uint16_t lastPassRingB = 0u;

            auto runPass = [&](uint32_t hdrQ, const __m128 *uvStream, uint32_t biasQword) {
                const __m128 uvBias = loadQ(vuData, biasQword);
                writeIswU16(vuData, 92u, 1u, static_cast<uint16_t>(hdrQ));
                storeQ(vuData, 93u, uvBias);

                const uint16_t rawRingA = readU16(vuData, 32u, 0u);
                const uint16_t rawRingB = readU16(vuData, 32u, 1u);
                lastPassRingA = rawRingA;
                lastPassRingB = rawRingB;
                const uint32_t ringA = rawRingA & 0x3FFu;

                msae_gs::DirectTriStripHeader directHdr{};
                msae_gs::GpuVu1ChunkHeader gpuHdr{};
                const bool canFastSubmit = !kernelHleDiffEnabled() &&
                                           (ctx.gpuVu1Chunk != nullptr || ctx.directTriStrip != nullptr) &&
                                           parseDirectGifTag(vuData, top, count, directHdr, gpuHdr);

                msae_gs::GpuVu1RawVertex gpuVerts[64];
                msae_gs::DirectStripVertex directVerts[64];

                if (canFastSubmit && ctx.gpuVu1Chunk != nullptr)
                {
                    _mm_storeu_ps(gpuHdr.mvp + 0, c0);
                    _mm_storeu_ps(gpuHdr.mvp + 4, c1);
                    _mm_storeu_ps(gpuHdr.mvp + 8, c2);
                    _mm_storeu_ps(gpuHdr.mvp + 12, c3);
                    alignas(16) float ub[4];
                    _mm_store_ps(ub, uvBias);
                    gpuHdr.uvBiasX = ub[0];
                    gpuHdr.uvBiasY = ub[1];
                    gpuHdr.fogScale = fogScale;
                    gpuHdr.fogBias = fogBias;
                    if (t_hasWorldShadowMatrices)
                    {
                        std::memcpy(gpuHdr.model, t_worldModel, sizeof(gpuHdr.model));
                        std::memcpy(gpuHdr.vp, t_worldVp, sizeof(gpuHdr.vp));
                        gpuHdr.shadowFlags = 0x06u; // world caster + valid VP
                    }

                    for (uint32_t k = 0u; k < count; ++k)
                    {
                        alignas(16) float pf[4], uf[4];
                        alignas(16) uint32_t colW[4];
                        _mm_store_ps(pf, posArr[k]);
                        _mm_store_ps(uf, uvStream[k]);
                        std::memcpy(colW, vuData + ((top + 58u + k) & 0x3FFu) * 16u, 16u);
                        gpuVerts[k].px = pf[0];
                        gpuVerts[k].py = pf[1];
                        gpuVerts[k].pz = pf[2];
                        gpuVerts[k].u = uf[0];
                        gpuVerts[k].v = uf[1];
                        gpuVerts[k].r = static_cast<uint8_t>(colW[0] & 0xFFu);
                        gpuVerts[k].g = static_cast<uint8_t>(colW[1] & 0xFFu);
                        gpuVerts[k].b = static_cast<uint8_t>(colW[2] & 0xFFu);
                        gpuVerts[k].a = static_cast<uint8_t>(colW[3] & 0xFFu);
                        gpuVerts[k].adc = (effAdc[k] & 0x8000u) ? 1u : 0u;
                    }

                    ctx.xgkick(ctx.xgkickUser, hdrQ & 0x3FFu);
                    writeIswU16(vuData, 32u, 1u, rawRingA);
                    writeIswU16(vuData, 32u, 0u, rawRingB);
                    if (ctx.gpuVu1Chunk(ctx.xgkickUser, &gpuHdr, gpuVerts))
                        return;
                    // Fall through to ring materialization if backend rejected chunk.
                    writeIswU16(vuData, 32u, 0u, rawRingA);
                    writeIswU16(vuData, 32u, 1u, rawRingB);
                }

                // Exact 0x09A0 / 0x0C38 transform & GS ring pack.
                storeQ(vuData, ringA, loadQ(vuData, (top + 1u) & 0x3FFu));
                const float stW = fastNorm(_mm_cvtss_f32(_mm_shuffle_ps(_mm_loadu_ps(st->vf[11]), _mm_loadu_ps(st->vf[11]), 0xFF)));
                const __m128 stZW = _mm_set_ps(stW, 1.0f, 0.0f, 0.0f);

                for (uint32_t k = 0u; k < count; ++k)
                {
                    const __m128 clipPos = mat4Mul3PlusW(c0, c1, c2, c3, posArr[k]);
                    const float wClip = fastNorm(_mm_cvtss_f32(_mm_shuffle_ps(clipPos, clipPos, 0xFF)));
                    const float invW = fastNorm(1.0f / wClip);
                    const __m128 qVec = _mm_set1_ps(invW);

                    const __m128 fogTmp = _mm_mul_ps(_mm_sub_ps(clipPos, g28w), g28z);
                    const __m128 fogClamped = _mm_min_ps(_mm_max_ps(fogTmp, zero), fogMax);
                    const __m128i fogInt = _mm_cvttps_epi32(_mm_mul_ps(fogClamped, immFtoi12));
                    const uint32_t fog16 = static_cast<uint32_t>(_mm_cvtsi128_si32(_mm_shuffle_epi32(fogInt, 0xFF))) & 0xFFFFu;
                    const int32_t xyzW = s16(fog16 | static_cast<uint32_t>(effAdc[k]));

                    const __m128 stBias = moveXY(stZW, _mm_add_ps(uvStream[k], uvBias));
                    const __m128 stq = _mm_mul_ps(stBias, qVec);
                    const __m128 proj = _mm_mul_ps(clipPos, qVec);
                    const __m128i xyzFixed = _mm_cvttps_epi32(_mm_mul_ps(proj, immFtoi4));

                    const uint32_t dstBase = ringA + 1u + k * 3u;
                    storeQ(vuData, dstBase + 0u, stq);
                    storeQ(vuData, dstBase + 1u, loadQ(vuData, (top + 58u + k) & 0x3FFu));
                    storeQ(vuData, dstBase + 2u, _mm_castsi128_ps(xyzFixed));
                    // Slot 3 0x09A0/0x0C38 write MFIR.w+SQ.w (sign-extended), then 0x0ED0 overwrites
                    // vertices 0, 1, and culled triangles with ISW.w (zero-extended 16-bit).
                    if (runClipper && iswTouched[k])
                    {
                        writeIswU16(vuData, dstBase + 2u, 3u, static_cast<uint16_t>(xyzW));
                    }
                    else
                    {
                        writeMfirS16(vuData, dstBase + 2u, 3u, xyzW);
                    }

                    if (canFastSubmit && ctx.directTriStrip != nullptr)
                    {
                        alignas(16) float stf[4];
                        alignas(16) int32_t xyzi[4];
                        alignas(16) uint32_t colW[4];
                        _mm_store_ps(stf, stq);
                        _mm_store_si128(reinterpret_cast<__m128i *>(xyzi), xyzFixed);
                        std::memcpy(colW, vuData + ((top + 58u + k) & 0x3FFu) * 16u, 16u);
                        directVerts[k].s = stf[0];
                        directVerts[k].t = stf[1];
                        directVerts[k].q = stf[2];
                        directVerts[k].r = static_cast<uint8_t>(colW[0] & 0xFFu);
                        directVerts[k].g = static_cast<uint8_t>(colW[1] & 0xFFu);
                        directVerts[k].b = static_cast<uint8_t>(colW[2] & 0xFFu);
                        directVerts[k].a = static_cast<uint8_t>(colW[3] & 0xFFu);
                        directVerts[k].x = static_cast<float>(static_cast<uint16_t>(xyzi[0] & 0xFFFF)) * (1.0f / 16.0f);
                        directVerts[k].y = static_cast<float>(static_cast<uint16_t>(xyzi[1] & 0xFFFF)) * (1.0f / 16.0f);
                        directVerts[k].z = (directHdr.isXyzf2 != 0u)
                                               ? ((static_cast<uint32_t>(xyzi[2]) >> 4u) & 0xFFFFFFu)
                                               : static_cast<uint32_t>(xyzi[2]);
                        directVerts[k].fog = static_cast<uint8_t>((fog16 >> 4) & 0xFFu);
                        directVerts[k].adc = (effAdc[k] & 0x8000u) ? 1u : 0u;
                    }
                }

                ctx.xgkick(ctx.xgkickUser, hdrQ & 0x3FFu);
                writeIswU16(vuData, 32u, 1u, rawRingA);
                writeIswU16(vuData, 32u, 0u, rawRingB);
                if (canFastSubmit && ctx.directTriStrip != nullptr &&
                    ctx.directTriStrip(ctx.xgkickUser, &directHdr, directVerts))
                {
                    return;
                }
                ctx.xgkick(ctx.xgkickUser, static_cast<uint32_t>(rawRingA));
            };

            // Pass 1 (header q52, UV1 stream, UV bias q55)
            runPass(52u, uv1Arr, 55u);
            // Pass 2 (header q59, UV2 stream, UV bias q62)
            runPass(59u, uv2Arr, 62u);

            // Reset Pass 1 globals at 0x1ED0..0x1EF8[E] -> next PC 0x1F08.
            const int32_t nextVi04 = s16(readU16(vuData, 55u, 2u));
            const __m128 vf05 = loadQ(vuData, 55u);
            _mm_storeu_ps(st->vf[5], vf05);
            writeIswU16(vuData, 92u, 1u, 52u);
            storeQ(vuData, 93u, vf05);

            st->vi[1] = 59;
            st->vi[2] = 52;
            st->vi[3] = s16(lastPassRingB);
            st->vi[4] = nextVi04;
            st->vi[5] = 1;
            st->vi[6] = static_cast<int32_t>(top);
            st->vi[7] = runClipper ? s16(static_cast<uint32_t>(lastPassRingA) + 3u + count * 3u) : static_cast<int32_t>(count);
            st->vi[8] = s16(top + 4u + count);
            st->vi[9] = s16(top + 4u + count);
            st->vi[10] = runClipper ? s16(top + 4u + count) : s16(static_cast<uint32_t>(lastPassRingA) + 1u + count * 3u);
            st->vi[13] = s16(lastPassRingA);
            if (runClipper)
                st->vi[14] = 1107;
            st->vi[15] = 1044;
            st->clip = postClipReg;
            st->pc = 0x1F08u;
            ctx.cyclesExecuted = 260ull + static_cast<uint64_t>(count) * 80ull;
            return true;
        }

        // =====================================================================
        // Slot 5 (Overlay F — 2-Mode 3D World/Foliage/Prop/Shadow Unlit Mesh)
        // =====================================================================

        bool runOverlayFLoader1340(Vu1HleLegContext &ctx)
        {
            VU1State *st = ctx.state;
            uint8_t *vuData = ctx.vuData;

            const int32_t vi04 = s16(readU16(vuData, 54u, 2u));
            // Bit 5 (0x20) invokes 0x0098 (rare); fall back cleanly to JIT before mutating.
            if ((vi04 & 0x20) != 0)
                return false;

            const uint32_t top = st->top & 0x3FFu;
            int32_t vi01 = static_cast<int32_t>(top);
            int32_t vi02 = 0;
            int32_t vi03 = 2;
            int32_t vi05 = s16(static_cast<uint32_t>(st->vi[5]));
            int32_t vi06 = s16(static_cast<uint32_t>(st->vi[6]));
            int32_t vi08 = s16(readU16(vuData, top, 0u));
            int32_t vi15 = s16(static_cast<uint32_t>(st->vi[15]));

            vi02 = vi04 & vi03;
            vi03 = 32;
            if (vi02 != 0)
            {
                vi15 = 624; // 0x1380 / 8
                runShared0000Kick(vuData, ctx, vi01, vi02, vi05, vi06, vi08);
            }

            // 0x13A0..0x13B0: always calls 0x0480 (full 4x4 matrix concat), sets g92.y = 33.
            writeIswU16(vuData, 92u, 1u, 33u);
            runSharedMatrixConcat(vuData, st, false);
            vi15 = 0x13B8 / 8;

            const __m128 vf29 = _mm_set_ps(1.0f, 0.0f, 0.0f, 1.0f);
            const __m128 vf30 = _mm_set_ps(1.0f, 0.0f, 1.0f, 0.0f);
            const __m128 vf31 = _mm_set_ps(1.0f, 1.0f, 0.0f, 0.0f);
            _mm_storeu_ps(st->vf[29], vf29);
            _mm_storeu_ps(st->vf[30], vf30);
            _mm_storeu_ps(st->vf[31], vf31);

            if ((vi04 & 512) == 0)
            {
                storeQ(vuData, 55u, vf29);
                storeQ(vuData, 56u, vf30);
                storeQ(vuData, 57u, vf31);
            }

            const bool uniformColorMode = ((vi04 & 8) != 0);
            st->vi[1] = 512;
            st->vi[2] = vi04 & 8;
            st->vi[3] = 8;
            st->vi[4] = vi04;
            st->vi[5] = vi05;
            st->vi[6] = vi06;
            st->vi[8] = vi08;
            st->vi[15] = vi15;
            st->pc = uniformColorMode ? 0x1440u : 0x14E0u;
            ctx.cyclesExecuted = 100ull;
            return true;
        }

        bool runOverlayFBody(Vu1HleLegContext &ctx, bool vertexColorMode)
        {
            VU1State *st = ctx.state;
            uint8_t *vuData = ctx.vuData;

            const int32_t vi04 = s16(static_cast<uint32_t>(st->vi[4]));
            const uint32_t top = st->top & 0x3FFu;
            const int32_t vi07Raw = s16(readU16(vuData, top + 1u, 0u));
            const uint32_t count = static_cast<uint32_t>(vi07Raw) & 0x7FFFu;

            // Slot 5 buffers hold up to 64 vertices (pos:+2, col:+66, uv:+130).
            if (count == 0u || count > 64u)
                return false;

            const __m128 scaleItof12 = _mm_set1_ps(1.0f / 4096.0f);
            const __m128 inv128 = _mm_set1_ps(0.0078125f); // 0x3C000000
            const __m128 g55 = loadQ(vuData, 55u);
            const __m128 g56 = loadQ(vuData, 56u);

            __m128 posArr[64];
            __m128 colArr[64];
            __m128 uvArr[64];
            uint16_t rawAdc[64];

            __m128 curUv = _mm_loadu_ps(st->vf[vertexColorMode ? 12u : 11u]);
            for (uint32_t k = 0u; k < count; ++k)
            {
                const uint32_t pq = (top + 2u + k) & 0x3FFu;
                const __m128 rawP = loadQ(vuData, pq);
                rawAdc[k] = readU16(vuData, pq, 3u);
                // Mode 0 applies MULi.xyz * 1.0f (flushing denormals / clamping Inf), Mode 1 copies float xyz.
                alignas(16) float pf[4];
                _mm_store_ps(pf, rawP);
                pf[0] = fastNorm(pf[0]);
                pf[1] = fastNorm(pf[1]);
                pf[2] = fastNorm(pf[2]);
                posArr[k] = _mm_load_ps(pf);

                if (vertexColorMode)
                {
                    const __m128 rawC = loadQ(vuData, (top + 66u + k) & 0x3FFu);
                    colArr[k] = _mm_mul_ps(_mm_cvtepi32_ps(_mm_castps_si128(rawC)), inv128);
                }

                const __m128 rawU = loadQ(vuData, (top + 130u + k) & 0x3FFu);
                const __m128 uF = _mm_mul_ps(_mm_cvtepi32_ps(_mm_castps_si128(rawU)), scaleItof12);
                curUv = moveXY(curUv, _mm_add_ps(_mm_mul_ps(uF, g56), _mm_mul_ps(uF, g55)));
                uvArr[k] = curUv;
            }

            // Preflight guard-band clip (0x0870) BEFORE mutating vuData or kicking XGKICK!
            const bool runClipper = ((vi04 & 128) == 0);
            uint16_t effAdc[64];
            std::memcpy(effAdc, rawAdc, count * sizeof(uint16_t));
            uint32_t postClipReg = st->clip;
            if (runClipper)
            {
                if (!preflightGuardBandClip(vuData, posArr, count, effAdc, postClipReg))
                {
                    return false;
                }
            }

            // Commit unpacked streams to vuData.
            for (uint32_t k = 0u; k < count; ++k)
            {
                storeQ_xyz(vuData, (top + 2u + k) & 0x3FFu, posArr[k]);
                if (vertexColorMode)
                    storeQ(vuData, (top + 66u + k) & 0x3FFu, colArr[k]);
                storeQ(vuData, (top + 130u + k) & 0x3FFu, uvArr[k]);
            }

            const __m128 c0 = clampFltMax(_mm_loadu_ps(st->vf[1]));
            const __m128 c1 = clampFltMax(_mm_loadu_ps(st->vf[2]));
            const __m128 c2 = clampFltMax(_mm_loadu_ps(st->vf[3]));
            const __m128 c3 = clampFltMax(_mm_loadu_ps(st->vf[4]));
            const __m128 g28 = loadQ(vuData, 28u);
            const __m128 g52 = loadQ(vuData, 52u);
            const __m128 g53 = loadQ(vuData, 53u);
            const __m128 g54 = loadQ(vuData, 54u);
            const __m128 colScale = _mm_mul_ps(_mm_mul_ps(g52, inv128), g53);
            const __m128i uniformColInt = _mm_cvttps_epi32(colScale);

            const __m128 g28z = _mm_shuffle_ps(g28, g28, 0xAA);
            const __m128 g28w = _mm_shuffle_ps(g28, g28, 0xFF);
            const __m128 fogMax = _mm_set1_ps(0.99609375f);
            const __m128 immFtoi4 = _mm_set1_ps(16.0f);
            const __m128 immFtoi12 = _mm_set1_ps(4096.0f);
            const __m128 zero = _mm_setzero_ps();

            const uint16_t rawRingA = readU16(vuData, 32u, 0u);
            const uint16_t rawRingB = readU16(vuData, 32u, 1u);
            const uint32_t ringA = rawRingA & 0x3FFu;

            msae_gs::DirectTriStripHeader directHdr{};
            msae_gs::GpuVu1ChunkHeader gpuHdr{};
            const bool canFastSubmit = !kernelHleDiffEnabled() &&
                                       (ctx.gpuVu1Chunk != nullptr || ctx.directTriStrip != nullptr) &&
                                       parseDirectGifTag(vuData, top, count, directHdr, gpuHdr);

            // Fast GPU VU1 path (MSAE_GPU_VU1_HLE=1) when active (supports both Mode 0 uniform color and Mode 1 vertex color).
            if (canFastSubmit && ctx.gpuVu1Chunk != nullptr)
            {
                _mm_storeu_ps(gpuHdr.mvp + 0, c0);
                _mm_storeu_ps(gpuHdr.mvp + 4, c1);
                _mm_storeu_ps(gpuHdr.mvp + 8, c2);
                _mm_storeu_ps(gpuHdr.mvp + 12, c3);
                alignas(16) float ub[4];
                _mm_store_ps(ub, g54);
                gpuHdr.uvBiasX = ub[0];
                gpuHdr.uvBiasY = ub[1];
                gpuHdr.fogScale = _mm_cvtss_f32(g28z);
                gpuHdr.fogBias = _mm_cvtss_f32(g28w);
                if (t_hasWorldShadowMatrices)
                {
                    std::memcpy(gpuHdr.model, t_worldModel, sizeof(gpuHdr.model));
                    std::memcpy(gpuHdr.vp, t_worldVp, sizeof(gpuHdr.vp));
                    gpuHdr.shadowFlags = 0x06u; // world caster + valid VP
                }

                alignas(16) int32_t uc[4];
                _mm_store_si128(reinterpret_cast<__m128i *>(uc), uniformColInt);
                msae_gs::GpuVu1RawVertex gpuVerts[64];
                for (uint32_t k = 0u; k < count; ++k)
                {
                    alignas(16) float pf[4], uf[4];
                    _mm_store_ps(pf, posArr[k]);
                    _mm_store_ps(uf, uvArr[k]);
                    gpuVerts[k].px = pf[0];
                    gpuVerts[k].py = pf[1];
                    gpuVerts[k].pz = pf[2];
                    gpuVerts[k].u = uf[0];
                    gpuVerts[k].v = uf[1];
                    if (vertexColorMode)
                    {
                        const __m128i colInt = _mm_cvttps_epi32(_mm_mul_ps(colArr[k], colScale));
                        alignas(16) int32_t vc[4];
                        _mm_store_si128(reinterpret_cast<__m128i *>(vc), colInt);
                        gpuVerts[k].r = static_cast<uint8_t>(vc[0] & 0xFF);
                        gpuVerts[k].g = static_cast<uint8_t>(vc[1] & 0xFF);
                        gpuVerts[k].b = static_cast<uint8_t>(vc[2] & 0xFF);
                        gpuVerts[k].a = static_cast<uint8_t>(vc[3] & 0xFF);
                    }
                    else
                    {
                        gpuVerts[k].r = static_cast<uint8_t>(uc[0] & 0xFF);
                        gpuVerts[k].g = static_cast<uint8_t>(uc[1] & 0xFF);
                        gpuVerts[k].b = static_cast<uint8_t>(uc[2] & 0xFF);
                        gpuVerts[k].a = static_cast<uint8_t>(uc[3] & 0xFF);
                    }
                    gpuVerts[k].adc = (effAdc[k] & 0x8000u) ? 1u : 0u;
                }
                writeIswU16(vuData, 32u, 1u, rawRingA);
                writeIswU16(vuData, 32u, 0u, rawRingB);
                if (ctx.gpuVu1Chunk(ctx.xgkickUser, &gpuHdr, gpuVerts))
                {
                    const uint32_t nextPc = (!vertexColorMode || ((vi04 & 128) != 0)) ? 0x1440u : 0x14E0u;
                    if (runClipper)
                    {
                        st->vi[1] = 0;
                        st->vi[4] = s16(0x8000u);
                        st->vi[14] = vertexColorMode ? 842 : 822;
                    }
                    st->vi[2] = s16(rawRingA);
                    st->vi[3] = s16(rawRingB);
                    st->vi[6] = static_cast<int32_t>(top);
                    st->vi[7] = runClipper ? s16(static_cast<uint32_t>(rawRingA) + 3u + count * 3u) : static_cast<int32_t>(count);
                    st->vi[8] = s16(top + 4u + count);
                    st->vi[9] = s16(top + 4u + count);
                    st->vi[10] = runClipper ? s16(top + 4u + count) : s16(static_cast<uint32_t>(rawRingA) + 1u + count * 3u);
                    st->vi[13] = s16(rawRingA);
                    st->vi[15] = (!vertexColorMode || !runClipper) ? 664 : 684;
                    st->clip = postClipReg;
                    st->pc = nextPc;
                    ctx.cyclesExecuted = 140ull + static_cast<uint64_t>(count) * 35ull;
                    return true;
                }
                writeIswU16(vuData, 32u, 0u, rawRingA);
                writeIswU16(vuData, 32u, 1u, rawRingB);
            }

            // Exact 0x16E8 (Mode 0) / 0x1820 (Mode 1) transform & GS ring pack.
            storeQ(vuData, ringA, loadQ(vuData, (top + 1u) & 0x3FFu));

            // Mode 0 sets vf11.z = 1.0f; Mode 1 inherits vf11.zw from last 0x1610 ITOF0(color).
            float stZ = 1.0f;
            float stW = fastNorm(_mm_cvtss_f32(_mm_shuffle_ps(curUv, curUv, 0xFF)));
            if (vertexColorMode)
            {
                const __m128 lastRawC = loadQ(vuData, (top + 66u + count) & 0x3FFu);
                const __m128 lastVf11 = _mm_cvtepi32_ps(_mm_castps_si128(lastRawC));
                alignas(16) float f11[4];
                _mm_store_ps(f11, lastVf11);
                stZ = fastNorm(f11[2]);
                stW = fastNorm(f11[3]);
            }
            const __m128 stZW = _mm_set_ps(stW, stZ, 0.0f, 0.0f);

            msae_gs::DirectStripVertex directVerts[64];
            for (uint32_t k = 0u; k < count; ++k)
            {
                const __m128 clipPos = mat4Mul3PlusW(c0, c1, c2, c3, posArr[k]);
                const float wClip = fastNorm(_mm_cvtss_f32(_mm_shuffle_ps(clipPos, clipPos, 0xFF)));
                const float invW = fastNorm(1.0f / wClip);
                const __m128 qVec = _mm_set1_ps(invW);

                const __m128 fogTmp = _mm_mul_ps(_mm_sub_ps(clipPos, g28w), g28z);
                const __m128 fogClamped = _mm_min_ps(_mm_max_ps(fogTmp, zero), fogMax);
                const __m128i fogInt = _mm_cvttps_epi32(_mm_mul_ps(fogClamped, immFtoi12));
                const uint32_t fog16 = static_cast<uint32_t>(_mm_cvtsi128_si32(_mm_shuffle_epi32(fogInt, 0xFF))) & 0xFFFFu;
                const uint16_t xyzW = static_cast<uint16_t>(fog16 | static_cast<uint32_t>(effAdc[k]));

                const __m128 stBias = moveXY(stZW, _mm_add_ps(uvArr[k], g54));
                const __m128 stq = _mm_mul_ps(stBias, qVec);
                const __m128 proj = _mm_mul_ps(clipPos, qVec);
                const __m128i xyzFixed = _mm_cvttps_epi32(_mm_mul_ps(proj, immFtoi4));
                const __m128i colInt = vertexColorMode
                                           ? _mm_cvttps_epi32(_mm_mul_ps(colArr[k], colScale))
                                           : uniformColInt;

                const uint32_t dstBase = ringA + 1u + k * 3u;
                storeQ(vuData, dstBase + 0u, stq);
                storeQ(vuData, dstBase + 1u, _mm_castsi128_ps(colInt));
                storeQ(vuData, dstBase + 2u, _mm_castsi128_ps(xyzFixed));
                // Slot 5 uses 16-bit zero-extended ISW.w!
                writeIswU16(vuData, dstBase + 2u, 3u, xyzW);

                if (canFastSubmit && ctx.directTriStrip != nullptr)
                {
                    alignas(16) float stf[4];
                    alignas(16) int32_t xyzi[4];
                    alignas(16) int32_t ci[4];
                    _mm_store_ps(stf, stq);
                    _mm_store_si128(reinterpret_cast<__m128i *>(xyzi), xyzFixed);
                    _mm_store_si128(reinterpret_cast<__m128i *>(ci), colInt);
                    directVerts[k].s = stf[0];
                    directVerts[k].t = stf[1];
                    directVerts[k].q = stf[2];
                    directVerts[k].r = static_cast<uint8_t>(ci[0] & 0xFF);
                    directVerts[k].g = static_cast<uint8_t>(ci[1] & 0xFF);
                    directVerts[k].b = static_cast<uint8_t>(ci[2] & 0xFF);
                    directVerts[k].a = static_cast<uint8_t>(ci[3] & 0xFF);
                    directVerts[k].x = static_cast<float>(static_cast<uint16_t>(xyzi[0] & 0xFFFF)) * (1.0f / 16.0f);
                    directVerts[k].y = static_cast<float>(static_cast<uint16_t>(xyzi[1] & 0xFFFF)) * (1.0f / 16.0f);
                    directVerts[k].z = (directHdr.isXyzf2 != 0u)
                                           ? ((static_cast<uint32_t>(xyzi[2]) >> 4u) & 0xFFFFFFu)
                                           : static_cast<uint32_t>(xyzi[2]);
                    directVerts[k].fog = static_cast<uint8_t>((fog16 >> 4) & 0xFFu);
                    directVerts[k].adc = (effAdc[k] & 0x8000u) ? 1u : 0u;
                }
            }

            // 0x1968: swap g32.x/g32.y and XGKICK ringA (single kick, no header kick).
            writeIswU16(vuData, 32u, 1u, rawRingA);
            writeIswU16(vuData, 32u, 0u, rawRingB);
            if (!(canFastSubmit && ctx.directTriStrip != nullptr &&
                  ctx.directTriStrip(ctx.xgkickUser, &directHdr, directVerts)))
            {
                ctx.xgkick(ctx.xgkickUser, static_cast<uint32_t>(rawRingA));
            }

            // Exact next PC: Mode 0 always returns to 0x1440; Mode 1 branches to 0x14B0->0x1440
            // when bit 7 (0x80) is set, otherwise returns to 0x14E0!
            const uint32_t nextPc = (!vertexColorMode || ((vi04 & 128) != 0)) ? 0x1440u : 0x14E0u;
            if (runClipper)
            {
                st->vi[1] = 0;
                st->vi[4] = s16(0x8000u);
                st->vi[14] = vertexColorMode ? 842 : 822;
            }
            st->vi[2] = s16(rawRingA);
            st->vi[3] = s16(rawRingB);
            st->vi[6] = static_cast<int32_t>(top);
            st->vi[7] = runClipper ? s16(static_cast<uint32_t>(rawRingA) + 3u + count * 3u) : static_cast<int32_t>(count);
            st->vi[8] = s16(top + 4u + count);
            st->vi[9] = s16(top + 4u + count);
            st->vi[10] = runClipper ? s16(top + 4u + count) : s16(static_cast<uint32_t>(rawRingA) + 1u + count * 3u);
            st->vi[13] = s16(rawRingA);
            st->vi[15] = (!vertexColorMode || !runClipper) ? 664 : 684;
            st->clip = postClipReg;
            st->pc = nextPc;
            ctx.cyclesExecuted = 140ull + static_cast<uint64_t>(count) * 35ull;
            return true;
        }
    } // namespace

    bool worldHleEnabled()
    {
        static const bool s_on = []()
        {
            if (const char *v = std::getenv("MSAE_VU1_HLE_WORLD"))
            {
                return v[0] != '\0' && v[0] != '0';
            }
            if (const char *ds = std::getenv("MSAE_DYNAMIC_SHADOWS"))
            {
                if (ds[0] == '0' && ds[1] == '\0')
                    return false;
            }
            return true;
        }();
        return s_on;
    }

    bool isWorldOverlayEntryPc(uint32_t pc)
    {
        // Slot 3 (Overlay D): 0x1DD8 loader, 0x1F08 batch.
        // Slot 5 (Overlay F): 0x1340 loader, 0x1440 Mode 0, 0x14E0 Mode 1.
        return pc == 0x1DD8u || pc == 0x1F08u ||
               pc == 0x1340u || pc == 0x1440u || pc == 0x14E0u;
    }

    bool tryRunWorldOverlayLeg(Vu1HleLegContext &ctx)
    {
        if (ctx.state == nullptr || ctx.vuData == nullptr || ctx.dataSize < 0x4000u ||
            ctx.xgkick == nullptr)
        {
            return false;
        }

        const uint32_t pc = ctx.state->pc;
        if (!isWorldOverlayEntryPc(pc))
        {
            return false;
        }

        ScopedMxcsrRtz rtzGuard;
        (void)rtzGuard;

        if (pc == 0x1DD8u || pc == 0x1F08u)
        {
            if (!isOverlayDCode(ctx))
                return false;
            PS2_TRACY_ZONE_N("vu1_hle_overlayD");
            if (pc == 0x1DD8u)
                return runOverlayDLoader1dd8(ctx);
            return runOverlayDBody1f08(ctx);
        }

        if (!isOverlayFCode(ctx))
            return false;
        PS2_TRACY_ZONE_N("vu1_hle_overlayF");
        if (pc == 0x1340u)
            return runOverlayFLoader1340(ctx);
        return runOverlayFBody(ctx, pc == 0x14E0u);
    }
} // namespace ps2_vu1_hle
