#include "runtime/ps2_mouse_host.h"

#include "raylib.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <mutex>

namespace ps2_mouse_host
{
    namespace
    {
        std::mutex g_mutex;

        HostMouseSnapshot g_snapshot{};
        float g_accumDx = 0.0f;
        float g_accumDy = 0.0f;
        float g_accumWheel = 0.0f;
        bool g_leftClicked = false;
        bool g_rightClicked = false;
        bool g_mouseMoved = false;

        bool g_hasPrevPos = false;
        float g_prevWindowX = 0.0f;
        float g_prevWindowY = 0.0f;

        bool g_hasViewport = false;
        float g_vpDstX = 0.0f;
        float g_vpDstY = 0.0f;
        float g_vpDstW = 1280.0f;
        float g_vpDstH = 720.0f;
        float g_vpDispW = 512.0f;
        float g_vpDispH = 512.0f;
        float g_vpPresentW = 0.0f;
        float g_vpPresentH = 0.0f;
        float g_hostLogicalW = 0.0f;
        float g_hostLogicalH = 0.0f;
        std::atomic<float> g_activeDisplayAspect{16.0f / 9.0f};

        std::atomic<uint8_t> g_desiredCursorMode{static_cast<uint8_t>(CursorMode::Normal)};
        CursorMode g_appliedCursorMode = CursorMode::Normal;
        int g_discardDeltaFrames = 0;

        std::atomic<int64_t> g_lastMenuActiveMs{0};
        std::atomic<bool> g_startScreenActive{false};
        std::atomic<bool> g_pauseMenuActive{false};
        std::atomic<uint16_t> g_lastPadButtons{0u};

        struct PadPulseEntry
        {
            uint16_t mask = 0u;
            int64_t expiryMs = 0;
        };
        constexpr int kMaxPulseEntries = 8;
        PadPulseEntry g_pulses[kMaxPulseEntries]{};

        int64_t steadyNowMs()
        {
            return std::chrono::duration_cast<std::chrono::milliseconds>(
                       std::chrono::steady_clock::now().time_since_epoch())
                .count();
        }
    } // namespace

    void setPresentViewport(float dstX, float dstY, float dstW, float dstH, float dispW, float dispH,
                            float presentW, float presentH)
    {
        if (dstW <= 1.0f || dstH <= 1.0f || dispW <= 1.0f || dispH <= 1.0f)
            return;
        std::lock_guard<std::mutex> lock(g_mutex);
        g_hasViewport = true;
        g_vpDstX = dstX;
        g_vpDstY = dstY;
        g_vpDstW = dstW;
        g_vpDstH = dstH;
        g_vpDispW = dispW;
        g_vpDispH = dispH;
        g_vpPresentW = presentW;
        g_vpPresentH = presentH;
    }

    void setHostLogicalSize(float logicalW, float logicalH)
    {
        if (logicalW <= 1.0f || logicalH <= 1.0f)
            return;
        std::lock_guard<std::mutex> lock(g_mutex);
        g_hostLogicalW = logicalW;
        g_hostLogicalH = logicalH;
    }

    void setActiveDisplayAspect(float aspect)
    {
        if (std::isfinite(aspect) && aspect > 0.1f)
            g_activeDisplayAspect.store(aspect, std::memory_order_release);
    }

    float getActiveDisplayAspect()
    {
        return g_activeDisplayAspect.load(std::memory_order_acquire);
    }

