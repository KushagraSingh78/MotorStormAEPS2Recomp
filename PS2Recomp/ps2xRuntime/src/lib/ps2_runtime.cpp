#include "ps2_runtime.h"
#include "ps2_log.h"
#include "ps2_stubs.h"
#include "ps2_syscalls.h"
#include "game_overrides.h"
#include "ps2_runtime_macros.h"
#include "runtime/gs/gs_frontend.h"
#include "runtime/ee_scheduler.h"
#include "runtime/ps2_frame_pacing.h"
#include "runtime/ps2_vu1_hle.h"
#include <map>
#include <utility>
#include "ThreadNaming.h"
#include "Kernel/Stubs/Audio.h"
#include "Kernel/Stubs/GS.h"
#include "Kernel/Stubs/MPEG.h"
#include "ps2_host_backend.h"
#include "rlgl.h"
#include "ps2_iop_host.h"
#include "ps2_pad_host.h"
#include "runtime/ps2_mouse_host.h"
#include "ps2_tracy.h"
#ifdef _WIN32
extern "C" __declspec(dllimport) unsigned long __stdcall GetCurrentThreadId(void);
// Declared here rather than by including <windows.h>: raylib declares CloseWindow,
// ShowCursor and GetProcAddress itself with different signatures, so the real
// header cannot be pulled into this translation unit. These are the four kernel32
// entry points the frame pacer needs for a high-resolution wait.
extern "C" __declspec(dllimport) void *__stdcall CreateWaitableTimerExW(
    void *attributes, const wchar_t *name, unsigned long flags, unsigned long access);
extern "C" __declspec(dllimport) void *__stdcall CreateWaitableTimerW(
    void *attributes, int manualReset, const wchar_t *name);
extern "C" __declspec(dllimport) int __stdcall SetWaitableTimer(
    void *timer, const long long *dueTime, long period, void *completion, void *argument, int resume);
extern "C" __declspec(dllimport) unsigned long __stdcall WaitForSingleObject(void *handle, unsigned long milliseconds);
namespace
{
    constexpr unsigned long kTimerAllAccess = 0x1F0003u;
    constexpr unsigned long kHighResolutionTimer = 0x00000002u;
    constexpr unsigned long kInfiniteWait = 0xFFFFFFFFu;
}
#endif
#if defined(_WIN32) && __has_include("C:/Program Files/RenderDoc/renderdoc_app.h")
#define MSAE_HAS_RENDERDOC 1
#include "C:/Program Files/RenderDoc/renderdoc_app.h"
extern "C"
{
    __declspec(dllimport) void *__stdcall GetModuleHandleA(const char *lpModuleName);
    __declspec(dllimport) void *__stdcall GetProcAddress(void *hModule, const char *lpProcName);
}
#endif

namespace
{
    std::atomic<uint32_t> g_gameThreadWin32Id{0u};
}

void ps2SetGameThreadWin32Id(uint32_t tid) noexcept
{
    g_gameThreadWin32Id.store(tid, std::memory_order_release);
}

uint32_t ps2GetGameThreadWin32Id() noexcept
{
    return g_gameThreadWin32Id.load(std::memory_order_acquire);
}

namespace ps2x::iop
{
    void mixActiveSpu2Audio(int16_t *stereoFrames, uint32_t frameCount);
    void getActiveSpu2Stats(uint64_t &dmaBytes, uint64_t &keyOnCount, uint64_t &nonZeroSamples);
}

namespace msae_clock
{
    uint32_t cop0Count() noexcept;
}

namespace msae_gs
{
    void glSetHostBottomOverscan(int extraPx);
}

namespace
{
#if !defined(PS2X_RUNTIME_HEADLESS) && !defined(PLATFORM_VITA)
    enum class HostWindowMode : uint8_t
    {
        Windowed = 0,
        BorderlessFullscreen = 1,
        Fullscreen = 2
    };

    struct HostDisplayState
    {
        HostWindowMode currentMode = HostWindowMode::Windowed;
        int savedWindowedW = 1280;
        int savedWindowedH = 720;
        int savedWindowedX = 0;
        int savedWindowedY = 0;
        bool hasSavedWindowedPos = false;
        int borderlessExtraH = 0;
    };

    HostDisplayState g_hostDisplay{};

    const char *hostWindowModeName(HostWindowMode mode)
    {
        switch (mode)
        {
        case HostWindowMode::Windowed:
            return "windowed";
        case HostWindowMode::BorderlessFullscreen:
            return "borderless";
        case HostWindowMode::Fullscreen:
            return "fullscreen";
        }
        return "borderless";
    }

    bool parseBoolEnvFlag(const char *name, bool defaultVal)
    {
        const char *raw = std::getenv(name);
        if (!raw || raw[0] == '\0')
            return defaultVal;
        if (std::strcmp(raw, "1") == 0 || std::strcmp(raw, "true") == 0 ||
            std::strcmp(raw, "TRUE") == 0 || std::strcmp(raw, "on") == 0 ||
            std::strcmp(raw, "ON") == 0 || std::strcmp(raw, "yes") == 0 ||
            std::strcmp(raw, "YES") == 0)
            return true;
        if (std::strcmp(raw, "0") == 0 || std::strcmp(raw, "false") == 0 ||
            std::strcmp(raw, "FALSE") == 0 || std::strcmp(raw, "off") == 0 ||
            std::strcmp(raw, "OFF") == 0 || std::strcmp(raw, "no") == 0 ||
            std::strcmp(raw, "NO") == 0)
            return false;
        return defaultVal;
    }

    bool isVsyncEnabled()
    {
        static const bool s_vsync = parseBoolEnvFlag("MSAE_VSYNC", false);
        return s_vsync;
    }

    bool isShowFpsMeterEnabled()
    {
        static const bool s_showFps = parseBoolEnvFlag("MSAE_SHOW_FPS", false);
        return s_showFps;
    }

    HostWindowMode parseHostWindowMode(const char *raw)
    {
        if (!raw || raw[0] == '\0')
            return HostWindowMode::BorderlessFullscreen;

        std::string lower;
        lower.reserve(std::strlen(raw));
        for (const unsigned char *p = reinterpret_cast<const unsigned char *>(raw); *p != '\0'; ++p)
        {
            unsigned char ch = *p;
            if (ch >= 'A' && ch <= 'Z')
                ch = static_cast<unsigned char>(ch - 'A' + 'a');
            lower.push_back(static_cast<char>(ch));
        }

        if (lower == "windowed" || lower == "window" || lower == "win" || lower == "0")
            return HostWindowMode::Windowed;
        if (lower == "fullscreen" || lower == "exclusive" || lower == "exclusive_fullscreen" ||
            lower == "fs" || lower == "1")
            return HostWindowMode::Fullscreen;
        if (lower == "borderless" || lower == "borderless_fullscreen" ||
            lower == "borderless-fullscreen" || lower == "borderless_windowed" || lower == "2")
            return HostWindowMode::BorderlessFullscreen;

        return HostWindowMode::BorderlessFullscreen;
    }

    void applyHostWindowMode(HostWindowMode target, bool forceLog = false)
    {
        if (!forceLog && g_hostDisplay.currentMode == target)
            return;

        if (g_hostDisplay.currentMode == HostWindowMode::Windowed && target != HostWindowMode::Windowed)
        {
            const int curW = GetScreenWidth();
            const int curH = GetScreenHeight();
            if (curW >= 320 && curH >= 240)
            {
                g_hostDisplay.savedWindowedW = curW;
                g_hostDisplay.savedWindowedH = curH;
            }
            const Vector2 curPos = GetWindowPosition();
            g_hostDisplay.savedWindowedX = static_cast<int>(curPos.x);
            g_hostDisplay.savedWindowedY = static_cast<int>(curPos.y);
            g_hostDisplay.hasSavedWindowedPos = true;
        }

        if (g_hostDisplay.currentMode == HostWindowMode::Fullscreen && IsWindowFullscreen())
        {
            ToggleFullscreen();
            PollInputEvents();
        }

        const int mon = GetCurrentMonitor();
        const int monW = std::max(640, GetMonitorWidth(mon));
        const int monH = std::max(480, GetMonitorHeight(mon));
        const Vector2 monPos = GetMonitorPosition(mon);
        const int monX = static_cast<int>(monPos.x);
        const int monY = static_cast<int>(monPos.y);

        int appliedW = g_hostDisplay.savedWindowedW;
        int appliedH = g_hostDisplay.savedWindowedH;
        int borderlessExtraH = 0;

        switch (target)
        {
        case HostWindowMode::Windowed:
        {
            ClearWindowState(FLAG_WINDOW_TOPMOST | FLAG_WINDOW_UNDECORATED);
            SetWindowState(FLAG_WINDOW_RESIZABLE);
            appliedW = std::max(320, g_hostDisplay.savedWindowedW);
            appliedH = std::max(240, g_hostDisplay.savedWindowedH);
            SetWindowSize(appliedW, appliedH);
            if (g_hostDisplay.hasSavedWindowedPos)
            {
                SetWindowPosition(g_hostDisplay.savedWindowedX, g_hostDisplay.savedWindowedY);
            }
            else
            {
                SetWindowPosition(monX + std::max(0, (monW - appliedW) / 2),
                                  monY + std::max(0, (monH - appliedH) / 2));
            }
            break;
        }
        case HostWindowMode::BorderlessFullscreen:
        {
            ClearWindowState(FLAG_WINDOW_TOPMOST);
            SetWindowState(FLAG_WINDOW_UNDECORATED);
#if defined(_WIN32)
            // On Windows + NVIDIA OpenGL drivers (nvoglv64), an undecorated WS_POPUP
            // window matching the exact monitor rect (monW x monH) is promoted into
            // exclusive fullscreen / DirectFlip bypass, causing solid-black frame
            // flashes with VSync enabled when DWM/overlays/cursors interact with scanout.
            // Extending height by 1 px off-screen keeps borderless in stable DWM
            // composition while RenderPresent / DrawTexturePro target the visible monW x monH.
            const bool exactBorderless = parseBoolEnvFlag("MSAE_BORDERLESS_EXACT", false);
            borderlessExtraH = exactBorderless ? 0 : 1;
#endif
            appliedW = monW;
            appliedH = monH + borderlessExtraH;
            SetWindowPosition(monX, monY);
            SetWindowSize(appliedW, appliedH);
            break;
        }
        case HostWindowMode::Fullscreen:
        {
            ClearWindowState(FLAG_WINDOW_TOPMOST | FLAG_WINDOW_UNDECORATED);
            appliedW = monW;
            appliedH = monH;
            SetWindowSize(monW, monH);
            PollInputEvents();
            if (!IsWindowFullscreen())
            {
                ToggleFullscreen();
                PollInputEvents();
            }
            break;
        }
        }

        if (isVsyncEnabled())
            SetWindowState(FLAG_VSYNC_HINT);
        else
            ClearWindowState(FLAG_VSYNC_HINT);

        const int logicalScreenH = std::max(1, GetScreenHeight());
        const int renderH = std::max(1, GetRenderHeight());
        const int physBorderlessExtraH =
            (borderlessExtraH > 0)
                ? std::max(1, (borderlessExtraH * renderH + logicalScreenH / 2) / logicalScreenH)
                : 0;
        g_hostDisplay.borderlessExtraH = borderlessExtraH;
        msae_gs::glSetHostBottomOverscan(physBorderlessExtraH);
        g_hostDisplay.currentMode = target;
        std::fprintf(stderr, "[msae][display] mode=%s (%dx%d monitor=%d %dx%d vsync=%d)\n",
                     hostWindowModeName(target), appliedW, appliedH, mon, monW, monH,
                     isVsyncEnabled() ? 1 : 0);
        std::fflush(stderr);
    }

    void handleHostDisplayModeHotkeys()
    {
        if ((IsKeyDown(KEY_LEFT_ALT) || IsKeyDown(KEY_RIGHT_ALT)) && IsKeyPressed(KEY_ENTER))
        {
            const HostWindowMode next = (g_hostDisplay.currentMode == HostWindowMode::Windowed)
                                            ? HostWindowMode::BorderlessFullscreen
                                            : HostWindowMode::Windowed;
            applyHostWindowMode(next);
        }
        else if (IsKeyPressed(KEY_F11))
        {
            HostWindowMode next = HostWindowMode::BorderlessFullscreen;
            if (g_hostDisplay.currentMode == HostWindowMode::BorderlessFullscreen)
                next = HostWindowMode::Fullscreen;
            else if (g_hostDisplay.currentMode == HostWindowMode::Fullscreen)
                next = HostWindowMode::Windowed;
            applyHostWindowMode(next);
        }
    }
#endif

#ifndef PS2X_RUNTIME_HEADLESS
    AudioStream g_spu2AudioStream{};
    bool g_spu2AudioStreamActive = false;

    void spu2RaylibAudioCallback(void *bufferData, unsigned int frames)
    {
        ps2x::iop::mixActiveSpu2Audio(static_cast<int16_t *>(bufferData), static_cast<uint32_t>(frames));
        static const bool audioLog = (std::getenv("MSAE_AUDIO_LOG") != nullptr);
        if (audioLog)
        {
            static uint32_t cbCount = 0;
            if ((++cbCount % 96u) == 1u)
            {
                uint64_t dmaBytes = 0, keyOn = 0, nonZero = 0;
                ps2x::iop::getActiveSpu2Stats(dmaBytes, keyOn, nonZero);
                std::fprintf(stderr, "[spu2:audio] cb=%u dmaBytes=%llu keyOn=%llu nonZeroSamples=%llu\n",
                             cbCount,
                             static_cast<unsigned long long>(dmaBytes),
                             static_cast<unsigned long long>(keyOn),
                             static_cast<unsigned long long>(nonZero));
                std::fflush(stderr);
            }
        }
    }
#endif
}
#include "ps2x/iop/iop_subsystem.h"

#include <iostream>
#include <stdexcept>
#include <fstream>
#include <algorithm>
#include <array>
#include <cstring>
#include <limits>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <thread>

namespace msae_gs
{
    bool glDrainActiveOnRenderThread();
    void glResetStateForHostOnRenderThread();
}
#include <atomic>
#include <mutex>
#include <thread>
#include <unordered_map>
#include <sstream>

namespace msae_perf
{
    bool enabled()
    {
        static const bool s_detailEnabled = (std::getenv("MSAE_PERF_DETAIL") != nullptr);
        return s_detailEnabled;
    }

    static bool fpsLogEnabled()
    {
        static const bool s_fpsEnabled = (std::getenv("MSAE_FPS_LOG") != nullptr) || enabled();
        return s_fpsEnabled;
    }

    namespace
    {
        struct PerfWindow
        {
            std::mutex swapMutex;
            bool initialized = false;
            std::chrono::steady_clock::time_point windowStart{};
            std::chrono::steady_clock::time_point lastSwap{};
            uint32_t swaps = 0;
            double frameMsSum = 0.0;
            double frameMsMin = 1e9;
            double frameMsMax = 0.0;

            std::atomic<uint64_t> vu1Ns{0};
            std::atomic<uint64_t> vu1Cycles{0};
            std::atomic<uint64_t> vu1Calls{0};
            std::atomic<uint64_t> vu1Overflows{0};
            std::atomic<uint64_t> gsDrawNs{0};
            std::atomic<uint64_t> gsPrims{0};
            std::atomic<uint64_t> gsTris{0};
            std::atomic<uint64_t> gsSprites{0};
            std::atomic<uint64_t> gsPixels{0};
            std::atomic<uint64_t> gsUploadNs{0};
            std::atomic<uint64_t> gsUploads{0};
            std::atomic<uint64_t> gsPresentNs{0};
            std::atomic<uint64_t> gsPresents{0};
            std::atomic<uint64_t> gsGifNs{0};
            std::atomic<uint64_t> gsGifs{0};
            std::atomic<uint64_t> dmaNs{0};
            std::atomic<uint64_t> vif1Ns{0};
            // VU1 execution is invoked from inside processVIF1Data, so vif1Ns would
            // otherwise double-count it. Tracked separately and subtracted below.
            std::atomic<uint64_t> vu1NestedNs{0};
            std::atomic<uint64_t> iopNs{0};
            std::atomic<uint64_t> waitNs{0};
            std::atomic<uint64_t> path3Ns{0};
            std::atomic<uint64_t> vu0Ns{0};
            std::atomic<uint64_t> gsFlushes{0};
            std::atomic<uint64_t> gsParFlushes{0};
            std::array<std::atomic<uint64_t>, 6> gsFlReason{};
        };

        inline uint64_t msToNs(double ms)
        {
            return (ms > 0.0) ? static_cast<uint64_t>(ms * 1.0e6) : 0ull;
        }

        PerfWindow &perfWindow()
        {
            static PerfWindow w;
            return w;
        }

        // Host present bookkeeping for auto-frameskip, drained by the [fps] line.
        std::atomic<uint64_t> g_frameskipCount{0};
        std::atomic<uint64_t> g_renderedFrameCount{0};

        // Guest frame tick. Unlike the perf window these are always live: the
        // render thread waits on the tick to present in step with the guest, so it
        // must not depend on [fps] logging being enabled.
        std::atomic<uint64_t> g_guestFrameTick{0};
        std::atomic<int64_t> g_lastFlipNs{0};
        std::atomic<uint64_t> g_hostPresentedTick{0};
        std::atomic<bool> g_hostSyncActive{false};
        std::mutex g_frameSyncMutex;
        std::condition_variable g_guestFrameCv;
        std::condition_variable g_hostPresentCv;

        bool frameBackpressureEnabled()
        {
            static const bool s_enabled = []()
            {
                const char *v = std::getenv("MSAE_FRAME_BACKPRESSURE");
                return !(v != nullptr && v[0] == '0' && v[1] == '\0');
            }();
            return s_enabled;
        }

        // Present/guest alignment, drained by the [fps] line. dup counts presents
        // that showed a guest frame already on screen, drop counts guest frames the
        // host cap could not show, to counts guest-sync waits that gave up.
        std::atomic<uint64_t> g_dupPresentCount{0};
        std::atomic<uint64_t> g_droppedGuestFrameCount{0};
        std::atomic<uint64_t> g_guestSyncTimeoutCount{0};

        // Host present cost, split so a slow present can be attributed instead of
        // guessed at: upload is the framebuffer copy, direct the GS raster pass,
        // swap the EndDrawing flip, total the whole block.
        std::atomic<uint64_t> g_presentUploadNs{0};
        std::atomic<uint64_t> g_presentDirectNs{0};
        std::atomic<uint64_t> g_presentSwapNs{0};
        std::atomic<uint64_t> g_presentTotalNs{0};

        // Render-loop iteration accounting, so a loop that runs at half the rate
        // it should can be told apart from a present that costs too much.
        std::atomic<uint64_t> g_iterBusyNs{0};
        std::atomic<uint64_t> g_iterTotalNs{0};
        std::atomic<uint64_t> g_iterCount{0};

        inline uint64_t nsSince(std::chrono::steady_clock::time_point t0)
        {
            return static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(
                                             std::chrono::steady_clock::now() - t0)
                                             .count());
        }

