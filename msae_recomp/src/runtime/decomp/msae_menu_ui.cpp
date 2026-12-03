#include "msae_menu_ui.h"
#include "msae_decomp_common.h"
#include "runtime/ps2_mouse_host.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <vector>

namespace msae::decomp::menuui
{
    namespace
    {
        constexpr uint16_t kPadUp = 0x0010u;
        constexpr uint16_t kPadRight = 0x0020u;
        constexpr uint16_t kPadDown = 0x0040u;
        constexpr uint16_t kPadLeft = 0x0080u;
        constexpr uint16_t kPadStart = 0x0008u;
        constexpr uint16_t kPadCircle = 0x2000u;
        constexpr uint16_t kPadCross = 0x4000u;

        PS2Runtime::RecompiledFunction g_orig1C57D0 = nullptr;
        PS2Runtime::RecompiledFunction g_orig1CC260 = nullptr;
        PS2Runtime::RecompiledFunction g_orig1CC8F8 = nullptr;
        PS2Runtime::RecompiledFunction g_orig1CC680 = nullptr;
        PS2Runtime::RecompiledFunction g_orig1CD5B8 = nullptr;
        PS2Runtime::RecompiledFunction g_orig1C5338 = nullptr;
        PS2Runtime::RecompiledFunction g_orig1C5018 = nullptr;
        PS2Runtime::RecompiledFunction g_orig1CE490 = nullptr;

        constexpr size_t kMaxTrackedItems = 256u;
        uint32_t g_drawnMenuPtr = 0u;
        int32_t g_drawnItemCount = 0;
        std::array<MenuItemBox, kMaxTrackedItems> g_drawnBoxes{};

        inline uint32_t gpRelAddr(const R5900Context *ctx, int32_t disp)
        {
            return static_cast<uint32_t>(static_cast<int32_t>(getRegU32(ctx, 28)) + disp);
        }

        inline uint32_t getItemByIndexImpl(const uint8_t *rdram, uint32_t menuPtr, int32_t idx)
        {
            if (menuPtr == 0u || idx < 0)
                return 0u;
            const int32_t count = readS32(rdram, menuPtr + 0x04u);
            if (idx >= count)
                return 0u;
            const uint32_t itemsArr = readU32(rdram, menuPtr + 0x00u);
            if (itemsArr == 0u)
                return 0u;
            return readU32(rdram, itemsArr + static_cast<uint32_t>(idx) * 4u);
        }

        inline uint32_t advanceCmdImpl(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime,
                                       uint32_t itemPtr, uint32_t cmdPtr, uint32_t firstCmdPtr)
        {
            R5900Context sub = *ctx;
            setRegU32(&sub, 4, itemPtr);
            setRegU32(&sub, 5, cmdPtr);
            setRegU32(&sub, 6, firstCmdPtr);
            callGuestAddress(0x1CDF10u, rdram, &sub, runtime);
            return getRegU32(&sub, 2);
        }

        inline uint32_t findCmdImpl(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime,
                                    uint32_t itemPtr, uint32_t cmdType)
        {
            if (itemPtr == 0u)
                return 0u;
            const uint32_t firstCmd = readU32(rdram, itemPtr + 0x00u);
            uint32_t cmd = firstCmd;
            uint32_t guard = 0u;
            while (cmd != 0u && guard < 256u)
            {
                if (readU32(rdram, cmd) == cmdType)
                    return cmd;
                cmd = advanceCmdImpl(rdram, ctx, runtime, itemPtr, cmd, firstCmd);
                ++guard;
            }
            return 0u;
        }

        inline int32_t getLinkedHighlightIdxImpl(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime,
                                                 uint32_t itemPtr)
        {
            const uint32_t cmd = findCmdImpl(rdram, ctx, runtime, itemPtr, 0x09u);
            if (cmd == 0u)
                return -1;
            return readS32(rdram, cmd + 0x04u);
        }