    void pollOnRenderThread()
    {
        if (!IsWindowReady())
            return;

        const bool focused = IsWindowFocused();
        const Vector2 pos = GetMousePosition();
        const Vector2 delta = GetMouseDelta();
        const float wheel = GetMouseWheelMove();
        const bool leftDown = IsMouseButtonDown(MOUSE_BUTTON_LEFT);
        const bool rightDown = IsMouseButtonDown(MOUSE_BUTTON_RIGHT);
        const bool middleDown = IsMouseButtonDown(MOUSE_BUTTON_MIDDLE);
        const bool leftPressed = IsMouseButtonPressed(MOUSE_BUTTON_LEFT);
        const bool rightPressed = IsMouseButtonPressed(MOUSE_BUTTON_RIGHT);

        // Apply cursor mode transitions strictly on RenderThread.
        const CursorMode targetMode = focused
                                          ? static_cast<CursorMode>(g_desiredCursorMode.load(std::memory_order_acquire))
                                          : CursorMode::Normal;
        if (targetMode != g_appliedCursorMode)
        {
            if (g_appliedCursorMode == CursorMode::Locked && targetMode != CursorMode::Locked)
            {
                EnableCursor();
            }
            if (targetMode == CursorMode::Normal)
            {
                ShowCursor();
            }
            else if (targetMode == CursorMode::Hidden)
            {
                HideCursor();
            }
            else if (targetMode == CursorMode::Locked)
            {
                DisableCursor();
                g_discardDeltaFrames = 1;
            }
            g_appliedCursorMode = targetMode;
        }

        std::lock_guard<std::mutex> lock(g_mutex);

        float dstX = g_vpDstX;
        float dstY = g_vpDstY;
        float dstW = g_vpDstW;
        float dstH = g_vpDstH;
        float dispW = g_vpDispW;
        float dispH = g_vpDispH;
        float mappedX = pos.x;
        float mappedY = pos.y;
        if (!g_hasViewport)
        {
            dstX = 0.0f;
            dstY = 0.0f;
            dstW = static_cast<float>(std::max(1, GetScreenWidth()));
            dstH = static_cast<float>(std::max(1, GetScreenHeight()));
            dispW = 512.0f;
            dispH = 512.0f;
        }
        else if (g_vpPresentW > 1.0f && g_vpPresentH > 1.0f)
        {
            const float logicalW = (g_hostLogicalW > 1.0f)
                                       ? g_hostLogicalW
                                       : static_cast<float>(std::max(1, GetScreenWidth()));
            const float logicalH = (g_hostLogicalH > 1.0f)
                                       ? g_hostLogicalH
                                       : static_cast<float>(std::max(1, GetScreenHeight()));
            mappedX = pos.x * (g_vpPresentW / logicalW);
            mappedY = pos.y * (g_vpPresentH / logicalH);
        }

        const float normX = (mappedX - dstX) / dstW;
        const float normY = (mappedY - dstY) / dstH;
        const bool inside = (normX >= 0.0f && normX <= 1.0f && normY >= 0.0f && normY <= 1.0f);

        g_snapshot.windowX = pos.x;
        g_snapshot.windowY = pos.y;
        g_snapshot.normX = normX;
        g_snapshot.normY = normY;
        g_snapshot.gsX = normX * dispW;
        g_snapshot.gsY = normY * dispH;
        g_snapshot.insideViewport = inside;
        g_snapshot.windowFocused = focused;
        g_snapshot.leftDown = focused && leftDown;
        g_snapshot.rightDown = focused && rightDown;
        g_snapshot.middleDown = focused && middleDown;

        if (focused)
        {
            if (g_discardDeltaFrames > 0)
            {
                --g_discardDeltaFrames;
            }
            else
            {
                g_accumDx += delta.x;
                g_accumDy += delta.y;
            }
            g_accumWheel += wheel;
            if (leftPressed)
                g_leftClicked = true;
            if (rightPressed)
                g_rightClicked = true;
            if (!g_hasPrevPos)
            {
                g_hasPrevPos = true;
                g_prevWindowX = pos.x;
                g_prevWindowY = pos.y;
            }
            else if (std::fabs(pos.x - g_prevWindowX) > 0.5f || std::fabs(pos.y - g_prevWindowY) > 0.5f)
            {
                g_mouseMoved = true;
                g_prevWindowX = pos.x;
                g_prevWindowY = pos.y;
            }
        }
        else
        {
            g_leftClicked = false;
            g_rightClicked = false;
            g_mouseMoved = false;
            g_accumDx = 0.0f;
            g_accumDy = 0.0f;
            g_accumWheel = 0.0f;
        }
    }