        int64_t steadyNowNs()
        {
            return std::chrono::duration_cast<std::chrono::nanoseconds>(
                       std::chrono::steady_clock::now().time_since_epoch())
                .count();
        }
        void recordFpsLogSample()
        {
            const auto now = std::chrono::steady_clock::now();
            PerfWindow &w = perfWindow();
            std::lock_guard<std::mutex> lock(w.swapMutex);
            if (!w.initialized)
            {
                w.initialized = true;
                w.windowStart = now;
                w.lastSwap = now;
                return;
            }
            const double dtMs = std::chrono::duration<double, std::milli>(now - w.lastSwap).count();
            if (dtMs < 1.0)
                return;
            w.lastSwap = now;
            ++w.swaps;
            w.frameMsSum += dtMs;
            w.frameMsMin = std::min(w.frameMsMin, dtMs);
            w.frameMsMax = std::max(w.frameMsMax, dtMs);

            const double winSec = std::chrono::duration<double>(now - w.windowStart).count();
            if (winSec >= 2.0)
            {
                const double fps = static_cast<double>(w.swaps) / winSec;
                const uint64_t skipCount = g_frameskipCount.exchange(0u, std::memory_order_relaxed);
                const uint64_t drawnCount = g_renderedFrameCount.exchange(0u, std::memory_order_relaxed);
                const uint64_t dupPresents = g_dupPresentCount.exchange(0u, std::memory_order_relaxed);
                const uint64_t droppedFrames = g_droppedGuestFrameCount.exchange(0u, std::memory_order_relaxed);
                const uint64_t syncTimeouts = g_guestSyncTimeoutCount.exchange(0u, std::memory_order_relaxed);
                // Per-present cost of the host path; drawnCount is the number of
                // presents in this window, so divide to get milliseconds each.
                const uint64_t uploadNs = g_presentUploadNs.exchange(0u, std::memory_order_relaxed);
                const uint64_t directNs = g_presentDirectNs.exchange(0u, std::memory_order_relaxed);
                const uint64_t swapNs = g_presentSwapNs.exchange(0u, std::memory_order_relaxed);
                const uint64_t totalNs = g_presentTotalNs.exchange(0u, std::memory_order_relaxed);
                const double presentDiv = drawnCount ? (1.0e-6 / static_cast<double>(drawnCount)) : 0.0;
                const double uploadMs = static_cast<double>(uploadNs) * presentDiv;
                const double directMs = static_cast<double>(directNs) * presentDiv;
                const double swapMs = static_cast<double>(swapNs) * presentDiv;
                const double presentMs = static_cast<double>(totalNs) * presentDiv;
                const uint64_t iterBusyNs = g_iterBusyNs.exchange(0u, std::memory_order_relaxed);
                const uint64_t iterTotalNs = g_iterTotalNs.exchange(0u, std::memory_order_relaxed);
                const uint64_t iterCount = g_iterCount.exchange(0u, std::memory_order_relaxed);
                const double iterDiv = iterCount ? (1.0e-6 / static_cast<double>(iterCount)) : 0.0;
                const double iterBusyMs = static_cast<double>(iterBusyNs) * iterDiv;
                const double iterTotalMs = static_cast<double>(iterTotalNs) * iterDiv;
                const double skipPct = (skipCount + drawnCount) != 0u
                                           ? (100.0 * static_cast<double>(skipCount) /
                                              static_cast<double>(skipCount + drawnCount))
                                           : 0.0;
                const double avgMs = w.swaps ? (w.frameMsSum / w.swaps) : 0.0;
                if (enabled())
                {
                    const double vu1Ms = static_cast<double>(w.vu1Ns.exchange(0, std::memory_order_relaxed)) * 1.0e-6;
                    const uint64_t vu1Calls = w.vu1Calls.exchange(0, std::memory_order_relaxed);
                    const uint64_t vu1Cycles = w.vu1Cycles.exchange(0, std::memory_order_relaxed);
                    const uint64_t vu1Overflows = w.vu1Overflows.exchange(0, std::memory_order_relaxed);
                    const double gsDrawMs = static_cast<double>(w.gsDrawNs.exchange(0, std::memory_order_relaxed)) * 1.0e-6;
                    const uint64_t gsPrims = w.gsPrims.exchange(0, std::memory_order_relaxed);
                    const uint64_t gsTris = w.gsTris.exchange(0, std::memory_order_relaxed);
                    const uint64_t gsSprites = w.gsSprites.exchange(0, std::memory_order_relaxed);
                    const uint64_t gsPixels = w.gsPixels.exchange(0, std::memory_order_relaxed);
                    const uint64_t gsParFlushes = w.gsParFlushes.exchange(0, std::memory_order_relaxed);
                    const uint64_t gsFlushes = w.gsFlushes.exchange(0, std::memory_order_relaxed);
                    uint64_t flReason[6]{};
                    for (size_t i = 0; i < 6; ++i)
                        flReason[i] = w.gsFlReason[i].exchange(0, std::memory_order_relaxed);
                    const double gsUploadMs = static_cast<double>(w.gsUploadNs.exchange(0, std::memory_order_relaxed)) * 1.0e-6;
                    const uint64_t gsUploads = w.gsUploads.exchange(0, std::memory_order_relaxed);
                    const double gsGifMs = static_cast<double>(w.gsGifNs.exchange(0, std::memory_order_relaxed)) * 1.0e-6;
                    const uint64_t gsGifs = w.gsGifs.exchange(0, std::memory_order_relaxed);
                    const double gsPresentMs = static_cast<double>(w.gsPresentNs.exchange(0, std::memory_order_relaxed)) * 1.0e-6;
                    const uint64_t gsPresents = w.gsPresents.exchange(0, std::memory_order_relaxed);
                    const double dmaMs = static_cast<double>(w.dmaNs.exchange(0, std::memory_order_relaxed)) * 1.0e-6;
                    const double vu1NestedMs =
                        static_cast<double>(w.vu1NestedNs.exchange(0, std::memory_order_relaxed)) * 1.0e-6;
                    const double vif1Ms =
                        static_cast<double>(w.vif1Ns.exchange(0, std::memory_order_relaxed)) * 1.0e-6 - vu1NestedMs;
                    const double path3Ms = static_cast<double>(w.path3Ns.exchange(0, std::memory_order_relaxed)) * 1.0e-6;
                    const double vu0Ms = static_cast<double>(w.vu0Ns.exchange(0, std::memory_order_relaxed)) * 1.0e-6;
                    const double iopMs = static_cast<double>(w.iopNs.exchange(0, std::memory_order_relaxed)) * 1.0e-6;
                    const double waitMs = static_cast<double>(w.waitNs.exchange(0, std::memory_order_relaxed)) * 1.0e-6;

                    std::fprintf(stderr,
                                 "[fps] win=%.2fs frames=%u fps=%.2f frame_ms(avg=%.2f min=%.2f max=%.2f) | "
                                 "vu1=%.1fms(calls=%llu cyc=%llu ovf=%llu) | "
                                 "gs_draw=%.1fms(prim=%llu tri=%llu spr=%llu px=%llu fl=%llu/%llu(%llu,%llu,%llu,%llu,%llu,%llu)) | "
                                 "gs_up=%.1fms(%llu) | gif=%.1fms(%llu) | pres=%.1fms(%llu) | dma=%.1fms | vif1=%.1fms(own) | vu1nest=%.1fms | path3=%.1fms | vu0=%.1fms | iop=%.1fms | wait=%.1fms | sync(dup=%llu drop=%llu to=%llu) | skip=%llu/%llu(%.1f%%)\n",
                                 winSec, w.swaps, fps, avgMs, w.frameMsMin, w.frameMsMax,
                                 vu1Ms, static_cast<unsigned long long>(vu1Calls), static_cast<unsigned long long>(vu1Cycles), static_cast<unsigned long long>(vu1Overflows),
                                 gsDrawMs, static_cast<unsigned long long>(gsPrims), static_cast<unsigned long long>(gsTris), static_cast<unsigned long long>(gsSprites), static_cast<unsigned long long>(gsPixels),
                                 static_cast<unsigned long long>(gsParFlushes), static_cast<unsigned long long>(gsFlushes),
                                 static_cast<unsigned long long>(flReason[0]), static_cast<unsigned long long>(flReason[1]),
                                 static_cast<unsigned long long>(flReason[2]), static_cast<unsigned long long>(flReason[3]),
                                 static_cast<unsigned long long>(flReason[4]), static_cast<unsigned long long>(flReason[5]),
                                 gsUploadMs, static_cast<unsigned long long>(gsUploads),
                                 gsGifMs, static_cast<unsigned long long>(gsGifs),
                                 gsPresentMs, static_cast<unsigned long long>(gsPresents),
                                 dmaMs, vif1Ms, vu1NestedMs, path3Ms, vu0Ms, iopMs, waitMs,
                                 static_cast<unsigned long long>(dupPresents),
                                 static_cast<unsigned long long>(droppedFrames),
                                 static_cast<unsigned long long>(syncTimeouts),
                                 static_cast<unsigned long long>(skipCount),
                                 static_cast<unsigned long long>(skipCount + drawnCount),
                                 skipPct);
                }
                else
                {
                    std::fprintf(stderr,
                                 "[fps] win=%.2fs frames=%u fps=%.2f frame_ms(avg=%.2f min=%.2f max=%.2f) | "
                                 "sync(dup=%llu drop=%llu to=%llu) | skip=%llu/%llu(%.1f%%) | "
                                 "host(n=%llu up=%.2f direct=%.2f swap=%.2f tot=%.2f ms) | "
                                 "iter(n=%llu busy=%.2f tot=%.2f ms)\n",
                                 winSec, w.swaps, fps, avgMs, w.frameMsMin, w.frameMsMax,
                                 static_cast<unsigned long long>(dupPresents),
                                 static_cast<unsigned long long>(droppedFrames),
                                 static_cast<unsigned long long>(syncTimeouts),
                                 static_cast<unsigned long long>(skipCount),
                                 static_cast<unsigned long long>(skipCount + drawnCount),
                                 skipPct,
                                 static_cast<unsigned long long>(drawnCount),
                                 uploadMs, directMs, swapMs, presentMs,
                                 static_cast<unsigned long long>(iterCount),
                                 iterBusyMs, iterTotalMs);
                }
                std::fflush(stderr);
                w.windowStart = now;
                w.swaps = 0;
                w.frameMsSum = 0.0;
                w.frameMsMin = 1e9;
                w.frameMsMax = 0.0;
            }
        }
    }

    void setHostSyncActive(bool active)
    {
        {
            std::lock_guard<std::mutex> lk(g_frameSyncMutex);
            g_hostSyncActive.store(active, std::memory_order_release);
        }
        if (!active)
        {
            g_guestFrameCv.notify_all();
            g_hostPresentCv.notify_all();
        }
    }

    void noteHostPresentLatch(uint64_t tick)
    {
        {
            std::lock_guard<std::mutex> lk(g_frameSyncMutex);
            g_hostPresentedTick.store(tick, std::memory_order_release);
        }
        g_hostPresentCv.notify_all();
    }

    void waitForGuestFrameTick(uint64_t lastTick, std::chrono::microseconds maxWait)
    {
        std::unique_lock<std::mutex> lk(g_frameSyncMutex);
        g_guestFrameCv.wait_for(lk, maxWait, [&]()
        {
            return g_guestFrameTick.load(std::memory_order_acquire) != lastTick ||
                   !g_hostSyncActive.load(std::memory_order_acquire);
        });
    }

    void onFrameSwap()
    {
        PS2_TRACY_FRAME_MARK();
        // One tick per presented guest frame. The GS marks a flip from several
        // entry points (PutDispEnv, the DBuff swaps, SMODE2 writes) and more than
        // one of them can fire for the same frame, so anything closer than 2 ms is
        // the same flip -- the dedupe the [fps] window already applies.
        bool isNewFlip = false;
        uint64_t myTick = 0u;
        const int64_t flipNs = steadyNowNs();
        if (flipNs - g_lastFlipNs.load(std::memory_order_relaxed) >= 1000000)
        {
            g_lastFlipNs.store(flipNs, std::memory_order_relaxed);
            {
                std::lock_guard<std::mutex> lk(g_frameSyncMutex);
                myTick = g_guestFrameTick.fetch_add(1u, std::memory_order_release) + 1u;
            }
            g_guestFrameCv.notify_one();
            isNewFlip = true;
        }
        if (fpsLogEnabled())
        {
            recordFpsLogSample();
        }
        if (isNewFlip &&
            frameBackpressureEnabled() &&
            !ps2_frame_pacing::autoFrameskipEnabled() &&
            g_hostSyncActive.load(std::memory_order_acquire) &&
            g_hostPresentedTick.load(std::memory_order_acquire) > 0u)
        {
            std::unique_lock<std::mutex> lk(g_frameSyncMutex);
            g_hostPresentCv.wait_for(lk, std::chrono::milliseconds(50), [&]()
            {
                return g_hostPresentedTick.load(std::memory_order_acquire) >= myTick ||
                       !g_hostSyncActive.load(std::memory_order_acquire);
            });
        }
    }

    // Number of guest frames flipped since boot. The render thread presents once
    // per increment, so a new value means there is a frame that has not been shown.
    uint64_t guestFrameTick()
    {
        return g_guestFrameTick.load(std::memory_order_acquire);
    }

    void recordVu1(double ms, uint64_t cycles, bool overflow)
    {
        if (!enabled())
            return;
        PerfWindow &w = perfWindow();
        w.vu1Ns.fetch_add(msToNs(ms), std::memory_order_relaxed);
        w.vu1Cycles.fetch_add(cycles, std::memory_order_relaxed);
        w.vu1Calls.fetch_add(1, std::memory_order_relaxed);
        if (overflow)
            w.vu1Overflows.fetch_add(1, std::memory_order_relaxed);
    }

    void recordGsDraw(double ms, uint32_t primType, uint32_t pixels)
    {
        if (!enabled())
            return;
        PerfWindow &w = perfWindow();
        w.gsDrawNs.fetch_add(msToNs(ms), std::memory_order_relaxed);
        w.gsPrims.fetch_add(1, std::memory_order_relaxed);
        if (primType == 3u || primType == 4u || primType == 5u)
            w.gsTris.fetch_add(1, std::memory_order_relaxed);
        else if (primType == 6u)
            w.gsSprites.fetch_add(1, std::memory_order_relaxed);
        w.gsPixels.fetch_add(pixels, std::memory_order_relaxed);
    }

    void recordGsDrawBatch(double ms, uint32_t prims, uint32_t tris, uint32_t sprites, uint32_t pixels, bool parallel, uint8_t reason)
    {
        if (!enabled())
            return;
        PerfWindow &w = perfWindow();
        w.gsDrawNs.fetch_add(msToNs(ms), std::memory_order_relaxed);
        w.gsPrims.fetch_add(prims, std::memory_order_relaxed);
        w.gsTris.fetch_add(tris, std::memory_order_relaxed);
        w.gsSprites.fetch_add(sprites, std::memory_order_relaxed);
        w.gsPixels.fetch_add(pixels, std::memory_order_relaxed);
        w.gsFlushes.fetch_add(1, std::memory_order_relaxed);
        if (parallel)
            w.gsParFlushes.fetch_add(1, std::memory_order_relaxed);
        if (reason < 6u)
            w.gsFlReason[reason].fetch_add(1, std::memory_order_relaxed);
    }

    void recordPath3(double ms)
    {
        if (!enabled())
            return;
        perfWindow().path3Ns.fetch_add(msToNs(ms), std::memory_order_relaxed);
    }

    void recordVu0(double ms)
    {
        if (!enabled())
            return;
        perfWindow().vu0Ns.fetch_add(msToNs(ms), std::memory_order_relaxed);
    }

    void recordIop(double ms)
    {
        if (!enabled())
            return;
        perfWindow().iopNs.fetch_add(msToNs(ms), std::memory_order_relaxed);
    }

    void recordEeWait(double ms)
    {
        if (!enabled())
            return;
        perfWindow().waitNs.fetch_add(msToNs(ms), std::memory_order_relaxed);
    }

    void recordGsUpload(double ms)
    {
        if (!enabled())
            return;
        PerfWindow &w = perfWindow();
        w.gsUploadNs.fetch_add(msToNs(ms), std::memory_order_relaxed);
        w.gsUploads.fetch_add(1, std::memory_order_relaxed);
    }

    void recordGsPresent(double ms)
    {
        if (!enabled())
            return;
        PerfWindow &w = perfWindow();
        w.gsPresentNs.fetch_add(msToNs(ms), std::memory_order_relaxed);
        w.gsPresents.fetch_add(1, std::memory_order_relaxed);
    }

    void recordGsGif(double ms)
    {
        if (!enabled())
            return;
        PerfWindow &w = perfWindow();
        w.gsGifNs.fetch_add(msToNs(ms), std::memory_order_relaxed);
        w.gsGifs.fetch_add(1, std::memory_order_relaxed);
    }

    void recordDma(double ms)
    {
        if (!enabled())
            return;
        perfWindow().dmaNs.fetch_add(msToNs(ms), std::memory_order_relaxed);
    }

    void recordVu1Nested(double ms)
    {
        if (!fpsLogEnabled())
            return;
        perfWindow().vu1NestedNs.fetch_add(msToNs(ms), std::memory_order_relaxed);
    }

    void recordVif1(double ms)
    {
        if (!enabled())
            return;
        perfWindow().vif1Ns.fetch_add(msToNs(ms), std::memory_order_relaxed);
    }
}

namespace ps2_stubs
{
    void resetSifState();
}

// MSAE_ASYNC_VIF1 plumbing (see ps2_memory.cpp).
bool ps2Vif1OnWorker();
void ps2Vif1WorkerSync(uint32_t tag);
void ps2SetVif1AsyncHooks(bool (*irqFn)(PS2Memory &), void (*kickHook)(), void (*doneHook)());
void ps2SetVif1AsyncCanKickHook(bool (*canKickHook)());
namespace
{
    std::atomic<uint32_t> g_vif1AsyncFbrst{0u};
    std::atomic<bool> g_vif1AsyncIrqDeliverable{false};
    std::atomic<bool> g_vif1AsyncDmacPending{false};
    std::atomic<PS2Runtime *> g_vif1AsyncRuntime{nullptr};
    std::atomic<uint32_t> g_vif1AsyncHandlerPc{0u};
    std::atomic<bool (*)(PS2Memory &)> g_vif1AsyncGameIrqFn{nullptr};

    bool vif1AsyncIrqTrampoline(PS2Memory &mem)
    {
        bool (*fn)(PS2Memory &) = g_vif1AsyncGameIrqFn.load(std::memory_order_acquire);
        if (!g_vif1AsyncIrqDeliverable.load(std::memory_order_acquire) || !fn)
            return false;
        return fn(mem);
    }

    // Eligibility check BEFORE committing a VIF1 chain to the async worker:
    // if a guest handler PC was registered (handlerPc != 0), only offload when
    // that handler is the sole enabled INTC cause-5 handler on an active guest EE;
    // otherwise fall back to synchronous EE execution so non-native INTC-5 handlers
    // are never silently dropped during mode/load transitions.
    bool vif1AsyncCanKick()
    {
        const uint32_t handlerPc = g_vif1AsyncHandlerPc.load(std::memory_order_acquire);
        if (handlerPc == 0u)
            return true;
        PS2Runtime *rt = g_vif1AsyncRuntime.load(std::memory_order_acquire);
        if (!rt)
            return false;
        EeScheduler &ee = rt->eeScheduler();
        return ee.isExecutingGuest() && ee.irqDispatchesOnly(false, 5u, handlerPc);
    }

    void vif1AsyncKickHook()
    {
        const uint32_t handlerPc = g_vif1AsyncHandlerPc.load(std::memory_order_acquire);
        PS2Runtime *rt = g_vif1AsyncRuntime.load(std::memory_order_acquire);
        if (!rt)
        {
            g_vif1AsyncFbrst.store(0u, std::memory_order_release);
            g_vif1AsyncIrqDeliverable.store(handlerPc == 0u, std::memory_order_release);
            return;
        }
        EeScheduler &ee = rt->eeScheduler();
        R5900Context *ctx = ee.currentContext();
        g_vif1AsyncFbrst.store(ctx ? ctx->vu0_fbrst : 0u, std::memory_order_release);
        const bool deliverable = (handlerPc == 0u) ||
                                 (ee.isExecutingGuest() && ee.irqDispatchesOnly(false, 5u, handlerPc));
        g_vif1AsyncIrqDeliverable.store(deliverable, std::memory_order_release);
    }

    void vif1AsyncDoneHook()
    {
        g_vif1AsyncDmacPending.store(true, std::memory_order_release);
        if (PS2Runtime *rt = g_vif1AsyncRuntime.load(std::memory_order_acquire))
        {
            EeEvent ev{};
            ev.type = EeEventType::Dmac; // wakes the EE; processPendingEvents drains the DMAC causes
            rt->postEeEvent(ev);
        }
    }
}

// Called by the game layer: handlerPc is the INTC_VIF1 guest handler the native
// fn replaces on the async VIF1 worker. The worker only offloads when that
// handler is the sole enabled INTC cause-5 handler at kick time (or handlerPc == 0
// for direct unit tests).
void ps2InstallVif1AsyncIrqHandler(PS2Runtime *runtime, uint32_t handlerPc, bool (*fn)(PS2Memory &))
{
    ps2Vif1WorkerSync(0x10009000u);
    g_vif1AsyncRuntime.store(runtime, std::memory_order_release);
    g_vif1AsyncHandlerPc.store(handlerPc, std::memory_order_release);
    g_vif1AsyncGameIrqFn.store(fn, std::memory_order_release);
    if (!fn || !runtime)
    {
        g_vif1AsyncDmacPending.store(false, std::memory_order_release);
    }
    ps2SetVif1AsyncCanKickHook(fn ? vif1AsyncCanKick : nullptr);
    ps2SetVif1AsyncHooks(fn ? vif1AsyncIrqTrampoline : nullptr,
                         fn ? vif1AsyncKickHook : nullptr,
                         fn ? vif1AsyncDoneHook : nullptr);
}

bool ps2Vif1AsyncHasDmacPending()
{
    return g_vif1AsyncDmacPending.load(std::memory_order_acquire);
}

bool ps2Vif1AsyncConsumeDmacPending()
{
    return g_vif1AsyncDmacPending.load(std::memory_order_acquire) &&
           g_vif1AsyncDmacPending.exchange(false, std::memory_order_acq_rel);
}

#define ELF_MAGIC 0x464C457F // "\x7FELF" in little endian
#define ET_EXEC 2            // Executable file
#define EM_MIPS 8            // MIPS architecture
#define PT_LOAD 1            // Loadable segment

static constexpr int FB_WIDTH = 640;
static constexpr int FB_HEIGHT = 512;
static constexpr int DEFAULT_DISPLAY_HEIGHT = 448;
static constexpr uint32_t DEFAULT_FB_SIZE = FB_WIDTH * FB_HEIGHT * 4;
static constexpr uint32_t DEFAULT_FB_ADDR = (PS2_RAM_SIZE - DEFAULT_FB_SIZE - 0x10000u);
#if defined(PLATFORM_VITA)
static constexpr int HOST_WINDOW_WIDTH = 960;
static constexpr int HOST_WINDOW_HEIGHT = 544;
#else
static constexpr int HOST_WINDOW_WIDTH = FB_WIDTH;
static constexpr int HOST_WINDOW_HEIGHT = DEFAULT_DISPLAY_HEIGHT;
#endif
struct ElfHeader
{
    uint32_t magic;
    uint8_t elf_class;
    uint8_t endianness;
    uint8_t version;
    uint8_t os_abi;
    uint8_t abi_version;
    uint8_t padding[7];
    uint16_t type;
    uint16_t machine;
    uint32_t version2;
    uint32_t entry;
    uint32_t phoff;
    uint32_t shoff;
    uint32_t flags;
    uint16_t ehsize;
    uint16_t phentsize;
    uint16_t phnum;
    uint16_t shentsize;
    uint16_t shnum;
    uint16_t shstrndx;
};

struct ProgramHeader
{
    uint32_t type;
    uint32_t offset;
    uint32_t vaddr;
    uint32_t paddr;
    uint32_t filesz;
    uint32_t memsz;
    uint32_t flags;
    uint32_t align;
};

namespace
{
    constexpr uint32_t kGuestHeapDefaultBase = 0x00100000u;
    constexpr uint32_t kGuestHeapDefaultAlignment = 16u;
    constexpr uint32_t kGuestHeapSafetyPad = 0x1000u;
    // End of the guest heap reported by the EndOfHeap syscall (0x3E).
    // MotorStorm: Arctic Edge computes its heap as GetMemorySize() - 0x10000
    // and probes the whole range in 256 KiB blocks; returning 0x01F00000 here
    // makes the final probe fail and places the game's allocator control block
    // inside the region it then clears. 0x01FF0000 matches the game's own math
    // (and the kernel value used by PCSX2-class kernels).
    constexpr uint32_t kGuestHeapHardLimit = 0x01FF0000u;

    constexpr uint32_t COP0_CAUSE_EXCCODE_MASK = 0x0000007Cu;
    constexpr uint32_t COP0_CAUSE_BD = 0x80000000u;
    constexpr uint32_t COP0_STATUS_EXL = 0x00000002u;
    constexpr uint32_t COP0_STATUS_BEV = 0x00400000u;
    constexpr uint32_t EXCEPTION_VECTOR_GENERAL = 0x80000080u;
    constexpr uint32_t EXCEPTION_VECTOR_TLB_REFILL = 0x80000000u;
    constexpr uint32_t EXCEPTION_VECTOR_BOOT = 0xBFC00200u;

