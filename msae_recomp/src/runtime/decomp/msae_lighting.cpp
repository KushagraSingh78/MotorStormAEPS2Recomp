#include "msae_lighting.h"
#include "msae_decomp_common.h"
#include "runtime/gs/gs_shadow_bridge.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstring>

namespace msae::decomp::lighting
{
    namespace
    {
        PS2Runtime::RecompiledFunction g_orig24D800 = nullptr;
        PS2Runtime::RecompiledFunction g_orig24DA18 = nullptr;
        PS2Runtime::RecompiledFunction g_orig24E2F8 = nullptr;
        PS2Runtime::RecompiledFunction g_orig2817E8 = nullptr;
        PS2Runtime::RecompiledFunction g_orig2822E0 = nullptr;

        SceneLightingSnapshot g_snapshot{};

        inline bool qwordDiffers(const uint8_t *rdram, uint32_t addr, const void *rhs16)
        {
            return std::memcmp(rdram + (addr & kRdramMask), rhs16, 16u) != 0;
        }

        inline void writeDirLightColumn(uint8_t *rdram, uint32_t gsCtx, uint32_t colIdx, const float dir[4])
        {
            const uint32_t base = gsCtx + 0x240u;
            for (uint32_t row = 0u; row < 4u; ++row)
            {
                writeF32(rdram, base + (row << 4) + (colIdx << 2), dir[row]);
            }
        }

        inline void unpackRgba8ToFloat4(uint32_t rgba8, float out[4])
        {
            out[0] = static_cast<float>(rgba8 & 0xFFu);
            out[1] = static_cast<float>((rgba8 >> 8) & 0xFFu);
            out[2] = static_cast<float>((rgba8 >> 16) & 0xFFu);
            out[3] = static_cast<float>((rgba8 >> 24) & 0xFFu);
        }

        void refreshSnapshotFromGsCtx(const uint8_t *rdram, uint32_t gsCtx)
        {
            if (gsCtx == 0u)
                return;

            g_snapshot.ambientRgba8 = readU32(rdram, gsCtx + 0x480u);
            std::memcpy(g_snapshot.ambientFloat, rdram + ((gsCtx + 0x490u) & kRdramMask), 16u);
            g_snapshot.lightSlotMask = readU8(rdram, gsCtx + 0x461u);

            std::memcpy(g_snapshot.point.position, rdram + ((gsCtx + 0x210u) & kRdramMask), 16u);
            std::memcpy(g_snapshot.point.color, rdram + ((gsCtx + 0x220u) & kRdramMask), 16u);
            std::memcpy(g_snapshot.point.attenuation, rdram + ((gsCtx + 0x230u) & kRdramMask), 16u);
            g_snapshot.point.slotMask = static_cast<uint8_t>(g_snapshot.lightSlotMask & 0xF0u);
            g_snapshot.point.active = (g_snapshot.point.slotMask != 0u);

            for (uint32_t col = 0u; col < 4u; ++col)
            {
                DirectionalLightSnapshot &dl = g_snapshot.directional[col];
                for (uint32_t row = 0u; row < 4u; ++row)
                {
                    dl.direction[row] = readF32(rdram, gsCtx + 0x240u + (row << 4) + (col << 2));
                }
                std::memcpy(dl.color, rdram + ((gsCtx + 0x280u + (col << 4)) & kRdramMask), 16u);
                dl.active = ((g_snapshot.lightSlotMask & static_cast<uint8_t>(1u << col)) != 0u);
            }

            g_snapshot.sunDirection[0] = readF32(rdram, 0x330890u);
            g_snapshot.sunDirection[1] = readF32(rdram, 0x330894u);
            g_snapshot.sunDirection[2] = readF32(rdram, 0x330898u);

            g_snapshot.material.frameMask4DC = readU32(rdram, gsCtx + 0x4DCu);
            g_snapshot.material.diffuseRgba8 = readU32(rdram, gsCtx + 0x3B8u);
            g_snapshot.material.pass2Rgba8 = readU32(rdram, gsCtx + 0x400u);
            g_snapshot.material.twoPassMode = readU8(rdram, gsCtx + 0x4D5u);
            g_snapshot.material.fogAlphaOverride = readU8(rdram, gsCtx + 0x4D4u);
            g_snapshot.valid = true;
        }

        // Exact 1:1 body of sub_0024D800 (copyLightRigWithTransform).
        void run24D800Body(uint8_t *rdram, uint32_t srcLightData, uint32_t dstEnv, uint32_t transformMat)
        {
            const uint32_t dstLightData = dstEnv + 0xD0u;
            for (uint32_t i = 0u; i < 4u; ++i)
            {
                const uint32_t qOff = i << 4;
                const uint32_t wOff = i << 2;
                std::memcpy(rdram + ((dstLightData + qOff) & kRdramMask),
                            rdram + ((srcLightData + qOff) & kRdramMask), 16u);
                writeU32(rdram, dstLightData + 0x40u + wOff, readU32(rdram, srcLightData + 0x40u + wOff));
                writeU32(rdram, dstLightData + 0x50u + wOff, readU32(rdram, srcLightData + 0x50u + wOff));
                writeU32(rdram, dstLightData + 0x60u + wOff, readU32(rdram, srcLightData + 0x60u + wOff));
                writeU32(rdram, dstLightData + 0x70u + wOff, readU32(rdram, srcLightData + 0x70u + wOff));
                std::memcpy(rdram + ((dstLightData + 0x80u + qOff) & kRdramMask),
                            rdram + ((srcLightData + 0x80u + qOff) & kRdramMask), 16u);
                std::memcpy(rdram + ((dstLightData + 0xC0u + qOff) & kRdramMask),
                            rdram + ((srcLightData + 0xC0u + qOff) & kRdramMask), 16u);
            }
            writeU32(rdram, dstLightData + 0x100u, readU32(rdram, srcLightData + 0x100u));
            writeU32(rdram, dstLightData + 0x104u, readU32(rdram, srcLightData + 0x104u));
            writeU32(rdram, dstEnv + 0x8Cu, 1u);
            std::memcpy(rdram + ((dstEnv + 0x90u) & kRdramMask),
                        rdram + (transformMat & kRdramMask), 64u);
        }