    HostMouseSnapshot readSnapshot()
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        return g_snapshot;
    }

    void consumeMouseDelta(float &outDx, float &outDy)
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        outDx = g_accumDx;
        outDy = g_accumDy;
        g_accumDx = 0.0f;
        g_accumDy = 0.0f;
    }

    float consumeWheelDelta()
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        const float w = g_accumWheel;
        g_accumWheel = 0.0f;
        return w;
    }

    void consumeClickEdges(bool &outLeftClicked, bool &outRightClicked)
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        outLeftClicked = g_leftClicked;
        outRightClicked = g_rightClicked;
        g_leftClicked = false;
        g_rightClicked = false;
    }

    bool consumeMouseMoved()
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        const bool m = g_mouseMoved;
        g_mouseMoved = false;
        return m;
    }

    void setDesiredCursorMode(CursorMode mode)
    {
        g_desiredCursorMode.store(static_cast<uint8_t>(mode), std::memory_order_release);
    }

    void setMenuActive(bool active)
    {
        if (active)
        {
            g_lastMenuActiveMs.store(steadyNowMs(), std::memory_order_relaxed);
        }
        else
        {
            g_lastMenuActiveMs.store(0, std::memory_order_relaxed);
            g_startScreenActive.store(false, std::memory_order_relaxed);
            g_pauseMenuActive.store(false, std::memory_order_relaxed);
        }
    }

    bool isMenuActive()
    {
        const int64_t lastMs = g_lastMenuActiveMs.load(std::memory_order_relaxed);
        if (lastMs <= 0)
            return false;
        return (steadyNowMs() - lastMs) <= 120;
    }

    void setStartScreenActive(bool active)
    {
        g_startScreenActive.store(active, std::memory_order_relaxed);
    }

    bool isStartScreenActive()
    {
        return isMenuActive() && g_startScreenActive.load(std::memory_order_relaxed);
    }

    void setPauseMenuActive(bool active)
    {
        g_pauseMenuActive.store(active, std::memory_order_relaxed);
    }

    bool isPauseMenuActive()
    {
        return isMenuActive() && g_pauseMenuActive.load(std::memory_order_relaxed);
    }

    void injectMenuPadPulse(uint16_t padMask, int durationMs)
    {
        if (padMask == 0u || durationMs <= 0)
            return;
        const int64_t expiry = steadyNowMs() + static_cast<int64_t>(durationMs);
        std::lock_guard<std::mutex> lock(g_mutex);
        for (int i = 0; i < kMaxPulseEntries; ++i)
        {
            if (g_pulses[i].mask == padMask && g_pulses[i].expiryMs > 0)
            {
                g_pulses[i].expiryMs = std::max(g_pulses[i].expiryMs, expiry);
                return;
            }
        }
        for (int i = 0; i < kMaxPulseEntries; ++i)
        {
            if (g_pulses[i].expiryMs <= 0)
            {
                g_pulses[i].mask = padMask;
                g_pulses[i].expiryMs = expiry;
                return;
            }
        }
        g_pulses[0].mask = padMask;
        g_pulses[0].expiryMs = expiry;
    }

    uint16_t consumeInjectedPadMask()
    {
        const int64_t now = steadyNowMs();
        std::lock_guard<std::mutex> lock(g_mutex);
        uint16_t combined = 0u;
        for (int i = 0; i < kMaxPulseEntries; ++i)
        {
            if (g_pulses[i].expiryMs > now)
            {
                combined = static_cast<uint16_t>(combined | g_pulses[i].mask);
            }
            else if (g_pulses[i].expiryMs > 0)
            {
                g_pulses[i].mask = 0u;
                g_pulses[i].expiryMs = 0;
            }
        }
        return combined;
    }

    void setLastPadButtons(uint16_t activeHighMask)
    {
        g_lastPadButtons.store(activeHighMask, std::memory_order_release);
    }

    uint16_t getLastPadButtons()
    {
        return g_lastPadButtons.load(std::memory_order_acquire);
    }

    void reset()
    {
        if (IsWindowReady())
        {
            if (g_appliedCursorMode == CursorMode::Locked)
                EnableCursor();
            ShowCursor();
        }
        g_appliedCursorMode = CursorMode::Normal;
        g_desiredCursorMode.store(static_cast<uint8_t>(CursorMode::Normal), std::memory_order_release);
        g_lastMenuActiveMs.store(0, std::memory_order_relaxed);
        g_startScreenActive.store(false, std::memory_order_relaxed);
        g_pauseMenuActive.store(false, std::memory_order_relaxed);
        g_lastPadButtons.store(0u, std::memory_order_relaxed);

        std::lock_guard<std::mutex> lock(g_mutex);
        g_snapshot = HostMouseSnapshot{};
        g_accumDx = 0.0f;
        g_accumDy = 0.0f;
        g_accumWheel = 0.0f;
        g_leftClicked = false;
        g_rightClicked = false;
        g_mouseMoved = false;
        g_hasPrevPos = false;
        for (int i = 0; i < kMaxPulseEntries; ++i)
        {
            g_pulses[i] = PadPulseEntry{};
        }
    }
} // namespace ps2_mouse_host
