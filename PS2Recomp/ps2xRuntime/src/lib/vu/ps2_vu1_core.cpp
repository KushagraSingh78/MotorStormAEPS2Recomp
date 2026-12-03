#include "runtime/ps2_vu1.h"
#include "runtime/gs/ps2_gif_arbiter.h"
#include "runtime/gs/gs_frontend.h"
#include "runtime/gs/gs_gl_backend.h"
#include "runtime/ps2_memory.h"
#include "ps2_vu1_detail.h"
#include "ps2_vu1_jit.h"
#include "runtime/ps2_vu1_hle.h"
#include "ps2_tracy.h"

#include <algorithm>
#include <array>
#include <cfenv>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <limits>
#include <ps2_log.h>
#ifdef _MSC_VER
#include <intrin.h>
#endif
#if defined(_M_X64) || defined(__x86_64__) || defined(_M_IX86) || defined(__i386__)
#include <xmmintrin.h>
#endif

namespace msae_perf
{
    bool enabled();
    void recordVu1(double ms, uint64_t cycles, bool overflow);
}

namespace
{
    constexpr uint8_t laneForComponent(uint32_t component)
    {
        return static_cast<uint8_t>(1u << (3u - component));
    }
    thread_local const uint8_t *t_activeVuCode = nullptr;
    thread_local uint32_t t_activeVuCodeSize = 0u;
    thread_local bool t_lastRunWasExecute = false;
    thread_local uint32_t t_lastRunStartPc = 0u;
    thread_local uint32_t t_lastRunTop = 0u;
    thread_local uint32_t t_lastRunItop = 0u;

    struct ActivePipelineMasks
    {
        uint32_t flags = 0u;
        uint32_t efu = 0u;
        uint32_t stores = 0u;
        uint32_t vfWrites = 0u;
        uint32_t viWrites = 0u;
        uint32_t accWrites = 0u;
    };
    thread_local ActivePipelineMasks t_pipeMasks[2]{};

    inline ActivePipelineMasks &pipeMasks(VU1Interpreter::Unit u)
    {
        return t_pipeMasks[static_cast<int>(u)];
    }

    inline uint32_t popLsbIndex(uint32_t &mask)
    {
#if defined(_MSC_VER)
        unsigned long idx = 0;
        _BitScanForward(&idx, mask);
        mask &= (mask - 1u);
        return static_cast<uint32_t>(idx);
#else
        const uint32_t idx = static_cast<uint32_t>(__builtin_ctz(mask));
        mask &= (mask - 1u);
        return idx;
#endif
    }

    thread_local bool t_vu1FastMode = false;
    // MSAE_VU1_LEGTRACE=SEC -- after SEC seconds, force the interpreter (JIT off)
    // and trace the Overlay A body leg's count registers at key PCs. Semantically
    // identical to the JIT, just slower; settles the count provenance once.
    thread_local bool t_legTraceOn = false;
    thread_local uint32_t t_legTraceLogged = 0u;

    bool useFastVu1Mode()
    {
        static const bool s_fast = (std::getenv("MSAE_VU1_EXACT") == nullptr);
        return s_fast;
    }

    struct FastVu1ModeGuard
    {
        bool prev;
        explicit FastVu1ModeGuard(bool enable) : prev(t_vu1FastMode) { t_vu1FastMode = enable; }
        ~FastVu1ModeGuard() { t_vu1FastMode = prev; }
    };

    inline bool vu1ProfEnabled()
    {
        static const bool s_vu1Prof = (std::getenv("MSAE_VU1_PROF") != nullptr);
        return s_vu1Prof;
    }

    struct Vu1PcStat
    {
        uint32_t pc = 0u;
        uint64_t calls = 0ull;
        uint64_t cycles = 0ull;
        uint64_t ns = 0ull;
        uint64_t jitHits = 0ull;
        uint64_t interpHits = 0ull;
        uint64_t fbUpCalls = 0ull;
        uint64_t fbLoCalls = 0ull;
    };

    struct Vu1OpHistEntry
    {
        uint32_t opKey = 0u;
        uint64_t count = 0ull;
    };

    struct Vu1ProfState
    {
        std::array<Vu1PcStat, 64> pcs{};
        uint32_t pcCount = 0u;
        std::array<Vu1OpHistEntry, 32> fbUpOps{};
        uint32_t fbUpOpCount = 0u;
        std::array<Vu1OpHistEntry, 32> fbLoOps{};
        uint32_t fbLoOpCount = 0u;
        uint64_t totalCalls = 0ull;
        uint64_t totalCycles = 0ull;
        uint64_t totalNs = 0ull;
        uint64_t totalFbUp = 0ull;
        uint64_t totalFbLo = 0ull;
        std::chrono::steady_clock::time_point winStart = std::chrono::steady_clock::now();
    };

    Vu1ProfState &vu1ProfState()
    {
        static Vu1ProfState s;
        return s;
    }

    thread_local uint64_t t_vu1CallFbUp = 0ull;
    thread_local uint64_t t_vu1CallFbLo = 0ull;

    inline void recordFbOpHist(std::array<Vu1OpHistEntry, 32> &arr, uint32_t &cnt, uint32_t key)
    {
        for (uint32_t i = 0u; i < cnt; ++i)
        {
            if (arr[i].opKey == key)
            {
                ++arr[i].count;
                return;
            }
        }
        if (cnt < static_cast<uint32_t>(arr.size()))
            arr[cnt++] = {key, 1ull};
    }

    inline void recordVu1ProfCall(uint32_t pc, uint64_t cyc, uint64_t ns, bool jitHit, uint64_t fbUp, uint64_t fbLo)
    {
        Vu1ProfState &s = vu1ProfState();
        s.totalCalls += 1ull;
        s.totalCycles += cyc;
        s.totalNs += ns;
        s.totalFbUp += fbUp;
        s.totalFbLo += fbLo;

        bool found = false;
        for (uint32_t i = 0u; i < s.pcCount; ++i)
        {
            if (s.pcs[i].pc == pc)
            {
                s.pcs[i].calls += 1ull;
                s.pcs[i].cycles += cyc;
                s.pcs[i].ns += ns;
                s.pcs[i].jitHits += jitHit ? 1ull : 0ull;
                s.pcs[i].interpHits += jitHit ? 0ull : 1ull;
                s.pcs[i].fbUpCalls += fbUp;
                s.pcs[i].fbLoCalls += fbLo;
                found = true;
                break;
            }
        }
        if (!found && s.pcCount < static_cast<uint32_t>(s.pcs.size()))
        {
            s.pcs[s.pcCount++] = {pc, 1ull, cyc, ns, jitHit ? 1ull : 0ull, jitHit ? 0ull : 1ull, fbUp, fbLo};
        }

        if ((s.totalCalls & 0xFFu) != 0ull)
            return;

        const auto now = std::chrono::steady_clock::now();
        const double winSec = std::chrono::duration<double>(now - s.winStart).count();
        if (winSec < 2.0)
            return;

        const double totalMs = static_cast<double>(s.totalNs) * 1.0e-6;
        const double nsPerCyc = (s.totalCycles > 0ull) ? (static_cast<double>(s.totalNs) / static_cast<double>(s.totalCycles)) : 0.0;
        std::fprintf(stderr,
                     "[vu1:prof] win=%.2fs total=%.1fms calls=%llu cyc=%.2fM (%.2fns/cyc) fbUp=%llu fbLo=%llu\n",
                     winSec,
                     totalMs,
                     static_cast<unsigned long long>(s.totalCalls),
                     static_cast<double>(s.totalCycles) * 1.0e-6,
                     nsPerCyc,
                     static_cast<unsigned long long>(s.totalFbUp),
                     static_cast<unsigned long long>(s.totalFbLo));

        std::sort(s.pcs.begin(), s.pcs.begin() + s.pcCount,
                  [](const Vu1PcStat &a, const Vu1PcStat &b) { return a.ns > b.ns; });
        const uint32_t show = std::min<uint32_t>(s.pcCount, 10u);
        for (uint32_t i = 0u; i < show; ++i)
        {
            const Vu1PcStat &p = s.pcs[i];
            const double pMs = static_cast<double>(p.ns) * 1.0e-6;
            const double pct = (s.totalNs > 0ull) ? (100.0 * static_cast<double>(p.ns) / static_cast<double>(s.totalNs)) : 0.0;
            const double pNsCyc = (p.cycles > 0ull) ? (static_cast<double>(p.ns) / static_cast<double>(p.cycles)) : 0.0;
            std::fprintf(stderr,
                         "  pc=0x%04x ms=%.1f(%.1f%%) calls=%llu cyc=%.2fM (%.2fns/cyc) jit=%llu interp=%llu fbUp=%llu fbLo=%llu\n",
                         p.pc,
                         pMs,
                         pct,
                         static_cast<unsigned long long>(p.calls),
                         static_cast<double>(p.cycles) * 1.0e-6,
                         pNsCyc,
                         static_cast<unsigned long long>(p.jitHits),
                         static_cast<unsigned long long>(p.interpHits),
                         static_cast<unsigned long long>(p.fbUpCalls),
                         static_cast<unsigned long long>(p.fbLoCalls));
        }

        if (s.fbUpOpCount > 0u || s.fbLoOpCount > 0u)
        {
            std::sort(s.fbUpOps.begin(), s.fbUpOps.begin() + s.fbUpOpCount,
                      [](const Vu1OpHistEntry &a, const Vu1OpHistEntry &b) { return a.count > b.count; });
            std::sort(s.fbLoOps.begin(), s.fbLoOps.begin() + s.fbLoOpCount,
                      [](const Vu1OpHistEntry &a, const Vu1OpHistEntry &b) { return a.count > b.count; });
            std::fprintf(stderr, "  [vu1:prof.fb]");
            for (uint32_t i = 0u; i < std::min<uint32_t>(s.fbUpOpCount, 6u); ++i)
                std::fprintf(stderr, " up:0x%03x=%llu", s.fbUpOps[i].opKey, static_cast<unsigned long long>(s.fbUpOps[i].count));
            for (uint32_t i = 0u; i < std::min<uint32_t>(s.fbLoOpCount, 8u); ++i)
                std::fprintf(stderr, " lo:0x%02x=%llu", s.fbLoOps[i].opKey, static_cast<unsigned long long>(s.fbLoOps[i].count));
            std::fprintf(stderr, "\n");
        }
        std::fflush(stderr);

        s.pcCount = 0u;
        s.fbUpOpCount = 0u;
        s.fbLoOpCount = 0u;
        s.totalCalls = 0ull;
        s.totalCycles = 0ull;
        s.totalNs = 0ull;
        s.totalFbUp = 0ull;
        s.totalFbLo = 0ull;
        s.winStart = now;
    }
}

void VU1Interpreter::addVfRead(InstructionUsage &usage, uint8_t reg, uint8_t lanes)
{
    if (lanes == 0u)
        return;
    for (uint32_t index = 0; index < usage.vfReadCount; ++index)
    {
        if (usage.vfRead[index].reg == reg)
        {
            usage.vfRead[index].lanes |= lanes;
            return;
        }
    }
    if (usage.vfReadCount < usage.vfRead.size())
        usage.vfRead[usage.vfReadCount++] = {reg, lanes};
}

void VU1Interpreter::addVfWrite(InstructionUsage &usage, uint8_t reg, uint8_t lanes)
{
    if (reg == 0u || lanes == 0u)
        return;
    if (usage.vfWrite.reg == 0u)
        usage.vfWrite = {reg, lanes};
    else if (usage.vfWrite.reg == reg)
        usage.vfWrite.lanes |= lanes;
}

uint8_t VU1Interpreter::vfReadLanes(const InstructionUsage &usage, uint8_t reg)
{
    for (uint32_t index = 0; index < usage.vfReadCount; ++index)
    {
        if (usage.vfRead[index].reg == reg)
            return usage.vfRead[index].lanes;
    }
    return 0u;
}

VU1Interpreter::VU1Interpreter(Unit unit)
    : m_unit(unit)
{
    reset();
}

void VU1Interpreter::resetScheduler()
{
    m_flagPipeline = {};
    m_fdiv = {};
    m_efu = {};
    m_storePipeline = {};
    m_vfWritePipeline = {};
    m_viWritePipeline = {};
    m_accWritePipeline = {};
    m_xgkick = {};
    m_xgkickBatchBuf.clear();
    m_xgkickBatchActive = false;
    m_vfReady = {};
    m_viReady = {};
    m_accReady = {};
    m_vfLatestWrite = {};
    m_viLatestWrite = {};
    m_accLatestWrite = {};
    m_nextWriteSequence = 0;
    m_efuResourceReady = 0;
    m_workingClip = m_state.clip;
    m_viBranchBackupValue = 0;
    m_viBranchBackupReg = 0;
    m_viBranchBackupValid = false;
    m_stopRequested = false;
    m_pendingHaltD = false;
    m_pendingHaltT = false;
    pipeMasks(m_unit) = {};
}

void VU1Interpreter::reset()
{
    std::memset(&m_state, 0, sizeof(m_state));
    m_state.vf[0][3] = 1.0f;
    m_state.q = 1.0f;
    m_state.r = 0x3F800000u;
    m_cycle = 0;
    resetScheduler();
}

float VU1Interpreter::broadcast(const float *vf, uint8_t bc)
{
    return normalizeOperand(vf[bc & 3u]);
}

float VU1Interpreter::normalizeOperand(float value) const
{
    uint32_t bits = 0;
    std::memcpy(&bits, &value, sizeof(bits));
    const uint32_t exponent = (bits >> 23) & 0xFFu;
    if (exponent == 0u)
    {
        bits &= 0x80000000u;
    }
    else if (exponent == 0xFFu)
    {
        bits = (bits & 0x80000000u) | 0x7F7FFFFFu;
    }
    std::memcpy(&value, &bits, sizeof(value));
    return value;
}

float VU1Interpreter::normalizeResult(float value, uint32_t &laneFlags) const
{
    uint32_t bits = 0;
    std::memcpy(&bits, &value, sizeof(bits));
    const uint32_t sign = bits & 0x80000000u;
    const uint32_t magnitude = bits & 0x7FFFFFFFu;
    const uint32_t exponent = (bits >> 23) & 0xFFu;

    laneFlags = sign != 0u ? 0x2u : 0u;
    if (magnitude == 0u)
    {
        laneFlags |= 0x1u;
    }
    else if (exponent == 0u)
    {
        laneFlags |= 0x5u;
        bits = sign;
    }
    else if (exponent == 0xFFu)
    {
        laneFlags |= 0x8u;
        bits = sign | 0x7F7FFFFFu;
    }

    std::memcpy(&value, &bits, sizeof(value));
    return value;
}

uint32_t VU1Interpreter::microAddressMask() const
{
    return m_unit == Unit::VU1 ? 0x3FFFu : 0x0FFFu;
}

int32_t VU1Interpreter::readBranchVi(uint8_t reg) const
{
    if (reg == 0u)
        return 0;
    if (m_viBranchBackupValid &&
        m_viBranchBackupReg == reg)
    {
        return m_viBranchBackupValue;
    }
    return m_state.vi[reg];
}

void VU1Interpreter::recordViWriteForBranch(uint8_t reg, int32_t oldValue)
{
    if (reg == 0u)
        return;
    m_viBranchBackupValue = oldValue;
    m_viBranchBackupReg = reg;
    m_viBranchBackupValid = true;
}

void VU1Interpreter::applyDest(float *dst, const float *result, uint8_t dest)
{
    if (dst == m_state.vf[0])
        return;
    if (dest & 0x8u)
        dst[0] = result[0];
    if (dest & 0x4u)
        dst[1] = result[1];
    if (dest & 0x2u)
        dst[2] = result[2];
    if (dest & 0x1u)
        dst[3] = result[3];
}

void VU1Interpreter::applyDestAcc(const float *result, uint8_t dest)
{
    applyDest(m_state.acc, result, dest);
}

void VU1Interpreter::normalizeFmacResult(float *result, uint8_t dest,
                                         uint8_t laneFlags[4])
{
    for (uint32_t component = 0; component < 4u; ++component)
    {
        laneFlags[component] = 0u;
        if ((dest & laneForComponent(component)) == 0u)
            continue;

        uint32_t bits = 0u;
        std::memcpy(&bits, &result[component], sizeof(bits));
        const uint32_t exp = (bits >> 23) & 0xFFu;
        if (exp != 0u && exp != 0xFFu)
        {
            laneFlags[component] = (bits & 0x80000000u) != 0u ? 0x2u : 0u;
            continue;
        }

        long double exactResult = 0.0L;
        if (calculateFmacExactResult(component, exactResult))
        {
            laneFlags[component] = normalizeFmacExactResult(result[component], exactResult);
            continue;
        }

        uint32_t flags = 0u;
        result[component] = normalizeResult(result[component], flags);
        laneFlags[component] = static_cast<uint8_t>(flags);
    }
}