        // Exact 1:1 body of sub_0024DA18 (applySceneLightRig).
        void run24DA18Body(uint8_t *rdram, uint32_t envPtr)
        {
            if (envPtr == 0u)
                return;

            const uint32_t gsCtx = readU32(rdram, 0x32C1E8u); // $gp - 0x2408
            const uint32_t ambRgba8 = readU32(rdram, envPtr + 0x1D0u);
            if (readU32(rdram, gsCtx + 0x480u) != ambRgba8)
            {
                float ambF[4] = {};
                unpackRgba8ToHalfFloat4(ambRgba8, ambF);
                writeU32(rdram, gsCtx + 0x480u, ambRgba8);
                std::memcpy(rdram + ((gsCtx + 0x490u) & kRdramMask), ambF, sizeof(ambF));
                const uint16_t dirty = readU16(rdram, gsCtx + 0x45Cu);
                writeU16(rdram, gsCtx + 0x45Cu, static_cast<uint16_t>(dirty | 0x100u));
            }

            float bestPointAttenZ = 0.0f; // $f20
            uint32_t pointIdx = 0u;       // $s6
            uint32_t dirIdx = 0u;         // $s7
            const uint32_t lightDataBase = envPtr + 0xD0u;
            const uint32_t count = readU32(rdram, lightDataBase + 0x104u);
            g_snapshot.activeLightCount = count;

            const bool isWorldLightRig = (readU32(rdram, envPtr + 0x8Cu) == 0u);
            float bestWorldSunDir[3] = {0.0f, 0.0f, 0.0f};
            float bestWorldSunLum = -1.0f;
            bool hasBestWorldSun = false;

            for (uint32_t slot = 0u; slot < 4u; ++slot)
            {
                const uint32_t curCount = readU32(rdram, lightDataBase + 0x104u);
                if (slot < curCount)
                {
                    writeU8(rdram, envPtr + 0x84u + slot, 1u);

                    const uint32_t rgbPacked = readU32(rdram, envPtr + 0x110u + (slot << 2));
                    float sp0[4] = {};
                    std::memcpy(sp0, rdram + ((lightDataBase + (slot << 4)) & kRdramMask), 16u);

                    const float color[4] = {
                        static_cast<float>(rgbPacked & 0xFFu),
                        static_cast<float>((rgbPacked >> 8) & 0xFFu),
                        static_cast<float>((rgbPacked >> 16) & 0xFFu),
                        0.5f,
                    };

                    const uint32_t lightType = readU32(rdram, envPtr + 0x130u + (slot << 2));
                    if (lightType != 0u)
                    {
                        // Point light path (0x24DC7C..0x24DD7C).
                        float pos[4] = {};
                        float atten[4] = {};
                        std::memcpy(pos, rdram + ((lightDataBase + 0x80u + (slot << 4)) & kRdramMask), 16u);
                        std::memcpy(atten, rdram + ((lightDataBase + 0xC0u + (slot << 4)) & kRdramMask), 16u);
                        std::memcpy(sp0, pos, 16u);

                        if (bestPointAttenZ < atten[2])
                        {
                            const uint32_t curGs = readU32(rdram, 0x32C1E8u);
                            bestPointAttenZ = atten[2];
                            const bool changed =
                                qwordDiffers(rdram, curGs + 0x210u, pos) ||
                                qwordDiffers(rdram, curGs + 0x220u, color) ||
                                qwordDiffers(rdram, curGs + 0x230u, atten);
                            if (changed)
                            {
                                const uint32_t pBit = 1u << ((pointIdx & 0xFFu) + 4u);
                                const uint8_t prevMask = readU8(rdram, curGs + 0x461u);
                                writeU8(rdram, curGs + 0x461u, static_cast<uint8_t>((prevMask & 0x0Fu) | pBit));
                                std::memcpy(rdram + ((curGs + 0x210u) & kRdramMask), pos, 16u);
                                std::memcpy(rdram + ((curGs + 0x220u) & kRdramMask), color, 16u);
                                std::memcpy(rdram + ((curGs + 0x230u) & kRdramMask), atten, 16u);
                                const uint16_t dirty = readU16(rdram, curGs + 0x45Cu);
                                writeU16(rdram, curGs + 0x45Cu, static_cast<uint16_t>(dirty | 0x80u));
                            }
                            ++pointIdx;
                        }
                    }
                    else
                    {
                        // Directional light path (0x24DD80..0x24DEF0).
                        if (isWorldLightRig && dynamicShadowsEnabled())
                        {
                            const float wx = -readF32(rdram, lightDataBase + (slot << 4) + 0x00u);
                            const float wy = -readF32(rdram, lightDataBase + (slot << 4) + 0x04u);
                            const float wz = -readF32(rdram, lightDataBase + (slot << 4) + 0x08u);
                            const float lenSq = wx * wx + wy * wy + wz * wz;
                            const float lum = color[0] + color[1] + color[2];
                            if (lenSq >= 0.25f && lenSq <= 4.0f && lum > bestWorldSunLum)
                            {
                                bestWorldSunLum = lum;
                                bestWorldSunDir[0] = wx;
                                bestWorldSunDir[1] = wy;
                                bestWorldSunDir[2] = wz;
                                hasBestWorldSun = true;
                            }
                        }
                        if (!isWorldLightRig)
                        {
                            float matCols[3][4] = {};
                            std::memcpy(matCols, rdram + ((envPtr + 0x90u) & kRdramMask), sizeof(matCols));
                            float rotated[4] = {};
                            rotateAndNormalizeDir4(matCols, sp0, rotated);
                            std::memcpy(sp0, rotated, 16u);
                        }

                        const uint32_t curGs = readU32(rdram, 0x32C1E8u);
                        const uint32_t col = dirIdx & 0xFFu;
                        const bool changed =
                            qwordDiffers(rdram, curGs + 0x240u + (col << 4), sp0) ||
                            qwordDiffers(rdram, curGs + 0x280u + (col << 4), color);
                        if (changed)
                        {
                            writeDirLightColumn(rdram, curGs, col, sp0);
                            std::memcpy(rdram + ((curGs + 0x280u + (col << 4)) & kRdramMask), color, 16u);
                            const uint8_t prevMask = readU8(rdram, curGs + 0x461u);
                            writeU8(rdram, curGs + 0x461u, static_cast<uint8_t>(prevMask | (1u << col)));
                            const uint16_t dirty = readU16(rdram, curGs + 0x45Cu);
                            writeU16(rdram, curGs + 0x45Cu, static_cast<uint16_t>(dirty | 0x80u));
                        }
                        ++dirIdx;
                    }

                    // 0x24DEF4..0x24DF88: update global sun direction vector (0x330890) for slots 2 & 3.
                    if (slot == 2u || slot == 3u)
                    {
                        if (readU32(rdram, envPtr + 0x8Cu) != 0u)
                        {
                            writeF32(rdram, 0x330890u, -sp0[0]);
                            writeF32(rdram, 0x330894u, -sp0[1]);
                            writeF32(rdram, 0x330898u, -sp0[2]);
                        }
                        else
                        {
                            const uint32_t srcDirAddr = lightDataBase + (slot << 4);
                            writeF32(rdram, 0x330890u, -readF32(rdram, srcDirAddr + 0x00u));
                            writeF32(rdram, 0x330894u, -readF32(rdram, srcDirAddr + 0x04u));
                            writeF32(rdram, 0x330898u, -readF32(rdram, srcDirAddr + 0x08u));
                        }
                    }
                }
                else
                {
                    // Inactive slot path (0x24DF8C..0x24E0AC).
                    const uint32_t curGs = readU32(rdram, 0x32C1E8u);
                    const uint32_t col = slot & 0xFFu;
                    const float zeroDir[4] = {0.0f, 0.0f, 0.0f, 1.0f};
                    const float zeroCol[4] = {0.0f, 0.0f, 0.0f, 0.0f};
                    const bool changed =
                        qwordDiffers(rdram, curGs + 0x240u + (col << 4), zeroDir) ||
                        qwordDiffers(rdram, curGs + 0x280u + (col << 4), zeroCol);
                    if (changed)
                    {
                        writeDirLightColumn(rdram, curGs, col, zeroDir);
                        std::memcpy(rdram + ((curGs + 0x280u + (col << 4)) & kRdramMask), zeroCol, 16u);
                        const uint8_t prevMask = readU8(rdram, curGs + 0x461u);
                        writeU8(rdram, curGs + 0x461u, static_cast<uint8_t>(prevMask | (1u << col)));
                        const uint16_t dirty = readU16(rdram, curGs + 0x45Cu);
                        writeU16(rdram, curGs + 0x45Cu, static_cast<uint16_t>(dirty | 0x80u));
                    }
                    writeU8(rdram, envPtr + 0x84u + slot, 0u);
                }
            }

            // 0x24E0C0..0x24E0EC: mirror active flags & flags dword to global light mirror at 0x3308C0+0x84.
            for (uint32_t i = 0u; i < 4u; ++i)
            {
                writeU8(rdram, 0x3308C0u + 0x84u + i, readU8(rdram, envPtr + 0x84u + i));
            }
            writeU32(rdram, 0x3308C0u + 0x88u, readU32(rdram, envPtr + 0x88u));

            refreshSnapshotFromGsCtx(rdram, readU32(rdram, 0x32C1E8u));
            if (isWorldLightRig && hasBestWorldSun && dynamicShadowsEnabled())
            {
                const float ambRgb[3] = {
                    std::clamp(g_snapshot.ambientFloat[0] * (1.0f / 128.0f), 0.0f, 1.0f),
                    std::clamp(g_snapshot.ambientFloat[1] * (1.0f / 128.0f), 0.0f, 1.0f),
                    std::clamp(g_snapshot.ambientFloat[2] * (1.0f / 128.0f), 0.0f, 1.0f),
                };
                if (ambRgb[0] + ambRgb[1] + ambRgb[2] >= 0.22f)
                {
                    msae_gs::glUpdateShadowLighting(bestWorldSunDir, ambRgb);
                }
            }
        }

