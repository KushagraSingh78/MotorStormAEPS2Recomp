#include "iop_memory.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <iostream>
#include <mutex>
#include <string>

namespace ps2x::iop
{
    void mixActiveSpu2Audio(int16_t *outStereoInterleaved, uint32_t frameCount);
    void getActiveSpu2Stats(uint64_t &dmaBytes, uint64_t &keyOnCount, uint64_t &nonZeroSamples);
    bool consumeActiveSpu2Irq();
    void configureSpu2AudioForTest(int interpMode, bool enhance, bool muteHeli, float musicGain, float sfxGain);
    void resetSpu2AudioConfigFromEnv();
    uint64_t getSpu2HeliMuteCount();
    uint64_t getSpu2HeliSignatureHash();
    void setSpu2HeliSignatureOverrideForTest(uint64_t hash);
    void syncActiveSpu2IopCycles(uint64_t iopTotalCycles) noexcept;
}

namespace ps2x::iop::detail
{
    namespace
    {
        constexpr uint32_t kDmaSpu0Chcr = 0x1F8010C8u;
        constexpr uint32_t kDmaSpu1Chcr = 0x1F801508u;
        constexpr uint32_t kDmaStart = 1u << 24u;
        constexpr int kDmaSpu0Irq = 0x24;
        constexpr int kDmaSpu1Irq = 0x28;

        // 256-byte FNV-1a signature of MotorStorm: Arctic Edge's Core 0
        // looping helicopter rotor bank (ssa=0xb78a0, 1306 ADPCM blocks,
        // 13.1 Hz blade-pass modulation, rms=0.448).
        constexpr uint64_t kHeliAdpcmHash = 0x3e87bafa3dcde4e7ULL;
        constexpr uint32_t kHeliSigBytes = 256u;

        enum class Spu2InterpMode : uint8_t
        {
            Hermite = 0,
            Gaussian = 1,
            Linear = 2
        };

        struct Spu2AudioConfig
        {
            Spu2InterpMode interpMode = Spu2InterpMode::Hermite;
            bool enhance = true;
            bool muteHeli = true;
            float musicGain = 1.08f;
            float sfxGain = 1.00f;

            static bool parseBoolEnv(const char *name, bool fallback)
            {
                const char *v = std::getenv(name);
                if (!v || v[0] == '\0')
                    return fallback;
                return v[0] != '0';
            }

            static float parseFloatEnv(const char *name, float fallback)
            {
                const char *v = std::getenv(name);
                if (!v || v[0] == '\0')
                    return fallback;
                char *end = nullptr;
                const float parsed = std::strtof(v, &end);
                if (end == v || !std::isfinite(parsed))
                    return fallback;
                return std::clamp(parsed, 0.0f, 4.0f);
            }

            static Spu2InterpMode parseInterpEnv()
            {
                const char *v = std::getenv("MSAE_AUDIO_INTERP");
                if (!v || v[0] == '\0')
                    return Spu2InterpMode::Hermite;
                if (std::strcmp(v, "gaussian") == 0)
                    return Spu2InterpMode::Gaussian;
                if (std::strcmp(v, "linear") == 0)
                    return Spu2InterpMode::Linear;
                return Spu2InterpMode::Hermite;
            }

            static Spu2AudioConfig loadFromEnv()
            {
                Spu2AudioConfig cfg{};
                cfg.interpMode = parseInterpEnv();
                cfg.enhance = parseBoolEnv("MSAE_AUDIO_ENHANCE", true);
                cfg.muteHeli = parseBoolEnv("MSAE_MUTE_HELI", true);
                cfg.musicGain = parseFloatEnv("MSAE_MUSIC_GAIN", 1.08f);
                cfg.sfxGain = parseFloatEnv("MSAE_SFX_GAIN", 1.00f);
                return cfg;
            }
        };

        inline Spu2AudioConfig &spu2AudioConfig()
        {
            static Spu2AudioConfig s_cfg = Spu2AudioConfig::loadFromEnv();
            return s_cfg;
        }

        inline uint64_t &spu2HeliSignatureOverride()
        {
            static uint64_t s_override = 0ull;
            return s_override;
        }

        inline uint64_t fnv1a64SpuRam(const std::vector<uint8_t> &ram, uint32_t byteAddr, uint32_t len)
        {
            if (ram.empty())
                return 0ull;
            const uint32_t mask = static_cast<uint32_t>(ram.size() - 1u);
            uint64_t h = 0xcbf29ce484222325ULL;
            for (uint32_t i = 0u; i < len; ++i)
            {
                h ^= ram[(byteAddr + i) & mask];
                h *= 0x100000001b3ULL;
            }
            return h;
        }

        inline bool spu2AudioDiagEnabled()
        {
            static const bool s_on = []()
            {
                const char *v = std::getenv("MSAE_AUDIO_DIAG");
                return v != nullptr && v[0] != '\0' && v[0] != '0';
            }();
            return s_on;
        }

        inline const char *spu2AudioWavBase()
        {
            static const std::string s_base = []()
            {
                const char *v = std::getenv("MSAE_AUDIO_WAV");
                return (v != nullptr && v[0] != '\0') ? std::string(v) : std::string();
            }();
            return s_base.empty() ? nullptr : s_base.c_str();
        }

        enum class AdsrPhase : uint8_t
        {
            Off = 0,
            Attack,
            Decay,
            Sustain,
            Release
        };

        struct Spu2VolState
        {
            uint16_t raw = 0u;
            int32_t level = 0; // magnitude for sweep, or signed 16-bit << 1 for fixed
            int32_t counter = 0;
            float gain = 0.0f;

            void set(uint16_t value)
            {
                raw = value;
                counter = 0;
                if ((value & 0x8000u) == 0u)
                {
                    level = static_cast<int32_t>(static_cast<int16_t>(value << 1u));
                    gain = static_cast<float>(level) * (1.0f / 32768.0f);
                }
            }

            void stepSweep()
            {
                if ((raw & 0x8000u) == 0u)
                    return;
                const int32_t rate = static_cast<int32_t>(raw & 0x7Fu);
                if (rate >= 127)
                    return;
                const bool dec = (raw & 0x2000u) != 0u;
                const bool exp = (raw & 0x4000u) != 0u;
                const bool neg = (raw & 0x1000u) != 0u;
                int32_t mag = std::abs(level);
                const int32_t effRate = (exp && !dec && mag >= 0x6000) ? std::min(rate + 8, 127) : rate;
                if (effRate >= 127)
                    return;
                int32_t step = 7 - (effRate & 3);
                if (dec)
                    step = ~step;
                const int32_t shift = effRate >> 2;
                int32_t delta = 0;
                if (shift < 11)
                {
                    delta = step << (11 - shift);
                    if (dec && exp)
                        delta = (delta * std::max(mag, 1)) >> 15;
                }
                else
                {
                    const int32_t thresh = 1 << std::min(shift - 11, 20);
                    if (++counter < thresh)
                        return;
                    counter = 0;
                    delta = (dec && exp) ? ((step * std::max(mag, 1)) >> 15) : step;
                }
                if (dec && mag > 0 && delta >= 0)
                    delta = -1;
                mag = std::clamp(mag + delta, 0, 0x7FFF);
                level = neg ? -mag : mag;
                gain = static_cast<float>(level) * (1.0f / 32768.0f);
            }
        };

        struct Spu2Voice
        {
            uint16_t volL = 0u;
            uint16_t volR = 0u;
            uint16_t pitch = 0u;
            uint16_t adsr1 = 0u;
            uint16_t adsr2 = 0u;
            uint32_t ssa = 0u;
            uint32_t lsax = 0u;
            uint32_t curAddr = 0u;
            uint32_t loopAddr = 0u;
            Spu2VolState volStateL{};
            Spu2VolState volStateR{};
            float gainL = 0.0f;
            float gainR = 0.0f;
            float env = 0.0f;
            int32_t envLevel = 0;
            int32_t envCounter = 0;
            AdsrPhase envPhase = AdsrPhase::Off;
            uint32_t frac = 0u;
            int sampleIdx = 28;
            int16_t hist[4] = {};
            int32_t outX = 0;
            int32_t prev1 = 0;
            int32_t prev2 = 0;
            int16_t blockPcm[28] = {};
            float lastOutL = 0.0f;
            float lastOutR = 0.0f;
            float declickL = 0.0f;
            float declickR = 0.0f;
            bool active = false;
            bool releasing = false;
            bool muted = false;
            bool lsaxWritten = false;
            bool endPending = false;
            bool firstBlock = false;
            uint64_t lastKonSample = 0ull;
            uint32_t wrapsInSec = 0u;
            bool lsaxWrittenSinceLastKon = false;
        };

        struct Spu2CoreState
        {
            std::array<Spu2Voice, 24> voices{};
            uint32_t tsa = 0u;
            uint32_t irqAddr = 0u;
            uint32_t endx = 0u;
            uint16_t attr = 0u;
            uint16_t statx = 0u;
            uint16_t mvolL = 0x3FFFu;
            uint16_t mvolR = 0x3FFFu;
            uint16_t avolL = 0u;
            uint16_t avolR = 0u;
            uint32_t vmixL = 0x00FFFFFFu;
            uint32_t vmixR = 0x00FFFFFFu;
            uint32_t pmon = 0u;
            uint32_t non = 0u;
            uint32_t noiseCnt = 0u;
            uint16_t noiseOut = 1u;
            uint16_t mmix = 0x0FFCu;
            Spu2VolState mvolStateL{0x3FFFu, 0x7FFEu, 0, 1.0f};
            Spu2VolState mvolStateR{0x3FFFu, 0x7FFEu, 0, 1.0f};
            float masterL = 1.0f;
            float masterR = 1.0f;
        };

