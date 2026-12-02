#include "msae_culling.h"
#include "msae_decomp_common.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstring>
#if defined(_M_X64) || defined(__SSE__)
#include <xmmintrin.h>
#endif

namespace msae::decomp::culling
{
    namespace
    {
        PS2Runtime::RecompiledFunction g_orig253448 = nullptr;
        PS2Runtime::RecompiledFunction g_orig26BC18 = nullptr;
        PS2Runtime::RecompiledFunction g_orig26C480 = nullptr;
        PS2Runtime::RecompiledFunction g_orig202E08 = nullptr;

        [[maybe_unused]] inline void mat4MulVec4(const float m[16], const float v[4], float out[4])
        {
#if defined(_M_X64) || defined(__SSE__)
            const __m128 c0 = _mm_loadu_ps(m + 0);
            const __m128 c1 = _mm_loadu_ps(m + 4);
            const __m128 c2 = _mm_loadu_ps(m + 8);
            const __m128 c3 = _mm_loadu_ps(m + 12);
            const __m128 vv = _mm_loadu_ps(v);
            __m128 res = _mm_mul_ps(c0, _mm_shuffle_ps(vv, vv, _MM_SHUFFLE(0, 0, 0, 0)));
            res = _mm_add_ps(res, _mm_mul_ps(c1, _mm_shuffle_ps(vv, vv, _MM_SHUFFLE(1, 1, 1, 1))));
            res = _mm_add_ps(res, _mm_mul_ps(c2, _mm_shuffle_ps(vv, vv, _MM_SHUFFLE(2, 2, 2, 2))));
            res = _mm_add_ps(res, _mm_mul_ps(c3, _mm_shuffle_ps(vv, vv, _MM_SHUFFLE(3, 3, 3, 3))));
            _mm_storeu_ps(out, res);
#else
            for (int r = 0; r < 4; ++r)
            {
                out[r] = m[0 + r] * v[0] + m[4 + r] * v[1] + m[8 + r] * v[2] + m[12 + r] * v[3];
            }
#endif
        }

        inline void mat4MulMat4(const float lhs[16], const float rhs[16], float out[16])
        {
#if defined(_M_X64) || defined(__SSE__)
            const __m128 c0 = _mm_loadu_ps(lhs + 0);
            const __m128 c1 = _mm_loadu_ps(lhs + 4);
            const __m128 c2 = _mm_loadu_ps(lhs + 8);
            const __m128 c3 = _mm_loadu_ps(lhs + 12);
            for (int c = 0; c < 4; ++c)
            {
                const __m128 r = _mm_loadu_ps(rhs + c * 4);
                __m128 res = _mm_mul_ps(c0, _mm_shuffle_ps(r, r, _MM_SHUFFLE(0, 0, 0, 0)));
                res = _mm_add_ps(res, _mm_mul_ps(c1, _mm_shuffle_ps(r, r, _MM_SHUFFLE(1, 1, 1, 1))));
                res = _mm_add_ps(res, _mm_mul_ps(c2, _mm_shuffle_ps(r, r, _MM_SHUFFLE(2, 2, 2, 2))));
                res = _mm_add_ps(res, _mm_mul_ps(c3, _mm_shuffle_ps(r, r, _MM_SHUFFLE(3, 3, 3, 3))));
                _mm_storeu_ps(out + c * 4, res);
            }
#else
            for (int c = 0; c < 4; ++c)
            {
                mat4MulVec4(lhs, rhs + c * 4, out + c * 4);
            }
#endif
        }

        int32_t callGuestFloatToInt(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime, float v)
        {
            R5900Context sub = *ctx;
            sub.f[12] = v;
            callGuestAddress(0x226EC0u, rdram, &sub, runtime);
            return static_cast<int32_t>(getRegU32(&sub, 2));
        }

