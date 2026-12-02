#include "msae_vehicle_skin.h"
#include "msae_decomp_common.h"

#include <cmath>
#include <cstring>
#include <immintrin.h>
#include <limits>
#include <vector>

namespace msae::decomp::vehskin
{
    namespace
    {
        PS2Runtime::RecompiledFunction g_origSkinA = nullptr;
        PS2Runtime::RecompiledFunction g_origSkinB = nullptr;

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

        inline __m128 loadInt16x4ToFloatDiv4096(const uint8_t *ptr)
        {
            uint64_t raw = 0u;
            std::memcpy(&raw, ptr, sizeof(raw));
            const __m128i packed = _mm_cvtsi64_si128(static_cast<int64_t>(raw));
            // Sign-extend 4x int16 -> 4x int32 using SSE2 (pextlh + psraw 16)
            const __m128i hi = _mm_unpacklo_epi16(_mm_setzero_si128(), packed);
            const __m128i i32 = _mm_srai_epi32(hi, 16);
            return _mm_mul_ps(_mm_cvtepi32_ps(i32), _mm_set1_ps(0.000244140625f));
        }

        inline __m128 loadUInt16x4ToFloatDiv4096(const uint8_t *ptr)
        {
            uint64_t raw = 0u;
            std::memcpy(&raw, ptr, sizeof(raw));
            const __m128i packed = _mm_cvtsi64_si128(static_cast<int64_t>(raw));
            const __m128i i32 = _mm_unpacklo_epi16(packed, _mm_setzero_si128());
            return _mm_mul_ps(_mm_cvtepi32_ps(i32), _mm_set1_ps(0.000244140625f));
        }

        inline void storePackedPos(uint8_t *dstPos8, __m128 posF, uint16_t origW)
        {
            // Matches VU0 vftoi12 + psraw 4 + ppach + sh origW, 6(t1)
            const __m128 scaled = _mm_mul_ps(posF, _mm_set1_ps(4096.0f));
            const __m128i i32 = _mm_srai_epi32(_mm_cvttps_epi32(scaled), 4);
            alignas(16) int32_t lanes[4];
            _mm_store_si128(reinterpret_cast<__m128i *>(lanes), i32);
            const uint16_t out[4] = {
                static_cast<uint16_t>(lanes[0] & 0xFFFF),
                static_cast<uint16_t>(lanes[1] & 0xFFFF),
                static_cast<uint16_t>(lanes[2] & 0xFFFF),
                origW,
            };
            std::memcpy(dstPos8, out, sizeof(out));
        }