        static constexpr int32_t kGaussTable[256][4] = {
            {0x12C7, 0x59B3, 0x1307, -0x0001}, {0x1288, 0x59B2, 0x1347, -0x0001},
            {0x1249, 0x59B0, 0x1388, -0x0001}, {0x120B, 0x59AD, 0x13C9, -0x0001},
            {0x11CD, 0x59A9, 0x140B, -0x0001}, {0x118F, 0x59A4, 0x144D, -0x0001},
            {0x1153, 0x599E, 0x1490, -0x0001}, {0x1116, 0x5997, 0x14D4, -0x0001},
            {0x10DB, 0x598F, 0x1517, -0x0001}, {0x109F, 0x5986, 0x155C, -0x0001},
            {0x1065, 0x597C, 0x15A0, -0x0001}, {0x102A, 0x5971, 0x15E6, -0x0001},
            {0x0FF1, 0x5965, 0x162C, -0x0001}, {0x0FB7, 0x5958, 0x1672, -0x0001},
            {0x0F7F, 0x5949, 0x16B9, -0x0001}, {0x0F46, 0x593A, 0x1700, -0x0001},
            {0x0F0F, 0x592A, 0x1747,  0x0000}, {0x0ED7, 0x5919, 0x1790,  0x0000},
            {0x0EA1, 0x5907, 0x17D8,  0x0000}, {0x0E6B, 0x58F4, 0x1821,  0x0000},
            {0x0E35, 0x58E0, 0x186B,  0x0000}, {0x0E00, 0x58CB, 0x18B5,  0x0000},
            {0x0DCB, 0x58B5, 0x1900,  0x0000}, {0x0D97, 0x589E, 0x194B,  0x0001},
            {0x0D63, 0x5886, 0x1996,  0x0001}, {0x0D30, 0x586D, 0x19E2,  0x0001},
            {0x0CFD, 0x5853, 0x1A2E,  0x0001}, {0x0CCB, 0x5838, 0x1A7B,  0x0002},
            {0x0C99, 0x581C, 0x1AC8,  0x0002}, {0x0C68, 0x57FF, 0x1B16,  0x0002},
            {0x0C38, 0x57E2, 0x1B64,  0x0003}, {0x0C07, 0x57C3, 0x1BB3,  0x0003},
            {0x0BD8, 0x57A3, 0x1C02,  0x0003}, {0x0BA9, 0x5782, 0x1C51,  0x0004},
            {0x0B7A, 0x5761, 0x1CA1,  0x0004}, {0x0B4C, 0x573E, 0x1CF1,  0x0005},
            {0x0B1E, 0x571B, 0x1D42,  0x0005}, {0x0AF1, 0x56F6, 0x1D93,  0x0006},
            {0x0AC4, 0x56D1, 0x1DE5,  0x0007}, {0x0A98, 0x56AB, 0x1E37,  0x0007},
            {0x0A6C, 0x5684, 0x1E89,  0x0008}, {0x0A40, 0x565B, 0x1EDC,  0x0009},
            {0x0A16, 0x5632, 0x1F2F,  0x0009}, {0x09EB, 0x5609, 0x1F82,  0x000A},
            {0x09C1, 0x55DE, 0x1FD6,  0x000B}, {0x0998, 0x55B2, 0x202A,  0x000C},
            {0x096F, 0x5585, 0x207F,  0x000D}, {0x0946, 0x5558, 0x20D4,  0x000E},
            {0x091E, 0x5529, 0x2129,  0x000F}, {0x08F7, 0x54FA, 0x217F,  0x0010},
            {0x08D0, 0x54CA, 0x21D5,  0x0011}, {0x08A9, 0x5499, 0x222C,  0x0012},
            {0x0883, 0x5467, 0x2282,  0x0013}, {0x085D, 0x5434, 0x22DA,  0x0015},
            {0x0838, 0x5401, 0x2331,  0x0016}, {0x0813, 0x53CC, 0x2389,  0x0018},
            {0x07EF, 0x5397, 0x23E1,  0x0019}, {0x07CB, 0x5361, 0x2439,  0x001B},
            {0x07A7, 0x532A, 0x2492,  0x001C}, {0x0784, 0x52F3, 0x24EB,  0x001E},
            {0x0762, 0x52BA, 0x2545,  0x0020}, {0x0740, 0x5281, 0x259E,  0x0021},
            {0x071E, 0x5247, 0x25F8,  0x0023}, {0x06FD, 0x520C, 0x2653,  0x0025},
            {0x06DC, 0x51D0, 0x26AD,  0x0027}, {0x06BB, 0x5194, 0x2708,  0x0029},
            {0x069B, 0x5156, 0x2763,  0x002C}, {0x067C, 0x5118, 0x27BE,  0x002E},
            {0x065C, 0x50DA, 0x281A,  0x0030}, {0x063E, 0x509A, 0x2876,  0x0033},
            {0x061F, 0x505A, 0x28D2,  0x0035}, {0x0601, 0x5019, 0x292E,  0x0038},
            {0x05E4, 0x4FD7, 0x298B,  0x003A}, {0x05C7, 0x4F95, 0x29E7,  0x003D},
            {0x05AA, 0x4F52, 0x2A44,  0x0040}, {0x058E, 0x4F0E, 0x2AA1,  0x0043},
            {0x0572, 0x4EC9, 0x2AFF,  0x0046}, {0x0556, 0x4E84, 0x2B5C,  0x0049},
            {0x053B, 0x4E3E, 0x2BBA,  0x004D}, {0x0520, 0x4DF7, 0x2C18,  0x0050},
            {0x0506, 0x4DB0, 0x2C76,  0x0054}, {0x04EC, 0x4D68, 0x2CD4,  0x0057},
            {0x04D2, 0x4D20, 0x2D33,  0x005B}, {0x04B9, 0x4CD7, 0x2D91,  0x005F},
            {0x04A0, 0x4C8D, 0x2DF0,  0x0063}, {0x0488, 0x4C42, 0x2E4F,  0x0067},
            {0x0470, 0x4BF7, 0x2EAE,  0x006B}, {0x0458, 0x4BAC, 0x2F0D,  0x006F},
            {0x0441, 0x4B5F, 0x2F6C,  0x0074}, {0x042A, 0x4B13, 0x2FCC,  0x0078},
            {0x0413, 0x4AC5, 0x302B,  0x007D}, {0x03FC, 0x4A77, 0x308B,  0x0082},
            {0x03E7, 0x4A29, 0x30EA,  0x0087}, {0x03D1, 0x49D9, 0x314A,  0x008C},
            {0x03BC, 0x498A, 0x31AA,  0x0091}, {0x03A7, 0x493A, 0x3209,  0x0096},
            {0x0392, 0x48E9, 0x3269,  0x009C}, {0x037E, 0x4898, 0x32C9,  0x00A1},
            {0x036A, 0x4846, 0x3329,  0x00A7}, {0x0356, 0x47F4, 0x3389,  0x00AD},
            {0x0343, 0x47A1, 0x33E9,  0x00B3}, {0x0330, 0x474E, 0x3449,  0x00BA},
            {0x031D, 0x46FA, 0x34A9,  0x00C0}, {0x030B, 0x46A6, 0x3509,  0x00C7},
            {0x02F9, 0x4651, 0x3569,  0x00CD}, {0x02E7, 0x45FC, 0x35C9,  0x00D4},
            {0x02D6, 0x45A6, 0x3629,  0x00DB}, {0x02C4, 0x4550, 0x3689,  0x00E3},
            {0x02B4, 0x44FA, 0x36E8,  0x00EA}, {0x02A3, 0x44A3, 0x3748,  0x00F2},
            {0x0293, 0x444C, 0x37A8,  0x00FA}, {0x0283, 0x43F4, 0x3807,  0x0101},
            {0x0273, 0x439C, 0x3867,  0x010A}, {0x0264, 0x4344, 0x38C6,  0x0112},
            {0x0255, 0x42EB, 0x3926,  0x011B}, {0x0246, 0x4292, 0x3985,  0x0123},
            {0x0237, 0x4239, 0x39E4,  0x012C}, {0x0229, 0x41DF, 0x3A43,  0x0135},
            {0x021B, 0x4185, 0x3AA2,  0x013F}, {0x020D, 0x412A, 0x3B00,  0x0148},
            {0x0200, 0x40D0, 0x3B5F,  0x0152}, {0x01F2, 0x4074, 0x3BBD,  0x015C},
            {0x01E5, 0x4019, 0x3C1B,  0x0166}, {0x01D9, 0x3FBD, 0x3C79,  0x0171},
            {0x01CC, 0x3F62, 0x3CD7,  0x017B}, {0x01C0, 0x3F05, 0x3D35,  0x0186},
            {0x01B4, 0x3EA9, 0x3D92,  0x0191}, {0x01A8, 0x3E4C, 0x3DEF,  0x019C},
            {0x019C, 0x3DEF, 0x3E4C,  0x01A8}, {0x0191, 0x3D92, 0x3EA9,  0x01B4},
            {0x0186, 0x3D35, 0x3F05,  0x01C0}, {0x017B, 0x3CD7, 0x3F62,  0x01CC},
            {0x0171, 0x3C79, 0x3FBD,  0x01D9}, {0x0166, 0x3C1B, 0x4019,  0x01E5},
            {0x015C, 0x3BBD, 0x4074,  0x01F2}, {0x0152, 0x3B5F, 0x40D0,  0x0200},
            {0x0148, 0x3B00, 0x412A,  0x020D}, {0x013F, 0x3AA2, 0x4185,  0x021B},
            {0x0135, 0x3A43, 0x41DF,  0x0229}, {0x012C, 0x39E4, 0x4239,  0x0237},
            {0x0123, 0x3985, 0x4292,  0x0246}, {0x011B, 0x3926, 0x42EB,  0x0255},
            {0x0112, 0x38C6, 0x4344,  0x0264}, {0x010A, 0x3867, 0x439C,  0x0273},
            {0x0101, 0x3807, 0x43F4,  0x0283}, {0x00FA, 0x37A8, 0x444C,  0x0293},
            {0x00F2, 0x3748, 0x44A3,  0x02A3}, {0x00EA, 0x36E8, 0x44FA,  0x02B4},
            {0x00E3, 0x3689, 0x4550,  0x02C4}, {0x00DB, 0x3629, 0x45A6,  0x02D6},
            {0x00D4, 0x35C9, 0x45FC,  0x02E7}, {0x00CD, 0x3569, 0x4651,  0x02F9},
            {0x00C7, 0x3509, 0x46A6,  0x030B}, {0x00C0, 0x34A9, 0x46FA,  0x031D},
            {0x00BA, 0x3449, 0x474E,  0x0330}, {0x00B3, 0x33E9, 0x47A1,  0x0343},
            {0x00AD, 0x3389, 0x47F4,  0x0356}, {0x00A7, 0x3329, 0x4846,  0x036A},
            {0x00A1, 0x32C9, 0x4898,  0x037E}, {0x009C, 0x3269, 0x48E9,  0x0392},
            {0x0096, 0x3209, 0x493A,  0x03A7}, {0x0091, 0x31AA, 0x498A,  0x03BC},
            {0x008C, 0x314A, 0x49D9,  0x03D1}, {0x0087, 0x30EA, 0x4A29,  0x03E7},
            {0x0082, 0x308B, 0x4A77,  0x03FC}, {0x007D, 0x302B, 0x4AC5,  0x0413},
            {0x0078, 0x2FCC, 0x4B13,  0x042A}, {0x0074, 0x2F6C, 0x4B5F,  0x0441},
            {0x006F, 0x2F0D, 0x4BAC,  0x0458}, {0x006B, 0x2EAE, 0x4BF7,  0x0470},
            {0x0067, 0x2E4F, 0x4C42,  0x0488}, {0x0063, 0x2DF0, 0x4C8D,  0x04A0},
            {0x005F, 0x2D91, 0x4CD7,  0x04B9}, {0x005B, 0x2D33, 0x4D20,  0x04D2},
            {0x0057, 0x2CD4, 0x4D68,  0x04EC}, {0x0054, 0x2C76, 0x4DB0,  0x0506},
            {0x0050, 0x2C18, 0x4DF7,  0x0520}, {0x004D, 0x2BBA, 0x4E3E,  0x053B},
            {0x0049, 0x2B5C, 0x4E84,  0x0556}, {0x0046, 0x2AFF, 0x4EC9,  0x0572},
            {0x0043, 0x2AA1, 0x4F0E,  0x058E}, {0x0040, 0x2A44, 0x4F52,  0x05AA},
            {0x003D, 0x29E7, 0x4F95,  0x05C7}, {0x003A, 0x298B, 0x4FD7,  0x05E4},
            {0x0038, 0x292E, 0x5019,  0x0601}, {0x0035, 0x28D2, 0x505A,  0x061F},
            {0x0033, 0x2876, 0x509A,  0x063E}, {0x0030, 0x281A, 0x50DA,  0x065C},
            {0x002E, 0x27BE, 0x5118,  0x067C}, {0x002C, 0x2763, 0x5156,  0x069B},
            {0x0029, 0x2708, 0x5194,  0x06BB}, {0x0027, 0x26AD, 0x51D0,  0x06DC},
            {0x0025, 0x2653, 0x520C,  0x06FD}, {0x0023, 0x25F8, 0x5247,  0x071E},
            {0x0021, 0x259E, 0x5281,  0x0740}, {0x0020, 0x2545, 0x52BA,  0x0762},
            {0x001E, 0x24EB, 0x52F3,  0x0784}, {0x001C, 0x2492, 0x532A,  0x07A7},
            {0x001B, 0x2439, 0x5361,  0x07CB}, {0x0019, 0x23E1, 0x5397,  0x07EF},
            {0x0018, 0x2389, 0x53CC,  0x0813}, {0x0016, 0x2331, 0x5401,  0x0838},
            {0x0015, 0x22DA, 0x5434,  0x085D}, {0x0013, 0x2282, 0x5467,  0x0883},
            {0x0012, 0x222C, 0x5499,  0x08A9}, {0x0011, 0x21D5, 0x54CA,  0x08D0},
            {0x0010, 0x217F, 0x54FA,  0x08F7}, {0x000F, 0x2129, 0x5529,  0x091E},
            {0x000E, 0x20D4, 0x5558,  0x0946}, {0x000D, 0x207F, 0x5585,  0x096F},
            {0x000C, 0x202A, 0x55B2,  0x0998}, {0x000B, 0x1FD6, 0x55DE,  0x09C1},
            {0x000A, 0x1F82, 0x5609,  0x09EB}, {0x0009, 0x1F2F, 0x5632,  0x0A16},
            {0x0009, 0x1EDC, 0x565B,  0x0A40}, {0x0008, 0x1E89, 0x5684,  0x0A6C},
            {0x0007, 0x1E37, 0x56AB,  0x0A98}, {0x0007, 0x1DE5, 0x56D1,  0x0AC4},
            {0x0006, 0x1D93, 0x56F6,  0x0AF1}, {0x0005, 0x1D42, 0x571B,  0x0B1E},
            {0x0005, 0x1CF1, 0x573E,  0x0B4C}, {0x0004, 0x1CA1, 0x5761,  0x0B7A},
            {0x0004, 0x1C51, 0x5782,  0x0BA9}, {0x0003, 0x1C02, 0x57A3,  0x0BD8},
            {0x0003, 0x1BB3, 0x57C3,  0x0C07}, {0x0003, 0x1B64, 0x57E2,  0x0C38},
            {0x0002, 0x1B16, 0x57FF,  0x0C68}, {0x0002, 0x1AC8, 0x581C,  0x0C99},
            {0x0002, 0x1A7B, 0x5838,  0x0CCB}, {0x0001, 0x1A2E, 0x5853,  0x0CFD},
            {0x0001, 0x19E2, 0x586D,  0x0D30}, {0x0001, 0x1996, 0x5886,  0x0D63},
            {0x0001, 0x194B, 0x589E,  0x0D97}, {0x0000, 0x1900, 0x58B5,  0x0DCB},
            {0x0000, 0x18B5, 0x58CB,  0x0E00}, {0x0000, 0x186B, 0x58E0,  0x0E35},
            {0x0000, 0x1821, 0x58F4,  0x0E6B}, {0x0000, 0x17D8, 0x5907,  0x0EA1},
            {0x0000, 0x1790, 0x5919,  0x0ED7}, {0x0000, 0x1747, 0x592A,  0x0F0F},
            {-0x0001, 0x1700, 0x593A, 0x0F46}, {-0x0001, 0x16B9, 0x5949, 0x0F7F},
            {-0x0001, 0x1672, 0x5958, 0x0FB7}, {-0x0001, 0x162C, 0x5965, 0x0FF1},
            {-0x0001, 0x15E6, 0x5971, 0x102A}, {-0x0001, 0x15A0, 0x597C, 0x1065},
            {-0x0001, 0x155C, 0x5986, 0x109F}, {-0x0001, 0x1517, 0x598F, 0x10DB},
            {-0x0001, 0x14D4, 0x5997, 0x1116}, {-0x0001, 0x1490, 0x599E, 0x1153},
            {-0x0001, 0x144D, 0x59A4, 0x118F}, {-0x0001, 0x140B, 0x59A9, 0x11CD},
            {-0x0001, 0x13C9, 0x59AD, 0x120B}, {-0x0001, 0x1388, 0x59B0, 0x1249},
            {-0x0001, 0x1347, 0x59B2, 0x1288}, {-0x0001, 0x1307, 0x59B3, 0x12C7}
        };

        struct Spu2Synth
        {
            static constexpr size_t kRamSize = 2u * 1024u * 1024u;
            static constexpr uint32_t kRamMask = static_cast<uint32_t>(kRamSize - 1u);

            std::mutex mutex;
            std::vector<uint8_t> ram;
            std::array<Spu2CoreState, 2> cores{};
            std::array<uint16_t, 0x400> rawRegs{};
            uint16_t irqInfo = 0u;
            float limiterGain = 1.0f;
            float dcPrevInL = 0.0f;
            float dcPrevInR = 0.0f;
            float dcPrevOutL = 0.0f;
            float dcPrevOutR = 0.0f;
            float shelfLpL = 0.0f;
            float shelfLpR = 0.0f;
            uint32_t ditherState = 0x12345678u;
            std::atomic<bool> irqPending{false};
            std::atomic<uint64_t> dmaBytes{0};
            std::atomic<uint64_t> keyOnCount{0};
            std::atomic<uint64_t> nonZeroSamples{0};
            std::atomic<uint64_t> heliMuteCount{0};
            std::atomic<uint64_t> iopSamplePos{0};
            std::atomic<bool> iopClockSeen{false};
            uint64_t sweepSamplePos = 0ull;

            struct AudioDiagState
            {
                std::FILE *wavFinal = nullptr;
                std::FILE *wavCore0 = nullptr;
                std::FILE *wavCore1 = nullptr;
                std::FILE *peaksCsv = nullptr;
                bool wavOpenTried = false;
                uint32_t wavBytesFinal = 0u;
                uint32_t wavBytesCore0 = 0u;
                uint32_t wavBytesCore1 = 0u;

                uint64_t totalMixedSamples = 0ull;
                std::chrono::steady_clock::time_point startTime{};
                std::chrono::steady_clock::time_point lastCbTime{};
                std::chrono::steady_clock::time_point lastLogTime{};
                bool cbInit = false;

                uint32_t cbCount = 0u;
                uint32_t cbSlowOver50 = 0u;
                double cbDtSumMs = 0.0;
                double cbDtMinMs = 1.0e9;
                double cbDtMaxMs = 0.0;
                double lockUsSum = 0.0;
                double lockUsMax = 0.0;