        // Exact 0x26BC18 body: transform quantized/world point via 0x26BA20, clamp >= gridMin,
        // divide by cellSize (0x226EC0), clamp <= gridDim - 1 (and w <= dimW), finalize via 0x26BBF0.
        void run26BC18Body(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime,
                           uint32_t gridPtr, uint32_t inPosAddr, uint32_t outCellAddr)
        {
            // Reserve 0x20 bytes of guest stack scratch for 0x26BA20 output.
            const uint32_t savedSp = getRegU32(ctx, 29);
            const uint32_t scratchAddr = savedSp - 0x20u;

            {
                R5900Context sub = *ctx;
                setRegU32(&sub, 29, scratchAddr);
                setRegU32(&sub, 4, gridPtr);
                setRegU32(&sub, 5, scratchAddr);
                setRegU32(&sub, 6, inPosAddr);
                callGuestAddress(0x26BA20u, rdram, &sub, runtime);
            }

            float pt[4];
            std::memcpy(pt, rdram + (scratchAddr & kRdramMask), sizeof(pt));
            float gridMin[4];
            std::memcpy(gridMin, rdram + ((gridPtr + 0x30u) & kRdramMask), sizeof(gridMin));

            // Clamp pt.xyz >= gridMin.xyz (exact c.olt.s gridMin, pt behavior).
            for (int i = 0; i < 3; ++i)
            {
                if (!(gridMin[i] < pt[i]))
                    pt[i] = gridMin[i];
            }

            const float dx = pt[0] - gridMin[0];
            const float dy = pt[1] - gridMin[1];
            const float dz = pt[2] - gridMin[2];

            const float cellX = readF32(rdram, gridPtr + 0x50u);
            const float cellY = readF32(rdram, gridPtr + 0x54u);
            const float cellZ = readF32(rdram, gridPtr + 0x58u);

            uint32_t cx = static_cast<uint32_t>(callGuestFloatToInt(rdram, ctx, runtime, dx / cellX));
            uint32_t cy = static_cast<uint32_t>(callGuestFloatToInt(rdram, ctx, runtime, dy / cellY));
            uint32_t cz = static_cast<uint32_t>(callGuestFloatToInt(rdram, ctx, runtime, dz / cellZ));
            uint32_t cw = readU32(rdram, outCellAddr + 0x0Cu);

            const uint32_t maxX = readU32(rdram, gridPtr + 0x60u) - 1u;
            const uint32_t maxY = readU32(rdram, gridPtr + 0x64u) - 1u;
            const uint32_t maxZ = readU32(rdram, gridPtr + 0x68u) - 1u;
            const uint32_t maxW = readU32(rdram, gridPtr + 0x6Cu);

            if (!(cx < maxX))
                cx = maxX;
            if (!(cy < maxY))
                cy = maxY;
            if (!(cz < maxZ))
                cz = maxZ;
            if (!(cw < maxW))
                cw = maxW;

            writeU32(rdram, outCellAddr + 0x00u, cx);
            writeU32(rdram, outCellAddr + 0x04u, cy);
            writeU32(rdram, outCellAddr + 0x08u, cz);
            writeU32(rdram, outCellAddr + 0x0Cu, cw);

            {
                R5900Context sub = *ctx;
                setRegU32(&sub, 4, gridPtr);
                setRegU32(&sub, 5, outCellAddr);
                callGuestAddress(0x26BBF0u, rdram, &sub, runtime);
            }
        }

        CullCameraInputs g_lastCullInputs{};