        inline void storeFloatPosPreserveW(uint8_t *dstPos16, __m128 posF, uint32_t origWBits)
        {
            alignas(16) uint32_t out[4];
            _mm_store_ps(reinterpret_cast<float *>(out), posF);
            out[3] = origWBits;
            std::memcpy(dstPos16, out, sizeof(out));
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

        inline __m128 loadNormalizedBlend(const float blend4[4])
        {
            const float b[4] = {
                vuFastNorm(blend4[0]),
                vuFastNorm(blend4[1]),
                vuFastNorm(blend4[2]),
                vuFastNorm(blend4[3]),
            };
            return _mm_loadu_ps(b);
        }

        inline __m128 normalizeAndScale127(__m128 nSum, __m128 c127)
        {
            alignas(16) float nf[4];
            _mm_store_ps(nf, nSum);
            const float len2 = (nf[0] * nf[0] + nf[1] * nf[1]) + nf[2] * nf[2];
            const float den = std::sqrt(std::fabs(len2));
            const float q = (den != 0.0f) ? (1.0f / den) : std::numeric_limits<float>::max();
            return _mm_mul_ps(_mm_mul_ps(nSum, _mm_set1_ps(q)), c127);
        }

        void diffByteBuffer(const char *site,
                            uint32_t kernelPc,
                            const char *label,
                            const uint8_t *guestBuf,
                            const uint8_t *decompBuf,
                            size_t byteLen)
        {
            globalDiffStats().checks.fetch_add(1u, std::memory_order_relaxed);
            for (size_t i = 0; i < byteLen; ++i)
            {
                if (guestBuf[i] != decompBuf[i])
                {
                    logDiffMismatch(site, kernelPc, label,
                                    static_cast<uint32_t>(guestBuf[i]) | (static_cast<uint32_t>(i) << 8),
                                    static_cast<uint32_t>(decompBuf[i]) | (static_cast<uint32_t>(i) << 8));
                    return;
                }
            }
        }

        // 0x286078: Skin A morph/damage dispatcher (covers all 4 kernels).
        void hook286078(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
        {
            if (ctx->pc != 0x286078u)
            {
                if (g_origSkinA)
                    g_origSkinA(rdram, ctx, runtime);
                return;
            }

            const uint32_t job = getRegU32(ctx, 4) & kRdramMask;
            const uint32_t srcAddr = getRegU32(ctx, 5) & kRdramMask;
            const uint32_t dstPosAddr = getRegU32(ctx, 6) & kRdramMask;

            bool handled = false;
            uint32_t kernelPc = 0u;
            uint32_t verts = 0u;
            uint32_t posBytes = 0u;
            uint32_t normBytes = 0u;
            uint32_t dstNormAddr = 0u;
            float blendArr[4] = {};

            if (job + 0x68u <= PS2_RAM_SIZE)
            {
                const uint32_t hdrPtr = readU32(rdram, job) & kRdramMask;
                const bool isPacked = (hdrPtr != 0u && hdrPtr + 0x44u <= PS2_RAM_SIZE &&
                                       (readU32(rdram, hdrPtr + 0x40u) & 0x4000u) != 0u);
                const bool hasNorm = (readU32(rdram, job + 0x48u) != 0u);
                verts = readU32(rdram, job + 0x4Cu);
                kernelPc = readU32(rdram, job + 0x64u);
                std::memcpy(blendArr, rdram + job + 0x20u, sizeof(blendArr));

                uint32_t srcBytes = 0u;
                if (kernelPc == 0x286B00u && !isPacked && !hasNorm)
                {
                    srcBytes = verts * 32u;
                    posBytes = verts * 16u;
                }
                else if (kernelPc == 0x286BC0u && !isPacked && hasNorm)
                {
                    srcBytes = verts * 64u;
                    posBytes = verts * 16u;
                    normBytes = verts * 4u;
                    dstNormAddr = dstPosAddr + (verts << 4);
                }
                else if (kernelPc == 0x286DD8u && isPacked && !hasNorm)
                {
                    srcBytes = verts * 16u;
                    posBytes = verts * 8u;
                }
                else if (kernelPc == 0x2870D0u && isPacked && hasNorm)
                {
                    srcBytes = verts * 32u;
                    posBytes = verts * 8u;
                    normBytes = verts * 4u;
                    dstNormAddr = dstPosAddr + (verts << 3);
                }

                const uint32_t dstNormAligned = ((verts + 3u) & ~3u) * 4u;
                if (posBytes > 0u && verts > 0u &&
                    srcAddr + srcBytes <= PS2_RAM_SIZE &&
                    dstPosAddr + posBytes <= PS2_RAM_SIZE &&
                    (normBytes == 0u || dstNormAddr + dstNormAligned <= PS2_RAM_SIZE))
                {
                    handled = true;
                }
            }

            if (!handled)
            {
                if (g_origSkinA)
                    g_origSkinA(rdram, ctx, runtime);
                return;
            }

            auto runKernel = [&](uint8_t *outPos, uint8_t *outNorm)
            {
                const uint8_t *src = rdram + srcAddr;
                switch (kernelPc)
                {
                case 0x286B00u:
                    runSkinA_286B00_FloatPos(src, blendArr, verts, outPos);
                    break;
                case 0x286BC0u:
                    runSkinA_286BC0_FloatPosNorm(src, blendArr, verts, outPos, outNorm);
                    break;
                case 0x286DD8u:
                    runSkinA_286DD8_PackedPos(src, blendArr, verts, outPos);
                    break;
                case 0x2870D0u:
                    runSkinA_2870D0_PackedPosNorm(src, blendArr, verts, outPos, outNorm);
                    break;
                default:
                    break;
                }
            };

            if (diffVerifyEnabled() && g_origSkinA)
            {
                std::vector<uint8_t> natPos(posBytes);
                std::vector<uint8_t> natNorm(normBytes);
                runKernel(natPos.data(), normBytes > 0u ? natNorm.data() : nullptr);

                const uint32_t ra = getRegU32(ctx, 31);
                g_origSkinA(rdram, ctx, runtime);
                if (ctx->pc == ra)
                {
                    diffByteBuffer("vehskin_A", kernelPc, "pos", rdram + dstPosAddr, natPos.data(), posBytes);
                    if (normBytes > 0u)
                    {
                        diffByteBuffer("vehskin_A", kernelPc, "norm", rdram + dstNormAddr, natNorm.data(), normBytes);
                    }
                }
                return;
            }

            runKernel(rdram + dstPosAddr, normBytes > 0u ? (rdram + dstNormAddr) : nullptr);
            finishHookReturn(ctx);
        }

        // 0x288718: Skin B skeletal/suspension/driver dispatcher (covers all 8 kernels).
        void hook288718(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
        {
            if (ctx->pc != 0x288718u)
            {
                if (g_origSkinB)
                    g_origSkinB(rdram, ctx, runtime);
                return;
            }

            const uint32_t job = getRegU32(ctx, 4) & kRdramMask;
            const uint32_t srcAddr = getRegU32(ctx, 5) & kRdramMask;
            const uint32_t dstPosAddr = getRegU32(ctx, 6) & kRdramMask;

            bool handled = false;
            uint32_t boneChainAddr = 0u;
            uint32_t kernelPc = 0u;
            uint32_t verts = 0u;
            uint32_t posBytes = 0u;
            uint32_t normBytes = 0u;
            uint32_t dstNormAddr = 0u;

            if (job + 0xACu <= PS2_RAM_SIZE)
            {
                boneChainAddr = readU32(rdram, job + 0x48u);
                const bool hasNorm = (readU32(rdram, job + 0x84u) != 0u);
                const bool isPacked = (readU32(rdram, job + 0x88u) != 0u);
                verts = readU32(rdram, job + 0x8Cu);
                kernelPc = readU32(rdram, job + 0xA8u);

                uint32_t srcBytes = 0u;
                bool requiresEven = false;
                if (kernelPc == 0x289210u && isPacked && !hasNorm)
                {
                    requiresEven = true;
                    srcBytes = (verts >> 1) * 32u;
                    posBytes = verts * 8u;
                }
                else if (kernelPc == 0x2893B0u && isPacked && hasNorm)
                {
                    requiresEven = true;
                    srcBytes = (verts >> 1) * 48u;
                    posBytes = verts * 8u;
                    normBytes = verts * 4u;
                    dstNormAddr = dstPosAddr + (verts << 3);
                }
                else if (kernelPc == 0x289618u && isPacked && !hasNorm)
                {
                    srcBytes = verts * 32u;
                    posBytes = verts * 8u;
                }
                else if (kernelPc == 0x289770u && isPacked && hasNorm)
                {
                    srcBytes = verts * 32u;
                    posBytes = verts * 8u;
                    normBytes = verts * 4u;
                    dstNormAddr = dstPosAddr + (verts << 3);
                }
                else if (kernelPc == 0x289950u && !isPacked && !hasNorm)
                {
                    requiresEven = true;
                    srcBytes = (verts >> 1) * 64u;
                    posBytes = verts * 16u;
                }
                else if (kernelPc == 0x289A38u && !isPacked && hasNorm)
                {
                    requiresEven = true;
                    srcBytes = (verts >> 1) * 80u;
                    posBytes = verts * 16u;
                    normBytes = verts * 4u;
                    dstNormAddr = dstPosAddr + (verts << 4);
                }
                else if (kernelPc == 0x289BB8u && !isPacked && !hasNorm)
                {
                    srcBytes = verts * 48u;
                    posBytes = verts * 16u;
                }
                else if (kernelPc == 0x289C80u && !isPacked && hasNorm)
                {
                    srcBytes = verts * 48u;
                    posBytes = verts * 16u;
                    normBytes = verts * 4u;
                    dstNormAddr = dstPosAddr + (verts << 4);
                }

                const uint32_t dstNormAligned = ((verts + 3u) & ~3u) * 4u;
                if (posBytes > 0u && verts > 0u && (!requiresEven || (verts & 1u) == 0u) &&
                    boneChainAddr != 0u &&
                    srcAddr + srcBytes <= PS2_RAM_SIZE &&
                    dstPosAddr + posBytes <= PS2_RAM_SIZE &&
                    (normBytes == 0u || dstNormAddr + dstNormAligned <= PS2_RAM_SIZE))
                {
                    handled = true;
                }
            }

            if (!handled)
            {
                if (g_origSkinB)
                    g_origSkinB(rdram, ctx, runtime);
                return;
            }

            auto runKernel = [&](const float *vu0Data, uint8_t *outPos, uint8_t *outNorm)
            {
                const uint8_t *src = rdram + srcAddr;
                switch (kernelPc)
                {
                case 0x289210u:
                    runSkinB_289210_Packed2BonePos(src, vu0Data, verts, outPos);
                    break;
                case 0x2893B0u:
                    runSkinB_2893B0_Packed2BonePosNorm(src, vu0Data, verts, outPos, outNorm);
                    break;
                case 0x289618u:
                    runSkinB_289618_Packed4BonePos(src, vu0Data, verts, outPos);
                    break;
                case 0x289770u:
                    runSkinB_289770_Packed4BonePosNorm(src, vu0Data, verts, outPos, outNorm);
                    break;
                case 0x289950u:
                    runSkinB_289950_Float2BonePos(src, vu0Data, verts, outPos);
                    break;
                case 0x289A38u:
                    runSkinB_289A38_Float2BonePosNorm(src, vu0Data, verts, outPos, outNorm);
                    break;
                case 0x289BB8u:
                    runSkinB_289BB8_Float4BonePos(src, vu0Data, verts, outPos);
                    break;
                case 0x289C80u:
                    runSkinB_289C80_Float4BonePosNorm(src, vu0Data, verts, outPos, outNorm);
                    break;
                default:
                    break;
                }
            };

            if (diffVerifyEnabled() && g_origSkinB)
            {
                const uint32_t ra = getRegU32(ctx, 31);
                g_origSkinB(rdram, ctx, runtime);
                if (ctx->pc == ra)
                {
                    const float *vu0Data = reinterpret_cast<const float *>(runtime->memory().getVU0Data());
                    std::vector<uint8_t> natPos(posBytes);
                    std::vector<uint8_t> natNorm(normBytes);
                    runKernel(vu0Data, natPos.data(), normBytes > 0u ? natNorm.data() : nullptr);
                    diffByteBuffer("vehskin_B", kernelPc, "pos", rdram + dstPosAddr, natPos.data(), posBytes);
                    if (normBytes > 0u)
                    {
                        diffByteBuffer("vehskin_B", kernelPc, "norm", rdram + dstNormAddr, natNorm.data(), normBytes);
                    }
                }
                return;
            }

            // Upload bone matrix chain into VU0 data memory via VIF0 DMA0 (matching 0x2887B4..0x2887E0).
            runtime->Store32(rdram, ctx, 0x10008020u, 0u);
            runtime->Store32(rdram, ctx, 0x10008030u, boneChainAddr);
            runtime->Store32(rdram, ctx, 0x10008000u, 0x104u);
            writeU32(rdram, 0x0032CA88u, boneChainAddr);

            const float *vu0Data = reinterpret_cast<const float *>(runtime->memory().getVU0Data());
            runKernel(vu0Data, rdram + dstPosAddr, normBytes > 0u ? (rdram + dstNormAddr) : nullptr);
            finishHookReturn(ctx);
        }
    } // namespace

    bool isEnabled()
    {
        static const bool enabled = moduleToggleEnabled("MSAE_DECOMP_VEHSKIN");
        return enabled;
    }

    // Skin A Kernel 0: 0x286B00 (float pos-only, 32B/v -> 16B/v float pos, w lane preserved)
    void runSkinA_286B00_FloatPos(const uint8_t *src, const float blend4[4], uint32_t verts, uint8_t *dstPos)
    {
        const __m128 blend = loadNormalizedBlend(blend4);
        uint32_t i = 0u;
#ifdef __AVX2__
        const __m256 blend256 = _mm256_broadcast_ps(reinterpret_cast<const __m128 *>(&blend));
        for (; i + 1u < verts; i += 2u)
        {
            const uint8_t *v0 = src + static_cast<size_t>(i) * 32u;
            const uint8_t *v1 = v0 + 32u;
            uint32_t w0 = 0u, w1 = 0u;
            std::memcpy(&w0, v0 + 12, sizeof(w0));
            std::memcpy(&w1, v1 + 12, sizeof(w1));

            const __m256 p01 = _mm256_insertf128_ps(
                _mm256_castps128_ps256(_mm_loadu_ps(reinterpret_cast<const float *>(v0 + 0x00))),
                _mm_loadu_ps(reinterpret_cast<const float *>(v1 + 0x00)), 1);
            const __m256 dp01 = _mm256_insertf128_ps(
                _mm256_castps128_ps256(_mm_loadu_ps(reinterpret_cast<const float *>(v0 + 0x10))),
                _mm_loadu_ps(reinterpret_cast<const float *>(v1 + 0x10)), 1);
            // Separate mul + add (no FMA) to match VU0 MUL.xyz + ADD.xyz rounding exactly.
            const __m256 out01 = _mm256_add_ps(p01, _mm256_mul_ps(blend256, dp01));
            storeFloatPosPreserveW(dstPos + static_cast<size_t>(i) * 16u, _mm256_castps256_ps128(out01), w0);
            storeFloatPosPreserveW(dstPos + static_cast<size_t>(i + 1u) * 16u, _mm256_extractf128_ps(out01, 1), w1);
        }
#endif
        for (; i < verts; ++i)
        {
            const uint8_t *v = src + static_cast<size_t>(i) * 32u;
            uint32_t origW = 0u;
            std::memcpy(&origW, v + 12, sizeof(origW));
            const __m128 pos0 = _mm_loadu_ps(reinterpret_cast<const float *>(v + 0x00));
            const __m128 dpos = _mm_loadu_ps(reinterpret_cast<const float *>(v + 0x10));
            const __m128 posOut = _mm_add_ps(pos0, _mm_mul_ps(blend, dpos));
            storeFloatPosPreserveW(dstPos + static_cast<size_t>(i) * 16u, posOut, origW);
        }
    }

    // Skin A Kernel 1: 0x286BC0 (float pos+norm, 64B/v -> 16B/v float pos + 4B/v int8 norm)
    void runSkinA_286BC0_FloatPosNorm(const uint8_t *src,
                                      const float blend4[4],
                                      uint32_t verts,
                                      uint8_t *dstPos,
                                      uint8_t *dstNorm)
    {
        const __m128 blend = loadNormalizedBlend(blend4);
        const __m128 c127 = _mm_set1_ps(127.0f);

        for (uint32_t i = 0u; i < verts; ++i)
        {
            const uint8_t *v = src + static_cast<size_t>(i) * 64u;
            uint32_t origW = 0u;
            std::memcpy(&origW, v + 12, sizeof(origW));

            const __m128 pos0 = _mm_loadu_ps(reinterpret_cast<const float *>(v + 0x00));
            const __m128 dpos = _mm_loadu_ps(reinterpret_cast<const float *>(v + 0x10));
            const __m128 posOut = _mm_add_ps(pos0, _mm_mul_ps(blend, dpos));
            storeFloatPosPreserveW(dstPos + static_cast<size_t>(i) * 16u, posOut, origW);

            const __m128 n0 = _mm_loadu_ps(reinterpret_cast<const float *>(v + 0x20));
            const __m128 dn = _mm_loadu_ps(reinterpret_cast<const float *>(v + 0x30));
            const __m128 nSum = _mm_add_ps(n0, _mm_mul_ps(blend, dn));
            const __m128 nScaled = normalizeAndScale127(nSum, c127);
            storePackedNormFtoi0(dstNorm + static_cast<size_t>(i) * 4u, nScaled, 1.0f);
        }
    }

    // Skin A Kernel 2: 0x286DD8 (packed pos-only, 16B/v -> 8B/v int16 pos, origW preserved)
    void runSkinA_286DD8_PackedPos(const uint8_t *src, const float blend4[4], uint32_t verts, uint8_t *dstPos)
    {
        const __m128 blend = loadNormalizedBlend(blend4);
        for (uint32_t i = 0u; i < verts; ++i)
        {
            const uint8_t *v = src + static_cast<size_t>(i) * 16u;
            uint16_t origW = 0u;
            std::memcpy(&origW, v + 6, sizeof(origW));
            const __m128 pos0 = loadInt16x4ToFloatDiv4096(v + 0x00);
            const __m128 dpos = loadInt16x4ToFloatDiv4096(v + 0x08);
            const __m128 posOut = _mm_add_ps(pos0, _mm_mul_ps(blend, dpos));
            storePackedPos(dstPos + static_cast<size_t>(i) * 8u, posOut, origW);
        }
    }

    // Skin A Kernel 3: 0x2870D0 (packed pos+norm, 32B/v -> 8B/v int16 pos + 4B/v int8 norm)
    void runSkinA_2870D0_PackedPosNorm(const uint8_t *src,
                                       const float blend4[4],
                                       uint32_t verts,
                                       uint8_t *dstPos,
                                       uint8_t *dstNorm)
    {
        const __m128 blend = loadNormalizedBlend(blend4);
        const __m128 c127 = _mm_set1_ps(127.0f);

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
            const __m128 nScaled = normalizeAndScale127(nSum, c127);
            storePackedNormFtoi0(dstNorm + static_cast<size_t>(i) * 4u, nScaled, 1.0f);
        }
    }

    // Skin B Kernel 0: 0x289210 (packed 2-bone pos-only, 32B/2v -> 8B/v int16 pos)
    void runSkinB_289210_Packed2BonePos(const uint8_t *src, const float *vu0Data, uint32_t verts, uint8_t *dstPos)
    {
        const uint32_t pairs = verts >> 1;
        for (uint32_t p = 0u; p < pairs; ++p)
        {
            const uint8_t *blk = src + static_cast<size_t>(p) * 32u;
            uint16_t origW0 = 0u, origW1 = 0u;
            std::memcpy(&origW0, blk + 0x06, sizeof(origW0));
            std::memcpy(&origW1, blk + 0x0E, sizeof(origW1));

            const __m128 pos0 = loadInt16x4ToFloatDiv4096(blk + 0x00);
            const __m128 pos1 = loadInt16x4ToFloatDiv4096(blk + 0x08);
            const __m128 w01 = loadUInt16x4ToFloatDiv4096(blk + 0x10);

            const float *m0a = vu0Data + (static_cast<uint32_t>(blk[0x18]) << 2);
            const float *m0b = vu0Data + (static_cast<uint32_t>(blk[0x19]) << 2);
            const float *m1a = vu0Data + (static_cast<uint32_t>(blk[0x1A]) << 2);
            const float *m1b = vu0Data + (static_cast<uint32_t>(blk[0x1B]) << 2);

            const __m128 wx = _mm_shuffle_ps(w01, w01, _MM_SHUFFLE(0, 0, 0, 0));
            const __m128 wy = _mm_shuffle_ps(w01, w01, _MM_SHUFFLE(1, 1, 1, 1));
            const __m128 wz = _mm_shuffle_ps(w01, w01, _MM_SHUFFLE(2, 2, 2, 2));
            const __m128 ww = _mm_shuffle_ps(w01, w01, _MM_SHUFFLE(3, 3, 3, 3));

            const __m128 pos0Out = _mm_add_ps(_mm_mul_ps(mulMat4Pos(m0a, pos0), wx),
                                              _mm_mul_ps(mulMat4Pos(m0b, pos0), wy));
            const __m128 pos1Out = _mm_add_ps(_mm_mul_ps(mulMat4Pos(m1a, pos1), wz),
                                              _mm_mul_ps(mulMat4Pos(m1b, pos1), ww));

            const size_t idx0 = static_cast<size_t>(p) * 2u;
            storePackedPos(dstPos + idx0 * 8u, pos0Out, origW0);
            storePackedPos(dstPos + (idx0 + 1u) * 8u, pos1Out, origW1);
        }
    }

    // Skin B Kernel 1: 0x2893B0 (packed 2-bone pos+norm, 48B/2v -> 8B/v pos + 4B/v norm)
    void runSkinB_2893B0_Packed2BonePosNorm(const uint8_t *src,
                                            const float *vu0Data,
                                            uint32_t verts,
                                            uint8_t *dstPos,
                                            uint8_t *dstNorm)
    {
        const __m128 c127 = _mm_set1_ps(127.0f);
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

            const __m128 wx = _mm_shuffle_ps(w01, w01, _MM_SHUFFLE(0, 0, 0, 0));
            const __m128 wy = _mm_shuffle_ps(w01, w01, _MM_SHUFFLE(1, 1, 1, 1));
            const __m128 wz = _mm_shuffle_ps(w01, w01, _MM_SHUFFLE(2, 2, 2, 2));
            const __m128 ww = _mm_shuffle_ps(w01, w01, _MM_SHUFFLE(3, 3, 3, 3));

            const __m128 pos0Out = _mm_add_ps(_mm_mul_ps(mulMat4Pos(m0a, pos0), wx),
                                              _mm_mul_ps(mulMat4Pos(m0b, pos0), wy));
            const __m128 pos1Out = _mm_add_ps(_mm_mul_ps(mulMat4Pos(m1a, pos1), wz),
                                              _mm_mul_ps(mulMat4Pos(m1b, pos1), ww));

            const size_t idx0 = static_cast<size_t>(p) * 2u;
            storePackedPos(dstPos + idx0 * 8u, pos0Out, origW0);
            storePackedPos(dstPos + (idx0 + 1u) * 8u, pos1Out, origW1);

            const __m128 n0Out = _mm_mul_ps(mulMat3Norm(m0a, n0), c127);
            const __m128 n1Out = _mm_mul_ps(mulMat3Norm(m1a, n1), c127);
            storePackedNormFtoi0(dstNorm + idx0 * 4u, n0Out, static_cast<float>(normW0) * 0.000244140625f);
            storePackedNormFtoi0(dstNorm + (idx0 + 1u) * 4u, n1Out, static_cast<float>(normW1) * 0.000244140625f);
        }
    }