                uint32_t kon[2]{};
                uint32_t koff[2]{};
                uint32_t rapidRekey[2]{};
                uint32_t konStaleLsax[2]{};
                uint32_t wraps[2]{};
                uint32_t minLoopBlk[2]{UINT32_MAX, UINT32_MAX};
                uint32_t dmaHits[2]{};
                uint32_t dmaHitLogCount = 0u;
                uint32_t overloadLogCount = 0u;
                double lastOverloadLogSec = -10.0;
                float maxDeclick = 0.0f;

                float peakPre = 0.0f;
                float peakC0 = 0.0f;
                float peakC1 = 0.0f;
                uint64_t limitHits = 0ull;
                uint64_t totalSamplesInSec = 0ull;
                uint64_t stepSpikes = 0ull;
                int16_t prevOutL = 0;
                int16_t prevOutR = 0;
                uint32_t maxAct0 = 0u;
                uint32_t maxAct1 = 0u;

                std::vector<int16_t> bufC0;
                std::vector<int16_t> bufC1;
                std::mutex diagIoMutex;

                static void writeWavHeader(std::FILE *f, uint32_t dataBytes)
                {
                    if (!f)
                        return;
                    const uint32_t riffSize = 36u + dataBytes;
                    const uint16_t audioFmt = 1u;
                    const uint16_t channels = 2u;
                    const uint32_t sampleRate = 48000u;
                    const uint32_t byteRate = 48000u * 2u * 2u;
                    const uint16_t blockAlign = 4u;
                    const uint16_t bitsPerSample = 16u;
                    const uint32_t fmtSize = 16u;
                    uint8_t hdr[44]{};
                    std::memcpy(hdr + 0, "RIFF", 4);
                    std::memcpy(hdr + 4, &riffSize, 4);
                    std::memcpy(hdr + 8, "WAVEfmt ", 8);
                    std::memcpy(hdr + 16, &fmtSize, 4);
                    std::memcpy(hdr + 20, &audioFmt, 2);
                    std::memcpy(hdr + 22, &channels, 2);
                    std::memcpy(hdr + 24, &sampleRate, 4);
                    std::memcpy(hdr + 28, &byteRate, 4);
                    std::memcpy(hdr + 32, &blockAlign, 2);
                    std::memcpy(hdr + 34, &bitsPerSample, 2);
                    std::memcpy(hdr + 36, "data", 4);
                    std::memcpy(hdr + 40, &dataBytes, 4);
                    std::fwrite(hdr, 1, sizeof(hdr), f);
                }

                static void patchAndFlushWav(std::FILE *f, uint32_t dataBytes)
                {
                    if (!f)
                        return;
                    const uint32_t riffSize = 36u + dataBytes;
                    std::fseek(f, 4, SEEK_SET);
                    std::fwrite(&riffSize, 4, 1, f);
                    std::fseek(f, 40, SEEK_SET);
                    std::fwrite(&dataBytes, 4, 1, f);
                    std::fseek(f, 0, SEEK_END);
                    std::fflush(f);
                }

                void closeAll()
                {
                    std::lock_guard<std::mutex> ioLock(diagIoMutex);
                    if (wavFinal)
                    {
                        patchAndFlushWav(wavFinal, wavBytesFinal);
                        std::fclose(wavFinal);
                        wavFinal = nullptr;
                    }
                    if (wavCore0)
                    {
                        patchAndFlushWav(wavCore0, wavBytesCore0);
                        std::fclose(wavCore0);
                        wavCore0 = nullptr;
                    }
                    if (wavCore1)
                    {
                        patchAndFlushWav(wavCore1, wavBytesCore1);
                        std::fclose(wavCore1);
                        wavCore1 = nullptr;
                    }
                    if (peaksCsv)
                    {
                        std::fflush(peaksCsv);
                        std::fclose(peaksCsv);
                        peaksCsv = nullptr;
                    }
                }

                ~AudioDiagState()
                {
                    closeAll();
                }

                void ensureWavOpen()
                {
                    if (wavOpenTried)
                        return;
                    wavOpenTried = true;
                    const char *base = spu2AudioWavBase();
                    if (!base)
                        return;
                    const std::string b(base);
                    auto openWav = [](const std::string &path) -> std::FILE *
                    {
                        std::FILE *f = std::fopen(path.c_str(), "wb");
                        if (f)
                            writeWavHeader(f, 0u);
                        return f;
                    };
                    wavFinal = openWav(b + "_final.wav");
                    wavCore0 = openWav(b + "_core0.wav");
                    wavCore1 = openWav(b + "_core1.wav");
                    peaksCsv = std::fopen((b + "_peaks.csv").c_str(), "w");
                    if (peaksCsv)
                    {
                        std::fprintf(peaksCsv, "t_sec,frames,cb_dt_ms,lock_us,peak_pre,peak_c0,peak_c1,limit_frac,step_spikes,active_c0,active_c1\n");
                    }
                    wavBytesFinal = wavBytesCore0 = wavBytesCore1 = 0u;
                }

                void resetSecCounters()
                {
                    cbCount = cbSlowOver50 = 0u;
                    cbDtSumMs = 0.0;
                    cbDtMinMs = 1.0e9;
                    cbDtMaxMs = 0.0;
                    lockUsSum = lockUsMax = 0.0;
                    kon[0] = kon[1] = koff[0] = koff[1] = 0u;
                    rapidRekey[0] = rapidRekey[1] = konStaleLsax[0] = konStaleLsax[1] = 0u;
                    wraps[0] = wraps[1] = dmaHits[0] = dmaHits[1] = 0u;
                    minLoopBlk[0] = minLoopBlk[1] = UINT32_MAX;
                    maxDeclick = 0.0f;
                    peakPre = peakC0 = peakC1 = 0.0f;
                    limitHits = totalSamplesInSec = stepSpikes = 0ull;
                    maxAct0 = maxAct1 = 0u;
                }
            } diag{};

            Spu2Synth() : ram(kRamSize, 0u) {}

            static bool stepAdsrRate(int32_t rate, bool decreasing, bool exponential, int32_t &counter, int32_t &level)
            {
                if (rate >= 127)
                    return false;
                const int32_t effRate = (exponential && !decreasing && level >= 0x6000)
                                            ? std::min(rate + 8, 127)
                                            : rate;
                if (effRate >= 127)
                    return false;
                int32_t step = 7 - (effRate & 3);
                if (decreasing)
                    step = ~step;
                const int32_t shift = effRate >> 2;
                int32_t delta = 0;
                if (shift < 11)
                {
                    delta = step << (11 - shift);
                    if (decreasing && exponential)
                        delta = (delta * std::max(level, 1)) >> 15;
                }
                else
                {
                    const int32_t thresh = 1 << std::min(shift - 11, 20);
                    if (++counter < thresh)
                        return false;
                    counter = 0;
                    delta = (decreasing && exponential) ? ((step * std::max(level, 1)) >> 15) : step;
                }
                if (decreasing && level > 0 && delta >= 0)
                    delta = -1;
                level = std::clamp(level + delta, 0, 0x7FFF);
                return true;
            }

            static void stepVoiceEnvelope(Spu2Voice &voice)
            {
                const uint16_t effAdsr1 = (voice.adsr1 != 0u) ? voice.adsr1 : 0x00FFu;
                switch (voice.envPhase)
                {
                case AdsrPhase::Attack:
                {
                    const int32_t ar = static_cast<int32_t>((effAdsr1 >> 8u) & 0x7Fu);
                    const bool am = (effAdsr1 & 0x8000u) != 0u;
                    stepAdsrRate(ar, false, am, voice.envCounter, voice.envLevel);
                    if (voice.envLevel >= 0x7FFF)
                    {
                        voice.envLevel = 0x7FFF;
                        voice.envCounter = 0;
                        voice.envPhase = AdsrPhase::Decay;
                    }
                    break;
                }
                case AdsrPhase::Decay:
                {
                    const int32_t dr = static_cast<int32_t>((effAdsr1 >> 4u) & 0x0Fu) << 2;
                    const int32_t sustainTarget = std::min<int32_t>(
                        0x7FFF,
                        (static_cast<int32_t>(effAdsr1 & 0x0Fu) + 1) << 11);
                    if (voice.envLevel > sustainTarget)
                        stepAdsrRate(dr, true, true, voice.envCounter, voice.envLevel);
                    if (voice.envLevel <= sustainTarget)
                    {
                        voice.envLevel = sustainTarget;
                        voice.envCounter = 0;
                        voice.envPhase = AdsrPhase::Sustain;
                    }
                    break;
                }
                case AdsrPhase::Sustain:
                {
                    const int32_t sr = static_cast<int32_t>((voice.adsr2 >> 6u) & 0x7Fu);
                    const bool dec = (voice.adsr2 & 0x4000u) != 0u;
                    const bool exp = (voice.adsr2 & 0x8000u) != 0u;
                    stepAdsrRate(sr, dec, exp, voice.envCounter, voice.envLevel);
                    break;
                }
                case AdsrPhase::Release:
                {
                    const int32_t rr = static_cast<int32_t>(voice.adsr2 & 0x1Fu) << 2;
                    const bool exp = (voice.adsr2 & 0x0020u) != 0u;
                    stepAdsrRate(rr, true, exp, voice.envCounter, voice.envLevel);
                    if (voice.envLevel <= 0)
                    {
                        voice.envLevel = 0;
                        voice.env = 0.0f;
                        voice.envCounter = 0;
                        voice.envPhase = AdsrPhase::Off;
                        voice.active = false;
                        voice.releasing = false;
                        return;
                    }
                    break;
                }
                case AdsrPhase::Off:
                default:
                    voice.envLevel = 0;
                    voice.env = 0.0f;
                    return;
                }
                voice.env = static_cast<float>(voice.envLevel) * (1.0f / 32767.0f);
            }

            void reset()
            {
                std::lock_guard<std::mutex> lock(mutex);
                diag.closeAll();
                diag.wavOpenTried = false;
                diag.totalMixedSamples = 0ull;
                diag.cbInit = false;
                diag.dmaHitLogCount = 0u;
                diag.overloadLogCount = 0u;
                diag.lastOverloadLogSec = -10.0;
                diag.prevOutL = diag.prevOutR = 0;
                diag.resetSecCounters();
                std::fill(ram.begin(), ram.end(), uint8_t{0});
                cores = {};
                rawRegs.fill(0u);
                irqInfo = 0u;
                limiterGain = 1.0f;
                dcPrevInL = 0.0f;
                dcPrevInR = 0.0f;
                dcPrevOutL = 0.0f;
                dcPrevOutR = 0.0f;
                shelfLpL = 0.0f;
                shelfLpR = 0.0f;
                ditherState = 0x12345678u;
                sweepSamplePos = 0ull;
                iopSamplePos.store(0, std::memory_order_relaxed);
                iopClockSeen.store(false, std::memory_order_relaxed);
                irqPending.store(false, std::memory_order_relaxed);
                dmaBytes.store(0, std::memory_order_relaxed);
                keyOnCount.store(0, std::memory_order_relaxed);
                nonZeroSamples.store(0, std::memory_order_relaxed);
                heliMuteCount.store(0, std::memory_order_relaxed);
            }

            void triggerIrqa(uint32_t coreIdx, uint32_t addr, const char *src)
            {
                const uint32_t c = coreIdx & 1u;
                const uint16_t bit = (c == 0u) ? 0x0004u : 0x0008u;
                if ((irqInfo & bit) != 0u)
                    return;
                irqInfo |= bit;
                irqPending.store(true, std::memory_order_release);
                static const bool logAudio = (std::getenv("MSAE_AUDIO_LOG") != nullptr);
                if (logAudio)
                {
                    static uint32_t irqaLogCount = 0u;
                    if (++irqaLogCount <= 24u)
                    {
                        std::fprintf(stderr,
                                     "[spu2:irqa] core=%u src=%s addr=0x%05x irqa=0x%05x attr=0x%04x\n",
                                     c, src, addr, cores[c].irqAddr, cores[c].attr);
                    }
                }
            }

            static void stepCoreNoise(Spu2CoreState &core)
            {
                static constexpr uint8_t kNoiseAdd[64] = {
                    1, 0, 0, 1, 0, 1, 1, 0,
                    1, 0, 0, 1, 0, 1, 1, 0,
                    1, 0, 0, 1, 0, 1, 1, 0,
                    1, 0, 0, 1, 0, 1, 1, 0,
                    0, 1, 1, 0, 1, 0, 0, 1,
                    0, 1, 1, 0, 1, 0, 0, 1,
                    0, 1, 1, 0, 1, 0, 0, 1,
                    0, 1, 1, 0, 1, 0, 0, 1};
                static constexpr uint16_t kNoiseFreqAdd[5] = {0u, 84u, 140u, 180u, 210u};
                const uint32_t noiseClk = (core.attr >> 8u) & 0x3Fu;
                const uint32_t level = (0x8000u >> (noiseClk >> 2u)) << 16u;
                core.noiseCnt += 0x10000u;
                core.noiseCnt += kNoiseFreqAdd[noiseClk & 3u];
                if ((core.noiseCnt & 0xFFFFu) >= kNoiseFreqAdd[4])
                {
                    core.noiseCnt += 0x10000u;
                    core.noiseCnt -= kNoiseFreqAdd[noiseClk & 3u];
                }
                if (core.noiseCnt >= level)
                {
                    while (core.noiseCnt >= level)
                        core.noiseCnt -= level;
                    core.noiseOut = static_cast<uint16_t>((core.noiseOut << 1u) | kNoiseAdd[(core.noiseOut >> 10u) & 63u]);
                }
            }

