#include "runtime/ps2_frame_pacing.h"

#include <cstdio>
#include <cstdlib>

namespace ps2_frame_pacing
{
    namespace
    {
        // The guest's EE cycle budget is anchored to real time (EeScheduler
        // pacing epoch), so driving its VBlank faster than this only starves each
        // frame of cycles instead of raising throughput.
        constexpr int kMinFps = 30;
        constexpr int kMaxFps = 180;
        // Derived VBlank ceiling: the guest presents one frame per
        // vblanksPerGuestFrame VBlanks, so a 180 fps request asks for 360 Hz
        // and uncapped runs at 720 Hz (up to 360 real guest FPS).
        constexpr int kMaxVblankHz = 720;
        constexpr int kUncappedVblankHz = kMaxVblankHz;
        constexpr int kDefaultVblanksPerFrame = 2;

        const char *firstSet(const char *primary, const char *alias)
        {
            if (primary != nullptr && primary[0] != '\0')
            {
                return primary;
            }
            if (alias != nullptr && alias[0] != '\0')
            {
                return alias;
            }
            return nullptr;
        }

        int clampRate(int fps, bool &uncapped)
        {
            if (fps <= 0)
            {
                uncapped = true;
                return 0;
            }
            if (fps < kMinFps)
            {
                return kMinFps;
            }
            if (fps > kMaxFps)
            {
                return kMaxFps;
            }
            return fps;
        }

        // MotorStorm presents one frame per two VBlanks (the present path flips on
        // the second field), so the VBlank rate has to be this many times the frame
        // rate the user actually asked for.
        int resolveVblanksPerFrame()
        {
            const char *raw = std::getenv("MSAE_VBLANKS_PER_FRAME");
            if (raw == nullptr || raw[0] == '\0')
            {
                return kDefaultVblanksPerFrame;
            }
            char *end = nullptr;
            const long parsed = std::strtol(raw, &end, 10);
            if (end == raw || parsed < 1 || parsed > 4)
            {
                std::fprintf(stderr,
                             "[msae][fps] ignoring MSAE_VBLANKS_PER_FRAME=\"%s\" (want 1..4); using %d\n",
                             raw, kDefaultVblanksPerFrame);
                return kDefaultVblanksPerFrame;
            }
            return static_cast<int>(parsed);
        }

        int clampVblankRate(int hz)
        {
            if (hz < kMinFps)
            {
                return kMinFps;
            }
            return hz > kMaxVblankHz ? kMaxVblankHz : hz;
        }

        void resolveFrameskip(Config &cfg)
        {
            const char *autoSkip = std::getenv("MSAE_AUTO_FRAMESKIP");
            cfg.autoFrameskip = autoSkip != nullptr && autoSkip[0] != '\0' && autoSkip[0] != '0';
            if (!cfg.autoFrameskip)
            {
                cfg.maxFrameskip = 0;
                return;
            }

            const char *maxSkip = std::getenv("MSAE_MAX_FRAMESKIP");
            if (maxSkip != nullptr && maxSkip[0] != '\0')
            {
                char *end = nullptr;
                const long parsed = std::strtol(maxSkip, &end, 10);
                if (end != maxSkip)
                {
                    cfg.maxFrameskip = static_cast<int>(parsed < 0 ? 0 : (parsed > 8 ? 8 : parsed));
                }
            }
        }

        Config resolveConfig()
        {
            Config cfg;
            resolveFrameskip(cfg);

            const char *raw = firstSet(std::getenv("MSAE_MAX_FPS"), std::getenv("MSAE_TARGET_FPS"));
            if (raw == nullptr)
            {
                return cfg;
            }

            char *end = nullptr;
            const long parsed = std::strtol(raw, &end, 10);
            if (end == raw)
            {
                std::fprintf(stderr,
                             "[msae][fps] ignoring non-numeric frame rate \"%s\"; using %d Hz host / %d Hz VBlank\n",
                             raw, cfg.hostPresentFps, cfg.vblankHz);
                return cfg;
            }

            bool uncapped = false;
            const int rate = clampRate(static_cast<int>(parsed), uncapped);

            cfg.fromEnvironment = true;
            cfg.uncapped = uncapped;
            cfg.targetFps = rate;
            cfg.hostPresentFps = uncapped ? 0 : rate;
            cfg.vblanksPerGuestFrame = resolveVblanksPerFrame();
            // Uncapped drops the host limiter but keeps a finite virtual VBlank at
            // the fastest cadence we support, so the guest is never slept through
            // a frame it could have produced. Otherwise VBlank is derived from the
            // requested frame rate, since the guest only completes a frame every
            // vblanksPerGuestFrame VBlanks.
            cfg.vblankHz = uncapped ? kUncappedVblankHz
                                    : clampVblankRate(rate * cfg.vblanksPerGuestFrame);
            // Any explicit request already caps the guest through the VBlank
            // cadence above, so the guest's own 30 FPS alarm sleep only costs
            // frames: at exactly 30 it adds ~30ms on top of a 2-VBlank frame and
            // delivery slips to a 3-VBlank cadence (measured 19.76 fps for a 30
            // request). Clamping the alarm keeps the guest on the authentic
            // 2-VBlank schedule, and the frame delta still comes from real
            // COP0.Count, so simulation speed is unchanged.
            cfg.guestFrameUnlock = true;
            return cfg;
        }
    }

    const Config &config()
    {
        static const Config cached = resolveConfig();
        return cached;
    }

    int64_t hostFramePeriodNanoseconds()
    {
        const Config &cfg = config();
        if (cfg.hostPresentFps <= 0)
        {
            return 0;
        }
        return 1000000000LL / static_cast<int64_t>(cfg.hostPresentFps);
    }

    uint64_t vblankPeriodMicroseconds()
    {
        const Config &cfg = config();
        const uint64_t hz = static_cast<uint64_t>(cfg.vblankHz > 0 ? cfg.vblankHz : kUncappedVblankHz);
        // Rounded, so the default 60 Hz keeps the historical 16667 us VBlank period.
        return (1000000ull + hz / 2ull) / hz;
    }

    bool guestFrameUnlock()
    {
        return config().guestFrameUnlock;
    }

    bool autoFrameskipEnabled()
    {
        return config().autoFrameskip;
    }

    int maxConsecutiveFrameskip()
    {
        return config().maxFrameskip;
    }

    void logConfiguration()
    {
        const Config &cfg = config();
        std::fprintf(stderr,
                     "[msae][fps] target=%d host_present=%d vblank=%dHz vblank_per_frame=%d "
                     "guest=%dHz uncapped=%d guest_30fps_lock=%s "
                     "auto_frameskip=%d max_skip=%d source=%s\n",
                     cfg.targetFps,
                     cfg.hostPresentFps,
                     cfg.vblankHz,
                     cfg.vblanksPerGuestFrame,
                     cfg.vblankHz / (cfg.vblanksPerGuestFrame > 0 ? cfg.vblanksPerGuestFrame : 1),
                     cfg.uncapped ? 1 : 0,
                     cfg.guestFrameUnlock ? "unlocked" : "locked",
                     cfg.autoFrameskip ? 1 : 0,
                     cfg.maxFrameskip,
                     cfg.fromEnvironment ? "environment" : "defaults");
        std::fflush(stderr);
    }
}
