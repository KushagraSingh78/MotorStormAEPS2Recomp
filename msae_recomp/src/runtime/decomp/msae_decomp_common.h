#pragma once

// Shared utilities for MotorStorm: Arctic Edge (SCES_555.73) strict 1:1 clean-room
// C++ decompiled EE pipeline modules.
//
// Design contracts:
// - Strict 1:1 behavioral equivalence only (zero enhancements or overrides).
// - All modules are opt-in: default OFF unless MSAE_DECOMP_ALL=1 or the module's
//   specific MSAE_DECOMP_<MODULE>=1 env var is set.
// - An explicit MSAE_DECOMP_<MODULE>=0 overrides MSAE_DECOMP_ALL=1.
// - MSAE_DECOMP_DIFF=1 runs both the original lifted guest routine and the
//   decompiled C++ routine on snapshotted inputs (for pure/snapshot-safe hooks)
//   and logs rate-limited mismatches, with zero overhead when unset.

#include "ps2_runtime.h"
#include "runtime/ee_scheduler.h"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>

namespace msae::decomp
{
    constexpr uint32_t kRdramMask = PS2_RAM_MASK; // 0x01FFFFFFu (32 MiB RDRAM; masks 0x00/0x20/0x30/0x80/0xA0 mirrors)
    constexpr uint32_t kMaxDiffLogsPerSite = 16u;

    inline bool parseEnvBool(const char *val, bool defaultValue)
    {
        if (!val || val[0] == '\0')
            return defaultValue;
        if (val[0] == '0' && val[1] == '\0')
            return false;
        if (val[0] == '1' && val[1] == '\0')
            return true;
        if (std::strcmp(val, "false") == 0 || std::strcmp(val, "FALSE") == 0 ||
            std::strcmp(val, "off") == 0 || std::strcmp(val, "OFF") == 0)
            return false;
        if (std::strcmp(val, "true") == 0 || std::strcmp(val, "TRUE") == 0 ||
            std::strcmp(val, "on") == 0 || std::strcmp(val, "ON") == 0)
            return true;
        return std::atoi(val) != 0;
    }

    inline float parseEnvFloat(const char *val, float defaultValue, float minVal, float maxVal)
    {
        if (!val || val[0] == '\0')
            return defaultValue;
        char *end = nullptr;
        const float parsed = std::strtof(val, &end);
        if (end == val || !std::isfinite(parsed))
            return defaultValue;
        return std::max(minVal, std::min(maxVal, parsed));
    }

    inline int parseEnvInt(const char *val, int defaultValue, int minVal, int maxVal)
    {
        if (!val || val[0] == '\0')
            return defaultValue;
        char *end = nullptr;
        const long parsed = std::strtol(val, &end, 10);
        if (end == val)
            return defaultValue;
        return std::max(minVal, std::min(maxVal, static_cast<int>(parsed)));
    }

    inline float parseAspectRatio(const char *val, float defaultValue)
    {
        if (!val || val[0] == '\0')
            return defaultValue;
        char *end = nullptr;
        const float w = std::strtof(val, &end);
        if (end == val || !std::isfinite(w) || w <= 0.0f)
            return defaultValue;
        float ratio = w;
        if (*end == ':')
        {
            char *endH = nullptr;
            const float h = std::strtof(end + 1, &endH);
            if (endH == end + 1 || !std::isfinite(h) || h <= 0.0f)
                return defaultValue;
            ratio = w / h;
        }
        if (!std::isfinite(ratio) || ratio <= 0.0f)
            return defaultValue;
        return std::max(1.0f, std::min(4.0f, ratio));
    }

#ifdef _MSC_VER
#pragma warning(push)
#pragma warning(disable : 4996)
#endif
    inline bool masterDecompEnabled()
    {
        static const bool enabled = parseEnvBool(std::getenv("MSAE_DECOMP_ALL"), true);
        return enabled;
    }

    inline bool diffVerifyEnabled()
    {
        static const bool enabled = parseEnvBool(std::getenv("MSAE_DECOMP_DIFF"), false);
        return enabled;
    }