            void decodeAdpcmBlock(Spu2Voice &voice, uint32_t halfwordAddr, uint32_t &coreEndx, uint32_t voiceBit, uint32_t coreIdx)
            {
                static constexpr int32_t kFilter0[5] = {0, 60, 115, 98, 122};
                static constexpr int32_t kFilter1[5] = {0, 0, -52, -55, -60};

                for (uint32_t ic = 0u; ic < 2u; ++ic)
                {
                    const Spu2CoreState &irqCore = cores[ic];
                    if ((irqCore.attr & 0x40u) != 0u &&
                        ((irqCore.irqAddr & 0xFFFF8u) == (halfwordAddr & 0xFFFF8u)))
                    {
                        triggerIrqa(ic, halfwordAddr, "voice");
                    }
                }

                const uint32_t byteAddr = (halfwordAddr * 2u) & (kRamMask & ~0xFu);
                const uint8_t b0 = ram[byteAddr];
                const uint8_t flags = ram[byteAddr + 1u];

                const int32_t rawShift = static_cast<int32_t>(b0 & 0x0Fu) + 16;
                int filter = (b0 >> 4u) & 0x0Fu;
                if (filter > 4)
                    filter = 0;

                if ((flags & 0x04u) != 0u && !voice.lsaxWritten)
                {
                    voice.loopAddr = halfwordAddr & 0xFFFF8u;
                }

                const int32_t f0 = kFilter0[filter];
                const int32_t f1 = kFilter1[filter];
                int32_t s1 = voice.prev1;
                int32_t s2 = voice.prev2;

                for (int i = 0; i < 14; ++i)
                {
                    const uint8_t byte = ram[byteAddr + 2u + static_cast<uint32_t>(i)];
                    for (int n = 0; n < 2; ++n)
                    {
                        int32_t nibble = (n == 0) ? (byte & 0x0Fu) : ((byte >> 4u) & 0x0Fu);
                        if (nibble >= 8)
                            nibble -= 16;
                        const int32_t data = static_cast<int32_t>(static_cast<uint32_t>(nibble) << 28u);
                        int32_t sample = (data >> rawShift) + ((s1 * f0 + s2 * f1 + 32) >> 6);
                        if (sample > 32767)
                            sample = 32767;
                        else if (sample < -32768)
                            sample = -32768;
                        voice.blockPcm[i * 2 + n] = static_cast<int16_t>(sample);
                        s2 = s1;
                        s1 = sample;
                    }
                }
                voice.prev1 = s1;
                voice.prev2 = s2;

                voice.curAddr = (halfwordAddr + 8u) & 0xFFFFFu;
                if ((flags & 0x01u) != 0u)
                {
                    coreEndx |= voiceBit;
                    if ((flags & 0x02u) != 0u)
                    {
                        voice.curAddr = voice.loopAddr & 0xFFFF8u;
                        if (spu2AudioDiagEnabled() || spu2AudioWavBase() != nullptr)
                        {
                            const uint32_t c = coreIdx & 1u;
                            ++diag.wraps[c];
                            ++voice.wrapsInSec;
                            const uint32_t loopBase = voice.loopAddr & 0xFFFF8u;
                            if (halfwordAddr >= loopBase)
                            {
                                const uint32_t blkLen = ((halfwordAddr - loopBase) >> 3u) + 1u;
                                if (blkLen < diag.minLoopBlk[c])
                                    diag.minLoopBlk[c] = blkLen;
                            }
                        }
                    }
                    else
                    {
                        voice.endPending = true;
                    }
                }
            }

            void stepAllVolSweepsUnlocked(uint32_t steps)
            {
                for (uint32_t step = 0u; step < steps; ++step)
                {
                    for (uint32_t c = 0u; c < 2u; ++c)
                    {
                        Spu2CoreState &core = cores[c];
                        core.mvolStateL.stepSweep();
                        core.mvolStateR.stepSweep();
                        core.masterL = core.mvolStateL.gain;
                        core.masterR = core.mvolStateR.gain;
                        for (uint32_t v = 0u; v < 24u; ++v)
                        {
                            Spu2Voice &voice = core.voices[v];
                            if (!voice.active &&
                                (voice.volStateL.raw & 0x8000u) == 0u &&
                                (voice.volStateR.raw & 0x8000u) == 0u)
                            {
                                continue;
                            }
                            voice.volStateL.stepSweep();
                            voice.volStateR.stepSweep();
                            voice.gainL = voice.volStateL.gain;
                            voice.gainR = voice.volStateR.gain;
                        }
                    }
                }
            }

            void flushIopVolSweepsUnlocked()
            {
                if (!iopClockSeen.load(std::memory_order_acquire))
                    return;
                const uint64_t targetPos = iopSamplePos.load(std::memory_order_acquire);
                if (targetPos <= sweepSamplePos)
                    return;
                const uint64_t delta = targetPos - sweepSamplePos;
                sweepSamplePos = targetPos;
                stepAllVolSweepsUnlocked(static_cast<uint32_t>(std::min<uint64_t>(delta, 4096ull)));
            }

            uint16_t readReg16Unlocked(uint32_t phys)
            {
                const uint32_t offset = phys - IopMemory::Spu2Base;
                if (offset >= 0x800u)
                    return 0u;

                if (offset < 0x760u)
                {
                    const uint32_t coreIdx = (offset >= 0x400u) ? 1u : 0u;
                    const uint32_t cOff = offset - coreIdx * 0x400u;
                    Spu2CoreState &core = cores[coreIdx];

                    if (cOff < 0x180u)
                    {
                        const uint32_t v = cOff >> 4u;
                        const uint32_t sub = cOff & 0xEu;
                        if (v < 24u)
                        {
                            const Spu2Voice &voice = core.voices[v];
                            if (sub == 0xAu)
                                return static_cast<uint16_t>(std::clamp(voice.envLevel, 0, 0x7FFF));
                            if (sub == 0xCu)
                            {
                                flushIopVolSweepsUnlocked();
                                return static_cast<uint16_t>(std::clamp(std::abs(voice.volStateL.level), 0, 0x7FFF));
                            }
                            if (sub == 0xEu)
                            {
                                flushIopVolSweepsUnlocked();
                                return static_cast<uint16_t>(std::clamp(std::abs(voice.volStateR.level), 0, 0x7FFF));
                            }
                        }
                    }
                    else if (cOff >= 0x1C0u && cOff < 0x2E0u)
                    {
                        const uint32_t rel = cOff - 0x1C0u;
                        const uint32_t v = rel / 12u;
                        const uint32_t sub = rel % 12u;
                        if (v < 24u)
                        {
                            const Spu2Voice &voice = core.voices[v];
                            switch (sub)
                            {
                            case 0x0u: return static_cast<uint16_t>((voice.ssa >> 16u) & 0xFu);
                            case 0x2u: return static_cast<uint16_t>(voice.ssa & 0xFFFFu);
                            case 0x4u: return static_cast<uint16_t>((voice.loopAddr >> 16u) & 0xFu);
                            case 0x6u: return static_cast<uint16_t>(voice.loopAddr & 0xFFFFu);
                            case 0x8u: return static_cast<uint16_t>((voice.curAddr >> 16u) & 0xFu);
                            case 0xAu: return static_cast<uint16_t>(voice.curAddr & 0xFFFFu);
                            default: break;
                            }
                        }
                    }
                    else if (cOff == 0x19Au)
                    {
                        return core.attr;
                    }
                    else if (cOff == 0x19Cu)
                    {
                        return static_cast<uint16_t>((core.irqAddr >> 16u) & 0xFu);
                    }
                    else if (cOff == 0x19Eu)
                    {
                        return static_cast<uint16_t>(core.irqAddr & 0xFFFFu);
                    }
                    else if (cOff == 0x340u)
                    {
                        return static_cast<uint16_t>(core.endx & 0xFFFFu);
                    }
                    else if (cOff == 0x342u)
                    {
                        return static_cast<uint16_t>((core.endx >> 16u) & 0xFFu);
                    }
                    else if (cOff == 0x344u)
                    {
                        return core.statx;
                    }
                }
                if (offset == 0x7C2u)
                    return irqInfo;
                return rawRegs[offset >> 1u];
            }

            uint16_t readReg16(uint32_t phys)
            {
                std::lock_guard<std::mutex> lock(mutex);
                return readReg16Unlocked(phys);
            }

            uint32_t readReg32(uint32_t phys)
            {
                std::lock_guard<std::mutex> lock(mutex);
                const uint32_t lo = readReg16Unlocked(phys);
                const uint32_t hi = readReg16Unlocked(phys + 2u);
                return lo | (hi << 16u);
            }

            void writeReg16Unlocked(uint32_t phys, uint16_t value)
            {
                const uint32_t offset = phys - IopMemory::Spu2Base;
                if (offset >= 0x800u)
                    return;
                rawRegs[offset >> 1u] = value;

                if (offset == 0x760u)
                {
                    flushIopVolSweepsUnlocked();
                    cores[0].mvolL = value;
                    cores[0].mvolStateL.set(value);
                    cores[0].masterL = cores[0].mvolStateL.gain;
                    return;
                }
                if (offset == 0x762u)
                {
                    flushIopVolSweepsUnlocked();
                    cores[0].mvolR = value;
                    cores[0].mvolStateR.set(value);
                    cores[0].masterR = cores[0].mvolStateR.gain;
                    return;
                }
                if (offset == 0x768u)
                {
                    cores[0].avolL = value;
                    return;
                }
                if (offset == 0x76Au)
                {
                    cores[0].avolR = value;
                    return;
                }
                if (offset == 0x788u)
                {
                    flushIopVolSweepsUnlocked();
                    cores[1].mvolL = value;
                    cores[1].mvolStateL.set(value);
                    cores[1].masterL = cores[1].mvolStateL.gain;
                    return;
                }
                if (offset == 0x78Au)
                {
                    flushIopVolSweepsUnlocked();
                    cores[1].mvolR = value;
                    cores[1].mvolStateR.set(value);
                    cores[1].masterR = cores[1].mvolStateR.gain;
                    return;
                }
                if (offset == 0x790u)
                {
                    cores[1].avolL = value;
                    return;
                }
                if (offset == 0x792u)
                {
                    cores[1].avolR = value;
                    return;
                }
                if (offset == 0x7C2u)
                {
                    irqInfo = (value == 0u)
                                  ? static_cast<uint16_t>(irqInfo & ~0x000Cu)
                                  : static_cast<uint16_t>(irqInfo & ~static_cast<uint16_t>(value & 0x000Cu));
                    return;
                }
                if (offset >= 0x760u)
                    return;

                const uint32_t coreIdx = (offset >= 0x400u) ? 1u : 0u;
                const uint32_t cOff = offset - coreIdx * 0x400u;
                Spu2CoreState &core = cores[coreIdx];

                if (cOff < 0x180u)
                {
                    const uint32_t v = cOff >> 4u;
                    const uint32_t sub = cOff & 0xEu;
                    if (v < 24u)
                    {
                        Spu2Voice &voice = core.voices[v];
                        switch (sub)
                        {
                        case 0x0u:
                            flushIopVolSweepsUnlocked();
                            voice.volL = value;
                            voice.volStateL.set(value);
                            voice.gainL = voice.volStateL.gain;
                            break;
                        case 0x2u:
                            flushIopVolSweepsUnlocked();
                            voice.volR = value;
                            voice.volStateR.set(value);
                            voice.gainR = voice.volStateR.gain;
                            break;
                        case 0x4u:
                            voice.pitch = value;
                            break;
                        case 0x6u:
                            voice.adsr1 = value;
                            break;
                        case 0x8u:
                            voice.adsr2 = value;
                            break;
                        default:
                            break;
                        }
                    }
                    return;
                }

                if (cOff >= 0x1C0u && cOff < 0x2E0u)
                {
                    const uint32_t rel = cOff - 0x1C0u;
                    const uint32_t v = rel / 12u;
                    const uint32_t sub = rel % 12u;
                    if (v < 24u)
                    {
                        Spu2Voice &voice = core.voices[v];
                        switch (sub)
                        {
                        case 0x0u:
                            voice.ssa = (voice.ssa & 0x0000FFFFu) | ((static_cast<uint32_t>(value) & 0xFu) << 16u);
                            voice.lsaxWritten = false;
                            voice.lsaxWrittenSinceLastKon = false;
                            break;
                        case 0x2u:
                            voice.ssa = (voice.ssa & 0x000F0000u) | value;
                            voice.lsaxWritten = false;
                            voice.lsaxWrittenSinceLastKon = false;
                            break;
                        case 0x4u:
                            voice.lsax = (voice.lsax & 0x0000FFFFu) | ((static_cast<uint32_t>(value) & 0xFu) << 16u);
                            voice.loopAddr = voice.lsax & 0xFFFF8u;
                            voice.lsaxWritten = true;
                            voice.lsaxWrittenSinceLastKon = true;
                            break;
                        case 0x6u:
                            voice.lsax = (voice.lsax & 0x000F0000u) | value;
                            voice.loopAddr = voice.lsax & 0xFFFF8u;
                            voice.lsaxWritten = true;
                            voice.lsaxWrittenSinceLastKon = true;
                            break;
                        default:
                            break;
                        }
                    }
                    return;
                }

                auto triggerKeyOn = [&](uint32_t mask, uint32_t baseVoice)
                {
                    const bool collectDiag = spu2AudioDiagEnabled() || spu2AudioWavBase() != nullptr;
                    for (uint32_t bit = 0u; bit < 16u && baseVoice + bit < 24u; ++bit)
                    {
                        if ((mask & (1u << bit)) == 0u)
                            continue;
                        const uint32_t v = baseVoice + bit;
                        Spu2Voice &voice = core.voices[v];
                        if (collectDiag)
                        {
                            const uint32_t c = coreIdx & 1u;
                            ++diag.kon[c];
                            if (voice.active && voice.env > 0.05f &&
                                (diag.totalMixedSamples - voice.lastKonSample) < 1200ull)
                            {
                                ++diag.rapidRekey[c];
                            }
                            if (voice.active)
                            {
                                const float dc = std::fabs(voice.lastOutL) + std::fabs(voice.lastOutR);
                                if (dc > diag.maxDeclick)
                                    diag.maxDeclick = dc;
                            }
                            if (voice.lsaxWritten && !voice.lsaxWrittenSinceLastKon)
                                ++diag.konStaleLsax[c];
                            voice.lastKonSample = diag.totalMixedSamples;
                        }
                        voice.lsaxWrittenSinceLastKon = false;
                        if (voice.active && (voice.lastOutL != 0.0f || voice.lastOutR != 0.0f))
                        {
                            voice.declickL += voice.lastOutL;
                            voice.declickR += voice.lastOutR;
                        }
                        voice.curAddr = voice.ssa & 0xFFFF8u;
                        voice.loopAddr = voice.lsax & 0xFFFF8u;
                        voice.prev1 = 0;
                        voice.prev2 = 0;
                        voice.hist[0] = 0;
                        voice.hist[1] = 0;
                        voice.hist[2] = 0;
                        voice.hist[3] = 0;
                        voice.outX = 0;
                        voice.sampleIdx = 28;
                        voice.frac = 0u;
                        voice.envLevel = 1;
                        voice.envCounter = 0;
                        voice.envPhase = AdsrPhase::Attack;
                        voice.active = true;
                        voice.releasing = false;
                        voice.endPending = false;
                        voice.firstBlock = true;
                        stepVoiceEnvelope(voice);
                        if (voice.envLevel <= 0)
                        {
                            voice.envLevel = 1;
                            voice.env = 1.0f / 32767.0f;
                        }
                        core.endx &= ~(1u << v);
                        keyOnCount.fetch_add(1u, std::memory_order_relaxed);
                        const Spu2AudioConfig &cfg = spu2AudioConfig();
                        const uint32_t bAddr = (voice.ssa * 2u) & (kRamMask & ~0xFu);
                        voice.muted = false;
                        const uint64_t targetHeliHash =
                            (spu2HeliSignatureOverride() != 0ull) ? spu2HeliSignatureOverride() : kHeliAdpcmHash;
                        if ((coreIdx & 1u) == 0u && cfg.muteHeli &&
                            fnv1a64SpuRam(ram, bAddr, kHeliSigBytes) == targetHeliHash)
                        {
                            voice.muted = true;
                            heliMuteCount.fetch_add(1u, std::memory_order_relaxed);
                            if (spu2AudioDiagEnabled() || std::getenv("MSAE_AUDIO_LOG") != nullptr)
                            {
                                static uint32_t heliLogCount = 0u;
                                if (++heliLogCount <= 32u)
                                {
                                    std::fprintf(stderr,
                                                 "[spu2:heli-mute] core=0 v=%u ssa=0x%05x pitch=0x%04x vol=(0x%04x,0x%04x)\n",
                                                 v, voice.ssa, voice.pitch, voice.volL, voice.volR);
                                }
                            }
                        }
                        static const bool logAudio = (std::getenv("MSAE_AUDIO_LOG") != nullptr);
                        if (logAudio)
                        {
                            static uint32_t konLogIdx = 0u;
                            ++konLogIdx;
                            if (konLogIdx <= 64u)
                            {
                                std::fprintf(stderr,
                                             "[spu2:c%u:kon] #%u v=%u ssa=0x%05x lsax=0x%05x pitch=0x%04x vol=(0x%04x,0x%04x) adsr=(0x%04x,0x%04x) b0=%02x fl=%02x\n",
                                             coreIdx, konLogIdx, v, voice.ssa, voice.lsax, voice.pitch,
                                             voice.volL, voice.volR, voice.adsr1, voice.adsr2,
                                             ram[bAddr], ram[bAddr + 1u]);
                            }
                        }
                    }
                };

                auto triggerKeyOff = [&](uint32_t mask, uint32_t baseVoice)
                {
                    const bool collectDiag = spu2AudioDiagEnabled() || spu2AudioWavBase() != nullptr;
                    for (uint32_t bit = 0u; bit < 16u && baseVoice + bit < 24u; ++bit)
                    {
                        if ((mask & (1u << bit)) == 0u)
                            continue;
                        if (collectDiag)
                            ++diag.koff[coreIdx & 1u];
                        Spu2Voice &voice = core.voices[baseVoice + bit];
                        if (voice.active && !voice.releasing)
                        {
                            voice.releasing = true;
                            voice.envPhase = AdsrPhase::Release;
                            voice.envCounter = 0;
                        }
                    }
                };

                switch (cOff)
                {
                case 0x180u:
                    core.pmon = (core.pmon & 0xFFFF0000u) | value;
                    break;
                case 0x182u:
                    core.pmon = (core.pmon & 0x0000FFFFu) | ((static_cast<uint32_t>(value) & 0xFFu) << 16u);
                    break;
                case 0x184u:
                    core.non = (core.non & 0xFFFF0000u) | value;
                    break;
                case 0x186u:
                    core.non = (core.non & 0x0000FFFFu) | ((static_cast<uint32_t>(value) & 0xFFu) << 16u);
                    break;
                case 0x188u:
                    core.vmixL = (core.vmixL & 0xFFFF0000u) | value;
                    break;
                case 0x18Au:
                    core.vmixL = (core.vmixL & 0x0000FFFFu) | ((static_cast<uint32_t>(value) & 0xFFu) << 16u);
                    break;
                case 0x190u:
                    core.vmixR = (core.vmixR & 0xFFFF0000u) | value;
                    break;
                case 0x192u:
                    core.vmixR = (core.vmixR & 0x0000FFFFu) | ((static_cast<uint32_t>(value) & 0xFFu) << 16u);
                    break;
                case 0x198u:
                    core.mmix = value;
                    break;
                case 0x19Au:
                    core.attr = value;
                    core.statx = static_cast<uint16_t>((value & 0x3Fu) | (((value & 0x30u) != 0u) ? 0x80u : 0u));
                    if ((value & 0x40u) == 0u)
                        irqInfo &= ~static_cast<uint16_t>((coreIdx == 0u) ? 0x0004u : 0x0008u);
                    break;
                case 0x19Cu:
                    core.irqAddr = (core.irqAddr & 0x0000FFFFu) | ((static_cast<uint32_t>(value) & 0xFu) << 16u);
                    break;
                case 0x19Eu:
                    core.irqAddr = (core.irqAddr & 0x000F0000u) | value;
                    break;
                case 0x1A0u:
                    triggerKeyOn(value, 0u);
                    break;
                case 0x1A2u:
                    triggerKeyOn(value & 0xFFu, 16u);
                    break;
                case 0x1A4u:
                    triggerKeyOff(value, 0u);
                    break;
                case 0x1A6u:
                    triggerKeyOff(value & 0xFFu, 16u);
                    break;
                case 0x1A8u:
                    core.tsa = (core.tsa & 0x0000FFFFu) | ((static_cast<uint32_t>(value) & 0xFu) << 16u);
                    break;
                case 0x1AAu:
                    core.tsa = (core.tsa & 0x000F0000u) | value;
                    break;
                case 0x1ACu:
                {
                    const uint32_t byteAddr = (core.tsa * 2u) & (kRamMask & ~1u);
                    ram[byteAddr] = static_cast<uint8_t>(value & 0xFFu);
                    ram[byteAddr + 1u] = static_cast<uint8_t>((value >> 8u) & 0xFFu);
                    core.tsa = (core.tsa + 1u) & 0xFFFFFu;
                    break;
                }
                case 0x340u:
                case 0x342u:
                    core.endx = 0u;
                    break;
                default:
                    break;
                }
                static const bool logAudio = (std::getenv("MSAE_AUDIO_LOG") != nullptr);
                if (logAudio && cOff >= 0x180u && cOff != 0x1ACu)
                {
                    static uint32_t regLogCount = 0;
                    if (++regLogCount <= 120u)
                    {
                        std::fprintf(stderr, "[spu2:wr] core=%u cOff=0x%03x phys=0x%08x val=0x%04x\n",
                                     coreIdx, cOff, phys, value);
                    }
                    if (coreIdx == 1u &&
                        (cOff == 0x19Au || cOff == 0x19Cu || cOff == 0x19Eu || cOff == 0x1B0u))
                    {
                        static uint32_t c1RegLog = 0u;
                        if (++c1RegLog <= 48u)
                        {
                            std::fprintf(stderr, "[spu2:c1:wr] cOff=0x%03x val=0x%04x\n", cOff, value);
                        }
                    }
                }
            }