bool VU1Interpreter::calculateFmacExactResult(uint32_t component,
                                               long double &result) const
{
    const uint32_t upper = m_currentUpperInstruction;
    const uint8_t op = static_cast<uint8_t>(upper & 0x3Fu);
    const uint8_t special = op >= 0x3Cu
                                ? static_cast<uint8_t>((upper & 3u) | ((upper >> 4) & 0x7Cu))
                                : 0xFFu;
    const uint8_t fs = FS(upper);
    const uint8_t ft = FT(upper);

    const auto operand = [this](float value)
    {
        return static_cast<long double>(normalizeOperand(value));
    };
    const auto vs = [&](uint32_t lane)
    {
        return operand(m_state.vf[fs][lane]);
    };
    const auto vt = [&](uint32_t lane)
    {
        return operand(m_state.vf[ft][lane]);
    };
    const auto acc = [&](uint32_t lane)
    {
        return operand(m_state.acc[lane]);
    };

    const long double q = operand(m_state.q);
    const long double i = operand(m_state.i);

    if (op < 0x3Cu)
    {
        if (op <= 0x03u)
            result = vs(component) + vt(op & 3u);
        else if (op <= 0x07u)
            result = vs(component) - vt(op & 3u);
        else if (op <= 0x0Bu)
            result = acc(component) + vs(component) * vt(op & 3u);
        else if (op <= 0x0Fu)
            result = acc(component) - vs(component) * vt(op & 3u);
        else if (op >= 0x18u && op <= 0x1Bu)
            result = vs(component) * vt(op & 3u);
        else
        {
            switch (op)
            {
            case 0x1Cu:
                result = vs(component) * q;
                break;
            case 0x1Eu:
                result = vs(component) * i;
                break;
            case 0x20u:
                result = vs(component) + q;
                break;
            case 0x21u:
                result = acc(component) + vs(component) * q;
                break;
            case 0x22u:
                result = vs(component) + i;
                break;
            case 0x23u:
                result = acc(component) + vs(component) * i;
                break;
            case 0x24u:
                result = vs(component) - q;
                break;
            case 0x25u:
                result = acc(component) - vs(component) * q;
                break;
            case 0x26u:
                result = vs(component) - i;
                break;
            case 0x27u:
                result = acc(component) - vs(component) * i;
                break;
            case 0x28u:
                result = vs(component) + vt(component);
                break;
            case 0x29u:
                result = acc(component) + vs(component) * vt(component);
                break;
            case 0x2Au:
                result = vs(component) * vt(component);
                break;
            case 0x2Cu:
                result = vs(component) - vt(component);
                break;
            case 0x2Du:
                result = acc(component) - vs(component) * vt(component);
                break;
            case 0x2Eu:
            {
                static constexpr uint8_t left[4] = {1u, 2u, 0u, 3u};
                static constexpr uint8_t right[4] = {2u, 0u, 1u, 3u};
                result = component == 3u
                             ? 0.0L
                             : acc(component) - vs(left[component]) * vt(right[component]);
                break;
            }
            default:
                return false;
            }
        }
        return true;
    }

    if (special <= 0x03u)
        result = vs(component) + vt(special & 3u);
    else if (special <= 0x07u)
        result = vs(component) - vt(special & 3u);
    else if (special <= 0x0Bu)
        result = acc(component) + vs(component) * vt(special & 3u);
    else if (special <= 0x0Fu)
        result = acc(component) - vs(component) * vt(special & 3u);
    else if (special >= 0x18u && special <= 0x1Bu)
        result = vs(component) * vt(special & 3u);
    else
    {
        switch (special)
        {
        case 0x1Cu:
            result = vs(component) * q;
            break;
        case 0x1Eu:
            result = vs(component) * i;
            break;
        case 0x20u:
            result = vs(component) + q;
            break;
        case 0x21u:
            result = acc(component) + vs(component) * q;
            break;
        case 0x22u:
            result = vs(component) + i;
            break;
        case 0x23u:
            result = acc(component) + vs(component) * i;
            break;
        case 0x24u:
            result = vs(component) - q;
            break;
        case 0x25u:
            result = acc(component) - vs(component) * q;
            break;
        case 0x26u:
            result = vs(component) - i;
            break;
        case 0x27u:
            result = acc(component) - vs(component) * i;
            break;
        case 0x28u:
            result = vs(component) + vt(component);
            break;
        case 0x29u:
            result = acc(component) + vs(component) * vt(component);
            break;
        case 0x2Au:
            result = vs(component) * vt(component);
            break;
        case 0x2Cu:
            result = vs(component) - vt(component);
            break;
        case 0x2Du:
            result = acc(component) - vs(component) * vt(component);
            break;
        case 0x2Eu:
        {
            static constexpr uint8_t left[4] = {1u, 2u, 0u, 3u};
            static constexpr uint8_t right[4] = {2u, 0u, 1u, 3u};
            result = component == 3u
                         ? 0.0L
                         : vs(left[component]) * vt(right[component]);
            break;
        }
        default:
            return false;
        }
    }
    return true;
}

uint8_t VU1Interpreter::normalizeFmacExactResult(float &value,
                                                  long double exactResult) const
{
    const bool negative = std::signbit(exactResult);
    const long double magnitude = std::fabs(exactResult);
    const long double maximum = static_cast<long double>(std::numeric_limits<float>::max());
    const long double minimum = static_cast<long double>(std::numeric_limits<float>::min());
    uint8_t flags = negative ? 0x2u : 0u;

    uint32_t bits = negative ? 0x80000000u : 0u;
    if (magnitude == 0.0L)
    {
        flags |= 0x1u;
        std::memcpy(&value, &bits, sizeof(value));
    }
    else if (magnitude > maximum)
    {
        flags |= 0x8u;
        bits |= 0x7F7FFFFFu;
        std::memcpy(&value, &bits, sizeof(value));
    }
    else if (magnitude < minimum)
    {
        flags |= 0x5u;
        std::memcpy(&value, &bits, sizeof(value));
    }

    return flags;
}

uint32_t VU1Interpreter::calculateFmacProductSticky(uint8_t dest) const
{
    uint32_t extraSticky = 0u;
    const uint32_t upper = m_currentUpperInstruction;
    const uint8_t op = static_cast<uint8_t>(upper & 0x3Fu);
    const uint8_t special = op >= 0x3Cu ? static_cast<uint8_t>((upper & 3u) | ((upper >> 4) & 0x7Cu)) : 0xFFu;
    const bool productSum =
        (op >= 0x08u && op <= 0x0Fu) ||
        op == 0x21u || op == 0x23u || op == 0x25u || op == 0x27u ||
        op == 0x29u || op == 0x2Du || op == 0x2Eu ||
        (special >= 0x08u && special <= 0x0Fu) ||
        special == 0x21u || special == 0x23u || special == 0x25u ||
        special == 0x27u || special == 0x29u || special == 0x2Du;
    if (!productSum)
        return 0u;

    const uint8_t fs = FS(upper);
    const uint8_t ft = FT(upper);
    for (uint32_t component = 0; component < 4u; ++component)
    {
        if ((dest & laneForComponent(component)) == 0u)
            continue;
        static constexpr uint8_t crossLeft[4] = {1u, 2u, 0u, 3u};
        static constexpr uint8_t crossRight[4] = {2u, 0u, 1u, 3u};
        const uint8_t leftComponent = op == 0x2Eu ? crossLeft[component] : static_cast<uint8_t>(component);
        const float left = normalizeOperand(m_state.vf[fs][leftComponent]);
        float right = 0.0f;
        if ((op >= 0x08u && op <= 0x0Fu) || (special >= 0x08u && special <= 0x0Fu))
        {
            right = normalizeOperand(m_state.vf[ft][(op >= 0x08u && op <= 0x0Fu ? op : special) & 3u]);
        }
        else if (op == 0x21u || op == 0x25u || special == 0x21u || special == 0x25u)
        {
            right = normalizeOperand(m_state.q);
        }
        else if (op == 0x23u || op == 0x27u || special == 0x23u || special == 0x27u)
        {
            right = normalizeOperand(m_state.i);
        }
        else if (op == 0x2Eu)
        {
            right = normalizeOperand(m_state.vf[ft][crossRight[component]]);
        }
        else
        {
            right = normalizeOperand(m_state.vf[ft][component]);
        }

        float product = left * right;
        uint32_t pbits = 0u;
        std::memcpy(&pbits, &product, sizeof(pbits));
        const uint32_t pexp = (pbits >> 23) & 0xFFu;
        uint8_t productFlags = 0u;
        if (pexp != 0u && pexp != 0xFFu)
        {
            productFlags = (pbits & 0x80000000u) != 0u ? 0x2u : 0u;
        }
        else
        {
            const long double exactProduct = static_cast<long double>(left) * static_cast<long double>(right);
            productFlags = normalizeFmacExactResult(product, exactProduct);
        }
        // Product-sum instructions report Z/S/U/O from the add/subtract result
        // as current flags, while every product condition accumulates into the
        // corresponding sticky flag.
        extraSticky |= productFlags & 0xFu;
    }
    return extraSticky;
}

void VU1Interpreter::updateFmacFlags(const uint8_t laneFlags[4], uint8_t dest,
                                     uint32_t extraSticky)
{
    if (dest == 0u)
        return;

    uint32_t mac = 0u;
    uint32_t status = 0u;
    for (uint32_t component = 0; component < 4u; ++component)
    {
        const uint8_t lane = laneForComponent(component);
        if ((dest & lane) == 0u)
            continue;

        const uint32_t flags = laneFlags[component];
        if ((flags & 0x1u) != 0u)
            mac |= lane;
        if ((flags & 0x2u) != 0u)
            mac |= static_cast<uint32_t>(lane) << 4;
        if ((flags & 0x4u) != 0u)
            mac |= static_cast<uint32_t>(lane) << 8;
        if ((flags & 0x8u) != 0u)
            mac |= static_cast<uint32_t>(lane) << 12;
        status |= flags;
    }

    if (t_vu1FastMode)
    {
        m_state.mac = mac;
        m_state.status = (m_state.status & 0xFF0u) | (status & 0xFu) | (((status & 0xFu) | extraSticky) << 6);
        return;
    }

    FlagPipelineEntry *entry = nullptr;
    uint32_t entryIdx = 0u;
    for (uint32_t idx = 0u; idx < m_flagPipeline.size(); ++idx)
    {
        if (!m_flagPipeline[idx].valid)
        {
            entry = &m_flagPipeline[idx];
            entryIdx = idx;
            break;
        }
    }
    if (!entry)
    {
        reportReservedInstruction(true, 0xFFFFFFFFu);
        return;
    }

    *entry = {};
    entry->valid = true;
    entry->issueCycle = m_cycle;
    entry->readyCycle = m_cycle + kFmacLatency;
    entry->mac = mac;
    entry->status = status;
    entry->extraSticky = extraSticky;
    entry->writesMac = true;
    entry->writesStatus = true;
    pipeMasks(m_unit).flags |= (1u << entryIdx);
}

void VU1Interpreter::applyFmacDest(float *dst, float *result, uint8_t dest)
{
    uint8_t laneFlags[4]{};
    normalizeFmacResult(result, dest, laneFlags);
    updateFmacFlags(laneFlags, dest, calculateFmacProductSticky(dest));
    applyDest(dst, result, dest);
}

void VU1Interpreter::applyFmacDestAcc(float *result, uint8_t dest)
{
    uint8_t laneFlags[4]{};
    normalizeFmacResult(result, dest, laneFlags);
    updateFmacFlags(laneFlags, dest, calculateFmacProductSticky(dest));
    applyDestAcc(result, dest);
}

void VU1Interpreter::queueFsset(uint16_t immediate)
{
    if (t_vu1FastMode)
    {
        m_state.status = (m_state.status & 0x03Fu) | (static_cast<uint32_t>(immediate) & 0xFC0u);
        return;
    }
    ActivePipelineMasks &masks = pipeMasks(m_unit);
    uint32_t m = masks.flags;
    while (m != 0u)
    {
        const uint32_t idx = popLsbIndex(m);
        FlagPipelineEntry &entry = m_flagPipeline[idx];
        if (entry.valid && entry.issueCycle == m_cycle)
            entry.writesStatus = false;
    }

    for (uint32_t idx = 0u; idx < m_flagPipeline.size(); ++idx)
    {
        FlagPipelineEntry &entry = m_flagPipeline[idx];
        if (!entry.valid)
        {
            entry = {};
            entry.valid = true;
            entry.issueCycle = m_cycle;
            entry.readyCycle = m_cycle + kFmacLatency;
            entry.status = static_cast<uint32_t>(immediate) & 0xFC0u;
            entry.writesSticky = true;
            masks.flags |= (1u << idx);
            return;
        }
    }
    reportReservedInstruction(false, 0xFFFFFFFEu);
}

void VU1Interpreter::queueClip(uint32_t clip)
{
    if (t_vu1FastMode)
    {
        m_workingClip = ((m_state.clip << 6) | (clip & 0x3Fu)) & 0xFFFFFFu;
        m_state.clip = m_workingClip;
        return;
    }
    m_workingClip = ((m_workingClip << 6) | (clip & 0x3Fu)) & 0xFFFFFFu;
    ActivePipelineMasks &masks = pipeMasks(m_unit);
    for (uint32_t idx = 0u; idx < m_flagPipeline.size(); ++idx)
    {
        FlagPipelineEntry &entry = m_flagPipeline[idx];
        if (!entry.valid)
        {
            entry = {};
            entry.valid = true;
            entry.issueCycle = m_cycle;
            entry.readyCycle = m_cycle + kFmacLatency;
            entry.clip = m_workingClip;
            entry.writesClip = true;
            masks.flags |= (1u << idx);
            return;
        }
    }
    reportReservedInstruction(true, 0xFFFFFFFDu);
}

void VU1Interpreter::queueFcset(uint32_t clip)
{
    m_workingClip = clip & 0xFFFFFFu;
    if (t_vu1FastMode)
    {
        m_state.clip = m_workingClip;
        return;
    }
    ActivePipelineMasks &masks = pipeMasks(m_unit);
    uint32_t m = masks.flags;
    while (m != 0u)
    {
        const uint32_t idx = popLsbIndex(m);
        FlagPipelineEntry &entry = m_flagPipeline[idx];
        if (entry.valid && entry.issueCycle == m_cycle)
            entry.writesClip = false;
    }
    for (uint32_t idx = 0u; idx < m_flagPipeline.size(); ++idx)
    {
        FlagPipelineEntry &entry = m_flagPipeline[idx];
        if (!entry.valid)
        {
            entry = {};
            entry.valid = true;
            entry.issueCycle = m_cycle;
            entry.readyCycle = m_cycle + kFmacLatency;
            entry.clip = m_workingClip;
            entry.writesClip = true;
            masks.flags |= (1u << idx);
            return;
        }
    }
    reportReservedInstruction(false, 0xFFFFFFFAu);
}

void VU1Interpreter::queueQ(float value, uint32_t latency, uint32_t statusDi)
{
    uint32_t ignoredFlags = 0u;
    value = normalizeResult(value, ignoredFlags);
    if (t_vu1FastMode)
    {
        m_state.q = value;
        const uint32_t currentDi = statusDi & 0x30u;
        m_state.status = (m_state.status & 0xFCFu) | currentDi | (currentDi << 6);
        return;
    }
    m_fdiv.valid = true;
    m_fdiv.readyCycle = m_cycle + latency;
    m_fdiv.value = value;
    m_fdiv.statusDi = statusDi & 0x30u;
}

void VU1Interpreter::queueP(float value, uint32_t latency)
{
    uint32_t ignoredFlags = 0u;
    value = normalizeResult(value, ignoredFlags);
    if (t_vu1FastMode)
    {
        m_state.p = value;
        return;
    }
    ActivePipelineMasks &masks = pipeMasks(m_unit);
    for (uint32_t idx = 0u; idx < m_efu.size(); ++idx)
    {
        ScalarPipelineEntry &entry = m_efu[idx];
        if (!entry.valid)
        {
            entry.valid = true;
            entry.readyCycle = m_cycle + latency;
            entry.value = value;
            // EFU throughput is one cycle shorter than result visibility.
            m_efuResourceReady = m_cycle + (latency > 0u ? latency - 1u : 0u);
            masks.efu |= (1u << idx);
            return;
        }
    }
    reportReservedInstruction(false, 0xFFFFFFF9u);
}

void VU1Interpreter::queueStore(uint32_t address, const uint32_t words[4], uint8_t laneMask)
{
    if (t_vu1FastMode)
    {
        if (m_activeVuData && address + 16u <= m_activeVuDataSize)
        {
            if (laneMask == 0xFu)
            {
                std::memcpy(m_activeVuData + address, words, 16u);
            }
            else if (laneMask != 0u)
            {
                uint32_t oldWords[4]{};
                std::memcpy(oldWords, m_activeVuData + address, sizeof(oldWords));
                for (uint32_t component = 0; component < 4u; ++component)
                {
                    if ((laneMask & laneForComponent(component)) != 0u)
                        oldWords[component] = words[component];
                }
                std::memcpy(m_activeVuData + address, oldWords, sizeof(oldWords));
            }
        }
        return;
    }
    ActivePipelineMasks &masks = pipeMasks(m_unit);
    for (uint32_t idx = 0u; idx < m_storePipeline.size(); ++idx)
    {
        PendingStore &store = m_storePipeline[idx];
        if (!store.valid)
        {
            store.valid = true;
            store.readyCycle = m_cycle + 1u;
            store.address = address;
            store.laneMask = laneMask;
            std::copy(words, words + 4, store.words.begin());
            masks.stores |= (1u << idx);
            return;
        }
    }
    reportReservedInstruction(false, 0xFFFFFFFCu);
}

void VU1Interpreter::queueVfWrite(uint8_t reg, uint8_t laneMask,
                                  const float value[4], uint32_t latency)
{
    if (reg == 0u || laneMask == 0u)
        return;
    ActivePipelineMasks &masks = pipeMasks(m_unit);
    for (uint32_t idx = 0u; idx < m_vfWritePipeline.size(); ++idx)
    {
        PendingVfWrite &write = m_vfWritePipeline[idx];
        if (!write.valid)
        {
            write = {};
            write.valid = true;
            write.readyCycle = m_cycle + latency;
            write.sequence = ++m_nextWriteSequence;
            write.reg = reg;
            write.laneMask = laneMask;
            std::copy(value, value + 4, write.value.begin());
            for (uint32_t component = 0; component < 4u; ++component)
            {
                if ((laneMask & laneForComponent(component)) != 0u)
                    m_vfLatestWrite[reg][component] = write.sequence;
            }
            masks.vfWrites |= (1u << idx);
            return;
        }
    }
    reportReservedInstruction(false, 0xFFFFFFF7u);
}

void VU1Interpreter::queueViWrite(uint8_t reg, int32_t value, uint32_t latency)
{
    if (reg == 0u)
        return;
    ActivePipelineMasks &masks = pipeMasks(m_unit);
    for (uint32_t idx = 0u; idx < m_viWritePipeline.size(); ++idx)
    {
        PendingViWrite &write = m_viWritePipeline[idx];
        if (!write.valid)
        {
            write = {};
            write.valid = true;
            write.readyCycle = m_cycle + latency;
            write.sequence = ++m_nextWriteSequence;
            write.reg = reg;
            write.value = value;
            m_viLatestWrite[reg] = write.sequence;
            masks.viWrites |= (1u << idx);
            return;
        }
    }
    reportReservedInstruction(false, 0xFFFFFFF6u);
}

