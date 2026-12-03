#include "msae_camera.h"
#include "msae_decomp_common.h"
#include "runtime/ps2_mouse_host.h"

#include <array>
#include <cmath>
#include <cstring>

namespace msae::decomp::camera
{
    namespace
    {
        PS2Runtime::RecompiledFunction g_orig248CD8 = nullptr;
        PS2Runtime::RecompiledFunction g_orig248E18 = nullptr;
        PS2Runtime::RecompiledFunction g_orig248F70 = nullptr;
        PS2Runtime::RecompiledFunction g_orig280938 = nullptr;
        PS2Runtime::RecompiledFunction g_orig2520A8 = nullptr;

        constexpr uint32_t kAddrAspectWide = 0x3FE38E39u; // 16/9
        constexpr uint32_t kAddrAspectStd = 0x3FAAAAABu;  // 4/3

        float resolveEffectiveCameraAspect()
        {
            if (configuredAspectIsAuto())
            {
                const float live = ps2_mouse_host::getActiveDisplayAspect();
                if (live >= 1.0f && live <= 4.0f)
                    return live;
                return 0.0f;
            }
            const float configured = configuredCustomAspect();
            if (configured <= 0.0f)
                return 0.0f;
            const float live = ps2_mouse_host::getActiveDisplayAspect();
            if (live >= 1.0f && live <= 4.0f &&
                std::fabs(live - configured) / configured <= 0.035f)
            {
                return live;
            }
            return configured;
        }