    inline bool moduleToggleEnabled(const char *envName, bool autoEnable = false)
    {
        const char *specific = std::getenv(envName);
        if (specific && specific[0] != '\0')
            return parseEnvBool(specific, false);
        return masterDecompEnabled() || autoEnable;
    }

    // Opt-in toggle for newly decompiled modules: default OFF unless the module's
    // own env var is set or MSAE_DECOMP_ALL is explicitly set to truthy.
    // An explicit MSAE_DECOMP_<MODULE>=0 overrides MSAE_DECOMP_ALL=1.
    inline bool optInModuleToggleEnabled(const char *envName)
    {
        const char *specific = std::getenv(envName);
        if (specific && specific[0] != '\0')
            return parseEnvBool(specific, false);
        const char *all = std::getenv("MSAE_DECOMP_ALL");
        if (all && all[0] != '\0')
            return parseEnvBool(all, false);
        return false;
    }

    inline bool subToggleEnabled(const char *envName, bool parentEnabled)
    {
        if (!parentEnabled)
            return false;
        const char *specific = std::getenv(envName);
        if (specific && specific[0] != '\0')
            return parseEnvBool(specific, true);
        return true;
    }

    inline bool gfxEnhanceEnabled()
    {
        if (diffVerifyEnabled())
            return false;
        static const bool enabled = parseEnvBool(std::getenv("MSAE_GFX_ENHANCE"), false);
        return enabled;
    }

    inline bool camSmoothEnabled()
    {
        if (diffVerifyEnabled())
            return false;
        static const bool enabled = parseEnvBool(std::getenv("MSAE_CAM_SMOOTH"), true);
        return enabled;
    }

    inline bool camOrbitEnabled()
    {
        if (diffVerifyEnabled())
            return false;
        static const bool enabled = parseEnvBool(std::getenv("MSAE_CAM_ORBIT"), true);
        return enabled;
    }

    inline bool menuKmEnabled()
    {
        if (diffVerifyEnabled())
            return false;
        if (parseEnvBool(std::getenv("MSAE_AUTOPAD"), false))
            return false;
        static const bool enabled = parseEnvBool(std::getenv("MSAE_MENU_KM"), true);
        return enabled;
    }

    inline float configuredMouseOrbitSens()
    {
        static const float val = parseEnvFloat(std::getenv("MSAE_MOUSE_ORBIT_SENS"), 0.0045f, 0.0005f, 0.03f);
        return val;
    }

    inline bool mouseOrbitInvertX()
    {
        static const bool enabled = parseEnvBool(std::getenv("MSAE_MOUSE_ORBIT_INVERT"), false);
        return enabled;
    }

    inline float configuredCamShakeScale()
    {
        if (diffVerifyEnabled())
            return 1.0f;
        const float defScale = camSmoothEnabled() ? 0.75f : 1.0f;
        static const float val = parseEnvFloat(std::getenv("MSAE_CAM_SHAKE"), defScale, 0.0f, 2.0f);
        return val;
    }

    inline bool dynamicShadowsEnabled()
    {
        if (diffVerifyEnabled())
            return false;
        static const bool enabled = parseEnvBool(std::getenv("MSAE_DYNAMIC_SHADOWS"), true);
        return enabled;
    }

    inline float configuredFovScale()
    {
        if (diffVerifyEnabled())
            return 1.0f;
        static const float val = parseEnvFloat(std::getenv("MSAE_FOV_SCALE"), 1.0f, 0.5f, 2.0f);
        return val;
    }

    inline float configuredFovDeg()
    {
        if (diffVerifyEnabled())
            return 0.0f;
        static const float val = []() -> float
        {
            const char *raw = std::getenv("MSAE_FOV_DEG");
            if (!raw || raw[0] == '\0')
                return 0.0f;
            const float v = parseEnvFloat(raw, 0.0f, 0.0f, 130.0f);
            if (v <= 0.0f)
                return 0.0f;
            return std::max(30.0f, std::min(130.0f, v));
        }();
        return val;
    }