void VU1Interpreter::queueAccWrite(uint8_t laneMask, const float value[4], uint32_t latency)
{
    if (laneMask == 0u)
        return;
    ActivePipelineMasks &masks = pipeMasks(m_unit);
    for (uint32_t idx = 0u; idx < m_accWritePipeline.size(); ++idx)
    {
        PendingAccWrite &write = m_accWritePipeline[idx];
        if (!write.valid)
        {
            write = {};
            write.valid = true;
            write.readyCycle = m_cycle + latency;
            write.sequence = ++m_nextWriteSequence;
            write.laneMask = laneMask;
            std::copy(value, value + 4, write.value.begin());
            for (uint32_t component = 0; component < 4u; ++component)
            {
                if ((laneMask & laneForComponent(component)) != 0u)
                    m_accLatestWrite[component] = write.sequence;
            }
            masks.accWrites |= (1u << idx);
            return;
        }
    }
    reportReservedInstruction(true, 0xFFFFFFF5u);
}

void VU1Interpreter::commitReadyPipelines()
{
    ActivePipelineMasks &masks = pipeMasks(m_unit);
    if (masks.flags != 0u)
    {
        uint32_t m = masks.flags;
        while (m != 0u)
        {
            const uint32_t idx = popLsbIndex(m);
            FlagPipelineEntry &entry = m_flagPipeline[idx];
            if (!entry.valid || entry.readyCycle > m_cycle)
                continue;

            if (entry.writesMac)
                m_state.mac = entry.mac;
            if (entry.writesStatus)
            {
                const uint32_t current = entry.status & 0xFu;
                m_state.status = (m_state.status & 0xFF0u) | current | ((current | entry.extraSticky) << 6);
            }
            if (entry.writesSticky)
            {
                m_state.status = (m_state.status & 0x03Fu) | (entry.status & 0xFC0u);
            }
            if (entry.writesClip)
                m_state.clip = entry.clip;
            entry = {};
            masks.flags &= ~(1u << idx);
        }
    }

    if (m_fdiv.valid && m_fdiv.readyCycle <= m_cycle)
    {
        m_state.q = m_fdiv.value;
        const uint32_t currentDi = m_fdiv.statusDi & 0x30u;
        m_state.status = (m_state.status & 0xFCFu) | currentDi | (currentDi << 6);
        m_fdiv = {};
    }

    if (masks.efu != 0u)
    {
        uint32_t m = masks.efu;
        while (m != 0u)
        {
            const uint32_t idx = popLsbIndex(m);
            ScalarPipelineEntry &entry = m_efu[idx];
            if (entry.valid && entry.readyCycle <= m_cycle)
            {
                m_state.p = entry.value;
                entry = {};
                masks.efu &= ~(1u << idx);
            }
        }
    }

    if (masks.stores != 0u)
    {
        uint32_t m = masks.stores;
        while (m != 0u)
        {
            const uint32_t idx = popLsbIndex(m);
            PendingStore &store = m_storePipeline[idx];
            if (!store.valid || store.readyCycle > m_cycle)
                continue;
            if (m_activeVuData && store.address + 16u <= m_activeVuDataSize)
            {
                uint32_t oldWords[4]{};
                std::memcpy(oldWords, m_activeVuData + store.address, sizeof(oldWords));
                for (uint32_t component = 0; component < 4u; ++component)
                {
                    if ((store.laneMask & laneForComponent(component)) != 0u)
                        oldWords[component] = store.words[component];
                }
                std::memcpy(m_activeVuData + store.address, oldWords, sizeof(oldWords));
            }
            store = {};
            masks.stores &= ~(1u << idx);
        }
    }

    if (masks.vfWrites != 0u)
    {
        uint32_t m = masks.vfWrites;
        while (m != 0u)
        {
            const uint32_t idx = popLsbIndex(m);
            PendingVfWrite &write = m_vfWritePipeline[idx];
            if (!write.valid || write.readyCycle > m_cycle)
                continue;
            for (uint32_t component = 0; component < 4u; ++component)
            {
                if ((write.laneMask & laneForComponent(component)) != 0u &&
                    m_vfLatestWrite[write.reg][component] == write.sequence)
                {
                    m_state.vf[write.reg][component] = write.value[component];
                }
            }
            write = {};
            masks.vfWrites &= ~(1u << idx);
        }
    }

    if (masks.viWrites != 0u)
    {
        uint32_t m = masks.viWrites;
        while (m != 0u)
        {
            const uint32_t idx = popLsbIndex(m);
            PendingViWrite &write = m_viWritePipeline[idx];
            if (!write.valid || write.readyCycle > m_cycle)
                continue;
            if (m_viLatestWrite[write.reg] == write.sequence)
                m_state.vi[write.reg] = static_cast<int16_t>(write.value);
            write = {};
            masks.viWrites &= ~(1u << idx);
        }
    }

    if (masks.accWrites != 0u)
    {
        uint32_t m = masks.accWrites;
        while (m != 0u)
        {
            const uint32_t idx = popLsbIndex(m);
            PendingAccWrite &write = m_accWritePipeline[idx];
            if (!write.valid || write.readyCycle > m_cycle)
                continue;
            for (uint32_t component = 0; component < 4u; ++component)
            {
                if ((write.laneMask & laneForComponent(component)) != 0u &&
                    m_accLatestWrite[component] == write.sequence)
                {
                    m_state.acc[component] = write.value[component];
                }
            }
            write = {};
            masks.accWrites &= ~(1u << idx);
        }
    }
}

void VU1Interpreter::progressXgkick()
{
    if (!m_xgkick.active || !m_activeVuData || m_activeVuDataSize == 0u)
        return;

    ++m_xgkick.cycleCredit;
    while (m_xgkick.active && m_xgkick.cycleCredit >= 2u)
    {
        m_xgkick.cycleCredit -= 2u;
        if (m_xgkick.copiedBytes > XgkickPipeline::kBufferSize - 16u)
        {
            static std::atomic<int> s_ovf1{0};
            if (s_ovf1.fetch_add(1, std::memory_order_relaxed) < 8)
            {
                std::fprintf(stderr, "[vu1:xgkick_ovf1] pc=0x%x src=0x%x copied=%u dataSize=%u\n",
                             m_state.pc, m_xgkick.sourceAddress, m_xgkick.copiedBytes, m_activeVuDataSize);
            }
            reportReservedInstruction(false, 0xFFFFFFFBu);
            m_xgkick.active = false;
            return;
        }

        const uint32_t qwordOffset = m_xgkick.copiedBytes;
        for (uint32_t i = 0; i < 16u; ++i)
        {
            const uint32_t source = (m_xgkick.sourceAddress + m_xgkick.copiedBytes + i) % m_activeVuDataSize;
            m_xgkick.packet[m_xgkick.copiedBytes + i] = m_activeVuData[source];
        }
        m_xgkick.copiedBytes += 16u;

        if (m_xgkick.currentTagEnd == 0u)
        {
            uint64_t tagLo = 0;
            std::memcpy(&tagLo, m_xgkick.packet.data() + qwordOffset, sizeof(tagLo));
            const uint32_t nloop = static_cast<uint32_t>(tagLo & 0x7FFFu);
            const uint32_t format = static_cast<uint32_t>((tagLo >> 58) & 0x3u);
            uint32_t nreg = static_cast<uint32_t>((tagLo >> 60) & 0xFu);
            if (nreg == 0u)
                nreg = 16u;

            uint64_t tagBytes = 16u;
            if (format == 0u)
                tagBytes += static_cast<uint64_t>(nloop) * nreg * 16u;
            else if (format == 1u)
                tagBytes += ((static_cast<uint64_t>(nloop) * nreg + 1u) & ~1ull) * 8u;
            else if (format == 2u || format == 3u) // FLG=3 ("disabled" in the GS manual) behaves exactly like IMAGE: NLOOP qwords of image data.
                tagBytes += static_cast<uint64_t>(nloop) * 16u;
            else
            {
                reportReservedInstruction(false, 0xFFFFFFF8u);
                m_xgkick.active = false;
                return;
            }

            if (tagBytes > XgkickPipeline::kBufferSize - qwordOffset)
            {
                static std::atomic<int> s_ovf2{0};
                const int ovfIdx = s_ovf2.fetch_add(1, std::memory_order_relaxed);
                if (ovfIdx < 8)
                {
                    uint64_t tagHi = 0;
                    std::memcpy(&tagHi, m_xgkick.packet.data() + qwordOffset + 8u, sizeof(tagHi));
                    std::fprintf(stderr,
                                 "[vu1:xgkick_ovf2] pc=0x%x src=0x%x qOff=%u tagLo=0x%016llx tagHi=0x%016llx nloop=%u fmt=%u nreg=%u eop=%u tagBytes=%llu vi=(%d,%d,%d,%d,%d,%d,%d,%d,%d,%d,%d,%d,%d,%d,%d,%d) top=0x%x itop=0x%x\n",
                                 m_state.pc, m_xgkick.sourceAddress, qwordOffset,
                                 static_cast<unsigned long long>(tagLo),
                                 static_cast<unsigned long long>(tagHi),
                                 nloop, format, nreg, static_cast<unsigned>((tagLo >> 15) & 1u),
                                 static_cast<unsigned long long>(tagBytes),
                                 m_state.vi[0], m_state.vi[1], m_state.vi[2], m_state.vi[3],
                                 m_state.vi[4], m_state.vi[5], m_state.vi[6], m_state.vi[7],
                                 m_state.vi[8], m_state.vi[9], m_state.vi[10], m_state.vi[11],
                                 m_state.vi[12], m_state.vi[13], m_state.vi[14], m_state.vi[15],
                                 m_state.top, m_state.itop);
                    if (ovfIdx == 0 && t_activeVuCode)
                    {
                        const uint32_t dumpStart = (m_state.pc >= 0x80u) ? (m_state.pc - 0x80u) : 0u;
                        const uint32_t dumpEnd = std::min<uint32_t>(t_activeVuCodeSize, m_state.pc + 0x180u);
                        for (uint32_t a = dumpStart; a + 8u <= dumpEnd; a += 8u)
                        {
                            uint32_t lo = 0, hi = 0;
                            std::memcpy(&lo, t_activeVuCode + a, 4);
                            std::memcpy(&hi, t_activeVuCode + a + 4, 4);
                            std::fprintf(stderr, "  [vu1_code %04x] %08x %08x\n", a, hi, lo);
                        }
                    }
                }
                reportReservedInstruction(false, 0xFFFFFFFBu);
                m_xgkick.active = false;
                return;
            }
            m_xgkick.currentTagEnd = qwordOffset + static_cast<uint32_t>(tagBytes);
            m_xgkick.currentTagEop = ((tagLo >> 15) & 1u) != 0u;
            if (m_xgkick.currentTagEop)
                m_xgkick.totalBytes = m_xgkick.currentTagEnd;
        }

        if (m_xgkick.copiedBytes >= m_xgkick.currentTagEnd)
        {
            if (m_xgkick.currentTagEop)
                finishXgkick();
            else
            {
                // The next transferred qword is another GIFtag.
                m_xgkick.currentTagEnd = 0u;
                m_xgkick.currentTagEop = false;
            }
        }
    }
}

namespace
{
    // MSAE_VU1_XGKICK_HIST=1 -- how many XGKICKs (i.e. sub-batch packets) one VU1
    // run emits. Decides whether a MSCAL processes one batch or a chain of them.
    // Thread-local so VU0 running on the EE thread never races with VU1 on the async worker.
    thread_local uint64_t g_xgkickThisRun = 0;
    uint64_t g_xgkickRunCount = 0;
    uint64_t g_xgkickPerRunHist[33] = {};
    // MSAE_VU1_LEGPROBE=1 -- record per-run XGKICK (byte address, byte count) so the
    // 0x1c28 leg probe can dump exactly which vuMem ranges leave VU1, in order.
    bool g_legProbeOn = (std::getenv("MSAE_VU1_LEGPROBE") != nullptr);
    uint32_t g_legKickAddr[64] = {};
    uint32_t g_legKickBytes[64] = {};
    uint32_t g_legKickCount = 0u;

    struct HleDiffKick
    {
        uint32_t sourceAddr = 0u;
        std::vector<uint8_t> bytes;
    };
    struct HleDiffRecorder
    {
        bool active = false;
        std::vector<HleDiffKick> kicks;
    };
    thread_local HleDiffRecorder t_hleDiffJitRec;

    void recordDiffPacket(std::vector<HleDiffKick> &out, const uint8_t *vuData, uint32_t dataSize, uint32_t qwordAddr)
    {
        const uint32_t sourceAddress = (qwordAddr * 16u) % dataSize;
        uint32_t srcOff = sourceAddress;
        std::vector<uint8_t> pkt;
        pkt.reserve(4096u);
        for (;;)
        {
            if (pkt.size() > 0x10000u - 16u)
                break;
            uint8_t tagBuf[16];
            for (uint32_t b = 0u; b < 16u; ++b)
                tagBuf[b] = vuData[(srcOff + b) % dataSize];
            pkt.insert(pkt.end(), tagBuf, tagBuf + 16u);
            uint64_t tagLo = 0ull;
            std::memcpy(&tagLo, tagBuf, sizeof(tagLo));
            const uint32_t nloop = static_cast<uint32_t>(tagLo & 0x7FFFu);
            const uint32_t format = static_cast<uint32_t>((tagLo >> 58) & 0x3u);
            uint32_t nreg = static_cast<uint32_t>((tagLo >> 60) & 0xFu);
            if (nreg == 0u)
                nreg = 16u;
            uint64_t tagBytes = 16u;
            if (format == 0u)
                tagBytes += static_cast<uint64_t>(nloop) * nreg * 16u;
            else if (format == 1u)
                tagBytes += ((static_cast<uint64_t>(nloop) * nreg + 1u) & ~1ull) * 8u;
            else
                tagBytes += static_cast<uint64_t>(nloop) * 16u;
            if (tagBytes > 0x10000u - (pkt.size() - 16u))
                break;
            const uint32_t payloadBytes = static_cast<uint32_t>(tagBytes) - 16u;
            for (uint32_t b = 0u; b < payloadBytes; ++b)
                pkt.push_back(vuData[(srcOff + 16u + b) % dataSize]);
            srcOff = (srcOff + static_cast<uint32_t>(tagBytes)) % dataSize;
            if (((tagLo >> 15) & 1u) != 0u)
                break;
        }
        out.push_back({sourceAddress, std::move(pkt)});
    }
}

namespace
{
    // MSAE_CAMLOG=1 -- camera/vehicle yaw parity probe.
    //
    // The geometry batch leaves the VU with its model->clip matrix still live in
    // vf01..vf04, where clip = vf04 + vf01*x + vf02*y + vf03*z (VU1_1C28_SPEC
    // §7). Sampling it at XGKICK time therefore yields, for every batch, the
    // batch origin in normalised device coordinates and the screen-space
    // direction of the model's local X/Y/Z axes. Comparing the projected local
    // forward axis against the same origin's motion over time gives the slip
    // angle the player actually sees, and comparing two batches from different
    // objects separates "the car is rotated" from "the camera is aimed wrong".
    //
    // Output is bounded so the probe is cheap: at most 24 distinct matrices per
    // 250 ms window.
    struct CamLogState
    {
        bool enabled = false;
        bool initialised = false;
        std::chrono::steady_clock::time_point windowStart{};
        std::chrono::steady_clock::time_point epoch{};
        uint32_t loggedThisWindow = 0u;
        bool fullDumpedThisWindow = false;
        uint64_t windowHashes[24] = {};
    };

    CamLogState &camLogState()
    {
        static CamLogState s;
        if (!s.initialised)
        {
            s.initialised = true;
            const char *env = std::getenv("MSAE_CAMLOG");
            s.enabled = env != nullptr && env[0] != '\0' && env[0] != '0';
            s.epoch = std::chrono::steady_clock::now();
            s.windowStart = s.epoch;
            if (s.enabled)
            {
                std::fprintf(stderr, "[camlog] enabled\n");
                std::fflush(stderr);
            }
        }
        return s;
    }

    struct CamLogProj
    {
        float x = 0.0f;
        float y = 0.0f;
    };

    inline CamLogProj camLogProject(float cx, float cy, float cw)
    {
        CamLogProj p{};
        if (cw > 1e-6f)
        {
            p.x = cx / cw;
            p.y = cy / cw;
        }
        return p;
    }

    inline CamLogProj camLogVanishing(float cx, float cy, float cw)
    {
        // Sign-preserving: an axis can point away from the camera, giving a
        // negative w, and its vanishing point is still well defined.
        CamLogProj p{};
        if (cw > 1e-5f || cw < -1e-5f)
        {
            p.x = cx / cw;
            p.y = cy / cw;
        }
        return p;
    }

    inline uint64_t camLogHash(const float *v)
    {
        uint64_t h = 1469598103934665603ull;
        for (int i = 0; i < 16; ++i)
        {
            uint32_t bits = 0u;
            std::memcpy(&bits, &v[i], sizeof(bits));
            h ^= static_cast<uint64_t>(bits);
            h *= 1099511628211ull;
        }
        return h;
    }