            void writeReg16(uint32_t phys, uint16_t value)
            {
                std::lock_guard<std::mutex> lock(mutex);
                writeReg16Unlocked(phys, value);
            }

            void writeReg32(uint32_t phys, uint32_t value)
            {
                std::lock_guard<std::mutex> lock(mutex);
                writeReg16Unlocked(phys, static_cast<uint16_t>(value & 0xFFFFu));
                writeReg16Unlocked(phys + 2u, static_cast<uint16_t>((value >> 16u) & 0xFFFFu));
            }

            void dmaTransfer(uint32_t coreIdx, uint8_t *iopRam, uint32_t iopAddr, uint32_t byteCount, bool toSpu2)
            {
                std::lock_guard<std::mutex> lock(mutex);
                Spu2CoreState &core = cores[coreIdx & 1u];
                const uint32_t startTsa = core.tsa;
                uint32_t spuByte = (core.tsa * 2u) & kRamMask;
                uint32_t iopOff = iopAddr & (IopMemory::RamSize - 1u);
                for (uint32_t i = 0u; i < byteCount; ++i)
                {
                    if (toSpu2)
                        ram[spuByte] = iopRam[iopOff];
                    else
                        iopRam[iopOff] = ram[spuByte];
                    spuByte = (spuByte + 1u) & kRamMask;
                    iopOff = (iopOff + 1u) & (IopMemory::RamSize - 1u);
                }
                const uint32_t dmaHalfwords = byteCount >> 1u;
                if (toSpu2 && dmaHalfwords > 0u && (spu2AudioDiagEnabled() || spu2AudioWavBase() != nullptr))
                {
                    const uint32_t s = startTsa & 0xFFFFFu;
                    const uint32_t e = s + dmaHalfwords;
                    auto inDmaRange = [&](uint32_t addr) -> bool
                    {
                        const uint32_t a = addr & 0xFFFFFu;
                        return (e <= 0x100000u) ? (a >= s && a < e) : (a >= s || a < (e & 0xFFFFFu));
                    };
                    for (uint32_t vc = 0u; vc < 2u; ++vc)
                    {
                        for (uint32_t v = 0u; v < 24u; ++v)
                        {
                            const Spu2Voice &voice = cores[vc].voices[v];
                            if (!voice.active || voice.env <= 0.001f)
                                continue;
                            if (inDmaRange(voice.curAddr) || inDmaRange(voice.loopAddr) || inDmaRange(voice.ssa))
                            {
                                ++diag.dmaHits[vc];
                                if (spu2AudioDiagEnabled() && diag.dmaHitLogCount < 24u)
                                {
                                    ++diag.dmaHitLogCount;
                                    std::fprintf(stderr,
                                                 "[audio-diag:dma-hit] dmaCore=%u voiceCore=%u v=%u ssa=0x%05x cur=0x%05x loop=0x%05x dma=[0x%05x,0x%05x) env=%.3f\n",
                                                 coreIdx & 1u, vc, v, voice.ssa, voice.curAddr, voice.loopAddr, s, e & 0xFFFFFu, voice.env);
                                }
                            }
                        }
                    }
                }
                if (dmaHalfwords > 0u)
                {
                    const uint32_t endTsa = startTsa + dmaHalfwords;
                    for (uint32_t ic = 0u; ic < 2u; ++ic)
                    {
                        if ((cores[ic].attr & 0x40u) == 0u)
                            continue;
                        const uint32_t irqa = cores[ic].irqAddr & 0xFFFFFu;
                        const bool hit = (endTsa <= 0x100000u)
                                             ? (irqa >= startTsa && irqa < endTsa)
                                             : (irqa >= startTsa || irqa < (endTsa & 0xFFFFFu));
                        if (hit)
                            triggerIrqa(ic, startTsa, "dma");
                    }
                }
                core.tsa = (core.tsa + dmaHalfwords) & 0xFFFFFu;
                core.statx |= 0x80u;
                dmaBytes.fetch_add(byteCount, std::memory_order_relaxed);
                static const bool logAudio = (std::getenv("MSAE_AUDIO_LOG") != nullptr);
                if (logAudio)
                {
                    if ((coreIdx & 1u) == 0u)
                    {
                        static uint32_t c0DmaLog = 0;
                        if (++c0DmaLog <= 32u)
                        {
                            std::fprintf(stderr, "[spu2:c0:dma] #%u iop=0x%06x spu=0x%06x bytes=%u toSpu2=%d attr=0x%04x\n",
                                         c0DmaLog, iopAddr, startTsa * 2u, byteCount, toSpu2 ? 1 : 0, core.attr);
                        }
                    }
                    else
                    {
                        static uint32_t c1DmaLog = 0;
                        ++c1DmaLog;
                        if (c1DmaLog <= 16u || (c1DmaLog & 31u) == 0u || startTsa * 2u > 0x015010u)
                        {
                            std::fprintf(stderr, "[spu2:c1:dma] #%u iop=0x%06x spu=0x%06x bytes=%u attr=0x%04x\n",
                                         c1DmaLog, iopAddr, startTsa * 2u, byteCount, core.attr);
                        }
                    }
                }
            }