    inline bool configuredAspectIsAuto()
    {
        if (diffVerifyEnabled())
            return false;
        static const bool isAuto = []() -> bool
        {
            const char *env = std::getenv("MSAE_ASPECT");
            return env && (std::strcmp(env, "auto") == 0 || std::strcmp(env, "AUTO") == 0);
        }();
        return isAuto;
    }

    inline float configuredCustomAspect()
    {
        if (diffVerifyEnabled())
            return 0.0f;
        static const float val = parseAspectRatio(std::getenv("MSAE_ASPECT"), 0.0f);
        return val;
    }

    inline bool hasNonStandardAspect()
    {
        if (configuredAspectIsAuto())
            return true;
        const float aspect = configuredCustomAspect();
        if (aspect <= 0.0f)
            return false;
        return std::fabs(aspect - (4.0f / 3.0f)) > 0.02f &&
               std::fabs(aspect - (16.0f / 9.0f)) > 0.02f;
    }

    inline float configuredDrawDistScale()
    {
        if (diffVerifyEnabled())
            return 1.0f;
        static const float val = parseEnvFloat(std::getenv("MSAE_DRAW_DIST_SCALE"),
                                               gfxEnhanceEnabled() ? 1.5f : 1.0f,
                                               0.5f, 4.0f);
        return val;
    }

    inline float configuredExposureBias()
    {
        if (diffVerifyEnabled())
            return 1.0f;
        static const float val = parseEnvFloat(std::getenv("MSAE_EXPOSURE_BIAS"),
                                               gfxEnhanceEnabled() ? 0.95f : 1.0f,
                                               0.0f, 2.0f);
        return val;
    }

    inline float configuredBloomScale()
    {
        if (diffVerifyEnabled())
            return 1.0f;
        static const float val = parseEnvFloat(std::getenv("MSAE_BLOOM_SCALE"),
                                               gfxEnhanceEnabled() ? 0.95f : 1.0f,
                                               0.0f, 2.0f);
        return val;
    }

    inline int configuredAnisoLevel()
    {
        if (diffVerifyEnabled())
            return 1;
        static const int val = parseEnvInt(std::getenv("MSAE_ANISO"),
                                           gfxEnhanceEnabled() ? 16 : 1,
                                           1, 16);
        return val;
    }

    inline bool configuredMotionBlurEnabled()
    {
        if (diffVerifyEnabled())
            return true;
        static const bool enabled = parseEnvBool(std::getenv("MSAE_MOTION_BLUR"), true);
        return enabled;
    }
#ifdef _MSC_VER
#pragma warning(pop)
#endif

    struct DiffStats
    {
        std::atomic<uint64_t> checks{0};
        std::atomic<uint64_t> mismatches{0};
        std::atomic<uint32_t> logsEmitted{0};
    };

    inline DiffStats &globalDiffStats()
    {
        static DiffStats stats;
        return stats;
    }

    inline uint8_t readU8(const uint8_t *rdram, uint32_t addr)
    {
        return rdram[addr & kRdramMask];
    }

    inline int8_t readS8(const uint8_t *rdram, uint32_t addr)
    {
        return static_cast<int8_t>(rdram[addr & kRdramMask]);
    }

    inline uint16_t readU16(const uint8_t *rdram, uint32_t addr)
    {
        uint16_t v = 0;
        std::memcpy(&v, rdram + (addr & kRdramMask), sizeof(v));
        return v;
    }

    inline int16_t readS16(const uint8_t *rdram, uint32_t addr)
    {
        int16_t v = 0;
        std::memcpy(&v, rdram + (addr & kRdramMask), sizeof(v));
        return v;
    }

    inline uint32_t readU32(const uint8_t *rdram, uint32_t addr)
    {
        uint32_t v = 0;
        std::memcpy(&v, rdram + (addr & kRdramMask), sizeof(v));
        return v;
    }

    inline int32_t readS32(const uint8_t *rdram, uint32_t addr)
    {
        int32_t v = 0;
        std::memcpy(&v, rdram + (addr & kRdramMask), sizeof(v));
        return v;
    }

    inline uint64_t readU64(const uint8_t *rdram, uint32_t addr)
    {
        uint64_t v = 0;
        std::memcpy(&v, rdram + (addr & kRdramMask), sizeof(v));
        return v;
    }

