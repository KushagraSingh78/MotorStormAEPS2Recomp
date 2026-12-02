#include "msae_shadows.h"
#include "msae_decomp_common.h"
#include "msae_lighting.h"
#include "runtime/gs/gs_shadow_bridge.h"

#include <algorithm>
#include <cmath>
#include <cstring>

namespace msae::decomp::shadows
{
    namespace
    {
        PS2Runtime::RecompiledFunction g_orig158E98 = nullptr;
        PS2Runtime::RecompiledFunction g_orig1794C0 = nullptr;

        BlobShadowPassSnapshot g_lastPassSnapshot{};

        inline float rsqrtNormalize3(float x, float y, float z, float out[3])
        {
            const float lenSq = x * x + y * y + z * z;
            const float inv = 1.0f / std::sqrt(lenSq);
            out[0] = x * inv;
            out[1] = y * inv;
            out[2] = z * inv;
            return inv;
        }

        // Isolated draw-submission seam matching 0x179B4C..0x179BA4 / 0x179BE4..0x179C3C.
        // Kept cleanly isolated so a future native GL directional shadow map can
        // suppress the PS2 blob-shadow draw calls without altering culling/caching state.
        void submitProjectedBlobShadowQuads(uint8_t *rdram,
                                            R5900Context *ctx,
                                            PS2Runtime *runtime,
                                            uint32_t vehPtr,
                                            uint32_t shadowMatPtr,
                                            uint32_t scaleMatStackAddr)
        {
            const uint32_t vertCount = readU32(rdram, vehPtr + 0xCA4u);
            if (vertCount == 0u)
                return;

            {
                R5900Context sub = *ctx;
                setRegU32(&sub, 4, scaleMatStackAddr);
                setRegU32(&sub, 5, 0u);
                callGuestAddress(0x253E90u, rdram, &sub, runtime);
            }
            {
                R5900Context sub = *ctx;
                sub.f[12] = -0.05f; // 0xBD4CCCCD
                callGuestAddress(0x253E38u, rdram, &sub, runtime);
            }
            {
                R5900Context sub = *ctx;
                setRegU32(&sub, 4, shadowMatPtr);
                setRegU32(&sub, 5, 1u);
                callGuestAddress(0x24E2F8u, rdram, &sub, runtime);
            }
            {
                const uint32_t curCount = readU32(rdram, vehPtr + 0xCA4u);
                const uint32_t submitCount = (curCount < 0x41u) ? curCount : 0x41u;
                const uint32_t vertBufAddr = readU32(rdram, vehPtr + 0xCA8u);
                const uint32_t rendererPtr = readU32(rdram, 0x32C138u); // $gp - 0x24B8

                R5900Context sub = *ctx;
                setRegU32(&sub, 4, rendererPtr);
                setRegU32(&sub, 5, vertBufAddr);
                setRegU32(&sub, 6, submitCount);
                callGuestAddress(0x2460B0u, rdram, &sub, runtime);
            }
            {
                R5900Context sub = *ctx;
                sub.f[12] = 0.0f;
                callGuestAddress(0x253E38u, rdram, &sub, runtime);
            }
        }

        void recordShadowSnapshot(uint32_t vehPtr,
                                  uint32_t shadowMatPtr,
                                  const float origin[4],
                                  const float uvBasis[4],
                                  float alpha,
                                  uint32_t submittedVertCount,
                                  bool usedFrameCache)
        {
            const uint32_t idx = g_lastPassSnapshot.submittedCount;
            if (idx < BlobShadowPassSnapshot::kMaxEntries)
            {
                BlobShadowEntrySnapshot &entry = g_lastPassSnapshot.entries[idx];
                entry.vehiclePtr = vehPtr;
                entry.materialPtr = shadowMatPtr;
                std::memcpy(entry.origin, origin, sizeof(entry.origin));
                std::memcpy(entry.uvBasis, uvBasis, sizeof(entry.uvBasis));
                entry.alpha = alpha;
                entry.submittedVertCount = submittedVertCount;
                entry.usedFrameCache = usedFrameCache;
            }
            g_lastPassSnapshot.submittedCount = idx + 1u;
        }