    struct DispatchHistory
    {
        std::array<uint32_t, 64> pcs{};
        uint32_t next = 0u;
        bool wrapped = false;
    };

    thread_local DispatchHistory g_dispatchHistory;

    bool computeFileCrc32(const std::string &path, uint32_t &crcOut)
    {
        std::ifstream file(path, std::ios::binary);
        if (!file.is_open())
        {
            return false;
        }

        static const std::array<uint32_t, 256> table = []
        {
            std::array<uint32_t, 256> values{};
            for (uint32_t i = 0; i < values.size(); ++i)
            {
                uint32_t value = i;
                for (uint32_t bit = 0; bit < 8; ++bit)
                {
                    value = (value & 1u) ? (0xEDB88320u ^ (value >> 1u)) : (value >> 1u);
                }
                values[i] = value;
            }
            return values;
        }();

        uint32_t crc = 0xFFFFFFFFu;
        std::array<uint8_t, 16 * 1024> buffer{};
        while (file.good())
        {
            file.read(reinterpret_cast<char *>(buffer.data()), static_cast<std::streamsize>(buffer.size()));
            const std::streamsize count = file.gcount();
            for (std::streamsize i = 0; i < count; ++i)
            {
                crc = table[(crc ^ buffer[static_cast<size_t>(i)]) & 0xFFu] ^ (crc >> 8u);
            }
        }
        if (file.bad())
        {
            return false;
        }
        crcOut = ~crc;
        return true;
    }

    void pushDispatchPc(uint32_t pc)
    {
        DispatchHistory &h = g_dispatchHistory;
        h.pcs[h.next] = pc;
        h.next = (h.next + 1u) % static_cast<uint32_t>(h.pcs.size());
        if (h.next == 0u)
        {
            h.wrapped = true;
        }
    }

    std::string formatDispatchHistory()
    {
        const DispatchHistory &h = g_dispatchHistory;
        const uint32_t count = h.wrapped ? static_cast<uint32_t>(h.pcs.size()) : h.next;
        if (count == 0u)
        {
            return "(empty)";
        }

        std::ostringstream oss;
        bool first = true;
        for (uint32_t i = 0u; i < count; ++i)
        {
            const uint32_t idx = (h.next + h.pcs.size() - count + i) % static_cast<uint32_t>(h.pcs.size());
            if (!first)
            {
                oss << " -> ";
            }
            first = false;
            oss << "0x" << std::hex << h.pcs[idx];
        }
        return oss.str();
    }

    uint32_t selectExceptionVector(const R5900Context *ctx, bool tlbRefill)
    {
        if (ctx->cop0_status & COP0_STATUS_BEV)
        {
            return EXCEPTION_VECTOR_BOOT;
        }
        return tlbRefill ? EXCEPTION_VECTOR_TLB_REFILL : EXCEPTION_VECTOR_GENERAL;
    }

    void seedVu0IdleSuccess(R5900Context *ctx)
    {
        if (!ctx)
        {
            return;
        }

        ctx->vu0_clip_flags = 0;
        ctx->vu0_clip_flags2 = 0;
        ctx->vu0_mac_flags = 0;
        ctx->vu0_status = 0;
        ctx->vu0_q = 1.0f;
        ctx->vu0_r = _mm_castsi128_ps(_mm_set1_epi32(0x3F800000));
        ctx->vu0_vpu_stat = 0;
        ctx->vu0_vpu_stat2 = 0;
    }

    void copyVu0ContextToState(const R5900Context *ctx, VU1State &state)
    {
        state.cycles = 0u;
        state.ebit = false;
        state.haltAfterDelaySlot = false;
        state.stoppedByD = false;
        state.stoppedByT = false;
        state.top = 0u;
        state.branchPending = false;
        state.branchTarget = 0u;
        state.branchDelay = 0u;

        std::memcpy(state.vf, ctx->vu0_vf, sizeof(state.vf));
        for (uint32_t i = 0; i < 16u; ++i)
        {
            state.vi[i] = static_cast<int16_t>(ctx->vi[i]);
        }

        _mm_storeu_ps(state.acc, ctx->vu0_acc);
        state.q = ctx->vu0_q;
        state.p = ctx->vu0_p;
        state.i = ctx->vu0_i;
        alignas(16) uint32_t rWords[4]{};
        _mm_storeu_si128(reinterpret_cast<__m128i *>(rWords), _mm_castps_si128(ctx->vu0_r));
        state.r = 0x3F800000u | (rWords[0] & 0x007FFFFFu);
        state.pc = ctx->vu0_pc;
        state.mac = ctx->vu0_mac_flags;
        state.clip = ctx->vu0_clip_flags;
        state.status = ctx->vu0_status;
        state.itop = ctx->vu0_itop;
        state.dBitEnabled = (ctx->vu0_fbrst & (1u << 2)) != 0u;
        state.tBitEnabled = (ctx->vu0_fbrst & (1u << 3)) != 0u;

        state.vf[0][0] = 0.0f;
        state.vf[0][1] = 0.0f;
        state.vf[0][2] = 0.0f;
        state.vf[0][3] = 1.0f;
        state.vi[0] = 0;
    }

    void copyVu0StateToContext(const VU1State &state, R5900Context *ctx)
    {
        std::memcpy(ctx->vu0_vf, state.vf, sizeof(state.vf));
        for (uint32_t i = 0; i < 16u; ++i)
        {
            ctx->vi[i] = static_cast<uint16_t>(state.vi[i]);
        }

        ctx->vu0_acc = _mm_loadu_ps(state.acc);
        ctx->vu0_q = state.q;
        ctx->vu0_p = state.p;
        ctx->vu0_i = state.i;
        ctx->vu0_r = _mm_castsi128_ps(_mm_set1_epi32(static_cast<int32_t>(state.r)));
        ctx->vu0_mac_flags = state.mac;
        ctx->vu0_clip_flags = state.clip;
        ctx->vu0_clip_flags2 = state.clip;
        ctx->vu0_status = static_cast<uint16_t>(state.status);
        ctx->vu0_itop = state.itop;
        ctx->vu0_pc = state.pc;
        ctx->vu0_tpc = state.pc;
        ctx->vu0_vpu_stat = (ctx->vu0_vpu_stat & 0xFF00u) | (state.stoppedByD ? (1u << 1) : 0u) | (state.stoppedByT ? (1u << 2) : 0u);
        ctx->vu0_vpu_stat2 = 0;

        ctx->vu0_vf[0] = _mm_set_ps(1.0f, 0.0f, 0.0f, 0.0f);
        ctx->vi[0] = 0;
    }

    void raiseCop0Exception(R5900Context *ctx, uint32_t exceptionCode, bool tlbRefill = false)
    {
        if (ctx->in_delay_slot)
        {
            ctx->cop0_epc = ctx->branch_pc;
            ctx->cop0_cause = (ctx->cop0_cause & ~COP0_CAUSE_EXCCODE_MASK) |
                              ((exceptionCode << 2) & COP0_CAUSE_EXCCODE_MASK) |
                              COP0_CAUSE_BD;
        }
        else
        {
            ctx->cop0_epc = ctx->pc;
            ctx->cop0_cause = (ctx->cop0_cause & ~(COP0_CAUSE_EXCCODE_MASK | COP0_CAUSE_BD)) |
                              ((exceptionCode << 2) & COP0_CAUSE_EXCCODE_MASK);
        }

        ctx->cop0_status |= COP0_STATUS_EXL;
        ctx->pc = selectExceptionVector(ctx, tlbRefill);
        ctx->in_delay_slot = false;
    }

    std::filesystem::path normalizeAbsolutePath(const std::filesystem::path &path)
    {
        if (path.empty())
        {
            return {};
        }

#if defined(PLATFORM_VITA)
        const std::string generic = path.generic_string();
        const std::size_t colon = generic.find(':');
        if (colon != std::string::npos && colon != 0u)
        {
            const std::size_t slash = generic.find_first_of("/\\");
            if (slash == std::string::npos || colon < slash)
            {
                return path.lexically_normal();
            }
        }
#endif

        std::error_code ec;
        const std::filesystem::path absolute = std::filesystem::absolute(path, ec);
        if (ec)
        {
            return path.lexically_normal();
        }
        return absolute.lexically_normal();
    }

    PS2Runtime::IoPaths &runtimeIoPaths()
    {
        static PS2Runtime::IoPaths paths = []()
        {
            PS2Runtime::IoPaths defaults;
            std::error_code ec;
            const std::filesystem::path cwd = std::filesystem::current_path(ec);
            defaults.elfDirectory = ec ? std::filesystem::path(".") : cwd.lexically_normal();
            defaults.hostRoot = defaults.elfDirectory;
            defaults.cdRoot = defaults.elfDirectory;
            defaults.mcRoot = defaults.elfDirectory / "mc0";
            return defaults;
        }();

        return paths;
    }

    std::string readGuestPrintableString(const uint8_t *rdram, uint32_t addr, size_t maxLen)
    {
        std::string out;
        if (!rdram || maxLen == 0)
        {
            return out;
        }

        out.reserve(std::min<size_t>(maxLen, 64));
        for (size_t i = 0; i < maxLen; ++i)
        {
            const char ch = static_cast<char>(rdram[(addr + static_cast<uint32_t>(i)) & PS2_RAM_MASK]);
            if (ch == '\0')
            {
                break;
            }
            if (ch >= 0x20 && ch < 0x7F)
            {
                out.push_back(ch);
            }
            else
            {
                out.push_back('.');
            }
        }
        return out;
    }
}

static void UploadFrame(Texture2D &tex, PS2Runtime *rt, uint32_t &outWidth, uint32_t &outHeight)
{
    static uint64_t s_lastPresentationTick = std::numeric_limits<uint64_t>::max();
    static bool s_hasLatchedInitialFrame = false;
    static uint32_t s_lastDisplayFbp = std::numeric_limits<uint32_t>::max();
    static uint32_t s_lastSourceFbp = std::numeric_limits<uint32_t>::max();
    static bool s_lastPreferred = false;
    static uint32_t s_lastWidth = 0u;
    static uint32_t s_lastHeight = 0u;
    static bool s_hasUploadedFrame = false;
    static std::vector<uint8_t> s_scratch;
    static std::vector<uint8_t> s_uploadBuffer(DEFAULT_FB_SIZE, 0u);

    const uint64_t currentTick = rt->eeScheduler().currentVSyncTick();
    const bool needsLatch = !s_hasLatchedInitialFrame || currentTick != s_lastPresentationTick;
    if (needsLatch)
    {
        rt->gs().latchHostPresentationFrame();
        s_lastPresentationTick = currentTick;
        s_hasLatchedInitialFrame = true;
    }
    else if (s_hasUploadedFrame)
    {
        outWidth = (s_lastWidth != 0u) ? s_lastWidth : FB_WIDTH;
        outHeight = (s_lastHeight != 0u) ? s_lastHeight : DEFAULT_DISPLAY_HEIGHT;
        return;
    }

    s_scratch.clear();
    uint32_t width = 0u;
    uint32_t height = 0u;
    uint32_t displayFbp = 0u;
    uint32_t sourceFbp = 0u;
    bool usedPreferredDisplaySource = false;
    if (!rt->gs().copyLatchedHostPresentationFrame(s_scratch,
                                                   width,
                                                   height,
                                                   &displayFbp,
                                                   &sourceFbp,
                                                   &usedPreferredDisplaySource))
    {
        Image blank = GenImageColor(FB_WIDTH, FB_HEIGHT, MAGENTA);
        UpdateTexture(tex, blank.data);
        UnloadImage(blank);
        outWidth = FB_WIDTH;
        outHeight = DEFAULT_DISPLAY_HEIGHT;
        s_lastWidth = outWidth;
        s_lastHeight = outHeight;
        s_hasUploadedFrame = true;
        return;
    }

    PS2_IF_AGRESSIVE_LOGS({
        static uint32_t s_uploadDebugCount = 0u;
        if (s_uploadDebugCount < 128u ||
            displayFbp != s_lastDisplayFbp ||
            sourceFbp != s_lastSourceFbp ||
            usedPreferredDisplaySource != s_lastPreferred ||
            width != s_lastWidth ||
            height != s_lastHeight)
        {
            std::cout << "[frame:upload] idx=" << s_uploadDebugCount
                      << " tick=" << currentTick
                      << " displayFbp=" << displayFbp
                      << " sourceFbp=" << sourceFbp
                      << " size=" << width << "x" << height
                      << " preferred=" << static_cast<uint32_t>(usedPreferredDisplaySource ? 1u : 0u)
                      << std::endl;
        }
        ++s_uploadDebugCount;
    });
    s_lastDisplayFbp = displayFbp;
    s_lastSourceFbp = sourceFbp;
    s_lastPreferred = usedPreferredDisplaySource;
    s_lastWidth = width;
    s_lastHeight = height;

    std::fill(s_uploadBuffer.begin(), s_uploadBuffer.end(), 0u);
    if (!s_scratch.empty() && width != 0u && height != 0u)
    {
        const uint32_t copyWidth = std::min<uint32_t>(width, FB_WIDTH);
        const uint32_t copyHeight = std::min<uint32_t>(height, FB_HEIGHT);
        const size_t srcRowBytes = static_cast<size_t>(width) * 4u;
        const size_t dstRowBytes = static_cast<size_t>(FB_WIDTH) * 4u;
        const size_t copyRowBytes = static_cast<size_t>(copyWidth) * 4u;
        for (uint32_t y = 0; y < copyHeight; ++y)
        {
            const size_t srcOffset = static_cast<size_t>(y) * srcRowBytes;
            const size_t dstOffset = static_cast<size_t>(y) * dstRowBytes;
            if (srcOffset + copyRowBytes > s_scratch.size() ||
                dstOffset + copyRowBytes > s_uploadBuffer.size())
            {
                break;
            }
            std::memcpy(s_uploadBuffer.data() + dstOffset, s_scratch.data() + srcOffset, copyRowBytes);
        }
    }

    UpdateTexture(tex, s_uploadBuffer.data());
    outWidth = width;
    outHeight = height;
    s_hasUploadedFrame = true;
}

PS2Runtime::PS2Runtime()
{
    m_iopHost = std::make_unique<PS2IopHostAdapter>(*this);
    m_iopSubsystem = std::make_unique<ps2x::iop::IopSubsystem>(*m_iopHost);

    m_eeScheduler = std::make_unique<EeScheduler>(*this);

    // Assign rather than memset: R5900Context's constructor zeroes itself and
    // then applies the COP0 reset values, which a memset here would discard.
    m_cpuContext = R5900Context{};

    // R0 is always zero in MIPS
    m_cpuContext.r[0] = _mm_set1_epi32(0);
    m_cpuContext.vu0_vf[0] = _mm_set_ps(1.0f, 0.0f, 0.0f, 0.0f);
    m_cpuContext.vu0_q = 1.0f;
    m_cpuContext.vu0_r = _mm_castsi128_ps(_mm_set1_epi32(0x3F800000));

    // Stack pointer (SP) and global pointer (GP) will be set by the loaded ELF

    m_loadedModules.clear();
    m_guestHeapBlocks.clear();
    m_guestHeapBase = kGuestHeapDefaultBase;
    m_guestHeapEnd = kGuestHeapDefaultBase;
    m_guestHeapLimit = std::min(kGuestHeapHardLimit, PS2_RAM_SIZE);
    m_guestHeapSuggestedBase = kGuestHeapDefaultBase;
    m_guestHeapConfigured = false;
    m_asyncCallbackStackFloor = std::min(kGuestHeapHardLimit, PS2_RAM_SIZE);
    m_asyncCallbackStackTop = PS2_RAM_SIZE;
}

void PS2Runtime::setDebugUiCallbacks(DebugUiCallback initCallback,
                                     DebugUiCallback drawCallback,
                                     DebugUiCallback shutdownCallback,
                                     void *userData)
{
    if (m_debugUiInitialized && m_debugUiShutdownCallback)
    {
        m_debugUiShutdownCallback(*this, m_debugUiUserData);
        m_debugUiInitialized = false;
    }

    m_debugUiInitCallback = initCallback;
    m_debugUiDrawCallback = drawCallback;
    m_debugUiShutdownCallback = shutdownCallback;
    m_debugUiUserData = userData;
}

PS2Runtime::~PS2Runtime()
{
    try
    {
        if (g_vif1AsyncRuntime.load(std::memory_order_acquire) == this)
        {
            ps2InstallVif1AsyncIrqHandler(nullptr, 0u, nullptr);
        }
        else
        {
            ps2Vif1WorkerSync(0x10009000u);
        }
        requestStop();
        m_iopSubsystem.reset();
        m_iopHost.reset();
#if defined(PLATFORM_VITA)
        m_audioBackend.stopAll();
        m_audioBackend.setAudioReady(false);
#else
        if (IsAudioDeviceReady())
        {
            if (g_spu2AudioStreamActive)
            {
                StopAudioStream(g_spu2AudioStream);
                UnloadAudioStream(g_spu2AudioStream);
                g_spu2AudioStreamActive = false;
            }
            CloseAudioDevice();
            m_audioBackend.setAudioReady(false);
        }
#endif
        if (m_debugUiInitialized && m_debugUiShutdownCallback)
        {
            m_debugUiShutdownCallback(*this, m_debugUiUserData);
            m_debugUiInitialized = false;
        }

        if (IsWindowReady())
        {
            CloseWindow();
        }

        m_loadedModules.clear();
    }
    catch (const std::exception &e)
    {
        std::cerr << "[~PS2Runtime] cleanup exception: " << e.what() << std::endl;
    }
    catch (...)
    {
        std::cerr << "[~PS2Runtime] cleanup exception: unknown" << std::endl;
    }
}

ps2x::iop::ModuleLoadResult PS2Runtime::loadIopModule(std::string_view path, const void *arguments, uint32_t argumentSize)
{
    auto scope = m_iopHost->enterCall(nullptr, m_memory.getRDRAM());
    return m_iopSubsystem->loadModule(path, arguments, argumentSize);
}

ps2x::iop::ModuleLoadResult PS2Runtime::loadIopModuleBuffer(uint32_t guestAddress, const void *arguments, uint32_t argumentSize)
{
    auto scope = m_iopHost->enterCall(nullptr, m_memory.getRDRAM());
    return m_iopSubsystem->loadModuleBuffer(guestAddress, arguments, argumentSize);
}

bool PS2Runtime::stopIopModule(int32_t moduleId, int32_t *result)
{
    auto scope = m_iopHost->enterCall(nullptr, m_memory.getRDRAM());
    return m_iopSubsystem->stopModule(moduleId, result);
}

ps2x::iop::RpcAbi PS2Runtime::selectIopRpcAbi(const ps2x::iop::RpcAbiRequest &request) const
{
    return m_iopSubsystem->selectRpcAbi(request);
}

bool PS2Runtime::canBindIopRpc(uint32_t sid) const noexcept
{
    return m_iopSubsystem->canBindRpc(sid);
}

ps2x::iop::RpcResult PS2Runtime::handleIopRpc(uint8_t *rdram, R5900Context *ctx, ps2x::iop::RpcRequest request)
{
    if (m_eeScheduler && m_eeScheduler->isExecutingGuest())
    {
        m_eeScheduler->flushPendingDeviceCycles();
    }
    auto scope = m_iopHost->enterCall(ctx, rdram);
    request.callToken = scope.token();
    return m_iopSubsystem->handleRpc(request);
}

void PS2Runtime::notifyIopSifTransfer(uint8_t *rdram, const ps2x::iop::SifTransfer &transfer)
{
    if (m_eeScheduler && m_eeScheduler->isExecutingGuest())
    {
        m_eeScheduler->flushPendingDeviceCycles();
    }
    auto scope = m_iopHost->enterCall(nullptr, rdram);
    m_iopSubsystem->onSifTransfer(transfer);
}

void PS2Runtime::advanceIopEeCycles(uint64_t eeCycles) noexcept
{
    if (msae_perf::enabled())
    {
        const auto t0 = std::chrono::steady_clock::now();
        m_iopSubsystem->runEeCycles(eeCycles);
        msae_perf::recordIop(std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count());
        return;
    }
    m_iopSubsystem->runEeCycles(eeCycles);
}

void PS2Runtime::resetIop()
{
    m_iopSubsystem->reset();
}

ps2x::iop::DebugSnapshot PS2Runtime::iopDebugSnapshot() const
{
    return m_iopSubsystem->debugSnapshot();
}

uint32_t PS2Runtime::allocateIopMemory(uint32_t size, uint32_t alignment)
{
    return m_iopSubsystem ? m_iopSubsystem->allocateMemory(size, alignment) : 0u;
}

bool PS2Runtime::freeIopMemory(uint32_t address)
{
    return m_iopSubsystem && m_iopSubsystem->freeMemory(address);
}

bool PS2Runtime::readIopMemory(uint32_t address, void *destination, size_t size) const
{
    return m_iopSubsystem && m_iopSubsystem->readMemory(address, destination, size);
}

bool PS2Runtime::writeIopMemory(uint32_t address, const void *source, size_t size)
{
    return m_iopSubsystem && m_iopSubsystem->writeMemory(address, source, size);
}

bool PS2Runtime::zeroIopMemory(uint32_t address, size_t size)
{
    return m_iopSubsystem && m_iopSubsystem->zeroMemory(address, size);
}

bool PS2Runtime::isIopMemoryRange(uint32_t address, size_t size) const
{
    return m_iopSubsystem && m_iopSubsystem->isMemoryRange(address, size);
}

namespace
{
    // MSAE_VU1_1C28_AUDIT=1 -- read-only census of the Overlay A programs the EE
    // feeds to VU1, used to prove the HLE contract before Pass 2 (Card 1). Nothing
    // runs unless the variable is set; the only cost when unset is one cached bool
    // test per MSCAL.
    struct Vu1Audit
    {
        bool enabled = false;
        bool hashComputed = false;
        uint64_t codeHash = 0;
        std::mutex mutex;
        std::map<std::pair<uint32_t, uint32_t>, uint64_t> calls; // (startPC, flags)
        std::map<uint32_t, uint64_t> tops;
        std::map<uint32_t, uint64_t> counts;
        std::map<uint32_t, uint64_t> prims;
        std::map<uint32_t, uint64_t> flagBits;
        std::chrono::steady_clock::time_point lastPrint{};
    };