        inline void resolveNavTargetImpl(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime,
                                         uint32_t itemPtr, uint32_t dirCmdType,
                                         int32_t *outIdx, uint32_t menuPtr, int depth = 0)
        {
            if (depth > 64 || itemPtr == 0u || menuPtr == 0u || !outIdx)
                return;
            const uint32_t cmd = findCmdImpl(rdram, ctx, runtime, itemPtr, dirCmdType);
            if (cmd == 0u)
                return;
            const int32_t targetIdx = readS32(rdram, cmd + 0x04u);
            const uint32_t targetItem = getItemByIndexImpl(rdram, menuPtr, targetIdx);
            if (targetItem == 0u)
                return;
            const uint32_t flags = readU32(rdram, targetItem + 0x08u);
            const bool isHidden = ((flags >> 29u) & 1u) != 0u;
            const bool isDisabled = (((flags >> 28u) & 1u) != 0u) && (((flags >> 8u) & 1u) != 0u);
            if (isHidden || isDisabled)
            {
                resolveNavTargetImpl(rdram, ctx, runtime, targetItem, dirCmdType, outIdx, menuPtr, depth + 1);
            }
            else
            {
                *outIdx = targetIdx;
            }
        }

        inline bool isMenuNamed(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime,
                                uint32_t menuMgrPtr, uint32_t nameStrAddr)
        {
            if (menuMgrPtr == 0u)
                return false;
            R5900Context sub = *ctx;
            setRegU32(&sub, 4, menuMgrPtr);
            setRegU32(&sub, 5, nameStrAddr);
            callGuestAddress(0x1CED88u, rdram, &sub, runtime);
            return getRegU32(&sub, 2) != 0u;
        }

        inline void playHighlightSfx(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime, uint32_t itemPtr)
        {
            if (itemPtr == 0u)
                return;
            R5900Context sub = *ctx;
            setRegU32(&sub, 4, itemPtr);
            setRegU32(&sub, 5, 3u);
            callGuestAddress(0x1CDCF0u, rdram, &sub, runtime);
        }