        // Exact 1:1 decompilation of sub_001794C0 (renderVehicleProjectedBlobShadow).
        void run1794C0Body(uint8_t *rdram,
                           R5900Context *ctx,
                           PS2Runtime *runtime,
                           uint32_t vehPtr,
                           uint32_t shadowMatPtr,
                           uint32_t shadowParamsPtr)
        {
            // Reserve the same 0x1920-byte stack frame layout as SCES_555.73 0x1794C0 so guest
            // callees (0x2507A8, 0x253E90) receive valid guest RDRAM scratch buffers.
            const uint32_t savedSp = getRegU32(ctx, 29);
            const uint32_t frameSp = savedSp - 0x1920u;

            R5900Context frameCtx = *ctx;
            setRegU32(&frameCtx, 29, frameSp);

            // 0x1794E8: query track/ground contact triangles beneath vehicle.
            {
                R5900Context sub = frameCtx;
                callGuestAddress(0x106CA0u, rdram, &sub, runtime);
            }
            uint32_t groundResPtr = 0u;
            {
                R5900Context sub = frameCtx;
                setRegU32(&sub, 4, readU32(rdram, vehPtr + 0x170u));
                callGuestAddress(0x269F48u, rdram, &sub, runtime);
                groundResPtr = getRegU32(&sub, 2);
            }

            if (readU32(rdram, groundResPtr + 0x0Cu) == 0u)
                return;

            // Populate diagonal matrix diag(4, 4, 1, 1) at frameSp + 0x00..0x3F.
            float scaleMat[16] = {};
            scaleMat[0] = 4.0f;
            scaleMat[5] = 4.0f;
            scaleMat[10] = 1.0f;
            scaleMat[15] = 1.0f;
            std::memcpy(rdram + (frameSp & kRdramMask), scaleMat, sizeof(scaleMat));

            const uint32_t frameCounter = readU32(rdram, 0x32C1E0u); // $gp - 0x2410
            const uint32_t cachedFrame = readU32(rdram, vehPtr + 0xCA0u);

            // 0x179558 -> 0x179BB4: cached per-frame path.
            if (cachedFrame == frameCounter)
            {
                R5900Context sub = frameCtx;
                sub.f[12] = 0.0f;
                setRegU32(&sub, 4, vehPtr + 0xC80u);
                setRegU32(&sub, 5, vehPtr + 0xC90u);
                setRegU32(&sub, 6, 0u);
                setRegU32(&sub, 7, 0u);
                callGuestAddress(0x2537D8u, rdram, &sub, runtime);
                const uint32_t vis = getRegU32(&sub, 2);
                if ((vis & 1u) != 0u)
                {
                    const uint32_t cnt = readU32(rdram, vehPtr + 0xCA4u);
                    if (cnt != 0u)
                    {
                        float origin[4] = {};
                        float uvBasis[4] = {};
                        std::memcpy(origin, rdram + 0x330B50u, sizeof(origin));
                        std::memcpy(uvBasis, rdram + 0x330B60u, sizeof(uvBasis));
                        submitProjectedBlobShadowQuads(rdram, &frameCtx, runtime, vehPtr, shadowMatPtr, frameSp);
                        recordShadowSnapshot(vehPtr, shadowMatPtr, origin, uvBasis, 0.0f,
                                             (cnt < 0x41u) ? cnt : 0x41u, true);
                    }
                }
                return;
            }

            // 0x179588..0x179704: copy up to 128 ground triangles (3 qwords each) to frameSp + 0x40
            // and update vehicle AABB at veh+0xC80 / veh+0xC90 using the exact guest comparison.
            const float initMin = readF32(rdram, 0x328764u);
            const float initMax = readF32(rdram, 0x328768u);

            uint32_t triCount = readU32(rdram, groundResPtr + 0x0Cu);
            if (triCount >= 0x81u)
                triCount = 0x80u;

            if (triCount != 0u)
            {
                const uint32_t triArrayPtr = readU32(rdram, groundResPtr + 0x08u);
                float vertsBuf[128u * 3u][4];
                uint32_t dstVertIdx = 0u;
                for (uint32_t t = 0u; t < triCount; ++t)
                {
                    const uint32_t srcTriBase = triArrayPtr + (t << 6);
                    for (uint32_t v = 0u; v < 3u; ++v)
                    {
                        const uint32_t srcVertAddr = srcTriBase + 0x10u + (v << 4);
                        const uint32_t dstVertAddr = frameSp + 0x40u + (dstVertIdx << 4);
                        std::memcpy(rdram + (dstVertAddr & kRdramMask),
                                    rdram + (srcVertAddr & kRdramMask),
                                    16u);
                        std::memcpy(vertsBuf[dstVertIdx], rdram + (srcVertAddr & kRdramMask), 16u);
                        ++dstVertIdx;
                    }
                }

                float outMin[3] = {};
                float outMax[3] = {};
                accumulateShadowBoundsExact(vertsBuf, dstVertIdx, initMin, initMax, outMin, outMax);
                writeF32(rdram, vehPtr + 0xC80u, outMin[0]);
                writeF32(rdram, vehPtr + 0xC84u, outMin[1]);
                writeF32(rdram, vehPtr + 0xC88u, outMin[2]);
                writeF32(rdram, vehPtr + 0xC90u, outMax[0]);
                writeF32(rdram, vehPtr + 0xC94u, outMax[1]);
                writeF32(rdram, vehPtr + 0xC98u, outMax[2]);
            }

            // 0x179708..0x17977C: player check, frustum cull, and camera-below-shadow early-out.
            const uint32_t playerInfoPtr = readU32(rdram, vehPtr + 0xC74u);
            const uint32_t isPlayer = static_cast<uint32_t>((readS32(rdram, playerInfoPtr + 0x2Cu) >> 1) & 1);
            uint32_t vis = 1u;
            if (isPlayer == 0u)
            {
                R5900Context sub = frameCtx;
                sub.f[12] = 0.0f;
                setRegU32(&sub, 4, vehPtr + 0xC80u);
                setRegU32(&sub, 5, vehPtr + 0xC90u);
                setRegU32(&sub, 6, 0u);
                setRegU32(&sub, 7, 0u);
                callGuestAddress(0x2537D8u, rdram, &sub, runtime);
                vis = getRegU32(&sub, 2);
            }

            const uint32_t activeCamPtr = readU32(rdram, 0x32C4E0u);
            const float camPosY = readF32(rdram, activeCamPtr + 0x74u);
            const float shadowMinY = readF32(rdram, vehPtr + 0xC84u);
            if (camPosY < shadowMinY && isPlayer == 0u)
                return;
            if ((vis & 1u) == 0u)
                return;

            // 0x179784..0x1798CC: base center position (+ 2-wheel vehicle lateral adjustment).
            float vehPos[3] = {
                readF32(rdram, vehPtr + 0x90u),
                readF32(rdram, vehPtr + 0x94u),
                readF32(rdram, vehPtr + 0x98u),
            };
            const uint32_t wheelCountU = readU32(rdram, vehPtr + 0x1A8u);
            if (wheelCountU == 2u)
            {
                const float sideX = readF32(rdram, vehPtr + 0x60u);
                const float sideZ = readF32(rdram, vehPtr + 0x68u);
                const float lenSq = sideX * sideX + sideZ * sideZ;
                if (0.0f < lenSq)
                {
                    float normSide[3] = {};
                    rsqrtNormalize3(sideX, 0.0f, sideZ, normSide);
                    const float wheelDot = readF32(rdram, vehPtr + 0x220u) * normSide[0] +
                                           readF32(rdram, vehPtr + 0x224u) * normSide[1] +
                                           readF32(rdram, vehPtr + 0x228u) * normSide[2];
                    const float bodyDot = vehPos[0] * normSide[0] +
                                          vehPos[1] * normSide[1] +
                                          vehPos[2] * normSide[2];
                    const float delta = wheelDot - bodyDot;
                    vehPos[0] += normSide[0] * delta;
                    vehPos[1] += normSide[1] * delta;
                    vehPos[2] += normSide[2] * delta;
                }
            }

            // 0x1798D8..0x1799E4: roll/pitch flatness fade + airborne height fade.
            const float rawFwdXZ[2] = {
                readF32(rdram, vehPtr + 0x80u),
                readF32(rdram, vehPtr + 0x88u),
            };
            const bool airborneCheck =
                (readU32(rdram, vehPtr + 0x1A0u) == 0u) &&
                (((readS32(rdram, vehPtr + 0x178u) >> 19) & 1) != 0);
            const float wheelClearance = readF32(rdram, vehPtr + 0x1D4u) - readF32(rdram, vehPtr + 0x2A4u);
            const float alpha = computeBlobShadowAlpha(rawFwdXZ[0],
                                                       rawFwdXZ[1],
                                                       airborneCheck,
                                                       static_cast<int32_t>(wheelCountU),
                                                       wheelClearance,
                                                       initMin);
            if (!(0.0f < alpha))
                return;

            // 0x1799EC..0x179B38: build shadow origin (0x330B50) and 2D UV basis (0x330B60),
            // stamp frame cache (veh+0xCA0), and project/clip ground triangles via 0x2507A8.
            float origin[4] = {};
            float uvBasis[4] = {};
            buildBlobShadowProjection(vehPos,
                                      rawFwdXZ,
                                      readF32(rdram, shadowParamsPtr + 0x04u),
                                      readF32(rdram, shadowParamsPtr + 0x08u),
                                      readF32(rdram, shadowParamsPtr + 0x0Cu),
                                      origin,
                                      uvBasis);

            std::memcpy(rdram + 0x330B50u, origin, sizeof(origin));
            std::memcpy(rdram + 0x330B60u, uvBasis, sizeof(uvBasis));
            writeU32(rdram, vehPtr + 0xCA0u, readU32(rdram, 0x32C1E0u));

            const uint32_t colorStackAddr = frameSp + 0x18D0u;
            writeF32(rdram, colorStackAddr + 0x00u, 0.0f);
            writeF32(rdram, colorStackAddr + 0x04u, 0.0f);
            writeF32(rdram, colorStackAddr + 0x08u, 0.0f);
            writeF32(rdram, colorStackAddr + 0x0Cu, alpha * 255.0f);

            const uint32_t projectTriCount = (triCount < 0x42u) ? triCount : 0x41u;
            {
                R5900Context sub = frameCtx;
                setRegU32(&sub, 4, frameSp + 0x40u);
                setRegU32(&sub, 5, projectTriCount);
                setRegU32(&sub, 6, colorStackAddr);
                setRegU32(&sub, 7, readU32(rdram, vehPtr + 0xCA8u));
                setRegU32(&sub, 8, vehPtr + 0xCA4u);
                callGuestAddress(0x2507A8u, rdram, &sub, runtime);
            }

            const uint32_t outVerts = readU32(rdram, vehPtr + 0xCA4u);
            if (outVerts != 0u)
            {
                submitProjectedBlobShadowQuads(rdram, &frameCtx, runtime, vehPtr, shadowMatPtr, frameSp);
                recordShadowSnapshot(vehPtr, shadowMatPtr, origin, uvBasis, alpha,
                                     (outVerts < 0x41u) ? outVerts : 0x41u, false);
            }
        }