            void mix(int16_t *out, size_t frames)
            {
                if (!out || frames == 0u)
                    return;
                const bool diagOn = spu2AudioDiagEnabled();
                const bool wavOn = spu2AudioWavBase() != nullptr;
                const bool collect = diagOn || wavOn;

                std::chrono::steady_clock::time_point tEnter{};
                if (collect)
                    tEnter = std::chrono::steady_clock::now();

                std::unique_lock<std::mutex> lock(mutex);
                const Spu2AudioConfig cfg = spu2AudioConfig();

                double cbDtMs = 0.0;
                double lockUs = 0.0;
                double tSec = 0.0;
                if (collect)
                {
                    const auto tAcquired = std::chrono::steady_clock::now();
                    lockUs = std::chrono::duration<double, std::micro>(tAcquired - tEnter).count();
                    if (!diag.cbInit)
                    {
                        diag.cbInit = true;
                        diag.startTime = tEnter;
                        diag.lastCbTime = tEnter;
                        diag.lastLogTime = tAcquired;
                    }
                    else
                    {
                        cbDtMs = std::chrono::duration<double, std::milli>(tEnter - diag.lastCbTime).count();
                        diag.lastCbTime = tEnter;
                        if (cbDtMs > 50.0)
                            ++diag.cbSlowOver50;
                        diag.cbDtSumMs += cbDtMs;
                        if (cbDtMs < diag.cbDtMinMs)
                            diag.cbDtMinMs = cbDtMs;
                        if (cbDtMs > diag.cbDtMaxMs)
                            diag.cbDtMaxMs = cbDtMs;
                    }
                    tSec = std::chrono::duration<double>(tEnter - diag.startTime).count();
                    ++diag.cbCount;
                    diag.lockUsSum += lockUs;
                    if (lockUs > diag.lockUsMax)
                        diag.lockUsMax = lockUs;
                    if (wavOn)
                    {
                        diag.ensureWavOpen();
                        diag.bufC0.resize(frames * 2u);
                        diag.bufC1.resize(frames * 2u);
                    }
                }

                float cbPeakPre = 0.0f;
                float cbPeakC0 = 0.0f;
                float cbPeakC1 = 0.0f;
                uint32_t cbLimitHits = 0u;
                uint32_t cbStepSpikes = 0u;
                uint32_t cbMaxAct0 = 0u;
                uint32_t cbMaxAct1 = 0u;

                uint64_t sweepBudget = frames;
                if (iopClockSeen.load(std::memory_order_acquire))
                {
                    const uint64_t targetPos = iopSamplePos.load(std::memory_order_acquire);
                    sweepBudget = (targetPos > sweepSamplePos)
                                      ? std::min<uint64_t>(targetPos - sweepSamplePos, static_cast<uint64_t>(frames) * 2ull)
                                      : 0ull;
                    sweepSamplePos = targetPos;
                }
                uint64_t sweepAcc = 0ull;

                uint64_t nz = 0u;
                for (size_t i = 0u; i < frames; ++i)
                {
                    sweepAcc += sweepBudget;
                    uint32_t sweepSteps = 0u;
                    while (sweepAcc >= frames)
                    {
                        sweepAcc -= frames;
                        ++sweepSteps;
                    }
                    if (sweepSteps > 0u)
                    {
                        stepAllVolSweepsUnlocked(sweepSteps);
                    }

                    float coreSumL[2]{0.0f, 0.0f};
                    float coreSumR[2]{0.0f, 0.0f};
                    uint32_t coreAct[2]{0u, 0u};
                    for (uint32_t c = 0u; c < 2u; ++c)
                    {
                        Spu2CoreState &core = cores[c];
                        stepCoreNoise(core);
                        const float mL = core.masterL;
                        const float mR = core.masterR;
                        for (uint32_t v = 0u; v < 24u; ++v)
                        {
                            Spu2Voice &voice = core.voices[v];
                            if (voice.declickL != 0.0f || voice.declickR != 0.0f)
                            {
                                coreSumL[c] += voice.declickL;
                                coreSumR[c] += voice.declickR;
                                voice.declickL *= 0.90f;
                                voice.declickR *= 0.90f;
                                if (std::fabs(voice.declickL) < 1.0e-5f) voice.declickL = 0.0f;
                                if (std::fabs(voice.declickR) < 1.0e-5f) voice.declickR = 0.0f;
                            }
                            if (!voice.active)
                            {
                                voice.outX = 0;
                                voice.lastOutL = 0.0f;
                                voice.lastOutR = 0.0f;
                                continue;
                            }

                            uint32_t step = 0u;
                            if (v > 0u && (core.pmon & (1u << v)) != 0u)
                            {
                                const int32_t mod = (static_cast<int32_t>(voice.pitch) * (32768 + core.voices[v - 1u].outX)) >> 15;
                                step = static_cast<uint32_t>(std::clamp<int32_t>(mod, 0, 0x3FFF));
                            }
                            else
                            {
                                step = std::min<uint32_t>(voice.pitch, 0x3FFFu);
                            }
                            voice.frac += step;
                            while (voice.frac >= 0x1000u && voice.active)
                            {
                                voice.frac -= 0x1000u;
                                ++voice.sampleIdx;
                                if (voice.sampleIdx >= 28)
                                {
                                    if (voice.endPending)
                                    {
                                        voice.endPending = false;
                                        voice.active = false;
                                        voice.envLevel = 0;
                                        voice.env = 0.0f;
                                        voice.envPhase = AdsrPhase::Off;
                                        voice.outX = 0;
                                        break;
                                    }
                                    decodeAdpcmBlock(voice, voice.curAddr, core.endx, 1u << v, c);
                                    voice.sampleIdx = 0;
                                    if (voice.firstBlock)
                                    {
                                        const int16_t s0 = voice.blockPcm[0];
                                        voice.hist[0] = s0;
                                        voice.hist[1] = s0;
                                        voice.hist[2] = s0;
                                        voice.hist[3] = s0;
                                        voice.firstBlock = false;
                                    }
                                    else
                                    {
                                        voice.hist[0] = voice.hist[1];
                                        voice.hist[1] = voice.hist[2];
                                        voice.hist[2] = voice.hist[3];
                                        voice.hist[3] = voice.blockPcm[0];
                                    }
                                }
                                else
                                {
                                    voice.hist[0] = voice.hist[1];
                                    voice.hist[1] = voice.hist[2];
                                    voice.hist[2] = voice.hist[3];
                                    voice.hist[3] = voice.blockPcm[voice.sampleIdx];
                                }
                            }
                            if (!voice.active)
                            {
                                voice.outX = 0;
                                voice.lastOutL = 0.0f;
                                voice.lastOutR = 0.0f;
                                continue;
                            }
                            if (voice.sampleIdx >= 28)
                            {
                                if (voice.endPending)
                                {
                                    voice.endPending = false;
                                    voice.active = false;
                                    voice.envLevel = 0;
                                    voice.env = 0.0f;
                                    voice.envPhase = AdsrPhase::Off;
                                    voice.outX = 0;
                                    voice.lastOutL = 0.0f;
                                    voice.lastOutR = 0.0f;
                                    continue;
                                }
                                decodeAdpcmBlock(voice, voice.curAddr, core.endx, 1u << v, c);
                                voice.sampleIdx = 0;
                                if (voice.firstBlock)
                                {
                                    const int16_t s0 = voice.blockPcm[0];
                                    voice.hist[0] = s0;
                                    voice.hist[1] = s0;
                                    voice.hist[2] = s0;
                                    voice.hist[3] = s0;
                                    voice.firstBlock = false;
                                }
                            }

                            stepVoiceEnvelope(voice);
                            if (!voice.active)
                            {
                                voice.outX = 0;
                                voice.lastOutL = 0.0f;
                                voice.lastOutR = 0.0f;
                                continue;
                            }

                            float outL = 0.0f;
                            float outR = 0.0f;
                            if (voice.muted)
                            {
                                voice.outX = 0;
                            }
                            else
                            {
                                int32_t rawSample = 0;
                                if ((core.non & (1u << v)) != 0u)
                                {
                                    rawSample = static_cast<int32_t>(static_cast<int16_t>(core.noiseOut));
                                }
                                else if (cfg.interpMode == Spu2InterpMode::Hermite)
                                {
                                    const float t = static_cast<float>(voice.frac) * (1.0f / 4096.0f);
                                    const float y0 = static_cast<float>(voice.hist[0]);
                                    const float y1 = static_cast<float>(voice.hist[1]);
                                    const float y2 = static_cast<float>(voice.hist[2]);
                                    const float y3 = static_cast<float>(voice.hist[3]);
                                    const float c0 = y1;
                                    const float c1 = 0.5f * (y2 - y0);
                                    const float c2 = y0 - 2.5f * y1 + 2.0f * y2 - 0.5f * y3;
                                    const float c3 = 0.5f * (y3 - y0) + 1.5f * (y1 - y2);
                                    const float val = ((c3 * t + c2) * t + c1) * t + c0;
                                    rawSample = std::clamp<int32_t>(static_cast<int32_t>(std::lrintf(val)), -32768, 32767);
                                }
                                else if (cfg.interpMode == Spu2InterpMode::Gaussian)
                                {
                                    const uint32_t phase = (voice.frac >> 4u) & 0xFFu;
                                    rawSample = ((kGaussTable[phase][0] * voice.hist[0]) >> 15) +
                                                ((kGaussTable[phase][1] * voice.hist[1]) >> 15) +
                                                ((kGaussTable[phase][2] * voice.hist[2]) >> 15) +
                                                ((kGaussTable[phase][3] * voice.hist[3]) >> 15);
                                    rawSample = std::clamp<int32_t>(rawSample, -32768, 32767);
                                }
                                else
                                {
                                    const float t = static_cast<float>(voice.frac) * (1.0f / 4096.0f);
                                    const float s0 = static_cast<float>(voice.hist[2]);
                                    const float s1 = static_cast<float>(voice.hist[3]);
                                    const float val = s0 + (s1 - s0) * t;
                                    rawSample = std::clamp<int32_t>(static_cast<int32_t>(std::lrintf(val)), -32768, 32767);
                                }
                                voice.outX = (rawSample * voice.envLevel) >> 15;
                                const float sample = static_cast<float>(rawSample) * (1.0f / 32768.0f) * voice.env;
                                const uint32_t vMask = 1u << v;
                                const bool dryL = ((core.vmixL & vMask) != 0u) && ((core.mmix & 0x0800u) != 0u);
                                const bool dryR = ((core.vmixR & vMask) != 0u) && ((core.mmix & 0x0400u) != 0u);
                                outL = dryL ? (sample * voice.gainL * mL) : 0.0f;
                                outR = dryR ? (sample * voice.gainR * mR) : 0.0f;
                            }
                            voice.lastOutL = outL;
                            voice.lastOutR = outR;
                            coreSumL[c] += outL;
                            coreSumR[c] += outR;
                            if (collect)
                                ++coreAct[c];
                        }
                    }

                    // Hardware Core 0 -> Core 1 external mix routing via C1_MMIX (bits 3/2),
                    // C1_AVOLL/R (signed 16-bit Q15), and C1_MVOLL/R, plus linear headroom
                    // scaling and a smooth stereo-linked peak limiter (eliminating 10-30 Hz
                    // memoryless waveshaper pumping on Core 1 music and engine audio).
                    constexpr float kSpu2HeadroomScale = 0.35f;
                    constexpr float kLimitThresh = 0.90f;
                    constexpr float kLimitAttack = 0.08f;
                    constexpr float kLimitRelease = 0.0003f;

                    const float c1ExtGainL = ((cores[1].mmix & 0x0008u) != 0u)
                                                 ? (static_cast<float>(static_cast<int16_t>(cores[1].avolL)) * (1.0f / 32768.0f))
                                                 : 0.0f;
                    const float c1ExtGainR = ((cores[1].mmix & 0x0004u) != 0u)
                                                 ? (static_cast<float>(static_cast<int16_t>(cores[1].avolR)) * (1.0f / 32768.0f))
                                                 : 0.0f;
                    const float c0BusL = coreSumL[0] * c1ExtGainL * cores[1].masterL * kSpu2HeadroomScale * cfg.sfxGain;
                    const float c0BusR = coreSumR[0] * c1ExtGainR * cores[1].masterR * kSpu2HeadroomScale * cfg.sfxGain;
                    const float c1BusL = coreSumL[1] * kSpu2HeadroomScale * cfg.musicGain;
                    const float c1BusR = coreSumR[1] * kSpu2HeadroomScale * cfg.musicGain;

                    float preL = c0BusL + c1BusL;
                    float preR = c0BusR + c1BusR;

                    if (cfg.enhance)
                    {
                        const float dcL = preL - dcPrevInL + 0.9974f * dcPrevOutL;
                        dcPrevInL = preL;
                        dcPrevOutL = dcL;
                        const float dcR = preR - dcPrevInR + 0.9974f * dcPrevOutR;
                        dcPrevInR = preR;
                        dcPrevOutR = dcR;

                        shelfLpL += 0.37f * (dcL - shelfLpL);
                        shelfLpR += 0.37f * (dcR - shelfLpR);
                        preL = dcL + 0.22f * (dcL - shelfLpL);
                        preR = dcR + 0.22f * (dcR - shelfLpR);
                    }

                    const float stereoPeak = std::max(std::fabs(preL), std::fabs(preR));
                    const float targetGain = (stereoPeak > kLimitThresh) ? (kLimitThresh / stereoPeak) : 1.0f;
                    const float coeff = (targetGain < limiterGain) ? kLimitAttack : kLimitRelease;
                    limiterGain += (targetGain - limiterGain) * coeff;

                    float outFloatL = std::clamp(preL * limiterGain, -1.0f, 1.0f) * 32767.0f;
                    float outFloatR = std::clamp(preR * limiterGain, -1.0f, 1.0f) * 32767.0f;
                    if (cfg.enhance && (std::fabs(preL) > 1.0e-7f || std::fabs(preR) > 1.0e-7f))
                    {
                        auto nextRandUnit = [&]() -> float
                        {
                            uint32_t x = ditherState;
                            x ^= x << 13u;
                            x ^= x >> 17u;
                            x ^= x << 5u;
                            ditherState = x;
                            return static_cast<float>(x) * (1.0f / 4294967296.0f);
                        };
                        const float tpdfL = nextRandUnit() - nextRandUnit();
                        const float tpdfR = nextRandUnit() - nextRandUnit();
                        outFloatL = std::clamp(outFloatL + tpdfL, -32768.0f, 32767.0f);
                        outFloatR = std::clamp(outFloatR + tpdfR, -32768.0f, 32767.0f);
                    }
                    const int16_t l = static_cast<int16_t>(std::lrintf(outFloatL));
                    const int16_t r = static_cast<int16_t>(std::lrintf(outFloatR));
                    out[i * 2u + 0u] = l;
                    out[i * 2u + 1u] = r;
                    if (l != 0 || r != 0)
                        ++nz;

                    if (collect)
                    {
                        const float ap = stereoPeak;
                        const float a0 = std::max(std::fabs(c0BusL), std::fabs(c0BusR));
                        const float a1 = std::max(std::fabs(c1BusL), std::fabs(c1BusR));
                        if (ap > cbPeakPre) cbPeakPre = ap;
                        if (a0 > cbPeakC0) cbPeakC0 = a0;
                        if (a1 > cbPeakC1) cbPeakC1 = a1;
                        if (limiterGain < 0.999f || stereoPeak > kLimitThresh)
                            ++cbLimitHits;
                        if (std::abs(static_cast<int32_t>(l) - static_cast<int32_t>(diag.prevOutL)) > 16000 ||
                            std::abs(static_cast<int32_t>(r) - static_cast<int32_t>(diag.prevOutR)) > 16000)
                            ++cbStepSpikes;
                        diag.prevOutL = l;
                        diag.prevOutR = r;
                        if (coreAct[0] > cbMaxAct0) cbMaxAct0 = coreAct[0];
                        if (coreAct[1] > cbMaxAct1) cbMaxAct1 = coreAct[1];

                        if (wavOn)
                        {
                            const float c0L = std::clamp(c0BusL, -1.0f, 1.0f);
                            const float c0R = std::clamp(c0BusR, -1.0f, 1.0f);
                            const float c1L = std::clamp(c1BusL, -1.0f, 1.0f);
                            const float c1R = std::clamp(c1BusR, -1.0f, 1.0f);
                            diag.bufC0[i * 2u + 0u] = static_cast<int16_t>(c0L * 32767.0f);
                            diag.bufC0[i * 2u + 1u] = static_cast<int16_t>(c0R * 32767.0f);
                            diag.bufC1[i * 2u + 0u] = static_cast<int16_t>(c1L * 32767.0f);
                            diag.bufC1[i * 2u + 1u] = static_cast<int16_t>(c1R * 32767.0f);
                        }
                    }
                }
                if (nz != 0u)
                {
                    nonZeroSamples.fetch_add(nz, std::memory_order_relaxed);
                }

                if (collect)
                {
                    diag.totalMixedSamples += frames;
                    if (cbPeakPre > diag.peakPre) diag.peakPre = cbPeakPre;
                    if (cbPeakC0 > diag.peakC0) diag.peakC0 = cbPeakC0;
                    if (cbPeakC1 > diag.peakC1) diag.peakC1 = cbPeakC1;
                    diag.limitHits += cbLimitHits;
                    diag.totalSamplesInSec += frames;
                    diag.stepSpikes += cbStepSpikes;
                    if (cbMaxAct0 > diag.maxAct0) diag.maxAct0 = cbMaxAct0;
                    if (cbMaxAct1 > diag.maxAct1) diag.maxAct1 = cbMaxAct1;

                    struct OverloadVoiceSnap
                    {
                        uint32_t v = 0u;
                        uint32_t ssa = 0u;
                        uint16_t pitch = 0u;
                        uint16_t volL = 0u;
                        uint16_t volR = 0u;
                        float gainL = 0.0f;
                        float gainR = 0.0f;
                        float env = 0.0f;
                        uint16_t adsr1 = 0u;
                        uint16_t adsr2 = 0u;
                    };
                    bool doOverloadLog = false;
                    uint32_t ovIdx = 0u;
                    Spu2CoreState ovCore0{};
                    Spu2CoreState ovCore1{};
                    std::array<OverloadVoiceSnap, 24> ovVoices{};
                    uint32_t ovVoiceCount = 0u;
                    if (diagOn && cbPeakC0 > 0.75f && diag.overloadLogCount < 12u && (tSec - diag.lastOverloadLogSec) >= 0.5)
                    {
                        doOverloadLog = true;
                        ++diag.overloadLogCount;
                        ovIdx = diag.overloadLogCount;
                        diag.lastOverloadLogSec = tSec;
                        ovCore0.mvolL = cores[0].mvolL;
                        ovCore0.mvolR = cores[0].mvolR;
                        ovCore0.avolL = cores[0].avolL;
                        ovCore0.avolR = cores[0].avolR;
                        ovCore0.mmix = cores[0].mmix;
                        ovCore0.vmixL = cores[0].vmixL;
                        ovCore0.vmixR = cores[0].vmixR;
                        ovCore1.mvolL = cores[1].mvolL;
                        ovCore1.mvolR = cores[1].mvolR;
                        ovCore1.avolL = cores[1].avolL;
                        ovCore1.avolR = cores[1].avolR;
                        ovCore1.mmix = cores[1].mmix;
                        ovCore1.vmixL = cores[1].vmixL;
                        ovCore1.vmixR = cores[1].vmixR;
                        for (uint32_t v = 0u; v < 24u; ++v)
                        {
                            const Spu2Voice &voice = cores[0].voices[v];
                            if (!voice.active || voice.env <= 0.01f)
                                continue;
                            ovVoices[ovVoiceCount++] = {v, voice.ssa, voice.pitch, voice.volL, voice.volR,
                                                        voice.gainL, voice.gainR, voice.env, voice.adsr1, voice.adsr2};
                        }
                    }

                    const auto nowLog = std::chrono::steady_clock::now();
                    const double winSec = std::chrono::duration<double>(nowLog - diag.lastLogTime).count();
                    const bool doSecLog = (winSec >= 1.0);
                    uint32_t fastLoop[2]{0u, 0u};
                    uint32_t secCbCount = 0u, secCbSlowOver50 = 0u;
                    double secMinDt = 0.0, secAvgDt = 0.0, secMaxDt = 0.0;
                    double secAvgLock = 0.0, secMaxLock = 0.0, secLimPct = 0.0;
                    uint32_t secMaxAct0 = 0u, secMaxAct1 = 0u;
                    uint32_t secKon[2]{}, secKoff[2]{}, secRep[2]{}, secStaleLsax = 0u, secWraps[2]{}, secDmaHits[2]{};
                    int secMinBlk0 = -1, secMinBlk1 = -1;
                    float secMaxDeclick = 0.0f, secPeakPre = 0.0f, secPeakC0 = 0.0f, secPeakC1 = 0.0f;
                    uint64_t secSpikes = 0ull;

                    if (doSecLog)
                    {
                        for (uint32_t vc = 0u; vc < 2u; ++vc)
                        {
                            for (uint32_t v = 0u; v < 24u; ++v)
                            {
                                if (cores[vc].voices[v].wrapsInSec > 15u)
                                    ++fastLoop[vc];
                                cores[vc].voices[v].wrapsInSec = 0u;
                            }
                        }

                        if (diagOn)
                        {
                            const uint32_t dtSamples = (diag.cbCount > 1u) ? (diag.cbCount - 1u) : 1u;
                            secCbCount = diag.cbCount;
                            secCbSlowOver50 = diag.cbSlowOver50;
                            secAvgDt = diag.cbDtSumMs / static_cast<double>(dtSamples);
                            secMinDt = (diag.cbDtMinMs < 1.0e8) ? diag.cbDtMinMs : 0.0;
                            secMaxDt = diag.cbDtMaxMs;
                            secAvgLock = diag.cbCount ? (diag.lockUsSum / static_cast<double>(diag.cbCount)) : 0.0;
                            secMaxLock = diag.lockUsMax;
                            secLimPct = diag.totalSamplesInSec
                                            ? (100.0 * static_cast<double>(diag.limitHits) / static_cast<double>(diag.totalSamplesInSec))
                                            : 0.0;
                            secMinBlk0 = (diag.minLoopBlk[0] == UINT32_MAX) ? -1 : static_cast<int>(diag.minLoopBlk[0]);
                            secMinBlk1 = (diag.minLoopBlk[1] == UINT32_MAX) ? -1 : static_cast<int>(diag.minLoopBlk[1]);
                            secMaxAct0 = diag.maxAct0;
                            secMaxAct1 = diag.maxAct1;
                            secKon[0] = diag.kon[0];
                            secKon[1] = diag.kon[1];
                            secKoff[0] = diag.koff[0];
                            secKoff[1] = diag.koff[1];
                            secRep[0] = diag.rapidRekey[0];
                            secRep[1] = diag.rapidRekey[1];
                            secStaleLsax = diag.konStaleLsax[0];
                            secWraps[0] = diag.wraps[0];
                            secWraps[1] = diag.wraps[1];
                            secDmaHits[0] = diag.dmaHits[0];
                            secDmaHits[1] = diag.dmaHits[1];
                            secMaxDeclick = diag.maxDeclick;
                            secPeakPre = diag.peakPre;
                            secPeakC0 = diag.peakC0;
                            secPeakC1 = diag.peakC1;
                            secSpikes = diag.stepSpikes;
                        }

                        diag.lastLogTime = nowLog;
                        diag.resetSecCounters();
                    }

                    // Release Spu2Synth::mutex before all disk/stderr I/O so IOP DMAs/MMIO
                    // never stall waiting for WAV/CSV flushing.
                    lock.unlock();

                    if (doOverloadLog)
                    {
                        std::fprintf(stderr,
                                     "[audio-diag:overload] #%u t=%.2fs peak(pre=%.2f c0=%.2f c1=%.2f) "
                                     "c0(mvol=0x%04x/0x%04x avol=0x%04x/0x%04x mmix=0x%04x vmix=0x%06x/0x%06x) "
                                     "c1(mvol=0x%04x/0x%04x avol=0x%04x/0x%04x mmix=0x%04x vmix=0x%06x/0x%06x)",
                                     ovIdx, tSec, cbPeakPre, cbPeakC0, cbPeakC1,
                                     ovCore0.mvolL, ovCore0.mvolR, ovCore0.avolL, ovCore0.avolR, ovCore0.mmix, ovCore0.vmixL, ovCore0.vmixR,
                                     ovCore1.mvolL, ovCore1.mvolR, ovCore1.avolL, ovCore1.avolR, ovCore1.mmix, ovCore1.vmixL, ovCore1.vmixR);
                        for (uint32_t k = 0u; k < ovVoiceCount; ++k)
                        {
                            const OverloadVoiceSnap &ov = ovVoices[k];
                            std::fprintf(stderr,
                                         " | v=%u ssa=0x%05x pitch=0x%04x vol=(0x%04x,0x%04x) g=(%.2f,%.2f) env=%.2f adsr=(0x%04x,0x%04x)",
                                         ov.v, ov.ssa, ov.pitch, ov.volL, ov.volR,
                                         ov.gainL, ov.gainR, ov.env, ov.adsr1, ov.adsr2);
                        }
                        std::fprintf(stderr, "\n");
                        std::fflush(stderr);
                    }

                    if (wavOn)
                    {
                        std::lock_guard<std::mutex> ioLock(diag.diagIoMutex);
                        const uint32_t bytes = static_cast<uint32_t>(frames * 4u);
                        if (diag.wavFinal)
                        {
                            std::fwrite(out, 1, bytes, diag.wavFinal);
                            diag.wavBytesFinal += bytes;
                        }
                        if (diag.wavCore0)
                        {
                            std::fwrite(diag.bufC0.data(), 1, bytes, diag.wavCore0);
                            diag.wavBytesCore0 += bytes;
                        }
                        if (diag.wavCore1)
                        {
                            std::fwrite(diag.bufC1.data(), 1, bytes, diag.wavCore1);
                            diag.wavBytesCore1 += bytes;
                        }
                        if (diag.peaksCsv)
                        {
                            const double limFrac = static_cast<double>(cbLimitHits) / static_cast<double>(frames);
                            std::fprintf(diag.peaksCsv, "%.3f,%zu,%.2f,%.1f,%.4f,%.4f,%.4f,%.4f,%u,%u,%u\n",
                                         tSec, frames, cbDtMs, lockUs, cbPeakPre, cbPeakC0, cbPeakC1,
                                         limFrac, cbStepSpikes, cbMaxAct0, cbMaxAct1);
                        }
                        if (doSecLog)
                        {
                            AudioDiagState::patchAndFlushWav(diag.wavFinal, diag.wavBytesFinal);
                            AudioDiagState::patchAndFlushWav(diag.wavCore0, diag.wavBytesCore0);
                            AudioDiagState::patchAndFlushWav(diag.wavCore1, diag.wavBytesCore1);
                            if (diag.peaksCsv)
                                std::fflush(diag.peaksCsv);
                        }
                    }

                    if (doSecLog && diagOn)
                    {
                        std::fprintf(stderr,
                                     "[audio-diag] t=%.1fs cb=%u dt(%.1f/%.1f/%.1fms >50=%u) lock(%.1f/%.1fus) "
                                     "c0(act=%u kon=%u koff=%u rep=%u staleLsax=%u declk=%.2f wrap=%u fast=%u minBlk=%d dmaHit=%u) "
                                     "c1(act=%u kon=%u koff=%u rep=%u wrap=%u minBlk=%d dmaHit=%u) "
                                     "mix(pre=%.2f c0=%.2f c1=%.2f lim=%.1f%% spikes=%llu)\n",
                                     tSec, secCbCount, secMinDt, secAvgDt, secMaxDt, secCbSlowOver50,
                                     secAvgLock, secMaxLock,
                                     secMaxAct0, secKon[0], secKoff[0], secRep[0], secStaleLsax,
                                     secMaxDeclick, secWraps[0], fastLoop[0], secMinBlk0, secDmaHits[0],
                                     secMaxAct1, secKon[1], secKoff[1], secRep[1], secWraps[1], secMinBlk1, secDmaHits[1],
                                     secPeakPre, secPeakC0, secPeakC1, secLimPct,
                                     static_cast<unsigned long long>(secSpikes));
                        std::fflush(stderr);
                    }
                }
            }
        };