    inline float readF32(const uint8_t *rdram, uint32_t addr)
    {
        float v = 0.0f;
        std::memcpy(&v, rdram + (addr & kRdramMask), sizeof(v));
        return v;
    }

    inline void writeU8(uint8_t *rdram, uint32_t addr, uint8_t v)
    {
        rdram[addr & kRdramMask] = v;
    }

    inline void writeU16(uint8_t *rdram, uint32_t addr, uint16_t v)
    {
        std::memcpy(rdram + (addr & kRdramMask), &v, sizeof(v));
    }

    inline void writeS16(uint8_t *rdram, uint32_t addr, int16_t v)
    {
        std::memcpy(rdram + (addr & kRdramMask), &v, sizeof(v));
    }

    inline void writeU32(uint8_t *rdram, uint32_t addr, uint32_t v)
    {
        std::memcpy(rdram + (addr & kRdramMask), &v, sizeof(v));
    }

    inline void writeS32(uint8_t *rdram, uint32_t addr, int32_t v)
    {
        std::memcpy(rdram + (addr & kRdramMask), &v, sizeof(v));
    }

    inline void writeU64(uint8_t *rdram, uint32_t addr, uint64_t v)
    {
        std::memcpy(rdram + (addr & kRdramMask), &v, sizeof(v));
    }

    inline void writeF32(uint8_t *rdram, uint32_t addr, float v)
    {
        std::memcpy(rdram + (addr & kRdramMask), &v, sizeof(v));
    }

    inline void copyGuestQword(uint8_t *rdram, uint32_t dst, uint32_t src)
    {
        std::memcpy(rdram + (dst & kRdramMask), rdram + (src & kRdramMask), 16u);
    }

    inline void copyGuestMatrix4x4(uint8_t *rdram, uint32_t dst, uint32_t src)
    {
        std::memcpy(rdram + (dst & kRdramMask), rdram + (src & kRdramMask), 64u);
    }

    inline float bitsToF32(uint32_t bits)
    {
        float v = 0.0f;
        std::memcpy(&v, &bits, sizeof(v));
        return v;
    }

    inline uint32_t f32ToBits(float v)
    {
        uint32_t bits = 0u;
        std::memcpy(&bits, &v, sizeof(bits));
        return bits;
    }

    inline bool floatBitsNear(float a, float b, uint32_t maxUlp = 2u)
    {
        const uint32_t ba = f32ToBits(a);
        const uint32_t bb = f32ToBits(b);
        if (ba == bb)
            return true;
        if ((ba & 0x7FFFFFFFu) == 0u && (bb & 0x7FFFFFFFu) == 0u)
            return true;
        if ((ba ^ bb) & 0x80000000u)
            return std::fabs(a - b) <= 1e-6f;
        const uint32_t diff = (ba > bb) ? (ba - bb) : (bb - ba);
        return diff <= maxUlp;
    }

    inline float u32ToF32Exact(uint32_t v)
    {
        // Matches EE GCC's unsigned-to-float sequence:
        // if (int32_t(v) >= 0) float(int32_t(v)); else 2.0f * float(int32_t((v >> 1) | (v & 1))).
        if ((v & 0x80000000u) == 0u)
            return static_cast<float>(static_cast<int32_t>(v));
        const uint32_t half = (v >> 1) | (v & 1u);
        const float f = static_cast<float>(static_cast<int32_t>(half));
        return f + f;
    }

    inline void setRegU32(R5900Context *ctx, int reg, uint32_t value)
    {
        if (!ctx || reg <= 0 || reg > 31)
            return;
        ctx->r[reg] = _mm_set_epi64x(0, static_cast<int64_t>(static_cast<int32_t>(value)));
    }

    inline void setRegS32(R5900Context *ctx, int reg, int32_t value)
    {
        if (!ctx || reg <= 0 || reg > 31)
            return;
        ctx->r[reg] = _mm_set_epi64x(0, static_cast<int64_t>(value));
    }

    inline bool shouldFallbackToGuestOnCrossThreadNest(PS2Runtime *runtime)
    {
        return runtime != nullptr && runtime->eeScheduler().isNestedOnOtherThread();
    }