        // Exact 1:1 body of sub_0024E2F8 (bindMaterialMetadata).
        void run24E2F8Body(uint8_t *rdram, uint32_t matPtr, uint32_t forceFlag)
        {
            // $gp - 0x22DC = 0x32C314 (material lock)
            if (readU32(rdram, 0x32C314u) != 0u)
                return;

            // $gp - 0x22E8 = 0x32C308 (currently bound material)
            if (forceFlag == 0u && matPtr == readU32(rdram, 0x32C308u))
            {
                if (readS32(rdram, matPtr + 0x14u) >= 0)
                    return;
            }

            const uint8_t matFlags = readU8(rdram, matPtr + 0x28u);
            const uint32_t gsCtx = readU32(rdram, 0x32C1E8u);
            if (((matFlags >> 5) & 1u) == 0u)
            {
                if ((matFlags & 0x80u) != 0u)
                {
                    if (readU8(rdram, gsCtx + 0x460u) != 0u && readU32(rdram, gsCtx + 0x4DCu) != 0u)
                    {
                        writeU32(rdram, gsCtx + 0x4DCu, 0u);
                        writeU32(rdram, gsCtx + 0x458u, readU32(rdram, gsCtx + 0x458u) | 0x00400000u);
                    }
                }
                else
                {
                    if (readU8(rdram, gsCtx + 0x460u) != 0u && readU32(rdram, gsCtx + 0x4DCu) != 0xFF000000u)
                    {
                        writeU32(rdram, gsCtx + 0x4DCu, 0xFF000000u);
                        writeU32(rdram, gsCtx + 0x458u, readU32(rdram, gsCtx + 0x458u) | 0x00400000u);
                    }
                }
            }

            writeU32(rdram, 0x32C308u, matPtr);
            writeU32(rdram, 0x32C1F8u, 1u);

            g_snapshot.material.materialPtr = matPtr;
            g_snapshot.material.flags28 = matFlags;
            g_snapshot.material.state14 = readS32(rdram, matPtr + 0x14u);
            refreshSnapshotFromGsCtx(rdram, gsCtx);
        }