        Spu2Synth &activeSpu2()
        {
            static Spu2Synth instance;
            return instance;
        }

        uint32_t alignUp(uint32_t value, uint32_t alignment)
        {
            return (value + alignment - 1u) & ~(alignment - 1u);
        }
    }

    IopMemory::IopMemory()
        : m_ram(RamSize), m_owned(RamSize), m_scratch(ScratchSize)
    {
        reset();
    }

    void IopMemory::reset()
    {
        std::fill(m_ram.begin(), m_ram.end(), uint8_t{0});
        std::fill(m_owned.begin(), m_owned.end(), uint8_t{0});
        std::fill(m_scratch.begin(), m_scratch.end(), uint8_t{0});
        m_hardware.clear();
        m_allocations.clear();
        m_heapCursor = HeapBase;
        m_interruptStatus = 0;
        m_interruptMask = 0;
        m_interruptControl = 1;
        m_dmaStart.reset();
        activeSpu2().reset();
    }

    uint32_t IopMemory::physicalAddress(uint32_t address) noexcept
    {
        return address & 0x1FFFFFFFu;
    }

    uint8_t IopMemory::read8(uint32_t address) const
    {
        const uint32_t phys = physicalAddress(address);
        if (phys < RamSize)
            return m_ram[phys];
        if (phys >= ScratchBase && phys < ScratchBase + ScratchSize)
            return m_scratch[phys - ScratchBase];
        const uint32_t value = readHardware32(phys & ~3u);
        return static_cast<uint8_t>(value >> ((phys & 3u) * 8u));
    }

    uint16_t IopMemory::read16(uint32_t address) const
    {
        const uint32_t phys = physicalAddress(address);
        if (phys + 1u < RamSize)
        {
            uint16_t value;
            std::memcpy(&value, m_ram.data() + phys, sizeof(value));
            return value;
        }
        if (phys >= Spu2Base && phys < Spu2Base + 0x800u && (phys & 1u) == 0u)
        {
            return activeSpu2().readReg16(phys);
        }
        return static_cast<uint16_t>(read8(address) | (static_cast<uint16_t>(read8(address + 1u)) << 8u));
    }

    uint32_t IopMemory::read32(uint32_t address) const
    {
        const uint32_t phys = physicalAddress(address);
        if ((phys & 3u) == 0u && phys + 3u < RamSize)
        {
            uint32_t value;
            std::memcpy(&value, m_ram.data() + phys, sizeof(value));
            return value;
        }
        if ((phys & 3u) == 0u && phys >= ScratchBase && phys + 3u < ScratchBase + ScratchSize)
        {
            uint32_t value;
            std::memcpy(&value, m_scratch.data() + (phys - ScratchBase), sizeof(value));
            return value;
        }
        if ((phys & 3u) == 0u && phys >= Spu2Base && phys + 2u < Spu2Base + 0x800u)
        {
            return activeSpu2().readReg32(phys);
        }
        if ((phys & 3u) == 0u && isHardwareAddress(phys))
            return readHardware32(phys);

        return static_cast<uint32_t>(read8(address)) |
               (static_cast<uint32_t>(read8(address + 1u)) << 8u) |
               (static_cast<uint32_t>(read8(address + 2u)) << 16u) |
               (static_cast<uint32_t>(read8(address + 3u)) << 24u);
    }

    void IopMemory::write8(uint32_t address, uint8_t value)
    {
        const uint32_t phys = physicalAddress(address);
        if (phys < RamSize)
        {
            m_ram[phys] = value;
            markOwned(phys, sizeof(value));
            return;
        }
        if (phys >= ScratchBase && phys < ScratchBase + ScratchSize)
        {
            m_scratch[phys - ScratchBase] = value;
            return;
        }
        const uint32_t aligned = phys & ~3u;
        uint32_t current = readHardware32(aligned);
        const uint32_t shift = (phys & 3u) * 8u;
        current = (current & ~(0xFFu << shift)) | (static_cast<uint32_t>(value) << shift);
        writeHardware32(aligned, current);
    }