    Vu1Audit &vu1Audit()
    {
        static Vu1Audit state;
        static bool initialized = false;
        if (!initialized)
        {
            initialized = true;
            const char *env = std::getenv("MSAE_VU1_1C28_AUDIT");
            state.enabled = env != nullptr && env[0] != 0 && env[0] != '0';
            state.lastPrint = std::chrono::steady_clock::now();
            if (state.enabled)
            {
                std::fprintf(stderr, "[vu1:1c28-audit] enabled (read-only census)\n");
                std::fflush(stderr);
            }
        }
        return state;
    }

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

    // VU1 data memory is 1024 blocks of 16 bytes. LQ/SQ addresses are block
    // indices, but ILW/ISW addresses are *word* indices (0..4095), which is what
    // 0x1b40 uses for the mode word (ILW.y vi04, 56(vi00) -> byte 224).
    uint32_t vu1BlockLane(const uint8_t *vu1Data, uint32_t block, uint32_t lane)
    {
        uint32_t value = 0u;
        const uint32_t byteOffset = block * 16u + lane * 4u;
        if (vu1Data != nullptr && byteOffset + 4u <= PS2_VU1_DATA_SIZE)
        {
            std::memcpy(&value, vu1Data + byteOffset, sizeof(value));
        }
        return value;
    }

    uint32_t vu1Word(const uint8_t *vu1Data, uint32_t wordAddress)
    {
        uint32_t value = 0u;
        const uint32_t byteOffset = wordAddress * 4u;
        if (vu1Data != nullptr && byteOffset + 4u <= PS2_VU1_DATA_SIZE)
        {
            std::memcpy(&value, vu1Data + byteOffset, sizeof(value));
        }
        return value;
    }

    void noteVu1Audit(uint32_t startPC, uint32_t top, uint32_t itop, const uint8_t *vu1Code, const uint8_t *vu1Data)
    {
        Vu1Audit &audit = vu1Audit();
        if (!audit.enabled || (startPC != 0x1c28u && startPC != 0x1b40u))
        {
            return;
        }
        (void)itop;

        // vi04 comes from 0x1b40: `ILW.y vi04, 56(vi00)` -- an ILW *word* address,
        // so the mode word lives at byte 56*4 = 224. (Pass 1 read block 56 lane 1,
        // byte 900, which is inside the packed vertex stream, hence the floats.)
        const uint32_t flags = vu1Word(vu1Data, 56u);
        // 0x1c28 does ILW.x vi07, 1(vi06) with vi06 = XTOP (a *block* index): the
        // per-batch vertex count is block (top+1), lane x.
        const uint32_t vertexCount = vu1BlockLane(vu1Data, top + 1u, 0u);
        // XGKICK double-buffer cursor: ILW.x/ILW.y vi02/vi03, 32(vi00) -> words 32/33.
        const uint32_t kickBlock = vu1Word(vu1Data, 32u);
        uint32_t prim = 0xFFFFFFFFu;
        if (vu1Data != nullptr && kickBlock < 1024u)
        {
            uint64_t tagLo = 0u;
            std::memcpy(&tagLo, vu1Data + kickBlock * 16u, sizeof(tagLo));
            prim = static_cast<uint32_t>((tagLo >> 47) & 0x7FFu);
        }

        std::lock_guard<std::mutex> lock(audit.mutex);
        if (!audit.hashComputed && vu1Code != nullptr)
        {
            audit.codeHash = fnv1a64(vu1Code, PS2_VU1_CODE_SIZE);
            audit.hashComputed = true;
            std::fprintf(stderr, "[vu1:1c28-audit] fnv1a64(code)=0x%016llx\n",
                         static_cast<unsigned long long>(audit.codeHash));
        }
        ++audit.calls[std::make_pair(startPC, flags)];
        ++audit.tops[top];
        ++audit.counts[vertexCount];
        if (prim != 0xFFFFFFFFu)
        {
            ++audit.prims[prim];
        }
        for (uint32_t bit = 0; bit < 16u; ++bit)
        {
            if ((flags & (1u << bit)) != 0u)
            {
                ++audit.flagBits[1u << bit];
            }
        }

        const auto now = std::chrono::steady_clock::now();
        if (std::chrono::duration<double>(now - audit.lastPrint).count() < 2.0)
        {
            return;
        }
        audit.lastPrint = now;
        std::fprintf(stderr, "[vu1:1c28-audit] hash=0x%016llx\n",
                     static_cast<unsigned long long>(audit.codeHash));
        for (const auto &entry : audit.calls)
        {
            std::fprintf(stderr, "  call pc=0x%04x vi04=0x%08x n=%llu\n", entry.first.first,
                         entry.first.second, static_cast<unsigned long long>(entry.second));
        }
        for (const auto &entry : audit.tops)
        {
            std::fprintf(stderr, "  xtop block %u n=%llu\n", entry.first,
                         static_cast<unsigned long long>(entry.second));
        }
        for (const auto &entry : audit.flagBits)
        {
            std::fprintf(stderr, "  flag 0x%04x n=%llu\n", entry.first,
                         static_cast<unsigned long long>(entry.second));
        }
        std::fprintf(stderr, "  distinct vertex counts=%zu distinct prim=%zu\n",
                     audit.counts.size(), audit.prims.size());
        uint32_t emitted = 0u;
        for (const auto &entry : audit.prims)
        {
            if (emitted++ >= 10u) break;
            std::fprintf(stderr, "  prim 0x%03x n=%llu\n", entry.first,
                         static_cast<unsigned long long>(entry.second));
        }
        std::fflush(stderr);
    }
}

bool PS2Runtime::syncCoreSubsystems()
{
    uint8_t *const rdram = m_memory.getRDRAM();
    uint8_t *const gsVram = m_memory.getGSVRAM();
    if (!rdram || !gsVram)
    {
        return false;
    }

    if (m_boundRdram == rdram && m_boundGSVram == gsVram)
    {
        return true;
    }

    m_gs.init(gsVram, static_cast<uint32_t>(PS2_GS_VRAM_SIZE), &m_memory.gs());
    auto processGifPacket = [this](const uint8_t *data, uint32_t size)
    { m_gs.processGIFPacket(data, size); };
    m_gifArbiter.setProcessPacketFn(processGifPacket);
    m_memory.setGifPacketCallback(processGifPacket);
    m_memory.setGifArbiter(&m_gifArbiter);
    m_memory.setVu1MscalCallback([this](uint32_t startPC, uint32_t top, uint32_t itop)
                                 {
                                     // On the MSAE_ASYNC_VIF1 worker the EE context is live on
                                     // another thread: use the FBRST captured at kick time and
                                     // write VPU_STAT into a scratch context.
                                     static thread_local R5900Context s_workerCtx{};
                                     R5900Context *cpuContext = nullptr;
                                     if (ps2Vif1OnWorker())
                                     {
                                         s_workerCtx.vu0_fbrst = g_vif1AsyncFbrst.load(std::memory_order_acquire);
                                         cpuContext = &s_workerCtx;
                                     }
                                     else
                                         cpuContext = m_eeScheduler ? m_eeScheduler->currentContext() : nullptr;
                                     if (!cpuContext)
                                     {
                                         cpuContext = &m_cpuContext;
                                     }
                                     m_vu1.state().dBitEnabled =
                                         (cpuContext->vu0_fbrst & (1u << 10)) != 0u;
                                     m_vu1.state().tBitEnabled =
                                         (cpuContext->vu0_fbrst & (1u << 11)) != 0u;
                                     noteVu1Audit(startPC, top, itop,
                                                  m_memory.getVU1Code(), m_memory.getVU1Data());
                                     if (ps2_vu1_hle::interceptMscal(*this,
                                                                     m_memory.getVU1Code(),
                                                                     m_memory.getVU1Data(),
                                                                     startPC, top, itop))
                                     {
                                         // Fast path consumed the batch (fully culled):
                                         // VU1 must not run for it this time.
                                         cpuContext->vu0_vpu_stat &= ~0x0600u;
                                         return;
                                     }
                                     m_vu1.execute(m_memory.getVU1Code(), PS2_VU1_CODE_SIZE,
                                                   m_memory.getVU1Data(), PS2_VU1_DATA_SIZE,
                                                   m_gs, &m_memory, startPC, top, itop, 65536);
                                     ps2_vu1_hle::afterVu1Execute(m_memory.getVU1Data());
                                     cpuContext->vu0_vpu_stat =
                                         (cpuContext->vu0_vpu_stat & ~0x0600u) |
                                         (m_vu1.state().stoppedByD ? 0x0200u : 0u) |
                                         (m_vu1.state().stoppedByT ? 0x0400u : 0u); });
    m_memory.setVu1MscntCallback([this](uint32_t top, uint32_t itop)
                                 {
                                     static thread_local R5900Context s_workerCtx{};
                                     R5900Context *cpuContext = nullptr;
                                     if (ps2Vif1OnWorker())
                                     {
                                         s_workerCtx.vu0_fbrst = g_vif1AsyncFbrst.load(std::memory_order_acquire);
                                         cpuContext = &s_workerCtx;
                                     }
                                     else
                                         cpuContext = m_eeScheduler ? m_eeScheduler->currentContext() : nullptr;
                                     if (!cpuContext)
                                     {
                                         cpuContext = &m_cpuContext;
                                     }
                                     m_vu1.state().dBitEnabled =
                                         (cpuContext->vu0_fbrst & (1u << 10)) != 0u;
                                     m_vu1.state().tBitEnabled =
                                         (cpuContext->vu0_fbrst & (1u << 11)) != 0u;
                                     m_vu1.resume(m_memory.getVU1Code(), PS2_VU1_CODE_SIZE,
                                                  m_memory.getVU1Data(), PS2_VU1_DATA_SIZE,
                                                  m_gs, &m_memory, top, itop, 65536);
                                     cpuContext->vu0_vpu_stat =
                                         (cpuContext->vu0_vpu_stat & ~0x0600u) |
                                         (m_vu1.state().stoppedByD ? 0x0200u : 0u) |
                                         (m_vu1.state().stoppedByT ? 0x0400u : 0u); });
    m_memory.setVif1IrqCallback([this]()
                                {
                                    if (m_eeScheduler && m_eeScheduler->isExecutingGuest())
                                    {
                                        m_eeScheduler->dispatchIrqImmediate(false, 5u);
                                    }
                                });
    resetIop();
    m_vu0.reset();
    m_vu1.reset();

    m_boundRdram = rdram;
    m_boundGSVram = gsVram;
    return true;
}

bool PS2Runtime::initialize(const char *title)
{
    try
    {
        if (!m_memory.initialize())
        {
            std::cerr << "Failed to initialize PS2 memory" << std::endl;
            return false;
        }

        if (!syncCoreSubsystems())
        {
            std::cerr << "Failed to bind runtime core subsystems" << std::endl;
            return false;
        }
#if defined(PLATFORM_VITA)
        InitWindow(HOST_WINDOW_WIDTH, HOST_WINDOW_HEIGHT, title); // raylib vita does not support audio
        SetExitKey(KEY_NULL);
#else
        SetConfigFlags(FLAG_WINDOW_RESIZABLE | (isVsyncEnabled() ? FLAG_VSYNC_HINT : 0u));
        const auto configuredWindowSize = []() -> std::pair<int, int>
        {
            const char *env = std::getenv("MSAE_ASPECT");
            if (!env || env[0] == '\0' || std::strcmp(env, "auto") == 0)
                return {1280, 720};
            if (std::strcmp(env, "4:3") == 0)
                return {HOST_WINDOW_WIDTH, HOST_WINDOW_HEIGHT};
            char *end = nullptr;
            const float w = std::strtof(env, &end);
            if (end != env && w > 0.0f)
            {
                float ratio = w;
                if (*end == ':')
                {
                    char *endH = nullptr;
                    const float h = std::strtof(end + 1, &endH);
                    if (endH != end + 1 && h > 0.0f)
                        ratio = w / h;
                }
                ratio = std::max(1.0f, std::min(4.0f, ratio));
                return {std::max(640, static_cast<int>(720.0f * ratio + 0.5f)), 720};
            }
            return {1280, 720};
        }();
        const int initWidth = configuredWindowSize.first;
        const int initHeight = configuredWindowSize.second;
        InitWindow(initWidth, initHeight, title);
        SetExitKey(KEY_NULL);
#if !defined(PS2X_RUNTIME_HEADLESS)
        g_hostDisplay.savedWindowedW = initWidth;
        g_hostDisplay.savedWindowedH = initHeight;
        g_hostDisplay.currentMode = HostWindowMode::Windowed;
        applyHostWindowMode(parseHostWindowMode(std::getenv("MSAE_WINDOW_MODE")), true);
#endif
        InitAudioDevice();
        m_audioBackend.setAudioReady(IsAudioDeviceReady());
        if (IsAudioDeviceReady() && !g_spu2AudioStreamActive)
        {
            SetAudioStreamBufferSizeDefault(2048);
            g_spu2AudioStream = LoadAudioStream(48000, 16, 2);
            SetAudioStreamCallback(g_spu2AudioStream, spu2RaylibAudioCallback);
            PlayAudioStream(g_spu2AudioStream);
            g_spu2AudioStreamActive = true;
        }
#endif
        // The runtime paces itself at the end of every present (hostFramePacer
        // below), so raylib's own coarse limiter stays off. Configured through
        // MSAE_MAX_FPS / MSAE_TARGET_FPS, default 60 Hz.
        SetTargetFPS(0);
        if (m_debugUiInitCallback)
        {
            m_debugUiInitCallback(*this, m_debugUiUserData);
            m_debugUiInitialized = true;
        }

        return true;
    }
    catch (const std::exception &e)
    {
        std::cerr << "Failed to initialize PS2 runtime: " << e.what() << std::endl;
    }
    catch (...)
    {
        std::cerr << "Failed to initialize PS2 runtime: unknown exception" << std::endl;
    }

    return false;
}

bool PS2Runtime::loadELF(const std::string &elfPath)
{
    configureIoPathsFromElf(elfPath);

    std::ifstream file(elfPath, std::ios::binary);
    if (!file)
    {
        std::cerr << "Failed to open ELF file: " << elfPath << std::endl;
        return false;
    }

    file.seekg(0, std::ios::end);
    const std::streamoff fileSize = file.tellg();
    if (fileSize < static_cast<std::streamoff>(sizeof(ElfHeader)))
    {
        std::cerr << "ELF file is too small: " << elfPath << std::endl;
        return false;
    }
    file.seekg(0, std::ios::beg);

    ElfHeader header{};
    if (!file.read(reinterpret_cast<char *>(&header), sizeof(header)))
    {
        std::cerr << "Failed to read ELF header from: " << elfPath << std::endl;
        return false;
    }

    if (header.magic != ELF_MAGIC)
    {
        std::cerr << "Invalid ELF magic number" << std::endl;
        return false;
    }

    if (header.elf_class != 1u || header.endianness != 1u)
    {
        std::cerr << "Unsupported ELF format (expected 32-bit little-endian)." << std::endl;
        return false;
    }

    if (header.machine != EM_MIPS || header.type != ET_EXEC)
    {
        std::cerr << "Not a MIPS executable ELF file" << std::endl;
        return false;
    }

    if (header.phnum != 0u && header.phentsize < sizeof(ProgramHeader))
    {
        std::cerr << "Unsupported ELF program-header entry size: " << header.phentsize << std::endl;
        return false;
    }

    const uint64_t programHeaderTableEnd =
        static_cast<uint64_t>(header.phoff) +
        static_cast<uint64_t>(header.phnum) * static_cast<uint64_t>(header.phentsize);
    if (programHeaderTableEnd > static_cast<uint64_t>(fileSize))
    {
        std::cerr << "ELF program-header table is out of range." << std::endl;
        return false;
    }

    m_cpuContext.pc = header.entry;
    m_debugPc.store(m_cpuContext.pc, std::memory_order_relaxed);

    uint32_t maxLoadedRdramEnd = kGuestHeapDefaultBase;
    uint32_t moduleBase = std::numeric_limits<uint32_t>::max();
    uint32_t moduleEnd = 0u;
    bool loadedAnySegment = false;

    for (uint16_t i = 0; i < header.phnum; i++)
    {
        const uint64_t phOffset =
            static_cast<uint64_t>(header.phoff) +
            static_cast<uint64_t>(i) * static_cast<uint64_t>(header.phentsize);
        if (phOffset + sizeof(ProgramHeader) > static_cast<uint64_t>(fileSize))
        {
            std::cerr << "ELF program header " << i << " is out of range." << std::endl;
            return false;
        }

        ProgramHeader ph{};
        file.seekg(static_cast<std::streamoff>(phOffset), std::ios::beg);
        if (!file.read(reinterpret_cast<char *>(&ph), sizeof(ph)))
        {
            std::cerr << "Failed to read ELF program header " << i << std::endl;
            return false;
        }

        if (ph.type != PT_LOAD || ph.memsz == 0u)
        {
            continue;
        }

        if (ph.filesz > ph.memsz)
        {
            std::cerr << "ELF segment " << i << " has filesz > memsz." << std::endl;
            return false;
        }

        const uint64_t segmentFileEnd = static_cast<uint64_t>(ph.offset) + static_cast<uint64_t>(ph.filesz);
        if (segmentFileEnd > static_cast<uint64_t>(fileSize))
        {
            std::cerr << "ELF segment " << i << " exceeds file bounds." << std::endl;
            return false;
        }

        const bool scratch =
            ph.vaddr >= PS2_SCRATCHPAD_BASE &&
            ph.vaddr < (PS2_SCRATCHPAD_BASE + PS2_SCRATCHPAD_SIZE);

        uint32_t physAddr = 0u;
        try
        {
            physAddr = m_memory.translateAddress(ph.vaddr);
        }
        catch (const std::exception &e)
        {
            std::cerr << "Failed to translate ELF segment " << i
                      << " virtual address 0x" << std::hex << ph.vaddr
                      << std::dec << ": " << e.what() << std::endl;
            return false;
        }
        const uint64_t regionSize = scratch ? static_cast<uint64_t>(PS2_SCRATCHPAD_SIZE)
                                            : static_cast<uint64_t>(PS2_RAM_SIZE);
        const uint64_t segmentMemEnd = static_cast<uint64_t>(physAddr) + static_cast<uint64_t>(ph.memsz);
        if (segmentMemEnd > regionSize)
        {
            std::cerr << "ELF segment " << i << " exceeds "
                      << (scratch ? "scratchpad" : "RDRAM")
                      << " bounds (vaddr=0x" << std::hex << ph.vaddr
                      << " memsz=0x" << ph.memsz << std::dec << ")." << std::endl;
            return false;
        }

        uint8_t *destBase = scratch ? m_memory.getScratchpad() : m_memory.getRDRAM();
        if (!destBase)
        {
            std::cerr << "ELF segment " << i << " has no destination memory backing." << std::endl;
            return false;
        }

        uint8_t *dest = destBase + physAddr;
        if (ph.filesz > 0u)
        {
            file.seekg(static_cast<std::streamoff>(ph.offset), std::ios::beg);
            if (!file.read(reinterpret_cast<char *>(dest), ph.filesz))
            {
                std::cerr << "Failed to read ELF segment " << i << " payload." << std::endl;
                return false;
            }
        }

        if (ph.memsz > ph.filesz)
        {
            std::memset(dest + ph.filesz, 0, ph.memsz - ph.filesz);
        }

        RUNTIME_LOG("Loading segment: 0x" << std::hex << ph.vaddr
                                          << " - 0x" << (static_cast<uint64_t>(ph.vaddr) + static_cast<uint64_t>(ph.memsz))
                                          << " (filesz: 0x" << ph.filesz
                                          << ", memsz: 0x" << ph.memsz << ")"
                                          << std::dec << std::endl);

        if (!scratch)
        {
            maxLoadedRdramEnd = std::max(maxLoadedRdramEnd, static_cast<uint32_t>(segmentMemEnd));
        }

        if (ph.flags & 0x1u) // PF_X
        {
            const uint64_t execEnd = static_cast<uint64_t>(ph.vaddr) + static_cast<uint64_t>(ph.filesz);
            if (execEnd <= std::numeric_limits<uint32_t>::max())
            {
                m_memory.registerCodeRegion(ph.vaddr, static_cast<uint32_t>(execEnd));
            }
        }

        loadedAnySegment = true;
        moduleBase = std::min(moduleBase, ph.vaddr);
        const uint64_t segmentVirtualEnd = static_cast<uint64_t>(ph.vaddr) + static_cast<uint64_t>(ph.memsz);
        const uint32_t clampedVirtualEnd =
            (segmentVirtualEnd > std::numeric_limits<uint32_t>::max())
                ? std::numeric_limits<uint32_t>::max()
                : static_cast<uint32_t>(segmentVirtualEnd);
        moduleEnd = std::max(moduleEnd, clampedVirtualEnd);
    }

    if (!loadedAnySegment)
    {
        std::cerr << "ELF contains no loadable PT_LOAD segments." << std::endl;
        return false;
    }

    if (maxLoadedRdramEnd > PS2_RAM_SIZE)
    {
        maxLoadedRdramEnd = PS2_RAM_SIZE;
    }

    const uint32_t paddedEnd = (maxLoadedRdramEnd > (PS2_RAM_SIZE - kGuestHeapSafetyPad))
                                   ? PS2_RAM_SIZE
                                   : (maxLoadedRdramEnd + kGuestHeapSafetyPad);
    const uint32_t suggestedHeapBase = alignGuestHeapValue(paddedEnd, kGuestHeapDefaultAlignment);
    {
        std::lock_guard<std::mutex> lock(m_guestHeapMutex);
        if (!m_guestHeapConfigured)
        {
            const uint32_t hardLimit = std::min(kGuestHeapHardLimit, PS2_RAM_SIZE);
            m_guestHeapSuggestedBase = std::min(suggestedHeapBase, hardLimit);
            m_guestHeapBase = m_guestHeapSuggestedBase;
            m_guestHeapEnd = m_guestHeapSuggestedBase;
            m_guestHeapLimit = hardLimit;
        }
    }
    {
        std::lock_guard<std::mutex> lock(m_asyncCallbackStackMutex);
        const uint32_t hardLimit = std::min(kGuestHeapHardLimit, PS2_RAM_SIZE);
        m_asyncCallbackStackFloor = std::min(std::max(hardLimit, suggestedHeapBase), PS2_RAM_SIZE);
        m_asyncCallbackStackTop = PS2_RAM_SIZE;
    }

    LoadedModule module;
    module.name = elfPath.substr(elfPath.find_last_of("/\\") + 1);
    module.baseAddress = (moduleBase == std::numeric_limits<uint32_t>::max()) ? 0x00100000u : moduleBase;
    module.size = (moduleEnd > module.baseAddress) ? static_cast<size_t>(moduleEnd - module.baseAddress) : 0u;
    module.active = true;

    m_loadedModules.push_back(module);

    uint32_t elfCrc32 = 0u;
    const bool elfCrc32Valid = computeFileCrc32(elfPath, elfCrc32);
    if (!elfCrc32Valid)
    {
        std::cerr << "[ps2xIOP] failed to compute ELF CRC32 for '" << elfPath << "'" << std::endl;
    }
    ps2x::iop::GameIdentity identity;
    identity.elfName = module.name;
    identity.entryPoint = m_cpuContext.pc;
    identity.crc32 = elfCrc32;
    std::string romError;
    if (!m_romDevice.configure(identity, &romError))
    {
        std::cerr << "[ROM0] failed to configure profile: " << romError << std::endl;
        return false;
    }

    m_iopSubsystem->reset();

    ps2_game_overrides::applyMatching(*this,
                                      elfPath,
                                      m_cpuContext.pc,
                                      elfCrc32,
                                      elfCrc32Valid);

    RUNTIME_LOG("ELF file loaded successfully. Entry point: 0x" << std::hex << m_cpuContext.pc << std::dec);
    return true;
}