        // 0x1794C0: Vehicle projected blob-shadow generator & submitter.
        void hook1794C0(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
        {
            const uint32_t vehPtr = getRegU32(ctx, 4);
            const uint32_t shadowMatPtr = getRegU32(ctx, 5);
            const uint32_t shadowParamsPtr = getRegU32(ctx, 6);

            if (diffVerifyEnabled() && g_orig1794C0)
            {
                // Execute original guest once (avoids duplicate VIF/GS draw submission) and
                // cross-check the computed projection basis & frame stamp against pure helpers.
                globalDiffStats().checks.fetch_add(1u, std::memory_order_relaxed);
                const uint32_t preCachedFrame = readU32(rdram, vehPtr + 0xCA0u);
                const uint32_t frameCounter = readU32(rdram, 0x32C1E0u);

                R5900Context origCtx = *ctx;
                callGuestFunction(g_orig1794C0, 0x1794C0u, rdram, &origCtx, runtime);

                if (preCachedFrame != frameCounter && readU32(rdram, vehPtr + 0xCA0u) == frameCounter)
                {
                    float vehPos[3] = {
                        readF32(rdram, vehPtr + 0x90u),
                        readF32(rdram, vehPtr + 0x94u),
                        readF32(rdram, vehPtr + 0x98u),
                    };
                    if (readU32(rdram, vehPtr + 0x1A8u) == 2u)
                    {
                        const float sideX = readF32(rdram, vehPtr + 0x60u);
                        const float sideZ = readF32(rdram, vehPtr + 0x68u);
                        if (0.0f < sideX * sideX + sideZ * sideZ)
                        {
                            float normSide[3] = {};
                            rsqrtNormalize3(sideX, 0.0f, sideZ, normSide);
                            const float wheelDot = readF32(rdram, vehPtr + 0x220u) * normSide[0] +
                                                   readF32(rdram, vehPtr + 0x224u) * normSide[1] +
                                                   readF32(rdram, vehPtr + 0x228u) * normSide[2];
                            const float bodyDot = vehPos[0] * normSide[0] +
                                                  vehPos[1] * normSide[1] +
                                                  vehPos[2] * normSide[2];
                            const float delta = wheelDot - bodyDot;
                            vehPos[0] += normSide[0] * delta;
                            vehPos[1] += normSide[1] * delta;
                            vehPos[2] += normSide[2] * delta;
                        }
                    }
                    const float rawFwdXZ[2] = {
                        readF32(rdram, vehPtr + 0x80u),
                        readF32(rdram, vehPtr + 0x88u),
                    };
                    float expectedOrigin[4] = {};
                    float expectedUv[4] = {};
                    buildBlobShadowProjection(vehPos,
                                              rawFwdXZ,
                                              readF32(rdram, shadowParamsPtr + 0x04u),
                                              readF32(rdram, shadowParamsPtr + 0x08u),
                                              readF32(rdram, shadowParamsPtr + 0x0Cu),
                                              expectedOrigin,
                                              expectedUv);
                    for (uint32_t i = 0u; i < 4u; ++i)
                    {
                        const float guestOrg = readF32(rdram, 0x330B50u + (i << 2));
                        const float guestUv = readF32(rdram, 0x330B60u + (i << 2));
                        if (!floatBitsNear(guestOrg, expectedOrigin[i], 2u))
                        {
                            logDiffMismatch("shadow_1794C0", 0x1794C0u, "origin",
                                            f32ToBits(guestOrg), f32ToBits(expectedOrigin[i]));
                        }
                        if (!floatBitsNear(guestUv, expectedUv[i], 2u))
                        {
                            logDiffMismatch("shadow_1794C0", 0x1794C0u, "uvBasis",
                                            f32ToBits(guestUv), f32ToBits(expectedUv[i]));
                        }
                    }
                }
                finishHookReturn(ctx);
                return;
            }

            run1794C0Body(rdram, ctx, runtime, vehPtr, shadowMatPtr, shadowParamsPtr);
            finishHookReturn(ctx);
        }

        // 0x158E98: VehicleManager::renderVehicleBlobShadows.
        void hook158E98(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
        {
            const uint32_t vehMgrPtr = getRegU32(ctx, 4);

            g_lastPassSnapshot = BlobShadowPassSnapshot{};
            g_lastPassSnapshot.frameCounter = readU32(rdram, 0x32C1E0u);
            g_lastPassSnapshot.totalVehicles = readU32(rdram, vehMgrPtr + 0x08u);

            if (diffVerifyEnabled() && g_orig158E98)
            {
                globalDiffStats().checks.fetch_add(1u, std::memory_order_relaxed);
                R5900Context origCtx = *ctx;
                callGuestFunction(g_orig158E98, 0x158E98u, rdram, &origCtx, runtime);
                finishHookReturn(ctx);
                return;
            }

            if (dynamicShadowsEnabled() && msae_gs::glDynamicShadowsEnabled())
            {
                msae_gs::DynamicShadowParams shadowParams{};
                const auto &lightSnap = msae::decomp::lighting::currentSnapshot();
                if (lightSnap.valid)
                {
                    shadowParams.sunDir[0] = lightSnap.sunDirection[0];
                    shadowParams.sunDir[1] = lightSnap.sunDirection[1];
                    shadowParams.sunDir[2] = lightSnap.sunDirection[2];
                    shadowParams.ambientRgb[0] = std::clamp(lightSnap.ambientFloat[0] * (1.0f / 128.0f), 0.0f, 1.0f);
                    shadowParams.ambientRgb[1] = std::clamp(lightSnap.ambientFloat[1] * (1.0f / 128.0f), 0.0f, 1.0f);
                    shadowParams.ambientRgb[2] = std::clamp(lightSnap.ambientFloat[2] * (1.0f / 128.0f), 0.0f, 1.0f);
                }

                const uint32_t count = readU32(rdram, vehMgrPtr + 0x08u);
                const uint32_t listPtr = readU32(rdram, vehMgrPtr + 0x0Cu);
                bool hasFocus = false;
                const uint32_t camPtr = readU32(rdram, 0x32C4E0u);
                if (camPtr != 0u)
                {
                    shadowParams.focusPos[0] = readF32(rdram, camPtr + 0x70u);
                    shadowParams.focusPos[1] = readF32(rdram, camPtr + 0x74u);
                    shadowParams.focusPos[2] = readF32(rdram, camPtr + 0x78u);
                    hasFocus = true;
                }
                if (!hasFocus && count > 0u && listPtr != 0u)
                {
                    const uint32_t entryPtr = readU32(rdram, listPtr);
                    const uint32_t nodePtr = (entryPtr != 0u) ? readU32(rdram, entryPtr + 0x20u) : 0u;
                    const uint32_t vehPtr = (nodePtr != 0u) ? readU32(rdram, nodePtr + 0x20u) : 0u;
                    if (vehPtr != 0u)
                    {
                        shadowParams.focusPos[0] = readF32(rdram, vehPtr + 0x90u);
                        shadowParams.focusPos[1] = readF32(rdram, vehPtr + 0x94u);
                        shadowParams.focusPos[2] = readF32(rdram, vehPtr + 0x98u);
                    }
                }
                shadowParams.vehicleCount = count;
                if (runtime != nullptr &&
                    msae_gs::glEnqueueDynamicShadowPass(&runtime->gs(), shadowParams))
                {
                    finishHookReturn(ctx);
                    return;
                }
            }

            // 0x158EB4: bind identity world matrix at 0x331B80.
            {
                R5900Context sub = *ctx;
                setRegU32(&sub, 4, 0x331B80u);
                callGuestAddress(0x253368u, rdram, &sub, runtime);
            }

            // 0x158EBC..0x158F14: configure GS blend/Z-write state for blob-shadow pass.
            {
                const uint32_t invLock = ~static_cast<uint32_t>(readU16(rdram, 0x32C482u));
                const uint32_t bit4 = invLock & 4u;
                writeU16(rdram, 0x32D368u, 7u);
                const uint32_t flags = readU32(rdram, 0x32C48Cu) | bit4 | 0x10000u;
                const uint16_t state = static_cast<uint16_t>(readU16(rdram, 0x32C480u) & static_cast<uint16_t>(~bit4));
                writeU32(rdram, 0x32C48Cu, flags);
                writeU16(rdram, 0x32C480u, state);
                writeU16(rdram, 0x32D36Au, 0u); // $gp - 0x1286

                R5900Context sub = *ctx;
                setRegU32(&sub, 4, 0u);
                callGuestAddress(0x251A40u, rdram, &sub, runtime);
            }

            // 0x158F18..0x159048: iterate vehicles and project blob shadows within detail/distance budget.
            uint32_t count = readU32(rdram, vehMgrPtr + 0x08u);
            for (uint32_t idx = 0u; idx < count; ++idx)
            {
                const uint32_t listPtr = readU32(rdram, vehMgrPtr + 0x0Cu);
                const uint32_t entryPtr = readU32(rdram, listPtr + (idx << 2));
                const uint32_t nodePtr = readU32(rdram, entryPtr + 0x20u);
                const uint32_t vehPtr = readU32(rdram, nodePtr + 0x20u);

                if (((readS32(rdram, vehPtr + 0x178u) >> 9) & 1) == 0)
                {
                    const uint32_t modelPtr = readU32(rdram, nodePtr + 0x28u);
                    int32_t detail = readS16(rdram, modelPtr + 0xC6u);
                    if (detail > 0)
                    {
                        const uint32_t camPtr = readU32(rdram, 0x32C4E0u);
                        const float dx = readF32(rdram, camPtr + 0x70u) - readF32(rdram, vehPtr + 0x90u);
                        const float dy = readF32(rdram, camPtr + 0x74u) - readF32(rdram, vehPtr + 0x94u);
                        const float dz = readF32(rdram, camPtr + 0x78u) - readF32(rdram, vehPtr + 0x98u);
                        const float distSq = dx * dx + dy * dy + dz * dz;
                        if (2500.0f < distSq)
                        {
                            detail = 100;
                        }
                    }

                    const uint32_t modelPtr2 = readU32(rdram, nodePtr + 0x28u);
                    if (detail < readS16(rdram, modelPtr2 + 0xC4u))
                    {
                        const uint32_t shadowMatPtr = readU32(rdram, modelPtr2 + 0x384u);
                        if (shadowMatPtr != 0u)
                        {
                            const uint32_t shadowParamsPtr = readU32(rdram, modelPtr2 + 0xD0u) + 0x94u;
                            if (shadowParamsPtr != 0u)
                            {
                                run1794C0Body(rdram, ctx, runtime,
                                              readU32(rdram, nodePtr + 0x20u),
                                              shadowMatPtr,
                                              shadowParamsPtr);
                            }
                        }
                    }
                }

                count = readU32(rdram, vehMgrPtr + 0x08u);
            }

            // 0x15904C..0x159090: restore GS state bits after blob-shadow pass.
            {
                const uint32_t invLock = ~static_cast<uint32_t>(readU16(rdram, 0x32C482u));
                const uint32_t bit4 = invLock & 4u;
                const uint32_t bit2 = invLock & 2u;
                const uint16_t state = static_cast<uint16_t>(readU16(rdram, 0x32C480u) | bit4 | bit2);
                const uint32_t flags = readU32(rdram, 0x32C48Cu) | bit4 | bit2;
                writeU16(rdram, 0x32C480u, state);
                writeU32(rdram, 0x32C48Cu, flags);

                R5900Context sub = *ctx;
                setRegU32(&sub, 4, 0u);
                callGuestAddress(0x251A40u, rdram, &sub, runtime);
            }

            finishHookReturn(ctx);
        }
    } // namespace

    bool isEnabled()
    {
        static const bool enabled = moduleToggleEnabled("MSAE_DECOMP_SHADOWS", dynamicShadowsEnabled());
        return enabled;
    }

    float computeBlobShadowAlpha(float flatFwdX,
                                 float flatFwdZ,
                                 bool airborneCheck,
                                 int32_t wheelCount,
                                 float wheelMinClearance,
                                 float fltMaxInit)
    {
        float alpha = 0.8f; // 0x3F4CCCCD

        // 0x1798E4..0x179924: fade out when vehicle pitches/rolls vertically.
        const float flatLen = std::sqrt(flatFwdX * flatFwdX + flatFwdZ * flatFwdZ);
        if (flatLen < 0.5f)
        {
            alpha *= (flatLen + flatLen);
        }

        // 0x179928..0x1799D0: airborne height fade (1m..2m -> 1.0..0.0).
        if (airborneCheck)
        {
            float minH = fltMaxInit;
            if (wheelCount > 0)
            {
                const float clamped = (wheelMinClearance < 0.0f) ? 0.0f : wheelMinClearance;
                if (clamped < minH)
                    minH = clamped;
            }
            if (1.0f < minH)
            {
                const float heightFade = (minH < 2.0f) ? (2.0f - minH) : 0.0f;
                alpha *= heightFade;
            }
        }

        return alpha;
    }

    void buildBlobShadowProjection(const float vehPos[3],
                                   const float rawFwdXZ[2],
                                   float scaleU,
                                   float scaleV,
                                   float fwdOffset,
                                   float outOrigin[4],
                                   float outUvBasis[4])
    {
        // 0x179A04..0x179A54: normalize horizontal forward vector and compute side = dir x (0,1,0).
        float dir[3] = {};
        rsqrtNormalize3(rawFwdXZ[0], 0.0f, rawFwdXZ[1], dir);
        const float sideX = -dir[2];
        const float sideZ = dir[0];

        // 0x179A70..0x179AD8: offset origin by UN-NORMALIZED rawFwd * fwdOffset (exact guest register $t1).
        outOrigin[0] = vehPos[0] + rawFwdXZ[0] * fwdOffset;
        outOrigin[1] = vehPos[1];
        outOrigin[2] = vehPos[2] + rawFwdXZ[1] * fwdOffset;
        outOrigin[3] = 0.0f;

        // 0x179AA0..0x179AF0: 2D UV basis stored at 0x330B60.
        outUvBasis[0] = sideX * scaleU;
        outUvBasis[1] = (-sideZ) * scaleV;
        outUvBasis[2] = dir[0] * scaleU;
        outUvBasis[3] = (-dir[2]) * scaleV;
    }

    void accumulateShadowBoundsExact(const float (*verts)[4],
                                     uint32_t vertCount,
                                     float initMin,
                                     float initMax,
                                     float outMin[3],
                                     float outMax[3])
    {
        // Exact 1:1 reproduction of 0x179614..0x1796E0: each vertex compares against the
        // stack-held initMin/initMax (not the running min/max) and stores into outMin/outMax.
        for (uint32_t i = 0u; i < vertCount; ++i)
        {
            const float vx = verts[i][0];
            const float vy = verts[i][1];
            const float vz = verts[i][2];

            outMin[0] = (initMin < vx) ? initMin : vx;
            outMin[1] = (initMin < vy) ? initMin : vy;
            outMin[2] = (initMin < vz) ? initMin : vz;

            outMax[0] = (vx < initMax) ? initMax : vx;
            outMax[1] = (vy < initMax) ? initMax : vy;
            outMax[2] = (vz < initMax) ? initMax : vz;
        }
    }

    const BlobShadowPassSnapshot &lastPassSnapshot()
    {
        return g_lastPassSnapshot;
    }

    void installHooks(PS2Runtime &runtime)
    {
        if (!isEnabled())
            return;

        g_orig158E98 = runtime.lookupFunction(0x158E98u);
        g_orig1794C0 = runtime.lookupFunction(0x1794C0u);

        if (g_orig158E98)
            runtime.replaceFunction(0x158E98u, hook158E98);
        if (g_orig1794C0)
            runtime.replaceFunction(0x1794C0u, hook1794C0);
    }
} // namespace msae::decomp::shadows