    // Skin B Kernel 2: 0x289618 (packed 4-bone pos-only, 32B/v -> 8B/v int16 pos)
    void runSkinB_289618_Packed4BonePos(const uint8_t *src, const float *vu0Data, uint32_t verts, uint8_t *dstPos)
    {
        for (uint32_t i = 0u; i < verts; ++i)
        {
            const uint8_t *v = src + static_cast<size_t>(i) * 32u;
            uint16_t origW = 0u;
            std::memcpy(&origW, v + 0x06, sizeof(origW));

            const __m128 pos = loadInt16x4ToFloatDiv4096(v + 0x00);
            const __m128 w = loadUInt16x4ToFloatDiv4096(v + 0x08);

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
        }
    }

    // Skin B Kernel 3: 0x289770 (packed 4-bone pos+norm, 32B/v -> 8B/v pos + 4B/v norm)
    void runSkinB_289770_Packed4BonePosNorm(const uint8_t *src,
                                            const float *vu0Data,
                                            uint32_t verts,
                                            uint8_t *dstPos,
                                            uint8_t *dstNorm)
    {
        const __m128 c127 = _mm_set1_ps(127.0f);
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

    // Skin B Kernel 4: 0x289950 (float 2-bone pos-only, 64B/2v -> 16B/v float pos, origW preserved)
    void runSkinB_289950_Float2BonePos(const uint8_t *src, const float *vu0Data, uint32_t verts, uint8_t *dstPos)
    {
        const uint32_t pairs = verts >> 1;
        for (uint32_t p = 0u; p < pairs; ++p)
        {
            const uint8_t *blk = src + static_cast<size_t>(p) * 64u;
            uint32_t origW0 = 0u, origW1 = 0u;
            std::memcpy(&origW0, blk + 0x0C, sizeof(origW0));
            std::memcpy(&origW1, blk + 0x1C, sizeof(origW1));

            const __m128 pos0 = _mm_loadu_ps(reinterpret_cast<const float *>(blk + 0x00));
            const __m128 pos1 = _mm_loadu_ps(reinterpret_cast<const float *>(blk + 0x10));
            const __m128 w01 = _mm_loadu_ps(reinterpret_cast<const float *>(blk + 0x20));

            const float *m0a = vu0Data + (static_cast<uint32_t>(blk[0x30]) << 2);
            const float *m0b = vu0Data + (static_cast<uint32_t>(blk[0x31]) << 2);
            const float *m1a = vu0Data + (static_cast<uint32_t>(blk[0x32]) << 2);
            const float *m1b = vu0Data + (static_cast<uint32_t>(blk[0x33]) << 2);

            const __m128 wx = _mm_shuffle_ps(w01, w01, _MM_SHUFFLE(0, 0, 0, 0));
            const __m128 wy = _mm_shuffle_ps(w01, w01, _MM_SHUFFLE(1, 1, 1, 1));
            const __m128 wz = _mm_shuffle_ps(w01, w01, _MM_SHUFFLE(2, 2, 2, 2));
            const __m128 ww = _mm_shuffle_ps(w01, w01, _MM_SHUFFLE(3, 3, 3, 3));

            const __m128 pos0Out = _mm_add_ps(_mm_mul_ps(mulMat4Pos(m0a, pos0), wx),
                                              _mm_mul_ps(mulMat4Pos(m0b, pos0), wy));
            const __m128 pos1Out = _mm_add_ps(_mm_mul_ps(mulMat4Pos(m1a, pos1), wz),
                                              _mm_mul_ps(mulMat4Pos(m1b, pos1), ww));

            const size_t idx0 = static_cast<size_t>(p) * 2u;
            storeFloatPosPreserveW(dstPos + idx0 * 16u, pos0Out, origW0);
            storeFloatPosPreserveW(dstPos + (idx0 + 1u) * 16u, pos1Out, origW1);
        }
    }

    // Skin B Kernel 5: 0x289A38 (float 2-bone pos+norm, 80B/2v -> 16B/v float pos + 4B/v int8 norm)
    // Normals sit at +0x34..+0x3F and +0x44..+0x4F (loaded via mtsah zero,2 + qfsrv dropping +0x30/+0x40).
    void runSkinB_289A38_Float2BonePosNorm(const uint8_t *src,
                                           const float *vu0Data,
                                           uint32_t verts,
                                           uint8_t *dstPos,
                                           uint8_t *dstNorm)
    {
        const __m128 c127 = _mm_set1_ps(127.0f);
        const uint32_t pairs = verts >> 1;

        for (uint32_t p = 0u; p < pairs; ++p)
        {
            const uint8_t *blk = src + static_cast<size_t>(p) * 80u;
            uint32_t origW0 = 0u, origW1 = 0u;
            std::memcpy(&origW0, blk + 0x0C, sizeof(origW0));
            std::memcpy(&origW1, blk + 0x1C, sizeof(origW1));

            const __m128 pos0 = _mm_loadu_ps(reinterpret_cast<const float *>(blk + 0x00));
            const __m128 pos1 = _mm_loadu_ps(reinterpret_cast<const float *>(blk + 0x10));
            const __m128 w01 = _mm_loadu_ps(reinterpret_cast<const float *>(blk + 0x20));

            float n0Arr[4] = {};
            float n1Arr[4] = {};
            std::memcpy(n0Arr, blk + 0x34, 12u);
            std::memcpy(n1Arr, blk + 0x44, 12u);
            const __m128 n0 = _mm_loadu_ps(n0Arr);
            const __m128 n1 = _mm_loadu_ps(n1Arr);

            const float *m0a = vu0Data + (static_cast<uint32_t>(blk[0x30]) << 2);
            const float *m0b = vu0Data + (static_cast<uint32_t>(blk[0x31]) << 2);
            const float *m1a = vu0Data + (static_cast<uint32_t>(blk[0x32]) << 2);
            const float *m1b = vu0Data + (static_cast<uint32_t>(blk[0x33]) << 2);

            const __m128 wx = _mm_shuffle_ps(w01, w01, _MM_SHUFFLE(0, 0, 0, 0));
            const __m128 wy = _mm_shuffle_ps(w01, w01, _MM_SHUFFLE(1, 1, 1, 1));
            const __m128 wz = _mm_shuffle_ps(w01, w01, _MM_SHUFFLE(2, 2, 2, 2));
            const __m128 ww = _mm_shuffle_ps(w01, w01, _MM_SHUFFLE(3, 3, 3, 3));

            const __m128 pos0Out = _mm_add_ps(_mm_mul_ps(mulMat4Pos(m0a, pos0), wx),
                                              _mm_mul_ps(mulMat4Pos(m0b, pos0), wy));
            const __m128 pos1Out = _mm_add_ps(_mm_mul_ps(mulMat4Pos(m1a, pos1), wz),
                                              _mm_mul_ps(mulMat4Pos(m1b, pos1), ww));

            const size_t idx0 = static_cast<size_t>(p) * 2u;
            storeFloatPosPreserveW(dstPos + idx0 * 16u, pos0Out, origW0);
            storeFloatPosPreserveW(dstPos + (idx0 + 1u) * 16u, pos1Out, origW1);

            const __m128 n0Out = _mm_mul_ps(mulMat3Norm(m0a, n0), c127);
            const __m128 n1Out = _mm_mul_ps(mulMat3Norm(m1a, n1), c127);
            storePackedNormFtoi0(dstNorm + idx0 * 4u, n0Out, 0.0f);
            storePackedNormFtoi0(dstNorm + (idx0 + 1u) * 4u, n1Out, 0.0f);
        }
    }

    // Skin B Kernel 6: 0x289BB8 (float 4-bone pos-only, 48B/v -> 16B/v float pos, origW preserved)
    void runSkinB_289BB8_Float4BonePos(const uint8_t *src, const float *vu0Data, uint32_t verts, uint8_t *dstPos)
    {
        for (uint32_t i = 0u; i < verts; ++i)
        {
            const uint8_t *v = src + static_cast<size_t>(i) * 48u;
            uint32_t origW = 0u;
            std::memcpy(&origW, v + 0x0C, sizeof(origW));

            const __m128 pos = _mm_loadu_ps(reinterpret_cast<const float *>(v + 0x00));
            const __m128 w = _mm_loadu_ps(reinterpret_cast<const float *>(v + 0x10));

            const float *m0 = vu0Data + (static_cast<uint32_t>(v[0x20]) << 2);
            const float *m1 = vu0Data + (static_cast<uint32_t>(v[0x21]) << 2);
            const float *m2 = vu0Data + (static_cast<uint32_t>(v[0x22]) << 2);
            const float *m3 = vu0Data + (static_cast<uint32_t>(v[0x23]) << 2);

            const __m128 wx = _mm_shuffle_ps(w, w, _MM_SHUFFLE(0, 0, 0, 0));
            const __m128 wy = _mm_shuffle_ps(w, w, _MM_SHUFFLE(1, 1, 1, 1));
            const __m128 wz = _mm_shuffle_ps(w, w, _MM_SHUFFLE(2, 2, 2, 2));
            const __m128 ww = _mm_shuffle_ps(w, w, _MM_SHUFFLE(3, 3, 3, 3));

            __m128 acc = _mm_mul_ps(mulMat4Pos(m0, pos), wx);
            acc = _mm_add_ps(acc, _mm_mul_ps(mulMat4Pos(m1, pos), wy));
            acc = _mm_add_ps(acc, _mm_mul_ps(mulMat4Pos(m2, pos), wz));
            acc = _mm_add_ps(acc, _mm_mul_ps(mulMat4Pos(m3, pos), ww));
            storeFloatPosPreserveW(dstPos + static_cast<size_t>(i) * 16u, acc, origW);
        }
    }

    // Skin B Kernel 7: 0x289C80 (float 4-bone pos+norm, 48B/v -> 16B/v float pos + 4B/v int8 norm)
    // Normal sits at +0x24..+0x2F (loaded via mtsah zero,2 + qfsrv dropping bone-index word at +0x20).
    void runSkinB_289C80_Float4BonePosNorm(const uint8_t *src,
                                           const float *vu0Data,
                                           uint32_t verts,
                                           uint8_t *dstPos,
                                           uint8_t *dstNorm)
    {
        const __m128 c127 = _mm_set1_ps(127.0f);
        for (uint32_t i = 0u; i < verts; ++i)
        {
            const uint8_t *v = src + static_cast<size_t>(i) * 48u;
            uint32_t origW = 0u;
            std::memcpy(&origW, v + 0x0C, sizeof(origW));

            const __m128 pos = _mm_loadu_ps(reinterpret_cast<const float *>(v + 0x00));
            const __m128 w = _mm_loadu_ps(reinterpret_cast<const float *>(v + 0x10));

            float nArr[4] = {};
            std::memcpy(nArr, v + 0x24, 12u);
            const __m128 norm = _mm_loadu_ps(nArr);

            const float *m0 = vu0Data + (static_cast<uint32_t>(v[0x20]) << 2);
            const float *m1 = vu0Data + (static_cast<uint32_t>(v[0x21]) << 2);
            const float *m2 = vu0Data + (static_cast<uint32_t>(v[0x22]) << 2);
            const float *m3 = vu0Data + (static_cast<uint32_t>(v[0x23]) << 2);

            const __m128 wx = _mm_shuffle_ps(w, w, _MM_SHUFFLE(0, 0, 0, 0));
            const __m128 wy = _mm_shuffle_ps(w, w, _MM_SHUFFLE(1, 1, 1, 1));
            const __m128 wz = _mm_shuffle_ps(w, w, _MM_SHUFFLE(2, 2, 2, 2));
            const __m128 ww = _mm_shuffle_ps(w, w, _MM_SHUFFLE(3, 3, 3, 3));

            __m128 acc = _mm_mul_ps(mulMat4Pos(m0, pos), wx);
            acc = _mm_add_ps(acc, _mm_mul_ps(mulMat4Pos(m1, pos), wy));
            acc = _mm_add_ps(acc, _mm_mul_ps(mulMat4Pos(m2, pos), wz));
            acc = _mm_add_ps(acc, _mm_mul_ps(mulMat4Pos(m3, pos), ww));
            storeFloatPosPreserveW(dstPos + static_cast<size_t>(i) * 16u, acc, origW);

            const __m128 nOut = _mm_mul_ps(mulMat3Norm(m0, norm), c127);
            storePackedNormFtoi0(dstNorm + static_cast<size_t>(i) * 4u, nOut, 0.0f);
        }
    }

    void installHooks(PS2Runtime &runtime)
    {
        if (!isEnabled())
            return;

        if (subToggleEnabled("MSAE_DECOMP_VEHSKIN_A", true) && runtime.hasFunction(0x286078u))
        {
            g_origSkinA = runtime.lookupFunction(0x286078u);
            runtime.replaceFunction(0x286078u, hook286078);
        }
        if (subToggleEnabled("MSAE_DECOMP_VEHSKIN_B", true) && runtime.hasFunction(0x288718u))
        {
            g_origSkinB = runtime.lookupFunction(0x288718u);
            runtime.replaceFunction(0x288718u, hook288718);
        }
    }
} // namespace msae::decomp::vehskin
