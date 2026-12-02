#include "runtime/ps2_vu1_hle.h"

#include "ps2_tracy.h"
#include "runtime/gs/gs_gl_backend.h"
#include "runtime/ps2_vu1.h"

#include <algorithm>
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
        constexpr uint32_t kOverlayBCodeBytes = 0x3488u;
        constexpr uint64_t kOverlayBPrefixHash = 0x22f130cf314ae9f2ull;
        constexpr uint64_t kOverlayBFullHash = 0xa446fbbbee287bb2ull;

        thread_local float t_vehVp[16] = {};
        thread_local float t_vehModel[16] = {};
        thread_local bool t_hasVehShadowMatrices = false;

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

        inline float vuFastNorm(float f)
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

        inline void writeU16(uint8_t *vuData, uint32_t qword, uint32_t lane, uint16_t val)
        {
            // Match VU1 ISW: zero-extended 16-bit integer written to full 32-bit lane.
            const uint32_t off = (qword & 0x3FFu) * 16u + (lane & 3u) * 4u;
            const uint32_t word = static_cast<uint32_t>(val);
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

        inline float vuDiv1Over(float w)
        {
            w = vuFastNorm(w);
            if (w == 0.0f)
            {
                const uint32_t sign = (0x3F800000u ^ f32ToBits(w)) & 0x80000000u;
                return bitsToF32(sign | 0x7F7FFFFFu);
            }
            return vuFastNorm(1.0f / w);
        }

        inline float vuRsqrt1Over(float x)
        {
            const uint32_t xBits = f32ToBits(vuFastNorm(x)) & 0x7FFFFFFFu;
            const float ax = bitsToF32(xBits);
            if (ax == 0.0f)
            {
                return bitsToF32(0x7F7FFFFFu);
            }
            return vuFastNorm(1.0f / std::sqrt(ax));
        }

        inline void clipStep(uint32_t &clip, __m128 vec, float wRaw)
        {
            const uint32_t wBits = f32ToBits(wRaw);
            const uint32_t exp = wBits & 0x7F800000u;
            const int32_t limit = static_cast<int32_t>((exp != 0u) ? (wBits & 0x7FFFFFFFu) : 0x007FFFFFu);

            alignas(16) uint32_t raw[4];
            _mm_store_ps(reinterpret_cast<float *>(raw), vec);

            uint32_t flags = 0u;
            for (int c = 0; c < 3; ++c)
            {
                const uint32_t a = raw[c];
                if (static_cast<int32_t>(a) > limit)
                    flags |= (1u << (c * 2));
                if (static_cast<int32_t>(a ^ 0x80000000u) > limit)
                    flags |= (1u << (c * 2 + 1));
            }
            clip = ((clip << 6u) | flags) & 0xFFFFFFu;
        }

        inline __m128 mat4Mul3PlusW(__m128 c0, __m128 c1, __m128 c2, __m128 c3, __m128 v)
        {
            const __m128 vx = clampFltMax(_mm_shuffle_ps(v, v, 0x00));
            const __m128 vy = clampFltMax(_mm_shuffle_ps(v, v, 0x55));
            const __m128 vz = clampFltMax(_mm_shuffle_ps(v, v, 0xAA));
            __m128 acc = _mm_mul_ps(clampFltMax(c0), vx);
            acc = _mm_add_ps(_mm_mul_ps(clampFltMax(c1), vy), acc);
            acc = _mm_add_ps(_mm_mul_ps(clampFltMax(c2), vz), acc);
            return _mm_add_ps(_mm_mul_ps(clampFltMax(c3), _mm_set1_ps(1.0f)), acc);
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

        inline __m128 mat3Mul3(__m128 c0, __m128 c1, __m128 c2, __m128 v)
        {
            const __m128 vx = clampFltMax(_mm_shuffle_ps(v, v, 0x00));
            const __m128 vy = clampFltMax(_mm_shuffle_ps(v, v, 0x55));
            const __m128 vz = clampFltMax(_mm_shuffle_ps(v, v, 0xAA));
            __m128 acc = _mm_mul_ps(clampFltMax(c0), vx);
            acc = _mm_add_ps(_mm_mul_ps(clampFltMax(c1), vy), acc);
            return _mm_add_ps(_mm_mul_ps(clampFltMax(c2), vz), acc);
        }

        inline bool isOverlayBCode(const Vu1HleLegContext &ctx)
        {
            if (ctx.codeSize < kOverlayBCodeBytes || ctx.vuCode == nullptr)
                return false;
            thread_local uint64_t t_lastGen = ~0ull;
            thread_local const uint8_t *t_lastCode = nullptr;
            thread_local bool t_isOverlayB = false;
            if (ctx.codeGeneration != t_lastGen || ctx.vuCode != t_lastCode || ctx.codeGeneration == 0ull)
            {
                t_lastGen = ctx.codeGeneration;
                t_lastCode = ctx.vuCode;
                constexpr uint32_t kVu1FullCodeBytes = 0x4000u;
                if (ctx.codeSize >= kVu1FullCodeBytes)
                {
                    t_isOverlayB = (fnv1a64(ctx.vuCode, kVu1FullCodeBytes) == kOverlayBFullHash) ||
                                   (fnv1a64(ctx.vuCode, kOverlayBCodeBytes) == kOverlayBPrefixHash);
                }
                else
                {
                    t_isOverlayB = (fnv1a64(ctx.vuCode, kOverlayBCodeBytes) == kOverlayBPrefixHash);
                }
            }
            return t_isOverlayB;
        }

        struct LocalState
        {
            __m128 vf[32];
            __m128 acc;
            float q;
            float i;
            uint32_t clip;
            int32_t vi[16];
        };

        void loadLocalState(LocalState &ls, const VU1State *st)
        {
            for (uint32_t r = 0u; r < 32u; ++r)
                ls.vf[r] = _mm_loadu_ps(st->vf[r]);
            ls.vf[0] = _mm_set_ps(1.0f, 0.0f, 0.0f, 0.0f);
            ls.acc = _mm_loadu_ps(st->acc);
            ls.q = st->q;
            ls.i = st->i;
            ls.clip = st->clip;
            for (uint32_t r = 0u; r < 16u; ++r)
                ls.vi[r] = s16(static_cast<uint32_t>(st->vi[r]));
            ls.vi[0] = 0;
        }

        void storeLocalState(const LocalState &ls, VU1State *st)
        {
            for (uint32_t r = 1u; r < 32u; ++r)
                _mm_storeu_ps(st->vf[r], ls.vf[r]);
            _mm_storeu_ps(st->acc, ls.acc);
            st->q = ls.q;
            st->i = ls.i;
            st->clip = ls.clip;
            for (uint32_t r = 1u; r < 16u; ++r)
                st->vi[r] = ls.vi[r];
            st->vi[0] = 0;
        }

        // 0x0870: AABB/sphere frustum cull against 6 planes in q22..q27; writes q96.x.
        void runFrustumCull0870(LocalState &ls, uint8_t *vuData, uint32_t top)
        {
            ls.vf[9] = loadQ(vuData, top);
            ls.vf[5] = loadQ(vuData, 88u);
            ls.vf[6] = loadQ(vuData, 89u);
            ls.vf[7] = loadQ(vuData, 90u);
            ls.vf[8] = loadQ(vuData, 91u);
            ls.vf[11] = loadQ(vuData, 22u);
            ls.vf[12] = loadQ(vuData, 23u);
            ls.vf[13] = loadQ(vuData, 24u);
            ls.vf[19] = loadQ(vuData, 28u);
            ls.vf[14] = loadQ(vuData, 25u);
            ls.vf[15] = loadQ(vuData, 26u);
            ls.vf[16] = loadQ(vuData, 27u);

            ls.vf[10] = mat4Mul3PlusW(ls.vf[5], ls.vf[6], ls.vf[7], ls.vf[8], ls.vf[9]);

            const __m128 z10 = _mm_shuffle_ps(ls.vf[10], ls.vf[10], 0xAA);
            ls.vf[20] = moveXY(ls.vf[20], _mm_add_ps(ls.vf[19], z10));

            ls.vf[17] = mat3Mul3(ls.vf[11], ls.vf[12], ls.vf[13], ls.vf[10]);
            ls.acc = mat3Mul3(ls.vf[14], ls.vf[15], ls.vf[16], ls.vf[10]);
            ls.vf[18] = ls.acc;

            ls.vf[19] = moveXY(ls.vf[19], _mm_add_ps(ls.vf[19], z10));
            {
                alignas(16) float f17[4], f20[4], f18[4], f19[4];
                _mm_store_ps(f17, ls.vf[17]);
                _mm_store_ps(f20, ls.vf[20]);
                _mm_store_ps(f18, ls.vf[18]);
                _mm_store_ps(f19, ls.vf[19]);
                f20[2] = f17[3];
                f19[2] = f18[3];
                ls.vf[20] = _mm_load_ps(f20);
                ls.vf[19] = _mm_load_ps(f19);
            }

            alignas(16) float f9[4];
            _mm_store_ps(f9, ls.vf[9]);
            clipStep(ls.clip, ls.vf[17], f9[3]);
            clipStep(ls.clip, ls.vf[20], f9[3]);
            clipStep(ls.clip, ls.vf[18], f9[3]);
            clipStep(ls.clip, ls.vf[19], f9[3]);

            if ((ls.clip & 0xAA9000u) != 0u)
            {
                ls.vi[1] = 1;
                ls.vi[2] = 1;
            }
            else
            {
                ls.vi[1] = ((ls.clip | 0xFFFAA9u) == 0xFFFFFFu) ? 1 : 0;
                ls.vi[2] = (ls.vi[1] != 0) ? 0 : 2;
            }
            writeU16(vuData, 96u, 0u, static_cast<uint16_t>(ls.vi[2]));
        }

        // Unpackers: 0x2e00 (packed pos, no rgba), 0x2ed0 (float pos, no rgba),
        //            0x2f88 (packed pos, rgba),    0x3068 (float pos, rgba).
        void runUnpacker(LocalState &ls, uint8_t *vuData, uint32_t top, uint32_t count,
                         bool packedPos, bool unpackRgba)
        {
            const __m128 scaleItof12 = _mm_set1_ps(1.0f / 4096.0f);
            const __m128 imm16 = _mm_set1_ps(16.0f);
            const __m128 inv127 = _mm_set1_ps(bitsToF32(0x3C010204u));
            const __m128 inv128 = _mm_set1_ps(bitsToF32(0x3C000000u));
            const __m128 g66 = loadQ(vuData, 66u);
            const __m128 g67 = loadQ(vuData, 67u);
            const __m128i xyzMask = _mm_set_epi32(0, -1, -1, -1);

            // 0x3068 (!packedPos && unpackRgba) increments vi09 twice before the loop
            // (at 0x3070 before vi08=vi09+count, then again at 0x30a8) and increments
            // vi09 before IBNE at 0x3100, so it executes exactly count-1 iterations.
            const uint32_t loopCount = (!packedPos && unpackRgba && count > 0u) ? (count - 1u) : count;

            uint32_t k = 0u;
#if defined(__AVX2__)
            if (!kernelHleDiffEnabled() && (top + 170u + loopCount) <= 0x400u && loopCount >= 3u)
            {
                const __m256 scalePos256 = _mm256_set1_ps(16.0f / 4096.0f);
                const __m256 scaleItof12_256 = _mm256_set1_ps(1.0f / 4096.0f);
                const __m256 inv127_256 = _mm256_set1_ps(bitsToF32(0x3C010204u));
                const __m256 inv128_256 = _mm256_set1_ps(bitsToF32(0x3C000000u));
                const __m256 g66Plus67_256 = _mm256_set_m128(_mm_add_ps(g66, g67), _mm_add_ps(g66, g67));
                for (; k + 2u < loopCount; k += 2u)
                {
                    if (packedPos)
                    {
                        float *posPtr = reinterpret_cast<float *>(vuData + (top + 2u + k) * 16u);
                        const __m256 rawPos = _mm256_loadu_ps(posPtr);
                        const __m256 posF = _mm256_mul_ps(_mm256_cvtepi32_ps(_mm256_castps_si256(rawPos)), scalePos256);
                        _mm256_storeu_ps(posPtr, _mm256_blend_ps(rawPos, posF, 0x77));
                    }

                    float *normPtr = reinterpret_cast<float *>(vuData + (top + 114u + k) * 16u);
                    const __m256 normF = _mm256_cvtepi32_ps(_mm256_castps_si256(_mm256_loadu_ps(normPtr)));
                    _mm256_storeu_ps(normPtr, _mm256_blend_ps(normF, _mm256_mul_ps(normF, inv127_256), 0x77));

                    float *uvPtr = reinterpret_cast<float *>(vuData + (top + 170u + k) * 16u);
                    const __m256 uvF = _mm256_mul_ps(_mm256_cvtepi32_ps(_mm256_castps_si256(_mm256_loadu_ps(uvPtr))), scaleItof12_256);
                    _mm256_storeu_ps(uvPtr, _mm256_blend_ps(uvF, _mm256_mul_ps(uvF, g66Plus67_256), 0x33));

                    if (unpackRgba)
                    {
                        float *colPtr = reinterpret_cast<float *>(vuData + (top + 58u + k) * 16u);
                        const __m256 colF = _mm256_cvtepi32_ps(_mm256_castps_si256(_mm256_loadu_ps(colPtr)));
                        _mm256_storeu_ps(colPtr, _mm256_mul_ps(colF, inv128_256));
                    }
                }
            }
#endif
            for (; k < loopCount; ++k)
            {
                if (packedPos)
                {
                    const uint32_t posQ = (top + 2u + k) & 0x3FFu;
                    const __m128 rawPos = loadQ(vuData, posQ);
                    const __m128 posF = _mm_mul_ps(_mm_mul_ps(_mm_cvtepi32_ps(_mm_castps_si128(rawPos)), scaleItof12), imm16);
                    storeQ_xyz(vuData, posQ, posF);
                    ls.vf[7] = posF;
                }

                // Normal at top + 114 + k: ITOF0.xyzw then MULi.xyz by 1/127
                const uint32_t normQ = (top + 114u + k) & 0x3FFu;
                const __m128 rawNorm = loadQ(vuData, normQ);
                const __m128 normF = _mm_cvtepi32_ps(_mm_castps_si128(rawNorm));
                const __m128 normScaled = _mm_castsi128_ps(_mm_or_si128(
                    _mm_and_si128(_mm_castps_si128(_mm_mul_ps(normF, inv127)), xyzMask),
                    _mm_andnot_si128(xyzMask, _mm_castps_si128(normF))));
                storeQ(vuData, normQ, normScaled);
                ls.vf[9] = normScaled;

                // UV at top + 170 + k: ITOF12.xyzw then MULA.xy(g66) + MADD.xy(g67)
                const uint32_t uvQ = (top + 170u + k) & 0x3FFu;
                const __m128 rawUv = loadQ(vuData, uvQ);
                const __m128 uvF = _mm_mul_ps(_mm_cvtepi32_ps(_mm_castps_si128(rawUv)), scaleItof12);
                const __m128 uvXY = _mm_add_ps(_mm_mul_ps(uvF, g67), _mm_mul_ps(uvF, g66));
                const __m128 uvOut = moveXY(uvF, uvXY);
                storeQ(vuData, uvQ, uvOut);
                ls.vf[11] = uvOut;

                if (unpackRgba)
                {
                    const uint32_t colQ = (top + 58u + k) & 0x3FFu;
                    const __m128 rawCol = loadQ(vuData, colQ);
                    const __m128 colOut = _mm_mul_ps(_mm_cvtepi32_ps(_mm_castps_si128(rawCol)), inv128);
                    storeQ(vuData, colQ, colOut);
                    ls.vf[13] = colOut;
                }
            }
            ls.vf[17] = g66;
            ls.vf[18] = g67;
            ls.vi[8] = s16(top + (( !packedPos && unpackRgba ) ? 3u : 4u) + count);
            ls.vi[9] = ls.vi[8];
            if (packedPos && !unpackRgba)
                ls.i = 16.0f;
            else if (!packedPos && !unpackRgba)
                ls.i = bitsToF32(0x3C010204u);
            else if (packedPos && unpackRgba)
                ls.i = 16.0f;
            else
                ls.i = bitsToF32(0x3C000000u);
        }

        // 0x09a0 (multiply vertex color) / 0x0bb0 (replace with lit color): 4-dir + ambient.
        void runDirLighting(LocalState &ls, uint8_t *vuData, uint32_t top, uint32_t count, bool mulVertexColor)
        {
            const __m128 inv128 = _mm_set1_ps(0.0078125f);
            const __m128 zero = _mm_setzero_ps();

            const __m128 r0 = loadQ(vuData, 88u);
            const __m128 r1 = loadQ(vuData, 89u);
            const __m128 r2 = loadQ(vuData, 90u);
            const __m128 d0 = loadQ(vuData, 48u);
            const __m128 d1 = loadQ(vuData, 49u);
            const __m128 d2 = loadQ(vuData, 50u);

            const __m128 l0 = mat3Mul3(d0, d1, d2, r0);
            const __m128 l1 = mat3Mul3(d0, d1, d2, r1);
            const __m128 l2 = mat3Mul3(d0, d1, d2, r2);

            const __m128 c0 = _mm_mul_ps(loadQ(vuData, 52u), inv128);
            const __m128 c1 = _mm_mul_ps(loadQ(vuData, 53u), inv128);
            const __m128 c2 = _mm_mul_ps(loadQ(vuData, 54u), inv128);
            const __m128 c3 = _mm_mul_ps(loadQ(vuData, 55u), inv128);
            const __m128 amb = _mm_mul_ps(loadQ(vuData, 60u), inv128);

            const uint32_t groups = (count + 3u) / 4u;
            if (!kernelHleDiffEnabled() && (top + 114u + groups * 4u) <= 0x400u)
            {
                alignas(16) float l0a[4], l1a[4], l2a[4], c0a[4], c1a[4], c2a[4], c3a[4], amba[4];
                _mm_store_ps(l0a, l0);
                _mm_store_ps(l1a, l1);
                _mm_store_ps(l2a, l2);
                _mm_store_ps(c0a, c0);
                _mm_store_ps(c1a, c1);
                _mm_store_ps(c2a, c2);
                _mm_store_ps(c3a, c3);
                _mm_store_ps(amba, amb);
                const __m128 l0x = _mm_set1_ps(l0a[0]), l0y = _mm_set1_ps(l0a[1]), l0z = _mm_set1_ps(l0a[2]), l0w = _mm_set1_ps(l0a[3]);
                const __m128 l1x = _mm_set1_ps(l1a[0]), l1y = _mm_set1_ps(l1a[1]), l1z = _mm_set1_ps(l1a[2]), l1w = _mm_set1_ps(l1a[3]);
                const __m128 l2x = _mm_set1_ps(l2a[0]), l2y = _mm_set1_ps(l2a[1]), l2z = _mm_set1_ps(l2a[2]), l2w = _mm_set1_ps(l2a[3]);

                for (uint32_t g = 0u; g < groups; ++g)
                {
                    const uint32_t base = g * 4u;
                    __m128 nx = loadQ(vuData, top + 114u + base + 0u);
                    __m128 ny = loadQ(vuData, top + 114u + base + 1u);
                    __m128 nz = loadQ(vuData, top + 114u + base + 2u);
                    __m128 nw = loadQ(vuData, top + 114u + base + 3u);
                    _MM_TRANSPOSE4_PS(nx, ny, nz, nw);

                    const __m128 d0v = _mm_max_ps(_mm_add_ps(_mm_add_ps(_mm_mul_ps(nx, l0x), _mm_mul_ps(ny, l1x)), _mm_mul_ps(nz, l2x)), zero);
                    const __m128 d1v = _mm_max_ps(_mm_add_ps(_mm_add_ps(_mm_mul_ps(nx, l0y), _mm_mul_ps(ny, l1y)), _mm_mul_ps(nz, l2y)), zero);
                    const __m128 d2v = _mm_max_ps(_mm_add_ps(_mm_add_ps(_mm_mul_ps(nx, l0z), _mm_mul_ps(ny, l1z)), _mm_mul_ps(nz, l2z)), zero);
                    const __m128 d3v = _mm_max_ps(_mm_add_ps(_mm_add_ps(_mm_mul_ps(nx, l0w), _mm_mul_ps(ny, l1w)), _mm_mul_ps(nz, l2w)), zero);

                    __m128 litR = _mm_add_ps(_mm_add_ps(_mm_mul_ps(d0v, _mm_set1_ps(c0a[0])), _mm_mul_ps(d1v, _mm_set1_ps(c1a[0]))),
                                             _mm_add_ps(_mm_mul_ps(d2v, _mm_set1_ps(c2a[0])), _mm_add_ps(_mm_mul_ps(d3v, _mm_set1_ps(c3a[0])), _mm_set1_ps(amba[0]))));
                    __m128 litG = _mm_add_ps(_mm_add_ps(_mm_mul_ps(d0v, _mm_set1_ps(c0a[1])), _mm_mul_ps(d1v, _mm_set1_ps(c1a[1]))),
                                             _mm_add_ps(_mm_mul_ps(d2v, _mm_set1_ps(c2a[1])), _mm_add_ps(_mm_mul_ps(d3v, _mm_set1_ps(c3a[1])), _mm_set1_ps(amba[1]))));
                    __m128 litB = _mm_add_ps(_mm_add_ps(_mm_mul_ps(d0v, _mm_set1_ps(c0a[2])), _mm_mul_ps(d1v, _mm_set1_ps(c1a[2]))),
                                             _mm_add_ps(_mm_mul_ps(d2v, _mm_set1_ps(c2a[2])), _mm_add_ps(_mm_mul_ps(d3v, _mm_set1_ps(c3a[2])), _mm_set1_ps(amba[2]))));
                    __m128 litA = _mm_add_ps(_mm_add_ps(_mm_mul_ps(d0v, _mm_set1_ps(c0a[3])), _mm_mul_ps(d1v, _mm_set1_ps(c1a[3]))),
                                             _mm_add_ps(_mm_mul_ps(d2v, _mm_set1_ps(c2a[3])), _mm_add_ps(_mm_mul_ps(d3v, _mm_set1_ps(c3a[3])), _mm_set1_ps(amba[3]))));
                    _MM_TRANSPOSE4_PS(litR, litG, litB, litA);

                    __m128 outCols[4] = {litR, litG, litB, litA};
                    for (uint32_t j = 0u; j < 4u; ++j)
                    {
                        const uint32_t idx = base + j;
                        if (mulVertexColor)
                            outCols[j] = _mm_mul_ps(loadQ(vuData, top + 58u + idx), outCols[j]);
                        storeQ(vuData, top + 58u + idx, outCols[j]);
                    }
                }
            }
            else
            {
                for (uint32_t g = 0u; g < groups; ++g)
                {
                    const uint32_t base = g * 4u;
                    for (uint32_t j = 0u; j < 4u; ++j)
                    {
                        const uint32_t idx = base + j;
                        const __m128 n = loadQ(vuData, top + 114u + idx);
                        const __m128 dots = _mm_max_ps(mat3Mul3(l0, l1, l2, n), zero);
                        const __m128 diff = mat4Mul4(c0, c1, c2, c3, dots);
                        __m128 lit = _mm_add_ps(diff, amb);
                        if (mulVertexColor)
                        {
                            const __m128 vcol = loadQ(vuData, top + 58u + idx);
                            lit = _mm_mul_ps(vcol, lit);
                        }
                        storeQ(vuData, top + 58u + idx, lit);
                    }
                }
            }
            ls.vf[5] = l0;
            ls.vf[6] = l1;
            ls.vf[7] = l2;
            ls.vf[8] = amb;
            ls.vf[9] = c0;
            ls.vf[10] = c1;
            ls.vf[11] = c2;
            ls.vf[12] = c3;
            ls.i = 0.0078125f;
            ls.vi[8] = s16(static_cast<uint32_t>(static_cast<int32_t>(count) - static_cast<int32_t>(groups * 4u)));
            ls.vi[9] = s16(top + 2u + groups * 4u);
        }

        // 0x0da0: dynamic point light with inverse-world transform q92..95 & IEEE bit-hack rsqrt/sqrt.
        void runPointLight0da0(LocalState &ls, uint8_t *vuData, uint32_t top, uint32_t count)
        {
            const __m128 pWorld = loadQ(vuData, 45u);
            const __m128 m0 = loadQ(vuData, 92u);
            const __m128 m1 = loadQ(vuData, 93u);
            const __m128 m2 = loadQ(vuData, 94u);
            const __m128 m3 = loadQ(vuData, 95u);
            const __m128 lightPos = mat4Mul3PlusW(m0, m1, m2, m3, pWorld);

            const __m128 inv128 = _mm_set1_ps(0.0078125f);
            __m128 vf10 = _mm_mul_ps(loadQ(vuData, 46u), inv128);
            const __m128 vf11Raw = loadQ(vuData, 47u);
            alignas(16) float f11[4];
            _mm_store_ps(f11, vf11Raw);
            const float invRadius = vuDiv1Over(f11[0]);
            const float radiusSq = f11[0] * f11[0];
            const __m128 scaleY = _mm_set1_ps(f11[1]);
            const __m128 vf10Scaled = _mm_mul_ps(vf10, scaleY);
            const __m128 vf30 = _mm_mul_ps(vf10Scaled, _mm_set1_ps(invRadius));

            const __m128 cSqrtOff = _mm_set1_ps(bitsToF32(0x4DFDD917u));
            const __m128 cInvSqrtOff = _mm_set1_ps(bitsToF32(0x4EBE6B85u));
            const __m128 cNegHalf = _mm_set1_ps(-0.5f);
            const __m128 cPosHalf = _mm_set1_ps(0.5f);

            const uint32_t groups = (count + 3u) / 4u;
            for (uint32_t g = 0u; g < groups; ++g)
            {
                const uint32_t base = g * 4u;
                __m128 d[4];
                alignas(16) float r2Arr[4];
                uint32_t inRangeMask = 0u;
                for (uint32_t j = 0u; j < 4u; ++j)
                {
                    const __m128 pos = loadQ(vuData, top + 2u + base + j);
                    d[j] = _mm_sub_ps(lightPos, pos);
                    alignas(16) float dv[4];
                    _mm_store_ps(dv, _mm_mul_ps(d[j], d[j]));
                    const float r2 = (dv[0] + dv[1]) + dv[2];
                    r2Arr[j] = r2;
                    // SUBx.xyzw vf00, vf29, vf11.x -> negative sign bits in FMAND 0xF0
                    // Bit 7 = x, bit 6 = y, bit 5 = z, bit 4 = w
                    if ((f32ToBits(r2 - radiusSq) & 0x80000000u) != 0u)
                    {
                        inRangeMask |= (0x80u >> j);
                    }
                }
                if (inRangeMask == 0u)
                {
                    continue;
                }

                const __m128 r2Vec = _mm_load_ps(r2Arr);
                const __m128 r2AsFloat = _mm_cvtepi32_ps(_mm_castps_si128(r2Vec));
                const __m128 invSqrtBitsF = _mm_add_ps(_mm_mul_ps(r2AsFloat, cNegHalf), cInvSqrtOff);
                const __m128 sqrtBitsF = _mm_add_ps(_mm_mul_ps(r2AsFloat, cPosHalf), cSqrtOff);
                const __m128 invSqrtVec = _mm_castsi128_ps(_mm_cvttps_epi32(invSqrtBitsF));
                const __m128 sqrtVec = _mm_castsi128_ps(_mm_cvttps_epi32(sqrtBitsF));

                alignas(16) float invSqrtArr[4];
                alignas(16) float sqrtArr[4];
                _mm_store_ps(invSqrtArr, invSqrtVec);
                _mm_store_ps(sqrtArr, sqrtVec);

                for (uint32_t j = 0u; j < 4u; ++j)
                {
                    float ndotl = 0.0f;
                    if ((inRangeMask & (0x80u >> j)) != 0u)
                    {
                        const __m128 dNorm = _mm_mul_ps(d[j], _mm_set1_ps(invSqrtArr[j]));
                        const __m128 norm = loadQ(vuData, top + 114u + base + j);
                        alignas(16) float prod[4];
                        _mm_store_ps(prod, _mm_mul_ps(dNorm, norm));
                        ndotl = (prod[0] + prod[1]) + prod[2];
                        if (ndotl < 0.0f)
                            ndotl = 0.0f;
                    }
                    const __m128 attenCol = _mm_sub_ps(vf10Scaled, _mm_mul_ps(vf30, _mm_set1_ps(sqrtArr[j])));
                    const __m128 curCol = loadQ(vuData, top + 58u + base + j);
                    const __m128 outCol = _mm_add_ps(curCol, _mm_mul_ps(attenCol, _mm_set1_ps(ndotl)));
                    storeQ_xyz(vuData, top + 58u + base + j, outCol);
                }
            }
            ls.q = invRadius;
            ls.i = 0.5f;
            ls.vi[8] = s16(static_cast<uint32_t>(static_cast<int32_t>(count) - static_cast<int32_t>(groups * 4u)));
            ls.vi[9] = s16(top + 2u + groups * 4u);
        }

        // 0x2270: Spherical reflection environment-map UV generator -> writes top+170.. and q98=(0.5,0.5,0,0).
        void runEnvMap2270(LocalState &ls, uint8_t *vuData, uint32_t top, uint32_t count)
        {
            const __m128 m0 = loadQ(vuData, 88u);
            const __m128 m1 = loadQ(vuData, 89u);
            const __m128 m2 = loadQ(vuData, 90u);
            const __m128 m3 = loadQ(vuData, 91u);

            const __m128 half = _mm_set1_ps(0.5f);
            const __m128 q16h = _mm_mul_ps(loadQ(vuData, 16u), half);
            const __m128 q17h = _mm_mul_ps(loadQ(vuData, 17u), half);
            alignas(16) float f16[4], f17[4];
            _mm_store_ps(f16, q16h);
            _mm_store_ps(f17, q17h);

            const __m128 p0 = _mm_set_ps(0.0f, 0.0f, f17[0], f16[0]);
            const __m128 p1 = _mm_set_ps(0.0f, 0.0f, f17[1], f16[1]);
            const __m128 p2 = _mm_set_ps(0.0f, 0.0f, f17[2], f16[2]);

            // Store (0.5, 0.5, 0.0, 0.0) into q98
            storeQ(vuData, 98u, _mm_set_ps(0.0f, 0.0f, 0.5f, 0.5f));

            // Software-pipelined loop at 0x2490..0x24a8 writes count+1 entries via SQI.xyz starting at top+170.
            // Only indices 0..count-1 are read by the subsequent vertex kernel, but writing count+1 matches
            // memory side-effects identically.
            const uint32_t outCount = count + 1u;
            float lastQ = ls.q;
            auto dot3Sse = [](__m128 a, __m128 b) noexcept -> float
            {
                const __m128 prod = _mm_mul_ps(a, b);
                const __m128 y = _mm_shuffle_ps(prod, prod, _MM_SHUFFLE(1, 1, 1, 1));
                const __m128 z = _mm_shuffle_ps(prod, prod, _MM_SHUFFLE(2, 2, 2, 2));
                return _mm_cvtss_f32(_mm_add_ss(_mm_add_ss(prod, y), z));
            };
            for (uint32_t k = 0u; k < outCount; ++k)
            {
                const __m128 pos = loadQ(vuData, top + 2u + k);
                const __m128 norm = loadQ(vuData, top + 114u + k);

                const __m128 vp = mat4Mul3PlusW(m0, m1, m2, m3, pos);
                const __m128 vn = mat4Mul4(m0, m1, m2, m3, norm);

                const float r2 = dot3Sse(vp, vp);
                const float invLen = vuRsqrt1Over(r2);
                lastQ = invLen;

                const __m128 vDir = _mm_mul_ps(vp, _mm_set1_ps(invLen));
                const float dot = dot3Sse(vDir, vn);
                const float twoDot = dot + dot;
                const __m128 refl = _mm_sub_ps(_mm_mul_ps(vn, _mm_set1_ps(twoDot)), vDir);

                const __m128 uv = mat3Mul3(p0, p1, p2, refl);
                storeQ_xyz(vuData, top + 170u + k, uv);
            }
            ls.q = lastQ;
            ls.i = 0.5f;
            ls.vi[8] = -1;
            ls.vi[11] = s16(top + 170u + outCount);
        }

        struct DirectRingBuffer
        {
            static constexpr uint32_t kMaxVerts = 64u;
            bool active = false;
            bool gpuMode = false;
            uint32_t ringA = 0u;
            uint32_t top = 0u;
            uint32_t count = 0u;
            bool modulateColor = false;
            msae_gs::DirectTriStripHeader hdr{};
            msae_gs::DirectStripVertex verts[kMaxVerts];
            msae_gs::GpuVu1ChunkHeader gpuHdr{};
            msae_gs::GpuVu1RawVertex gpuVerts[kMaxVerts];
            uint32_t adcWords[kMaxVerts];
        };

        bool checkDirectEligibleTag(const Vu1HleLegContext &ctx,
                                    const uint8_t *vuData,
                                    uint32_t top,
                                    uint32_t count,
                                    msae_gs::DirectTriStripHeader &outHdr)
        {
            if (ctx.directTriStrip == nullptr || count < 3u || count > DirectRingBuffer::kMaxVerts)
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
            if (tagNloop == count && tagEop && tagFlg == 0u && tagNreg == 3u &&
                r0 == 0x02u && r1 == 0x01u && (r2 == 0x04u || r2 == 0x05u) && primOk)
            {
                outHdr.vertexCount = count;
                outHdr.primReg = tagPrim;
                outHdr.pre = tagPre ? 1u : 0u;
                outHdr.isXyzf2 = (r2 == 0x04u) ? 1u : 0u;
                return true;
            }
            return false;
        }

        // 0x10d0 (prelit integer RGBA) & 0x1208 (float RGBA * q97 -> clamp[0,255] -> FTOI0)
        // When directBuf != nullptr && directBuf->active && !materializeFallback, emits directly into
        // directBuf->verts (avoiding VU1 ring RAM writes). On fallback (clipper bailout or directTriStrip
        // returning false), materializeFallback=true repacks VU1 data RAM identically using directBuf->adcWords.
        void runVertexKernel(LocalState &ls,
                             uint8_t *vuData,
                             uint32_t top,
                             uint32_t count,
                             bool modulateColor,
                             DirectRingBuffer *directBuf = nullptr,
                             bool materializeFallback = false)
        {
            const bool writeDirect = (directBuf != nullptr && directBuf->active && !materializeFallback);
            const uint32_t ringA = materializeFallback
                                       ? (directBuf->ringA & 0x3FFu)
                                       : (readU16(vuData, 32u, 0u) & 0x3FFu);
            if (writeDirect)
            {
                directBuf->ringA = ringA;
                directBuf->top = top;
                directBuf->count = count;
                directBuf->modulateColor = modulateColor;
            }
            const __m128 c0 = clampFltMax(ls.vf[1]);
            const __m128 c1 = clampFltMax(ls.vf[2]);
            const __m128 c2 = clampFltMax(ls.vf[3]);
            const __m128 c3 = clampFltMax(ls.vf[4]);
            const __m128 g28 = loadQ(vuData, 28u);
            const __m128 g97 = loadQ(vuData, 97u);
            const __m128 g98 = loadQ(vuData, 98u);
            const __m128 immFtoi4 = _mm_set1_ps(16.0f);
            const __m128 immFtoi12 = _mm_set1_ps(4096.0f);
            const __m128 fogMax = _mm_set1_ps(0.99609375f);
            const __m128 colMax = _mm_set1_ps(255.0f);
            const __m128 zero = _mm_setzero_ps();
            const __m128 ones = _mm_set1_ps(1.0f);
            const __m128i xyzLaneMask = _mm_set_epi32(0, -1, -1, -1);

            const __m128 g28z = _mm_shuffle_ps(g28, g28, 0xAA);
            const __m128 g28w = _mm_shuffle_ps(g28, g28, 0xFF);

            const float vf11W = vuFastNorm(_mm_cvtss_f32(_mm_shuffle_ps(ls.vf[11], ls.vf[11], 0xFF)));
            const __m128 stZAndW = _mm_set_ps(vf11W, 1.0f, 0.0f, 0.0f);

            int32_t lastPosW = 0;
            int32_t lastAdcWord = 0;
            uint32_t k = 0u;
            if (!kernelHleDiffEnabled() && writeDirect && !materializeFallback && (top + 170u + count) <= 0x400u && count >= 9u)
            {
                alignas(16) float c0a[4], c1a[4], c2a[4], c3a[4], g98a[4], g28a[4];
                _mm_store_ps(c0a, c0);
                _mm_store_ps(c1a, c1);
                _mm_store_ps(c2a, c2);
                _mm_store_ps(c3a, c3);
                _mm_store_ps(g98a, g98);
                _mm_store_ps(g28a, g28);
                const __m128 fltHi4 = _mm_castsi128_ps(_mm_set1_epi32(0x7F7FFFFFu));
                const __m128 fltLo4 = _mm_castsi128_ps(_mm_set1_epi32(static_cast<int>(0xFF7FFFFFu)));
#if defined(__AVX2__)
                const __m256 c0x = _mm256_set1_ps(c0a[0]), c0y = _mm256_set1_ps(c0a[1]), c0z = _mm256_set1_ps(c0a[2]), c0w = _mm256_set1_ps(c0a[3]);
                const __m256 c1x = _mm256_set1_ps(c1a[0]), c1y = _mm256_set1_ps(c1a[1]), c1z = _mm256_set1_ps(c1a[2]), c1w = _mm256_set1_ps(c1a[3]);
                const __m256 c2x = _mm256_set1_ps(c2a[0]), c2y = _mm256_set1_ps(c2a[1]), c2z = _mm256_set1_ps(c2a[2]), c2w = _mm256_set1_ps(c2a[3]);
                const __m256 c3x = _mm256_set1_ps(c3a[0]), c3y = _mm256_set1_ps(c3a[1]), c3z = _mm256_set1_ps(c3a[2]), c3w = _mm256_set1_ps(c3a[3]);
                const __m256 fltHi8 = _mm256_set_m128(fltHi4, fltHi4);
                const __m256 fltLo8 = _mm256_set_m128(fltLo4, fltLo4);
                const __m256 ones8 = _mm256_set1_ps(1.0f);
                const __m256 zero8 = _mm256_setzero_ps();
                const __m256 imm16_8 = _mm256_set1_ps(16.0f);
                const __m256 imm4096_8 = _mm256_set1_ps(4096.0f);
                const __m256 fogMax8 = _mm256_set1_ps(0.99609375f);
                const __m256 colMax8 = _mm256_set1_ps(255.0f);
                const __m256 g97_8 = _mm256_set_m128(g97, g97);
                const __m256 g98x8 = _mm256_set1_ps(g98a[0]);
                const __m256 g98y8 = _mm256_set1_ps(g98a[1]);
                const __m256 g28z8 = _mm256_set1_ps(g28a[2]);
                const __m256 g28w8 = _mm256_set1_ps(g28a[3]);
                const __m256i signMask8 = _mm256_set1_epi32(static_cast<int>(0x80000000u));
                const __m256i fltMaxBits8 = _mm256_set1_epi32(0x7F7FFFFFu);
                const __m256i mask16_8 = _mm256_set1_epi32(0xFFFF);

                for (; k + 8u < count; k += 8u)
                {
                    __m128 p0 = loadQ(vuData, top + 2u + k + 0u);
                    __m128 p1 = loadQ(vuData, top + 2u + k + 1u);
                    __m128 p2 = loadQ(vuData, top + 2u + k + 2u);
                    __m128 p3 = loadQ(vuData, top + 2u + k + 3u);
                    _MM_TRANSPOSE4_PS(p0, p1, p2, p3);
                    __m128 p4 = loadQ(vuData, top + 2u + k + 4u);
                    __m128 p5 = loadQ(vuData, top + 2u + k + 5u);
                    __m128 p6 = loadQ(vuData, top + 2u + k + 6u);
                    __m128 p7 = loadQ(vuData, top + 2u + k + 7u);
                    _MM_TRANSPOSE4_PS(p4, p5, p6, p7);

                    const __m256 px = _mm256_min_ps(_mm256_max_ps(_mm256_set_m128(p4, p0), fltLo8), fltHi8);
                    const __m256 py = _mm256_min_ps(_mm256_max_ps(_mm256_set_m128(p5, p1), fltLo8), fltHi8);
                    const __m256 pz = _mm256_min_ps(_mm256_max_ps(_mm256_set_m128(p6, p2), fltLo8), fltHi8);
                    const __m256i pwRaw = _mm256_castps_si256(_mm256_set_m128(p7, p3));

                    const __m256 clipX = _mm256_add_ps(_mm256_add_ps(_mm256_mul_ps(c0x, px), _mm256_mul_ps(c1x, py)),
                                                       _mm256_add_ps(_mm256_mul_ps(c2x, pz), c3x));
                    const __m256 clipY = _mm256_add_ps(_mm256_add_ps(_mm256_mul_ps(c0y, px), _mm256_mul_ps(c1y, py)),
                                                       _mm256_add_ps(_mm256_mul_ps(c2y, pz), c3y));
                    const __m256 clipZ = _mm256_add_ps(_mm256_add_ps(_mm256_mul_ps(c0z, px), _mm256_mul_ps(c1z, py)),
                                                       _mm256_add_ps(_mm256_mul_ps(c2z, pz), c3z));
                    const __m256 clipW = _mm256_add_ps(_mm256_add_ps(_mm256_mul_ps(c0w, px), _mm256_mul_ps(c1w, py)),
                                                       _mm256_add_ps(_mm256_mul_ps(c2w, pz), c3w));

                    const __m256 wZero = _mm256_cmp_ps(clipW, zero8, _CMP_EQ_OQ);
                    const __m256i fallbackQ = _mm256_or_si256(_mm256_and_si256(_mm256_castps_si256(clipW), signMask8), fltMaxBits8);
                    const __m256 q8 = _mm256_blendv_ps(_mm256_div_ps(ones8, clipW), _mm256_castsi256_ps(fallbackQ), wZero);

                    const __m256i ix8 = _mm256_cvttps_epi32(_mm256_mul_ps(_mm256_mul_ps(clipX, q8), imm16_8));
                    const __m256i iy8 = _mm256_cvttps_epi32(_mm256_mul_ps(_mm256_mul_ps(clipY, q8), imm16_8));
                    const __m256i iz8 = _mm256_cvttps_epi32(_mm256_mul_ps(_mm256_mul_ps(clipZ, q8), imm16_8));

                    const __m128 uv0 = loadQ(vuData, top + 170u + k + 0u);
                    const __m128 uv1 = loadQ(vuData, top + 170u + k + 1u);
                    const __m128 uv2 = loadQ(vuData, top + 170u + k + 2u);
                    const __m128 uv3 = loadQ(vuData, top + 170u + k + 3u);
                    const __m128 uv4 = loadQ(vuData, top + 170u + k + 4u);
                    const __m128 uv5 = loadQ(vuData, top + 170u + k + 5u);
                    const __m128 uv6 = loadQ(vuData, top + 170u + k + 6u);
                    const __m128 uv7 = loadQ(vuData, top + 170u + k + 7u);
                    const __m128 uv01 = _mm_movelh_ps(uv0, uv1);
                    const __m128 uv23 = _mm_movelh_ps(uv2, uv3);
                    const __m128 uv45 = _mm_movelh_ps(uv4, uv5);
                    const __m128 uv67 = _mm_movelh_ps(uv6, uv7);
                    const __m256 u8 = _mm256_set_m128(_mm_shuffle_ps(uv45, uv67, 0x88), _mm_shuffle_ps(uv01, uv23, 0x88));
                    const __m256 v8 = _mm256_set_m128(_mm_shuffle_ps(uv45, uv67, 0xDD), _mm_shuffle_ps(uv01, uv23, 0xDD));
                    const __m256 s8 = _mm256_mul_ps(_mm256_add_ps(u8, g98x8), q8);
                    const __m256 t8 = _mm256_mul_ps(_mm256_add_ps(v8, g98y8), q8);

                    const __m256 wf8 = _mm256_sub_ps(clipW, g28w8);
                    const __m256 fogScaled8 = _mm256_min_ps(_mm256_max_ps(_mm256_mul_ps(wf8, g28z8), zero8), fogMax8);
                    const __m256i fog12_8 = _mm256_cvttps_epi32(_mm256_mul_ps(fogScaled8, imm4096_8));
                    const __m256i posW16 = _mm256_srai_epi32(_mm256_slli_epi32(pwRaw, 16), 16);
                    __m256i adcWords8 = _mm256_srai_epi32(_mm256_slli_epi32(_mm256_or_si256(fog12_8, posW16), 16), 16);
                    if (modulateColor)
                        adcWords8 = _mm256_and_si256(adcWords8, mask16_8);

                    alignas(32) int32_t ixArr[8], iyArr[8];
                    alignas(32) uint32_t izArr[8], adcArr[8];
                    alignas(32) float sArr[8], tArr[8], qArr[8];
                    alignas(32) uint32_t rgbaOutArr[8][4];
                    _mm256_store_si256(reinterpret_cast<__m256i *>(ixArr), _mm256_and_si256(ix8, mask16_8));
                    _mm256_store_si256(reinterpret_cast<__m256i *>(iyArr), _mm256_and_si256(iy8, mask16_8));
                    _mm256_store_si256(reinterpret_cast<__m256i *>(izArr), iz8);
                    _mm256_store_si256(reinterpret_cast<__m256i *>(adcArr), adcWords8);
                    _mm256_store_ps(sArr, s8);
                    _mm256_store_ps(tArr, t8);
                    _mm256_store_ps(qArr, q8);

                    if (modulateColor)
                    {
                        for (uint32_t p = 0u; p < 4u; ++p)
                        {
                            const __m256 cIn = _mm256_loadu_ps(reinterpret_cast<const float *>(vuData + (top + 58u + k + p * 2u) * 16u));
                            const __m256 scaled = _mm256_min_ps(_mm256_max_ps(_mm256_mul_ps(cIn, g97_8), zero8), colMax8);
                            _mm256_storeu_si256(reinterpret_cast<__m256i *>(rgbaOutArr[p * 2u]), _mm256_cvttps_epi32(scaled));
                        }
                    }

                    for (uint32_t j = 0u; j < 8u; ++j)
                    {
                        uint32_t *colSrc = rgbaOutArr[j];
                        alignas(16) uint32_t rawCol[4];
                        if (!modulateColor)
                        {
                            _mm_store_si128(reinterpret_cast<__m128i *>(rawCol),
                                            _mm_castps_si128(loadQ(vuData, top + 58u + k + j)));
                            colSrc = rawCol;
                        }
                        msae_gs::DirectStripVertex &dv = directBuf->verts[k + j];
                        dv.x = static_cast<float>(static_cast<uint16_t>(ixArr[j])) * (1.0f / 16.0f);
                        dv.y = static_cast<float>(static_cast<uint16_t>(iyArr[j])) * (1.0f / 16.0f);
                        dv.z = (directBuf->hdr.isXyzf2 != 0u) ? ((izArr[j] >> 4u) & 0xFFFFFFu) : izArr[j];
                        dv.s = sArr[j];
                        dv.t = tArr[j];
                        dv.q = qArr[j];
                        dv.r = static_cast<uint8_t>(colSrc[0] & 0xFFu);
                        dv.g = static_cast<uint8_t>(colSrc[1] & 0xFFu);
                        dv.b = static_cast<uint8_t>(colSrc[2] & 0xFFu);
                        dv.a = static_cast<uint8_t>(colSrc[3] & 0xFFu);
                        const uint32_t wBits = adcArr[j];
                        dv.fog = static_cast<uint8_t>((wBits >> 4u) & 0xFFu);
                        dv.adc = static_cast<uint8_t>((wBits >> 15u) & 1u);
                        dv.pad = 0u;
                        directBuf->adcWords[k + j] = wBits;
                    }
                }
#else
                const __m128 c0x = _mm_set1_ps(c0a[0]), c0y = _mm_set1_ps(c0a[1]), c0z = _mm_set1_ps(c0a[2]), c0w = _mm_set1_ps(c0a[3]);
                const __m128 c1x = _mm_set1_ps(c1a[0]), c1y = _mm_set1_ps(c1a[1]), c1z = _mm_set1_ps(c1a[2]), c1w = _mm_set1_ps(c1a[3]);
                const __m128 c2x = _mm_set1_ps(c2a[0]), c2y = _mm_set1_ps(c2a[1]), c2z = _mm_set1_ps(c2a[2]), c2w = _mm_set1_ps(c2a[3]);
                const __m128 c3x = _mm_set1_ps(c3a[0]), c3y = _mm_set1_ps(c3a[1]), c3z = _mm_set1_ps(c3a[2]), c3w = _mm_set1_ps(c3a[3]);
                const __m128 g98x4 = _mm_set1_ps(g98a[0]);
                const __m128 g98y4 = _mm_set1_ps(g98a[1]);
                const __m128 g28z4 = _mm_set1_ps(g28a[2]);
                const __m128 g28w4 = _mm_set1_ps(g28a[3]);
                for (; k + 4u < count; k += 4u)
                {
                    __m128 p0 = loadQ(vuData, top + 2u + k + 0u);
                    __m128 p1 = loadQ(vuData, top + 2u + k + 1u);
                    __m128 p2 = loadQ(vuData, top + 2u + k + 2u);
                    __m128 p3 = loadQ(vuData, top + 2u + k + 3u);
                    _MM_TRANSPOSE4_PS(p0, p1, p2, p3);
                    const __m128 px = _mm_min_ps(_mm_max_ps(p0, fltLo4), fltHi4);
                    const __m128 py = _mm_min_ps(_mm_max_ps(p1, fltLo4), fltHi4);
                    const __m128 pz = _mm_min_ps(_mm_max_ps(p2, fltLo4), fltHi4);

                    const __m128 clipX = _mm_add_ps(_mm_add_ps(_mm_mul_ps(c0x, px), _mm_mul_ps(c1x, py)), _mm_add_ps(_mm_mul_ps(c2x, pz), c3x));
                    const __m128 clipY = _mm_add_ps(_mm_add_ps(_mm_mul_ps(c0y, px), _mm_mul_ps(c1y, py)), _mm_add_ps(_mm_mul_ps(c2y, pz), c3y));
                    const __m128 clipZ = _mm_add_ps(_mm_add_ps(_mm_mul_ps(c0z, px), _mm_mul_ps(c1z, py)), _mm_add_ps(_mm_mul_ps(c2z, pz), c3z));
                    const __m128 clipW = _mm_add_ps(_mm_add_ps(_mm_mul_ps(c0w, px), _mm_mul_ps(c1w, py)), _mm_add_ps(_mm_mul_ps(c2w, pz), c3w));
                    const __m128 q4 = _mm_div_ps(ones, clipW);

                    const __m128i ix4 = _mm_cvttps_epi32(_mm_mul_ps(_mm_mul_ps(clipX, q4), immFtoi4));
                    const __m128i iy4 = _mm_cvttps_epi32(_mm_mul_ps(_mm_mul_ps(clipY, q4), immFtoi4));
                    const __m128i iz4 = _mm_cvttps_epi32(_mm_mul_ps(_mm_mul_ps(clipZ, q4), immFtoi4));

                    const __m128 uv01 = _mm_movelh_ps(loadQ(vuData, top + 170u + k + 0u), loadQ(vuData, top + 170u + k + 1u));
                    const __m128 uv23 = _mm_movelh_ps(loadQ(vuData, top + 170u + k + 2u), loadQ(vuData, top + 170u + k + 3u));
                    const __m128 s4 = _mm_mul_ps(_mm_add_ps(_mm_shuffle_ps(uv01, uv23, 0x88), g98x4), q4);
                    const __m128 t4 = _mm_mul_ps(_mm_add_ps(_mm_shuffle_ps(uv01, uv23, 0xDD), g98y4), q4);
                    const __m128 wf4 = _mm_sub_ps(clipW, g28w4);
                    const __m128i fog4 = _mm_cvttps_epi32(_mm_mul_ps(_mm_min_ps(_mm_max_ps(_mm_mul_ps(wf4, g28z4), zero), fogMax), immFtoi12));

                    alignas(16) int32_t ixArr[4], iyArr[4];
                    alignas(16) uint32_t izArr[4], fogArr[4];
                    alignas(16) float sArr[4], tArr[4], qArr[4], wArr[4];
                    _mm_store_si128(reinterpret_cast<__m128i *>(ixArr), ix4);
                    _mm_store_si128(reinterpret_cast<__m128i *>(iyArr), iy4);
                    _mm_store_si128(reinterpret_cast<__m128i *>(izArr), iz4);
                    _mm_store_si128(reinterpret_cast<__m128i *>(fogArr), fog4);
                    _mm_store_ps(sArr, s4);
                    _mm_store_ps(tArr, t4);
                    _mm_store_ps(qArr, q4);
                    _mm_store_ps(wArr, clipW);

                    for (uint32_t j = 0u; j < 4u; ++j)
                    {
                        const float qv = (wArr[j] == 0.0f) ? vuDiv1Over(wArr[j]) : qArr[j];
                        const __m128 colIn = loadQ(vuData, top + 58u + k + j);
                        __m128 rgbaOut = colIn;
                        if (modulateColor)
                        {
                            const __m128 scaled = _mm_min_ps(_mm_max_ps(_mm_mul_ps(colIn, g97), zero), colMax);
                            rgbaOut = _mm_castsi128_ps(_mm_cvttps_epi32(scaled));
                        }
                        alignas(16) uint32_t rgbaArr[4];
                        _mm_store_si128(reinterpret_cast<__m128i *>(rgbaArr), _mm_castps_si128(rgbaOut));
                        const int32_t posW = s16(readU16(vuData, top + 2u + k + j, 3u));
                        uint32_t wBits = static_cast<uint32_t>(s16(fogArr[j] | static_cast<uint32_t>(posW)));
                        if (modulateColor)
                            wBits &= 0xFFFFu;

                        msae_gs::DirectStripVertex &dv = directBuf->verts[k + j];
                        dv.x = static_cast<float>(static_cast<uint16_t>(ixArr[j] & 0xFFFF)) * (1.0f / 16.0f);
                        dv.y = static_cast<float>(static_cast<uint16_t>(iyArr[j] & 0xFFFF)) * (1.0f / 16.0f);
                        dv.z = (directBuf->hdr.isXyzf2 != 0u) ? ((izArr[j] >> 4u) & 0xFFFFFFu) : izArr[j];
                        dv.s = sArr[j];
                        dv.t = tArr[j];
                        dv.q = qv;
                        dv.r = static_cast<uint8_t>(rgbaArr[0] & 0xFFu);
                        dv.g = static_cast<uint8_t>(rgbaArr[1] & 0xFFu);
                        dv.b = static_cast<uint8_t>(rgbaArr[2] & 0xFFu);
                        dv.a = static_cast<uint8_t>(rgbaArr[3] & 0xFFu);
                        dv.fog = static_cast<uint8_t>((wBits >> 4u) & 0xFFu);
                        dv.adc = static_cast<uint8_t>((wBits >> 15u) & 1u);
                        dv.pad = 0u;
                        directBuf->adcWords[k + j] = wBits;
                    }
                }
#endif
            }
            for (; k < count; ++k)
            {
                const __m128 pos = loadQ(vuData, top + 2u + k);
                const __m128 uv = loadQ(vuData, top + 170u + k);
                const __m128 colIn = loadQ(vuData, top + 58u + k);

                const __m128 px = clampFltMax(_mm_shuffle_ps(pos, pos, 0x00));
                const __m128 py = clampFltMax(_mm_shuffle_ps(pos, pos, 0x55));
                const __m128 pz = clampFltMax(_mm_shuffle_ps(pos, pos, 0xAA));

                __m128 clipV;
                if (k == 0u)
                {
                    __m128 a = _mm_mul_ps(c3, ones);
                    a = _mm_add_ps(_mm_mul_ps(c0, px), a);
                    a = _mm_add_ps(_mm_mul_ps(c1, py), a);
                    clipV = _mm_add_ps(_mm_mul_ps(c2, pz), a);
                }
                else
                {
                    __m128 a = _mm_mul_ps(c0, px);
                    a = _mm_add_ps(_mm_mul_ps(c1, py), a);
                    a = _mm_add_ps(_mm_mul_ps(c2, pz), a);
                    clipV = _mm_add_ps(_mm_mul_ps(c3, ones), a);
                }

                const __m128 wVec = _mm_shuffle_ps(clipV, clipV, 0xFF);
                const float w = _mm_cvtss_f32(wVec);
                const float qVal = vuDiv1Over(w);
                const __m128 qVec = _mm_set1_ps(qVal);

                const __m128 stSrc = _mm_add_ps(uv, g98);
                const __m128 stq = _mm_mul_ps(_mm_shuffle_ps(stSrc, stZAndW, _MM_SHUFFLE(3, 2, 1, 0)), qVec);

                __m128 rgbaOut = colIn;
                if (modulateColor)
                {
                    const __m128 scaled = _mm_min_ps(_mm_max_ps(_mm_mul_ps(colIn, g97), zero), colMax);
                    rgbaOut = _mm_castsi128_ps(_mm_cvttps_epi32(scaled));
                }

                const __m128 ndc = _mm_mul_ps(clipV, qVec);
                const __m128i xyzI = _mm_cvttps_epi32(_mm_mul_ps(ndc, immFtoi4));

                uint32_t wLaneBits = 0u;
                if (materializeFallback && directBuf != nullptr && !directBuf->gpuMode)
                {
                    wLaneBits = directBuf->adcWords[k];
                }
                else
                {
                    const __m128 wf = _mm_sub_ss(wVec, g28w);
                    const __m128 fogScaled = _mm_min_ss(_mm_max_ss(_mm_mul_ss(wf, g28z), zero), fogMax);
                    const int32_t fog12 = _mm_cvtsi128_si32(_mm_cvttps_epi32(_mm_mul_ss(fogScaled, immFtoi12)));

                    const int32_t posW = s16(readU16(vuData, top + 2u + k, 3u));
                    const uint32_t overrideAdc15 = (materializeFallback && directBuf != nullptr)
                                                       ? (directBuf->adcWords[k] & 0x8000u)
                                                       : 0u;
                    const int32_t adcWord = s16(static_cast<uint32_t>(fog12 | posW) | overrideAdc15);
                    lastPosW = posW;
                    lastAdcWord = adcWord;

                    // In 0x1208, loop vertices k < count-1 overwrite w via ISW.w (zero-extended 16-bit),
                    // while the final vertex uses MFIR.w + SQ.w (sign-extended 32-bit).
                    // In 0x10d0, all vertices use MFIR.w + SQ.w (sign-extended 32-bit).
                    wLaneBits = static_cast<uint32_t>(adcWord);
                    if (modulateColor && (k + 1u < count))
                    {
                        wLaneBits = static_cast<uint32_t>(adcWord) & 0xFFFFu;
                    }
                }

                if (writeDirect)
                {
                    alignas(16) float stqArr[4];
                    alignas(16) uint32_t rgbaArr[4];
                    alignas(16) uint32_t xyzArr[4];
                    _mm_store_ps(stqArr, stq);
                    _mm_store_si128(reinterpret_cast<__m128i *>(rgbaArr), _mm_castps_si128(rgbaOut));
                    _mm_store_si128(reinterpret_cast<__m128i *>(xyzArr), xyzI);

                    msae_gs::DirectStripVertex &dv = directBuf->verts[k];
                    const uint16_t vx = static_cast<uint16_t>(xyzArr[0] & 0xFFFFu);
                    const uint16_t vy = static_cast<uint16_t>(xyzArr[1] & 0xFFFFu);
                    dv.x = static_cast<float>(vx) * (1.0f / 16.0f);
                    dv.y = static_cast<float>(vy) * (1.0f / 16.0f);
                    dv.z = (directBuf->hdr.isXyzf2 != 0u)
                               ? ((xyzArr[2] >> 4u) & 0xFFFFFFu)
                               : xyzArr[2];
                    dv.s = stqArr[0];
                    dv.t = stqArr[1];
                    dv.q = stqArr[2];
                    dv.r = static_cast<uint8_t>(rgbaArr[0] & 0xFFu);
                    dv.g = static_cast<uint8_t>(rgbaArr[1] & 0xFFu);
                    dv.b = static_cast<uint8_t>(rgbaArr[2] & 0xFFu);
                    dv.a = static_cast<uint8_t>(rgbaArr[3] & 0xFFu);
                    dv.fog = static_cast<uint8_t>((wLaneBits >> 4u) & 0xFFu);
                    dv.adc = static_cast<uint8_t>((wLaneBits >> 15u) & 1u);
                    dv.pad = 0u;
                    directBuf->adcWords[k] = wLaneBits;
                }
                else
                {
                    const __m128i xyzOut = _mm_or_si128(
                        _mm_and_si128(xyzI, xyzLaneMask),
                        _mm_slli_si128(_mm_cvtsi32_si128(static_cast<int32_t>(wLaneBits)), 12));

                    const uint32_t outBase = ringA + 1u + 3u * k;
                    storeQ(vuData, outBase + 0u, stq);
                    storeQ(vuData, outBase + 1u, rgbaOut);
                    storeQ(vuData, outBase + 2u, _mm_castsi128_ps(xyzOut));
                }
                if (!materializeFallback)
                {
                    ls.q = qVal;
                }
            }
            if (!writeDirect)
            {
                storeQ(vuData, ringA, loadQ(vuData, top + 1u));
            }
            if (!materializeFallback)
            {
                ls.i = modulateColor ? 255.0f : 0.99609375f;
                ls.vi[8] = s16(top + 4u + count);
                ls.vi[9] = s16(top + 4u + count);
                ls.vi[10] = s16(ringA + 1u + 3u * count);
                ls.vi[11] = lastPosW;
                ls.vi[12] = lastAdcWord;
                ls.vi[13] = s16(ringA);
            }
        }

        // 0x1368: Secondary guard-band clip/ADC annotator.
        // Returns false if a triangle triggers the polygon clipper at 0x1590
        // (committing exact register state at pc=0x1590 when !diff so JIT finishes cleanly).
        bool runSecondaryClip1368(LocalState &ls, Vu1HleLegContext &ctx, uint32_t top,
                                  int32_t clipperTargetVi14, int32_t returnAddrVi15,
                                  DirectRingBuffer *directBuf = nullptr)
        {
            uint8_t *vuData = ctx.vuData;
            const bool directMode = (directBuf != nullptr && directBuf->active);
            const uint32_t ringA = directMode ? directBuf->ringA : 0u;
            const uint32_t directCount = directMode ? directBuf->count : 0u;

            auto readRingAdc = [&](int32_t qAddr) -> uint16_t
            {
                if (directMode)
                {
                    const int32_t rel = qAddr - static_cast<int32_t>(ringA + 3u);
                    if (rel >= 0 && (rel % 3) == 0)
                    {
                        const uint32_t idx = static_cast<uint32_t>(rel / 3);
                        if (idx < directCount)
                            return static_cast<uint16_t>(directBuf->adcWords[idx] & 0xFFFFu);
                    }
                }
                return readU16(vuData, static_cast<uint32_t>(qAddr), 3u);
            };

            auto writeRingAdc = [&](int32_t qAddr, uint16_t val)
            {
                if (directMode)
                {
                    const int32_t rel = qAddr - static_cast<int32_t>(ringA + 3u);
                    if (rel >= 0 && (rel % 3) == 0)
                    {
                        const uint32_t idx = static_cast<uint32_t>(rel / 3);
                        if (idx < directCount)
                        {
                            directBuf->adcWords[idx] = (directBuf->adcWords[idx] & ~0xFFFFu) | static_cast<uint32_t>(val);
                            const uint8_t adcBit = static_cast<uint8_t>((val >> 15u) & 1u);
                            if (directBuf->gpuMode)
                                directBuf->gpuVerts[idx].adc = adcBit;
                            else
                                directBuf->verts[idx].adc = adcBit;
                            return;
                        }
                    }
                }
                writeU16(vuData, static_cast<uint32_t>(qAddr), 3u, val);
            };

            int32_t cVi07 = s16(readU16(vuData, 32u, 0u));
            int32_t cVi03 = static_cast<int32_t>(top);
            int32_t cVi04 = 0x7FFF;
            int32_t cVi10 = s16(readU16(vuData, top + 1u, 0u));
            cVi07 = s16(static_cast<uint32_t>(cVi07 + 3));
            cVi03 = s16(static_cast<uint32_t>(cVi03 + 2));
            int32_t cVi02 = s16(readRingAdc(cVi07));
            cVi10 &= cVi04;
            cVi04 = s16(static_cast<uint32_t>(cVi04 + 1)); // 0x8000 (-32768)

            __m128 cvf13 = loadQ(vuData, static_cast<uint32_t>(cVi03));
            cVi03 = s16(static_cast<uint32_t>(cVi03 + 1));
            const __m128 cvf5 = loadQ(vuData, 80u);
            const __m128 cvf6 = loadQ(vuData, 81u);
            const __m128 cvf7 = loadQ(vuData, 82u);
            const __m128 cvf8 = loadQ(vuData, 83u);

            cVi02 = s16(static_cast<uint32_t>(cVi02 | cVi04));
            writeRingAdc(cVi07, static_cast<uint16_t>(cVi02));
            cVi02 = s16(readRingAdc(cVi07 + 3));

            __m128 cvf14 = mat4Mul3PlusW(cvf5, cvf6, cvf7, cvf8, cvf13);

            const __m128 cvf9 = loadQ(vuData, 84u);
            const __m128 cvf10 = loadQ(vuData, 85u);
            const __m128 cvf11 = loadQ(vuData, 86u);
            const __m128 cvf12 = loadQ(vuData, 87u);

            cVi02 = s16(static_cast<uint32_t>(cVi02 | cVi04));
            writeRingAdc(cVi07 + 3, static_cast<uint16_t>(cVi02));

            cvf13 = loadQ(vuData, static_cast<uint32_t>(cVi03));
            cVi03 = s16(static_cast<uint32_t>(cVi03 + 1));
            __m128 cvf17 = loadQ(vuData, static_cast<uint32_t>(cVi03 - 2));
            cVi02 = s16(readRingAdc(cVi07));
            cVi10 = s16(static_cast<uint32_t>(cVi10 + cVi03));

            __m128 cvf15 = _mm_setzero_ps();
            __m128 cvf16 = _mm_setzero_ps();
            __m128 cvf18 = _mm_setzero_ps();
            __m128 cvf19 = _mm_setzero_ps();
            __m128 cvf20 = _mm_setzero_ps();
            int32_t cVi05 = ls.vi[5];

            do
            {
                alignas(16) float f14[4];
                _mm_store_ps(f14, cvf14);
                clipStep(ls.clip, cvf14, f14[3]);
                cVi07 = s16(static_cast<uint32_t>(cVi07 + 3));

                cvf15 = loadQ(vuData, static_cast<uint32_t>(cVi03 - 4));
                cvf16 = loadQ(vuData, static_cast<uint32_t>(cVi03 - 3));
                const bool takeClipBranch = (cVi02 >= 0);

                cvf14 = mat4Mul3PlusW(cvf5, cvf6, cvf7, cvf8, cvf13);
                cvf13 = loadQ(vuData, static_cast<uint32_t>(cVi03));
                cVi03 = s16(static_cast<uint32_t>(cVi03 + 1));

                if (takeClipBranch)
                {
                    if ((ls.clip & 0x03FFFFu) == 0u)
                    {
                        ls.vi[1] = 0;
                    }
                    else if (((ls.clip | 0xFFEFBEu) == 0xFFFFFFu) ||
                             ((ls.clip | 0xFFDF7Du) == 0xFFFFFFu) ||
                             ((ls.clip | 0xFFBEFBu) == 0xFFFFFFu) ||
                             ((ls.clip | 0xFF7DF7u) == 0xFFFFFFu) ||
                             ((ls.clip | 0xFEFBEFu) == 0xFFFFFFu) ||
                             ((ls.clip | 0xFDF7DFu) == 0xFFFFFFu))
                    {
                        ls.vi[1] = 1;
                        cVi05 = s16(static_cast<uint32_t>(cVi02 | cVi04));
                        writeRingAdc(cVi07 - 3, static_cast<uint16_t>(cVi05));
                    }
                    else
                    {
                        cvf18 = mat4Mul3PlusW(cvf9, cvf10, cvf11, cvf12, cvf15);
                        cvf19 = mat4Mul3PlusW(cvf9, cvf10, cvf11, cvf12, cvf16);
                        cvf20 = mat4Mul3PlusW(cvf9, cvf10, cvf11, cvf12, cvf17);
                        const __m128 next15 = mat4Mul3PlusW(cvf5, cvf6, cvf7, cvf8, cvf16);
                        {
                            alignas(16) float f18[4], f19[4], f20[4];
                            _mm_store_ps(f18, cvf18);
                            _mm_store_ps(f19, cvf19);
                            _mm_store_ps(f20, cvf20);
                            clipStep(ls.clip, cvf18, f18[3]);
                            clipStep(ls.clip, cvf19, f19[3]);
                            clipStep(ls.clip, cvf20, f20[3]);
                        }
                        cvf15 = next15;
                        cvf16 = mat4Mul3PlusW(cvf5, cvf6, cvf7, cvf8, cvf17);
                        ls.vi[1] = ((ls.clip & 0x03FFFFu) != 0u) ? 1 : 0;
                        if (ls.vi[1] != 0)
                        {
                            if (directMode)
                            {
                                runVertexKernel(ls, vuData, directBuf->top, directBuf->count,
                                                directBuf->modulateColor, directBuf, /*materializeFallback=*/true);
                                directBuf->active = false;
                            }
                            if (!kernelHleDiffEnabled())
                            {
                                ls.vf[5] = cvf5;
                                ls.vf[6] = cvf6;
                                ls.vf[7] = cvf7;
                                ls.vf[8] = cvf8;
                                ls.vf[9] = cvf9;
                                ls.vf[10] = cvf10;
                                ls.vf[11] = cvf11;
                                ls.vf[12] = cvf12;
                                ls.vf[13] = cvf13;
                                ls.vf[14] = cvf14;
                                ls.vf[15] = cvf15;
                                ls.vf[16] = cvf16;
                                ls.vf[17] = cvf17;
                                ls.vf[18] = cvf18;
                                ls.vf[19] = cvf19;
                                ls.vf[20] = cvf20;
                                ls.vi[2] = cVi02;
                                ls.vi[3] = cVi03;
                                ls.vi[4] = cVi04;
                                ls.vi[5] = cVi05;
                                ls.vi[7] = cVi07;
                                ls.vi[10] = cVi10;
                                ls.vi[14] = clipperTargetVi14;
                                ls.vi[15] = returnAddrVi15;
                                storeLocalState(ls, ctx.state);
                                ctx.state->pc = 0x1590u;
                            }
                            return false;
                        }
                        cvf17 = loadQ(vuData, static_cast<uint32_t>(cVi03 - 2));
                        {
                            alignas(16) float f15[4], f16[4];
                            _mm_store_ps(f15, cvf15);
                            _mm_store_ps(f16, cvf16);
                            clipStep(ls.clip, cvf15, f15[3]);
                            clipStep(ls.clip, cvf16, f16[3]);
                        }
                        if (cVi03 == cVi10)
                        {
                            cVi02 = s16(readRingAdc(cVi07));
                            break;
                        }
                        cVi02 = s16(readRingAdc(cVi07));
                        continue;
                    }
                }

                cvf17 = loadQ(vuData, static_cast<uint32_t>(cVi03 - 2));
                cVi02 = s16(readRingAdc(cVi07));
            } while (cVi03 != cVi10);

            ls.vi[2] = cVi02;
            ls.vi[3] = cVi03;
            ls.vi[4] = cVi04;
            ls.vi[5] = cVi05;
            ls.vi[7] = cVi07;
            ls.vi[10] = cVi10;
            return true;
        }

        // 0x3120: Kick header block (q96.y), swap q32.x <-> q32.y (16-bit ISW), kick ringA (or Direct VBO).
        void runXgkickSwap3120(LocalState &ls, Vu1HleLegContext &ctx, int32_t returnVi15,
                               DirectRingBuffer *directBuf = nullptr)
        {
            uint8_t *vuData = ctx.vuData;
            const uint16_t hdrQ = readU16(vuData, 96u, 1u);
            const uint16_t rawRingA = readU16(vuData, 32u, 0u);
            const uint16_t rawRingB = readU16(vuData, 32u, 1u);

            ctx.xgkick(ctx.xgkickUser, hdrQ & 0x3FFu);
            writeU16(vuData, 32u, 1u, rawRingA);
            writeU16(vuData, 32u, 0u, rawRingB);

            const bool directMode = (directBuf != nullptr && directBuf->active);
            const bool submitted =
                (directMode && directBuf->gpuMode && ctx.gpuVu1Chunk != nullptr)
                    ? ctx.gpuVu1Chunk(ctx.xgkickUser, &directBuf->gpuHdr, directBuf->gpuVerts)
                    : (directMode && !directBuf->gpuMode && ctx.directTriStrip != nullptr &&
                       ctx.directTriStrip(ctx.xgkickUser, &directBuf->hdr, directBuf->verts));
            if (!submitted)
            {
                if (directBuf != nullptr && directBuf->active)
                {
                    runVertexKernel(ls, vuData, directBuf->top, directBuf->count,
                                    directBuf->modulateColor, directBuf, /*materializeFallback=*/true);
                    directBuf->active = false;
                    directBuf->gpuMode = false;
                }
                ctx.xgkick(ctx.xgkickUser, rawRingA & 0x3FFu);
            }

            ls.vi[1] = s16(hdrQ);
            ls.vi[2] = s16(rawRingA);
            ls.vi[3] = s16(rawRingB);
            ls.vi[15] = returnVi15;
        }

        inline uint32_t packSnorm3x10(float nx, float ny, float nz) noexcept
        {
            const float lenSq = nx * nx + ny * ny + nz * nz;
            if (!std::isfinite(lenSq) || lenSq < 1e-8f)
            {
                nx = 0.0f;
                ny = 1.0f;
                nz = 0.0f;
            }
            else
            {
                const float invLen = 1.0f / std::sqrt(lenSq);
                nx *= invLen;
                ny *= invLen;
                nz *= invLen;
            }
            auto q10 = [](float v) noexcept -> uint32_t
            {
                const int32_t iv = std::clamp(static_cast<int32_t>(std::lround(v * 511.0f)), -511, 511);
                return static_cast<uint32_t>(iv) & 0x3FFu;
            };
            return q10(nx) | (q10(ny) << 10u) | (q10(nz) << 20u);
        }

        inline void computeWorldCamPosFromMvAndModel(const uint8_t *vuData,
                                                     const float model[16],
                                                     float outCamWorld[3]) noexcept
        {
            alignas(16) float c0[4], c1[4], c2[4], c3[4];
            _mm_store_ps(c0, loadQ(vuData, 88u));
            _mm_store_ps(c1, loadQ(vuData, 89u));
            _mm_store_ps(c2, loadQ(vuData, 90u));
            _mm_store_ps(c3, loadQ(vuData, 91u));

            // Solve M * localCam + c3 = 0 => localCam = -M^-1 * c3 (columns of M are c0, c1, c2).
            const float a00 = c0[0], a01 = c1[0], a02 = c2[0];
            const float a10 = c0[1], a11 = c1[1], a12 = c2[1];
            const float a20 = c0[2], a21 = c1[2], a22 = c2[2];

            const float k00 = a11 * a22 - a12 * a21;
            const float k01 = a02 * a21 - a01 * a22;
            const float k02 = a01 * a12 - a02 * a11;
            const float k10 = a12 * a20 - a10 * a22;
            const float k11 = a00 * a22 - a02 * a20;
            const float k12 = a02 * a10 - a00 * a12;
            const float k20 = a10 * a21 - a11 * a20;
            const float k21 = a01 * a20 - a00 * a21;
            const float k22 = a00 * a11 - a01 * a10;

            const float det = a00 * k00 + a01 * k10 + a02 * k20;
            float lx = 0.0f, ly = 0.0f, lz = 0.0f;
            if (std::isfinite(det) && std::fabs(det) > 1e-6f)
            {
                const float invDet = -1.0f / det;
                lx = (k00 * c3[0] + k01 * c3[1] + k02 * c3[2]) * invDet;
                ly = (k10 * c3[0] + k11 * c3[1] + k12 * c3[2]) * invDet;
                lz = (k20 * c3[0] + k21 * c3[1] + k22 * c3[2]) * invDet;
            }
            else
            {
                lx = -(a00 * c3[0] + a10 * c3[1] + a20 * c3[2]);
                ly = -(a01 * c3[0] + a11 * c3[1] + a21 * c3[2]);
                lz = -(a02 * c3[0] + a12 * c3[1] + a22 * c3[2]);
            }

            outCamWorld[0] = model[0] * lx + model[4] * ly + model[8] * lz + model[12];
            outCamWorld[1] = model[1] * lx + model[5] * ly + model[9] * lz + model[13];
            outCamWorld[2] = model[2] * lx + model[6] * ly + model[10] * lz + model[14];
        }

        void prepareGpuVu1VehiclePass(LocalState &ls,
                                      Vu1HleLegContext &ctx,
                                      uint32_t top,
                                      uint32_t count,
                                      bool modulateColor,
                                      bool isEnvMapPass,
                                      DirectRingBuffer &directBuf)
        {
            uint8_t *vuData = ctx.vuData;
            const uint32_t ringA = readU16(vuData, 32u, 0u) & 0x3FFu;
            directBuf.gpuMode = true;
            directBuf.ringA = ringA;
            directBuf.top = top;
            directBuf.count = count;
            directBuf.modulateColor = modulateColor;

            const __m128 c0 = clampFltMax(ls.vf[1]);
            const __m128 c1 = clampFltMax(ls.vf[2]);
            const __m128 c2 = clampFltMax(ls.vf[3]);
            const __m128 c3 = clampFltMax(ls.vf[4]);
            const __m128 g28 = loadQ(vuData, 28u);
            const __m128 g97 = loadQ(vuData, 97u);
            const __m128 g98 = loadQ(vuData, 98u);

            alignas(16) float g98a[4], g28a[4];
            _mm_store_ps(g98a, g98);
            _mm_store_ps(g28a, g28);

            directBuf.gpuHdr.vertexCount = count;
            directBuf.gpuHdr.primReg = directBuf.hdr.primReg;
            directBuf.gpuHdr.pre = directBuf.hdr.pre;
            directBuf.gpuHdr.isXyzf2 = directBuf.hdr.isXyzf2;
            _mm_storeu_ps(&directBuf.gpuHdr.mvp[0], c0);
            _mm_storeu_ps(&directBuf.gpuHdr.mvp[4], c1);
            _mm_storeu_ps(&directBuf.gpuHdr.mvp[8], c2);
            _mm_storeu_ps(&directBuf.gpuHdr.mvp[12], c3);
            directBuf.gpuHdr.uvBiasX = g98a[0];
            directBuf.gpuHdr.uvBiasY = g98a[1];
            directBuf.gpuHdr.fogScale = g28a[2];
            directBuf.gpuHdr.fogBias = g28a[3];
            directBuf.gpuHdr.shadowFlags = 0u;
            directBuf.gpuHdr.camWorldPos[0] = 0.0f;
            directBuf.gpuHdr.camWorldPos[1] = 0.0f;
            directBuf.gpuHdr.camWorldPos[2] = 0.0f;
            if (t_hasVehShadowMatrices)
            {
                std::memcpy(directBuf.gpuHdr.model, t_vehModel, sizeof(directBuf.gpuHdr.model));
                std::memcpy(directBuf.gpuHdr.vp, t_vehVp, sizeof(directBuf.gpuHdr.vp));
                directBuf.gpuHdr.shadowFlags = 0x05u; // vehicle caster + valid VP
                if (isEnvMapPass)
                {
                    directBuf.gpuHdr.shadowFlags |= 0x08u; // vehicle envmap reflection pass
                    computeWorldCamPosFromMvAndModel(vuData, t_vehModel, directBuf.gpuHdr.camWorldPos);
                }
            }

            const __m128 colMax = _mm_set1_ps(255.0f);
            const __m128 zero = _mm_setzero_ps();
            const __m128i rgbaByteMask = _mm_set1_epi32(0xFF);
            for (uint32_t k = 0u; k < count; ++k)
            {
                const __m128 posV = clampFltMax(loadQ(vuData, top + 2u + k));
                const __m128 uvV = loadQ(vuData, top + 170u + k);
                __m128i rgbaI = _mm_castps_si128(loadQ(vuData, top + 58u + k));
                if (modulateColor)
                {
                    const __m128 scaled = _mm_min_ps(_mm_max_ps(_mm_mul_ps(_mm_castsi128_ps(rgbaI), g97), zero), colMax);
                    rgbaI = _mm_cvttps_epi32(scaled);
                }
                rgbaI = _mm_and_si128(rgbaI, rgbaByteMask);
                const __m128i p16 = _mm_packs_epi32(rgbaI, rgbaI);
                const uint32_t packedRgba = static_cast<uint32_t>(_mm_cvtsi128_si32(_mm_packus_epi16(p16, p16)));

                const uint16_t rawPosW = readU16(vuData, top + 2u + k, 3u);
                directBuf.adcWords[k] = static_cast<uint32_t>(rawPosW);
                msae_gs::GpuVu1RawVertex &gv = directBuf.gpuVerts[k];
                static_assert(offsetof(msae_gs::GpuVu1RawVertex, u) == offsetof(msae_gs::GpuVu1RawVertex, px) + 12u,
                              "GpuVu1RawVertex px..u layout");
                _mm_storeu_ps(&gv.px, posV);
                _mm_storel_pi(reinterpret_cast<__m64 *>(&gv.u), uvV);
                std::memcpy(&gv.r, &packedRgba, sizeof(packedRgba));
                gv.adc = static_cast<uint8_t>((rawPosW >> 15u) & 1u);
                gv.pad0 = 0u;
                gv.pad1 = 0u;
                if (isEnvMapPass)
                {
                    alignas(16) float nf[4];
                    _mm_store_ps(nf, loadQ(vuData, top + 114u + k));
                    gv.packedNormal = packSnorm3x10(nf[0], nf[1], nf[2]);
                }
                else
                {
                    gv.packedNormal = 0u;
                }
            }

            // Compute trailing registers from last vertex (k = count - 1) so Pass 2 / exit match 1:1.
            const __m128 lastPos = clampFltMax(loadQ(vuData, top + 2u + (count - 1u)));
            const __m128 lastClipV = mat4Mul3PlusW(c0, c1, c2, c3, lastPos);
            const __m128 lastWVec = _mm_shuffle_ps(lastClipV, lastClipV, 0xFF);
            const float lastW = _mm_cvtss_f32(lastWVec);
            const __m128 g28z = _mm_shuffle_ps(g28, g28, 0xAA);
            const __m128 g28w = _mm_shuffle_ps(g28, g28, 0xFF);
            const __m128 wf = _mm_sub_ss(lastWVec, g28w);
            const __m128 fogScaled = _mm_min_ss(_mm_max_ss(_mm_mul_ss(wf, g28z), zero), _mm_set1_ps(0.99609375f));
            const int32_t fog12 = _mm_cvtsi128_si32(_mm_cvttps_epi32(_mm_mul_ss(fogScaled, _mm_set1_ps(4096.0f))));
            const int32_t lastPw = s16(readU16(vuData, top + 2u + (count - 1u), 3u));
            const int32_t lastAdc = s16(static_cast<uint32_t>(fog12 | lastPw));

            ls.q = vuDiv1Over(lastW);
            ls.i = modulateColor ? 255.0f : 0.99609375f;
            ls.vi[8] = s16(top + 4u + count);
            ls.vi[9] = s16(top + 4u + count);
            ls.vi[10] = s16(ringA + 1u + 3u * count);
            ls.vi[11] = lastPw;
            ls.vi[12] = lastAdc;
            ls.vi[13] = s16(ringA);
        }

        void setupPass1Globals(LocalState &ls, uint8_t *vuData)
        {
            ls.vf[13] = loadQ(vuData, 61u);
            ls.vf[5] = loadQ(vuData, 65u);
            ls.vi[2] = 62;
            writeU16(vuData, 96u, 1u, 62u);
            storeQ(vuData, 97u, ls.vf[13]);
            storeQ(vuData, 98u, ls.vf[5]);
            ls.vi[5] = 1;
        }

        void setupPass2Globals(LocalState &ls, uint8_t *vuData, uint32_t top)
        {
            ls.vi[6] = static_cast<int32_t>(top);
            ls.vi[7] = s16(readU16(vuData, top + 1u, 0u)) & 0x7FFF;
            ls.vi[4] = 0x7FFF;
            ls.vf[13] = loadQ(vuData, 72u);
            ls.vf[5] = loadQ(vuData, 73u);
            ls.vi[2] = 69;
            writeU16(vuData, 96u, 1u, 69u);
            storeQ(vuData, 97u, ls.vf[13]);
            storeQ(vuData, 98u, ls.vf[5]);
        }

        // 0x0098..0x0478: 32px-wide vertical strip rect/sprite emitter (reached from 0x24c0 when vi04 & 0x20).
        // Supports both untextured (vi04 & 0x40 == 0 -> 0x0290) and textured (vi04 & 0x40 != 0 -> 0x0480).
        bool runSpriteStrip0098(LocalState &ls, Vu1HleLegContext &ctx, uint32_t top)
        {
            uint8_t *vuData = ctx.vuData;
            const int32_t vi04 = ls.vi[4];

            ls.vi[14] = 0x13;
            ls.vi[1] = static_cast<int32_t>(top);
            ls.vi[8] = s16(readU16(vuData, static_cast<uint32_t>(ls.vi[1]), 0u));
            ls.vi[3] = 2;
            ls.vi[2] = ls.vi[3] & vi04;
            ls.vi[5] = 0x7FFF;
            ls.vi[8] &= ls.vi[5];
            if (ls.vi[2] != 0)
            {
                ls.vi[1] = s16(static_cast<uint32_t>(ls.vi[1] + 1 + ls.vi[8]));
            }

            ls.vi[3] = 0x40;
            ls.vi[2] = ls.vi[3] & vi04;
            int32_t vi11 = ls.vi[1];

            auto ftoi4Vec = [](__m128 v) -> __m128
            {
                return _mm_castsi128_ps(_mm_cvttps_epi32(_mm_mul_ps(v, _mm_set1_ps(16.0f))));
            };
            auto ftoi4XyKeepZw = [](__m128 v) -> __m128
            {
                const __m128i conv = _mm_cvttps_epi32(_mm_mul_ps(v, _mm_set1_ps(16.0f)));
                const __m128i mask = _mm_set_epi32(0, 0, -1, -1);
                return _mm_castsi128_ps(_mm_or_si128(
                    _mm_and_si128(conv, mask),
                    _mm_andnot_si128(mask, _mm_castps_si128(v))));
            };
            auto macZeroX = [](float v) -> bool
            {
                uint32_t bits = 0u;
                std::memcpy(&bits, &v, sizeof(bits));
                return (bits & 0x7FFFFFFFu) == 0u;
            };
            auto macSignX = [](float v) -> bool
            {
                uint32_t bits = 0u;
                std::memcpy(&bits, &v, sizeof(bits));
                return (bits & 0x80000000u) != 0u;
            };

            constexpr int kMaxStrips = 128;

            if (ls.vi[2] == 0)
            {
                // 0x0110..0x0288: untextured 32px vertical strips (RGBAQ + XYZ2)
                alignas(16) float f8[4], f9[4];
                const __m128 vf8 = loadQ(vuData, static_cast<uint32_t>(vi11));
                vi11 = s16(static_cast<uint32_t>(vi11 + 1));
                const __m128 vf9 = loadQ(vuData, static_cast<uint32_t>(vi11));
                vi11 = s16(static_cast<uint32_t>(vi11 + 1));
                _mm_store_ps(f8, vf8);
                _mm_store_ps(f9, vf9);

                // Sanity check to prevent runaway loops on invalid/synthetic test data
                if (!std::isfinite(f8[0]) || !std::isfinite(f8[3]) || !std::isfinite(f9[0]))
                    return false;
                if (f9[0] > f8[3] + 32.0f * static_cast<float>(kMaxStrips))
                    return false;

                int32_t vi10 = s16(readU16(vuData, 32u, 0u));
                const int32_t vi5 = vi10;
                const __m128 vf10 = loadQ(vuData, 34u);
                const __m128 vf11 = loadQ(vuData, static_cast<uint32_t>(vi11 + 1));
                const __m128 vf12 = loadQ(vuData, 35u);

                float f14[4] = {f8[0], f8[1], f9[2], 0.0f};
                float f15[4] = {f8[3], f9[1], f9[2], 0.0f};
                const float initDiff = f8[0] - f8[3];

                storeQ(vuData, static_cast<uint32_t>(vi10++), vf10);
                storeQ(vuData, static_cast<uint32_t>(vi10++), vf11);
                storeQ(vuData, static_cast<uint32_t>(vi10++), vf12);

                int32_t vi6 = 0;
                const int32_t vi7 = static_cast<int32_t>(static_cast<int16_t>(0x8000u));
                int32_t vi1 = macZeroX(initDiff) ? 8 : 0;
                int32_t vi2 = ls.vi[2];
                int32_t outVi4 = vi04;

                bool enterLoop = true;
                if (vi1 == 0)
                {
                    const __m128 vf16 = ftoi4Vec(_mm_loadu_ps(f14));
                    const __m128 vf17 = ftoi4Vec(_mm_loadu_ps(f15));
                    vi6 = s16(static_cast<uint32_t>(vi6 + 2));
                    storeQ(vuData, static_cast<uint32_t>(vi10++), vf16);
                    storeQ(vuData, static_cast<uint32_t>(vi10++), vf17);
                    const float rem = f9[0] - f15[0];
                    vi1 = macZeroX(rem) ? 8 : 0;
                    if (vi1 != 0)
                        enterLoop = false;
                }

                if (enterLoop)
                {
                    outVi4 = 0x80;
                    f14[0] = f15[0];
                    float f18x = f15[0] + 32.0f;
                    vi6 = s16(static_cast<uint32_t>(vi6 + 2));
                    __m128 vf16 = ftoi4Vec(_mm_loadu_ps(f14));
                    for (int iter = 0; iter < kMaxStrips; ++iter)
                    {
                        f15[0] = (f18x < f9[0]) ? f18x : f9[0];
                        const float diff = f9[0] - f18x;
                        storeQ(vuData, static_cast<uint32_t>(vi10++), vf16);
                        const __m128 vf17 = ftoi4Vec(_mm_loadu_ps(f15));
                        vi1 = macZeroX(diff) ? 8 : 0;
                        vi2 = macSignX(diff) ? 0x80 : 0;
                        f14[0] = f15[0];
                        f18x = f15[0] + 32.0f;
                        storeQ(vuData, static_cast<uint32_t>(vi10++), vf17);
                        if (vi1 != 0)
                            break;
                        // 0x0240 is the delay slot of IBEQ vi2, vi0, 0x1f0: executes even when not taken.
                        vf16 = ftoi4Vec(_mm_loadu_ps(f14));
                        vi6 = s16(static_cast<uint32_t>(vi6 + 2));
                        if (vi2 != 0)
                            break;
                    }
                    ls.i = 32.0f;
                }

                vi6 = s16(static_cast<uint32_t>(vi6 | vi7));
                writeU16(vuData, static_cast<uint32_t>(vi5 + 2), 0u, static_cast<uint16_t>(vi6));
                const uint16_t oldY = readU16(vuData, 32u, 1u);
                writeU16(vuData, 32u, 1u, static_cast<uint16_t>(vi5));
                ctx.xgkick(ctx.xgkickUser, static_cast<uint32_t>(vi5) & 0x3FFu);
                writeU16(vuData, 32u, 0u, oldY);

                ls.vi[1] = vi1;
                ls.vi[2] = vi2;
                ls.vi[3] = 8;
                ls.vi[4] = outVi4;
                ls.vi[5] = vi5;
                ls.vi[6] = vi6;
                ls.vi[7] = s16(oldY);
                ls.vi[10] = s16(static_cast<uint32_t>(vi10));
                ls.vi[11] = vi11;
                storeLocalState(ls, ctx.state);
                ctx.state->pc = 0x0290u;
                ctx.cyclesExecuted = 90ull;
                return true;
            }
            else
            {
                // 0x0290..0x0478: textured 32px vertical strips (UV + XYZ2)
                alignas(16) float f8[4], f9[4], f10[4];
                const __m128 vf8 = loadQ(vuData, static_cast<uint32_t>(vi11));
                vi11 = s16(static_cast<uint32_t>(vi11 + 1));
                const __m128 vf9 = loadQ(vuData, static_cast<uint32_t>(vi11));
                vi11 = s16(static_cast<uint32_t>(vi11 + 1));
                const __m128 vf10 = loadQ(vuData, static_cast<uint32_t>(vi11));
                vi11 = s16(static_cast<uint32_t>(vi11 + 1));
                _mm_store_ps(f8, vf8);
                _mm_store_ps(f9, vf9);
                _mm_store_ps(f10, vf10);

                if (!std::isfinite(f8[0]) || !std::isfinite(f8[3]) || !std::isfinite(f9[0]))
                    return false;
                if (f9[0] > f8[3] + 32.0f * static_cast<float>(kMaxStrips))
                    return false;

                int32_t vi10 = s16(readU16(vuData, 32u, 0u));
                const int32_t vi5 = vi10;
                const __m128 vf11 = loadQ(vuData, 34u);
                const __m128 vf12 = loadQ(vuData, static_cast<uint32_t>(vi11));
                const __m128 vf13 = loadQ(vuData, 36u);

                const float dxTotal = f9[0] - f8[0];
                const float qVal = vuDiv1Over(dxTotal);
                const float initDiff = f8[0] - f8[3];
                const float du = f10[2] - f10[0];
                const float duPer32 = (du * qVal) * 32.0f;

                float f14[4] = {f8[0], f8[1], f9[2], 0.0f};
                float f15[4] = {f8[3], f9[1], f9[2], 0.0f};
                float f20[4] = {f10[0], f10[1], 0.0f, 0.0f};
                float f21[4] = {f9[3], f10[3], 0.0f, 0.0f};

                storeQ(vuData, static_cast<uint32_t>(vi10++), vf11);
                storeQ(vuData, static_cast<uint32_t>(vi10++), vf12);
                storeQ(vuData, static_cast<uint32_t>(vi10++), vf13);

                uint32_t f8zBits = 0u;
                std::memcpy(&f8zBits, &f8[2], sizeof(f8zBits));
                int32_t vi8 = s16(f8zBits & 0xFFFFu);
                int32_t vi6 = 0;
                const int32_t vi7 = static_cast<int32_t>(static_cast<int16_t>(0x8000u));
                int32_t vi1 = macZeroX(initDiff) ? 8 : 0;
                int32_t vi2 = ls.vi[2];
                int32_t outVi4 = vi04;

                bool enterLoop = true;
                if (vi1 == 0)
                {
                    const __m128 vf16 = ftoi4Vec(_mm_loadu_ps(f14));
                    const __m128 vf17 = ftoi4Vec(_mm_loadu_ps(f15));
                    const __m128 vf22 = ftoi4XyKeepZw(_mm_loadu_ps(f20));
                    const __m128 vf23 = ftoi4XyKeepZw(_mm_loadu_ps(f21));
                    vi6 = s16(static_cast<uint32_t>(vi6 + 2));
                    storeQ(vuData, static_cast<uint32_t>(vi10 + 0), vf22);
                    storeQ(vuData, static_cast<uint32_t>(vi10 + 1), vf16);
                    storeQ(vuData, static_cast<uint32_t>(vi10 + 2), vf23);
                    storeQ(vuData, static_cast<uint32_t>(vi10 + 3), vf17);
                    const float rem = f9[0] - f15[0];
                    vi1 = macZeroX(rem) ? 8 : 0;
                    vi10 = s16(static_cast<uint32_t>(vi10 + 4));
                    if (vi1 != 0)
                        enterLoop = false;
                }

                if (enterLoop)
                {
                    vi8 &= 1;
                    outVi4 = 0x80;
                    f14[0] = f15[0];
                    float f18x = f15[0] + 32.0f;
                    f20[0] = f21[0];
                    f21[0] = f21[0] + duPer32;
                    __m128 vf16 = ftoi4Vec(_mm_loadu_ps(f14));
                    __m128 vf22 = ftoi4XyKeepZw(_mm_loadu_ps(f20));
                    for (int iter = 0; iter < kMaxStrips; ++iter)
                    {
                        f15[0] = (f18x < f9[0]) ? f18x : f9[0];
                        vi6 = s16(static_cast<uint32_t>(vi6 + 2));
                        if (vi8 == 0)
                            f21[0] = (f21[0] < f10[2]) ? f21[0] : f10[2];
                        else
                            f21[0] = (f21[0] > f10[2]) ? f21[0] : f10[2];
                        const float diff = f9[0] - f18x;
                        storeQ(vuData, static_cast<uint32_t>(vi10 + 0), vf22);
                        storeQ(vuData, static_cast<uint32_t>(vi10 + 1), vf16);
                        const __m128 vf17 = ftoi4Vec(_mm_loadu_ps(f15));
                        const __m128 vf23 = ftoi4XyKeepZw(_mm_loadu_ps(f21));
                        vi1 = macZeroX(diff) ? 8 : 0;
                        vi2 = macSignX(diff) ? 0x80 : 0;
                        f14[0] = f15[0];
                        f18x = f15[0] + 32.0f;
                        f20[0] = f21[0];
                        storeQ(vuData, static_cast<uint32_t>(vi10 + 3), vf17);
                        storeQ(vuData, static_cast<uint32_t>(vi10 + 2), vf23);
                        f21[0] = f21[0] + duPer32;
                        if (vi1 != 0)
                            break;
                        vf16 = ftoi4Vec(_mm_loadu_ps(f14));
                        vf22 = ftoi4XyKeepZw(_mm_loadu_ps(f20));
                        vi10 = s16(static_cast<uint32_t>(vi10 + 4));
                        if (vi2 != 0)
                            break;
                    }
                }

                vi6 = s16(static_cast<uint32_t>(vi6 | vi7));
                writeU16(vuData, static_cast<uint32_t>(vi5 + 2), 0u, static_cast<uint16_t>(vi6));
                const uint16_t oldY = readU16(vuData, 32u, 1u);
                writeU16(vuData, 32u, 1u, static_cast<uint16_t>(vi5));
                ctx.xgkick(ctx.xgkickUser, static_cast<uint32_t>(vi5) & 0x3FFu);
                writeU16(vuData, 32u, 0u, oldY);

                ls.q = qVal;
                ls.i = 32.0f;
                ls.vi[1] = vi1;
                ls.vi[2] = vi2;
                ls.vi[3] = 8;
                ls.vi[4] = outVi4;
                ls.vi[5] = vi5;
                ls.vi[6] = vi6;
                ls.vi[7] = s16(oldY);
                ls.vi[8] = vi8;
                ls.vi[10] = s16(static_cast<uint32_t>(vi10));
                ls.vi[11] = vi11;
                storeLocalState(ls, ctx.state);
                ctx.state->pc = 0x0480u;
                ctx.cyclesExecuted = 120ull;
                return true;
            }
        }

        // 0x24c0: Vehicle setup loader -> matrix concat + inverse-world + UV init + mode dispatch
        // (and 0x0098 32px sprite-strip emitter when vi04 & 0x20).
        bool runLoaderLeg24c0(Vu1HleLegContext &ctx)
        {
            VU1State *st = ctx.state;
            uint8_t *vuData = ctx.vuData;

            const int32_t vi04 = s16(readU16(vuData, 65u, 2u));
            const bool isSpriteStrip = ((vi04 & 0x20) != 0);
            // 0x0098 relies on PS2 4-cycle FMAC flag latency; skip only during JIT-vs-HLE diffing.
            if (isSpriteStrip && kernelHleDiffEnabled())
                return false;

            int32_t vi09 = 0;
            uint32_t nextPc = 0u;
            int32_t finalVi03 = 0;
            if (!isSpriteStrip)
            {
                vi09 = s16(readU16(vuData, 65u, 3u));
                switch (vi09)
                {
                case 0:
                    nextPc = 0x2860u;
                    finalVi03 = 1;
                    break;
                case 1:
                    nextPc = 0x2928u;
                    finalVi03 = 2;
                    break;
                case 2:
                    nextPc = 0x2b40u;
                    finalVi03 = 3;
                    break;
                case 3:
                    nextPc = 0x2cb8u;
                    finalVi03 = 8;
                    break;
                case 8:
                    nextPc = 0x31b0u;
                    finalVi03 = 8;
                    break;
                default:
                    return false;
                }
            }

            LocalState ls;
            loadLocalState(ls, st);

            const uint32_t top = st->top & 0x3FFu;
            ls.vi[4] = vi04;
            ls.vi[1] = static_cast<int32_t>(top);
            ls.vi[8] = s16(readU16(vuData, top, 0u));
            ls.vi[3] = 2;
            ls.vi[2] = ls.vi[3] & vi04;
            ls.vi[3] = 32;
            ls.vi[14] = 0;

            if (ls.vi[2] != 0)
            {
                // 0x0000: GIF emit helper
                ls.vi[15] = 0x4a3;
                uint16_t dstBlock = readU16(vuData, 32u, 0u);
                const uint16_t kickBlock = dstBlock;
                storeQ(vuData, dstBlock, loadQ(vuData, static_cast<uint32_t>(ls.vi[1])));
                ls.vi[1] = s16(static_cast<uint32_t>(ls.vi[1] + 1));
                dstBlock = static_cast<uint16_t>(dstBlock + 1u);
                ls.vi[5] = 0x7FFF;
                ls.vi[8] &= ls.vi[5];
                ls.vi[6] = s16(kickBlock);
                do
                {
                    const __m128 q0 = loadQ(vuData, static_cast<uint32_t>(ls.vi[1]));
                    ls.vi[1] = s16(static_cast<uint32_t>(ls.vi[1] + 1));
                    ls.vi[8] = s16(static_cast<uint32_t>(ls.vi[8] - 2));
                    const __m128 q1 = loadQ(vuData, static_cast<uint32_t>(ls.vi[1]));
                    ls.vi[1] = s16(static_cast<uint32_t>(ls.vi[1] + 1));
                    storeQ(vuData, dstBlock, q0);
                    dstBlock = static_cast<uint16_t>(dstBlock + 1u);
                    storeQ(vuData, dstBlock, q1);
                    dstBlock = static_cast<uint16_t>(dstBlock + 1u);
                } while (ls.vi[8] > 0);
                const uint16_t oldY = readU16(vuData, 32u, 1u);
                ls.vi[8] = s16(oldY);
                ctx.xgkick(ctx.xgkickUser, kickBlock & 0x3FFu);
                writeU16(vuData, 32u, 1u, kickBlock);
                writeU16(vuData, 32u, 0u, oldY);
                ls.vi[2] = s16(dstBlock);
            }

            if (isSpriteStrip)
            {
                return runSpriteStrip0098(ls, ctx, top);
            }

            // 0x2518..0x2550 (bit 5 known clear)
            ls.vi[3] = 1;
            ls.vi[14] = 19;
            ls.vi[2] = ls.vi[3] & vi04;
            ls.vi[9] = vi09;
            ls.vi[15] = 0x4b2;

            const __m128 m12 = loadQ(vuData, 12u), m13 = loadQ(vuData, 13u), m14 = loadQ(vuData, 14u), m15 = loadQ(vuData, 15u);
            const __m128 m8 = loadQ(vuData, 8u), m9 = loadQ(vuData, 9u), m10 = loadQ(vuData, 10u), m11 = loadQ(vuData, 11u);
            const __m128 m16 = loadQ(vuData, 16u), m17 = loadQ(vuData, 17u), m18 = loadQ(vuData, 18u), m19 = loadQ(vuData, 19u);
            const __m128 m4 = loadQ(vuData, 4u), m5 = loadQ(vuData, 5u), m6 = loadQ(vuData, 6u), m7 = loadQ(vuData, 7u);

            _mm_storeu_ps(&t_vehVp[0], m4);
            _mm_storeu_ps(&t_vehVp[4], m5);
            _mm_storeu_ps(&t_vehVp[8], m6);
            _mm_storeu_ps(&t_vehVp[12], m7);

            if (ls.vi[2] != 0)
            {
                // 0x06a8: translation-only concat using q59
                const __m128 v20 = loadQ(vuData, 59u);
                _mm_storeu_ps(&t_vehModel[0], _mm_set_ps(0.0f, 0.0f, 0.0f, 1.0f));
                _mm_storeu_ps(&t_vehModel[4], _mm_set_ps(0.0f, 0.0f, 1.0f, 0.0f));
                _mm_storeu_ps(&t_vehModel[8], _mm_set_ps(0.0f, 1.0f, 0.0f, 0.0f));
                _mm_storeu_ps(&t_vehModel[12], v20);
                t_hasVehShadowMatrices = true;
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

                ls.vf[1] = m4;
                ls.vf[2] = m5;
                ls.vf[3] = m6;
                ls.vf[4] = mat4Mul4(m4, m5, m6, m7, v20);
            }
            else
            {
                // 0x0480: full 4x4 concat with object world matrix q56..59
                ls.vi[14] = 0x90;
                const __m128 v17 = loadQ(vuData, 56u), v18 = loadQ(vuData, 57u), v19 = loadQ(vuData, 58u), v20 = loadQ(vuData, 59u);
                _mm_storeu_ps(&t_vehModel[0], v17);
                _mm_storeu_ps(&t_vehModel[4], v18);
                _mm_storeu_ps(&t_vehModel[8], v19);
                _mm_storeu_ps(&t_vehModel[12], v20);
                t_hasVehShadowMatrices = true;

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

                ls.vf[1] = mat4Mul4(m4, m5, m6, m7, v17);
                ls.vf[2] = mat4Mul4(m4, m5, m6, m7, v18);
                ls.vf[3] = mat4Mul4(m4, m5, m6, m7, v19);
                ls.vf[4] = mat4Mul4(m4, m5, m6, m7, v20);
            }

            // 0x2590..0x25d0: point light inverse-world matrix q92..95
            ls.vi[3] = 256;
            ls.vi[5] = ls.vi[3] & vi04;
            if (ls.vi[5] != 0)
            {
                ls.vi[15] = 0x4bb;
                if (ls.vi[2] != 0)
                {
                    // 0x0820: identity rotation + translation q59 (SUBx.xyzw vf08, vf00.x == vf08)
                    storeQ(vuData, 92u, _mm_set_ps(0.0f, 0.0f, 0.0f, 1.0f));
                    storeQ(vuData, 93u, _mm_set_ps(0.0f, 0.0f, 1.0f, 0.0f));
                    storeQ(vuData, 94u, _mm_set_ps(0.0f, 1.0f, 0.0f, 0.0f));
                    storeQ(vuData, 95u, loadQ(vuData, 59u));
                }
                else
                {
                    // 0x0798: transpose orthonormal 3x3 q56..58 and compute -R^T * t
                    alignas(16) float c0f[4], c1f[4], c2f[4], tf[4];
                    _mm_store_ps(c0f, loadQ(vuData, 56u));
                    _mm_store_ps(c1f, loadQ(vuData, 57u));
                    _mm_store_ps(c2f, loadQ(vuData, 58u));
                    _mm_store_ps(tf, loadQ(vuData, 59u));

                    const __m128 rt0 = _mm_set_ps(0.0f, c2f[0], c1f[0], c0f[0]);
                    const __m128 rt1 = _mm_set_ps(0.0f, c2f[1], c1f[1], c0f[1]);
                    const __m128 rt2 = _mm_set_ps(0.0f, c2f[2], c1f[2], c0f[2]);

                    __m128 negT = _mm_setzero_ps();
                    negT = _mm_sub_ps(negT, _mm_mul_ps(clampFltMax(rt0), clampFltMax(_mm_set1_ps(tf[0]))));
                    negT = _mm_sub_ps(negT, _mm_mul_ps(clampFltMax(rt1), clampFltMax(_mm_set1_ps(tf[1]))));
                    negT = _mm_sub_ps(negT, _mm_mul_ps(clampFltMax(rt2), clampFltMax(_mm_set1_ps(tf[2]))));
                    const __m128i xyzMask = _mm_set_epi32(0, -1, -1, -1);
                    const __m128 oneW = _mm_set_ps(1.0f, 0.0f, 0.0f, 0.0f);
                    const __m128 q95 = _mm_castsi128_ps(_mm_or_si128(
                        _mm_and_si128(_mm_castps_si128(negT), xyzMask),
                        _mm_andnot_si128(xyzMask, _mm_castps_si128(oneW))));

                    storeQ(vuData, 92u, rt0);
                    storeQ(vuData, 93u, rt1);
                    storeQ(vuData, 94u, rt2);
                    storeQ(vuData, 95u, q95);
                }
            }

            // 0x25d8..0x2640: identity UV bases
            ls.vf[29] = _mm_set_ps(1.0f, 0.0f, 0.0f, 1.0f);
            ls.vf[30] = _mm_set_ps(1.0f, 0.0f, 1.0f, 0.0f);
            ls.vf[31] = _mm_set_ps(1.0f, 1.0f, 0.0f, 0.0f);
            if ((vi04 & 0x200) == 0)
            {
                storeQ(vuData, 66u, ls.vf[29]);
                storeQ(vuData, 67u, ls.vf[30]);
                storeQ(vuData, 68u, ls.vf[31]);
            }
            if ((vi04 & 0x400) == 0)
            {
                storeQ(vuData, 74u, ls.vf[29]);
                storeQ(vuData, 75u, ls.vf[30]);
                storeQ(vuData, 76u, ls.vf[31]);
            }

            // Mode setup stub -> E-bit
            setupPass1Globals(ls, vuData);
            ls.vi[3] = finalVi03;

            storeLocalState(ls, st);
            st->pc = nextPc;
            ctx.cyclesExecuted = 135ull;
            return true;
        }

        // Cleanly separated Overlay B pipeline stages so unpacked vertices/normals/lighting/env-map
        // remain decoupled from final MVP transform & gsVu1Program GPU vertex shader offload.
        struct OverlayBStageDesc
        {
            uint32_t entryPc = 0u;
            uint32_t top = 0u;
            uint32_t count = 0u;
            int32_t vi04 = 0;
            bool usesBodyPrep26b8 = false;
            bool twoPass = false;
            bool pass2EnvMap = false;
            bool modulateColor = false;
            int32_t clipperVi14 = 0;
        };

        void runOverlayBStageUnpack(LocalState &ls, uint8_t *vuData, const OverlayBStageDesc &desc)
        {
            const bool floatPos = ((desc.vi04 & 16) != 0);
            const bool hasVertexColor = desc.usesBodyPrep26b8 && ((desc.vi04 & 8) == 0);
            runUnpacker(ls, vuData, desc.top, desc.count, !floatPos, hasVertexColor);
        }

        void runOverlayBStageLighting(LocalState &ls, uint8_t *vuData, const OverlayBStageDesc &desc)
        {
            if (!desc.usesBodyPrep26b8)
                return;
            const bool hasVertexColor = ((desc.vi04 & 8) == 0);
            runDirLighting(ls, vuData, desc.top, desc.count, hasVertexColor);
            if ((desc.vi04 & 256) != 0)
            {
                runPointLight0da0(ls, vuData, desc.top, desc.count);
            }
            ls.vi[2] = s16(readU16(vuData, 96u, 0u));
        }

        void runOverlayBStageEnvMap(LocalState &ls, uint8_t *vuData, const OverlayBStageDesc &desc)
        {
            if (desc.pass2EnvMap)
            {
                runEnvMap2270(ls, vuData, desc.top, desc.count);
            }
        }

        void runOverlayBStageTransformAndEmit(LocalState &ls,
                                              Vu1HleLegContext &ctx,
                                              const OverlayBStageDesc &desc,
                                              DirectRingBuffer &directBuf,
                                              bool isEnvMapPass = false)
        {
            uint8_t *vuData = ctx.vuData;
            directBuf.active = checkDirectEligibleTag(ctx, vuData, desc.top, desc.count, directBuf.hdr);
            const bool canGpuVu1Pass =
                directBuf.active && !kernelHleDiffEnabled() &&
                ctx.gpuVu1Chunk != nullptr &&
                (directBuf.hdr.pre == 0u || (directBuf.hdr.primReg & 0x7u) == 4u) &&
                desc.count >= 3u && desc.count <= DirectRingBuffer::kMaxVerts;
            if (canGpuVu1Pass)
            {
                prepareGpuVu1VehiclePass(ls, ctx, desc.top, desc.count, desc.modulateColor, isEnvMapPass, directBuf);
            }
            else
            {
                directBuf.gpuMode = false;
                runVertexKernel(ls, vuData, desc.top, desc.count, desc.modulateColor, &directBuf);
            }
        }

        // Body legs: 0x2860 (mode 0), 0x2928 (mode 1), 0x2b40 (mode 2), 0x2cb8 (mode 3), 0x31b0 (mode 8).
        bool runBodyLegOverlayB(Vu1HleLegContext &ctx, uint32_t entryPc)
        {
            VU1State *st = ctx.state;
            uint8_t *vuData = ctx.vuData;

            const int32_t vi04 = s16(static_cast<uint32_t>(st->vi[4]));
            const int32_t vi05Entry = s16(static_cast<uint32_t>(st->vi[5]));
            const uint32_t top = st->top & 0x3FFu;
            const int32_t vi07Raw = s16(readU16(vuData, top + 1u, 0u));
            const uint32_t count = static_cast<uint32_t>(vi07Raw) & 0x7FFFu;

            // Keep degenerate count==0 or >256 on JIT.
            if (count == 0u || count > 256u)
                return false;

            OverlayBStageDesc desc{};
            desc.entryPc = entryPc;
            desc.top = top;
            desc.count = count;
            desc.vi04 = vi04;
            desc.usesBodyPrep26b8 = (entryPc == 0x2860u || entryPc == 0x2b40u || entryPc == 0x2cb8u);
            desc.twoPass = (entryPc != 0x2860u);
            desc.pass2EnvMap = (entryPc == 0x2928u || entryPc == 0x2cb8u);
            desc.modulateColor = desc.usesBodyPrep26b8; // 0x1208 vs 0x10d0
            desc.clipperVi14 = desc.modulateColor ? 0x676 : 0x3c7;

            LocalState ls;
            loadLocalState(ls, st);
            ls.vi[3] = 4;
            ls.vi[6] = static_cast<int32_t>(top);
            ls.vi[7] = vi07Raw;
            if (desc.usesBodyPrep26b8)
            {
                // BAL vi14, 0x26b8 sets vi14 = (entryPc + 16) / 8 (0x50e, 0x56a, 0x599)
                ls.vi[14] = static_cast<int32_t>((entryPc + 16u) >> 3);
            }

            // ---- Stage 0: Frustum cull (0x0870) unless vi04 & 4 ----
            if ((vi04 & 4) != 0)
            {
                ls.vi[2] = 2;
                writeU16(vuData, 96u, 0u, 2u);
                ls.vi[10] = 0x7FFF;
                ls.vi[7] = static_cast<int32_t>(count);
            }
            else
            {
                if (!desc.usesBodyPrep26b8)
                {
                    // 0x2928 & 0x31b0 load vi14 = 0x10e (0x0870 >> 3) for JALR vi15, vi14
                    ls.vi[14] = 0x10e;
                }
                runFrustumCull0870(ls, vuData, top);
                ls.vi[10] = 0x7FFF;
                if (ls.vi[2] == vi05Entry)
                {
                    // Culled batch: loop back to E-bit stop!
                    ls.vi[4] = s16(readU16(vuData, 65u, 2u));
                    if (desc.twoPass)
                    {
                        // Modes 1/2/3/8 jump back to setupPass1Globals before their E-bit.
                        setupPass1Globals(ls, vuData);
                    }
                    else
                    {
                        ls.vi[5] = 1;
                    }
                    storeLocalState(ls, st);
                    st->pc = entryPc;
                    ctx.cyclesExecuted = 60ull;
                    return true;
                }
                ls.vi[7] = static_cast<int32_t>(count);
            }

            // ---- Stage 1 & 2: Unpack positions/normals + Lighting ----
            runOverlayBStageUnpack(ls, vuData, desc);
            runOverlayBStageLighting(ls, vuData, desc);

            // ---- Stage 3 (Pass 1): Transform/Emit -> optional 0x1368 clip -> 0x3120 XGKICK ----
            if (entryPc == 0x31b0u)
            {
                ls.vi[14] = 0x21a;
            }
            DirectRingBuffer directBuf;
            runOverlayBStageTransformAndEmit(ls, ctx, desc, directBuf);

            const int32_t pass1ClipRet =
                (entryPc == 0x2860u) ? 0x519 :
                (entryPc == 0x2928u) ? 0x544 :
                (entryPc == 0x2b40u) ? 0x575 :
                (entryPc == 0x2cb8u) ? 0x5a4 : 0x657;
            const int32_t pass1KickRet =
                (entryPc == 0x2860u) ? 0x51b :
                (entryPc == 0x2928u) ? 0x546 :
                (entryPc == 0x2b40u) ? 0x577 :
                (entryPc == 0x2cb8u) ? 0x5a6 : 0x659;

            const int32_t clipStatus1 = s16(readU16(vuData, 96u, 0u));
            ls.vi[3] = 128;
            ls.vi[1] = vi04 & 128;
            ls.vi[2] = clipStatus1;
            if (ls.vi[1] == 0)
            {
                ls.vi[14] = desc.clipperVi14;
                if (ls.vi[2] != 0)
                {
                    if (!runSecondaryClip1368(ls, ctx, top, desc.clipperVi14, pass1ClipRet, &directBuf))
                    {
                        return false;
                    }
                }
            }
            runXgkickSwap3120(ls, ctx, pass1KickRet, &directBuf);

            // ---- Stage 4 (Pass 2 for modes 1, 2, 3, 8): EnvMap + Transform/Emit + Clip + XGKICK ----
            if (desc.twoPass)
            {
                setupPass2Globals(ls, vuData, top);
                runOverlayBStageEnvMap(ls, vuData, desc);
                if (entryPc == 0x31b0u)
                {
                    ls.vi[14] = 0x21a;
                }
                runOverlayBStageTransformAndEmit(ls, ctx, desc, directBuf, desc.pass2EnvMap);

                // Reload vi04 from 65.z in delay slot of Pass 2 kernel call
                const int32_t vi04Pass2 = s16(readU16(vuData, 65u, 2u));
                ls.vi[4] = vi04Pass2;
                ls.vi[3] = 128;
                ls.vi[1] = vi04Pass2 & 128;
                ls.vi[2] = s16(readU16(vuData, 96u, 0u));

                const int32_t pass2ClipRet =
                    (entryPc == 0x2928u) ? 0x55c :
                    (entryPc == 0x2b40u) ? 0x58b :
                    (entryPc == 0x2cb8u) ? 0x5bc : 0x672;
                const int32_t pass2KickRet =
                    (entryPc == 0x2928u) ? 0x55e :
                    (entryPc == 0x2b40u) ? 0x58d :
                    (entryPc == 0x2cb8u) ? 0x5be : 0x674;

                if (ls.vi[1] == 0)
                {
                    ls.vi[14] = desc.clipperVi14;
                    if (entryPc == 0x31b0u)
                    {
                        // 0x3368 sets vi13 = 0x26d (0x1368 >> 3) before IBEQ vi2, vi0
                        ls.vi[13] = 0x26d;
                    }
                    if (ls.vi[2] != 0)
                    {
                        if (!runSecondaryClip1368(ls, ctx, top, desc.clipperVi14, pass2ClipRet, &directBuf))
                        {
                            return false;
                        }
                    }
                }
                runXgkickSwap3120(ls, ctx, pass2KickRet, &directBuf);

                // Restore Pass 1 globals & reload vi04 before E-bit
                ls.vi[4] = s16(readU16(vuData, 65u, 2u));
                setupPass1Globals(ls, vuData);
            }
            else
            {
                // 0x2860: B 0x2850; delay: ILW.z vi04, 65(vi00); 0x2850[E] IADDIU vi05, vi00, 1
                ls.vi[4] = s16(readU16(vuData, 65u, 2u));
                ls.vi[5] = 1;
            }

            storeLocalState(ls, st);
            st->pc = entryPc;
            ctx.cyclesExecuted = (desc.twoPass ? 320ull : 180ull) +
                                 static_cast<uint64_t>(count) * (desc.twoPass ? 85ull : 50ull);
            return true;
        }
    } // namespace

    bool card2HleEnabled()
    {
        static const bool s_on = []()
        {
            if (const char *v = std::getenv("MSAE_VU1_HLE_CARD2"))
            {
                return v[0] != '\0' && v[0] != '0';
            }
            if (const char *all = std::getenv("MSAE_DECOMP_ALL"))
            {
                return all[0] != '\0' && all[0] != '0';
            }
            if (const char *ds = std::getenv("MSAE_DYNAMIC_SHADOWS"))
            {
                if (ds[0] == '0' && ds[1] == '\0')
                    return false;
            }
            if (const char *dd = std::getenv("MSAE_DECOMP_DIFF"))
            {
                if (dd[0] != '\0' && dd[0] != '0')
                    return false;
            }
            if (kernelHleDiffEnabled())
                return false;
            return true;
        }();
        return s_on;
    }

    bool isOverlayBEntryPc(uint32_t pc)
    {
        return pc == 0x24c0u || pc == 0x2860u || pc == 0x2928u ||
               pc == 0x2b40u || pc == 0x2cb8u || pc == 0x31b0u;
    }

    bool tryRunOverlayBLeg(Vu1HleLegContext &ctx)
    {
        if (ctx.state == nullptr || ctx.vuData == nullptr || ctx.dataSize < 0x4000u ||
            ctx.xgkick == nullptr)
        {
            return false;
        }
        const uint32_t pc = ctx.state->pc;
        if (!isOverlayBEntryPc(pc))
        {
            return false;
        }
        if (!isOverlayBCode(ctx))
        {
            return false;
        }
        PS2_TRACY_ZONE_N("vu1_hle_overlayB");
        if (pc == 0x24c0u)
        {
            return runLoaderLeg24c0(ctx);
        }
        return runBodyLegOverlayB(ctx, pc);
    }
} // namespace ps2_vu1_hle