    void camLogSample(const VU1State &st, uint32_t bytes)
    {
        CamLogState &s = camLogState();
        if (!s.enabled || bytes == 0u)
            return;

        const auto now = std::chrono::steady_clock::now();
        if (std::chrono::duration_cast<std::chrono::milliseconds>(now - s.windowStart).count() >= 250)
        {
            s.windowStart = now;
            s.loggedThisWindow = 0u;
            s.fullDumpedThisWindow = false;
            for (auto &h : s.windowHashes)
                h = 0ull;
        }
        if (s.loggedThisWindow >= 24u)
            return;

        const uint64_t h = camLogHash(&st.vf[1][0]);

        // A >2 KiB packet is real geometry, not a HUD quad. Dump every VF register
        // for the first such packet of each window so the actual model->clip
        // matrix can be located when it is not sitting in vf01..vf04.
        if (!s.fullDumpedThisWindow && bytes >= 2048u)
        {
            s.fullDumpedThisWindow = true;
            const double tf = std::chrono::duration<double>(now - s.epoch).count();
            for (int i = 0; i < 32; ++i)
            {
                std::fprintf(stderr,
                             "[camlog:vf] t=%.3f bytes=%u r=%d (%.4f,%.4f,%.4f,%.4f)\n",
                             tf, bytes, i,
                             static_cast<double>(st.vf[i][0]), static_cast<double>(st.vf[i][1]),
                             static_cast<double>(st.vf[i][2]), static_cast<double>(st.vf[i][3]));
            }
            std::fflush(stderr);
        }

        for (uint32_t i = 0; i < s.loggedThisWindow; ++i)
        {
            if (s.windowHashes[i] == h)
                return;
        }
        s.windowHashes[s.loggedThisWindow++] = h;

        const float *o = st.vf[4];
        const CamLogProj po = camLogVanishing(o[0], o[1], o[3]);
        const double t = std::chrono::duration<double>(now - s.epoch).count();

        // Vanishing point of each model axis, i.e. where that axis direction
        // converges on screen. A 3D line through the batch origin along axis i
        // projects to the straight line origin->vp_i, so the car's apparent
        // heading needs no un-projection: compare vp_forward against the
        // principal point, which is where an axis parallel to the camera's view
        // direction converges. This is why the view matrix and the viewport
        // scale are no longer needed for the heading.
        const CamLogProj vx = camLogVanishing(st.vf[1][0], st.vf[1][1], st.vf[1][3]);
        const CamLogProj vy = camLogVanishing(st.vf[2][0], st.vf[2][1], st.vf[2][3]);
        const CamLogProj vz = camLogVanishing(st.vf[3][0], st.vf[3][1], st.vf[3][3]);
        // Third column of the world->view rotation, i.e. the camera's own forward
        // axis in world space, for the independent yaw_cam readout.
        const float *r0 = st.vf[25];
        const float *r1 = st.vf[26];
        const float *r2 = st.vf[27];

        std::fprintf(stderr,
                     "[camlog] t=%.3f bytes=%u w=%.3f o=(%.1f,%.1f) "
                     "vpX=(%.1f,%.1f) vpY=(%.1f,%.1f) vpZ=(%.1f,%.1f) "
                     "aw=(%.4f,%.4f,%.4f) "
                     "camF=(%.4f,%.4f,%.4f) camR=(%.4f,%.4f)\n",
                     t,
                     bytes,
                     static_cast<double>(o[3]),
                     static_cast<double>(po.x), static_cast<double>(po.y),
                     static_cast<double>(vx.x), static_cast<double>(vx.y),
                     static_cast<double>(vy.x), static_cast<double>(vy.y),
                     static_cast<double>(vz.x), static_cast<double>(vz.y),
                     // Homogeneous scale of each axis column. Needed to rebuild the
                     // vanishing point as a projective point, which is what makes the
                     // principal point computable: VP(d) is a linear combination of the
                     // three axis columns in (x, y, w), so the camera's own forward
                     // direction gives the principal point exactly.
                     static_cast<double>(st.vf[1][3]), static_cast<double>(st.vf[2][3]),
                     static_cast<double>(st.vf[3][3]),
                     static_cast<double>(r0[2]), static_cast<double>(r1[2]), static_cast<double>(r2[2]),
                     static_cast<double>(r0[0]), static_cast<double>(r1[0]));
        std::fflush(stderr);
    }
}

uint64_t MSAE_vu1LastRunKicks()
{
    return g_xgkickThisRun;
}

void VU1Interpreter::flushXgkickBatch()
{
    if (m_xgkickBatchBuf.empty())
        return;
    const uint32_t bytes = static_cast<uint32_t>(m_xgkickBatchBuf.size());
    if (m_activeMemory)
        m_activeMemory->submitGifPacket(GifPathId::Path1, m_xgkickBatchBuf.data(), bytes);
    else if (m_activeGs)
        m_activeGs->processGIFPacket(m_xgkickBatchBuf.data(), bytes);
    m_xgkickBatchBuf.clear();
}

void VU1Interpreter::finishXgkick()
{
    if (!m_xgkick.active)
        return;

    flushXgkickBatch();
    ++g_xgkickThisRun; // one packet leaves VU1 here
    if (g_legProbeOn && g_legKickCount < 64u)
    {
        g_legKickAddr[g_legKickCount] = m_xgkick.sourceAddress;
        g_legKickBytes[g_legKickCount] = m_xgkick.totalBytes;
        ++g_legKickCount;
    }
    camLogSample(m_state, m_xgkick.totalBytes);
    if (m_activeMemory)
        m_activeMemory->submitGifPacket(GifPathId::Path1, m_xgkick.packet.data(), m_xgkick.totalBytes);
    else if (m_activeGs)
        m_activeGs->processGIFPacket(m_xgkick.packet.data(), m_xgkick.totalBytes);
    m_xgkick.active = false;
}

void VU1Interpreter::startXgkick(uint32_t qwordAddress)
{
    if (m_unit != Unit::VU1 || !m_activeVuData || m_activeVuDataSize < 16u)
        return;

    const uint32_t sourceAddress = (qwordAddress * 16u) % m_activeVuDataSize;
    if (t_vu1FastMode)
    {
        if (sourceAddress + 16u <= m_activeVuDataSize)
        {
            uint32_t scanOff = sourceAddress;
            bool contiguous = true;
            for (;;)
            {
                if (scanOff + 16u > m_activeVuDataSize ||
                    (scanOff - sourceAddress) > XgkickPipeline::kBufferSize - 16u)
                {
                    contiguous = false;
                    break;
                }
                uint64_t tagLo = 0;
                std::memcpy(&tagLo, m_activeVuData + scanOff, sizeof(tagLo));
                const uint32_t nloop = static_cast<uint32_t>(tagLo & 0x7FFFu);
                const uint32_t format = static_cast<uint32_t>((tagLo >> 58) & 0x3u);
                uint32_t nreg = static_cast<uint32_t>((tagLo >> 60) & 0xFu);
                if (nreg == 0u)
                    nreg = 16u;

                uint64_t tagBytes = 16u;
                if (format == 0u)
                    tagBytes += static_cast<uint64_t>(nloop) * nreg * 16u;
                else if (format == 1u)
                    tagBytes += ((static_cast<uint64_t>(nloop) * nreg + 1u) & ~1ull) * 8u;
                else
                    tagBytes += static_cast<uint64_t>(nloop) * 16u;

                if (tagBytes > XgkickPipeline::kBufferSize - (scanOff - sourceAddress) ||
                    tagBytes > m_activeVuDataSize - scanOff)
                {
                    contiguous = false;
                    break;
                }
                scanOff += static_cast<uint32_t>(tagBytes);
                if (((tagLo >> 15) & 1u) != 0u)
                    break;
            }
            if (contiguous)
            {
                const uint32_t totalBytes = scanOff - sourceAddress;
                ++g_xgkickThisRun; // zero-copy packet leaves VU1 here
                if (g_legProbeOn && g_legKickCount < 64u)
                {
                    g_legKickAddr[g_legKickCount] = sourceAddress;
                    g_legKickBytes[g_legKickCount] = totalBytes;
                    ++g_legKickCount;
                }
                camLogSample(m_state, totalBytes);
                if (t_hleDiffJitRec.active)
                {
                    t_hleDiffJitRec.kicks.push_back(
                        {sourceAddress, std::vector<uint8_t>(m_activeVuData + sourceAddress, m_activeVuData + sourceAddress + totalBytes)});
                }
                if (m_xgkickBatchActive && !t_hleDiffJitRec.active && totalBytes <= 4096u)
                {
                    if (m_xgkickBatchBuf.capacity() < 65536u)
                        m_xgkickBatchBuf.reserve(65536u);
                    if (m_xgkickBatchBuf.size() + totalBytes > 65536u)
                        flushXgkickBatch();
                    const uint8_t *srcPtr = m_activeVuData + sourceAddress;
                    m_xgkickBatchBuf.insert(m_xgkickBatchBuf.end(), srcPtr, srcPtr + totalBytes);
                    return;
                }
                flushXgkickBatch();
                if (m_activeMemory)
                    m_activeMemory->submitGifPacket(GifPathId::Path1, m_activeVuData + sourceAddress, totalBytes);
                else if (m_activeGs)
                    m_activeGs->processGIFPacket(m_activeVuData + sourceAddress, totalBytes);
                return;
            }
        }

        flushXgkickBatch();
        uint32_t srcOff = sourceAddress;
        uint32_t dstOff = 0u;
        for (;;)
        {
            if (dstOff > XgkickPipeline::kBufferSize - 16u)
            {
                reportReservedInstruction(false, 0xFFFFFFFBu);
                return;
            }
            std::memcpy(m_xgkick.packet.data() + dstOff, m_activeVuData + srcOff, 16u);
            uint64_t tagLo = 0;
            std::memcpy(&tagLo, m_xgkick.packet.data() + dstOff, sizeof(tagLo));
            const uint32_t nloop = static_cast<uint32_t>(tagLo & 0x7FFFu);
            const uint32_t format = static_cast<uint32_t>((tagLo >> 58) & 0x3u);
            uint32_t nreg = static_cast<uint32_t>((tagLo >> 60) & 0xFu);
            if (nreg == 0u)
                nreg = 16u;

            uint64_t tagBytes = 16u;
            if (format == 0u)
                tagBytes += static_cast<uint64_t>(nloop) * nreg * 16u;
            else if (format == 1u)
                tagBytes += ((static_cast<uint64_t>(nloop) * nreg + 1u) & ~1ull) * 8u;
            else
                tagBytes += static_cast<uint64_t>(nloop) * 16u;

            if (tagBytes > XgkickPipeline::kBufferSize - dstOff)
            {
                reportReservedInstruction(false, 0xFFFFFFFBu);
                return;
            }

            const uint32_t payloadBytes = static_cast<uint32_t>(tagBytes) - 16u;
            if (payloadBytes > 0u)
            {
                uint32_t pSrc = (srcOff + 16u) % m_activeVuDataSize;
                uint32_t pDst = dstOff + 16u;
                uint32_t rem = payloadBytes;
                while (rem > 0u)
                {
                    const uint32_t chunk = std::min<uint32_t>(rem, m_activeVuDataSize - pSrc);
                    std::memcpy(m_xgkick.packet.data() + pDst, m_activeVuData + pSrc, chunk);
                    pSrc = (pSrc + chunk) % m_activeVuDataSize;
                    pDst += chunk;
                    rem -= chunk;
                }
            }

            dstOff += static_cast<uint32_t>(tagBytes);
            srcOff = (srcOff + static_cast<uint32_t>(tagBytes)) % m_activeVuDataSize;
            if (((tagLo >> 15) & 1u) != 0u)
                break;
        }
        if (t_hleDiffJitRec.active)
        {
            t_hleDiffJitRec.kicks.push_back(
                {sourceAddress, std::vector<uint8_t>(m_xgkick.packet.data(), m_xgkick.packet.data() + dstOff)});
        }
        if (m_activeMemory)
            m_activeMemory->submitGifPacket(GifPathId::Path1, m_xgkick.packet.data(), dstOff);
        else if (m_activeGs)
            m_activeGs->processGIFPacket(m_xgkick.packet.data(), dstOff);
        camLogSample(m_state, dstOff);
        return;
    }

    m_xgkick = {};
    m_xgkickBatchBuf.clear();
    m_xgkickBatchActive = false;
    m_xgkick.active = true;
    m_xgkick.sourceAddress = sourceAddress;
    m_xgkick.cycleCredit = 1u; // XGKICK's issue cycle counts toward PATH1.
    m_xgkick.issueCycle = m_cycle;
}

void VU1Interpreter::advanceOneCycle()
{
    ++m_cycle;
    m_state.cycles = m_cycle;
    // LSU commits become visible at the cycle boundary before PATH1 consumes
    // its next qword from VU memory.
    commitReadyPipelines();
    progressXgkick();
}

void VU1Interpreter::advanceTo(uint64_t targetCycle)
{
    while (m_cycle < targetCycle)
        advanceOneCycle();
}

bool VU1Interpreter::pipelinesPending() const
{
    const ActivePipelineMasks &masks = pipeMasks(m_unit);
    return m_fdiv.valid || m_xgkick.active ||
           (masks.flags | masks.efu | masks.stores | masks.vfWrites | masks.viWrites | masks.accWrites) != 0u;
}

void VU1Interpreter::flushPipelines()
{
    while (pipelinesPending())
        advanceOneCycle();
}

uint64_t VU1Interpreter::calculatePairReadyCycle(const DecodedInstructionPair &decoded) const
{
    uint64_t ready = m_cycle;
    const InstructionUsage *usages[2] = {
        &decoded.upperUsage,
        &decoded.lowerUsage};
    for (const InstructionUsage *usage : usages)
    {
        if (!usage)
            continue;
        for (uint32_t index = 0; index < usage->vfReadCount; ++index)
        {
            const VfAccess &access = usage->vfRead[index];
            for (uint32_t component = 0; component < 4u; ++component)
            {
                if ((access.lanes & laneForComponent(component)) != 0u)
                    ready = std::max(ready, m_vfReady[access.reg][component]);
            }
        }
        if (usage->viRead != 0u)
        {
            for (uint32_t reg = 1; reg < m_viReady.size(); ++reg)
            {
                if ((usage->viRead & (1u << reg)) != 0u)
                    ready = std::max(ready, m_viReady[reg]);
            }
        }
        if (usage->accRead != 0u)
        {
            for (uint32_t component = 0; component < 4u; ++component)
            {
                if ((usage->accRead & laneForComponent(component)) != 0u)
                    ready = std::max(ready, m_accReady[component]);
            }
        }
    }

    if (decoded.lowerUsage.pipeline == PipelineFdiv && m_fdiv.valid)
        ready = std::max(ready, m_fdiv.readyCycle);
    if (decoded.lowerUsage.pipeline == PipelineEfu)
        ready = std::max(ready, m_efuResourceReady);
    if (decoded.lowerUsage.waitQ && m_fdiv.valid)
        ready = std::max(ready, m_fdiv.readyCycle);
    if (decoded.lowerUsage.waitP)
    {
        for (const ScalarPipelineEntry &entry : m_efu)
            if (entry.valid)
                ready = std::max(ready, entry.readyCycle);
    }
    if (decoded.lowerUsage.pipeline == PipelineXgkick && m_xgkick.active)
        ready = std::max(ready, m_cycle + 1u);
    return ready;
}

void VU1Interpreter::markPairWrites(const DecodedInstructionPair &decoded)
{
    const VfAccess lowerWrite = decoded.lowerUsage.vfWrite;
    if (lowerWrite.reg != 0u &&
        decoded.suppressedLowerVf != lowerWrite.reg)
    {
        const uint32_t latency = decoded.lowerUsage.vfLatency != 0u
                                     ? decoded.lowerUsage.vfLatency
                                     : decoded.lowerUsage.latency;
        for (uint32_t component = 0; component < 4u; ++component)
        {
            if ((lowerWrite.lanes & laneForComponent(component)) != 0u)
                m_vfReady[lowerWrite.reg][component] = m_cycle + latency;
        }
    }

    const VfAccess upperWrite = decoded.upperUsage.vfWrite;
    if (upperWrite.reg != 0u)
    {
        const uint32_t latency = decoded.upperUsage.vfLatency != 0u
                                     ? decoded.upperUsage.vfLatency
                                     : decoded.upperUsage.latency;
        for (uint32_t component = 0; component < 4u; ++component)
        {
            if ((upperWrite.lanes & laneForComponent(component)) != 0u)
                m_vfReady[upperWrite.reg][component] = m_cycle + latency;
        }
    }

    if (decoded.lowerUsage.viWrite != 0u)
    {
        for (uint32_t reg = 1; reg < m_viReady.size(); ++reg)
        {
            if ((decoded.lowerUsage.viWrite & (1u << reg)) != 0u)
                m_viReady[reg] = m_cycle + (decoded.lowerUsage.viLatency != 0u ? decoded.lowerUsage.viLatency : decoded.lowerUsage.latency);
        }
    }
    if (decoded.upperUsage.accWrite != 0u)
    {
        for (uint32_t component = 0; component < 4u; ++component)
        {
            if ((decoded.upperUsage.accWrite & laneForComponent(component)) != 0u)
                m_accReady[component] = m_cycle + kAccForwardLatency;
        }
    }
}

VU1Interpreter::InstructionUsage VU1Interpreter::decodeUpperUsage(uint32_t upper) const
{
    InstructionUsage usage;
    usage.pipeline = PipelineFmac;
    usage.latency = kFmacLatency;

    const uint8_t op = static_cast<uint8_t>(upper & 0x3Fu);
    const uint8_t dest = DEST(upper);
    const uint8_t fs = FS(upper);
    const uint8_t ft = FT(upper);
    const uint8_t fd = FD(upper);

    if (op <= 0x2Fu)
    {
        addVfRead(usage, fs, dest);
        addVfWrite(usage, fd, dest);
        if (op <= 0x1Bu)
            addVfRead(usage, ft, laneForComponent(op & 3u));
        else if (op >= 0x28u)
            addVfRead(usage, ft, op == 0x2Eu ? 0xEu : dest);
        if (op == 0x08u || op == 0x09u || op == 0x0Au || op == 0x0Bu ||
            op == 0x0Cu || op == 0x0Du || op == 0x0Eu || op == 0x0Fu ||
            op == 0x21u || op == 0x23u || op == 0x25u || op == 0x27u ||
            op == 0x29u || op == 0x2Du || op == 0x2Eu)
        {
            usage.accRead = dest;
        }
        return usage;
    }

    if (op >= 0x3Cu)
    {
        const uint8_t special = static_cast<uint8_t>((upper & 3u) | ((upper >> 4) & 0x7Cu));
        const bool writesAcc =
            special <= 0x0Fu ||
            (special >= 0x18u && special <= 0x1Cu) ||
            special == 0x1Eu ||
            (special >= 0x20u && special <= 0x2Au) ||
            (special >= 0x2Cu && special <= 0x2Eu);
        if (writesAcc)
        {
            addVfRead(usage, fs, dest);
            if (special <= 0x1Bu)
                addVfRead(usage, ft, laneForComponent(special & 3u));
            else if ((special >= 0x28u && special <= 0x2Eu))
                addVfRead(usage, ft, special == 0x2Eu ? 0xEu : dest);
            usage.accWrite = dest;
            if ((special >= 0x08u && special <= 0x0Fu) ||
                special == 0x21u || special == 0x23u || special == 0x25u ||
                special == 0x27u || special == 0x29u || special == 0x2Du)
            {
                usage.accRead = dest;
            }
        }
        else if (special >= 0x10u && special <= 0x17u)
        {
            addVfRead(usage, fs, dest);
            addVfWrite(usage, ft, dest);
        }
        else if (special == 0x1Du)
        {
            addVfRead(usage, fs, dest);
            addVfWrite(usage, ft, dest);
        }
        else if (special == 0x1Fu)
        {
            addVfRead(usage, fs, 0xEu);
            addVfRead(usage, ft, 0x1u);
            usage.writesClip = true;
        }
        else if (special != 0x2Fu && special != 0x30u)
        {
            usage.reserved = true;
        }
        return usage;
    }

    usage.reserved = true;
    return usage;
}