const PS2Runtime::IoPaths &PS2Runtime::getIoPaths()
{
    return runtimeIoPaths();
}

void PS2Runtime::setIoPaths(const IoPaths &paths)
{
    IoPaths normalized = paths;
    normalized.elfPath = normalizeAbsolutePath(normalized.elfPath);
    normalized.elfDirectory = normalizeAbsolutePath(normalized.elfDirectory);
    normalized.hostRoot = normalizeAbsolutePath(normalized.hostRoot);
    normalized.cdRoot = normalizeAbsolutePath(normalized.cdRoot);
    normalized.mcRoot = normalizeAbsolutePath(normalized.mcRoot);
    normalized.cdImage = normalizeAbsolutePath(normalized.cdImage);

    if (normalized.elfDirectory.empty() && !normalized.elfPath.empty())
    {
        normalized.elfDirectory = normalized.elfPath.parent_path();
    }

    if (normalized.hostRoot.empty())
    {
        normalized.hostRoot = normalized.elfDirectory;
    }
    if (normalized.cdRoot.empty())
    {
        normalized.cdRoot = normalized.elfDirectory;
    }
    if (normalized.mcRoot.empty())
    {
        normalized.mcRoot = normalized.elfDirectory / "mc0";
    }

    runtimeIoPaths() = normalized;
}

void PS2Runtime::configureIoPathsFromElf(const std::string &elfPath)
{
    IoPaths paths = runtimeIoPaths();
    paths.elfPath = normalizeAbsolutePath(std::filesystem::path(elfPath));
    if (!paths.elfPath.empty())
    {
        paths.elfDirectory = paths.elfPath.parent_path();
    }

    if (!paths.elfDirectory.empty())
    {
        paths.hostRoot = paths.elfDirectory;
        paths.cdRoot = paths.elfDirectory;
        paths.mcRoot = paths.elfDirectory / "mc0";
    }

    setIoPaths(paths);
}

namespace
{
    bool generatedFunctionTableSlot(uint32_t address, uint32_t &slot)
    {
        if ((address & 3u) != 0u || g_ps2RecompiledFunctionTableSlotCount == 0u)
        {
            return false;
        }

        if (address < g_ps2RecompiledFunctionTableBase || address >= g_ps2RecompiledFunctionTableEnd)
        {
            return false;
        }

        const uint32_t offset = address - g_ps2RecompiledFunctionTableBase;
        slot = offset >> 2;
        return slot < g_ps2RecompiledFunctionTableSlotCount;
    }
}

bool PS2Runtime::replaceFunction(uint32_t address, RecompiledFunction func)
{
    uint32_t slot = 0u;
    if (!generatedFunctionTableSlot(address, slot))
    {
        std::cerr << "[function-table] cannot replace guest PC 0x" << std::hex << address
                  << ": outside generated dense table [0x" << g_ps2RecompiledFunctionTableBase
                  << ", 0x" << g_ps2RecompiledFunctionTableEnd << ")"
                  << std::dec << std::endl;
        return false;
    }

    g_ps2RecompiledFunctionTable[slot] = func;
    const uint32_t bcIdx = ((address >> 2u) ^ (address >> 10u)) & kBranchCacheMask;
    if (m_branchCache[bcIdx].pc == address)
    {
        m_branchCache[bcIdx] = func ? BranchCacheEntry{address, func} : BranchCacheEntry{UINT32_MAX, nullptr};
    }
    return true;
}

bool PS2Runtime::registerFunction(uint32_t address, RecompiledFunction func)
{
    return replaceFunction(address, func);
}

bool PS2Runtime::hasFunction(uint32_t address) const
{
    uint32_t slot = 0u;
    return generatedFunctionTableSlot(address, slot) && g_ps2RecompiledFunctionTable[slot] != nullptr;
}

const char *describeGuestBranchKind(PS2Runtime::GuestBranchKind kind)
{
    switch (kind)
    {
    case PS2Runtime::GuestBranchKind::DirectJump:
        return "DirectJump";
    case PS2Runtime::GuestBranchKind::DirectCall:
        return "DirectCall";
    case PS2Runtime::GuestBranchKind::IndirectJump:
        return "IndirectJump";
    case PS2Runtime::GuestBranchKind::IndirectCall:
        return "IndirectCall";
    case PS2Runtime::GuestBranchKind::Return:
        return "Return";
    default:
        return "Unknown";
    }
}

PS2Runtime::RecompiledFunction PS2Runtime::lookupFunction(uint32_t address)
{
    pushDispatchPc(address);

    uint32_t slot = 0u;
    if (generatedFunctionTableSlot(address, slot))
    {
        RecompiledFunction fn = g_ps2RecompiledFunctionTable[slot];
        if (fn != nullptr)
        {
            return fn;
        }
    }

    std::cerr << "Error: No exact recompiled function for guest PC 0x" << std::hex << address
              << " tableBase=0x" << g_ps2RecompiledFunctionTableBase
              << " tableEnd=0x" << g_ps2RecompiledFunctionTableEnd
              << " codeRegion=" << (m_memory.isCodeAddress(address) ? "yes" : "no")
              << " trace=" << formatDispatchHistory()
              << std::dec << std::endl;

    static RecompiledFunction missingFunction = [](uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        const uint32_t badPc = ctx->pc;
        runtime->reportMissingFunction(rdram,
                                       ctx,
                                       badPc,
                                       0u,
                                       PS2Runtime::GuestBranchKind::IndirectJump,
                                       "dispatch");
    };

    return missingFunction;
}

void PS2Runtime::setMissingFunctionPolicy(MissingFunctionPolicy policy)
{
    m_missingFunctionPolicy.store(static_cast<uint32_t>(policy), std::memory_order_release);
}

PS2Runtime::MissingFunctionPolicy PS2Runtime::missingFunctionPolicy() const
{
    return static_cast<MissingFunctionPolicy>(m_missingFunctionPolicy.load(std::memory_order_acquire));
}

void PS2Runtime::resetMissingFunctionReportOnce()
{
    m_missingFunctionReported.store(false, std::memory_order_release);
}

void PS2Runtime::reportMissingFunction(uint8_t *rdram,
                                       R5900Context *ctx,
                                       uint32_t targetPc,
                                       uint32_t sourcePc,
                                       GuestBranchKind kind,
                                       const char *debugName)
{
    const MissingFunctionPolicy policy = missingFunctionPolicy();
    const bool firstReport = !m_missingFunctionReported.exchange(true, std::memory_order_acq_rel);

    const uint32_t pc = ctx->pc;
    const uint32_t ra = static_cast<uint32_t>(_mm_extract_epi32(ctx->r[31], 0));
    const uint32_t sp = static_cast<uint32_t>(_mm_extract_epi32(ctx->r[29], 0));
    const uint32_t gp = static_cast<uint32_t>(_mm_extract_epi32(ctx->r[28], 0));
    const uint32_t a0 = static_cast<uint32_t>(_mm_extract_epi32(ctx->r[4], 0));
    const uint32_t a1 = static_cast<uint32_t>(_mm_extract_epi32(ctx->r[5], 0));
    const uint32_t a2 = static_cast<uint32_t>(_mm_extract_epi32(ctx->r[6], 0));
    const uint32_t a3 = static_cast<uint32_t>(_mm_extract_epi32(ctx->r[7], 0));
    const uint32_t s0 = static_cast<uint32_t>(_mm_extract_epi32(ctx->r[16], 0));
    const uint32_t s1 = static_cast<uint32_t>(_mm_extract_epi32(ctx->r[17], 0));
    const uint32_t v0 = static_cast<uint32_t>(_mm_extract_epi32(ctx->r[2], 0));
    const uint32_t v1 = static_cast<uint32_t>(_mm_extract_epi32(ctx->r[3], 0));

    auto readGuestU32At = [rdram](uint32_t addr, uint32_t &out) -> bool
    {
        // TODO this !rdram exist only because of test fix those test later
        if (!rdram || addr > PS2_RAM_SIZE - sizeof(uint32_t))
        {
            out = 0u;
            return false;
        }

        std::memcpy(&out, rdram + addr, sizeof(uint32_t));
        return true;
    };

    auto readGuestU32Offset = [&readGuestU32At](uint32_t base, uint32_t offset, uint32_t &out) -> bool
    {
        if (base > PS2_RAM_SIZE - sizeof(uint32_t) || offset > PS2_RAM_SIZE - sizeof(uint32_t) - base)
        {
            out = 0u;
            return false;
        }

        return readGuestU32At(base + offset, out);
    };

    uint32_t a0Word0 = 0u;
    uint32_t a0Word4 = 0u;
    uint32_t a0Word8 = 0u;
    uint32_t a0WordC = 0u;
    const bool a0Readable =
        readGuestU32Offset(a0, 0x00u, a0Word0) &&
        readGuestU32Offset(a0, 0x04u, a0Word4) &&
        readGuestU32Offset(a0, 0x08u, a0Word8) &&
        readGuestU32Offset(a0, 0x0cu, a0WordC);

    uint32_t s0Word0 = 0u;
    uint32_t s0Word4 = 0u;
    uint32_t s0Word8 = 0u;
    uint32_t s0WordC = 0u;
    const bool s0Readable =
        readGuestU32Offset(s0, 0x00u, s0Word0) &&
        readGuestU32Offset(s0, 0x04u, s0Word4) &&
        readGuestU32Offset(s0, 0x08u, s0Word8) &&
        readGuestU32Offset(s0, 0x0cu, s0WordC);

    uint32_t recordWord0 = 0u;
    uint32_t recordWord4 = 0u;
    uint32_t recordWord8 = 0u;
    uint32_t recordWordC = 0u;
    const bool recordReadable =
        s0Readable && s0Word4 != 0u &&
        readGuestU32Offset(s0Word4, 0x00u, recordWord0) &&
        readGuestU32Offset(s0Word4, 0x04u, recordWord4) &&
        readGuestU32Offset(s0Word4, 0x08u, recordWord8) &&
        readGuestU32Offset(s0Word4, 0x0cu, recordWordC);

    uint32_t vtableSlot0 = 0u;
    uint32_t vtableSlot4 = 0u;
    uint32_t vtableSlot8 = 0u;
    uint32_t vtableSlotC = 0u;
    const bool vtableReadable =
        a0Readable && a0Word0 != 0u &&
        readGuestU32Offset(a0Word0, 0x00u, vtableSlot0) &&
        readGuestU32Offset(a0Word0, 0x04u, vtableSlot4) &&
        readGuestU32Offset(a0Word0, 0x08u, vtableSlot8) &&
        readGuestU32Offset(a0Word0, 0x0cu, vtableSlotC);

    if (firstReport)
    {
        std::ostringstream oss;
        oss << "[guest-branch:missing-target] kind=" << describeGuestBranchKind(kind)
            << " op=" << (debugName ? debugName : "<unknown>")
            << " source=0x" << std::hex << sourcePc
            << " target=0x" << targetPc
            << " pc=0x" << pc
            << " ra=0x" << ra
            << " sp=0x" << sp
            << " gp=0x" << gp
            << " a0=0x" << a0
            << " a1=0x" << a1
            << " a2=0x" << a2
            << " a3=0x" << a3
            << " s0=0x" << s0
            << " s1=0x" << s1
            << " v0=0x" << v0
            << " v1=0x" << v1
            << " a0Readable=" << (a0Readable ? "yes" : "no")
            << " a0[0]=0x" << a0Word0
            << " a0[4]=0x" << a0Word4
            << " a0[8]=0x" << a0Word8
            << " a0[c]=0x" << a0WordC
            << " s0Readable=" << (s0Readable ? "yes" : "no")
            << " s0[0]=0x" << s0Word0
            << " s0[4]=0x" << s0Word4
            << " s0[8]=0x" << s0Word8
            << " s0[c]=0x" << s0WordC
            << " recordReadable=" << (recordReadable ? "yes" : "no")
            << " record[0]=0x" << recordWord0
            << " record[4]=0x" << recordWord4
            << " record[8]=0x" << recordWord8
            << " record[c]=0x" << recordWordC
            << " vtableReadable=" << (vtableReadable ? "yes" : "no")
            << " vtbl[0]=0x" << vtableSlot0
            << " vtbl[4]=0x" << vtableSlot4
            << " vtbl[8]=0x" << vtableSlot8
            << " vtbl[c]=0x" << vtableSlotC
            << " codeRegion=" << (m_memory.isCodeAddress(targetPc) ? "yes" : "no")
            << " policy=" << static_cast<uint32_t>(policy)
            << " trace=" << formatDispatchHistory()
            << std::dec;

        static std::mutex s_missingFunctionLogMutex;
        {
            std::lock_guard<std::mutex> lock(s_missingFunctionLogMutex);
            std::cerr << oss.str() << std::endl;
        }
    }

    if (firstReport && policy == MissingFunctionPolicy::BreakOnce)
    {
#if defined(_MSC_VER)
        __debugbreak();
#endif // TODO others breakpoints
    }

    if (ctx)
    {
        ctx->pc = targetPc;
    }

    if (policy == MissingFunctionPolicy::Stop)
    {
        requestStop();
    }
}

bool PS2Runtime::dispatchGuestBranch(uint8_t *rdram,
                                     R5900Context *ctx,
                                     uint32_t targetPc,
                                     uint32_t sourcePc,
                                     uint32_t fallthroughPc,
                                     GuestBranchKind kind,
                                     const char *debugName)
{
    ctx->pc = targetPc;
    const bool isCall = (kind == GuestBranchKind::DirectCall || kind == GuestBranchKind::IndirectCall);

    // Every inter-function transfer is also a deterministic EE safe point.
    // Backward edges inside generated functions use eeCheckpointDue(), while
    // this charge bounds straight-line call chains that have no local loop.
    if (m_eeScheduler && m_eeScheduler->checkpointDue(EeScheduler::kGuestDispatchCycles))
    {
        return false;
    }

    const uint32_t bcIdx = ((targetPc >> 2u) ^ (targetPc >> 10u)) & kBranchCacheMask;
    BranchCacheEntry &bce = m_branchCache[bcIdx];

    if (!isCall)
    {
        if (bce.pc == targetPc && bce.fn != nullptr)
        {
            ctx->pc = targetPc;
            return false;
        }
        uint32_t slot = 0u;
        if (generatedFunctionTableSlot(targetPc, slot) && g_ps2RecompiledFunctionTable[slot] != nullptr)
        {
            bce = {targetPc, g_ps2RecompiledFunctionTable[slot]};
        }
        else
        {
            reportMissingFunction(rdram, ctx, targetPc, sourcePc, kind, debugName);
        }

        ctx->pc = targetPc;
        return false;
    }

    RecompiledFunction targetFn = nullptr;
    if (bce.pc == targetPc && bce.fn != nullptr)
    {
        targetFn = bce.fn;
    }
    else
    {
        uint32_t slot = 0u;
        if (generatedFunctionTableSlot(targetPc, slot))
        {
            targetFn = g_ps2RecompiledFunctionTable[slot];
        }
        if (targetFn != nullptr)
        {
            bce = {targetPc, targetFn};
        }
    }
    static const bool s_debugLog = (std::getenv("MSAE_DEBUG_LOG") != nullptr);
    if (s_debugLog || !targetFn)
    {
        pushDispatchPc(targetPc);
    }
    if (!targetFn)
    {
        targetFn = lookupFunction(targetPc);
        if (targetFn != nullptr)
        {
            bce = {targetPc, targetFn};
        }
    }
    if (!targetFn)
    {
        reportMissingFunction(rdram, ctx, targetPc, sourcePc, kind, debugName);

        const MissingFunctionPolicy policy = missingFunctionPolicy();

        if (policy == MissingFunctionPolicy::SkipCallDebug && isCall)
        {
            ctx->pc = fallthroughPc;
            return true;
        }

        if (policy == MissingFunctionPolicy::ContinueToTarget)
        {
            ctx->pc = targetPc;
            // if you need the app to keep open to open debug pannel change this to false
            return false;
        }

        return false;
    }
    const uint32_t entryPc = ctx->pc;
    static uint32_t s_cop0RefreshSeq = 0u;
    const bool isTimerWaitPc = (targetPc & ~0x3FFu) == 0x284800u &&
                               (targetPc == 0x284BE0u || targetPc == 0x284C90u || targetPc == 0x284A20u);
    if (((++s_cop0RefreshSeq & 4095u) == 0u) || isTimerWaitPc)
    {
        ctx->cop0_count = msae_clock::cop0Count();
    }
    targetFn(rdram, ctx, this);
    if (targetPc == 0x284A20u)
    {
        ctx->cop0_count = msae_clock::cop0Count();
    }

    if (m_stopRequested.load(std::memory_order_relaxed) || ctx->pc == 0u)
    {
        return false;
    }

    if (ctx->pc == entryPc)
    {
        ctx->pc = fallthroughPc;
    }

    return ctx->pc == fallthroughPc;
}

void PS2Runtime::SignalException(R5900Context *ctx, PS2Exception exception)
{
    if (exception == EXCEPTION_INTEGER_OVERFLOW)
    {
        HandleIntegerOverflow(ctx);
        return;
    }

    raiseCop0Exception(ctx, static_cast<uint32_t>(exception),
                       exception == EXCEPTION_TLB_REFILL);
}

void PS2Runtime::executeVU0Microprogram(uint8_t *rdram, R5900Context *ctx, uint32_t address)
{
    PS2_TRACY_ZONE_N("VU0_Microprogram");
    (void)rdram;

    uint8_t *const vu0Code = m_memory.getVU0Code();
    uint8_t *const vu0Data = m_memory.getVU0Data();
    const uint32_t startPC = address & ~0x7u;

    if (!vu0Code || !vu0Data || startPC + 8u > PS2_VU0_CODE_SIZE)
    {
        seedVu0IdleSuccess(ctx);
        return;
    }

    const bool perfOn = msae_perf::enabled();
    const auto perfT0 = perfOn ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{};
    static const bool vu0Log = (std::getenv("MSAE_VU0_LOG") != nullptr);
    static uint64_t s_vu0Calls = 0u;
    static std::array<uint32_t, 16> s_seenPcs{};
    static uint32_t s_seenPcCount = 0u;
    static uint32_t s_nanLogs = 0u;
    auto checkVu0Bad = [&](const char *phase)
    {
        for (int r = 1; r < 32; ++r)
        {
            alignas(16) float v[4];
            _mm_storeu_ps(v, ctx->vu0_vf[r]);
            for (int lane = 0; lane < 4; ++lane)
            {
                if (std::isnan(v[lane]) || std::isinf(v[lane]))
                {
                    if (s_nanLogs < 32u)
                    {
                        ++s_nanLogs;
                        std::fprintf(stderr,
                                     "[vu0:%s] call=%llu pc=0x%03x bad vf%d[%d]=%g\n",
                                     phase, static_cast<unsigned long long>(s_vu0Calls),
                                     startPC, r, lane, static_cast<double>(v[lane]));
                    }
                    return;
                }
            }
        }
        for (int r = 0; r < 32; ++r)
        {
            if (std::isnan(ctx->f[r]) || std::isinf(ctx->f[r]))
            {
                if (s_nanLogs < 32u)
                {
                    ++s_nanLogs;
                    std::fprintf(stderr,
                                 "[vu0:%s] call=%llu pc=0x%03x bad f%d=%g\n",
                                 phase, static_cast<unsigned long long>(s_vu0Calls),
                                 startPC, r, static_cast<double>(ctx->f[r]));
                }
                return;
            }
        }
    };
    if (vu0Log)
    {
        ++s_vu0Calls;
        bool known = false;
        for (uint32_t i = 0u; i < s_seenPcCount; ++i)
        {
            if (s_seenPcs[i] == startPC)
            {
                known = true;
                break;
            }
        }
        if (!known && s_seenPcCount < s_seenPcs.size())
        {
            s_seenPcs[s_seenPcCount++] = startPC;
            bool allZero = true;
            for (uint32_t b = 0u; b < 8u; ++b)
            {
                if (vu0Code[startPC + b] != 0u)
                {
                    allZero = false;
                    break;
                }
            }
            std::fprintf(stderr, "[vu0:pc] #%llu startPC=0x%03x allZero=%d\n",
                         static_cast<unsigned long long>(s_vu0Calls), startPC, allZero ? 1 : 0);
        }
        if (s_nanLogs < 32u)
            checkVu0Bad("pre");
    }
    copyVu0ContextToState(ctx, m_vu0.state());
    m_vu0.execute(vu0Code, PS2_VU0_CODE_SIZE,
                  vu0Data, PS2_VU0_DATA_SIZE,
                  m_gs, &m_memory,
                  startPC, 0u, ctx->vu0_itop, 4096);
    copyVu0StateToContext(m_vu0.state(), ctx);
    if (vu0Log && s_nanLogs < 32u)
        checkVu0Bad("post");
    if (perfOn)
        msae_perf::recordVu0(std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - perfT0).count());
}