        inline void applyMouseMenuInteraction(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime,
                                              uint32_t menuPtr, int32_t &curSel)
        {
            const ps2_mouse_host::HostMouseSnapshot snap = ps2_mouse_host::readSnapshot();
            const bool mouseMoved = ps2_mouse_host::consumeMouseMoved();
            bool leftClicked = false;
            bool rightClicked = false;
            ps2_mouse_host::consumeClickEdges(leftClicked, rightClicked);
            const float wheel = ps2_mouse_host::consumeWheelDelta();

            if (!snap.windowFocused || !snap.insideViewport)
                return;

            if (rightClicked)
            {
                ps2_mouse_host::injectMenuPadPulse(kPadCircle, 65);
            }

            if (std::fabs(wheel) >= 0.5f && curSel >= 0)
            {
                const uint32_t curItem = getItemByIndexImpl(rdram, menuPtr, curSel);
                if (curItem != 0u)
                {
                    const bool hasVert = (findCmdImpl(rdram, ctx, runtime, curItem, 3u) != 0u) ||
                                         (findCmdImpl(rdram, ctx, runtime, curItem, 4u) != 0u);
                    if (hasVert)
                    {
                        ps2_mouse_host::injectMenuPadPulse((wheel > 0.0f) ? kPadUp : kPadDown, 50);
                    }
                    else
                    {
                        const bool hasHoriz = (findCmdImpl(rdram, ctx, runtime, curItem, 5u) != 0u) ||
                                              (findCmdImpl(rdram, ctx, runtime, curItem, 6u) != 0u);
                        if (hasHoriz)
                        {
                            ps2_mouse_host::injectMenuPadPulse((wheel > 0.0f) ? kPadLeft : kPadRight, 50);
                        }
                    }
                }
            }

            const int32_t itemCount = readS32(rdram, menuPtr + 0x04u);
            std::vector<MenuHitCandidate> candidates;
            size_t reachableCount = 0u;

            if (g_drawnMenuPtr == menuPtr && itemCount > 0 && itemCount <= static_cast<int32_t>(kMaxTrackedItems))
            {
                std::array<bool, kMaxTrackedItems> visited{};
                std::vector<int32_t> queue;
                if (curSel >= 0 && curSel < itemCount)
                {
                    visited[static_cast<size_t>(curSel)] = true;
                    queue.push_back(curSel);
                }

                constexpr uint32_t kNavCmds[5] = {3u, 4u, 5u, 6u, 7u};
                for (int32_t i = 0; i < itemCount; ++i)
                {
                    if (visited[static_cast<size_t>(i)])
                        continue;
                    const uint32_t itemPtr = getItemByIndexImpl(rdram, menuPtr, i);
                    if (itemPtr == 0u)
                        continue;
                    const uint32_t flags = readU32(rdram, itemPtr + 0x08u);
                    if (((flags >> 29u) & 1u) != 0u)
                        continue;
                    for (uint32_t dirCmd : kNavCmds)
                    {
                        if (findCmdImpl(rdram, ctx, runtime, itemPtr, dirCmd) != 0u)
                        {
                            visited[static_cast<size_t>(i)] = true;
                            queue.push_back(i);
                            break;
                        }
                    }
                }

                for (size_t q = 0u; q < queue.size(); ++q)
                {
                    const int32_t idx = queue[q];
                    const uint32_t itemPtr = getItemByIndexImpl(rdram, menuPtr, idx);
                    if (itemPtr == 0u)
                        continue;

                    for (uint32_t dirCmd : kNavCmds)
                    {
                        int32_t nextIdx = -1;
                        resolveNavTargetImpl(rdram, ctx, runtime, itemPtr, dirCmd, &nextIdx, menuPtr);
                        if (nextIdx >= 0 && nextIdx < itemCount && !visited[static_cast<size_t>(nextIdx)])
                        {
                            visited[static_cast<size_t>(nextIdx)] = true;
                            queue.push_back(nextIdx);
                        }
                    }
                }

                reachableCount = queue.size();
                candidates.reserve(queue.size());

                for (int32_t idx : queue)
                {
                    const uint32_t itemPtr = getItemByIndexImpl(rdram, menuPtr, idx);
                    if (itemPtr == 0u)
                        continue;
                    const uint32_t flags = readU32(rdram, itemPtr + 0x08u);
                    const bool isHidden = ((flags >> 29u) & 1u) != 0u;
                    const bool isDisabled = ((flags >> 28u) & 1u) != 0u;
                    if (isHidden || isDisabled)
                        continue;

                    MenuItemBox merged = g_drawnBoxes[static_cast<size_t>(idx)];
                    const int32_t linkedIdx = getLinkedHighlightIdxImpl(rdram, ctx, runtime, itemPtr);
                    if (linkedIdx >= 0 && linkedIdx < itemCount)
                    {
                        const MenuItemBox &lb = g_drawnBoxes[static_cast<size_t>(linkedIdx)];
                        if (lb.valid)
                        {
                            if (!merged.valid)
                            {
                                merged = lb;
                            }
                            else
                            {
                                merged.minX = std::min(merged.minX, lb.minX);
                                merged.minY = std::min(merged.minY, lb.minY);
                                merged.maxX = std::max(merged.maxX, lb.maxX);
                                merged.maxY = std::max(merged.maxY, lb.maxY);
                            }
                        }
                    }

                    if (!merged.valid)
                    {
                        const uint32_t posCmd = findCmdImpl(rdram, ctx, runtime, itemPtr, 0x0Bu);
                        if (posCmd != 0u)
                        {
                            float px = readF32(rdram, posCmd + 0x04u);
                            float py = readF32(rdram, posCmd + 0x08u);
                            const uint32_t offCmd = findCmdImpl(rdram, ctx, runtime, itemPtr, 0x0Du);
                            if (offCmd != 0u)
                            {
                                px += readF32(rdram, offCmd + 0x04u);
                                py += readF32(rdram, offCmd + 0x08u);
                            }
                            const float gsXCenter = px * (512.0f / 480.0f);
                            const float gsYCenter = py * (4.0f / 3.0f) * (512.0f / 448.0f);
                            if (std::isfinite(gsXCenter) && std::isfinite(gsYCenter) &&
                                gsXCenter >= 0.0f && gsXCenter <= 512.0f &&
                                gsYCenter >= 0.0f && gsYCenter <= 512.0f)
                            {
                                merged.minX = gsXCenter - 55.0f;
                                merged.maxX = gsXCenter + 55.0f;
                                merged.minY = gsYCenter - 12.0f;
                                merged.maxY = gsYCenter + 12.0f;
                                merged.valid = true;
                            }
                        }
                    }

                    if (merged.valid)
                    {
                        candidates.push_back(MenuHitCandidate{idx, merged});
                    }
                }
            }

            const int32_t hitIdx = hitTestMenuBoxes(candidates, snap.gsX, snap.gsY, 6.0f);

            if (mouseMoved && hitIdx >= 0 && hitIdx != curSel)
            {
                curSel = hitIdx;
                writeS32(rdram, menuPtr + 0x0Cu, hitIdx);
                playHighlightSfx(rdram, ctx, runtime, getItemByIndexImpl(rdram, menuPtr, hitIdx));
            }

            if (leftClicked)
            {
                if (hitIdx >= 0)
                {
                    if (hitIdx != curSel)
                    {
                        curSel = hitIdx;
                        writeS32(rdram, menuPtr + 0x0Cu, hitIdx);
                    }
                    ps2_mouse_host::injectMenuPadPulse(kPadCross, 65);
                }
                else if (reachableCount <= 1u)
                {
                    // Single-prompt screens (StartScreenMenu, Legal/Language/Saving/Loading continue)
                    ps2_mouse_host::injectMenuPadPulse(static_cast<uint16_t>(kPadCross | kPadStart), 65);
                }
            }
        }