        // Exact 1:1 body of sub_002817E8 (setFogAlphaOverride).
        void run2817E8Body(uint8_t *rdram, uint32_t gsCtx, uint32_t enableFlag, uint32_t alphaByte)
        {
            const uint8_t flag8 = static_cast<uint8_t>(enableFlag & 0xFFu);
            const uint8_t alpha8 = static_cast<uint8_t>(alphaByte & 0xFFu);
            writeU8(rdram, gsCtx + 0x4D4u, flag8);

            const uint32_t curColor = readU32(rdram, gsCtx + 0x3B8u);
            const uint32_t newColor = applyFogAlphaToColor(curColor, flag8, alpha8);
            writeU32(rdram, gsCtx + 0x3B8u, newColor);

            refreshSnapshotFromGsCtx(rdram, gsCtx);
        }

        // Exact 1:1 body of sub_002822E0 (buildOverlayBLightMaterialPacket).
        uint32_t run2822E0Body(uint8_t *rdram, uint32_t gsCtx, uint32_t vifPtr, uint32_t modeFlags)
        {
            const uint8_t twoPass = readU8(rdram, gsCtx + 0x4D5u);

            auto startUnpack = [&](uint32_t &outUnpackHdrAddr, uint32_t &outDataStart) {
                if ((vifPtr & 0xFu) == 0u)
                {
                    writeU32(rdram, vifPtr + 0x00u, 0u);
                    writeU32(rdram, vifPtr + 0x04u, 0u);
                    vifPtr += 8u;
                }
                writeU32(rdram, vifPtr + 0x00u, 0x01000404u); // STCYCL CL=4, WL=4
                outUnpackHdrAddr = vifPtr + 4u;
                vifPtr += 8u;
                outDataStart = vifPtr;
            };

            auto finishUnpack = [&](uint32_t unpackHdrAddr, uint32_t dataStart, uint32_t vuAddr) {
                const uint32_t qwords = ((vifPtr - dataStart) >> 4) & 0xFFu;
                const uint32_t cmd = 0x6C000000u | (qwords << 16) | vuAddr;
                writeU32(rdram, unpackHdrAddr, cmd);
            };

            uint32_t unpackHdrAddr = 0u;
            uint32_t dataStart = 0u;
            startUnpack(unpackHdrAddr, dataStart);
            uint32_t curVuAddr = 0u; // $t9

            const uint32_t pointMask = static_cast<uint32_t>(readU8(rdram, gsCtx + 0x461u)) & 0xF0u;
            if (pointMask != 0u && twoPass != 1u)
            {
                modeFlags |= 0x100u;
            }

            // 0x282350..0x28241C: emit point + directional light block if dirty (bit 0x80) and twoPass != 1.
            if ((readU16(rdram, gsCtx + 0x45Cu) & 0x80u) != 0u && twoPass != 1u)
            {
                if (pointMask != 0u)
                {
                    curVuAddr = 0x2Du;
                    std::memcpy(rdram + (vifPtr & kRdramMask),
                                rdram + ((gsCtx + 0x210u) & kRdramMask), 0xB0u);
                    vifPtr += 0xB0u;
                }
                else
                {
                    curVuAddr = 0x30u;
                    std::memcpy(rdram + (vifPtr & kRdramMask),
                                rdram + ((gsCtx + 0x240u) & kRdramMask), 0x80u);
                    vifPtr += 0x80u;
                }
            }

            // 0x282420..0x2824BC: emit world/normal matrix (q56..q59) if dirty (bit 0x10),
            // otherwise split UNPACK header if lights were emitted before q60 (0x3C).
            if ((readU16(rdram, gsCtx + 0x45Cu) & 0x10u) != 0u)
            {
                if (curVuAddr == 0u)
                    curVuAddr = 0x38u;
                std::memcpy(rdram + (vifPtr & kRdramMask),
                            rdram + ((gsCtx + 0x2C0u) & kRdramMask), 0x40u);
                vifPtr += 0x40u;
            }
            else if (curVuAddr != 0u)
            {
                finishUnpack(unpackHdrAddr, dataStart, curVuAddr);
                startUnpack(unpackHdrAddr, dataStart);
                curVuAddr = 0x3Cu;
            }

            // 0x2824BC..0x282590: Pass 1 ambient, diffuse color, GIFtag, TEX0/CLAMP, and mode/matrix qwords.
            if (curVuAddr == 0u)
                curVuAddr = 0x3Cu;

            std::memcpy(rdram + (vifPtr & kRdramMask),
                        rdram + ((gsCtx + 0x490u) & kRdramMask), 16u);

            float diffuseF[4] = {};
            unpackRgba8ToFloat4(readU32(rdram, gsCtx + 0x3B8u), diffuseF);
            std::memcpy(rdram + ((vifPtr + 0x10u) & kRdramMask), diffuseF, 16u);

            writeU32(rdram, vifPtr + 0x20u, 0x00008002u);
            writeU32(rdram, vifPtr + 0x24u, 0x10000000u);
            writeU64(rdram, vifPtr + 0x28u, 0x0Eu);
            writeU64(rdram, vifPtr + 0x30u, readU64(rdram, gsCtx + 0x390u));
            writeU64(rdram, vifPtr + 0x38u, 0x06u);
            writeU64(rdram, vifPtr + 0x40u, readU64(rdram, gsCtx + 0x380u));
            writeU64(rdram, vifPtr + 0x48u, 0x1Bu);
            vifPtr += 0x50u;

            const bool pass1TexMatDirty = (readU16(rdram, gsCtx + 0x45Cu) & 0x20u) != 0u;
            if (pass1TexMatDirty)
            {
                std::memcpy(rdram + (vifPtr & kRdramMask),
                            rdram + ((gsCtx + 0x330u) & kRdramMask), 16u);
                writeU32(rdram, vifPtr + 0x08u, modeFlags);
                writeU32(rdram, vifPtr + 0x0Cu, twoPass);
                std::memcpy(rdram + ((vifPtr + 0x10u) & kRdramMask),
                            rdram + ((gsCtx + 0x300u) & kRdramMask), 48u);
                vifPtr += 0x40u;
            }
            else
            {
                writeU64(rdram, vifPtr + 0x00u, readU64(rdram, gsCtx + 0x330u));
                writeU32(rdram, vifPtr + 0x08u, modeFlags);
                writeU32(rdram, vifPtr + 0x0Cu, twoPass);
                vifPtr += 0x10u;
            }

            // 0x282594..0x282624: decide whether Pass 2 continues directly or starts a fresh UNPACK at 0x45.
            const bool continuePass2Directly =
                ((readU16(rdram, gsCtx + 0x45Cu) & 0x20u) != 0u) && (twoPass != 0u);
            if (!continuePass2Directly)
            {
                finishUnpack(unpackHdrAddr, dataStart, curVuAddr);
                writeU16(rdram, gsCtx + 0x45Cu, static_cast<uint16_t>(readU16(rdram, gsCtx + 0x45Cu) & 0xFE4Fu));
                writeU32(rdram, gsCtx + 0x458u, readU32(rdram, gsCtx + 0x458u) & 0xFFFFBEFFu);
                if (twoPass == 0u)
                {
                    refreshSnapshotFromGsCtx(rdram, gsCtx);
                    return vifPtr;
                }
                startUnpack(unpackHdrAddr, dataStart);
                curVuAddr = 0x45u;
            }

            // 0x282628..0x282728: Pass 2 GIFtag, TEX0_2/CLAMP_2, specular/env color, and texture matrix.
            writeU32(rdram, vifPtr + 0x00u, 0x00008002u);
            writeU32(rdram, vifPtr + 0x04u, 0x10000000u);
            writeU32(rdram, vifPtr + 0x08u, 0x0Eu);
            writeU32(rdram, vifPtr + 0x0Cu, 0u);
            vifPtr += 0x10u;

            writeU64(rdram, vifPtr + 0x00u, readU64(rdram, gsCtx + 0x3D8u));
            writeU64(rdram, vifPtr + 0x08u, 0x07u);
            vifPtr += 0x10u;

            writeU64(rdram, vifPtr + 0x00u, readU64(rdram, gsCtx + 0x3C8u));
            writeU64(rdram, vifPtr + 0x08u, 0x1Bu);
            vifPtr += 0x10u;

            float pass2F[4] = {};
            unpackRgba8ToFloat4(readU32(rdram, gsCtx + 0x400u), pass2F);
            std::memcpy(rdram + (vifPtr & kRdramMask), pass2F, 16u);
            vifPtr += 0x10u;

            if ((readU16(rdram, gsCtx + 0x45Cu) & 0x40u) != 0u && twoPass != 0u)
            {
                std::memcpy(rdram + (vifPtr & kRdramMask),
                            rdram + ((gsCtx + 0x370u) & kRdramMask), 16u);
                std::memcpy(rdram + ((vifPtr + 0x10u) & kRdramMask),
                            rdram + ((gsCtx + 0x340u) & kRdramMask), 48u);
                vifPtr += 0x40u;
            }
            else
            {
                std::memcpy(rdram + (vifPtr & kRdramMask),
                            rdram + ((gsCtx + 0x370u) & kRdramMask), 16u);
                vifPtr += 0x10u;
            }

            finishUnpack(unpackHdrAddr, dataStart, curVuAddr);
            writeU32(rdram, gsCtx + 0x458u, readU32(rdram, gsCtx + 0x458u) & 0xFFFF7DBFu);
            writeU16(rdram, gsCtx + 0x45Cu, static_cast<uint16_t>(readU16(rdram, gsCtx + 0x45Cu) & 0xFF8Fu));

            refreshSnapshotFromGsCtx(rdram, gsCtx);
            return vifPtr;
        }