void PS2Runtime::vu0StartMicroProgram(uint8_t *rdram, R5900Context *ctx, uint32_t address)
{
    // VCALLMS and VCALLMSR both route here.
    executeVU0Microprogram(rdram, ctx, address);
}

void PS2Runtime::handleSyscall(uint8_t *rdram, R5900Context *ctx)
{
    handleSyscall(rdram, ctx, 0);
}

void PS2Runtime::handleSyscall(uint8_t *rdram, R5900Context *ctx, uint32_t encodedSyscallId)
{
    if (ctx->in_delay_slot)
    {
        throw std::runtime_error("Attempted to execute a syscall inside a branch delay slot! "
                                 "This breaks the atomic basic block model and is structurally unsupported by the emulator.");
    }

    const uint32_t syscallId = (encodedSyscallId != 0u)
                                   ? encodedSyscallId
                                   : getRegU32(ctx, 3); // $v1 / $3 is the EE kernel syscall number

    if (ps2_syscalls::dispatchNumericSyscall(syscallId, rdram, ctx, this))
    {
        return;
    }

    // God help you
    ps2_syscalls::TODO(rdram, ctx, this, encodedSyscallId);
}

void PS2Runtime::handleBreak(uint8_t *rdram, R5900Context *ctx)
{
    raiseCop0Exception(ctx, EXCEPTION_BREAKPOINT);
}

void PS2Runtime::drainCompletedDmacHandlers(uint8_t *rdram)
{
    if (!m_memory.hasCompletedDmacCauses())
        return;
    for (uint32_t cause : m_memory.consumeCompletedDmacCauses())
    {
        ps2_syscalls::dispatchDmacHandlersForCause(rdram, this, cause);
    }
}

void PS2Runtime::handleTrap(uint8_t *rdram, R5900Context *ctx)
{
    raiseCop0Exception(ctx, EXCEPTION_TRAP);
}

void PS2Runtime::handleTLBR(uint8_t *rdram, R5900Context *ctx)
{
    uint32_t vpn = 0;
    uint32_t pfn = 0;
    uint32_t mask = 0;
    bool valid = false;

    const uint32_t index = ctx->cop0_index & 0x3Fu;
    if (!m_memory.tlbRead(index, vpn, pfn, mask, valid))
    {
        raiseCop0Exception(ctx, EXCEPTION_RESERVED_INSTRUCTION);
        return;
    }

    // Preserve low ASID bits in EntryHi.
    ctx->cop0_entryhi = (ctx->cop0_entryhi & 0x00000FFFu) | (vpn & 0xFFFFF000u);
    ctx->cop0_entrylo0 = (ctx->cop0_entrylo0 & ~0x03FFFFC2u) |
                         ((pfn & 0x000FFFFFu) << 6) |
                         (valid ? 0x2u : 0u);
    ctx->cop0_pagemask = mask & 0x01FFE000u;
}

void PS2Runtime::handleTLBWI(uint8_t *rdram, R5900Context *ctx)
{
    const uint32_t index = ctx->cop0_index & 0x3Fu;
    const uint32_t vpn = ctx->cop0_entryhi & 0xFFFFF000u;
    const uint32_t pfn = (ctx->cop0_entrylo0 >> 6) & 0x000FFFFFu;
    const uint32_t mask = ctx->cop0_pagemask & 0x01FFE000u;
    const bool valid = (ctx->cop0_entrylo0 & 0x2u) != 0u;

    if (!m_memory.tlbWrite(index, vpn, pfn, mask, valid))
    {
        raiseCop0Exception(ctx, EXCEPTION_RESERVED_INSTRUCTION);
    }
}

void PS2Runtime::handleTLBWR(uint8_t *rdram, R5900Context *ctx)
{
    const uint32_t entryCount = static_cast<uint32_t>(m_memory.tlbEntryCount());
    if (entryCount == 0)
    {
        raiseCop0Exception(ctx, EXCEPTION_RESERVED_INSTRUCTION);
        return;
    }

    const uint32_t wired = std::min(ctx->cop0_wired, entryCount - 1);
    uint32_t random = ctx->cop0_random % entryCount;
    if (random < wired)
    {
        random = wired;
    }

    const uint32_t vpn = ctx->cop0_entryhi & 0xFFFFF000u;
    const uint32_t pfn = (ctx->cop0_entrylo0 >> 6) & 0x000FFFFFu;
    const uint32_t mask = ctx->cop0_pagemask & 0x01FFE000u;
    const bool valid = (ctx->cop0_entrylo0 & 0x2u) != 0u;

    if (!m_memory.tlbWrite(random, vpn, pfn, mask, valid))
    {
        raiseCop0Exception(ctx, EXCEPTION_RESERVED_INSTRUCTION);
        return;
    }

    // Keep COP0 bookkeeping in sync with the selected slot.
    ctx->cop0_index = (ctx->cop0_index & ~0x3Fu) | (random & 0x3Fu);
    ctx->cop0_random = (random <= wired) ? (entryCount - 1) : (random - 1);
}

void PS2Runtime::handleTLBP(uint8_t *rdram, R5900Context *ctx)
{
    const int32_t index = m_memory.tlbProbe(ctx->cop0_entryhi & 0xFFFFF000u);
    if (index >= 0)
    {
        ctx->cop0_index = (ctx->cop0_index & ~0x8000003Fu) |
                          (static_cast<uint32_t>(index) & 0x3Fu);
    }
    else
    {
        // MIPS sets probe failure bit (P) in Index[31].
        ctx->cop0_index |= 0x80000000u;
    }
}

void PS2Runtime::clearLLBit(R5900Context *ctx)
{
    // LL/SC reservation is tracked separately from COP0 Status.
    ctx->llbit = 0;
    ctx->lladdr = 0;
}

uint32_t PS2Runtime::alignGuestHeapValue(uint32_t value, uint32_t alignment)
{
    if (alignment == 0)
    {
        return value;
    }

    const uint32_t mask = alignment - 1u;
    if (value > (std::numeric_limits<uint32_t>::max() - mask))
    {
        return std::numeric_limits<uint32_t>::max();
    }
    return (value + mask) & ~mask;
}

bool PS2Runtime::isGuestHeapAlignmentValid(uint32_t alignment)
{
    return alignment != 0u && (alignment & (alignment - 1u)) == 0u;
}

uint32_t PS2Runtime::normalizeGuestHeapAlignment(uint32_t alignment)
{
    if (!isGuestHeapAlignmentValid(alignment))
    {
        return kGuestHeapDefaultAlignment;
    }
    return std::max(alignment, kGuestHeapDefaultAlignment);
}

uint32_t PS2Runtime::clampGuestHeapBase(uint32_t guestBase) const
{
    uint32_t normalized = guestBase;
    if (normalized >= PS2_RAM_SIZE)
    {
        normalized &= PS2_RAM_MASK;
    }
    const uint32_t hardLimit = std::min(kGuestHeapHardLimit, PS2_RAM_SIZE);
    return std::min(normalized, hardLimit);
}

uint32_t PS2Runtime::clampGuestHeapLimit(uint32_t guestLimit) const
{
    const uint32_t hardLimit = std::min(kGuestHeapHardLimit, PS2_RAM_SIZE);
    if (guestLimit == 0u || guestLimit > hardLimit)
    {
        return hardLimit;
    }
    return guestLimit;
}

void PS2Runtime::resetGuestHeapLocked(uint32_t guestBase, uint32_t guestLimit)
{
    uint32_t base = alignGuestHeapValue(clampGuestHeapBase(guestBase), kGuestHeapDefaultAlignment);
    uint32_t limit = clampGuestHeapLimit(guestLimit);
    if (base == 0u)
    {
        const uint32_t fallbackBase = (m_guestHeapSuggestedBase != 0u) ? m_guestHeapSuggestedBase : kGuestHeapDefaultBase;
        base = alignGuestHeapValue(clampGuestHeapBase(fallbackBase), kGuestHeapDefaultAlignment);
    }

    if (limit <= base)
    {
        base = alignGuestHeapValue(clampGuestHeapBase(m_guestHeapSuggestedBase), kGuestHeapDefaultAlignment);
        limit = clampGuestHeapLimit(0u);
    }

    if (limit <= base)
    {
        base = 0u;
        limit = 0u;
    }

    m_guestHeapBlocks.clear();
    if (limit > base)
    {
        m_guestHeapBlocks.push_back({base, limit - base, true});
    }

    m_guestHeapBase = base;
    m_guestHeapEnd = base;
    m_guestHeapLimit = limit;
    m_guestHeapConfigured = true;
}

void PS2Runtime::ensureGuestHeapInitializedLocked()
{
    if (m_guestHeapConfigured)
    {
        return;
    }

    const uint32_t suggested = (m_guestHeapSuggestedBase == 0u) ? kGuestHeapDefaultBase : m_guestHeapSuggestedBase;
    resetGuestHeapLocked(suggested, clampGuestHeapLimit(0u));
}

int32_t PS2Runtime::findGuestHeapBlockIndexLocked(uint32_t guestAddr) const
{
    const uint32_t normalizedAddr = guestAddr & PS2_RAM_MASK;
    for (size_t i = 0; i < m_guestHeapBlocks.size(); ++i)
    {
        const GuestHeapBlock &block = m_guestHeapBlocks[i];
        if (!block.free && block.addr == normalizedAddr)
        {
            return static_cast<int32_t>(i);
        }
    }
    return -1;
}

uint32_t PS2Runtime::allocateGuestBlockLocked(uint32_t size, uint32_t alignment)
{
    if (size == 0u)
    {
        return 0u;
    }

    const uint32_t normalizedAlignment = normalizeGuestHeapAlignment(alignment);
    if (size > (std::numeric_limits<uint32_t>::max() - (kGuestHeapDefaultAlignment - 1u)))
    {
        return 0u;
    }

    const uint32_t allocSize = alignGuestHeapValue(size, kGuestHeapDefaultAlignment);
    if (allocSize == 0u)
    {
        return 0u;
    }

    for (size_t i = 0; i < m_guestHeapBlocks.size(); ++i)
    {
        const GuestHeapBlock block = m_guestHeapBlocks[i];
        if (!block.free)
        {
            continue;
        }

        const uint64_t blockStart = block.addr;
        const uint64_t blockEnd = blockStart + static_cast<uint64_t>(block.size);
        const uint32_t alignedAddr = alignGuestHeapValue(block.addr, normalizedAlignment);
        if (alignedAddr < block.addr)
        {
            continue;
        }

        const uint64_t alignedStart = alignedAddr;
        if (alignedStart > blockEnd)
        {
            continue;
        }

        const uint64_t allocEnd = alignedStart + static_cast<uint64_t>(allocSize);
        if (allocEnd > blockEnd)
        {
            continue;
        }

        const uint32_t prefixSize = static_cast<uint32_t>(alignedStart - blockStart);
        const uint32_t suffixSize = static_cast<uint32_t>(blockEnd - allocEnd);

        std::vector<GuestHeapBlock> replacement;
        replacement.reserve(3);
        if (prefixSize > 0u)
        {
            replacement.push_back({block.addr, prefixSize, true});
        }
        replacement.push_back({alignedAddr, allocSize, false});
        if (suffixSize > 0u)
        {
            replacement.push_back({static_cast<uint32_t>(allocEnd), suffixSize, true});
        }

        m_guestHeapBlocks.erase(m_guestHeapBlocks.begin() + static_cast<std::ptrdiff_t>(i));
        m_guestHeapBlocks.insert(m_guestHeapBlocks.begin() + static_cast<std::ptrdiff_t>(i),
                                 replacement.begin(),
                                 replacement.end());

        m_guestHeapEnd = std::max(m_guestHeapEnd, static_cast<uint32_t>(allocEnd));
        return alignedAddr;
    }

    return 0u;
}

void PS2Runtime::coalesceGuestHeapLocked()
{
    if (m_guestHeapBlocks.empty())
    {
        return;
    }

    size_t i = 1;
    while (i < m_guestHeapBlocks.size())
    {
        GuestHeapBlock &prev = m_guestHeapBlocks[i - 1];
        GuestHeapBlock &curr = m_guestHeapBlocks[i];
        const uint64_t prevEnd = static_cast<uint64_t>(prev.addr) + static_cast<uint64_t>(prev.size);
        if (prev.free && curr.free && prevEnd == curr.addr)
        {
            prev.size += curr.size;
            m_guestHeapBlocks.erase(m_guestHeapBlocks.begin() + static_cast<std::ptrdiff_t>(i));
            continue;
        }
        ++i;
    }
}

void PS2Runtime::freeGuestBlockLocked(uint32_t guestAddr)
{
    const int32_t index = findGuestHeapBlockIndexLocked(guestAddr);
    if (index < 0)
    {
        return;
    }

    m_guestHeapBlocks[static_cast<size_t>(index)].free = true;
    coalesceGuestHeapLocked();
}

void PS2Runtime::configureGuestHeap(uint32_t guestBase, uint32_t guestLimit)
{
    std::lock_guard<std::mutex> lock(m_guestHeapMutex);
    uint32_t normalizedBase = alignGuestHeapValue(clampGuestHeapBase(guestBase), kGuestHeapDefaultAlignment);
    if (normalizedBase == 0u)
    {
        normalizedBase = (m_guestHeapSuggestedBase != 0u) ? m_guestHeapSuggestedBase : kGuestHeapDefaultBase;
    }
    m_guestHeapSuggestedBase = normalizedBase;
    resetGuestHeapLocked(normalizedBase, guestLimit);
}

uint32_t PS2Runtime::guestMalloc(uint32_t size, uint32_t alignment)
{
    std::lock_guard<std::mutex> lock(m_guestHeapMutex);
    ensureGuestHeapInitializedLocked();
    return allocateGuestBlockLocked(size, alignment);
}

uint32_t PS2Runtime::guestCalloc(uint32_t count, uint32_t size, uint32_t alignment)
{
    if (count == 0u || size == 0u)
    {
        return 0u;
    }
    if (count > (std::numeric_limits<uint32_t>::max() / size))
    {
        return 0u;
    }

    const uint32_t totalSize = count * size;
    const uint32_t guestAddr = guestMalloc(totalSize, alignment);
    if (guestAddr != 0u)
    {
        uint8_t *rdram = m_memory.getRDRAM();
        if (rdram)
        {
            uint32_t physAddr = guestAddr & PS2_RAM_MASK;
            if (physAddr + totalSize <= PS2_RAM_SIZE)
                std::memset(rdram + physAddr, 0, totalSize);
        }
    }

    return guestAddr;
}

uint32_t PS2Runtime::guestRealloc(uint32_t guestAddr, uint32_t newSize, uint32_t alignment)
{
    if (guestAddr == 0u)
    {
        return guestMalloc(newSize, alignment);
    }
    if (newSize == 0u)
    {
        guestFree(guestAddr);
        return 0u;
    }

    if (newSize > (std::numeric_limits<uint32_t>::max() - (kGuestHeapDefaultAlignment - 1u)))
    {
        return 0u;
    }

    const uint32_t normalizedAlignment = normalizeGuestHeapAlignment(alignment);
    const uint32_t requestedSize = alignGuestHeapValue(newSize, kGuestHeapDefaultAlignment);

    std::lock_guard<std::mutex> lock(m_guestHeapMutex);
    ensureGuestHeapInitializedLocked();

    const int32_t index = findGuestHeapBlockIndexLocked(guestAddr);
    if (index < 0)
    {
        return 0u;
    }

    const size_t blockIndex = static_cast<size_t>(index);
    const uint32_t oldAddr = m_guestHeapBlocks[blockIndex].addr;
    const uint32_t oldSize = m_guestHeapBlocks[blockIndex].size;

    if (requestedSize <= oldSize)
    {
        if (requestedSize < oldSize)
        {
            const uint32_t tailAddr = oldAddr + requestedSize;
            const uint32_t tailSize = oldSize - requestedSize;
            m_guestHeapBlocks[blockIndex].size = requestedSize;
            m_guestHeapBlocks.insert(m_guestHeapBlocks.begin() + static_cast<std::ptrdiff_t>(blockIndex + 1u),
                                     GuestHeapBlock{tailAddr, tailSize, true});
            coalesceGuestHeapLocked();
        }
        return oldAddr;
    }

    if (blockIndex + 1u < m_guestHeapBlocks.size())
    {
        GuestHeapBlock &next = m_guestHeapBlocks[blockIndex + 1u];
        const uint64_t blockEnd = static_cast<uint64_t>(m_guestHeapBlocks[blockIndex].addr) +
                                  static_cast<uint64_t>(m_guestHeapBlocks[blockIndex].size);
        if (next.free && blockEnd == next.addr)
        {
            const uint64_t combined = static_cast<uint64_t>(m_guestHeapBlocks[blockIndex].size) +
                                      static_cast<uint64_t>(next.size);
            if (combined >= requestedSize)
            {
                const uint32_t extraNeeded = requestedSize - m_guestHeapBlocks[blockIndex].size;
                m_guestHeapBlocks[blockIndex].size = requestedSize;
                if (next.size == extraNeeded)
                {
                    m_guestHeapBlocks.erase(m_guestHeapBlocks.begin() + static_cast<std::ptrdiff_t>(blockIndex + 1u));
                }
                else
                {
                    next.addr += extraNeeded;
                    next.size -= extraNeeded;
                }
                m_guestHeapEnd = std::max(m_guestHeapEnd, oldAddr + requestedSize);
                return oldAddr;
            }
        }
    }

    const uint32_t newAddr = allocateGuestBlockLocked(newSize, normalizedAlignment);
    if (newAddr == 0u)
    {
        return 0u;
    }

    uint8_t *rdram = m_memory.getRDRAM();
    if (rdram)
    {
        const uint32_t copyBytes = std::min(oldSize, newSize);
        uint32_t dstPhys = newAddr & PS2_RAM_MASK;
        uint32_t srcPhys = oldAddr & PS2_RAM_MASK;
        if (dstPhys + copyBytes <= PS2_RAM_SIZE && srcPhys + copyBytes <= PS2_RAM_SIZE)
            std::memmove(rdram + dstPhys, rdram + srcPhys, copyBytes);
    }

    freeGuestBlockLocked(oldAddr);
    return newAddr;
}

void PS2Runtime::guestFree(uint32_t guestAddr)
{
    if (guestAddr == 0u)
    {
        return;
    }

    std::lock_guard<std::mutex> lock(m_guestHeapMutex);
    ensureGuestHeapInitializedLocked();
    freeGuestBlockLocked(guestAddr);
}

uint32_t PS2Runtime::guestHeapBase() const
{
    std::lock_guard<std::mutex> lock(m_guestHeapMutex);
    return m_guestHeapConfigured ? m_guestHeapBase : m_guestHeapSuggestedBase;
}

uint32_t PS2Runtime::guestHeapEnd() const
{
    std::lock_guard<std::mutex> lock(m_guestHeapMutex);
    return m_guestHeapConfigured ? m_guestHeapEnd : m_guestHeapSuggestedBase;
}

uint32_t PS2Runtime::guestHeapLimit() const
{
    std::lock_guard<std::mutex> lock(m_guestHeapMutex);
    return m_guestHeapConfigured ? m_guestHeapLimit : m_guestHeapSuggestedBase;
}

uint32_t PS2Runtime::reserveAsyncCallbackStack(uint32_t size, uint32_t alignment)
{
    if (size == 0u)
    {
        return 0u;
    }

    const uint32_t normalizedAlignment = normalizeGuestHeapAlignment(alignment);
    const uint32_t allocSize = alignGuestHeapValue(size, kGuestHeapDefaultAlignment);
    if (allocSize == 0u)
    {
        return 0u;
    }

    std::lock_guard<std::mutex> lock(m_asyncCallbackStackMutex);
    uint32_t top = m_asyncCallbackStackTop;
    if (top > PS2_RAM_SIZE)
    {
        top = PS2_RAM_SIZE;
    }
    top &= ~(kGuestHeapDefaultAlignment - 1u);

    if (top <= allocSize)
    {
        return 0u;
    }

    uint32_t base = top - allocSize;
    base &= ~(normalizedAlignment - 1u);
    if (base < m_asyncCallbackStackFloor || base >= top)
    {
        return 0u;
    }

    m_asyncCallbackStackTop = base;
    return top - 0x10u;
}

namespace
{
    inline uint8_t *resolveFastScratchOrRdramPtr(PS2Memory &memory,
                                                 uint8_t *rdram,
                                                 uint32_t vaddr,
                                                 uint32_t alignMask,
                                                 bool allowLowRdram) noexcept
    {
        if ((vaddr & alignMask) != 0u)
            return nullptr;
        if ((vaddr & 0x7FFFC000u) == 0x70000000u)
        {
            uint8_t *sp = memory.getScratchpad();
            return sp ? (sp + (vaddr & 0x3FFFu)) : nullptr;
        }
        // RDRAM & direct aliases: [0,32M), [20M,22M), [30M,32M), [80M,82M), [A0M,A2M)
        if ((vaddr & 0x0E000000u) == 0u)
        {
            const uint32_t nibble = vaddr >> 28u;
            const uint32_t nibbleMask = allowLowRdram ? 0x050Du : 0x050Cu;
            if (((nibbleMask >> nibble) & 1u) != 0u)
            {
                uint8_t *base = rdram ? rdram : memory.getRDRAM();
                return base ? (base + (vaddr & 0x01FFFFFFu)) : nullptr;
            }
        }
        return nullptr;
    }
}

uint8_t PS2Runtime::Load8(uint8_t *rdram, R5900Context *ctx, uint32_t vaddr)
{
    if (const uint8_t *p = resolveFastScratchOrRdramPtr(m_memory, rdram, vaddr, 0u, true))
        return *p;
    PS2_TRACY_ZONE_N("LoadSpecial");
    try
    {
        return m_memory.read8(vaddr);
    }
    catch (const std::exception &)
    {
        SignalException(ctx, EXCEPTION_ADDRESS_ERROR_LOAD);
        return 0;
    }
}