VU1Interpreter::InstructionUsage VU1Interpreter::decodeLowerUsage(uint32_t lower) const
{
    InstructionUsage usage;
    if (lower == 0u || lower == 0x8000033Cu)
        return usage;

    const uint8_t opHi = static_cast<uint8_t>((lower >> 25) & 0x7Fu);
    const uint8_t vfT = FT(lower);
    const uint8_t vfS = FS(lower);
    const uint8_t viT = VIT(lower);
    const uint8_t viS = VIS(lower);
    const uint8_t viD = VID(lower);
    const uint8_t dest = DEST(lower);
    auto readVi = [&](uint8_t reg)
    {
        if (reg != 0u)
            usage.viRead |= static_cast<uint16_t>(1u << reg);
    };
    auto writeVi = [&](uint8_t reg)
    {
        if (reg != 0u)
            usage.viWrite |= static_cast<uint16_t>(1u << reg);
    };

    switch (opHi)
    {
    case 0x00:
        usage.pipeline = PipelineLsu;
        usage.latency = 4u;
        readVi(viS);
        addVfWrite(usage, vfT, dest);
        return usage;
    case 0x01:
        usage.pipeline = PipelineLsu;
        usage.latency = 1u;
        readVi(viT);
        addVfRead(usage, vfS, dest);
        return usage;
    case 0x04:
        usage.pipeline = PipelineLsu;
        usage.latency = 4u;
        readVi(viS);
        writeVi(viT);
        return usage;
    case 0x05:
        usage.pipeline = PipelineLsu;
        usage.latency = 1u;
        readVi(viS);
        readVi(viT);
        return usage;
    case 0x08:
    case 0x09:
        usage.pipeline = PipelineIalu;
        usage.latency = 1u;
        usage.delaysNextBranchRead = true;
        readVi(viS);
        writeVi(viT);
        return usage;
    case 0x10:
    case 0x12:
    case 0x13:
        usage.pipeline = PipelineIalu;
        usage.latency = 1u;
        usage.readsClip = true;
        writeVi(1u);
        return usage;
    case 0x11:
        usage.pipeline = PipelineFmac;
        usage.latency = kFmacLatency;
        usage.writesClip = true;
        return usage;
    case 0x14:
    case 0x16:
    case 0x17:
        usage.pipeline = PipelineIalu;
        usage.latency = 1u;
        writeVi(viT);
        return usage;
    case 0x15:
        usage.pipeline = PipelineFmac;
        usage.latency = kFmacLatency;
        return usage;
    case 0x18:
    case 0x1A:
    case 0x1B:
        usage.pipeline = PipelineIalu;
        usage.latency = 1u;
        readVi(viS);
        writeVi(viT);
        return usage;
    case 0x1C:
        usage.pipeline = PipelineIalu;
        usage.latency = 1u;
        usage.readsClip = true;
        writeVi(viT);
        return usage;
    case 0x20:
        usage.pipeline = PipelineBranch;
        return usage;
    case 0x21:
        usage.pipeline = PipelineBranch;
        usage.latency = 1u;
        writeVi(viT);
        return usage;
    case 0x24:
        usage.pipeline = PipelineBranch;
        readVi(viS);
        return usage;
    case 0x25:
        usage.pipeline = PipelineBranch;
        usage.latency = 1u;
        readVi(viS);
        writeVi(viT);
        return usage;
    case 0x28:
    case 0x29:
        usage.pipeline = PipelineBranch;
        readVi(viS);
        readVi(viT);
        return usage;
    case 0x2C:
    case 0x2D:
    case 0x2E:
    case 0x2F:
        usage.pipeline = PipelineBranch;
        readVi(viS);
        return usage;
    case 0x40:
        break;
    default:
        usage.reserved = true;
        return usage;
    }

    const uint8_t direct = static_cast<uint8_t>(lower & 0x3Fu);
    if (direct == 0x30u || direct == 0x31u || direct == 0x34u || direct == 0x35u)
    {
        usage.pipeline = PipelineIalu;
        usage.latency = 1u;
        usage.delaysNextBranchRead = true;
        readVi(viS);
        readVi(viT);
        writeVi(viD);
        return usage;
    }
    if (direct == 0x32u)
    {
        usage.pipeline = PipelineIalu;
        usage.latency = 1u;
        usage.delaysNextBranchRead = true;
        readVi(viS);
        writeVi(viT);
        return usage;
    }
    if (direct < 0x3Cu)
    {
        usage.reserved = true;
        return usage;
    }

    const uint8_t special = static_cast<uint8_t>((lower & 3u) | ((lower >> 4) & 0x7Cu));
    switch (special)
    {
    case 0x30:
    case 0x31:
        usage.pipeline = PipelineFmac;
        usage.latency = 4u;
        addVfRead(usage, vfS, special == 0x31u ? 0xFu : dest);
        addVfWrite(usage, vfT, dest);
        break;
    case 0x34:
    case 0x36:
        usage.pipeline = PipelineLsu;
        usage.latency = 4u;
        usage.viLatency = 1u;
        usage.delaysNextBranchRead = true;
        readVi(viS);
        writeVi(viS);
        addVfWrite(usage, vfT, dest);
        break;
    case 0x35:
    case 0x37:
        usage.pipeline = PipelineLsu;
        usage.latency = 1u;
        usage.delaysNextBranchRead = true;
        readVi(viT);
        writeVi(viT);
        addVfRead(usage, vfS, dest);
        break;
    case 0x38:
        usage.pipeline = PipelineFdiv;
        usage.latency = 7u;
        addVfRead(usage, vfS, laneForComponent((lower >> 21) & 3u));
        addVfRead(usage, vfT, laneForComponent((lower >> 23) & 3u));
        break;
    case 0x39:
        usage.pipeline = PipelineFdiv;
        usage.latency = 7u;
        addVfRead(usage, vfT, laneForComponent((lower >> 23) & 3u));
        break;
    case 0x3A:
        usage.pipeline = PipelineFdiv;
        usage.latency = 13u;
        addVfRead(usage, vfS, laneForComponent((lower >> 21) & 3u));
        addVfRead(usage, vfT, laneForComponent((lower >> 23) & 3u));
        break;
    case 0x3B:
        usage.pipeline = PipelineFdiv;
        usage.waitQ = true;
        break;
    case 0x3C:
        usage.pipeline = PipelineIalu;
        usage.latency = 1u;
        usage.delaysNextBranchRead = true;
        addVfRead(usage, vfS, laneForComponent((lower >> 21) & 3u));
        writeVi(viT);
        break;
    case 0x3D:
        usage.pipeline = PipelineFmac;
        usage.latency = 4u;
        readVi(viS);
        addVfWrite(usage, vfT, dest);
        break;
    case 0x3E:
        usage.pipeline = PipelineLsu;
        usage.latency = 4u;
        readVi(viS);
        writeVi(viT);
        break;
    case 0x3F:
        usage.pipeline = PipelineLsu;
        usage.latency = 1u;
        readVi(viS);
        readVi(viT);
        break;
    case 0x40:
    case 0x41:
        usage.pipeline = PipelineFmac;
        usage.latency = 4u;
        addVfWrite(usage, vfT, dest);
        break;
    case 0x42:
    case 0x43:
        usage.pipeline = PipelineIalu;
        usage.latency = 1u;
        addVfRead(usage, vfS, laneForComponent((lower >> 21) & 3u));
        break;
    case 0x64:
        if (m_unit == Unit::VU0)
        {
            usage.reserved = true;
            break;
        }
        usage.pipeline = PipelineFmac;
        usage.latency = 4u;
        addVfWrite(usage, vfT, dest);
        break;
    case 0x68:
    case 0x69:
        usage.pipeline = PipelineIalu;
        usage.latency = 1u;
        writeVi(viT);
        break;
    case 0x6C:
        if (m_unit == Unit::VU0)
        {
            usage.reserved = true;
            break;
        }
        usage.pipeline = PipelineXgkick;
        usage.latency = 2u;
        readVi(viS);
        break;
    case 0x70:
    case 0x71:
    case 0x72:
    case 0x73:
    case 0x74:
    case 0x75:
    case 0x76:
    case 0x77:
    case 0x78:
    case 0x79:
    case 0x7A:
    case 0x7C:
    case 0x7D:
        if (m_unit == Unit::VU0)
        {
            usage.reserved = true;
            break;
        }
        usage.pipeline = PipelineEfu;
        switch (special)
        {
        case 0x70:
            usage.latency = 11u;
            break;
        case 0x71:
        case 0x72:
        case 0x77:
            usage.latency = 18u;
            break;
        case 0x73:
            usage.latency = 24u;
            break;
        case 0x74:
        case 0x75:
        case 0x7C:
            usage.latency = 54u;
            break;
        case 0x76:
        case 0x78:
        case 0x7A:
            usage.latency = 12u;
            break;
        case 0x79:
            usage.latency = 29u;
            break;
        case 0x7D:
            usage.latency = 44u;
            break;
        default:
            break;
        }
        if (special >= 0x70u && special <= 0x73u)
            addVfRead(usage, vfS, 0xEu);
        else if (special == 0x74u)
            addVfRead(usage, vfS, 0xCu);
        else if (special == 0x75u)
            addVfRead(usage, vfS, 0xAu);
        else if (special == 0x76u)
            addVfRead(usage, vfS, 0xFu);
        else
            addVfRead(usage, vfS, laneForComponent((lower >> 21) & 3u));
        break;
    case 0x7B:
        if (m_unit == Unit::VU0)
        {
            usage.reserved = true;
            break;
        }
        usage.pipeline = PipelineEfu;
        usage.waitP = true;
        break;
    default:
        usage.reserved = true;
        break;
    }
    return usage;
}

VU1Interpreter::DecodedInstructionPair VU1Interpreter::decodeInstructionPair(const uint8_t *vuCode, uint32_t pc) const
{
    DecodedInstructionPair decoded;
    std::memcpy(&decoded.lower, vuCode + pc, sizeof(decoded.lower));
    std::memcpy(&decoded.upper, vuCode + pc + sizeof(decoded.lower), sizeof(decoded.upper));
    decoded.iBit = (decoded.upper & 0x80000000u) != 0u;
    decoded.eBit = (decoded.upper & 0x40000000u) != 0u;
    decoded.mBit = (decoded.upper & 0x20000000u) != 0u;
    decoded.dBit = (decoded.upper & 0x10000000u) != 0u;
    decoded.tBit = (decoded.upper & 0x08000000u) != 0u;
    decoded.upperUsage = decodeUpperUsage(decoded.upper);
    if (!decoded.iBit)
        decoded.lowerUsage = decodeLowerUsage(decoded.lower);

    const uint8_t upperWriteReg = decoded.upperUsage.vfWrite.reg;
    if (upperWriteReg != 0u && (vfReadLanes(decoded.lowerUsage, upperWriteReg) != 0u || decoded.lowerUsage.vfWrite.reg == upperWriteReg))
    {
        decoded.upperVfShadowReg = upperWriteReg;
        if (decoded.lowerUsage.vfWrite.reg == upperWriteReg)
            decoded.suppressedLowerVf = upperWriteReg;
    }
    return decoded;
}

void VU1Interpreter::rebuildDecodedCodeCache(const uint8_t *vuCode, uint32_t codeSize,
                                             const PS2Memory *memory, uint64_t generation)
{
    const uint32_t pairCount = std::min<uint32_t>(codeSize / 8u, kMaxDecodedPairs);
    for (uint32_t i = 0; i < pairCount; ++i)
        m_decodedCodeCache[i] = decodeInstructionPair(vuCode, i * 8u);

    m_cachedVuCode = vuCode;
    m_cachedMemory = memory;
    m_cachedCodeSize = codeSize;
    m_cachedCodeGeneration = generation;
    m_decodedCodeCacheValid = true;
}

VU1Interpreter::DecodedInstructionPair VU1Interpreter::getDecodedInstructionPairForPc(
    const uint8_t *vuCode, uint32_t codeSize, PS2Memory *memory, uint32_t pc)
{
    if ((pc & 7u) != 0u)
        return decodeInstructionPair(vuCode, pc);

    const bool trackedVu1Code = memory != nullptr &&
                                ((m_unit == Unit::VU1 && vuCode == memory->getVU1Code()) ||
                                 (m_unit == Unit::VU0 && vuCode == memory->getVU0Code()));
    if (!trackedVu1Code)
        return decodeInstructionPair(vuCode, pc);

    const uint64_t generation = m_unit == Unit::VU1 ? memory->getVU1CodeGeneration() : memory->getVU0CodeGeneration();
    if (!m_decodedCodeCacheValid ||
        m_cachedVuCode != vuCode ||
        m_cachedMemory != memory ||
        m_cachedCodeSize != codeSize ||
        m_cachedCodeGeneration != generation)
    {
        rebuildDecodedCodeCache(vuCode, codeSize, memory, generation);
    }
    const uint32_t pairIndex = pc / 8u;
    if (pairIndex >= kMaxDecodedPairs)
        return decodeInstructionPair(vuCode, pc);
    return m_decodedCodeCache[pairIndex];
}

void VU1Interpreter::reportReservedInstruction(bool upper, uint32_t instruction)
{
    RUNTIME_ERROR(
        "[VU" << (m_unit == Unit::VU1 ? "1" : "0")
              << " reserved " << (upper ? "upper" : "lower")
              << "] cycle=" << m_cycle
              << " pc=0x" << std::hex << m_state.pc
              << " instruction=0x" << instruction
              << std::dec << '\n');
    m_stopRequested = true;
}

void VU1Interpreter::execute(uint8_t *vuCode, uint32_t codeSize,
                             uint8_t *vuData, uint32_t dataSize,
                             GS &gs, PS2Memory *memory,
                             uint32_t startPC, uint32_t top, uint32_t itop,
                             uint32_t maxCycles)
{
    if (useFastVu1Mode())
    {
        m_workingClip = m_state.clip;
        m_viBranchBackupValue = 0;
        m_viBranchBackupReg = 0;
        m_viBranchBackupValid = false;
        m_stopRequested = false;
        m_pendingHaltD = false;
        m_pendingHaltT = false;
    }
    else
    {
        resetScheduler();
    }
    m_state.pc = startPC & microAddressMask();
    m_state.ebit = false;
    m_state.haltAfterDelaySlot = false;
    m_state.stoppedByD = false;
    m_state.stoppedByT = false;
    m_state.top = top;
    m_state.itop = itop;
    m_state.branchPending = false;
    m_state.branchTarget = 0;
    m_state.branchDelay = 0;
    m_state.vf[0][0] = 0.0f;
    m_state.vf[0][1] = 0.0f;
    m_state.vf[0][2] = 0.0f;
    m_state.vf[0][3] = 1.0f;
    t_lastRunWasExecute = true;
    t_lastRunStartPc = m_state.pc;
    t_lastRunTop = top;
    t_lastRunItop = itop;
    run(vuCode, codeSize, vuData, dataSize, gs, memory, maxCycles);
}

void VU1Interpreter::resume(uint8_t *vuCode, uint32_t codeSize,
                            uint8_t *vuData, uint32_t dataSize,
                            GS &gs, PS2Memory *memory,
                            uint32_t top, uint32_t itop, uint32_t maxCycles)
{
    m_state.top = top;
    m_state.itop = itop;
    m_state.stoppedByD = false;
    m_state.stoppedByT = false;
    t_lastRunWasExecute = false;
    t_lastRunStartPc = m_state.pc;
    t_lastRunTop = top;
    t_lastRunItop = itop;
    run(vuCode, codeSize, vuData, dataSize, gs, memory, maxCycles);
}