        float callGuestUnaryFloat(uint32_t fnAddr, float x, uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
        {
            if (!runtime || !ctx)
            {
                if (fnAddr == 0x2901A0u)
                    return std::tan(x);
                if (fnAddr == 0x28FCD0u)
                    return std::atan(x);
                if (fnAddr == 0x28FF80u)
                    return std::cos(x);
                if (fnAddr == 0x2900B0u)
                    return std::sin(x);
                return 0.0f;
            }
            R5900Context sub = *ctx;
            sub.f[12] = x;
            callGuestAddress(fnAddr, rdram, &sub, runtime);
            return sub.f[0];
        }

        uint32_t callGuestAllocVtable(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime,
                                      uint32_t alignArg, uint32_t sizeArg)
        {
            const uint32_t mgr = readU32(rdram, 0x32BD40u);
            const uint32_t vtbl = readU32(rdram, mgr);
            const int32_t thisOff = static_cast<int32_t>(readS16(rdram, vtbl + 0x18u));
            const uint32_t fnPtr = readU32(rdram, vtbl + 0x1Cu);

            R5900Context sub = *ctx;
            setRegU32(&sub, 4, static_cast<uint32_t>(static_cast<int32_t>(mgr) + thisOff));
            setRegU32(&sub, 5, alignArg);
            setRegU32(&sub, 6, sizeArg);
            callGuestAddress(fnPtr, rdram, &sub, runtime);
            return getRegU32(&sub, 2);
        }

        void writePlaneColumn(float block[16], uint32_t col, float x, float y, float z, float w)
        {
            block[0u * 4u + col] = x;
            block[1u * 4u + col] = y;
            block[2u * 4u + col] = z;
            block[3u * 4u + col] = w;
        }

        void run248CD8Body(uint8_t *rdram, uint32_t outAddr,
                           float left, float right, float bottom, float top, float nearZ, float farZ)
        {
            float mat[16];
            buildPerspectiveMatrix(mat, left, right, bottom, top, nearZ, farZ);
            std::memcpy(rdram + (outAddr & kRdramMask), mat, sizeof(mat));
        }

        void run248E18Body(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
        {
            const float fovY = readF32(rdram, 0x32C210u);
            const float aspect = readF32(rdram, 0x32C214u);
            const float tanHalf = callGuestUnaryFloat(0x2901A0u, fovY * 0.5f, rdram, ctx, runtime);

            const uint32_t modeIdx = readU32(rdram, 0x32D2F8u);
            const uint32_t modeEntry = 0x330840u + modeIdx * 0x14u;
            const uint32_t dispW = readU32(rdram, modeEntry + 4u);
            const uint32_t dispH = readU32(rdram, modeEntry + 8u);

            const float nearZ = readF32(rdram, 0x32C208u);
            const float farZ = readF32(rdram, 0x32C20Cu);

            const float halfH = nearZ * tanHalf;
            const float negHalfH = -halfH;
            const float halfW = halfH * aspect;
            const float negHalfW = negHalfH * aspect;

            const float scaleX = 4096.0f / u32ToF32Exact(dispW);
            const float scaleY = 4096.0f / u32ToF32Exact(dispH);

            run248CD8Body(rdram, 0x330780u,
                          halfW * scaleX, negHalfW * scaleX,
                          halfH * scaleY, negHalfH * scaleY,
                          nearZ, farZ);

            run248CD8Body(rdram, 0x3307C0u,
                          halfW, negHalfW,
                          halfH, negHalfH,
                          nearZ, farZ);
        }

        void run280938Body(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime,
                           uint32_t camCtx, float fovY, float aspect, float dispW, float dispH)
        {
            const float halfFov = fovY * 0.5f;
            const float tanHalf = callGuestUnaryFloat(0x2901A0u, halfFov, rdram, ctx, runtime);

            const float hAngle = callGuestUnaryFloat(0x28FCD0u, aspect * tanHalf, rdram, ctx, runtime);
            const float cosH = callGuestUnaryFloat(0x28FF80u, hAngle, rdram, ctx, runtime);
            const float negSinH = -callGuestUnaryFloat(0x2900B0u, hAngle, rdram, ctx, runtime);

            const float cosV = callGuestUnaryFloat(0x28FF80u, halfFov, rdram, ctx, runtime);
            const float negSinV = -callGuestUnaryFloat(0x2900B0u, halfFov, rdram, ctx, runtime);

            float frustum[16] = {};
            writePlaneColumn(frustum, 0u, cosH, 0.0f, negSinH, 0.0f);
            writePlaneColumn(frustum, 1u, -cosH, 0.0f, negSinH, 0.0f);
            writePlaneColumn(frustum, 2u, 0.0f, cosV, negSinV, 0.0f);
            writePlaneColumn(frustum, 3u, 0.0f, -cosV, negSinV, 0.0f);
            std::memcpy(rdram + ((camCtx + 0x180u) & kRdramMask), frustum, sizeof(frustum));

            const float tan4096 = tanHalf * 4096.0f;
            const float gbVAngle = callGuestUnaryFloat(0x28FCD0u, tan4096 / dispH, rdram, ctx, runtime);
            const float gbHAngle = callGuestUnaryFloat(0x28FCD0u, (tan4096 * aspect) / dispW, rdram, ctx, runtime);

            const float gbCosH = callGuestUnaryFloat(0x28FF80u, gbHAngle, rdram, ctx, runtime);
            const float gbNegSinH = -callGuestUnaryFloat(0x2900B0u, gbHAngle, rdram, ctx, runtime);
            const float gbCosV = callGuestUnaryFloat(0x28FF80u, gbVAngle, rdram, ctx, runtime);
            const float gbNegSinV = -callGuestUnaryFloat(0x2900B0u, gbVAngle, rdram, ctx, runtime);

            float guardBand[16] = {};
            writePlaneColumn(guardBand, 0u, gbCosH, 0.0f, gbNegSinH, 0.0f);
            writePlaneColumn(guardBand, 1u, -gbCosH, 0.0f, gbNegSinH, 0.0f);
            writePlaneColumn(guardBand, 2u, 0.0f, gbCosV, gbNegSinV, 0.0f);
            writePlaneColumn(guardBand, 3u, 0.0f, -gbCosV, gbNegSinV, 0.0f);
            std::memcpy(rdram + ((camCtx + 0x1C0u) & kRdramMask), guardBand, sizeof(guardBand));

            const uint16_t dirtyFlags = readU16(rdram, camCtx + 0x45Cu);
            writeU16(rdram, camCtx + 0x45Cu, static_cast<uint16_t>(dirtyFlags | 2u));
        }

        // 0x248CD8: Perspective frustum matrix builder (pure leaf).
        void hook248CD8(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
        {
            const uint32_t outAddr = getRegU32(ctx, 4);
            const float left = ctx->f[12];
            const float right = ctx->f[13];
            const float bottom = ctx->f[14];
            const float top = ctx->f[15];
            const float nearZ = ctx->f[16];
            const float farZ = ctx->f[17];

            if (diffVerifyEnabled() && g_orig248CD8)
            {
                globalDiffStats().checks.fetch_add(1u, std::memory_order_relaxed);
                R5900Context origCtx = *ctx;
                callGuestFunction(g_orig248CD8, 0x248CD8u, rdram, &origCtx, runtime);
                std::array<float, 16> guestMat{};
                std::memcpy(guestMat.data(), rdram + (outAddr & kRdramMask), sizeof(guestMat));

                std::array<float, 16> decompMat{};
                buildPerspectiveMatrix(decompMat.data(), left, right, bottom, top, nearZ, farZ);
                for (size_t i = 0; i < 16u; ++i)
                {
                    if (!floatBitsNear(guestMat[i], decompMat[i], 1u))
                    {
                        logDiffMismatch("camera_248CD8", 0x248CD8u, "mat",
                                        f32ToBits(guestMat[i]), f32ToBits(decompMat[i]));
                        break;
                    }
                }
                std::memcpy(rdram + (outAddr & kRdramMask), decompMat.data(), sizeof(decompMat));
                finishHookReturn(ctx);
                return;
            }

            run248CD8Body(rdram, outAddr, left, right, bottom, top, nearZ, farZ);
            finishHookReturn(ctx);
        }

        // 0x248E18: Rebuild clip & guard-band projection matrices at 0x3307C0 / 0x330780.
        void hook248E18(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
        {
            if (diffVerifyEnabled() && g_orig248E18)
            {
                globalDiffStats().checks.fetch_add(1u, std::memory_order_relaxed);
                std::array<uint8_t, 128> preBuf{};
                std::memcpy(preBuf.data(), rdram + 0x330780u, preBuf.size());

                R5900Context origCtx = *ctx;
                callGuestFunction(g_orig248E18, 0x248E18u, rdram, &origCtx, runtime);
                std::array<float, 32> guestMats{};
                std::memcpy(guestMats.data(), rdram + 0x330780u, sizeof(guestMats));

                std::memcpy(rdram + 0x330780u, preBuf.data(), preBuf.size());
                run248E18Body(rdram, ctx, runtime);
                std::array<float, 32> decompMats{};
                std::memcpy(decompMats.data(), rdram + 0x330780u, sizeof(decompMats));

                for (size_t i = 0; i < 32u; ++i)
                {
                    if (!floatBitsNear(guestMats[i], decompMats[i], 1u))
                    {
                        logDiffMismatch("camera_248E18", 0x248E18u, "proj",
                                        f32ToBits(guestMats[i]), f32ToBits(decompMats[i]));
                        break;
                    }
                }
                finishHookReturn(ctx);
                return;
            }

            run248E18Body(rdram, ctx, runtime);
            finishHookReturn(ctx);
        }

        // 0x280938: Build 4 frustum planes (ctx+0x180) and 4 guard-band planes (ctx+0x1C0).
        void hook280938(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
        {
            const uint32_t camCtx = getRegU32(ctx, 4);
            const float fovY = ctx->f[12];
            const float aspect = ctx->f[13];
            const float dispW = ctx->f[14];
            const float dispH = ctx->f[15];

            if (diffVerifyEnabled() && g_orig280938)
            {
                globalDiffStats().checks.fetch_add(1u, std::memory_order_relaxed);
                std::array<uint8_t, 128> prePlanes{};
                std::memcpy(prePlanes.data(), rdram + ((camCtx + 0x180u) & kRdramMask), prePlanes.size());
                const uint16_t preFlags = readU16(rdram, camCtx + 0x45Cu);

                R5900Context origCtx = *ctx;
                callGuestFunction(g_orig280938, 0x280938u, rdram, &origCtx, runtime);
                std::array<float, 32> guestPlanes{};
                std::memcpy(guestPlanes.data(), rdram + ((camCtx + 0x180u) & kRdramMask), sizeof(guestPlanes));
                const uint16_t guestFlags = readU16(rdram, camCtx + 0x45Cu);

                std::memcpy(rdram + ((camCtx + 0x180u) & kRdramMask), prePlanes.data(), prePlanes.size());
                writeU16(rdram, camCtx + 0x45Cu, preFlags);

                run280938Body(rdram, ctx, runtime, camCtx, fovY, aspect, dispW, dispH);
                std::array<float, 32> decompPlanes{};
                std::memcpy(decompPlanes.data(), rdram + ((camCtx + 0x180u) & kRdramMask), sizeof(decompPlanes));
                const uint16_t decompFlags = readU16(rdram, camCtx + 0x45Cu);

                for (size_t i = 0; i < 32u; ++i)
                {
                    if (!floatBitsNear(guestPlanes[i], decompPlanes[i], 1u))
                    {
                        logDiffMismatch("camera_280938", 0x280938u, "plane",
                                        f32ToBits(guestPlanes[i]), f32ToBits(decompPlanes[i]));
                        break;
                    }
                }
                if (guestFlags != decompFlags)
                {
                    logDiffMismatch("camera_280938", 0x280938u, "flags", guestFlags, decompFlags);
                }
                finishHookReturn(ctx);
                return;
            }

            run280938Body(rdram, ctx, runtime, camCtx, fovY, aspect, dispW, dispH);
            finishHookReturn(ctx);
        }

        // 0x248F70: Camera projection/view commit and dirty-flag dispatch.
        void hook248F70(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
        {
            const uint32_t isOrtho = getRegU32(ctx, 4);
            const uint32_t projMat = getRegU32(ctx, 5);
            const uint32_t viewMat = getRegU32(ctx, 6);
            float aspect = ctx->f[12];
            float fovY = ctx->f[13];
            const float nearZ = ctx->f[14];
            float farZ = ctx->f[15];

            if (isOrtho != 0u)
            {
                const uint32_t dirtyOrtho = readU32(rdram, 0x32C1FCu);
                const uint32_t orthoActive = readU32(rdram, 0x32C200u);
                if (dirtyOrtho == 0u && orthoActive != 0u)
                {
                    finishHookReturn(ctx);
                    return;
                }
                copyGuestMatrix4x4(rdram, 0x330700u, projMat);
                copyGuestMatrix4x4(rdram, 0x330740u, viewMat);

                R5900Context sub = *ctx;
                setRegU32(&sub, 4, readU32(rdram, 0x32C1E8u));
                setRegU32(&sub, 5, 0x3306C0u);
                setRegU32(&sub, 6, 0x330800u);
                setRegU32(&sub, 7, 0x330800u);
                setRegU32(&sub, 8, 0x330740u);
                callGuestAddress(0x280708u, rdram, &sub, runtime);

                writeU32(rdram, 0x32C1FCu, 0u);
                writeU32(rdram, 0x32C200u, 1u);
                finishHookReturn(ctx);
                return;
            }

            applyCameraEnhancements(fovY,
                                    aspect,
                                    farZ,
                                    configuredFovScale(),
                                    configuredFovDeg(),
                                    resolveEffectiveCameraAspect(),
                                    configuredDrawDistScale());

            writeU32(rdram, 0x32C200u, 0u);
            bool dirtyFovAspect = false;
            bool dirtyClip = false;

            if (readF32(rdram, 0x32C210u) != fovY)
            {
                writeF32(rdram, 0x32C210u, fovY);
                dirtyFovAspect = true;
            }
            if (readF32(rdram, 0x32C214u) != aspect)
            {
                writeF32(rdram, 0x32C214u, aspect);
                dirtyFovAspect = true;
            }
            if (readF32(rdram, 0x32C208u) != nearZ)
            {
                writeF32(rdram, 0x32C208u, nearZ);
                dirtyClip = true;
            }
            if (readF32(rdram, 0x32C20Cu) != farZ)
            {
                writeF32(rdram, 0x32C20Cu, farZ);
                dirtyClip = true;
            }

            copyGuestMatrix4x4(rdram, 0x330740u, viewMat);

            // Rows 0, 1, 2 of 0x330740 are negated in place (matches 3 calls to 0x2AC3E0).
            for (uint32_t row = 0u; row < 3u; ++row)
            {
                const uint32_t rowAddr = 0x330740u + row * 16u;
                for (uint32_t col = 0u; col < 4u; ++col)
                {
                    writeF32(rdram, rowAddr + col * 4u, -readF32(rdram, rowAddr + col * 4u));
                }
            }

            // Compute rigid inverse into 0x330700 via 0x25CA60.
            {
                R5900Context sub = *ctx;
                setRegU32(&sub, 4, 0x330700u);
                setRegU32(&sub, 5, 0x330740u);
                callGuestAddress(0x25CA60u, rdram, &sub, runtime);
            }

            if (!dirtyFovAspect && !dirtyClip)
            {
                R5900Context sub = *ctx;
                setRegU32(&sub, 4, readU32(rdram, 0x32C1E8u));
                setRegU32(&sub, 5, 0x330700u);
                setRegU32(&sub, 6, 0x3307C0u);
                setRegU32(&sub, 7, 0x330780u);
                setRegU32(&sub, 8, 0x330740u);
                callGuestAddress(0x280708u, rdram, &sub, runtime);
                finishHookReturn(ctx);
                return;
            }

            run248E18Body(rdram, ctx, runtime);

            {
                R5900Context sub = *ctx;
                setRegU32(&sub, 4, readU32(rdram, 0x32C1E8u));
                setRegU32(&sub, 5, 0x330700u);
                setRegU32(&sub, 6, 0x3307C0u);
                setRegU32(&sub, 7, 0x330780u);
                setRegU32(&sub, 8, 0x330740u);
                callGuestAddress(0x280708u, rdram, &sub, runtime);
            }

            if (dirtyFovAspect)
            {
                const uint32_t dispObj = readU32(rdram, 0x32C1E4u);
                const float dispW = u32ToF32Exact(readU16(rdram, dispObj + 0u));
                const float dispH = u32ToF32Exact(readU16(rdram, dispObj + 2u));
                run280938Body(rdram, ctx, runtime,
                              readU32(rdram, 0x32C1E8u),
                              readF32(rdram, 0x32C210u),
                              readF32(rdram, 0x32C214u),
                              dispW, dispH);
            }

            if (dirtyClip)
            {
                const uint32_t camCtx = readU32(rdram, 0x32C1E8u);
                const float curNear = readF32(rdram, 0x32C208u);
                const float curFar = readF32(rdram, 0x32C20Cu);
                if (readF32(rdram, camCtx + 0x4A0u) != curNear ||
                    readF32(rdram, camCtx + 0x4A4u) != curFar)
                {
                    writeF32(rdram, camCtx + 0x4A0u, curNear);
                    writeF32(rdram, camCtx + 0x4A4u, curFar);
                    const uint16_t flags = readU16(rdram, camCtx + 0x45Cu);
                    writeU16(rdram, camCtx + 0x45Cu, static_cast<uint16_t>(flags | 4u));
                }
            }

            finishHookReturn(ctx);
        }

        // 0x2520A8 (enclosing 0x252160): Viewport, HUD ortho camera, and render bucket initializer.
        void hook2520A8(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
        {
            const uint32_t solidCap = getRegU32(ctx, 4);
            const uint32_t alphaCap = getRegU32(ctx, 5);
            const uint32_t stencilCap = getRegU32(ctx, 6);

            // Set 0x331B80 and 0x331BC0 to 4x4 identity and zero 0x331D40[0..2].
            std::memset(rdram + 0x331B80u, 0, 64u);
            std::memset(rdram + 0x331BC0u, 0, 64u);
            for (uint32_t i = 0u; i < 4u; ++i)
            {
                writeF32(rdram, 0x331B80u + i * 20u, 1.0f);
                writeF32(rdram, 0x331BC0u + i * 20u, 1.0f);
            }
            writeF32(rdram, 0x331D40u, 0.0f);
            writeF32(rdram, 0x331D44u, 0.0f);
            writeF32(rdram, 0x331D48u, 0.0f);

            const auto isWidescreen = [&]() -> bool
            {
                R5900Context sub = *ctx;
                callGuestAddress(0x2AB940u, rdram, &sub, runtime);
                return getRegU32(&sub, 2) != 0u;
            };

            const auto initViewport = [&](uint32_t globalSlot, uint32_t x, uint32_t y, uint32_t w, uint32_t h,
                                          float aspectMul) -> uint32_t
            {
                const uint32_t mem = callGuestAllocVtable(rdram, ctx, runtime, 4u, 0x1Cu);
                R5900Context sub = *ctx;
                setRegU32(&sub, 4, mem);
                setRegU32(&sub, 5, x);
                setRegU32(&sub, 6, y);
                setRegU32(&sub, 7, w);
                setRegU32(&sub, 8, h);
                callGuestAddress(0x25EB70u, rdram, &sub, runtime);
                const uint32_t vp = getRegU32(&sub, 2);
                writeU32(rdram, globalSlot, vp);

                const float stockAspect = bitsToF32(isWidescreen() ? kAddrAspectWide : kAddrAspectStd);
                const float customAsp = resolveEffectiveCameraAspect();
                const float baseAspect = (customAsp > 0.0f) ? customAsp : stockAspect;
                const float finalAspect = (aspectMul == 2.0f) ? (baseAspect + baseAspect) : (baseAspect * aspectMul);

                R5900Context setSub = *ctx;
                setRegU32(&setSub, 4, readU32(rdram, globalSlot));
                setSub.f[12] = finalAspect;
                callGuestAddress(0x25EC00u, rdram, &setSub, runtime);
                return vp;
            };

            const uint32_t fullW = readU32(rdram, 0x32C1A4u);
            const uint32_t fullH = readU32(rdram, 0x32C1A8u);
            const uint32_t halfW = fullW >> 1;
            const uint32_t halfH = fullH >> 1;

            // 1. Fullscreen viewport (0x32C4C0, mirrored to 0x32C4C4)
            const uint32_t vpFull = initViewport(0x32C4C0u, 0u, 0u, fullW, fullH, 1.0f);
            writeU32(rdram, 0x32C4C4u, vpFull);
            // 2. Vertical split left / right (0x32C4C8, 0x32C4CC): aspect * 0.5
            initViewport(0x32C4C8u, 0u, 0u, halfW, fullH, 0.5f);
            initViewport(0x32C4CCu, halfW, 0u, halfW, fullH, 0.5f);
            // 3. Horizontal split top / bottom (0x32C4D0, 0x32C4D4): aspect * 2.0
            initViewport(0x32C4D0u, 0u, 0u, fullW, halfH, 2.0f);
            initViewport(0x32C4D4u, 0u, halfH, fullW, halfH, 2.0f);

            // HUD ortho camera (0x32C4DC)
            writeU32(rdram, 0x32C4D8u, 0u);
            writeU32(rdram, 0x32C4E0u, 0u);
            {
                const uint32_t camMem = callGuestAllocVtable(rdram, ctx, runtime, 0x10u, 0xF0u);
                R5900Context sub = *ctx;
                setRegU32(&sub, 4, camMem);
                callGuestAddress(0x22F1C8u, rdram, &sub, runtime);
                const uint32_t hudCam = getRegU32(&sub, 2);
                writeU32(rdram, 0x32C4DCu, hudCam);

                auto callCamU32 = [&](uint32_t addr, uint32_t val)
                {
                    R5900Context s = *ctx;
                    setRegU32(&s, 4, readU32(rdram, 0x32C4DCu));
                    setRegU32(&s, 5, val);
                    callGuestAddress(addr, rdram, &s, runtime);
                };
                auto callCamF32 = [&](uint32_t addr, float val)
                {
                    R5900Context s = *ctx;
                    setRegU32(&s, 4, readU32(rdram, 0x32C4DCu));
                    s.f[12] = val;
                    callGuestAddress(addr, rdram, &s, runtime);
                };

                callCamU32(0x22F5A8u, 1u);
                callCamU32(0x22F5D8u, 1u);
                callCamF32(0x22F5B8u, u32ToF32Exact(readU32(rdram, 0x32C1A4u)));
                callCamF32(0x22F5C8u, u32ToF32Exact(readU32(rdram, 0x32C1A8u)));
                callCamF32(0x22F538u, bitsToF32(0x3F85F92Du)); // 1.0466667 rad (~60 deg)
                callCamF32(0x22F588u, 1.0f);
                callCamF32(0x22F598u, 100.0f);
            }

            // Global near/far clip defaults
            writeF32(rdram, 0x32D9E8u, 0.5f);
            writeF32(rdram, 0x32D9ECu, 1000.0f * configuredDrawDistScale());

            // Render buckets: Solid, Alpha, Stencil
            auto initBucket = [&](uint32_t cap, uint32_t nameAddr, uint32_t slotAddr)
            {
                if (cap == 0u)
                {
                    writeU32(rdram, slotAddr, 0u);
                    return;
                }
                const uint32_t bMem = callGuestAllocVtable(rdram, ctx, runtime, 4u, 0x48u);
                R5900Context sub = *ctx;
                setRegU32(&sub, 4, bMem);
                setRegU32(&sub, 5, cap);
                setRegU32(&sub, 6, nameAddr);
                callGuestAddress(0x23E158u, rdram, &sub, runtime);
                writeU32(rdram, slotAddr, getRegU32(&sub, 2));
            };

            initBucket(solidCap, 0x32C538u, 0x32C500u);   // "Solid"
            initBucket(alphaCap, 0x32C540u, 0x32C504u);   // "Alpha"
            initBucket(stencilCap, 0x32C548u, 0x32C508u); // "Stencil"

            writeU16(rdram, 0x32C510u, 0xFFFFu);
            writeU32(rdram, 0x32C4E4u, 0u);
            writeU32(rdram, 0x32C4E8u, 0u);

            finishHookReturn(ctx);
        }
    } // namespace

    bool isEnabled()
    {
        static const bool autoEnable =
            (configuredFovScale() != 1.0f) ||
            (configuredFovDeg() > 0.0f) ||
            hasNonStandardAspect() ||
            (configuredDrawDistScale() != 1.0f);
        static const bool enabled = moduleToggleEnabled("MSAE_DECOMP_CAMERA", autoEnable);
        return enabled;
    }

    void applyCameraEnhancements(float &fovY,
                                 float &aspect,
                                 float &farZ,
                                 float fovScale,
                                 float fovDeg,
                                 float customAspect,
                                 float drawDistScale)
    {
        if (fovDeg > 0.0f)
        {
            constexpr float kDegToRad = 3.14159265358979323846f / 180.0f;
            fovY = std::max(0.05f, std::min(3.05f, fovDeg * kDegToRad));
        }
        else if (fovScale != 1.0f)
        {
            fovY = std::max(0.05f, std::min(3.05f, fovY * fovScale));
        }

        if (customAspect > 0.0f)
        {
            constexpr float kStd43 = 4.0f / 3.0f;
            constexpr float kWide169 = 16.0f / 9.0f;
            constexpr float kTol = 0.02f;
            if (std::fabs(aspect - kStd43) < kTol || std::fabs(aspect - kWide169) < kTol)
            {
                aspect = customAspect;
            }
            else if (std::fabs(aspect - kStd43 * 0.5f) < kTol || std::fabs(aspect - kWide169 * 0.5f) < kTol)
            {
                aspect = customAspect * 0.5f;
            }
            else if (std::fabs(aspect - kStd43 * 2.0f) < kTol || std::fabs(aspect - kWide169 * 2.0f) < kTol)
            {
                aspect = customAspect * 2.0f;
            }
        }

        if (drawDistScale != 1.0f)
        {
            farZ *= drawDistScale;
        }
    }

    void buildPerspectiveMatrix(float outMat[16],
                                float left,
                                float right,
                                float bottom,
                                float top,
                                float nearZ,
                                float farZ)
    {
        const float twoNear = nearZ + nearZ;
        const float dx = right - left;
        const float dy = top - bottom;
        const float dz = nearZ - farZ;

        const float invDx = 1.0f / dx;
        const float invDy = 1.0f / dy;
        const float invDz = 1.0f / dz;

        outMat[0] = twoNear * invDx;
        outMat[1] = 0.0f;
        outMat[2] = 0.0f;
        outMat[3] = 0.0f;

        outMat[4] = 0.0f;
        outMat[5] = twoNear * invDy;
        outMat[6] = 0.0f;
        outMat[7] = 0.0f;

        outMat[8] = (right + left) * invDx;
        outMat[9] = (top + bottom) * invDy;
        outMat[10] = (nearZ + farZ) * invDz;
        outMat[11] = -1.0f;

        outMat[12] = 0.0f;
        outMat[13] = 0.0f;
        outMat[14] = (twoNear * farZ) * invDz;
        outMat[15] = 0.0f;
    }

    void buildFrustumPlaneBlocks(float frustumBlock[16],
                                 float guardBandBlock[16],
                                 float fovY,
                                 float aspect,
                                 float dispW,
                                 float dispH)
    {
        const float halfFov = fovY * 0.5f;
        const float tanHalf = std::tan(halfFov);

        const float hAngle = std::atan(aspect * tanHalf);
        const float cosH = std::cos(hAngle);
        const float negSinH = -std::sin(hAngle);
        const float cosV = std::cos(halfFov);
        const float negSinV = -std::sin(halfFov);

        writePlaneColumn(frustumBlock, 0u, cosH, 0.0f, negSinH, 0.0f);
        writePlaneColumn(frustumBlock, 1u, -cosH, 0.0f, negSinH, 0.0f);
        writePlaneColumn(frustumBlock, 2u, 0.0f, cosV, negSinV, 0.0f);
        writePlaneColumn(frustumBlock, 3u, 0.0f, -cosV, negSinV, 0.0f);

        const float tan4096 = tanHalf * 4096.0f;
        const float gbVAngle = std::atan(tan4096 / dispH);
        const float gbHAngle = std::atan((tan4096 * aspect) / dispW);

        const float gbCosH = std::cos(gbHAngle);
        const float gbNegSinH = -std::sin(gbHAngle);
        const float gbCosV = std::cos(gbVAngle);
        const float gbNegSinV = -std::sin(gbVAngle);

        writePlaneColumn(guardBandBlock, 0u, gbCosH, 0.0f, gbNegSinH, 0.0f);
        writePlaneColumn(guardBandBlock, 1u, -gbCosH, 0.0f, gbNegSinH, 0.0f);
        writePlaneColumn(guardBandBlock, 2u, 0.0f, gbCosV, gbNegSinV, 0.0f);
        writePlaneColumn(guardBandBlock, 3u, 0.0f, -gbCosV, gbNegSinV, 0.0f);
    }

    void installHooks(PS2Runtime &runtime)
    {
        if (!isEnabled())
            return;

        g_orig248CD8 = runtime.lookupFunction(0x248CD8u);
        g_orig248E18 = runtime.lookupFunction(0x248E18u);
        g_orig248F70 = runtime.lookupFunction(0x248F70u);
        g_orig280938 = runtime.lookupFunction(0x280938u);
        g_orig2520A8 = runtime.lookupFunction(0x2520A8u);

        if (g_orig248CD8)
            runtime.replaceFunction(0x248CD8u, hook248CD8);
        if (g_orig248E18)
            runtime.replaceFunction(0x248E18u, hook248E18);
        if (g_orig248F70)
            runtime.replaceFunction(0x248F70u, hook248F70);
        if (g_orig280938)
            runtime.replaceFunction(0x280938u, hook280938);
        if (g_orig2520A8)
            runtime.replaceFunction(0x2520A8u, hook2520A8);
    }
} // namespace msae::decomp::camera