uint16_t PS2Runtime::Load16(uint8_t *rdram, R5900Context *ctx, uint32_t vaddr)
{
    if (const uint8_t *p = resolveFastScratchOrRdramPtr(m_memory, rdram, vaddr, 1u, true))
    {
        uint16_t v;
        std::memcpy(&v, p, sizeof(v));
        return v;
    }
    PS2_TRACY_ZONE_N("LoadSpecial");
    try
    {
        return m_memory.read16(vaddr);
    }
    catch (const std::exception &)
    {
        SignalException(ctx, EXCEPTION_ADDRESS_ERROR_LOAD);
        return 0;
    }
}

uint32_t PS2Runtime::Load32(uint8_t *rdram, R5900Context *ctx, uint32_t vaddr)
{
    if (const uint8_t *p = resolveFastScratchOrRdramPtr(m_memory, rdram, vaddr, 3u, true))
    {
        uint32_t v;
        std::memcpy(&v, p, sizeof(v));
        return v;
    }
    PS2_TRACY_ZONE_N("LoadSpecial");
    try
    {
        return m_memory.read32(vaddr);
    }
    catch (const std::exception &)
    {
        SignalException(ctx, EXCEPTION_ADDRESS_ERROR_LOAD);
        return 0;
    }
}

uint64_t PS2Runtime::Load64(uint8_t *rdram, R5900Context *ctx, uint32_t vaddr)
{
    if (const uint8_t *p = resolveFastScratchOrRdramPtr(m_memory, rdram, vaddr, 7u, true))
    {
        uint64_t v;
        std::memcpy(&v, p, sizeof(v));
        return v;
    }
    PS2_TRACY_ZONE_N("LoadSpecial");
    try
    {
        return m_memory.read64(vaddr);
    }
    catch (const std::exception &)
    {
        SignalException(ctx, EXCEPTION_ADDRESS_ERROR_LOAD);
        return 0;
    }
}

__m128i PS2Runtime::Load128(uint8_t *rdram, R5900Context *ctx, uint32_t vaddr)
{
    if (const uint8_t *p = resolveFastScratchOrRdramPtr(m_memory, rdram, vaddr, 15u, true))
        return _mm_loadu_si128(reinterpret_cast<const __m128i *>(p));
    PS2_TRACY_ZONE_N("LoadSpecial");
    try
    {
        return m_memory.read128(vaddr);
    }
    catch (const std::exception &)
    {
        SignalException(ctx, EXCEPTION_ADDRESS_ERROR_LOAD);
        return _mm_setzero_si128();
    }
}

void PS2Runtime::Store8(uint8_t *rdram, R5900Context *ctx, uint32_t vaddr, uint8_t value)
{
    if (uint8_t *p = resolveFastScratchOrRdramPtr(m_memory, rdram, vaddr, 0u, true))
    {
        *p = value;
        return;
    }
    PS2_TRACY_ZONE_N("StoreSpecial");
    ps2TraceGuestWrite(rdram, vaddr, 1u, value, 0u, "WRITE8", ctx);
    try
    {
        m_memory.write8(vaddr, value);
    }
    catch (const std::exception &)
    {
        SignalException(ctx, EXCEPTION_ADDRESS_ERROR_STORE);
    }
}

void PS2Runtime::Store16(uint8_t *rdram, R5900Context *ctx, uint32_t vaddr, uint16_t value)
{
    if (uint8_t *p = resolveFastScratchOrRdramPtr(m_memory, rdram, vaddr, 1u, true))
    {
        std::memcpy(p, &value, sizeof(value));
        return;
    }
    PS2_TRACY_ZONE_N("StoreSpecial");
    ps2TraceGuestWrite(rdram, vaddr, 2u, value, 0u, "WRITE16", ctx);
    try
    {
        m_memory.write16(vaddr, value);
    }
    catch (const std::exception &)
    {
        SignalException(ctx, EXCEPTION_ADDRESS_ERROR_STORE);
    }
}

void PS2Runtime::Store32(uint8_t *rdram, R5900Context *ctx, uint32_t vaddr, uint32_t value)
{
    if (uint8_t *p = resolveFastScratchOrRdramPtr(m_memory, rdram, vaddr, 3u, false))
    {
        std::memcpy(p, &value, sizeof(value));
        return;
    }
    if ((vaddr & 3u) == 0u)
    {
        const uint32_t phys = vaddr & 0x1FFFFFFFu;
        if (phys >= 0x10000000u && phys < 0x10010000u)
        {
            ps2TraceGuestWrite(rdram, vaddr, 4u, value, 0u, "WRITE32", ctx);
            m_memory.writeIORegister(phys, value);
            if (m_memory.hasCompletedDmacCauses())
                drainCompletedDmacHandlers(rdram);
            return;
        }
        if (phys >= 0x12000000u && phys < 0x12002000u)
        {
            ps2TraceGuestWrite(rdram, vaddr, 4u, value, 0u, "WRITE32", ctx);
            m_memory.write32(vaddr, value);
            return;
        }
    }
    PS2_TRACY_ZONE_N("StoreSpecial");
    ps2TraceGuestWrite(rdram, vaddr, 4u, value, 0u, "WRITE32", ctx);
    try
    {
        m_memory.write32(vaddr, value);
        if (m_memory.hasCompletedDmacCauses())
            drainCompletedDmacHandlers(rdram);
    }
    catch (const std::exception &)
    {
        SignalException(ctx, EXCEPTION_ADDRESS_ERROR_STORE);
    }
}

void PS2Runtime::Store64(uint8_t *rdram, R5900Context *ctx, uint32_t vaddr, uint64_t value)
{
    if (uint8_t *p = resolveFastScratchOrRdramPtr(m_memory, rdram, vaddr, 7u, false))
    {
        std::memcpy(p, &value, sizeof(value));
        return;
    }
    if ((vaddr & 7u) == 0u)
    {
        const uint32_t phys = vaddr & 0x1FFFFFFFu;
        if (phys >= 0x12000000u && phys < 0x12002000u)
        {
            ps2TraceGuestWrite(rdram, vaddr, 8u, value, 0u, "WRITE64", ctx);
            m_memory.write64(vaddr, value);
            return;
        }
        if (phys >= 0x10000000u && phys < 0x10010000u)
        {
            ps2TraceGuestWrite(rdram, vaddr, 8u, value, 0u, "WRITE64", ctx);
            m_memory.writeIORegister(phys, static_cast<uint32_t>(value));
            m_memory.writeIORegister(phys + 4u, static_cast<uint32_t>(value >> 32u));
            if (m_memory.hasCompletedDmacCauses())
                drainCompletedDmacHandlers(rdram);
            return;
        }
    }
    PS2_TRACY_ZONE_N("StoreSpecial");
    ps2TraceGuestWrite(rdram, vaddr, 8u, value, 0u, "WRITE64", ctx);
    try
    {
        m_memory.write64(vaddr, value);
    }
    catch (const std::exception &)
    {
        SignalException(ctx, EXCEPTION_ADDRESS_ERROR_STORE);
    }
}

void PS2Runtime::Store128(uint8_t *rdram, R5900Context *ctx, uint32_t vaddr, __m128i value)
{
    if (uint8_t *p = resolveFastScratchOrRdramPtr(m_memory, rdram, vaddr, 15u, false))
    {
        _mm_storeu_si128(reinterpret_cast<__m128i *>(p), value);
        return;
    }
    if ((vaddr & 15u) == 0u)
    {
        const uint32_t phys = vaddr & 0x1FFFFFFFu;
        if (phys == 0x10004000u || phys == 0x10005000u || phys == 0x10006000u)
        {
            m_memory.write128(vaddr, value);
            return;
        }
    }
    PS2_TRACY_ZONE_N("StoreSpecial");
    alignas(16) uint64_t _parts[2];
    _mm_storeu_si128(reinterpret_cast<__m128i *>(_parts), value);
    ps2TraceGuestWrite(rdram, vaddr, 16u, _parts[0], _parts[1], "WRITE128", ctx);
    try
    {
        m_memory.write128(vaddr, value);
    }
    catch (const std::exception &)
    {
        SignalException(ctx, EXCEPTION_ADDRESS_ERROR_STORE);
    }
}

void PS2Runtime::kickGifDmaChainFromMMIO(uint8_t *rdram,
                                         R5900Context *ctx,
                                         uint32_t dPcrValue,
                                         uint32_t dStatValue,
                                         uint32_t tadr,
                                         uint32_t chcr)
{
    constexpr uint32_t D_PCR = 0x1000E020u;
    constexpr uint32_t D_STAT = 0x1000E010u;
    constexpr uint32_t GIF_TADR = 0x1000A030u;
    constexpr uint32_t GIF_CHCR = 0x1000A000u;

    ps2TraceGuestWrite(rdram, D_PCR, 4u, dPcrValue, 0u, "WRITE32", ctx);
    m_memory.writeIORegister(D_PCR, dPcrValue);
    ps2TraceGuestWrite(rdram, D_STAT, 4u, dStatValue, 0u, "WRITE32", ctx);
    m_memory.writeIORegister(D_STAT, dStatValue);
    ps2TraceGuestWrite(rdram, GIF_TADR, 4u, tadr, 0u, "WRITE32", ctx);
    m_memory.writeIORegister(GIF_TADR, tadr);
    ps2TraceGuestWrite(rdram, GIF_CHCR, 4u, chcr, 0u, "WRITE32", ctx);
    if (m_memory.tryProcessNativeGifImageUploadChain(m_gs, tadr, chcr))
    {
        drainCompletedDmacHandlers(rdram);
        return;
    }
    if (m_memory.tryProcessNativeGifPackedChain(m_gs, tadr, chcr))
    {
        drainCompletedDmacHandlers(rdram);
        return;
    }
    m_memory.writeIORegister(GIF_CHCR, chcr);
    m_memory.processPendingTransfers();
    drainCompletedDmacHandlers(rdram);
}

void PS2Runtime::requestStop()
{
    m_stopRequested.store(true, std::memory_order_relaxed);
    msae_perf::setHostSyncActive(false);
    if (m_eeScheduler)
    {
        m_eeScheduler->requestStop();
    }
}

bool PS2Runtime::isStopRequested() const
{
    return m_stopRequested.load(std::memory_order_relaxed);
}

EeScheduler &PS2Runtime::eeScheduler()
{
    return *m_eeScheduler;
}

const EeScheduler &PS2Runtime::eeScheduler() const
{
    return *m_eeScheduler;
}

void PS2Runtime::postEeEvent(EeEvent event)
{
    m_eeScheduler->postEvent(event);
}

bool PS2Runtime::eeCheckpointDue(uint32_t cycles) noexcept
{
    return m_eeScheduler->checkpointDue(cycles);
}

[[noreturn]] void PS2Runtime::eeWaitVSyncTicks(uint32_t ticks, uint32_t resumePc)
{
    const uint64_t currentTick = m_eeScheduler->currentVSyncTick();
    const uint64_t waitTicks = std::max<uint64_t>(1u, ticks);
    m_eeScheduler->waitVSync(currentTick + waitTicks - 1u,
                             0,
                             [resumePc](R5900Context &context)
                             {
                                 context.pc = resumePc;
                             });
}

void PS2Runtime::addEeExitHandler(int threadId, uint32_t function, uint32_t argument)
{
    std::lock_guard lock(m_eeKernelStateMutex);
    m_eeExitHandlers[threadId].push_back({function, argument});
}

std::vector<PS2Runtime::EeExitHandlerRegistration> PS2Runtime::takeEeExitHandlers(int threadId)
{
    std::lock_guard lock(m_eeKernelStateMutex);
    auto it = m_eeExitHandlers.find(threadId);
    if (it == m_eeExitHandlers.end())
    {
        return {};
    }
    auto handlers = std::move(it->second);
    m_eeExitHandlers.erase(it);
    return handlers;
}

void PS2Runtime::removeEeExitHandlers(int threadId)
{
    std::lock_guard lock(m_eeKernelStateMutex);
    m_eeExitHandlers.erase(threadId);
}

bool PS2Runtime::findEeSyscallOverride(uint32_t syscallNumber, uint32_t &handler) const
{
    std::lock_guard lock(m_eeKernelStateMutex);
    const auto it = m_eeSyscallOverrides.find(syscallNumber);
    if (it == m_eeSyscallOverrides.end())
    {
        return false;
    }
    handler = it->second;
    return true;
}

void PS2Runtime::setEeSyscallOverride(uint8_t *rdram, uint32_t syscallNumber, uint32_t handler)
{
    constexpr uint32_t kTableBase = 0x80011F80u & 0x1FFFFFFFu;
    constexpr uint32_t kMirrorLimit = 0x00080000u;
    const int64_t offset = static_cast<int64_t>(static_cast<int32_t>(syscallNumber)) * 4;
    const int64_t address = static_cast<int64_t>(kTableBase) + offset;

    std::lock_guard lock(m_eeKernelStateMutex);
    if (handler == 0u)
    {
        m_eeSyscallOverrides.erase(syscallNumber);
    }
    else
    {
        m_eeSyscallOverrides[syscallNumber] = handler;
    }
    if (!rdram || address < 0 || address + 4 > kMirrorLimit)
    {
        return;
    }
    const uint32_t guestAddress = static_cast<uint32_t>(address);
    std::memcpy(rdram + guestAddress, &handler, sizeof(handler));
    if (handler == 0u)
    {
        m_eeSyscallMirrorAddresses.erase(guestAddress);
    }
    else
    {
        m_eeSyscallMirrorAddresses.insert(guestAddress);
    }
}

void PS2Runtime::initializeEeKernelState(uint8_t *rdram)
{
    if (!rdram)
    {
        return;
    }
    constexpr uint32_t kTableGuestBase = 0x80011F80u;
    constexpr uint32_t kTableBase = kTableGuestBase & 0x1FFFFFFFu;
    constexpr uint32_t kMirrorLimit = 0x00080000u;
    constexpr uint32_t kProbeBase = 0x000002F0u;

    std::lock_guard lock(m_eeKernelStateMutex);
    for (const uint32_t address : m_eeSyscallMirrorAddresses)
    {
        const uint32_t zero = 0u;
        std::memcpy(rdram + address, &zero, sizeof(zero));
    }
    m_eeSyscallMirrorAddresses.clear();
    const uint32_t high = kTableGuestBase >> 16;
    const uint32_t low = kTableGuestBase & 0xFFFFu;
    std::memcpy(rdram + kProbeBase, &high, sizeof(high));
    std::memcpy(rdram + kProbeBase + 8u, &low, sizeof(low));
    m_eeSyscallMirrorAddresses.insert(kProbeBase);
    m_eeSyscallMirrorAddresses.insert(kProbeBase + 8u);

    for (const auto &[syscallNumber, handler] : m_eeSyscallOverrides)
    {
        const int64_t offset = static_cast<int64_t>(static_cast<int32_t>(syscallNumber)) * 4;
        const int64_t address = static_cast<int64_t>(kTableBase) + offset;
        if (address < 0 || address + 4 > kMirrorLimit)
        {
            continue;
        }
        const uint32_t guestAddress = static_cast<uint32_t>(address);
        std::memcpy(rdram + guestAddress, &handler, sizeof(handler));
        m_eeSyscallMirrorAddresses.insert(guestAddress);
    }
}

void PS2Runtime::HandleIntegerOverflow(R5900Context *ctx)
{
    raiseCop0Exception(ctx, EXCEPTION_INTEGER_OVERFLOW);
}