        void hook1C57D0(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
        {
            const uint32_t menuPtr = getRegU32(ctx, 4);
            const int32_t idx = static_cast<int32_t>(getRegU32(ctx, 5));
            const uint32_t result = getItemByIndexImpl(rdram, menuPtr, idx);

            if (diffVerifyEnabled() && g_orig1C57D0)
            {
                R5900Context probe = *ctx;
                callGuestFunction(g_orig1C57D0, 0x1C57D0u, rdram, &probe, runtime);
                const uint32_t expected = getRegU32(&probe, 2);
                globalDiffStats().checks.fetch_add(1u, std::memory_order_relaxed);
                if (expected != result)
                    logDiffMismatch("MenuGetItemByIndex", 0x1C57D0u, "v0", expected, result);
            }

            setRegU32(ctx, 2, result);
            finishHookReturn(ctx);
        }

        void hook1CC260(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
        {
            const uint32_t itemPtr = getRegU32(ctx, 4);
            const uint32_t cmdType = getRegU32(ctx, 5);
            const uint32_t result = findCmdImpl(rdram, ctx, runtime, itemPtr, cmdType);

            if (diffVerifyEnabled() && g_orig1CC260)
            {
                R5900Context probe = *ctx;
                callGuestFunction(g_orig1CC260, 0x1CC260u, rdram, &probe, runtime);
                const uint32_t expected = getRegU32(&probe, 2);
                globalDiffStats().checks.fetch_add(1u, std::memory_order_relaxed);
                if (expected != result)
                    logDiffMismatch("MenuItemFindCmd", 0x1CC260u, "v0", expected, result);
            }

            setRegU32(ctx, 2, result);
            finishHookReturn(ctx);
        }

        void hook1CC8F8(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
        {
            const uint32_t itemPtr = getRegU32(ctx, 4);
            const int32_t result = getLinkedHighlightIdxImpl(rdram, ctx, runtime, itemPtr);

            if (diffVerifyEnabled() && g_orig1CC8F8)
            {
                R5900Context probe = *ctx;
                callGuestFunction(g_orig1CC8F8, 0x1CC8F8u, rdram, &probe, runtime);
                const uint32_t expected = getRegU32(&probe, 2);
                globalDiffStats().checks.fetch_add(1u, std::memory_order_relaxed);
                if (expected != static_cast<uint32_t>(result))
                    logDiffMismatch("MenuItemLinkedHighlight", 0x1CC8F8u, "v0", expected, static_cast<uint32_t>(result));
            }

            setRegS32(ctx, 2, result);
            finishHookReturn(ctx);
        }

        void hook1CC680(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
        {
            const uint32_t itemPtr = getRegU32(ctx, 4);
            const uint32_t dirCmdType = getRegU32(ctx, 5);
            const uint32_t outIdxAddr = getRegU32(ctx, 6);
            const uint32_t menuPtr = getRegU32(ctx, 7);

            int32_t resolved = readS32(rdram, outIdxAddr);
            const int32_t beforeVal = resolved;
            resolveNavTargetImpl(rdram, ctx, runtime, itemPtr, dirCmdType, &resolved, menuPtr);

            if (diffVerifyEnabled() && g_orig1CC680)
            {
                writeS32(rdram, outIdxAddr, beforeVal);
                R5900Context probe = *ctx;
                callGuestFunction(g_orig1CC680, 0x1CC680u, rdram, &probe, runtime);
                const int32_t expected = readS32(rdram, outIdxAddr);
                globalDiffStats().checks.fetch_add(1u, std::memory_order_relaxed);
                if (expected != resolved)
                    logDiffMismatch("MenuResolveNavTarget", 0x1CC680u, "outIdx",
                                    static_cast<uint32_t>(expected), static_cast<uint32_t>(resolved));
            }

            writeS32(rdram, outIdxAddr, resolved);
            finishHookReturn(ctx);
        }

        void hook1CD5B8(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
        {
            const uint32_t valAddr = gpRelAddr(ctx, -0x4618);
            const uint32_t stepAddr = gpRelAddr(ctx, -0x4614);
            float val = readF32(rdram, valAddr);
            float step = readF32(rdram, stepAddr);
            const float inVal = val;
            const float inStep = step;

            stepMenuPulseTimer(val, step);

            if (diffVerifyEnabled() && g_orig1CD5B8)
            {
                R5900Context probe = *ctx;
                callGuestFunction(g_orig1CD5B8, 0x1CD5B8u, rdram, &probe, runtime);
                const float expVal = readF32(rdram, valAddr);
                const float expStep = readF32(rdram, stepAddr);
                globalDiffStats().checks.fetch_add(1u, std::memory_order_relaxed);
                if (!floatBitsNear(expVal, val) || !floatBitsNear(expStep, step))
                {
                    logDiffMismatch("MenuPulseTimerTick", 0x1CD5B8u, "val",
                                    f32ToBits(expVal), f32ToBits(val));
                }
                (void)inVal;
                (void)inStep;
            }

            writeF32(rdram, valAddr, val);
            writeF32(rdram, stepAddr, step);
            ctx->f[0] = val;
            finishHookReturn(ctx);
        }

        void hook1C5338(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
        {
            const uint32_t menuPtr = getRegU32(ctx, 4);
            const uint32_t texTable = getRegU32(ctx, 5);
            const uint32_t palTable = getRegU32(ctx, 6);
            const uint32_t fontTable = getRegU32(ctx, 7);
            const uint32_t styleTable = getRegU32(ctx, 8);

            const int32_t selIdx = readS32(rdram, menuPtr + 0x0Cu);
            int32_t linkedIdx = -1;
            if (selIdx != -1)
            {
                linkedIdx = getLinkedHighlightIdxImpl(rdram, ctx, runtime, getItemByIndexImpl(rdram, menuPtr, selIdx));
            }

            const int32_t itemCount = readS32(rdram, menuPtr + 0x04u);
            const uint32_t itemsArr = readU32(rdram, menuPtr + 0x00u);

            const bool captureBoxes = (itemCount > 0 && itemCount <= static_cast<int32_t>(kMaxTrackedItems));
            if (captureBoxes)
            {
                g_drawnMenuPtr = menuPtr;
                g_drawnItemCount = itemCount;
                for (int32_t i = 0; i < itemCount; ++i)
                    g_drawnBoxes[static_cast<size_t>(i)] = MenuItemBox{};
            }

            const uint32_t vbufGlobalAddr = gpRelAddr(ctx, -0x24B4);

            for (int32_t i = 0; i < itemCount; ++i)
            {
                const uint32_t itemPtr = readU32(rdram, itemsArr + static_cast<uint32_t>(i) * 4u);
                const uint32_t isHighlighted = ((i == linkedIdx) || (i == selIdx)) ? 1u : 0u;

                const uint32_t vbufBefore = readU32(rdram, vbufGlobalAddr);
                const uint32_t vStart = (vbufBefore != 0u) ? readU32(rdram, vbufBefore + 0x04u) : 0u;

                R5900Context sub = *ctx;
                setRegU32(&sub, 4, itemPtr);
                setRegU32(&sub, 5, isHighlighted);
                setRegU32(&sub, 6, menuPtr);
                setRegU32(&sub, 7, texTable);
                setRegU32(&sub, 8, palTable);
                setRegU32(&sub, 9, fontTable);
                setRegU32(&sub, 10, styleTable);
                callGuestAddress(0x1C8780u, rdram, &sub, runtime);

                if (captureBoxes)
                {
                    const uint32_t vbufAfter = readU32(rdram, vbufGlobalAddr);
                    if (vbufAfter != 0u)
                    {
                        const uint32_t vEnd = readU32(rdram, vbufAfter + 0x04u);
                        const uint32_t vData = readU32(rdram, vbufAfter + 0x10u);
                        const uint32_t scanStart = (vEnd >= vStart) ? vStart : 0u;
                        if (vData != 0u && vEnd > scanStart)
                        {
                            MenuItemBox box{};
                            box.minX = 1e9f;
                            box.minY = 1e9f;
                            box.maxX = -1e9f;
                            box.maxY = -1e9f;
                            for (uint32_t v = scanStart; v < vEnd; ++v)
                            {
                                const uint32_t vAddr = vData + v * 0x18u;
                                const float x = readF32(rdram, vAddr + 0x00u);
                                const float y = readF32(rdram, vAddr + 0x04u);
                                if (std::isfinite(x) && std::isfinite(y) &&
                                    x >= -64.0f && x <= 1024.0f && y >= -64.0f && y <= 1024.0f)
                                {
                                    box.minX = std::min(box.minX, x);
                                    box.minY = std::min(box.minY, y);
                                    box.maxX = std::max(box.maxX, x);
                                    box.maxY = std::max(box.maxY, y);
                                    box.valid = true;
                                }
                            }
                            if (box.valid && box.maxX > box.minX && box.maxY > box.minY)
                            {
                                g_drawnBoxes[static_cast<size_t>(i)] = box;
                            }
                        }
                    }
                }
            }

            const uint32_t iface = readU32(rdram, menuPtr + 0x28u);
            if (iface != 0u)
            {
                const uint32_t vtbl = readU32(rdram, iface);
                const int16_t thisOff = readS16(rdram, vtbl + 0x38u);
                const uint32_t fnAddr = readU32(rdram, vtbl + 0x3Cu);
                if (fnAddr != 0u)
                {
                    R5900Context sub = *ctx;
                    setRegU32(&sub, 4, static_cast<uint32_t>(static_cast<int32_t>(iface) + thisOff));
                    callGuestAddress(fnAddr, rdram, &sub, runtime);
                }
            }

            finishHookReturn(ctx);
        }

        void hook1C5018(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
        {
            const uint32_t menuPtr = getRegU32(ctx, 4);
            const uint32_t outNextMenuAddr = getRegU32(ctx, 5);
            const uint32_t isTransitioning = getRegU32(ctx, 6);
            const uint32_t mgrPtr = getRegU32(ctx, 7);
            const uint32_t fontTable = getRegU32(ctx, 8);
            const uint32_t styleTable = getRegU32(ctx, 9);

            const uint32_t savedSp = getRegU32(ctx, 29);
            const uint32_t frameSp = savedSp - 0x20u;
            R5900Context frameCtx = *ctx;
            setRegU32(&frameCtx, 29, frameSp);

            int32_t curSel = readS32(rdram, menuPtr + 0x0Cu);
            if (menuKmEnabled() && isTransitioning == 0u && !diffVerifyEnabled())
            {
                applyMouseMenuInteraction(rdram, &frameCtx, runtime, menuPtr, curSel);
            }

            int32_t nextSel = curSel;
            writeS32(rdram, frameSp + 0x10u, nextSel);

            int32_t linkedHighlight = -1;
            if (curSel != -1)
            {
                linkedHighlight = getLinkedHighlightIdxImpl(rdram, &frameCtx, runtime,
                                                            getItemByIndexImpl(rdram, menuPtr, curSel));
            }

            const int32_t trigCount = readS32(rdram, menuPtr + 0x30u);
            const uint32_t trigArr = readU32(rdram, menuPtr + 0x2Cu);
            for (int32_t i = 0; i < trigCount; ++i)
            {
                const uint32_t trigItem = readU32(rdram, trigArr + static_cast<uint32_t>(i) * 4u);
                R5900Context sub = frameCtx;
                setRegU32(&sub, 4, trigItem);
                setRegU32(&sub, 5, menuPtr);
                setRegU32(&sub, 6, mgrPtr);
                callGuestAddress(0x1C5D50u, rdram, &sub, runtime);
                if (getRegU32(&sub, 2) != 0u)
                {
                    R5900Context act = frameCtx;
                    setRegU32(&act, 4, menuPtr);
                    setRegU32(&act, 5, 8u);
                    setRegU32(&act, 6, static_cast<uint32_t>(i));
                    callGuestAddress(0x1C5840u, rdram, &act, runtime);
                }
            }

            const uint32_t globalMenuMgr = readU32(rdram, 0x32D3D4u);
            const bool isFestivalMenu = isMenuNamed(rdram, &frameCtx, runtime, globalMenuMgr, 0x3056E8u);

            auto callOnUpdate = [&]() {
                const uint32_t iface = readU32(rdram, menuPtr + 0x28u);
                if (iface != 0u)
                {
                    const uint32_t vtbl = readU32(rdram, iface);
                    const int16_t thisOff = readS16(rdram, vtbl + 0x18u);
                    const uint32_t fnAddr = readU32(rdram, vtbl + 0x1Cu);
                    if (fnAddr != 0u)
                    {
                        R5900Context sub = frameCtx;
                        setRegU32(&sub, 4, static_cast<uint32_t>(static_cast<int32_t>(iface) + thisOff));
                        callGuestAddress(fnAddr, rdram, &sub, runtime);
                    }
                }
            };

            auto runItemUpdates = [&]() {
                const int32_t itemCount = readS32(rdram, menuPtr + 0x04u);
                const uint32_t itemsArr = readU32(rdram, menuPtr + 0x00u);
                for (int32_t i = 0; i < itemCount; ++i)
                {
                    const uint32_t itemPtr = readU32(rdram, itemsArr + static_cast<uint32_t>(i) * 4u);
                    const uint32_t curSelectedInMenu = readU32(rdram, menuPtr + 0x0Cu);
                    const uint32_t isHighlighted =
                        ((i == linkedHighlight) || (static_cast<uint32_t>(i) == curSelectedInMenu)) ? 1u : 0u;

                    writeU32(rdram, frameSp + 0x00u, styleTable);
                    R5900Context sub = frameCtx;
                    setRegU32(&sub, 4, itemPtr);
                    setRegU32(&sub, 5, isTransitioning);
                    setRegU32(&sub, 6, static_cast<uint32_t>(i));
                    setRegU32(&sub, 7, isHighlighted);
                    setRegU32(&sub, 8, frameSp + 0x10u);
                    setRegU32(&sub, 9, outNextMenuAddr);
                    setRegU32(&sub, 10, menuPtr);
                    setRegU32(&sub, 11, mgrPtr);
                    callGuestAddress(0x1C7400u, rdram, &sub, runtime);
                    (void)fontTable;
                }
                writeU32(rdram, menuPtr + 0x0Cu, readU32(rdram, frameSp + 0x10u));
            };

            if (isFestivalMenu)
            {
                callOnUpdate();
                runItemUpdates();
            }
            else
            {
                runItemUpdates();
                callOnUpdate();
            }

            finishHookReturn(ctx);
        }

        void hook1CE490(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
        {
            const uint32_t mgrPtr = getRegU32(ctx, 4);

            auto syncMenuHostState = [&]() {
                if (!menuKmEnabled() || diffVerifyEnabled())
                    return;
                const int32_t curIdx = readS32(rdram, mgrPtr + 0x38u);
                if (curIdx >= 0)
                {
                    ps2_mouse_host::setMenuActive(true);
                    ps2_mouse_host::setDesiredCursorMode(ps2_mouse_host::CursorMode::Normal);
                    ps2_mouse_host::setStartScreenActive(isMenuNamed(rdram, ctx, runtime, mgrPtr, 0x309730u));
                    const bool isPauseMenu = isMenuNamed(rdram, ctx, runtime, mgrPtr, 0x2E4330u) ||
                                             isMenuNamed(rdram, ctx, runtime, mgrPtr, 0x2E4340u) ||
                                             isMenuNamed(rdram, ctx, runtime, mgrPtr, 0x2E45B8u);
                    ps2_mouse_host::setPauseMenuActive(isPauseMenu);
                }
                else
                {
                    ps2_mouse_host::setMenuActive(false);
                }
            };

            syncMenuHostState();

            if (g_orig1CE490)
            {
                callGuestFunction(g_orig1CE490, 0x1CE490u, rdram, ctx, runtime);
            }

            syncMenuHostState();
            finishHookReturn(ctx);
        }
    } // namespace

    bool isEnabled()
    {
        return moduleToggleEnabled("MSAE_DECOMP_MENU_UI");
    }

    int32_t hitTestMenuBoxes(const std::vector<MenuHitCandidate> &candidates,
                             float gsX,
                             float gsY,
                             float padding)
    {
        int32_t bestIdx = -1;
        float bestArea = 1e30f;
        for (const auto &c : candidates)
        {
            if (!c.box.valid)
                continue;
            const float x0 = c.box.minX - padding;
            const float y0 = c.box.minY - padding;
            const float x1 = c.box.maxX + padding;
            const float y1 = c.box.maxY + padding;
            if (gsX >= x0 && gsX <= x1 && gsY >= y0 && gsY <= y1)
            {
                const float area = c.box.area();
                if (area < bestArea)
                {
                    bestArea = area;
                    bestIdx = c.itemIndex;
                }
            }
        }
        return bestIdx;
    }

    void stepMenuPulseTimer(float &val, float &step)
    {
        constexpr float kUpper = 1.0200000e0f; // 0x3F828F5C
        constexpr float kLower = 0.9800000e0f; // 0x3F7AE148
        if (val > kUpper || val < kLower)
        {
            step = -step;
        }
        val += step;
    }

    void installHooks(PS2Runtime &runtime)
    {
        if (!isEnabled())
            return;

        auto hook = [&](uint32_t addr, PS2Runtime::RecompiledFunction &orig, PS2Runtime::RecompiledFunction fn) {
            orig = runtime.lookupFunction(addr);
            if (orig)
                runtime.replaceFunction(addr, fn);
        };

        hook(0x1C57D0u, g_orig1C57D0, hook1C57D0);
        hook(0x1CC260u, g_orig1CC260, hook1CC260);
        hook(0x1CC8F8u, g_orig1CC8F8, hook1CC8F8);
        hook(0x1CC680u, g_orig1CC680, hook1CC680);
        hook(0x1CD5B8u, g_orig1CD5B8, hook1CD5B8);
        hook(0x1C5338u, g_orig1C5338, hook1C5338);
        hook(0x1C5018u, g_orig1C5018, hook1C5018);
        hook(0x1CE490u, g_orig1CE490, hook1CE490);
    }
} // namespace msae::decomp::menuui