        // 0x253448: Frustum OBB corner cull (pure leaf).
        void hook253448(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
        {
            const uint32_t cornersAddr = getRegU32(ctx, 4);
            const uint32_t count = getRegU32(ctx, 5);
            const uint32_t worldMatAddr = getRegU32(ctx, 6);
            const uint32_t outMinZAddr = getRegU32(ctx, 7);

            const CullCameraInputs camInputs = readCullCameraInputs(rdram);
            g_lastCullInputs = camInputs;
            const float nearZ = camInputs.nearZ;
            const float farZ = camInputs.farZ;

            float worldMat[16];
            const float *worldPtr = nullptr;
            if (worldMatAddr != 0u)
            {
                std::memcpy(worldMat, rdram + (worldMatAddr & kRdramMask), sizeof(worldMat));
                worldPtr = worldMat;
            }

            const auto *cornersPtr = reinterpret_cast<const float(*)[4]>(rdram + (cornersAddr & kRdramMask));
            const float (&viewMat)[16] = camInputs.viewMat;
            const float (&planes)[4][4] = camInputs.frustumPlanes;

            if (diffVerifyEnabled() && g_orig253448)
            {
                globalDiffStats().checks.fetch_add(1u, std::memory_order_relaxed);
                const float preMinZ = (outMinZAddr != 0u) ? readF32(rdram, outMinZAddr) : 0.0f;

                R5900Context origCtx = *ctx;
                callGuestFunction(g_orig253448, 0x253448u, rdram, &origCtx, runtime);
                const uint32_t guestRet = getRegU32(&origCtx, 2);
                const float guestMinZ = (outMinZAddr != 0u) ? readF32(rdram, outMinZAddr) : 0.0f;

                float decompMinZ = preMinZ;
                const uint32_t decompRet = frustumCullCorners(
                    viewMat, planes, nearZ, farZ, cornersPtr, count, worldPtr,
                    (outMinZAddr != 0u) ? &decompMinZ : nullptr);

                if (guestRet != decompRet)
                {
                    logDiffMismatch("cull_253448", 0x253448u, "ret", guestRet, decompRet);
                }
                else if (outMinZAddr != 0u && !floatBitsNear(guestMinZ, decompMinZ, 2u))
                {
                    logDiffMismatch("cull_253448", 0x253448u, "minZ",
                                    f32ToBits(guestMinZ), f32ToBits(decompMinZ));
                }

                if (outMinZAddr != 0u)
                    writeF32(rdram, outMinZAddr, decompMinZ);
                setReturnU32(ctx, decompRet);
                finishHookReturn(ctx);
                return;
            }

            float minZ = (outMinZAddr != 0u) ? readF32(rdram, outMinZAddr) : 0.0f;
            const float effectiveFarZ = applyDrawDistanceScale(farZ, configuredDrawDistScale());
            const uint32_t visible = frustumCullCorners(
                viewMat, planes, nearZ, effectiveFarZ, cornersPtr, count, worldPtr,
                (outMinZAddr != 0u) ? &minZ : nullptr);
            if (outMinZAddr != 0u)
                writeF32(rdram, outMinZAddr, minZ);
            setReturnU32(ctx, visible);
            finishHookReturn(ctx);
        }

        // 0x26BC18: World-to-clamped 3D spatial grid cell coordinate mapper.
        void hook26BC18(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
        {
            const uint32_t gridPtr = getRegU32(ctx, 4);
            const uint32_t inPosAddr = getRegU32(ctx, 5);
            const uint32_t outCellAddr = getRegU32(ctx, 6);

            run26BC18Body(rdram, ctx, runtime, gridPtr, inPosAddr, outCellAddr);
            finishHookReturn(ctx);
        }

        // 0x26C480: 3D spatial grid AABB cell collector with 18.14 fixed-point overlap filter.
        void hook26C480(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
        {
            const uint32_t gridPtr = getRegU32(ctx, 4);
            const uint32_t outArrayAddr = getRegU32(ctx, 5);
            const uint32_t maxOut = getRegU32(ctx, 6);
            const uint32_t minQAddr = getRegU32(ctx, 7);
            const uint32_t maxQAddr = getRegU32(ctx, 8);
            const uint32_t outCountAddr = getRegU32(ctx, 9);

            const uint32_t padX = readU32(rdram, gridPtr + 0x80u);
            const uint32_t padY = readU32(rdram, gridPtr + 0x84u);
            const uint32_t padZ = readU32(rdram, gridPtr + 0x88u);
            const uint32_t padW = readU32(rdram, gridPtr + 0x8Cu);

            const int32_t minQ[4] = {
                readS32(rdram, minQAddr + 0x00u),
                readS32(rdram, minQAddr + 0x04u),
                readS32(rdram, minQAddr + 0x08u),
                readS32(rdram, minQAddr + 0x0Cu),
            };
            const int32_t maxQ[4] = {
                readS32(rdram, maxQAddr + 0x00u),
                readS32(rdram, maxQAddr + 0x04u),
                readS32(rdram, maxQAddr + 0x08u),
                readS32(rdram, maxQAddr + 0x0Cu),
            };

            // Use guest stack scratch to call 0x26BC18 for padded min/max corners.
            const uint32_t savedSp = getRegU32(ctx, 29);
            const uint32_t scratchBase = savedSp - 0x40u;
            const uint32_t minPadAddr = scratchBase + 0x00u;
            const uint32_t maxPadAddr = scratchBase + 0x10u;
            const uint32_t minCellAddr = scratchBase + 0x20u;
            const uint32_t maxCellAddr = scratchBase + 0x30u;

            writeU32(rdram, minPadAddr + 0x00u, static_cast<uint32_t>(minQ[0]) - padX);
            writeU32(rdram, minPadAddr + 0x04u, static_cast<uint32_t>(minQ[1]) - padY);
            writeU32(rdram, minPadAddr + 0x08u, static_cast<uint32_t>(minQ[2]) - padZ);
            writeU32(rdram, minPadAddr + 0x0Cu, static_cast<uint32_t>(minQ[3]) - padW);

            writeU32(rdram, maxPadAddr + 0x00u, static_cast<uint32_t>(maxQ[0]) + padX);
            writeU32(rdram, maxPadAddr + 0x04u, static_cast<uint32_t>(maxQ[1]) + padY);
            writeU32(rdram, maxPadAddr + 0x08u, static_cast<uint32_t>(maxQ[2]) + padZ);
            writeU32(rdram, maxPadAddr + 0x0Cu, static_cast<uint32_t>(maxQ[3]) + padW);

            writeU32(rdram, minCellAddr + 0x0Cu, 0u);
            writeU32(rdram, maxCellAddr + 0x0Cu, 0u);

            {
                R5900Context sub = *ctx;
                setRegU32(&sub, 29, scratchBase);
                run26BC18Body(rdram, &sub, runtime, gridPtr, minPadAddr, minCellAddr);
                run26BC18Body(rdram, &sub, runtime, gridPtr, maxPadAddr, maxCellAddr);
            }

            const uint32_t minCellX = readU32(rdram, minCellAddr + 0x00u);
            const uint32_t minCellY = readU32(rdram, minCellAddr + 0x04u);
            const uint32_t minCellZ = readU32(rdram, minCellAddr + 0x08u);
            const uint32_t maxCellX = readU32(rdram, maxCellAddr + 0x00u);
            const uint32_t maxCellY = readU32(rdram, maxCellAddr + 0x04u);
            const uint32_t maxCellZ = readU32(rdram, maxCellAddr + 0x08u);

            writeU32(rdram, outCountAddr, 0u);

            if (maxCellY < minCellY)
            {
                finishHookReturn(ctx);
                return;
            }

            const float spanX = readF32(rdram, gridPtr + 0x40u) - readF32(rdram, gridPtr + 0x30u);
            const float spanY = readF32(rdram, gridPtr + 0x44u) - readF32(rdram, gridPtr + 0x34u);
            const float spanZ = readF32(rdram, gridPtr + 0x48u) - readF32(rdram, gridPtr + 0x38u);

            constexpr float kScale2Pow30 = 1073741824.0f; // 0x4E800000
            const int32_t scaleX = static_cast<int32_t>((readF32(rdram, gridPtr + 0x50u) / spanX) * kScale2Pow30);
            const int32_t scaleY = static_cast<int32_t>((readF32(rdram, gridPtr + 0x54u) / spanY) * kScale2Pow30);
            const int32_t scaleZ = static_cast<int32_t>((readF32(rdram, gridPtr + 0x58u) / spanZ) * kScale2Pow30);

            const uint32_t dimX = readU32(rdram, gridPtr + 0x60u);
            const uint32_t dimZ = readU32(rdram, gridPtr + 0x68u);
            const uint32_t cellTableAddr = readU32(rdram, gridPtr + 0x20u);

            uint32_t yStrideBase = minCellY * dimZ;
            for (uint32_t y = minCellY;; ++y)
            {
                if (!(maxCellZ < minCellZ))
                {
                    for (uint32_t z = minCellZ;; ++z)
                    {
                        uint32_t cellIdx = dimX * (z + yStrideBase) + minCellX;
                        if (!(maxCellX < minCellX))
                        {
                            for (uint32_t x = minCellX;; ++x)
                            {
                                const uint32_t cellPtr = readU32(rdram, cellTableAddr + (cellIdx << 2));
                                ++cellIdx;
                                if (cellPtr != 0u)
                                {
                                    const int32_t extX = static_cast<int32_t>(readS16(rdram, cellPtr + 4u)) << 14;
                                    const int32_t extY = static_cast<int32_t>(readS16(rdram, cellPtr + 6u)) << 14;
                                    const int32_t extZ = static_cast<int32_t>(readS16(rdram, cellPtr + 8u)) << 14;

                                    const int32_t yBase = static_cast<int32_t>(y) * scaleY;
                                    const bool yPass = !(((yBase + scaleY + extY) >> 14) < minQ[1]) &&
                                                       !(maxQ[1] < ((yBase - extY) >> 14));
                                    if (yPass)
                                    {
                                        const int32_t xBase = static_cast<int32_t>(x) * scaleX;
                                        const bool xPass = !(((xBase + scaleX + extX) >> 14) < minQ[0]) &&
                                                           !(maxQ[0] < ((xBase - extX) >> 14));
                                        if (xPass)
                                        {
                                            const int32_t zBase = static_cast<int32_t>(z) * scaleZ;
                                            const bool zPass = !(((zBase + scaleZ + extZ) >> 14) < minQ[2]) &&
                                                               !(maxQ[2] < ((zBase - extZ) >> 14));
                                            if (zPass)
                                            {
                                                const uint32_t curCount = readU32(rdram, outCountAddr);
                                                if (curCount < maxOut)
                                                {
                                                    writeU32(rdram, outArrayAddr + (curCount << 2), cellPtr);
                                                    writeU32(rdram, outCountAddr, curCount + 1u);
                                                }
                                            }
                                        }
                                    }
                                }
                                if (x == maxCellX)
                                    break;
                            }
                        }
                        if (z == maxCellZ)
                            break;
                    }
                }
                if (y == maxCellY)
                    break;
                yStrideBase += dimZ;
            }

            finishHookReturn(ctx);
        }

        // 0x202E08: Pure-leaf OBB-vs-OBB directional projection overlap classifier.
        void hook202E08(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
        {
            const uint32_t dirAddr = getRegU32(ctx, 5);
            const uint32_t matAAddr = getRegU32(ctx, 6);
            const uint32_t halfAAddr = getRegU32(ctx, 7);
            const uint32_t matBAddr = getRegU32(ctx, 8);
            const uint32_t halfBAddr = getRegU32(ctx, 9);

            float dirVec[4], matA[16], halfA[3], matB[16], halfB[3];
            std::memcpy(dirVec, rdram + (dirAddr & kRdramMask), sizeof(dirVec));
            std::memcpy(matA, rdram + (matAAddr & kRdramMask), sizeof(matA));
            std::memcpy(halfA, rdram + (halfAAddr & kRdramMask), sizeof(halfA));
            std::memcpy(matB, rdram + (matBAddr & kRdramMask), sizeof(matB));
            std::memcpy(halfB, rdram + (halfBAddr & kRdramMask), sizeof(halfB));

            if (diffVerifyEnabled() && g_orig202E08)
            {
                globalDiffStats().checks.fetch_add(1u, std::memory_order_relaxed);
                R5900Context origCtx = *ctx;
                callGuestFunction(g_orig202E08, 0x202E08u, rdram, &origCtx, runtime);
                const int32_t guestRet = static_cast<int32_t>(getRegU32(&origCtx, 2));

                float scratchCorners[8][4] = {};
                const int32_t decompRet = testObbDirectionalOverlap(
                    dirVec, matA, halfA, matB, halfB, scratchCorners);
                if (guestRet != decompRet)
                {
                    logDiffMismatch("cull_202E08", 0x202E08u, "ret",
                                    static_cast<uint32_t>(guestRet), static_cast<uint32_t>(decompRet));
                }

                // Preserve 0x32F080 scratch side-effect identically (final halfB 8 corners).
                for (int i = 0; i < 8; ++i)
                {
                    const uint32_t dst = 0x32F080u + static_cast<uint32_t>(i) * 16u;
                    writeF32(rdram, dst + 0u, scratchCorners[i][0]);
                    writeF32(rdram, dst + 4u, scratchCorners[i][1]);
                    writeF32(rdram, dst + 8u, scratchCorners[i][2]);
                }
                setReturnS32(ctx, decompRet);
                finishHookReturn(ctx);
                return;
            }

            float scratchCorners[8][4] = {};
            const int32_t res = testObbDirectionalOverlap(
                dirVec, matA, halfA, matB, halfB, scratchCorners);
            for (int i = 0; i < 8; ++i)
            {
                const uint32_t dst = 0x32F080u + static_cast<uint32_t>(i) * 16u;
                writeF32(rdram, dst + 0u, scratchCorners[i][0]);
                writeF32(rdram, dst + 4u, scratchCorners[i][1]);
                writeF32(rdram, dst + 8u, scratchCorners[i][2]);
            }
            setReturnS32(ctx, res);
            finishHookReturn(ctx);
        }
    } // namespace

    bool isEnabled()
    {
        static const bool autoEnable = (configuredDrawDistScale() != 1.0f);
        static const bool enabled = moduleToggleEnabled("MSAE_DECOMP_CULLING", autoEnable);
        return enabled;
    }

    float applyDrawDistanceScale(float farZ, float drawDistScale)
    {
        if (drawDistScale == 1.0f || drawDistScale <= 0.0f)
            return farZ;
        return farZ * drawDistScale;
    }

    uint32_t frustumCullCorners(const float viewMat[16],
                                const float frustumPlanes[4][4],
                                float nearZ,
                                float farZ,
                                const float (*corners)[4],
                                uint32_t count,
                                const float worldMat[16],
                                float *outMinZ)
    {
        float xform[16];
        if (worldMat != nullptr)
        {
            mat4MulMat4(viewMat, worldMat, xform);
        }
        else
        {
            std::memcpy(xform, viewMat, sizeof(xform));
        }

        uint32_t insidePlaneMask = 0u; // $t4
        uint32_t insideDepthMask = 0u; // $t6
        uint32_t visible = 0u;         // $t7
        uint32_t bit = 1u;             // $t5
        float minZ = nearZ;

        float corner0[4] = {};
        float corner7[4] = {};
        float lastCorner[4] = {};

#if defined(_M_X64) || defined(__SSE__)
        const __m128 xf0 = _mm_loadu_ps(xform + 0);
        const __m128 xf1 = _mm_loadu_ps(xform + 4);
        const __m128 xf2 = _mm_loadu_ps(xform + 8);
        const __m128 xf3 = _mm_loadu_ps(xform + 12);

        __m128 px = _mm_loadu_ps(frustumPlanes[0]);
        __m128 py = _mm_loadu_ps(frustumPlanes[1]);
        __m128 pz = _mm_loadu_ps(frustumPlanes[2]);
        __m128 pw = _mm_loadu_ps(frustumPlanes[3]);
        _MM_TRANSPOSE4_PS(px, py, pz, pw);
        const __m128 vZero = _mm_setzero_ps();
#endif

        for (uint32_t i = 0u; i < count; ++i)
        {
            alignas(16) float v[4];
#if defined(_M_X64) || defined(__SSE__)
            const __m128 vv = _mm_add_ps(
                _mm_add_ps(_mm_mul_ps(xf0, _mm_set1_ps(corners[i][0])),
                           _mm_mul_ps(xf1, _mm_set1_ps(corners[i][1]))),
                _mm_add_ps(_mm_mul_ps(xf2, _mm_set1_ps(corners[i][2])), xf3));
            _mm_store_ps(v, vv);
#else
            const float inPt[4] = {corners[i][0], corners[i][1], corners[i][2], 1.0f};
            mat4MulVec4(xform, inPt, v);
#endif
            std::memcpy(lastCorner, v, sizeof(v));

            if (i == 0u)
            {
                std::memcpy(corner0, v, sizeof(v));
            }
            else if (i == 7u)
            {
                std::memcpy(corner7, v, sizeof(v));
            }

            if (insidePlaneMask == 0u || insideDepthMask == 0u)
            {
#if defined(_M_X64) || defined(__SSE__)
                const __m128 vx = _mm_shuffle_ps(vv, vv, _MM_SHUFFLE(0, 0, 0, 0));
                const __m128 vy = _mm_shuffle_ps(vv, vv, _MM_SHUFFLE(1, 1, 1, 1));
                const __m128 vz = _mm_shuffle_ps(vv, vv, _MM_SHUFFLE(2, 2, 2, 2));
                const __m128 vw = _mm_shuffle_ps(vv, vv, _MM_SHUFFLE(3, 3, 3, 3));
                const __m128 dots = _mm_add_ps(
                    _mm_add_ps(_mm_mul_ps(px, vx), _mm_mul_ps(py, vy)),
                    _mm_add_ps(_mm_mul_ps(pz, vz), _mm_mul_ps(pw, vw)));
                if (_mm_movemask_ps(_mm_cmplt_ps(dots, vZero)) == 0)
                {
                    insidePlaneMask |= bit;
                }
#else
                insidePlaneMask |= bit;
                for (uint32_t p = 0u; p < 4u; ++p)
                {
                    const float dot = v[0] * frustumPlanes[p][0] +
                                      v[1] * frustumPlanes[p][1] +
                                      v[2] * frustumPlanes[p][2] +
                                      v[3] * frustumPlanes[p][3];
                    if (dot < 0.0f)
                    {
                        insidePlaneMask &= ~bit;
                        break;
                    }
                }
#endif
                if (nearZ < v[2] && v[2] < farZ)
                {
                    insideDepthMask |= bit;
                }
            }

            if (!(minZ < v[2]))
            {
                minZ = v[2];
            }

            bit = (bit << 1) & 0xFEu;
        }

        if (insidePlaneMask != 0u && insideDepthMask != 0u)
        {
            visible = 1u;
            if (outMinZ != nullptr)
            {
                *outMinZ = minZ;
            }
        }

        if (visible == 0u)
        {
            // Fallback: bounding-sphere contains camera origin check.
            const float midX = (corner0[0] + corner7[0]) * 0.5f;
            const float midY = (corner0[1] + corner7[1]) * 0.5f;
            const float midZ = (corner0[2] + corner7[2]) * 0.5f;
            const float centerDistSq = midX * midX + midY * midY + midZ * midZ;

            const float rx = lastCorner[0] - corner0[0];
            const float ry = lastCorner[1] - corner0[1];
            const float rz = lastCorner[2] - corner0[2];
            const float spanSq = rx * rx + ry * ry + rz * rz;

            if (centerDistSq < spanSq)
            {
                visible = 1u;
            }
        }

        return visible;
    }

    int32_t testObbDirectionalOverlap(const float dirVec[4],
                                      const float matA[16],
                                      const float halfExtA[3],
                                      const float matB[16],
                                      const float halfExtB[3],
                                      float scratchCornersOut[8][4])
    {
        // Build orthonormal basis B from dirVec (Z axis), Y = (0,1,0), X = Z x Y, origin = matA.col3.
        const float lenSq = dirVec[0] * dirVec[0] + dirVec[1] * dirVec[1] + dirVec[2] * dirVec[2];
        const float invLen = 1.0f / std::sqrt(lenSq);
        const float zAxis[3] = {dirVec[0] * invLen, dirVec[1] * invLen, dirVec[2] * invLen};
        const float yAxis[3] = {0.0f, 1.0f, 0.0f};
        // vopmula/vopmsub: vf02 (zAxis) x vf01 (yAxis) = (z.y*y.z - z.z*y.y, z.z*y.x - z.x*y.z, z.x*y.y - z.y*y.x)
        const float xAxis[3] = {
            zAxis[1] * yAxis[2] - zAxis[2] * yAxis[1],
            zAxis[2] * yAxis[0] - zAxis[0] * yAxis[2],
            zAxis[0] * yAxis[1] - zAxis[1] * yAxis[0],
        };
        const float origin[3] = {matA[12], matA[13], matA[14]};

        auto fillCorners = [](const float h[3], float out[8][4])
        {
            out[0][0] = +h[0]; out[0][1] = +h[1]; out[0][2] = +h[2]; out[0][3] = 0.0f;
            out[1][0] = -h[0]; out[1][1] = +h[1]; out[1][2] = +h[2]; out[1][3] = 0.0f;
            out[2][0] = +h[0]; out[2][1] = -h[1]; out[2][2] = +h[2]; out[2][3] = 0.0f;
            out[3][0] = +h[0]; out[3][1] = +h[1]; out[3][2] = -h[2]; out[3][3] = 0.0f;
            out[4][0] = -h[0]; out[4][1] = -h[1]; out[4][2] = +h[2]; out[4][3] = 0.0f;
            out[5][0] = +h[0]; out[5][1] = -h[1]; out[5][2] = -h[2]; out[5][3] = 0.0f;
            out[6][0] = -h[0]; out[6][1] = +h[1]; out[6][2] = -h[2]; out[6][3] = 0.0f;
            out[7][0] = -h[0]; out[7][1] = -h[1]; out[7][2] = -h[2]; out[7][3] = 0.0f;
        };

        auto transformBoxToBasis = [&](const float m[16], const float h[3],
                                       float outPts[8][4], float outCenter[3])
        {
            float localCorners[8][4];
            fillCorners(h, localCorners);
            if (scratchCornersOut != nullptr)
            {
                std::memcpy(scratchCornersOut, localCorners, sizeof(localCorners));
            }

            // Relative basis matrix: col c = (dot(xAxis, m.col[c]), dot(yAxis, m.col[c]), dot(zAxis, m.col[c]))
            float rel[4][3];
            for (int c = 0; c < 3; ++c)
            {
                const float *col = m + c * 4;
                rel[c][0] = xAxis[0] * col[0] + xAxis[1] * col[1] + xAxis[2] * col[2];
                rel[c][1] = yAxis[0] * col[0] + yAxis[1] * col[1] + yAxis[2] * col[2];
                rel[c][2] = zAxis[0] * col[0] + zAxis[1] * col[1] + zAxis[2] * col[2];
            }
            const float dt[3] = {m[12] - origin[0], m[13] - origin[1], m[14] - origin[2]};
            rel[3][0] = xAxis[0] * dt[0] + xAxis[1] * dt[1] + xAxis[2] * dt[2];
            rel[3][1] = yAxis[0] * dt[0] + yAxis[1] * dt[1] + yAxis[2] * dt[2];
            rel[3][2] = zAxis[0] * dt[0] + zAxis[1] * dt[1] + zAxis[2] * dt[2];

            outCenter[0] = rel[3][0];
            outCenter[1] = rel[3][1];
            outCenter[2] = rel[3][2];

#if defined(_M_X64) || defined(__SSE__)
            const __m128 r0 = _mm_set_ps(0.0f, rel[0][2], rel[0][1], rel[0][0]);
            const __m128 r1 = _mm_set_ps(0.0f, rel[1][2], rel[1][1], rel[1][0]);
            const __m128 r2 = _mm_set_ps(0.0f, rel[2][2], rel[2][1], rel[2][0]);
            const __m128 r3 = _mm_set_ps(0.0f, rel[3][2], rel[3][1], rel[3][0]);
            for (int i = 0; i < 8; ++i)
            {
                const __m128 lc = _mm_loadu_ps(localCorners[i]);
                const __m128 pt = _mm_add_ps(
                    _mm_add_ps(_mm_mul_ps(r0, _mm_shuffle_ps(lc, lc, _MM_SHUFFLE(0, 0, 0, 0))),
                               _mm_mul_ps(r1, _mm_shuffle_ps(lc, lc, _MM_SHUFFLE(1, 1, 1, 1)))),
                    _mm_add_ps(_mm_mul_ps(r2, _mm_shuffle_ps(lc, lc, _MM_SHUFFLE(2, 2, 2, 2))), r3));
                _mm_storeu_ps(outPts[i], pt);
            }
#else
            for (int i = 0; i < 8; ++i)
            {
                for (int k = 0; k < 3; ++k)
                {
                    outPts[i][k] = rel[0][k] * localCorners[i][0] +
                                   rel[1][k] * localCorners[i][1] +
                                   rel[2][k] * localCorners[i][2] +
                                   rel[3][k];
                }
                outPts[i][3] = 0.0f;
            }
#endif
        };

        float ptsA[8][4], ptsB[8][4];
        float centerA[3], centerB[3];
        transformBoxToBasis(matA, halfExtA, ptsA, centerA);
        transformBoxToBasis(matB, halfExtB, ptsB, centerB);

        float minXA = 9999.0f;  // 0x461C3C00
        float maxXA = -9999.0f; // 0xC61C3C00
        float minXB = 9999.0f;
        float maxXB = -9999.0f;
        int32_t frontCountB = 0;

        for (int i = 0; i < 8; ++i)
        {
            const float xa = ptsA[i][0];
            if (maxXA < xa)
                maxXA = xa;
            if (xa < minXA)
                minXA = xa;

            if (0.0f < ptsB[i][2])
                ++frontCountB;

            const float xb = ptsB[i][0];
            if (maxXB < xb)
                maxXB = xb;
            if (xb < minXB)
                minXB = xb;
        }

        if (frontCountB >= 8)
            return 0;
        if (!(minXB < maxXA))
            return 0;
        if (!(minXA < maxXB))
            return 0;

        if (frontCountB > 0)
        {
            if (0.0f < centerB[2])
                return 0;
            return 3;
        }
        if (minXB < minXA)
            return -1;
        if (maxXA < maxXB)
            return 1;
        return 2;
    }

    CullCameraInputs readCullCameraInputs(const uint8_t *rdram)
    {
        CullCameraInputs out{};
        if (rdram == nullptr)
            return out;

        const uint32_t camPtr = readU32(rdram, 0x32C4D8u);
        out.camPtr = camPtr;
        if (camPtr != 0u)
        {
            out.fovY = readF32(rdram, camPtr + 0xC0u);
            out.nearZ = readF32(rdram, camPtr + 0xC4u);
            out.farZ = readF32(rdram, camPtr + 0xC8u);
            out.valid = true;
        }
        std::memcpy(out.viewMat, rdram + 0x331C40u, sizeof(out.viewMat));
        std::memcpy(out.frustumPlanes, rdram + 0x331CC0u, sizeof(out.frustumPlanes));
        return out;
    }

    const CullCameraInputs &lastCullCameraInputs()
    {
        return g_lastCullInputs;
    }

    void installHooks(PS2Runtime &runtime)
    {
        if (!isEnabled())
            return;

        g_orig253448 = runtime.lookupFunction(0x253448u);
        g_orig26BC18 = runtime.lookupFunction(0x26BC18u);
        g_orig26C480 = runtime.lookupFunction(0x26C480u);
        g_orig202E08 = runtime.lookupFunction(0x202E08u);

        if (g_orig253448)
            runtime.replaceFunction(0x253448u, hook253448);
        if (g_orig26BC18)
            runtime.replaceFunction(0x26BC18u, hook26BC18);
        if (g_orig26C480)
            runtime.replaceFunction(0x26C480u, hook26C480);
        if (g_orig202E08)
            runtime.replaceFunction(0x202E08u, hook202E08);
    }
} // namespace msae::decomp::culling