void PS2Runtime::run()
{
    // Windows' default timer granularity is ~15.6 ms, a whole frame at 60 Hz. A
    // paced sleep that is supposed to end a couple of milliseconds before a
    // deadline instead overshoots it, and because a present also needs a fresh
    // guest frame the frame after it is lost too: measured 26-32 ms iterations and
    // 30-40 presents/s against a 60/s guest, versus 16.8 ms and 60/s when the wait
    // spins. A high-resolution waitable timer sleeps accurately without burning a
    // core, so only the short spin tail stays.
    const auto waitUntil = [](std::chrono::steady_clock::time_point deadline)
    {
        const auto remaining = deadline - std::chrono::steady_clock::now();
        if (remaining <= std::chrono::nanoseconds::zero())
        {
            return;
        }
        if (remaining <= std::chrono::microseconds(1000))
        {
            // Sub-millisecond waits cannot be slept. Whatever the timer resolution
            // turns out to be, a request this short can resolve to the platform tick
            // (~15.6 ms by default, a whole frame), and this wait guards the guest
            // tick -- overshooting it costs an entire guest frame, which is exactly
            // the half-rate present problem this pacer just had.
            while (std::chrono::steady_clock::now() < deadline)
            {
#if defined(_MSC_VER) || defined(__SSE2__) || defined(__x86_64__)
                _mm_pause();
#else
                std::this_thread::yield();
#endif
            }
            return;
        }
#if defined(_WIN32)
        static void *timer = []() -> void *
        {
            void *handle = CreateWaitableTimerExW(nullptr, nullptr,
                                                  kHighResolutionTimer,
                                                  kTimerAllAccess);
            if (handle == nullptr)
            {
                handle = CreateWaitableTimerW(nullptr, 0, nullptr);
            }
            return handle;
        }();
        if (timer != nullptr)
        {
            // Relative due time in 100 ns units; negative means "from now".
            const auto hundredNs =
                std::chrono::duration_cast<std::chrono::nanoseconds>(remaining).count() / 100;
            long long due = hundredNs > 0 ? -hundredNs : -1;
            if (SetWaitableTimer(timer, &due, 0, nullptr, nullptr, 0))
            {
                WaitForSingleObject(timer, kInfiniteWait);
                return;
            }
        }
#endif
        std::this_thread::sleep_until(deadline);
    };

    m_stopRequested.store(false, std::memory_order_relaxed);
    ps2_stubs::resetSifState();
    resetIop();
    ps2_stubs::resetAudioStubState();
    ps2_stubs::resetMpegStubState();
    initializeEeKernelState(m_memory.getRDRAM());
    m_cpuContext.r[4] = _mm_setzero_si128();
    m_cpuContext.r[5] = _mm_setzero_si128();
    m_cpuContext.r[29] = _mm_set_epi64x(0, static_cast<int64_t>(PS2_RAM_SIZE - 0x10u));
    m_debugPc.store(m_cpuContext.pc, std::memory_order_relaxed);
    m_debugRa.store(static_cast<uint32_t>(_mm_extract_epi32(m_cpuContext.r[31], 0)), std::memory_order_relaxed);
    m_debugSp.store(static_cast<uint32_t>(_mm_extract_epi32(m_cpuContext.r[29], 0)), std::memory_order_relaxed);
    m_debugGp.store(static_cast<uint32_t>(_mm_extract_epi32(m_cpuContext.r[28], 0)), std::memory_order_relaxed);

    RUNTIME_LOG("Starting execution at address 0x" << std::hex << m_cpuContext.pc << std::dec);

    ps2_pad_host::init();

    // A blank image to use as a framebuffer
    Image blank = GenImageColor(FB_WIDTH, FB_HEIGHT, BLANK);
    Texture2D frameTex = LoadTextureFromImage(blank);
    UnloadImage(blank);

    std::atomic<bool> gameThreadFinished{false};

    std::thread gameThread([&]()
                           {
        ThreadNaming::SetCurrentThreadName("GameThread");
        PS2_TRACY_SET_THREAD_NAME("GameThread");
#ifdef _WIN32
        ps2SetGameThreadWin32Id(static_cast<uint32_t>(GetCurrentThreadId()));
#endif
        try
        {
            m_eeScheduler->reset(m_memory.getRDRAM(), m_cpuContext);
            m_eeScheduler->run();
            uint32_t pc = m_debugPc.load(std::memory_order_relaxed);
            RUNTIME_LOG("Game thread returned. PC=0x" << std::hex << pc
                      << " RA=0x" << static_cast<uint32_t>(_mm_extract_epi32(m_cpuContext.r[31], 0)) << std::dec << std::endl);
        }
        catch (const std::exception &e)
        {
            std::cerr << "Error during program execution: " << e.what() << std::endl;
        }
        catch (...)
        {
            std::cerr << "Error during program execution: unknown exception" << std::endl;
        }
        gameThreadFinished.store(true, std::memory_order_release); });

    // Input is sampled on its own thread. The guest reads the pad on its own
    // schedule -- up to 120 Hz in 3-D -- so polling it once per present quantised
    // every press to the present rate and could hold a change back by a whole
    // frame or more. 2 ms sampling puts the error well under one guest frame.
    // poll() takes its own mutex and drives SDL/XInput directly, so it touches no
    // raylib state from here.
    std::atomic<bool> padPollStop{false};
    std::thread padPollThread([&padPollStop]()
                              {
        ThreadNaming::SetCurrentThreadName("PadPoll");
        auto next = std::chrono::steady_clock::now();
        while (!padPollStop.load(std::memory_order_relaxed))
        {
            ps2_pad_host::poll();
            next += std::chrono::milliseconds(2);
            const auto now = std::chrono::steady_clock::now();
            if (next <= now)
            {
                // Overslept (timer granularity or a slow poll): re-anchor rather
                // than catching up with a burst of back-to-back polls.
                next = now + std::chrono::milliseconds(2);
            }
            std::this_thread::sleep_until(next);
        } });

    msae_perf::setHostSyncActive(true);
    uint64_t tick = 0;
    while (!isStopRequested() && !gameThreadFinished.load(std::memory_order_acquire))
    {
        const auto tIter0 = std::chrono::steady_clock::now();
        PS2_IF_AGRESSIVE_LOGS({
            tick++;
            if ((tick % 120) == 0)
            {
                uint64_t curDma = m_memory.dmaStartCount();
                uint64_t curGif = m_memory.gifCopyCount();
                uint64_t curGs = m_memory.gsWriteCount();
                uint64_t curVif = m_memory.vifWriteCount();
                const GSRegisters &gs = m_memory.gs();
                const uint32_t dbgPc = m_debugPc.load(std::memory_order_relaxed);
                const uint32_t dbgRa = m_debugRa.load(std::memory_order_relaxed);
                const uint32_t dbgSp = m_debugSp.load(std::memory_order_relaxed);
                const uint32_t dbgGp = m_debugGp.load(std::memory_order_relaxed);
                const auto eeSnapshot = m_eeScheduler->snapshot();

                RUNTIME_LOG("[run:tick] tick=" << tick
                                               << " pc=0x" << std::hex << dbgPc
                                               << " ra=0x" << dbgRa
                                               << " sp=0x" << dbgSp
                                               << " gp=0x" << dbgGp
                                               << " dispfb1=0x" << gs.dispfb1
                                               << " display1=0x" << gs.display1
                                               << std::dec
                                               << " activeThreads=" << eeSnapshot.threads.size()
                                               << " dma=" << curDma
                                               << " gif=" << curGif
                                               << " gsw=" << curGs
                                               << " vif=" << curVif
                                               << std::endl);

                static bool stackDumped = false;
                if (!stackDumped && dbgPc == 0x249C8Cu && dbgSp != 0u)
                {
                    stackDumped = true;
                    const uint8_t *rdram = m_memory.getRDRAM();
                    std::cerr << "[stack] pc=0x" << std::hex << dbgPc
                              << " ra=0x" << dbgRa
                              << " sp=0x" << dbgSp << std::dec << std::endl;
                    for (uint32_t off = 0; off < 0x200u; off += 4u)
                    {
                        const uint32_t value = *reinterpret_cast<const uint32_t *>(
                            rdram + ((dbgSp + off) & PS2_RAM_MASK));
                        if (value >= 0x100000u && value < 0x32CA9Cu)
                        {
                            std::cerr << "[stack]   sp+" << std::hex << off
                                      << " = 0x" << value << std::dec << std::endl;
                        }
                    }
                }

            }
        });
        uint32_t presentWidth = FB_WIDTH;
        uint32_t presentHeight = DEFAULT_DISPLAY_HEIGHT;
        bool rdocCapturing = false;
#if defined(MSAE_HAS_RENDERDOC)
        static const char *const s_rdocSecEnv = std::getenv("MSAE_RDOC_CAPTURE_SEC");
        static const double s_rdocCaptureSec = s_rdocSecEnv ? std::atof(s_rdocSecEnv) : -1.0;
        static const auto s_rdocStartTime = std::chrono::steady_clock::now();
        static bool s_rdocCaptured = false;
        static RENDERDOC_API_1_1_2 *s_rdocApi = nullptr;
        if (!s_rdocCaptured && s_rdocCaptureSec >= 0.0)
        {
            const double elapsedSec = std::chrono::duration<double>(std::chrono::steady_clock::now() - s_rdocStartTime).count();
            if (elapsedSec >= s_rdocCaptureSec)
            {
                s_rdocCaptured = true;
                if (!s_rdocApi)
                {
                    if (void *mod = GetModuleHandleA("renderdoc.dll"))
                    {
                        auto getApi = reinterpret_cast<pRENDERDOC_GetAPI>(GetProcAddress(mod, "RENDERDOC_GetAPI"));
                        if (getApi)
                            getApi(eRENDERDOC_API_Version_1_1_2, reinterpret_cast<void **>(&s_rdocApi));
                    }
                }
                if (s_rdocApi)
                {
                    s_rdocApi->StartFrameCapture(nullptr, nullptr);
                    rdocCapturing = true;
                }
            }
        }
#endif
        // ---- auto-frameskip decision -------------------------------------
        // The guest simulates on its own thread and is anchored to wall-clock
        // cycles, so dropping a host draw/present here never changes game speed:
        // VBlanks and EE cycles keep advancing while the render thread simply
        // flushes less often. Queued GS packets stay in the raw-GIF ring and are
        // executed by the next presented frame, so no GS state is discarded and
        // guest readback (CSR/privileged registers) is untouched.
        const bool useDirectGlPresent = m_gs.supportsDirectHostPresentation();
        static auto s_nextPresent = std::chrono::steady_clock::now();
        static uint32_t s_consecutiveSkips = 0;
        // Guest tick captured at the last present; the pacer holds an iteration
        // back until this changes, so no guest frame is shown twice and none is
        // skipped while the host has headroom.
        static uint64_t s_tickAtLastPresent = 0;
        static std::chrono::steady_clock::time_point s_lastPresentTime =
            std::chrono::steady_clock::now();
        bool skipPresent = false;
        {
            static const bool s_autoFrameskip = ps2_frame_pacing::autoFrameskipEnabled() &&
                                                ps2_frame_pacing::hostFramePeriodNanoseconds() > 0;
            static const auto s_skipBudget =
                std::chrono::nanoseconds(ps2_frame_pacing::hostFramePeriodNanoseconds());
            if (s_autoFrameskip && s_consecutiveSkips < static_cast<uint32_t>(ps2_frame_pacing::maxConsecutiveFrameskip()))
            {
                const auto slack = std::chrono::steady_clock::now() - s_nextPresent;
                // Behind by more than a quarter of a frame: this iteration cannot
                // afford the draw + swap, so drop it instead of stretching the frame.
                if (slack > s_skipBudget / 4)
                {
                    skipPresent = true;
                }
            }
        }

        if (skipPresent)
        {
            ++s_consecutiveSkips;
            msae_perf::g_frameskipCount.fetch_add(1u, std::memory_order_relaxed);
        }
        else
        {
            s_consecutiveSkips = 0;
            msae_perf::g_renderedFrameCount.fetch_add(1u, std::memory_order_relaxed);
        }

        if (!skipPresent)
        {
            const uint64_t presentedTick = msae_perf::guestFrameTick();
            const bool isNewGuestFrame = (presentedTick != s_tickAtLastPresent);
            if (presentedTick == s_tickAtLastPresent)
            {
                msae_perf::g_dupPresentCount.fetch_add(1u, std::memory_order_relaxed);
            }
            else if (presentedTick > s_tickAtLastPresent + 1u)
            {
                msae_perf::g_droppedGuestFrameCount.fetch_add(
                    presentedTick - s_tickAtLastPresent - 1u, std::memory_order_relaxed);
            }
            const auto tPresent0 = std::chrono::steady_clock::now();
            if (!useDirectGlPresent)
            {
                UploadFrame(frameTex, this, presentWidth, presentHeight);
                msae_perf::g_presentUploadNs.fetch_add(msae_perf::nsSince(tPresent0),
                                                       std::memory_order_relaxed);
                msae_perf::noteHostPresentLatch(presentedTick);
            }

            {
                PS2_TRACY_ZONE_N("HostPresent");
                BeginDrawing();
                if (useDirectGlPresent)
                {
                    static bool s_namedRenderThread = false;
                    if (!s_namedRenderThread)
                    {
                        PS2_TRACY_SET_THREAD_NAME("RenderThread");
                        s_namedRenderThread = true;
                    }
                }
                ClearBackground(BLACK);
                ps2_mouse_host::setHostLogicalSize(
                    static_cast<float>(std::max(1, GetScreenWidth())),
                    static_cast<float>(std::max(1, GetScreenHeight())));
                if (useDirectGlPresent)
                {
                    rlDrawRenderBatchActive();
                    const auto tDirect = std::chrono::steady_clock::now();
                    m_gs.renderDirectHostPresentation(GetRenderWidth(), GetRenderHeight());
                    msae_perf::g_presentDirectNs.fetch_add(msae_perf::nsSince(tDirect),
                                                           std::memory_order_relaxed);
                    msae_perf::noteHostPresentLatch(presentedTick);
                }
                else
                {
                    const float srcWidth = static_cast<float>(std::max<uint32_t>(1u, presentWidth));
                    const float srcHeight = static_cast<float>(std::max<uint32_t>(1u, presentHeight));
                    const float screenWidth = static_cast<float>(GetScreenWidth());
#if !defined(PS2X_RUNTIME_HEADLESS) && !defined(PLATFORM_VITA)
                    const float screenHeight = static_cast<float>(std::max(1, GetScreenHeight() - g_hostDisplay.borderlessExtraH));
#else
                    const float screenHeight = static_cast<float>(GetScreenHeight());
#endif
                    // PS2 framebuffers (e.g. 512x512 PAL or 512x448 NTSC) are non-square pixel
                    // buffers stretched by the GS DISPLAY circuit to the target aspect (16:9 default, 4:3/21:9/32:9/auto via MSAE_ASPECT).
                    static const float kConfiguredAspect = []() -> float
                    {
                        if (const char *env = std::getenv("MSAE_ASPECT"))
                        {
                            if (std::strcmp(env, "auto") == 0)
                                return 0.0f;
                            if (env[0] != '\0')
                            {
                                char *end = nullptr;
                                const float w = std::strtof(env, &end);
                                if (end != env && w > 0.0f)
                                {
                                    float ratio = w;
                                    if (*end == ':')
                                    {
                                        char *endH = nullptr;
                                        const float h = std::strtof(end + 1, &endH);
                                        if (endH != end + 1 && h > 0.0f)
                                            ratio = w / h;
                                    }
                                    return std::max(1.0f, std::min(4.0f, ratio));
                                }
                            }
                        }
                        return 16.0f / 9.0f;
                    }();
                    const float targetAspect = (kConfiguredAspect > 0.0f)
                                                   ? kConfiguredAspect
                                                   : (screenWidth / std::max(1.0f, screenHeight));
                    float dstWidth = screenWidth;
                    float dstHeight = screenWidth / targetAspect;
                    if (dstHeight > screenHeight)
                    {
                        dstHeight = screenHeight;
                        dstWidth = screenHeight * targetAspect;
                    }
                    const Rectangle srcRect{0.0f, 0.0f, srcWidth, srcHeight};
                    const Rectangle dstRect{
                        (screenWidth - dstWidth) * 0.5f,
                        (screenHeight - dstHeight) * 0.5f,
                        dstWidth,
                        dstHeight};
                    ps2_mouse_host::setActiveDisplayAspect(dstWidth / std::max(1.0f, dstHeight));
                    ps2_mouse_host::setPresentViewport(dstRect.x, dstRect.y, dstRect.width, dstRect.height, srcWidth, srcHeight);
                    DrawTexturePro(frameTex, srcRect, dstRect, Vector2{0.0f, 0.0f}, 0.0f, WHITE);
                }
                if (m_debugUiInitialized && m_debugUiDrawCallback)
                {
                    m_debugUiDrawCallback(*this, m_debugUiUserData);
                }
                if (isShowFpsMeterEnabled())
                {
                    static auto s_fpsWinStart = std::chrono::steady_clock::now();
                    static uint32_t s_fpsWinFrames = 0u;
                    static double s_displayedFps = 0.0;
                    static bool s_hasFpsSample = false;

                    if (isNewGuestFrame)
                        ++s_fpsWinFrames;
                    const auto fpsNow = std::chrono::steady_clock::now();
                    const double elapsedSec = std::chrono::duration<double>(fpsNow - s_fpsWinStart).count();
                    if (elapsedSec >= 0.25)
                    {
                        const double instantFps = static_cast<double>(s_fpsWinFrames) / elapsedSec;
                        s_displayedFps = s_hasFpsSample ? (s_displayedFps * 0.35 + instantFps * 0.65) : instantFps;
                        s_hasFpsSample = true;
                        s_fpsWinFrames = 0u;
                        s_fpsWinStart = fpsNow;
                    }

                    if (s_hasFpsSample || s_fpsWinFrames > 0u)
                    {
                        const double fpsToDraw = s_hasFpsSample
                            ? s_displayedFps
                            : (elapsedSec > 0.001 ? static_cast<double>(s_fpsWinFrames) / elapsedSec : 0.0);
                        char fpsBuf[32]{};
                        std::snprintf(fpsBuf, sizeof(fpsBuf), "%.0f FPS", std::round(fpsToDraw));
                        constexpr int kFontSize = 20;
                        const int textW = MeasureText(fpsBuf, kFontSize);
                        const Rectangle pillRect{12.0f, 10.0f, static_cast<float>(textW + 18), 30.0f};
                        DrawRectangleRounded(pillRect, 0.32f, 6, Color{8, 12, 18, 180});
                        DrawRectangleRoundedLinesEx(pillRect, 0.32f, 6, 1.0f, Color{0, 255, 0, 96});
                        DrawText(fpsBuf, 22, 16, kFontSize, Color{0, 0, 0, 230});
                        DrawText(fpsBuf, 21, 15, kFontSize, Color{0, 255, 0, 255});
                    }
                }
                const auto tSwap = std::chrono::steady_clock::now();
                EndDrawing();
                msae_perf::g_presentSwapNs.fetch_add(msae_perf::nsSince(tSwap),
                                                     std::memory_order_relaxed);
            }
            msae_perf::g_presentTotalNs.fetch_add(msae_perf::nsSince(tPresent0),
                                                  std::memory_order_relaxed);
            s_tickAtLastPresent = presentedTick;
            s_lastPresentTime = tPresent0;
        }
#if defined(MSAE_HAS_RENDERDOC)
        if (rdocCapturing && s_rdocApi)
        {
            const uint32_t ok = s_rdocApi->EndFrameCapture(nullptr, nullptr);
            std::fprintf(stderr, "[rdoc] captured in-race frame ok=%u\n", ok);
            std::fflush(stderr);
        }
#endif
        msae_perf::g_iterBusyNs.fetch_add(msae_perf::nsSince(tIter0), std::memory_order_relaxed);
        // Host frame pacer. The deadline is cap-derived and anchored to the last
        // present, and the wait also requires a fresh guest frame, so the host never
        // draws a frame the guest has not finished. The wait is hybrid: sleep off
        // the bulk (raylib already raised the Windows timer to 1 ms in InitTimer)
        // and spin the last 2 ms, which keeps present jitter under a millisecond. A
        // present rate of 0 means uncapped: no wait at all.
        {
            int64_t periodNs = ps2_frame_pacing::hostFramePeriodNanoseconds();
            std::chrono::nanoseconds vsyncLead{0};
            if (isVsyncEnabled() && periodNs > 0)
            {
                const int monRefresh = GetMonitorRefreshRate(GetCurrentMonitor());
                const int64_t capHz = 1000000000LL / periodNs;
                if (monRefresh > 0)
                {
                    if (capHz >= static_cast<int64_t>(monRefresh - 1))
                    {
                        periodNs = 0;
                    }
                    else
                    {
                        // When VSync is active at a lower cap (e.g. 30/60 Hz on a
                        // 60/120/144 Hz display), EndDrawing() already blocks until
                        // the next hardware vblank. Release the software pacer half
                        // a monitor refresh early so SwapBuffers() latches cleanly
                        // on the target vblank instead of missing it and stacking a
                        // full extra vblank wait.
                        const int64_t monPeriodNs = 1000000000LL / static_cast<int64_t>(monRefresh);
                        vsyncLead = std::chrono::nanoseconds(monPeriodNs / 2);
                    }
                }
            }
            bool drainedDuringWait = false;
            if (periodNs > 0)
            {
                const auto period = std::chrono::nanoseconds(periodNs);
                const auto now = std::chrono::steady_clock::now();
                const bool vsyncPaced = (vsyncLead > std::chrono::nanoseconds::zero());
                const auto slipAnchor = vsyncPaced ? now : s_lastPresentTime;
                if (s_nextPresent + period < now || s_nextPresent > now + period)
                {
                    s_nextPresent = slipAnchor + period;
                    if (s_nextPresent < now)
                    {
                        s_nextPresent = now;
                    }
                }
                else
                {
                    s_nextPresent += period;
                }
            }
            const auto waitTarget =
                (periodNs > 0) ? (s_nextPresent - vsyncLead) : std::chrono::steady_clock::time_point{};
            {
                // Spin window: waitUntil() uses CREATE_WAITABLE_TIMER_HIGH_RESOLUTION,
                // so only a short 1.2 ms busy-spin tail is needed to absorb timer
                // wake jitter. Override with MSAE_PACER_SPIN_US if needed.
                static const auto kSpinWindow = std::chrono::microseconds([]() -> int64_t
                {
                    const char *env = std::getenv("MSAE_PACER_SPIN_US");
                    if (env != nullptr && env[0] != '\0')
                    {
                        const long v = std::strtol(env, nullptr, 10);
                        if (v >= 0 && v <= 20000)
                        {
                            return v;
                        }
                    }
                    const auto periodNs =
                        std::chrono::nanoseconds(ps2_frame_pacing::hostFramePeriodNanoseconds());
                    const auto periodUs =
                        std::chrono::duration_cast<std::chrono::microseconds>(periodNs).count();
                    return periodUs > 0 ? std::min<int64_t>(periodUs, 1200) : 1200;
                }());
                // Wait on both conditions at once. The host period bounds how often
                // the host may draw; the guest tick guarantees the frame is new.
                // They overlap, so they have to be checked in one loop -- waiting
                // for each in turn stacks them (the deadline lands at 16.7ms, the
                // guest flips a moment later, so the second wait loses a whole
                // frame) and presents every second guest frame, which is the judder
                // this is meant to remove. Sleeping rather than spinning while the
                // guest catches up, and bounded so a stalled guest cannot freeze the
                // window.
                static uint64_t s_stallWatchLastTick = 0u;
                static std::chrono::steady_clock::time_point s_stallWatchSince =
                    std::chrono::steady_clock::now();
                static std::chrono::steady_clock::time_point s_stallWatchLastReport{};
                const auto guestSyncDeadline =
                    std::chrono::steady_clock::now() + std::chrono::milliseconds(200);
                while (!WindowShouldClose() && !isStopRequested())
                {
                    const auto now = std::chrono::steady_clock::now();
                    const auto remaining = (periodNs > 0) ? (waitTarget - now) : std::chrono::nanoseconds::zero();
                    const bool capElapsed = (periodNs <= 0) || (remaining <= std::chrono::nanoseconds::zero());
                    const uint64_t curTick = msae_perf::guestFrameTick();
                    if (curTick != s_stallWatchLastTick)
                    {
                        s_stallWatchLastTick = curTick;
                        s_stallWatchSince = now;
                    }
                    const bool freshFrame = curTick != s_tickAtLastPresent;
                    if (capElapsed && freshFrame)
                        break;
                    if (now >= guestSyncDeadline)
                    {
                        if (capElapsed && !freshFrame)
                        {
                            msae_perf::g_guestSyncTimeoutCount.fetch_add(1u, std::memory_order_relaxed);
                            const double stallSec =
                                std::chrono::duration<double>(now - s_stallWatchSince).count();
                            const double sinceReportSec =
                                (s_stallWatchLastReport == std::chrono::steady_clock::time_point{})
                                    ? 1e9
                                    : std::chrono::duration<double>(now - s_stallWatchLastReport).count();
                            if (stallSec >= 3.0 && sinceReportSec >= 5.0)
                            {
                                s_stallWatchLastReport = now;
                                const uint32_t dbgPc = m_debugPc.load(std::memory_order_relaxed);
                                const uint32_t dbgRa = m_debugRa.load(std::memory_order_relaxed);
                                const uint32_t dbgSp = m_debugSp.load(std::memory_order_relaxed);
                                const size_t activeThreads =
                                    m_eeScheduler ? m_eeScheduler->snapshot().threads.size() : 0u;
                                const uint64_t curDma = m_memory.dmaStartCount();
                                const uint64_t curGif = m_memory.gifCopyCount();
                                const uint64_t curVif = m_memory.vifWriteCount();
                                std::fprintf(stderr,
                                             "[watchdog] guest stall %.1fs: pc=0x%08x ra=0x%08x sp=0x%08x "
                                             "activeThreads=%zu dma=%llu gif=%llu vif=%llu\n",
                                             stallSec, dbgPc, dbgRa, dbgSp, activeThreads,
                                             static_cast<unsigned long long>(curDma),
                                             static_cast<unsigned long long>(curGif),
                                             static_cast<unsigned long long>(curVif));
                                std::fflush(stderr);
                            }
                        }
                        break;
                    }
                    // Keep draining queued GL/raw-GIF work even when capElapsed is
                    // true and we are waiting for freshFrame; otherwise GameThread
                    // can block on a full rawGif ring while RenderThread sleeps on
                    // freshFrame until the 200 ms guestSyncDeadline breaks the deadlock.
                    if (useDirectGlPresent && !skipPresent && msae_gs::glDrainActiveOnRenderThread())
                    {
                        drainedDuringWait = true;
                        continue;
                    }
                    if (!capElapsed && remaining > kSpinWindow)
                    {
                        waitUntil(waitTarget - kSpinWindow);
                        continue;
                    }
                    if (!capElapsed)
                    {
                        // Tail of the host deadline: a short spin keeps present
                        // jitter well under a millisecond.
#if defined(_MSC_VER) || defined(__SSE2__) || defined(__x86_64__)
                        _mm_pause();
#else
                        std::this_thread::yield();
#endif
                        continue;
                    }
                    // Ready to present, waiting only for the guest to flip: wait on CV
                    // so we wake immediately when the guest increments g_guestFrameTick.
                    msae_perf::waitForGuestFrameTick(s_tickAtLastPresent, std::chrono::microseconds(200));
                }
            }
            if (drainedDuringWait)
                msae_gs::glResetStateForHostOnRenderThread();
        }

        msae_perf::g_iterTotalNs.fetch_add(msae_perf::nsSince(tIter0), std::memory_order_relaxed);
        msae_perf::g_iterCount.fetch_add(1u, std::memory_order_relaxed);

#if !defined(PS2X_RUNTIME_HEADLESS) && !defined(PLATFORM_VITA)
        handleHostDisplayModeHotkeys();
#endif
        ps2_mouse_host::pollOnRenderThread();

        if (WindowShouldClose())
        {
            RUNTIME_LOG("[run] window close requested, breaking out of loop");
            requestStop();
            break;
        }
    }

    msae_perf::setHostSyncActive(false);
    requestStop();
    if (gameThread.joinable())
    {
        gameThread.join();
    }

    if (m_debugUiInitialized && m_debugUiShutdownCallback)
    {
        m_debugUiShutdownCallback(*this, m_debugUiUserData);
        m_debugUiInitialized = false;
    }
    padPollStop.store(true, std::memory_order_relaxed);
    if (padPollThread.joinable())
    {
        padPollThread.join();
    }
    UnloadTexture(frameTex);
    ps2_mouse_host::reset();
    ps2_pad_host::shutdown();
    CloseWindow();

    RUNTIME_LOG("[run] exiting loop");
}