        // 0x24D800 hook
        void hook24D800(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
        {
            const uint32_t srcLightData = getRegU32(ctx, 5);
            const uint32_t dstEnv = getRegU32(ctx, 6);
            const uint32_t transformMat = getRegU32(ctx, 7);

            if (diffVerifyEnabled() && g_orig24D800)
            {
                globalDiffStats().checks.fetch_add(1u, std::memory_order_relaxed);
                std::array<uint8_t, 0x150u> savedDst{};
                std::memcpy(savedDst.data(), rdram + ((dstEnv + 0x8Cu) & kRdramMask), savedDst.size());

                R5900Context origCtx = *ctx;
                callGuestFunction(g_orig24D800, 0x24D800u, rdram, &origCtx, runtime);
                std::array<uint8_t, 0x150u> guestDst{};
                std::memcpy(guestDst.data(), rdram + ((dstEnv + 0x8Cu) & kRdramMask), guestDst.size());

                std::memcpy(rdram + ((dstEnv + 0x8Cu) & kRdramMask), savedDst.data(), savedDst.size());
                run24D800Body(rdram, srcLightData, dstEnv, transformMat);

                if (std::memcmp(guestDst.data(), rdram + ((dstEnv + 0x8Cu) & kRdramMask), guestDst.size()) != 0)
                {
                    logDiffMismatch("light_24D800", 0x24D800u, "env_copy", 0u, 1u);
                }
                finishHookReturn(ctx);
                return;
            }

            run24D800Body(rdram, srcLightData, dstEnv, transformMat);
            finishHookReturn(ctx);
        }

        // 0x24DA18 hook
        void hook24DA18(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
        {
            const uint32_t envPtr = getRegU32(ctx, 4);

            if (diffVerifyEnabled() && g_orig24DA18 && envPtr != 0u)
            {
                globalDiffStats().checks.fetch_add(1u, std::memory_order_relaxed);
                const uint32_t gsCtx = readU32(rdram, 0x32C1E8u);

                std::array<uint8_t, 0x300u> savedGs{};
                std::array<uint8_t, 12u> savedSun{};
                std::array<uint8_t, 8u> savedEnvFlags{};
                std::array<uint8_t, 8u> savedMirror{};

                std::memcpy(savedGs.data(), rdram + ((gsCtx + 0x200u) & kRdramMask), savedGs.size());
                std::memcpy(savedSun.data(), rdram + 0x330890u, savedSun.size());
                std::memcpy(savedEnvFlags.data(), rdram + ((envPtr + 0x84u) & kRdramMask), savedEnvFlags.size());
                std::memcpy(savedMirror.data(), rdram + 0x330944u, savedMirror.size());

                R5900Context origCtx = *ctx;
                callGuestFunction(g_orig24DA18, 0x24DA18u, rdram, &origCtx, runtime);

                std::array<uint8_t, 0x300u> guestGs{};
                std::array<uint8_t, 12u> guestSun{};
                std::array<uint8_t, 8u> guestMirror{};
                std::memcpy(guestGs.data(), rdram + ((gsCtx + 0x200u) & kRdramMask), guestGs.size());
                std::memcpy(guestSun.data(), rdram + 0x330890u, guestSun.size());
                std::memcpy(guestMirror.data(), rdram + 0x330944u, guestMirror.size());

                std::memcpy(rdram + ((gsCtx + 0x200u) & kRdramMask), savedGs.data(), savedGs.size());
                std::memcpy(rdram + 0x330890u, savedSun.data(), savedSun.size());
                std::memcpy(rdram + ((envPtr + 0x84u) & kRdramMask), savedEnvFlags.data(), savedEnvFlags.size());
                std::memcpy(rdram + 0x330944u, savedMirror.data(), savedMirror.size());

                run24DA18Body(rdram, envPtr);

                // Compare sun direction (2 ULP), light masks, ambient, and light slots.
                for (uint32_t i = 0u; i < 3u; ++i)
                {
                    float gSun = 0.0f;
                    std::memcpy(&gSun, guestSun.data() + (i << 2), 4u);
                    const float dSun = readF32(rdram, 0x330890u + (i << 2));
                    if (!floatBitsNear(gSun, dSun, 2u))
                    {
                        logDiffMismatch("light_24DA18", 0x24DA18u, "sunDir", f32ToBits(gSun), f32ToBits(dSun));
                    }
                }
                if (guestGs[0x261u] != readU8(rdram, gsCtx + 0x461u))
                {
                    logDiffMismatch("light_24DA18", 0x24DA18u, "slotMask",
                                    guestGs[0x261u], readU8(rdram, gsCtx + 0x461u));
                }
                if (std::memcmp(guestMirror.data(), rdram + 0x330944u, guestMirror.size()) != 0)
                {
                    logDiffMismatch("light_24DA18", 0x24DA18u, "mirror", 0u, 1u);
                }
                finishHookReturn(ctx);
                return;
            }

            run24DA18Body(rdram, envPtr);
            finishHookReturn(ctx);
        }

        // 0x24E2F8 hook
        void hook24E2F8(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
        {
            const uint32_t matPtr = getRegU32(ctx, 4);
            const uint32_t forceFlag = getRegU32(ctx, 5);

            if (diffVerifyEnabled() && g_orig24E2F8)
            {
                globalDiffStats().checks.fetch_add(1u, std::memory_order_relaxed);
                const uint32_t gsCtx = readU32(rdram, 0x32C1E8u);
                const uint32_t savedMat = readU32(rdram, 0x32C308u);
                const uint32_t savedDirty = readU32(rdram, 0x32C1F8u);
                const uint32_t savedMask = readU32(rdram, gsCtx + 0x4DCu);
                const uint32_t savedFlags = readU32(rdram, gsCtx + 0x458u);

                R5900Context origCtx = *ctx;
                callGuestFunction(g_orig24E2F8, 0x24E2F8u, rdram, &origCtx, runtime);
                const uint32_t gMat = readU32(rdram, 0x32C308u);
                const uint32_t gDirty = readU32(rdram, 0x32C1F8u);
                const uint32_t gMask = readU32(rdram, gsCtx + 0x4DCu);
                const uint32_t gFlags = readU32(rdram, gsCtx + 0x458u);

                writeU32(rdram, 0x32C308u, savedMat);
                writeU32(rdram, 0x32C1F8u, savedDirty);
                writeU32(rdram, gsCtx + 0x4DCu, savedMask);
                writeU32(rdram, gsCtx + 0x458u, savedFlags);

                run24E2F8Body(rdram, matPtr, forceFlag);

                if (gMat != readU32(rdram, 0x32C308u) ||
                    gDirty != readU32(rdram, 0x32C1F8u) ||
                    gMask != readU32(rdram, gsCtx + 0x4DCu) ||
                    gFlags != readU32(rdram, gsCtx + 0x458u))
                {
                    logDiffMismatch("light_24E2F8", 0x24E2F8u, "matBind", gMask, readU32(rdram, gsCtx + 0x4DCu));
                }
                finishHookReturn(ctx);
                return;
            }

            run24E2F8Body(rdram, matPtr, forceFlag);
            finishHookReturn(ctx);
        }

        // 0x2817E8 hook
        void hook2817E8(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
        {
            const uint32_t gsCtx = getRegU32(ctx, 4);
            const uint32_t enableFlag = getRegU32(ctx, 5);
            const uint32_t alphaByte = getRegU32(ctx, 6);

            if (diffVerifyEnabled() && g_orig2817E8)
            {
                globalDiffStats().checks.fetch_add(1u, std::memory_order_relaxed);
                const uint8_t savedFlag = readU8(rdram, gsCtx + 0x4D4u);
                const uint32_t savedColor = readU32(rdram, gsCtx + 0x3B8u);

                R5900Context origCtx = *ctx;
                callGuestFunction(g_orig2817E8, 0x2817E8u, rdram, &origCtx, runtime);
                const uint8_t gFlag = readU8(rdram, gsCtx + 0x4D4u);
                const uint32_t gColor = readU32(rdram, gsCtx + 0x3B8u);

                writeU8(rdram, gsCtx + 0x4D4u, savedFlag);
                writeU32(rdram, gsCtx + 0x3B8u, savedColor);

                run2817E8Body(rdram, gsCtx, enableFlag, alphaByte);
                if (gFlag != readU8(rdram, gsCtx + 0x4D4u) || gColor != readU32(rdram, gsCtx + 0x3B8u))
                {
                    logDiffMismatch("light_2817E8", 0x2817E8u, "fogAlpha", gColor, readU32(rdram, gsCtx + 0x3B8u));
                }
                finishHookReturn(ctx);
                return;
            }

            run2817E8Body(rdram, gsCtx, enableFlag, alphaByte);
            finishHookReturn(ctx);
        }

        // 0x2822E0 hook
        void hook2822E0(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
        {
            const uint32_t gsCtx = getRegU32(ctx, 4);
            const uint32_t vifPtr = getRegU32(ctx, 5);
            const uint32_t modeFlags = getRegU32(ctx, 6);

            if (diffVerifyEnabled() && g_orig2822E0)
            {
                globalDiffStats().checks.fetch_add(1u, std::memory_order_relaxed);
                const uint32_t saved458 = readU32(rdram, gsCtx + 0x458u);
                const uint16_t saved45C = readU16(rdram, gsCtx + 0x45Cu);

                R5900Context origCtx = *ctx;
                callGuestFunction(g_orig2822E0, 0x2822E0u, rdram, &origCtx, runtime);
                const uint32_t guestEnd = getRegU32(&origCtx, 2);
                const uint32_t guest458 = readU32(rdram, gsCtx + 0x458u);
                const uint16_t guest45C = readU16(rdram, gsCtx + 0x45Cu);
                const uint32_t byteLen = (guestEnd >= vifPtr && (guestEnd - vifPtr) <= 0x400u)
                                             ? (guestEnd - vifPtr)
                                             : 0u;
                std::array<uint8_t, 0x400u> guestPkt{};
                if (byteLen > 0u)
                    std::memcpy(guestPkt.data(), rdram + (vifPtr & kRdramMask), byteLen);

                writeU32(rdram, gsCtx + 0x458u, saved458);
                writeU16(rdram, gsCtx + 0x45Cu, saved45C);

                const uint32_t decompEnd = run2822E0Body(rdram, gsCtx, vifPtr, modeFlags);
                if (guestEnd != decompEnd)
                {
                    logDiffMismatch("light_2822E0", 0x2822E0u, "endPtr", guestEnd, decompEnd);
                }
                else if (guest458 != readU32(rdram, gsCtx + 0x458u) ||
                         guest45C != readU16(rdram, gsCtx + 0x45Cu))
                {
                    logDiffMismatch("light_2822E0", 0x2822E0u, "dirtyFlags", guest45C, readU16(rdram, gsCtx + 0x45Cu));
                }
                else if (byteLen > 0u &&
                         std::memcmp(guestPkt.data(), rdram + (vifPtr & kRdramMask), byteLen) != 0)
                {
                    logDiffMismatch("light_2822E0", 0x2822E0u, "vifBytes", byteLen, 0u);
                }

                setReturnU32(ctx, decompEnd);
                finishHookReturn(ctx);
                return;
            }

            const uint32_t outPtr = run2822E0Body(rdram, gsCtx, vifPtr, modeFlags);
            setReturnU32(ctx, outPtr);
            finishHookReturn(ctx);
        }
    } // namespace

    bool isEnabled()
    {
        static const bool enabled = moduleToggleEnabled("MSAE_DECOMP_LIGHTING", dynamicShadowsEnabled());
        return enabled;
    }

    const SceneLightingSnapshot &currentSnapshot()
    {
        return g_snapshot;
    }

    void unpackRgba8ToHalfFloat4(uint32_t rgba8, float out[4])
    {
        out[0] = static_cast<float>(rgba8 & 0xFFu) * 0.5f;
        out[1] = static_cast<float>((rgba8 >> 8) & 0xFFu) * 0.5f;
        out[2] = static_cast<float>((rgba8 >> 16) & 0xFFu) * 0.5f;
        out[3] = static_cast<float>((rgba8 >> 24) & 0xFFu) * 0.5f;
    }

    void rotateAndNormalizeDir4(const float mat3x3Cols[3][4], const float inDir[4], float outDir[4])
    {
        // Exact 0x24DD94..0x24DDF0: 3x3 column-major multiply keeping w, then 4D vrsqrt normalize.
        const float rx = mat3x3Cols[0][0] * inDir[0] + mat3x3Cols[1][0] * inDir[1] + mat3x3Cols[2][0] * inDir[2];
        const float ry = mat3x3Cols[0][1] * inDir[0] + mat3x3Cols[1][1] * inDir[1] + mat3x3Cols[2][1] * inDir[2];
        const float rz = mat3x3Cols[0][2] * inDir[0] + mat3x3Cols[1][2] * inDir[1] + mat3x3Cols[2][2] * inDir[2];
        const float rw = inDir[3];

        const float lenSq = rx * rx + ry * ry + rz * rz + rw * rw;
        const float inv = 1.0f / std::sqrt(lenSq);
        outDir[0] = rx * inv;
        outDir[1] = ry * inv;
        outDir[2] = rz * inv;
        outDir[3] = rw * inv;
    }

    uint32_t applyFogAlphaToColor(uint32_t baseRgba8, uint8_t overrideFlag, uint8_t overrideAlpha)
    {
        const uint32_t rgb = baseRgba8 & 0x00FFFFFFu;
        if (overrideFlag != 0u)
        {
            return rgb | (static_cast<uint32_t>(overrideAlpha) << 24);
        }
        return rgb | 0xFF000000u;
    }

    void installHooks(PS2Runtime &runtime)
    {
        if (!isEnabled())
            return;

        g_orig24D800 = runtime.lookupFunction(0x24D800u);
        g_orig24DA18 = runtime.lookupFunction(0x24DA18u);
        g_orig24E2F8 = runtime.lookupFunction(0x24E2F8u);
        g_orig2817E8 = runtime.lookupFunction(0x2817E8u);
        g_orig2822E0 = runtime.lookupFunction(0x2822E0u);

        if (g_orig24D800)
            runtime.replaceFunction(0x24D800u, hook24D800);
        if (g_orig24DA18)
            runtime.replaceFunction(0x24DA18u, hook24DA18);
        if (g_orig24E2F8)
            runtime.replaceFunction(0x24E2F8u, hook24E2F8);
        if (g_orig2817E8)
            runtime.replaceFunction(0x2817E8u, hook2817E8);
        if (g_orig2822E0)
            runtime.replaceFunction(0x2822E0u, hook2822E0);
    }
} // namespace msae::decomp::lighting