void VU1Interpreter::run(uint8_t *vuCode, uint32_t codeSize,
                         uint8_t *vuData, uint32_t dataSize,
                         GS &gs, PS2Memory *memory, uint32_t maxCycles)
{
    PS2_TRACY_ZONE_NAMED_N(_vu1RunZone, "VU1_Run", m_unit == Unit::VU1);
    const bool perfOn = (m_unit == Unit::VU1) && msae_perf::enabled();
    const bool vu1ProfOn = (m_unit == Unit::VU1) && vu1ProfEnabled();
    const uint32_t entryPc = m_state.pc;
    // MSAE_VU1_RUNLOG=1 -- trace VU1 runs entered at 0x1b40 or 0x1c28, starting
    // MSAE_VU1_RUNLOG_SEC (default 60) seconds in: per-run lines for the first
    // MSAE_VU1_RUNLOG_MAX (default 400) runs (entry/exit PC, cycles, XGKICK count,
    // staged count word, vi04, and the 32(vi00) ring pair before/after), plus a
    // periodic histogram over ALL such runs. Settles the run-termination/leg model
    // for the 0x1c28 HLE.
    uint32_t rlPreX = 0u, rlPreY = 0u, rlVi04 = 0u;
    bool rlHist = false;
    bool rlLine = false;
    {
        static const bool s_on = (std::getenv("MSAE_VU1_RUNLOG") != nullptr);
        static uint32_t s_lines = 0u;
        static const double s_delaySec = []()
        {
            const char *e = std::getenv("MSAE_VU1_RUNLOG_SEC");
            return e ? std::atof(e) : 60.0;
        }();
        static const uint32_t s_max = []()
        {
            const char *e = std::getenv("MSAE_VU1_RUNLOG_MAX");
            return e ? static_cast<uint32_t>(std::atoi(e)) : 400u;
        }();
        static const auto s_t0 = std::chrono::steady_clock::now();
        if (s_on && m_unit == Unit::VU1 && (entryPc == 0x1b40u || entryPc == 0x1c28u) &&
            std::chrono::duration<double>(std::chrono::steady_clock::now() - s_t0).count() >= s_delaySec)
        {
            rlHist = true;
            if (s_lines < s_max)
            {
                rlLine = true;
                ++s_lines;
            }
            if (vuData != nullptr && dataSize >= 0x400u)
            {
                rlPreX = *reinterpret_cast<const uint32_t *>(vuData + 32u * 16u);
                rlPreY = *reinterpret_cast<const uint32_t *>(vuData + 32u * 16u + 4u);
                rlVi04 = *reinterpret_cast<const uint16_t *>(vuData + 56u * 16u + 8u);
            }
        }
    }
    // MSAE_VU1_LEGPROBE=1 -- snapshot all 16 KiB of VU1 data + VI/VF regs before the
    // first MSAE_VU1_LEGPROBE_MAX (default 24) runs entered at 0x1c28 (after
    // MSAE_VU1_LEGPROBE_SEC, default 60 s), then diff after the run: exactly which
    // qwords the 0x1c28 leg writes, which ranges it kicks, and the ring/flag delta.
    static uint8_t s_legSnap[0x4000];
    static int16_t s_legVi[32];
    static float s_legVf[32][4];
    static uint32_t s_legPreX = 0u, s_legPreY = 0u, s_legPreVi04 = 0u;
    static uint32_t s_legPreTop = 0u, s_legPreItop = 0u;
    static uint32_t s_legCapNo = 0u;
    bool legCap = false;
    {
        static const bool s_on = (std::getenv("MSAE_VU1_LEGPROBE") != nullptr);
        static const double s_delaySec = []()
        {
            const char *e = std::getenv("MSAE_VU1_LEGPROBE_SEC");
            return e ? std::atof(e) : 60.0;
        }();
        static const uint32_t s_max = []()
        {
            const char *e = std::getenv("MSAE_VU1_LEGPROBE_MAX");
            return e ? static_cast<uint32_t>(std::atoi(e)) : 24u;
        }();
        static const auto s_t0 = std::chrono::steady_clock::now();
        if (s_on && m_unit == Unit::VU1 && entryPc == 0x1c28u && s_legCapNo < s_max &&
            vuData != nullptr && dataSize >= 0x4000u &&
            std::chrono::duration<double>(std::chrono::steady_clock::now() - s_t0).count() >= s_delaySec)
        {
            legCap = true;
            ++s_legCapNo;
            std::memcpy(s_legSnap, vuData, 0x4000u);
            for (uint32_t r = 0; r < 32u; ++r)
            {
                if (r < 16u)
                    s_legVi[r] = m_state.vi[r];
                for (uint32_t c = 0; c < 4u; ++c)
                    s_legVf[r][c] = m_state.vf[r][c];
            }
            s_legPreX = *reinterpret_cast<const uint32_t *>(vuData + 32u * 16u);
            s_legPreY = *reinterpret_cast<const uint32_t *>(vuData + 32u * 16u + 4u);
            s_legPreVi04 = *reinterpret_cast<const uint16_t *>(vuData + 56u * 16u + 8u);
            s_legPreTop = m_state.top & 0x3FFu;
            s_legPreItop = m_state.itop & 0x3FFu;
        }
    }
    static const bool s_vu1Dump = (std::getenv("MSAE_VU1_DUMP") != nullptr);
    static bool s_vu1Dumped1c28 = false;
    if (s_vu1Dump && m_unit == Unit::VU1 && entryPc == 0x1c28u && !s_vu1Dumped1c28 && vuCode && codeSize > 0u)
    {
        s_vu1Dumped1c28 = true;
        if (FILE *f = std::fopen("tools/vu1_code_1c28.bin", "wb"))
        {
            std::fwrite(vuCode, 1u, codeSize, f);
            std::fclose(f);
            std::fprintf(stderr, "[vu1:dump] wrote tools/vu1_code_1c28.bin (%u bytes)\n", codeSize);
            std::fflush(stderr);
        }
    }
    if (vu1ProfOn)
    {
        t_vu1CallFbUp = 0ull;
        t_vu1CallFbLo = 0ull;
    }
    const auto perfStart = (perfOn || vu1ProfOn) ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{};
    const uint64_t startCycle = m_cycle;
    g_xgkickThisRun = 0;
    if (m_unit == Unit::VU1 && g_legProbeOn)
        g_legKickCount = 0u;
    t_activeVuCode = vuCode;
    t_activeVuCodeSize = codeSize;

    m_activeVuData = vuData;
    m_activeVuDataSize = dataSize;
    m_activeGs = &gs;
    m_activeMemory = memory;

    const bool fastMode = useFastVu1Mode();
    {
        static const bool s_traceEnv = (std::getenv("MSAE_VU1_LEGTRACE") != nullptr);
        if (s_traceEnv && m_unit == Unit::VU1 && entryPc == 0x1c28u)
        {
            static const auto s_t0 = std::chrono::steady_clock::now();
            static const double s_sec = []()
            {
                const char *e = std::getenv("MSAE_VU1_LEGTRACE");
                return e ? std::atof(e) : 60.0;
            }();
            if (std::chrono::duration<double>(std::chrono::steady_clock::now() - s_t0).count() >= s_sec)
            {
                t_legTraceOn = true;
                t_legTraceLogged = 0u;
            }
        }
    }
    const bool jitAllowed = fastMode && !t_legTraceOn;
#if defined(_M_X64) || defined(__x86_64__) || defined(_M_IX86) || defined(__i386__)
    const uint32_t previousMxcsr = _mm_getcsr();
    const bool changedVuRounding = (previousMxcsr & 0x6000u) != 0x6000u;
    if (changedVuRounding)
        _mm_setcsr((previousMxcsr & ~0x6000u) | 0x6000u);
#else
    const int previousRoundingMode = std::fegetround();
    const bool useVuRounding = (std::fesetround(FE_TOWARDZERO) == 0);
#endif
    const bool trackedVu1Code = memory != nullptr &&
                                ((m_unit == Unit::VU1 && vuCode == memory->getVU1Code()) ||
                                 (m_unit == Unit::VU0 && vuCode == memory->getVU0Code()));
    const uint64_t codeGeneration = trackedVu1Code
                                        ? (m_unit == Unit::VU1 ? memory->getVU1CodeGeneration() : memory->getVU0CodeGeneration())
                                        : 0ull;
    auto ensureDecodedCache = [&]()
    {
        if (!trackedVu1Code)
            return false;
        if (!m_decodedCodeCacheValid ||
            m_cachedVuCode != vuCode ||
            m_cachedMemory != memory ||
            m_cachedCodeSize != codeSize ||
            m_cachedCodeGeneration != codeGeneration)
        {
            rebuildDecodedCodeCache(vuCode, codeSize, memory, codeGeneration);
        }
        return m_decodedCodeCacheValid;
    };

    if (!fastMode)
        commitReadyPipelines();
    const uint64_t budgetEnd = m_cycle + maxCycles;
    bool programEnded = false;
    bool jitHit = false;
    if (fastMode)
    {
        FastVu1ModeGuard fastGuard(true);
        struct XgkickBatchGuard
        {
            VU1Interpreter *self;
            bool prev;
            ~XgkickBatchGuard()
            {
                self->flushXgkickBatch();
                self->m_xgkickBatchActive = prev;
            }
        } batchGuard{this, m_xgkickBatchActive};
        m_xgkickBatchActive = (m_unit == Unit::VU1 && !t_hleDiffJitRec.active);
        const uint32_t pcMask = microAddressMask();
        uint32_t remainingCycles = maxCycles;
        if ((m_unit == Unit::VU1 || m_unit == Unit::VU0) && trackedVu1Code && !m_state.branchPending && !m_state.ebit && !m_state.haltAfterDelaySlot && jitAllowed)
        {
            static thread_local Vu1JitContext jitCtx{};
            if (jitCtx.interp != this || jitCtx.vuData != vuData || jitCtx.dataSize != dataSize)
            {
                jitCtx.interp = this;
                jitCtx.state = &m_state;
                jitCtx.vuData = vuData;
                jitCtx.dataSize = dataSize;
                jitCtx.execUpper = [](VU1Interpreter *self, uint32_t upper)
                {
                    if (vu1ProfEnabled() && self->m_unit == Unit::VU1)
                    {
                        ++t_vu1CallFbUp;
                        Vu1ProfState &s = vu1ProfState();
                        recordFbOpHist(s.fbUpOps, s.fbUpOpCount, upper & 0x7FFu);
                    }
                    self->execUpper(upper);
                };
                jitCtx.execLower = [](VU1Interpreter *self, uint32_t lower, uint32_t upper)
                {
                    if (vu1ProfEnabled() && self->m_unit == Unit::VU1)
                    {
                        ++t_vu1CallFbLo;
                        Vu1ProfState &s = vu1ProfState();
                        recordFbOpHist(s.fbLoOps, s.fbLoOpCount, (lower >> 25u) & 0x7Fu);
                    }
                    self->execLower(lower, self->m_activeVuData, self->m_activeVuDataSize, *self->m_activeGs, self->m_activeMemory, upper);
                };
                jitCtx.fastXgkick = [](VU1Interpreter *self, uint32_t qwordAddr)
                {
                    self->startXgkick(qwordAddr);
                };
                jitCtx.stopRequested = &m_stopRequested;
                jitCtx.viBranchBackupValue = &m_viBranchBackupValue;
                jitCtx.viBranchBackupReg = &m_viBranchBackupReg;
                jitCtx.viBranchBackupValid = &m_viBranchBackupValid;
            }

            bool handledByHle = false;
            bool hleDiffChecked = false;
            static thread_local VU1State hlePostState{};
            static thread_local std::vector<HleDiffKick> hleDiffKicks;
            static thread_local std::array<uint8_t, 0x4000u> hlePreData{};
            static thread_local VU1State hlePreState{};
            uint32_t hleEntryPc = m_state.pc;

            const bool isOverlayAPc = (m_state.pc == 0x1c28u || m_state.pc == 0x1b40u);
            const bool isOverlayBPc = ps2_vu1_hle::isOverlayBEntryPc(m_state.pc);
            const bool isWorldPc = ps2_vu1_hle::isWorldOverlayEntryPc(m_state.pc);
            if (m_unit == Unit::VU1 && (isOverlayAPc || isOverlayBPc || isWorldPc) && dataSize >= 0x4000u)
            {
                static const bool s_hleDiff = ps2_vu1_hle::kernelHleDiffEnabled();
                static const bool s_hleKernel = ps2_vu1_hle::kernelHleEnabled();
                static const bool s_hleCard2 = ps2_vu1_hle::card2HleEnabled();
                static const bool s_hleWorld = ps2_vu1_hle::worldHleEnabled();
                const auto runOverlayHle = [&](ps2_vu1_hle::Vu1HleLegContext &hleCtx) -> bool
                {
                    if (isOverlayAPc)
                    {
                        return ps2_vu1_hle::tryRunOverlayALeg(hleCtx);
                    }
                    if (isOverlayBPc)
                    {
                        return ps2_vu1_hle::tryRunOverlayBLeg(hleCtx);
                    }
                    return ps2_vu1_hle::tryRunWorldOverlayLeg(hleCtx);
                };
                if (s_hleDiff)
                {
                    hleDiffKicks.clear();
                    std::memcpy(hlePreData.data(), vuData, 0x4000u);
                    hlePreState = m_state;
                    ps2_vu1_hle::Vu1HleLegContext hleCtx{};
                    hleCtx.state = &m_state;
                    hleCtx.vuCode = vuCode;
                    hleCtx.codeSize = codeSize;
                    hleCtx.codeGeneration = codeGeneration;
                    hleCtx.vuData = vuData;
                    hleCtx.dataSize = dataSize;
                    struct HleDryCtx
                    {
                        uint8_t *vuData;
                        uint32_t dataSize;
                        std::vector<HleDiffKick> *kicks;
                    } dryCtx{vuData, dataSize, &hleDiffKicks};
                    hleCtx.xgkickUser = &dryCtx;
                    hleCtx.xgkick = [](void *u, uint32_t qwordAddr)
                    {
                        auto *d = static_cast<HleDryCtx *>(u);
                        recordDiffPacket(*d->kicks, d->vuData, d->dataSize, qwordAddr);
                    };
                    if (runOverlayHle(hleCtx))
                    {
                        hleDiffChecked = true;
                        hlePostState = m_state;
                    }
                    // Restore pre-leg state so the JIT executes the real leg.
                    std::memcpy(vuData, hlePreData.data(), 0x4000u);
                    m_state = hlePreState;
                }
                else if ((isOverlayAPc && s_hleKernel) || (isOverlayBPc && s_hleCard2) || (isWorldPc && s_hleWorld))
                {
                    ps2_vu1_hle::Vu1HleLegContext hleCtx{};
                    hleCtx.state = &m_state;
                    hleCtx.vuCode = vuCode;
                    hleCtx.codeSize = codeSize;
                    hleCtx.codeGeneration = codeGeneration;
                    hleCtx.vuData = vuData;
                    hleCtx.dataSize = dataSize;
                    hleCtx.xgkickUser = this;
                    hleCtx.xgkick = [](void *u, uint32_t qwordAddr)
                    {
                        static_cast<VU1Interpreter *>(u)->startXgkick(qwordAddr);
                    };
                    if (ps2_vu1_hle::directVboEnabled())
                    {
                        hleCtx.directTriStrip = [](void *u,
                                                   const msae_gs::DirectTriStripHeader *hdr,
                                                   const msae_gs::DirectStripVertex *verts) -> bool
                        {
                            auto *self = static_cast<VU1Interpreter *>(u);
                            if (!self || !hdr || !verts || !t_vu1FastMode || self->m_xgkick.active ||
                                t_hleDiffJitRec.active || !self->m_activeGs)
                            {
                                return false;
                            }
                            if (!self->m_activeGs->supportsDirectHostPresentation())
                            {
                                return false;
                            }
                            self->flushXgkickBatch();
                            if (msae_gs::glTrySubmitDirectTriStripFromVu1(self->m_activeGs, *hdr, verts))
                            {
                                ++g_xgkickThisRun;
                                return true;
                            }
                            return false;
                        };
                        if (ps2_vu1_hle::gpuVu1HleEnabled())
                        {
                            hleCtx.gpuVu1Chunk = [](void *u,
                                                    const msae_gs::GpuVu1ChunkHeader *hdr,
                                                    const msae_gs::GpuVu1RawVertex *verts) -> bool
                            {
                                auto *self = static_cast<VU1Interpreter *>(u);
                                if (!self || !hdr || !verts || !t_vu1FastMode || self->m_xgkick.active ||
                                    t_hleDiffJitRec.active || !self->m_activeGs)
                                {
                                    return false;
                                }
                                if (!self->m_activeGs->supportsDirectHostPresentation())
                                {
                                    return false;
                                }
                                self->flushXgkickBatch();
                                if (msae_gs::glTrySubmitGpuVu1ChunkFromVu1(self->m_activeGs, *hdr, verts))
                                {
                                    ++g_xgkickThisRun;
                                    return true;
                                }
                                return false;
                            };
                        }
                    }
                    if (runOverlayHle(hleCtx))
                    {
                        m_cycle += hleCtx.cyclesExecuted;
                        m_state.cycles = m_cycle;
                        m_workingClip = m_state.clip;
                        remainingCycles = 0u;
                        programEnded = true;
                        jitHit = true;
                        handledByHle = true;
                    }
                    else
                    {
                        m_workingClip = m_state.clip;
                    }
                }
            }

            if (!handledByHle)
            {
                static uint64_t s_diffSkipped = 0ull;
                if (hleDiffChecked)
                {
                    t_hleDiffJitRec.kicks.clear();
                    t_hleDiffJitRec.active = true;
                }
                const bool jitDone = tryRunVu1Jit(jitCtx, vuCode, codeSize, codeGeneration, maxCycles, programEnded);
                if (hleDiffChecked)
                {
                    t_hleDiffJitRec.active = false;
                    static uint64_t s_diffChecked = 0ull, s_diffKickMismatch = 0ull, s_diffRingMismatch = 0ull, s_diffStPadDiff = 0ull, s_diffViMismatch = 0ull, s_diffPcMismatch = 0ull;
                    static uint64_t s_diffLogged = 0ull;
                    static auto s_lastDiffLog = std::chrono::steady_clock::now();
                    ++s_diffChecked;
                    bool badKick = (hleDiffKicks.size() != t_hleDiffJitRec.kicks.size());
                    bool badRing = false;
                    uint32_t badIdx = 0u;
                    size_t badByte = 0u;
                    uint8_t gotB = 0u, expB = 0u;
                    if (!badKick)
                    {
                        for (size_t ki = 0; ki < hleDiffKicks.size(); ++ki)
                        {
                            const auto &hk = hleDiffKicks[ki];
                            const auto &jk = t_hleDiffJitRec.kicks[ki];
                            if (hk.sourceAddr != jk.sourceAddr || hk.bytes.size() != jk.bytes.size())
                            {
                                badKick = true;
                                badIdx = static_cast<uint32_t>(ki);
                                break;
                            }
                            if (hk.bytes != jk.bytes)
                            {
                                bool isStRgbaXyzPacket = false;
                                if (hk.bytes.size() >= 16u)
                                {
                                    uint64_t tagLo = 0ull, tagHi = 0ull;
                                    std::memcpy(&tagLo, hk.bytes.data(), 8u);
                                    std::memcpy(&tagHi, hk.bytes.data() + 8u, 8u);
                                    const uint32_t nreg = static_cast<uint32_t>((tagLo >> 60) & 0xFu);
                                    const uint32_t regs12 = static_cast<uint32_t>(tagHi & 0xFFFu);
                                    isStRgbaXyzPacket = (nreg == 3u && regs12 == 0x412u);
                                }
                                bool sawPadDiff = false;
                                for (size_t bi = 0; bi < hk.bytes.size(); ++bi)
                                {
                                    if (hk.bytes[bi] != jk.bytes[bi])
                                    {
                                        if (isStRgbaXyzPacket && bi >= 16u && (((bi - 16u) % 48u) >= 12u && ((bi - 16u) % 48u) < 16u))
                                        {
                                            sawPadDiff = true;
                                            continue;
                                        }
                                        badRing = true;
                                        badIdx = static_cast<uint32_t>(ki);
                                        badByte = bi;
                                        gotB = hk.bytes[bi];
                                        expB = jk.bytes[bi];
                                        break;
                                    }
                                }
                                if (sawPadDiff && !badRing)
                                    ++s_diffStPadDiff;
                                if (badRing)
                                    break;
                            }
                        }
                    }
                    bool badPc = (hlePostState.pc != m_state.pc);
                    int badViReg = -1;
                    for (int ri = 0; ri < 16; ++ri)
                    {
                        if (hlePostState.vi[ri] != m_state.vi[ri])
                        {
                            badViReg = ri;
                            break;
                        }
                    }
                    if (badKick) ++s_diffKickMismatch;
                    if (badRing) ++s_diffRingMismatch;
                    if (badPc) ++s_diffPcMismatch;
                    if (badViReg >= 0) ++s_diffViMismatch;

                    if ((badKick || badRing || badPc || badViReg >= 0) && s_diffLogged < 12ull)
                    {
                        ++s_diffLogged;
                        const uint32_t top = hlePreState.top & 0x3FFu;
                        const uint32_t vi04 = static_cast<uint32_t>(hlePreState.vi[4]) & 0xFFFFu;
                        uint16_t cntW = 0u;
                        std::memcpy(&cntW, hlePreData.data() + ((top + 1u) & 0x3FFu) * 16u, sizeof(cntW));
                        std::fprintf(stderr,
                                     "[vu1:hle:diff] MISMATCH#%llu entry=0x%x vi04=0x%04x top=%u cnt=%u "
                                     "kicks(%zu vs %zu) badKick=%d badRing=%d(k=%u off=%zu hle=%02x jit=%02x) "
                                     "pc(0x%x vs 0x%x) vi(%d: %d vs %d)\n",
                                     static_cast<unsigned long long>(s_diffLogged),
                                     hleEntryPc, vi04, top, cntW & 0x7FFFu,
                                     hleDiffKicks.size(), t_hleDiffJitRec.kicks.size(),
                                     badKick ? 1 : 0, badRing ? 1 : 0, badIdx, badByte, gotB, expB,
                                     hlePostState.pc, m_state.pc,
                                     badViReg, badViReg >= 0 ? hlePostState.vi[badViReg] : 0,
                                     badViReg >= 0 ? m_state.vi[badViReg] : 0);
                        if (badRing && badIdx < hleDiffKicks.size() && badIdx < t_hleDiffJitRec.kicks.size())
                        {
                            const auto &hb = hleDiffKicks[badIdx].bytes;
                            const auto &jb = t_hleDiffJitRec.kicks[badIdx].bytes;
                            const size_t qOff = (badByte / 16u) * 16u;
                            if (qOff + 16u <= hb.size() && qOff + 16u <= jb.size())
                            {
                                uint32_t hw[4], jw[4];
                                std::memcpy(hw, hb.data() + qOff, 16u);
                                std::memcpy(jw, jb.data() + qOff, 16u);
                                std::fprintf(stderr,
                                             "  qOff=%zu HLE=[%08x %08x %08x %08x] JIT=[%08x %08x %08x %08x]\n",
                                             qOff, hw[0], hw[1], hw[2], hw[3], jw[0], jw[1], jw[2], jw[3]);
                            }
                        }
                        std::fflush(stderr);
                    }
                    const auto now = std::chrono::steady_clock::now();
                    if (std::chrono::duration<double>(now - s_lastDiffLog).count() >= 2.0)
                    {
                        s_lastDiffLog = now;
                        std::fprintf(stderr,
                                     "[vu1:hle:diff] checked=%llu skipped=%llu kickMis=%llu ringMis=%llu stPad=%llu viMis=%llu pcMis=%llu\n",
                                     static_cast<unsigned long long>(s_diffChecked),
                                     static_cast<unsigned long long>(s_diffSkipped),
                                     static_cast<unsigned long long>(s_diffKickMismatch),
                                     static_cast<unsigned long long>(s_diffRingMismatch),
                                     static_cast<unsigned long long>(s_diffStPadDiff),
                                     static_cast<unsigned long long>(s_diffViMismatch),
                                     static_cast<unsigned long long>(s_diffPcMismatch));
                        std::fflush(stderr);
                    }
                }
                else if (m_unit == Unit::VU1 &&
                         (hleEntryPc == 0x1c28u || hleEntryPc == 0x1b40u ||
                          ps2_vu1_hle::isOverlayBEntryPc(hleEntryPc) ||
                          ps2_vu1_hle::isWorldOverlayEntryPc(hleEntryPc)) &&
                         ps2_vu1_hle::kernelHleDiffEnabled())
                {
                    ++s_diffSkipped;
                }
                m_cycle += jitCtx.cyclesExecuted;
                remainingCycles = (jitCtx.cyclesExecuted < maxCycles)
                                      ? (maxCycles - static_cast<uint32_t>(jitCtx.cyclesExecuted))
                                      : 0u;
                if (jitDone)
                {
                    remainingCycles = 0u;
                    jitHit = true;
                }
            }
        }
        const uint64_t fastBudgetEnd = m_cycle + remainingCycles;
        const bool useFastDecodedCache = (m_cycle < fastBudgetEnd && !m_stopRequested && !programEnded) ? ensureDecodedCache() : false;
        while (m_cycle < fastBudgetEnd && !m_stopRequested && !programEnded)
        {
            if (m_state.pc + 8u > codeSize)
                break;

            DecodedInstructionPair localDecoded;
            const DecodedInstructionPair *decodedPtr = nullptr;
            if (useFastDecodedCache && (m_state.pc & 7u) == 0u)
            {
                const uint32_t pairIndex = m_state.pc >> 3u;
                if (pairIndex < kMaxDecodedPairs)
                    decodedPtr = &m_decodedCodeCache[pairIndex];
            }
            if (!decodedPtr)
            {
                localDecoded = getDecodedInstructionPairForPc(vuCode, codeSize, memory, m_state.pc);
                decodedPtr = &localDecoded;
            }
            const DecodedInstructionPair &decoded = *decodedPtr;
            if (decoded.upperUsage.reserved || decoded.lowerUsage.reserved)
            {
                reportReservedInstruction(decoded.upperUsage.reserved, decoded.upperUsage.reserved ? decoded.upper : decoded.lower);
                break;
            }

            uint8_t writtenVi = 0u;
            int32_t oldVi = 0;
            if (decoded.lowerUsage.delaysNextBranchRead && decoded.lowerUsage.viWrite != 0u)
            {
                uint32_t m = decoded.lowerUsage.viWrite;
                writtenVi = static_cast<uint8_t>(popLsbIndex(m));
                oldVi = m_state.vi[writtenVi];
            }

            if (decoded.iBit)
            {
                execUpper(decoded.upper);
                float immediate = 0.0f;
                std::memcpy(&immediate, &decoded.lower, sizeof(immediate));
                m_state.i = normalizeOperand(immediate);
            }
            else if (t_legTraceOn && t_legTraceLogged < 400u &&
                     (m_state.pc == 0x1ed0u || m_state.pc == 0x1f48u || m_state.pc == 0x1e98u ||
                      m_state.pc == 0x1d00u || m_state.pc == 0x1d10u ||
                      (m_state.pc >= 0x1ed8u && m_state.pc <= 0x1f58u)))
            {
                ++t_legTraceLogged;
                std::fprintf(stderr,
                             "[vu1:legtrace] pc=0x%x vi9=%d vf11=%08x %08x %08x %08x\n",
                             m_state.pc, m_state.vi[9], [&]{uint32_t b; std::memcpy(&b,&m_state.vf[11][0],4); return b;}(),
                             [&]{uint32_t b; std::memcpy(&b,&m_state.vf[11][1],4); return b;}(),
                             [&]{uint32_t b; std::memcpy(&b,&m_state.vf[11][2],4); return b;}(),
                             [&]{uint32_t b; std::memcpy(&b,&m_state.vf[11][3],4); return b;}());
                std::fflush(stderr);
                execUpper(decoded.upper);
                execLower(decoded.lower, vuData, dataSize, gs, memory, decoded.upper);
            }
            else if (decoded.upperVfShadowReg != 0u)
            {
                float oldVf[4]{};
                float upperVf[4]{};
                std::memcpy(oldVf, m_state.vf[decoded.upperVfShadowReg], sizeof(oldVf));
                execUpper(decoded.upper);
                std::memcpy(upperVf, m_state.vf[decoded.upperVfShadowReg], sizeof(upperVf));
                std::memcpy(m_state.vf[decoded.upperVfShadowReg], oldVf, sizeof(oldVf));
                execLower(decoded.lower, vuData, dataSize, gs, memory, decoded.upper);
                std::memcpy(m_state.vf[decoded.upperVfShadowReg], upperVf, sizeof(upperVf));
            }
            else
            {
                execUpper(decoded.upper);
                execLower(decoded.lower, vuData, dataSize, gs, memory, decoded.upper);
            }

            m_viBranchBackupValid = false;
            if (writtenVi != 0u)
                recordViWriteForBranch(writtenVi, oldVi);

            m_state.vf[0][0] = 0.0f;
            m_state.vf[0][1] = 0.0f;
            m_state.vf[0][2] = 0.0f;
            m_state.vf[0][3] = 1.0f;
            m_state.vi[0] = 0;

            uint32_t nextPc = m_state.pc + 8u;
            if (nextPc >= codeSize)
                nextPc = 0u;
            m_state.pc = nextPc;

            if (m_state.branchPending)
            {
                if (m_state.branchDelay == 0u)
                {
                    m_state.pc = m_state.branchTarget & pcMask;
                    m_state.branchPending = false;
                }
                else
                {
                    --m_state.branchDelay;
                }
            }

            const bool dHalt = decoded.dBit && m_state.dBitEnabled;
            const bool tHalt = decoded.tBit && m_state.tBitEnabled;
            const bool haltBit = dHalt || tHalt;
            const bool haltBranch = haltBit && decoded.lowerUsage.pipeline == PipelineBranch;

            if (m_state.haltAfterDelaySlot)
            {
                m_state.stoppedByD = m_pendingHaltD;
                m_state.stoppedByT = m_pendingHaltT;
                programEnded = true;
            }
            else if (m_state.ebit)
                programEnded = true;
            else if (haltBit && !haltBranch)
            {
                m_state.stoppedByD = dHalt;
                m_state.stoppedByT = tHalt;
                programEnded = true;
            }
            else if (decoded.eBit)
                m_state.ebit = true;
            else if (haltBranch)
            {
                m_state.haltAfterDelaySlot = true;
                m_pendingHaltD = dHalt;
                m_pendingHaltT = tHalt;
            }

            ++m_cycle;
            if (programEnded)
                break;
        }
        if (programEnded)
        {
            m_state.ebit = false;
            m_state.haltAfterDelaySlot = false;
            m_pendingHaltD = false;
            m_pendingHaltT = false;
        }
    }
    else
    {
    const bool useFastDecodedCache = ensureDecodedCache();
    while (m_cycle < budgetEnd && !m_stopRequested)
    {
        if (m_state.pc + 8u > codeSize)
            break;

        DecodedInstructionPair localDecoded;
        const DecodedInstructionPair *decodedPtr = nullptr;
        if (useFastDecodedCache && (m_state.pc & 7u) == 0u)
        {
            const uint32_t pairIndex = m_state.pc >> 3u;
            if (pairIndex < kMaxDecodedPairs)
                decodedPtr = &m_decodedCodeCache[pairIndex];
        }
        if (!decodedPtr)
        {
            localDecoded = getDecodedInstructionPairForPc(vuCode, codeSize, memory, m_state.pc);
            decodedPtr = &localDecoded;
        }
        const DecodedInstructionPair &decoded = *decodedPtr;
        if (decoded.upperUsage.reserved || decoded.lowerUsage.reserved)
        {
            reportReservedInstruction(decoded.upperUsage.reserved, decoded.upperUsage.reserved ? decoded.upper : decoded.lower);
            break;
        }

        uint64_t readyCycle = calculatePairReadyCycle(decoded);
        if (readyCycle > m_cycle)
        {
            m_viBranchBackupValid = false;
            while (readyCycle > m_cycle)
            {
                if (readyCycle >= budgetEnd)
                {
                    advanceTo(budgetEnd);
                    break;
                }
                advanceTo(readyCycle);
                readyCycle = calculatePairReadyCycle(decoded);
            }
        }
        if (m_cycle >= budgetEnd)
            break;

        uint8_t writtenVi = 0u;
        int32_t oldVi = 0;
        if (decoded.lowerUsage.viWrite != 0u)
        {
            for (uint32_t reg = 1; reg < 16u; ++reg)
            {
                if ((decoded.lowerUsage.viWrite & (1u << reg)) != 0u)
                {
                    writtenVi = static_cast<uint8_t>(reg);
                    oldVi = m_state.vi[reg];
                    break;
                }
            }
        }

        const VfAccess upperWrite = decoded.upperUsage.vfWrite;
        const VfAccess lowerWrite = decoded.lowerUsage.vfWrite;
        const bool hasUpperWrite = upperWrite.reg != 0u;
        const bool hasLowerWrite = lowerWrite.reg != 0u && decoded.suppressedLowerVf != lowerWrite.reg;
        const bool hasDistinctLowerWrite = hasLowerWrite && (!hasUpperWrite || lowerWrite.reg != upperWrite.reg);
        float oldUpperVf[4]{};
        float newUpperVf[4]{};
        float oldLowerVf[4]{};
        float newLowerVf[4]{};
        float oldAcc[4]{};
        float newAcc[4]{};
        if (hasUpperWrite)
            std::memcpy(oldUpperVf, m_state.vf[upperWrite.reg], sizeof(oldUpperVf));
        if (hasDistinctLowerWrite)
            std::memcpy(oldLowerVf, m_state.vf[lowerWrite.reg], sizeof(oldLowerVf));
        if (decoded.upperUsage.accWrite != 0u)
            std::memcpy(oldAcc, m_state.acc, sizeof(oldAcc));

        if (decoded.iBit)
        {
            execUpper(decoded.upper);
            float immediate = 0.0f;
            std::memcpy(&immediate, &decoded.lower, sizeof(immediate));
            m_state.i = normalizeOperand(immediate);
        }
        else if (decoded.upperVfShadowReg != 0u)
        {
            float oldVf[4]{};
            float upperVf[4]{};
            std::memcpy(oldVf,
                        m_state.vf[decoded.upperVfShadowReg],
                        sizeof(oldVf));
            execUpper(decoded.upper);
            std::memcpy(upperVf,
                        m_state.vf[decoded.upperVfShadowReg],
                        sizeof(upperVf));
            std::memcpy(m_state.vf[decoded.upperVfShadowReg],
                        oldVf,
                        sizeof(oldVf));
            execLower(decoded.lower, vuData, dataSize, gs, memory, decoded.upper);
            std::memcpy(m_state.vf[decoded.upperVfShadowReg],
                        upperVf,
                        sizeof(upperVf));
        }
        else
        {
            execUpper(decoded.upper);
            execLower(decoded.lower, vuData, dataSize, gs, memory, decoded.upper);
        }

        m_viBranchBackupValid = false;

        if (hasUpperWrite)
        {
            std::memcpy(newUpperVf, m_state.vf[upperWrite.reg], sizeof(newUpperVf));
            std::memcpy(m_state.vf[upperWrite.reg], oldUpperVf, sizeof(oldUpperVf));
            const uint32_t latency =
                decoded.upperUsage.vfLatency != 0u
                    ? decoded.upperUsage.vfLatency
                    : decoded.upperUsage.latency;
            queueVfWrite(upperWrite.reg, upperWrite.lanes, newUpperVf, latency);
        }
        if (hasDistinctLowerWrite)
        {
            std::memcpy(newLowerVf, m_state.vf[lowerWrite.reg], sizeof(newLowerVf));
            std::memcpy(m_state.vf[lowerWrite.reg], oldLowerVf, sizeof(oldLowerVf));
            const uint32_t latency = decoded.lowerUsage.vfLatency != 0u
                                         ? decoded.lowerUsage.vfLatency
                                         : decoded.lowerUsage.latency;
            queueVfWrite(lowerWrite.reg, lowerWrite.lanes, newLowerVf, latency);
        }
        if (decoded.upperUsage.accWrite != 0u)
        {
            std::memcpy(newAcc, m_state.acc, sizeof(newAcc));
            std::memcpy(m_state.acc, oldAcc, sizeof(oldAcc));
            // ACC is forwarded to the next upper instruction. Its arithmetic
            // flags still use the normal four-cycle FMAC timeline.
            queueAccWrite(decoded.upperUsage.accWrite, newAcc,
                          kAccForwardLatency);
        }
        if (writtenVi != 0u)
        {
            const int32_t newVi = m_state.vi[writtenVi];
            m_state.vi[writtenVi] = oldVi;
            const uint32_t latency =
                decoded.lowerUsage.viLatency != 0u
                    ? decoded.lowerUsage.viLatency
                    : decoded.lowerUsage.latency;
            queueViWrite(writtenVi, newVi, latency);
        }

        markPairWrites(decoded);
        if (writtenVi != 0u && decoded.lowerUsage.delaysNextBranchRead)
            recordViWriteForBranch(writtenVi, oldVi);

        m_state.vf[0][0] = 0.0f;
        m_state.vf[0][1] = 0.0f;
        m_state.vf[0][2] = 0.0f;
        m_state.vf[0][3] = 1.0f;
        m_state.vi[0] = 0;

        uint32_t nextPc = m_state.pc + 8u;
        if (nextPc >= codeSize)
            nextPc = 0u;
        m_state.pc = nextPc;

        if (m_state.branchPending)
        {
            if (m_state.branchDelay == 0u)
            {
                m_state.pc = m_state.branchTarget & microAddressMask();
                m_state.branchPending = false;
            }
            else
            {
                --m_state.branchDelay;
            }
        }

        const bool dHalt = decoded.dBit && m_state.dBitEnabled;
        const bool tHalt = decoded.tBit && m_state.tBitEnabled;
        const bool haltBit = dHalt || tHalt;
        const bool haltBranch = haltBit && decoded.lowerUsage.pipeline == PipelineBranch;

        if (m_state.haltAfterDelaySlot)
        {
            m_state.stoppedByD = m_pendingHaltD;
            m_state.stoppedByT = m_pendingHaltT;
            programEnded = true;
        }
        else if (m_state.ebit)
            programEnded = true;
        else if (haltBit && !haltBranch)
        {
            m_state.stoppedByD = dHalt;
            m_state.stoppedByT = tHalt;
            programEnded = true;
        }
        else if (decoded.eBit)
            m_state.ebit = true;
        else if (haltBranch)
        {
            m_state.haltAfterDelaySlot = true;
            m_pendingHaltD = dHalt;
            m_pendingHaltT = tHalt;
        }

        advanceOneCycle();
        if (programEnded)
            break;
    }

    if (programEnded)
    {
        flushPipelines();
        m_state.ebit = false;
        m_state.haltAfterDelaySlot = false;
        m_pendingHaltD = false;
        m_pendingHaltT = false;
    }
    }
    m_state.cycles = m_cycle;
    if (legCap && m_activeVuData != nullptr && m_activeVuDataSize >= 0x4000u)
    {
        const uint8_t *cur = m_activeVuData;
        const uint32_t postX = *reinterpret_cast<const uint32_t *>(cur + 32u * 16u);
        const uint32_t postY = *reinterpret_cast<const uint32_t *>(cur + 32u * 16u + 4u);
        const uint16_t postVi04 = *reinterpret_cast<const uint16_t *>(cur + 56u * 16u + 8u);
        std::fprintf(stderr,
                     "[vu1:leg] #%u entry=0x%x exit=0x%x cycles=%llu kicks=%u top=%u itop=%u "
                     "vi04=0x%04x->0x%04x ring %u/%u -> %u/%u vi32 %d->%d vi33 %d->%d\n",
                     s_legCapNo, entryPc, m_state.pc,
                     static_cast<unsigned long long>(m_cycle - startCycle),
                     g_legKickCount, s_legPreTop, s_legPreItop,
                     s_legPreVi04, postVi04,
                     s_legPreX & 0x3FFu, s_legPreY & 0x3FFu, postX & 0x3FFu, postY & 0x3FFu,
                     static_cast<int>(s_legVi[32]), static_cast<int>(m_state.vi[32]),
                     static_cast<int>(s_legVi[33]), static_cast<int>(m_state.vi[33]));
        for (uint32_t i = 0; i < g_legKickCount && i < 64u; ++i)
        {
            std::fprintf(stderr, "  kick[%u] addr=%u(0x%x) bytes=%u qwords=%u..%u\n", i,
                         g_legKickAddr[i], g_legKickAddr[i], g_legKickBytes[i],
                         g_legKickAddr[i] / 16u,
                         (g_legKickAddr[i] + g_legKickBytes[i]) / 16u);
            const uint32_t q0 = g_legKickAddr[i] / 16u;
            const uint32_t qn = (g_legKickBytes[i] + 15u) / 16u;
            for (uint32_t q = 0; q < qn && q < 12u; ++q)
            {
                if ((q0 + q) >= 1024u)
                    break;
                const uint32_t *w = reinterpret_cast<const uint32_t *>(cur + (q0 + q) * 16u);
                std::fprintf(stderr, "    out q%u(+%u): %08x %08x %08x %08x\n", q0 + q, q, w[0], w[1], w[2], w[3]);
            }
        }
        // staged input chunk at top (from the pre-run snapshot)
        for (uint32_t q = 0; q < 16u; ++q)
        {
            const uint32_t off = (s_legPreTop + q) * 16u;
            if (off + 16u > 0x4000u)
                break;
            const uint32_t *w = reinterpret_cast<const uint32_t *>(s_legSnap + off);
            std::fprintf(stderr, "  in  q%u(top+%u): %08x %08x %08x %08x\n", s_legPreTop + q, q, w[0], w[1], w[2], w[3]);
        }
        // changed qword ranges (coalesced), before -> after
        uint32_t changed = 0u;
        uint32_t ranges = 0u;
        uint32_t q = 0u;
        while (q < 1024u)
        {
            if (std::memcmp(s_legSnap + q * 16u, cur + q * 16u, 16u) != 0)
            {
                uint32_t end = q + 1u;
                while (end < 1024u && std::memcmp(s_legSnap + end * 16u, cur + end * 16u, 16u) != 0)
                    ++end;
                ++changed; changed += (end - q - 1u);
                if (ranges < 48u)
                {
                    ++ranges;
                    std::fprintf(stderr, "  chg q%u..%u (%u qwords):", q, end - 1u, end - q);
                    for (uint32_t k = 0; k < 2u && k < (end - q); ++k)
                    {
                        const uint32_t *b = reinterpret_cast<const uint32_t *>(s_legSnap + (q + k) * 16u);
                        const uint32_t *a = reinterpret_cast<const uint32_t *>(cur + (q + k) * 16u);
                        std::fprintf(stderr, " [%u %08x %08x %08x %08x -> %08x %08x %08x %08x]",
                                     q + k, b[0], b[1], b[2], b[3], a[0], a[1], a[2], a[3]);
                    }
                    std::fprintf(stderr, "\n");
                }
                q = end;
            }
            else
            {
                ++q;
            }
        }
        uint32_t viDiff = 0u, vfDiff = 0u;
        for (uint32_t r = 0; r < 32u; ++r)
        {
            if (r < 16u && s_legVi[r] != m_state.vi[r])
                ++viDiff;
            for (uint32_t c = 0; c < 4u; ++c)
                if (s_legVf[r][c] != m_state.vf[r][c])
                    ++vfDiff;
        }
        std::fprintf(stderr, "  changedQwords=%u viDiff=%u vfDiff=%u\n", changed, viDiff, vfDiff);
        std::fprintf(stderr, "  viPre :");
        for (uint32_t r = 0; r < 16u; ++r)
            std::fprintf(stderr, " %d", static_cast<int>(s_legVi[r]));
        std::fprintf(stderr, "\n  viPost:");
        for (uint32_t r = 0; r < 16u; ++r)
            std::fprintf(stderr, " %d", static_cast<int>(m_state.vi[r]));
        std::fprintf(stderr, "\n  vfPost:");
        for (uint32_t r = 0; r < 20u; ++r)
            std::fprintf(stderr, " vf%02u=[%g %g %g %g]", r, m_state.vf[r][0], m_state.vf[r][1],
                         m_state.vf[r][2], m_state.vf[r][3]);
        std::fprintf(stderr, "\n");
        std::fflush(stderr);
        // MSAE_VU1_LEGDUMP=1 -- write full pre/post 16 KiB images + reg state so the
        // leg semantics can be reproduced offline (python) and diffed byte-exactly.
        static const bool s_dump = (std::getenv("MSAE_VU1_LEGDUMP") != nullptr);
        if (s_dump && s_legCapNo <= 4u)
        {
            char path[128];
            std::snprintf(path, sizeof(path), "tools/legdump_%u_pre.bin", s_legCapNo);
            if (FILE *f = std::fopen(path, "wb")) { std::fwrite(s_legSnap, 1u, 0x4000u, f); std::fclose(f); }
            std::snprintf(path, sizeof(path), "tools/legdump_%u_post.bin", s_legCapNo);
            if (FILE *f = std::fopen(path, "wb")) { std::fwrite(cur, 1u, 0x4000u, f); std::fclose(f); }
            std::snprintf(path, sizeof(path), "tools/legdump_%u.txt", s_legCapNo);
            if (FILE *f = std::fopen(path, "wb"))
            {
                std::fprintf(f, "entry=0x%x exit=0x%x cycles=%llu kicks=%u top=%u itop=%u\n", entryPc, m_state.pc,
                             static_cast<unsigned long long>(m_cycle - startCycle), g_legKickCount,
                             s_legPreTop, s_legPreItop);
                for (uint32_t i = 0; i < g_legKickCount && i < 64u; ++i)
                    std::fprintf(f, "kick[%u] addr=%u bytes=%u\n", i, g_legKickAddr[i], g_legKickBytes[i]);
                std::fprintf(f, "viPre");
                for (uint32_t r = 0; r < 16u; ++r) std::fprintf(f, " %d", static_cast<int>(s_legVi[r]));
                std::fprintf(f, "\nviPost");
                for (uint32_t r = 0; r < 16u; ++r) std::fprintf(f, " %d", static_cast<int>(m_state.vi[r]));
                std::fprintf(f, "\nvfPre");
                for (uint32_t r = 0; r < 32u; ++r)
                {
                    uint32_t b[4];
                    for (uint32_t c = 0; c < 4u; ++c) std::memcpy(&b[c], &s_legVf[r][c], 4);
                    std::fprintf(f, " %08x %08x %08x %08x", b[0], b[1], b[2], b[3]);
                }
                std::fprintf(f, "\nvfPost");
                for (uint32_t r = 0; r < 32u; ++r)
                {
                    uint32_t b[4];
                    for (uint32_t c = 0; c < 4u; ++c) std::memcpy(&b[c], &m_state.vf[r][c], 4);
                    std::fprintf(f, " %08x %08x %08x %08x", b[0], b[1], b[2], b[3]);
                }
                std::fprintf(f, "\naccPost");
                for (uint32_t c = 0; c < 4u; ++c)
                {
                    uint32_t b; std::memcpy(&b, &m_state.acc[c], 4);
                    std::fprintf(f, " %08x", b);
                }
                std::fprintf(f, "\nq=%08x i=%08x\n", [&]{uint32_t b; std::memcpy(&b,&m_state.q,4); return b;}(),
                             [&]{uint32_t b; std::memcpy(&b,&m_state.i,4); return b;}());
                std::fclose(f);
            }
        }
    }
    if (rlHist)
    {
        uint32_t postX = 0u, postY = 0u;
        uint32_t cntWord = 0u, vi04w = rlVi04;
        if (m_activeVuData != nullptr && m_activeVuDataSize >= 0x4000u)
        {
            postX = *reinterpret_cast<const uint32_t *>(m_activeVuData + 32u * 16u);
            postY = *reinterpret_cast<const uint32_t *>(m_activeVuData + 32u * 16u + 4u);
            const uint32_t top = m_state.top & 0x3FFu;
            if ((top + 1u) < 1024u)
                cntWord = *reinterpret_cast<const uint16_t *>(m_activeVuData + (top + 1u) * 16u);
            vi04w = *reinterpret_cast<const uint16_t *>(m_activeVuData + 56u * 16u + 8u);
        }
        const uint64_t kicks = g_xgkickThisRun;
        const uint64_t cyc = m_cycle - startCycle;
        if (rlLine)
        {
            std::fprintf(stderr,
                         "[vu1:runlog] entry=0x%x exit=0x%x cycles=%llu kicks=%llu top=%u itop=%u "
                         "cnt=%u vi04=0x%04x ring %u/%u -> %u/%u vi32=%d vi33=%d\n",
                         entryPc, m_state.pc,
                         static_cast<unsigned long long>(cyc),
                         static_cast<unsigned long long>(kicks),
                         m_state.top & 0x3FFu, m_state.itop & 0x3FFu,
                         cntWord, vi04w,
                         rlPreX & 0x3FFu, rlPreY & 0x3FFu, postX & 0x3FFu, postY & 0x3FFu,
                         static_cast<int>(m_state.vi[32]), static_cast<int>(m_state.vi[33]));
            std::fflush(stderr);
        }
        // histogram: [entry 0=0x1b40/1=0x1c28][exit 0=0x1c28/1=0x290/2=other]
        //            [kicks min 3][vi04 0=0x14/1=0x16/2=other] -> count, cycles
        static uint64_t s_h[2][3][4][3];
        static uint64_t s_hcyc[2][3][4][3];
        static uint64_t s_total = 0u;
        const uint32_t eCls = (entryPc == 0x1b40u) ? 0u : 1u;
        uint32_t xCls = 2u;
        if (m_state.pc == 0x1c28u) xCls = 0u;
        else if (m_state.pc == 0x290u) xCls = 1u;
        const uint32_t kCls = kicks > 3u ? 3u : static_cast<uint32_t>(kicks);
        uint32_t vCls = 2u;
        if (vi04w == 0x14u) vCls = 0u;
        else if (vi04w == 0x16u) vCls = 1u;
        ++s_h[eCls][xCls][kCls][vCls];
        s_hcyc[eCls][xCls][kCls][vCls] += cyc;
        ++s_total;
        static const char *s_entryN[2] = {"1b40", "1c28"};
        static const char *s_exitN[3] = {"1c28", "290", "oth"};
        static const char *s_vN[3] = {"14", "16", "oth"};
        static auto s_lastPrint = std::chrono::steady_clock::now();
        if (std::chrono::duration<double>(std::chrono::steady_clock::now() - s_lastPrint).count() >= 2.0)
        {
            s_lastPrint = std::chrono::steady_clock::now();
            std::fprintf(stderr, "[vu1:runhist] total=%llu", static_cast<unsigned long long>(s_total));
            for (uint32_t e = 0; e < 2u; ++e)
                for (uint32_t x = 0; x < 3u; ++x)
                    for (uint32_t k = 0; k < 4u; ++k)
                        for (uint32_t v = 0; v < 3u; ++v)
                            if (s_h[e][x][k][v] != 0u)
                                std::fprintf(stderr, " | e%s>x%s k%u v%s=%llu(cyc%llu)",
                                             s_entryN[e], s_exitN[x], k, s_vN[v],
                                             static_cast<unsigned long long>(s_h[e][x][k][v]),
                                             static_cast<unsigned long long>(s_hcyc[e][x][k][v]));
            std::fprintf(stderr, "\n");
            std::fflush(stderr);
            for (uint32_t e = 0; e < 2u; ++e)
                for (uint32_t x = 0; x < 3u; ++x)
                    for (uint32_t k = 0; k < 4u; ++k)
                        for (uint32_t v = 0; v < 3u; ++v)
                        {
                            s_h[e][x][k][v] = 0u;
                            s_hcyc[e][x][k][v] = 0u;
                        }
            s_total = 0u;
        }
    }
#if defined(_M_X64) || defined(__x86_64__) || defined(_M_IX86) || defined(__i386__)
    if (changedVuRounding)
        _mm_setcsr(previousMxcsr);
#else
    if (useVuRounding && previousRoundingMode != -1)
        std::fesetround(previousRoundingMode);
#endif
    if (perfOn || vu1ProfOn)
    {
        const auto perfEnd = std::chrono::steady_clock::now();
        const uint64_t dtNs = static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(perfEnd - perfStart).count());
        const uint64_t cycUsed = m_cycle - startCycle;
        if (perfOn)
            msae_perf::recordVu1(static_cast<double>(dtNs) * 1.0e-6, cycUsed, m_stopRequested);
        if (vu1ProfOn)
            recordVu1ProfCall(entryPc, cycUsed, dtNs, jitHit, t_vu1CallFbUp, t_vu1CallFbLo);
        {
            const uint64_t kicks = g_xgkickThisRun < 33u ? g_xgkickThisRun : 32u;
            {
                // MSAE_VU1_ZEROEMIT=1 -- dump the EE-staged payload for the first runs
                // that emit no packet and the first that emit the 0x1f60 pair, so the
                // two can be compared (does a zero-emit run stage anything at all?).
                static const bool s_zeroEmitOn = (std::getenv("MSAE_VU1_ZEROEMIT") != nullptr);
                static uint32_t s_zeroDumps = 0u;
                static uint32_t s_twoDumps = 0u;
                const bool wantZero = (kicks == 0u && s_zeroDumps < 2u);
                const bool wantTwo = (kicks == 2u && s_twoDumps < 2u);
                if (s_zeroEmitOn && (wantZero || wantTwo) && m_activeVuData != nullptr &&
                    m_activeVuDataSize >= 0x4000u)
                {
                    if (wantZero)
                    {
                        ++s_zeroDumps;
                    }
                    else
                    {
                        ++s_twoDumps;
                    }
                    const uint32_t top = m_state.top & 0x3FFu;
                    const uint32_t countWord = (top + 1u) < 1024u
                                                   ? *reinterpret_cast<const uint16_t *>(
                                                         m_activeVuData + (top + 1u) * 16u)
                                                   : 0u;
                    const uint32_t vi04 = *reinterpret_cast<const uint16_t *>(m_activeVuData + 56u * 16u + 8u);
                    const uint32_t ringX = *reinterpret_cast<const uint32_t *>(m_activeVuData + 32u * 16u);
                    const uint32_t ringY = *reinterpret_cast<const uint32_t *>(m_activeVuData + 32u * 16u + 4u);
                    const uint32_t status = *reinterpret_cast<const uint32_t *>(m_activeVuData + 92u * 16u);
                    std::fprintf(stderr,
                                 "[vu1:zeroemit] %s kicks=%llu pc=0x%x top=%u count=%u vi04=0x%04x "
                                 "ring=%u/%u status=%u\n",
                                 wantZero ? "ZERO" : "TWO", static_cast<unsigned long long>(kicks),
                                 m_state.pc, top, countWord, vi04, ringX & 0x3FFu, ringY & 0x3FFu, status);
                    for (uint32_t q = 0; q < 6u; ++q)
                    {
                        const uint32_t off = (top + q) * 16u;
                        if (off + 16u > m_activeVuDataSize)
                        {
                            break;
                        }
                        const uint32_t *w = reinterpret_cast<const uint32_t *>(m_activeVuData + off);
                        std::fprintf(stderr, "    xtop+%u: %08x %08x %08x %08x\n", q, w[0], w[1], w[2], w[3]);
                    }
                    std::fflush(stderr);
                }
            }

            ++g_xgkickPerRunHist[kicks];
            ++g_xgkickRunCount;
            static const bool s_histOn = (std::getenv("MSAE_VU1_XGKICK_HIST") != nullptr);
            static auto s_lastHist = std::chrono::steady_clock::now();
            if (s_histOn && std::chrono::duration<double>(std::chrono::steady_clock::now() - s_lastHist).count() >= 2.0)
            {
                s_lastHist = std::chrono::steady_clock::now();
                std::fprintf(stderr, "[vu1:xgkick] runs=%llu kicks/run:", static_cast<unsigned long long>(g_xgkickRunCount));
                for (uint32_t k = 0; k < 33u; ++k)
                {
                    if (g_xgkickPerRunHist[k] != 0u)
                    {
                        std::fprintf(stderr, " %u=%llu", k, static_cast<unsigned long long>(g_xgkickPerRunHist[k]));
                    }
                }
                std::fprintf(stderr, "\n");
                std::fflush(stderr);
                g_xgkickRunCount = 0;
                for (uint32_t k = 0; k < 33u; ++k)
                {
                    g_xgkickPerRunHist[k] = 0u;
                }
            }
        }
    }
}