    void IopMemory::write16(uint32_t address, uint16_t value)
    {
        const uint32_t phys = physicalAddress(address);
        if (phys + 1u < RamSize)
        {
            std::memcpy(m_ram.data() + phys, &value, sizeof(value));
            markOwned(phys, sizeof(value));
            return;
        }
        if (phys >= Spu2Base && phys < Spu2Base + 0x800u && (phys & 1u) == 0u)
        {
            activeSpu2().writeReg16(phys, value);
            return;
        }
        write8(address, static_cast<uint8_t>(value));
        write8(address + 1u, static_cast<uint8_t>(value >> 8u));
    }

    void IopMemory::write32(uint32_t address, uint32_t value)
    {
        const uint32_t phys = physicalAddress(address);
        if ((phys & 3u) == 0u && phys + 3u < RamSize)
        {
            std::memcpy(m_ram.data() + phys, &value, sizeof(value));
            markOwned(phys, sizeof(value));
            return;
        }
        if ((phys & 3u) == 0u && phys >= ScratchBase && phys + 3u < ScratchBase + ScratchSize)
        {
            std::memcpy(m_scratch.data() + (phys - ScratchBase), &value, sizeof(value));
            return;
        }
        if ((phys & 3u) == 0u && phys >= Spu2Base && phys + 2u < Spu2Base + 0x800u)
        {
            activeSpu2().writeReg32(phys, value);
            return;
        }
        if ((phys & 3u) == 0u)
        {
            writeHardware32(phys, value);
            return;
        }
        write8(address, static_cast<uint8_t>(value));
        write8(address + 1u, static_cast<uint8_t>(value >> 8u));
        write8(address + 2u, static_cast<uint8_t>(value >> 16u));
        write8(address + 3u, static_cast<uint8_t>(value >> 24u));
    }

    bool IopMemory::readRam(uint32_t address, void *destination, size_t size) const
    {
        const uint32_t phys = physicalAddress(address);
        if ((!destination && size != 0u) || phys > RamSize || size > RamSize - phys)
            return false;
        if (size != 0u)
            std::memcpy(destination, m_ram.data() + phys, size);
        return true;
    }

    bool IopMemory::writeRam(uint32_t address, const void *source, size_t size)
    {
        const uint32_t phys = physicalAddress(address);
        if ((!source && size != 0u) || phys > RamSize || size > RamSize - phys)
            return false;
        if (size != 0u)
        {
            std::memcpy(m_ram.data() + phys, source, size);
            markOwned(phys, size);
        }
        return true;
    }

    bool IopMemory::zeroRam(uint32_t address, size_t size)
    {
        const uint32_t phys = physicalAddress(address);
        if (phys > RamSize || size > RamSize - phys)
            return false;
        if (size != 0u)
        {
            std::memset(m_ram.data() + phys, 0, size);
            markOwned(phys, size);
        }
        return true;
    }

    bool IopMemory::ownsRamRange(uint32_t address, size_t size) const
    {
        const uint32_t phys = physicalAddress(address);
        if (phys > RamSize || size > RamSize - phys)
            return false;
        return std::all_of(m_owned.begin() + phys, m_owned.begin() + phys + size,
                           [](uint8_t value)
                           { return value != 0u; });
    }

    void IopMemory::markOwned(uint32_t address, size_t size)
    {
        if (address > RamSize || size > RamSize - address)
            return;
        std::fill(m_owned.begin() + address, m_owned.begin() + address + size, uint8_t{1});
    }

    bool IopMemory::isHardwareAddress(uint32_t address) const
    {
        const uint32_t phys = physicalAddress(address);
        return (phys >= HardwareBase && phys < HardwareEnd) ||
               (phys >= Spu2Base && phys < Spu2End) ||
               (phys >= SifBase && phys < SifEnd);
    }

    uint32_t IopMemory::readHardware32(uint32_t address) const
    {
        const auto value = m_hardware.find(address);
        if (value != m_hardware.end())
            return value->second;
        switch (address)
        {
        case 0x1F801070u:
            return m_interruptStatus;
        case 0x1F801074u:
            return m_interruptMask;
        case 0x1F801078u:
            return m_interruptControl;
        default:
            return 0u;
        }
    }

    void IopMemory::writeHardware32(uint32_t address, uint32_t value)
    {
        switch (address)
        {
        case 0x1F801070u:
            m_interruptStatus &= value;
            return;
        case 0x1F801074u:
            m_interruptMask = value;
            return;
        case 0x1F801078u:
            m_interruptControl = value & 1u;
            return;
        default:
            break;
        }

        m_hardware[address] = value;
        if ((address != kDmaSpu0Chcr && address != kDmaSpu1Chcr) || (value & kDmaStart) == 0u)
            return;

        const bool secondCore = address == kDmaSpu1Chcr;
        m_hardware[address] = value & ~kDmaStart;

        const uint32_t statusAddress = 0x1F900344u + (secondCore ? 0x400u : 0u);
        const uint32_t alignedStatus = statusAddress & ~3u;
        const uint32_t shift = (statusAddress & 2u) * 8u;
        uint32_t status = 0u;
        if (const auto current = m_hardware.find(alignedStatus); current != m_hardware.end())
            status = current->second;
        status |= 0x80u << shift;
        m_hardware[alignedStatus] = status;

        const uint32_t blockControlAddress = address - sizeof(uint32_t);
        uint32_t blockControl = 0u;
        if (const auto current = m_hardware.find(blockControlAddress); current != m_hardware.end())
            blockControl = current->second;
        const uint32_t wordsPerBlock = std::max<uint32_t>(blockControl & 0xFFFFu, 1u);
        const uint32_t blockCount = std::max<uint32_t>(blockControl >> 16u, 1u);
        const uint64_t transferWords = static_cast<uint64_t>(wordsPerBlock) * blockCount;
        const uint32_t madrAddress = address - 2u * sizeof(uint32_t);
        uint32_t madr = 0u;
        if (const auto current = m_hardware.find(madrAddress); current != m_hardware.end())
            madr = current->second;
        const uint32_t byteCount = static_cast<uint32_t>(std::min<uint64_t>(transferWords * 4u, RamSize));
        const bool toSpu2 = (value & 1u) != 0u;
        activeSpu2().dmaTransfer(secondCore ? 1u : 0u, m_ram.data(), madr, byteCount, toSpu2);

        m_dmaStart = DmaStart{
            secondCore ? kDmaSpu1Irq : kDmaSpu0Irq,
            std::max<uint64_t>(transferWords * 2u, 64u),
        };
    }

    std::optional<IopMemory::DmaStart> IopMemory::takeDmaStart() noexcept
    {
        std::optional<DmaStart> result = m_dmaStart;
        m_dmaStart.reset();
        return result;
    }

    uint32_t IopMemory::allocate(uint32_t size, uint32_t alignment, std::optional<uint32_t> fixed)
    {
        size = alignUp(std::max(size, 1u), 16u);
        alignment = std::max<uint32_t>(alignment, 4u);
        auto insertSorted = [&](uint32_t addr, uint32_t sz)
        {
            const auto pos = std::lower_bound(m_allocations.begin(), m_allocations.end(), addr,
                                              [](const Allocation &block, uint32_t value)
                                              { return block.address < value; });
            m_allocations.insert(pos, {addr, sz});
            markOwned(addr, sz);
        };

        if (fixed)
        {
            const uint32_t address = *fixed;
            if (address < HeapBase || size > HeapLimit - address)
                return 0u;
            for (const auto &block : m_allocations)
                if (address < block.address + block.size && block.address < address + size)
                    return 0u;
            insertSorted(address, size);
            return address;
        }

        uint32_t candidate = alignUp(HeapBase, alignment);
        for (const auto &block : m_allocations)
        {
            if (candidate <= block.address && size <= block.address - candidate)
                break;
            if (block.address + block.size > candidate)
                candidate = alignUp(block.address + block.size, alignment);
        }
        if (candidate > HeapLimit || size > HeapLimit - candidate)
            return 0u;
        insertSorted(candidate, size);
        m_heapCursor = std::max(m_heapCursor, candidate + size);
        return candidate;
    }

    bool IopMemory::freeAllocation(uint32_t address)
    {
        const auto block = std::find_if(m_allocations.begin(), m_allocations.end(),
                                        [&](const Allocation &candidate)
                                        { return candidate.address == address; });
        if (block == m_allocations.end())
            return false;
        std::fill(m_owned.begin() + block->address,
                  m_owned.begin() + block->address + block->size,
                  uint8_t{0});
        m_allocations.erase(block);
        return true;
    }

    uint32_t IopMemory::maxFreeMemory() const
    {
        uint32_t cursor = HeapBase;
        uint32_t best = 0u;
        for (const auto &block : m_allocations)
        {
            if (block.address > cursor)
                best = std::max(best, block.address - cursor);
            cursor = std::max(cursor, block.address + block.size);
        }
        if (HeapLimit > cursor)
            best = std::max(best, HeapLimit - cursor);
        return best;
    }

    std::optional<IopMemory::Allocation> IopMemory::allocationContaining(uint32_t address) const
    {
        const auto block = std::find_if(m_allocations.begin(), m_allocations.end(),
                                        [&](const Allocation &candidate)
                                        {
                                            return address >= candidate.address &&
                                                   address < candidate.address + candidate.size;
                                        });
        if (block == m_allocations.end())
            return std::nullopt;
        return *block;
    }

    std::string IopMemory::readString(uint32_t address, size_t limit) const
    {
        std::string result;
        result.reserve(std::min<size_t>(limit, 64u));
        for (size_t i = 0; i < limit; ++i)
        {
            const char ch = static_cast<char>(read8(address + static_cast<uint32_t>(i)));
            if (ch == '\0')
                break;
            result.push_back(ch);
        }
        return result;
    }

    static void mixSpu2Helper(int16_t *outStereoInterleaved, uint32_t frameCount)
    {
        activeSpu2().mix(outStereoInterleaved, frameCount);
    }

    static void getSpu2StatsHelper(uint64_t &dmaBytes, uint64_t &keyOnCount, uint64_t &nonZeroSamples)
    {
        auto &spu = activeSpu2();
        dmaBytes = spu.dmaBytes.load(std::memory_order_relaxed);
        keyOnCount = spu.keyOnCount.load(std::memory_order_relaxed);
        nonZeroSamples = spu.nonZeroSamples.load(std::memory_order_relaxed);
        static const bool logAudio = (std::getenv("MSAE_AUDIO_LOG") != nullptr);
        if (logAudio)
        {
            std::lock_guard<std::mutex> lock(spu.mutex);
            const Spu2CoreState &c1 = spu.cores[1];
            const Spu2Voice &v20 = c1.voices[20];
            const Spu2Voice &v21 = c1.voices[21];
            std::fprintf(stderr,
                         "[spu2:c1:v] v20(act=%d cur=0x%05x loop=0x%05x pitch=0x%04x adsr=(0x%04x,0x%04x) env=%.3f gain=(%.2f,%.2f)) "
                         "v21(act=%d cur=0x%05x loop=0x%05x pitch=0x%04x adsr=(0x%04x,0x%04x) env=%.3f gain=(%.2f,%.2f)) endx=0x%06x\n",
                         v20.active ? 1 : 0, v20.curAddr, v20.loopAddr, v20.pitch, v20.adsr1, v20.adsr2, v20.env, v20.gainL, v20.gainR,
                         v21.active ? 1 : 0, v21.curAddr, v21.loopAddr, v21.pitch, v21.adsr1, v21.adsr2, v21.env, v21.gainL, v21.gainR,
                         c1.endx);
            const Spu2CoreState &c0 = spu.cores[0];
            for (uint32_t v = 0u; v < 24u; ++v)
            {
                const Spu2Voice &vc = c0.voices[v];
                if (vc.active)
                {
                    std::fprintf(stderr,
                                 "[spu2:c0:v] v=%u ssa=0x%05x cur=0x%05x pitch=0x%04x ph=%u env=%.3f gain=(%.3f,%.3f) endP=%d\n",
                                 v, vc.ssa, vc.curAddr, vc.pitch, static_cast<unsigned>(vc.envPhase), vc.env, vc.gainL, vc.gainR, vc.endPending ? 1 : 0);
                }
            }
        }
    }

    static bool consumeActiveSpu2IrqHelper()
    {
        auto &irqFlag = activeSpu2().irqPending;
        return irqFlag.load(std::memory_order_relaxed) &&
               irqFlag.exchange(false, std::memory_order_acq_rel);
    }
}

namespace ps2x::iop
{
    void mixActiveSpu2Audio(int16_t *outStereoInterleaved, uint32_t frameCount)
    {
        detail::mixSpu2Helper(outStereoInterleaved, frameCount);
    }

    void getActiveSpu2Stats(uint64_t &dmaBytes, uint64_t &keyOnCount, uint64_t &nonZeroSamples)
    {
        detail::getSpu2StatsHelper(dmaBytes, keyOnCount, nonZeroSamples);
    }

    bool consumeActiveSpu2Irq()
    {
        return detail::consumeActiveSpu2IrqHelper();
    }

    void configureSpu2AudioForTest(int interpMode, bool enhance, bool muteHeli, float musicGain, float sfxGain)
    {
        std::lock_guard<std::mutex> lock(detail::activeSpu2().mutex);
        auto &cfg = detail::spu2AudioConfig();
        if (interpMode == 1)
            cfg.interpMode = detail::Spu2InterpMode::Gaussian;
        else if (interpMode == 2)
            cfg.interpMode = detail::Spu2InterpMode::Linear;
        else
            cfg.interpMode = detail::Spu2InterpMode::Hermite;
        cfg.enhance = enhance;
        cfg.muteHeli = muteHeli;
        cfg.musicGain = std::clamp(musicGain, 0.0f, 4.0f);
        cfg.sfxGain = std::clamp(sfxGain, 0.0f, 4.0f);
    }

    void resetSpu2AudioConfigFromEnv()
    {
        std::lock_guard<std::mutex> lock(detail::activeSpu2().mutex);
        detail::spu2AudioConfig() = detail::Spu2AudioConfig::loadFromEnv();
        detail::spu2HeliSignatureOverride() = 0ull;
    }

    uint64_t getSpu2HeliMuteCount()
    {
        return detail::activeSpu2().heliMuteCount.load(std::memory_order_relaxed);
    }

    uint64_t getSpu2HeliSignatureHash()
    {
        return detail::kHeliAdpcmHash;
    }

    void setSpu2HeliSignatureOverrideForTest(uint64_t hash)
    {
        std::lock_guard<std::mutex> lock(detail::activeSpu2().mutex);
        detail::spu2HeliSignatureOverride() = hash;
    }

    void syncActiveSpu2IopCycles(uint64_t iopTotalCycles) noexcept
    {
        auto &spu = detail::activeSpu2();
        spu.iopSamplePos.store(iopTotalCycles / 768ull, std::memory_order_release);
        spu.iopClockSeen.store(true, std::memory_order_release);
    }
}