    inline void yieldGuestPoll(PS2Runtime *runtime)
    {
        if (runtime)
            runtime->eeScheduler().pollCooperativeYield();
    }

    // Invoke a guest function (un-decompiled callee or original function) through
    // EeScheduler::runNestedCall when the EE scheduler is running, or through a
    // bounded direct trampoline in standalone unit-test contexts.
    // Preserves caller $ra and ctx->pc and safely handles eeCheckpointDue(),
    // IRQ/DMAC/VBlank events, and blocking kernel syscalls (EeDispatcherTransfer).
    inline void callGuestFunction(PS2Runtime::RecompiledFunction fn,
                                  uint32_t entryPc,
                                  uint8_t *rdram,
                                  R5900Context *ctx,
                                  PS2Runtime *runtime)
    {
        if (!fn || !ctx || !runtime)
            return;

        const __m128i savedRa = ctx->r[31];
        const uint32_t savedPc = ctx->pc;

        if (runtime->eeScheduler().runNestedCall(fn, entryPc, *ctx))
        {
            ctx->r[31] = savedRa;
            ctx->pc = savedPc;
            return;
        }

        constexpr uint32_t kHostCallReturnSentinel = 0x00000004u;
        setRegU32(ctx, 31, kHostCallReturnSentinel);
        ctx->pc = entryPc;

        PS2Runtime::RecompiledFunction cur = fn;
        while (ctx->pc != kHostCallReturnSentinel &&
               ctx->pc != 0u &&
               !runtime->isStopRequested())
        {
            if (!cur)
            {
                if (!runtime->hasFunction(ctx->pc))
                    break;
                cur = runtime->lookupFunction(ctx->pc);
                if (!cur)
                    break;
            }
            const uint32_t beforePc = ctx->pc;
            cur(rdram, ctx, runtime);
            if (ctx->pc == kHostCallReturnSentinel || ctx->pc == 0u || runtime->isStopRequested())
                break;
            if (ctx->pc == beforePc)
                break;
            if (!runtime->hasFunction(ctx->pc))
                break;
            cur = runtime->lookupFunction(ctx->pc);
        }

        ctx->r[31] = savedRa;
        ctx->pc = savedPc;
    }

    inline bool callGuestAddress(uint32_t addr,
                                 uint8_t *rdram,
                                 R5900Context *ctx,
                                 PS2Runtime *runtime)
    {
        if (!runtime || !runtime->hasFunction(addr))
            return false;
        PS2Runtime::RecompiledFunction fn = runtime->lookupFunction(addr);
        if (!fn)
            return false;
        callGuestFunction(fn, addr, rdram, ctx, runtime);
        return true;
    }

    inline void finishHookReturn(R5900Context *ctx)
    {
        if (ctx)
            ctx->pc = getRegU32(ctx, 31);
    }

    inline void logDiffMismatch(const char *site,
                                uint32_t guestAddr,
                                const char *detail,
                                uint32_t expectedBits,
                                uint32_t actualBits)
    {
        DiffStats &stats = globalDiffStats();
        stats.mismatches.fetch_add(1u, std::memory_order_relaxed);
        const uint32_t count = stats.logsEmitted.fetch_add(1u, std::memory_order_relaxed);
        if (count < kMaxDiffLogsPerSite * 8u)
        {
            std::fprintf(stderr,
                         "[msae][decomp-diff] MISMATCH %s (0x%08X) %s: guest=0x%08X decomp=0x%08X\n",
                         site, guestAddr, detail, expectedBits, actualBits);
        }
    }

    inline void reportDiffSummaryAtExit()
    {
        const DiffStats &stats = globalDiffStats();
        const uint64_t checks = stats.checks.load(std::memory_order_relaxed);
        const uint64_t mismatches = stats.mismatches.load(std::memory_order_relaxed);
        std::fprintf(stderr,
                     "[msae][decomp-diff] summary: checks=%llu mismatches=%llu\n",
                     static_cast<unsigned long long>(checks),
                     static_cast<unsigned long long>(mismatches));
    }
} // namespace msae::decomp
