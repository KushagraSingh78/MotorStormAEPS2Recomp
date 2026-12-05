#include "runtime/ps2_memory.h"
#include "runtime/ps2_address.h"
#include "runtime/gs/gs_frontend.h"
#include "ps2_log.h"
#include "ps2_tracy.h"

namespace msae_perf
{
    bool enabled();
    void onFrameSwap();
    void recordDma(double ms);
    void recordVif1(double ms);
    void recordPath3(double ms);
}
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <stdexcept>
#include <algorithm>
#include <string>
#include <vector>
#include <mutex>
#include <thread>
#include <condition_variable>
#include <emmintrin.h>

namespace
{
    thread_local std::vector<uint8_t> t_dmaChainBuf;

    inline std::vector<uint8_t> &acquireDmaChainBuf()
    {
        std::vector<uint8_t> &buf = t_dmaChainBuf;
        buf.clear();
        if (buf.capacity() < 262144u)
            buf.reserve(262144u);
        return buf;
    }

    inline void recycleDmaChainBuf(std::vector<uint8_t> &buf)
    {
        if (buf.capacity() >= t_dmaChainBuf.capacity())
        {
            buf.clear();
            t_dmaChainBuf.swap(buf);
        }
    }

    inline void appendChainBytes(std::vector<uint8_t> &dst, const uint8_t *src, size_t n)
    {
        if (n == 0)
            return;
        const size_t oldSz = dst.size();
        dst.resize(oldSz + n);
        std::memcpy(dst.data() + oldSz, src, n);
    }

    template <typename RegionsVec>
    inline bool hasCodeOverlap(const RegionsVec &regions, uint32_t address, uint32_t size)
    {
        if (regions.empty() || size == 0u)
            return false;
        if (regions.size() == 1u)
        {
            const auto &r = regions[0];
            return (static_cast<uint64_t>(address) + static_cast<uint64_t>(size)) > r.start &&
                   static_cast<uint64_t>(address) < r.end;
        }
        return true;
    }

    inline void inRange(uint32_t offset, size_t bytes, size_t regionSize, const char *op, uint32_t address)
    {
        if (static_cast<uint64_t>(offset) + static_cast<uint64_t>(bytes) > static_cast<uint64_t>(regionSize))
        {
            throw std::runtime_error(std::string(op) + " out-of-bounds at address: 0x" + std::to_string(address));
        }
    }

    template <typename T>
    inline T loadScalar(const uint8_t *base, uint32_t offset, size_t regionSize, const char *op, uint32_t address)
    {
        inRange(offset, sizeof(T), regionSize, op, address);
        T value{};
        std::memcpy(&value, base + offset, sizeof(T));
        return value;
    }

    template <typename T>
    inline void storeScalar(uint8_t *base, uint32_t offset, size_t regionSize, T value, const char *op, uint32_t address)
    {
        inRange(offset, sizeof(T), regionSize, op, address);
        std::memcpy(base + offset, &value, sizeof(T));
    }

    inline bool isGsPrivReg(uint32_t addr)
    {
        return Ps2AddressInRange(addr, PS2_GS_PRIV_REG_BASE, PS2_GS_PRIV_REG_SIZE);
    }

    inline bool isIoRegister(uint32_t addr)
    {
        return Ps2AddressInRange(addr, PS2_IO_BASE, PS2_IO_SIZE);
    }

    thread_local uint32_t s_arbiterPendingCount = 0u;

    // MSAE_VIF1_STATS=1 -- temporary probe: VIF1 DMA kick cadence, I-bit IRQ
    // count/time, D1_CHCR polls. Decides whether VIF1 can run on a worker.
    struct Vif1Stats
    {
        bool on = (std::getenv("MSAE_VIF1_STATS") != nullptr);
        uint64_t kicks = 0, bytes = 0, irqs = 0, chcrReads = 0, dstatReads = 0;
        double kickMs = 0.0, irqMs = 0.0, gapMs = 0.0, maxKickMs = 0.0;
        std::chrono::steady_clock::time_point lastEnd{}, winStart = std::chrono::steady_clock::now();
        uint64_t hist[8] = {};
    };
    Vif1Stats &vif1Stats()
    {
        static Vif1Stats s;
        return s;
    }
}

void msaeVif1StatIrq(double ms)
{
    Vif1Stats &s = vif1Stats();
    if (!s.on)
        return;
    ++s.irqs;
    s.irqMs += ms;
}

bool msaeVif1StatOn()
{
    return vif1Stats().on;
}

// ---------------------------------------------------------------------------
// MSAE_ASYNC_VIF1=1 -- run direct VIF1 DMA chains (unpack + VU1 + XGKICK -> GS)
// on a worker thread so the EE overlaps with them, like the real DMAC/VU1.
//
// Ordering model: while a chain is in flight, any EE-thread access to state the
// chain can touch (IO registers except EE timers, VU memory, GS privileged
// registers, GS frontend entry points) first waits for the worker to go idle.
// That keeps the old "chain completes atomically before the EE's next DMA/GS
// interaction" semantics; only pure game code overlaps with the chain.
// VIF1 I-bit interrupts cannot run guest code off the EE thread, so the worker
// calls a native handler installed by the game layer (ps2SetVif1AsyncIrqHandler);
// without one the async path is never taken.
// ---------------------------------------------------------------------------
namespace
{
    // Portable noinline attribute so Linux GCC/Clang builds (incl. TSan/ASan) compile cleanly.
#if defined(_MSC_VER)
#define PS2_VIF1_NOINLINE __declspec(noinline)
#elif defined(__GNUC__) || defined(__clang__)
#define PS2_VIF1_NOINLINE __attribute__((noinline))
#else
#define PS2_VIF1_NOINLINE
#endif

    // Forward declaration so vif1SyncExempt can check exact EE timer register addresses.
    inline bool decodeEeTimerRegister(uint32_t address, size_t &timerIndex, uint32_t &offset);

    struct Vif1AsyncState
    {
        bool requested = []()
        {
            const char *e = std::getenv("MSAE_ASYNC_VIF1");
            return !(e != nullptr && e[0] == '0' && e[1] == '\0');
        }();
        // -1 = follow MSAE_ASYNC_VIF1 env (default), 0 = forced off, 1 = forced on (for tests).
        std::atomic<int> forceMode{-1};
        std::atomic<bool> busy{false};
        std::atomic<PS2Memory *> activeMem{nullptr};
        std::mutex m;
        std::condition_variable cv;
        std::mutex doneM;
        std::condition_variable doneCv;
        bool hasJob = false;
        bool quit = false;
        bool started = false;
        PS2Memory *jobMem = nullptr;
        std::vector<uint8_t> job;
        std::thread th;
        // stats (EE side)
        std::atomic<uint64_t> waits{0};
        std::atomic<uint64_t> waitNs{0};
        std::atomic<uint64_t> bucketWaits[16]{};
        std::atomic<uint64_t> bucketNs[16]{};
        std::atomic<uint64_t> asyncKicks{0};
        std::atomic<uint64_t> workerNs{0};
        // timeline probes (ns since epoch of steady_clock)
        std::atomic<int64_t> tHandoff{0};
        std::atomic<uint64_t> startLatNs{0};   // handoff -> worker start
        std::atomic<uint64_t> eeActiveNs{0};   // handoff -> next EE wait start (or next kick)
        std::atomic<uint64_t> chainWalkNs{0};  // EE chain walk before handoff
        std::chrono::steady_clock::time_point winStart = std::chrono::steady_clock::now();

        bool isEnabled() const noexcept
        {
            const int mode = forceMode.load(std::memory_order_acquire);
            return mode < 0 ? requested : (mode != 0);
        }

        void stopWorker()
        {
            std::thread toJoin;
            {
                std::lock_guard<std::mutex> lk(m);
                if (!th.joinable())
                    return;
                quit = true;
                toJoin = std::move(th);
                started = false;
            }
            cv.notify_all();
            toJoin.join();
            {
                std::lock_guard<std::mutex> lk(m);
                quit = false;
                hasJob = false;
                jobMem = nullptr;
            }
            activeMem.store(nullptr, std::memory_order_release);
            {
                std::lock_guard<std::mutex> lk(doneM);
                busy.store(false, std::memory_order_release);
            }
            doneCv.notify_all();
        }

        ~Vif1AsyncState()
        {
            stopWorker();
        }
    };
    Vif1AsyncState &vif1Async()
    {
        static Vif1AsyncState s;
        return s;
    }
    thread_local bool t_vif1IsKicker = false;
    thread_local bool t_vif1IsWorker = false;
    // DMAC causes completed while the VIF1 worker is mid-chain (e.g. PATH3 kicks
    // inside INTC_VIF1) are buffered here and flushed atomically at chain completion
    // so an unrelated EE Store32 never dispatches DMAC2 prematurely mid-chain.
    thread_local std::vector<uint32_t> t_workerDeferredDmacCauses;
    // 0 idle, 1 processVIF1Data, 2 arbiter drain, 3 completion, 4 in native IRQ
    std::atomic<uint32_t> g_vif1WorkerPhase{0u};
    std::atomic<bool (*)(PS2Memory &)> g_vif1AsyncIrqFn{nullptr};
    std::atomic<bool (*)()> g_vif1AsyncCanKickHook{nullptr};
    std::atomic<void (*)()> g_vif1AsyncKickHook{nullptr};
    std::atomic<void (*)()> g_vif1AsyncDoneHook{nullptr};

    // D_STAT read-modify-writes can come from the EE (VIF0 completion, guest
    // W1C writes) and the VIF1 worker at the same time.
    std::mutex g_dstatMutex;

    inline uint32_t vif1WaitBucket(uint32_t tag)
    {
        // 0: VU mem, 1: GS priv, 2: GS frontend, 3: DMAC ch regs, 4: D_CTRL/D_STAT..,
        // 5: GIF regs, 6: VIF regs, 7: INTC, 8: SIF, 9: other IO
        if (tag < 16u)
            return tag;
        if (tag >= 0x10008000u && tag < 0x1000E000u)
            return 3u;
        if (tag >= 0x1000E000u && tag < 0x1000F000u)
            return 4u;
        if (tag >= 0x10003000u && tag < 0x10003800u)
            return 5u;
        if (tag >= 0x10003800u && tag < 0x10006000u)
            return 6u;
        if (tag >= 0x1000F000u && tag < 0x1000F100u)
            return 7u;
        if (tag >= 0x1000F200u && tag < 0x1000F300u)
            return 8u;
        return 9u;
    }

    inline int64_t vif1NowNs()
    {
        return std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
    }

    inline uint32_t readPrepopulatedIoRegUnsafe(const PS2Memory *mem, uint32_t addr)
    {
        if (!mem)
            return 0u;
        const auto it = mem->m_ioRegisters.find(addr);
        return (it != mem->m_ioRegisters.end()) ? it->second : 0u;
    }

    PS2_VIF1_NOINLINE void vif1AsyncWaitSlow(uint32_t tag)
    {
        Vif1AsyncState &s = vif1Async();
        const auto t0 = std::chrono::steady_clock::now();
        {
            const int64_t h = s.tHandoff.exchange(0, std::memory_order_acq_rel);
            if (h != 0)
                s.eeActiveNs.fetch_add(static_cast<uint64_t>(vif1NowNs() - h), std::memory_order_relaxed);
        }
        for (uint32_t spins = 0u; spins < 512u && s.busy.load(std::memory_order_acquire); ++spins)
            _mm_pause();
        if (s.busy.load(std::memory_order_acquire))
        {
            std::unique_lock<std::mutex> lk(s.doneM);
            if (!s.doneCv.wait_for(lk, std::chrono::seconds(2), [&]() { return !s.busy.load(std::memory_order_acquire); }))
            {
                const PS2Memory *mem = s.activeMem.load(std::memory_order_acquire);
                uint32_t d1Chcr = 0u, d2Chcr = 0u, dStat = 0u, gifStat = 0u, vif1Stat = 0u;
                bool hasJobSnap = false;
                {
                    std::lock_guard<std::mutex> jobLk(s.m);
                    hasJobSnap = s.hasJob;
                }
                if (mem)
                {
                    d1Chcr = readPrepopulatedIoRegUnsafe(mem, 0x10009000u);
                    d2Chcr = readPrepopulatedIoRegUnsafe(mem, 0x1000A000u);
                    {
                        std::lock_guard<std::mutex> dstatLock(g_dstatMutex);
                        dStat = readPrepopulatedIoRegUnsafe(mem, 0x1000E010u);
                    }
                    gifStat = readPrepopulatedIoRegUnsafe(mem, 0x10003020u);
                    vif1Stat = mem->vif1_regs.stat;
                }
                std::fprintf(stderr,
                             "[vif1async] EE stuck >2s waiting on worker: tag=0x%x workerPhase=%u hasJob=%d "
                             "D1_CHCR=0x%08x D2_CHCR=0x%08x D_STAT=0x%08x GIF_STAT=0x%08x VIF1_STAT=0x%08x\n",
                             tag, g_vif1WorkerPhase.load(std::memory_order_acquire), hasJobSnap ? 1 : 0,
                             d1Chcr, d2Chcr, dStat, gifStat, vif1Stat);
                std::fflush(stderr);
                s.doneCv.wait(lk, [&]() { return !s.busy.load(std::memory_order_acquire); });
            }
        }
        const uint64_t ns = static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(
                                                      std::chrono::steady_clock::now() - t0)
                                                      .count());
        s.waits.fetch_add(1, std::memory_order_relaxed);
        s.waitNs.fetch_add(ns, std::memory_order_relaxed);
        const uint32_t b = vif1WaitBucket(tag);
        s.bucketWaits[b].fetch_add(1, std::memory_order_relaxed);
        s.bucketNs[b].fetch_add(ns, std::memory_order_relaxed);
    }

    // Quiesce the VIF1 worker for lifecycle operations (PS2Memory::initialize / ~PS2Memory)
    // regardless of whether the calling thread was the original kicker.
    void vif1AsyncQuiesceForMemory(PS2Memory *mem)
    {
        if (t_vif1IsWorker)
            return;
        Vif1AsyncState &s = vif1Async();
        if (s.busy.load(std::memory_order_acquire) &&
            (mem == nullptr || s.activeMem.load(std::memory_order_acquire) == mem))
        {
            vif1AsyncWaitSlow(0x10009000u);
        }
    }
}

void ps2Vif1WorkerSync(uint32_t tag)
{
    if (t_vif1IsKicker && vif1Async().busy.load(std::memory_order_acquire))
        vif1AsyncWaitSlow(tag);
}

void ps2Vif1WorkerStop()
{
    if (!t_vif1IsWorker)
        vif1Async().stopWorker();
}

void ps2SetVif1AsyncForceEnabled(int mode)
{
    Vif1AsyncState &s = vif1Async();
    if (!t_vif1IsWorker && s.busy.load(std::memory_order_acquire))
        vif1AsyncWaitSlow(0x10009000u);
    s.forceMode.store(mode, std::memory_order_release);
}

bool ps2Vif1OnWorker()
{
    return t_vif1IsWorker;
}

void ps2SetVif1AsyncHooks(bool (*irqFn)(PS2Memory &), void (*kickHook)(), void (*doneHook)())
{
    Vif1AsyncState &s = vif1Async();
    if (!t_vif1IsWorker && s.busy.load(std::memory_order_acquire))
        vif1AsyncWaitSlow(0x10009000u);
    g_vif1AsyncIrqFn.store(irqFn, std::memory_order_release);
    g_vif1AsyncKickHook.store(kickHook, std::memory_order_release);
    g_vif1AsyncDoneHook.store(doneHook, std::memory_order_release);
}

void ps2SetVif1AsyncCanKickHook(bool (*canKickHook)())
{
    Vif1AsyncState &s = vif1Async();
    if (!t_vif1IsWorker && s.busy.load(std::memory_order_acquire))
        vif1AsyncWaitSlow(0x10009000u);
    g_vif1AsyncCanKickHook.store(canKickHook, std::memory_order_release);
}

bool ps2Vif1AsyncWorkerIrq(PS2Memory &mem)
{
    g_vif1WorkerPhase.store(4u, std::memory_order_release);
    bool r = false;
    try
    {
        bool (*irqFn)(PS2Memory &) = g_vif1AsyncIrqFn.load(std::memory_order_acquire);
        r = irqFn ? irqFn(mem) : false;
    }
    catch (const std::exception &ex)
    {
        std::fprintf(stderr, "[vif1async] worker IRQ handler threw: %s\n", ex.what());
    }
    catch (...)
    {
        std::fprintf(stderr, "[vif1async] worker IRQ handler threw unknown exception\n");
    }
    g_vif1WorkerPhase.store(1u, std::memory_order_release);
    return r;
}

namespace
{
    inline bool vif1AsyncActive()
    {
        if (!vif1Async().isEnabled() || g_vif1AsyncIrqFn.load(std::memory_order_acquire) == nullptr)
            return false;
        bool (*canKick)() = g_vif1AsyncCanKickHook.load(std::memory_order_acquire);
        return !canKick || canKick();
    }

    // Addresses the VIF1 worker never touches and that never insert new keys into
    // m_ioRegisters: valid EE timer registers (stored in m_eeTimers[]), pre-populated
    // D0 (VIF0) channel registers, pre-populated VIF0 registers, VIF0 FIFO, and VU0 memory.
    inline bool vif1SyncExempt(uint32_t a)
    {
        const uint32_t alignedAddr = a & ~1u; // readIORegister passes address | 1u as read tag
        if (alignedAddr - 0x11000000u < 0x8000u) // VU0 code/data
            return true;
        if (alignedAddr == 0x10004000u) // VIF0 FIFO
            return true;
        size_t timerIdx = 0u;
        uint32_t timerOff = 0u;
        if (decodeEeTimerRegister(alignedAddr, timerIdx, timerOff))
            return true;
        if ((alignedAddr & 0xFu) == 0u)
        {
            if (alignedAddr >= 0x10008000u && alignedAddr <= 0x10008080u) // D0 (VIF0) channel
                return true;
            if (alignedAddr >= 0x10003800u && alignedAddr <= 0x100039F0u) // VIF0 registers
                return true;
        }
        return false;
    }

    // Pre-populate every m_ioRegisters key that the VIF1 worker OR exempt EE paths can
    // read/write so the unordered_map never inserts nodes or rehashes concurrently.
    void ensureVif1AsyncIoKeys(std::unordered_map<uint32_t, uint32_t> &ioRegs)
    {
        if (ioRegs.find(0x10003C10u) != ioRegs.end() &&
            ioRegs.find(0x10008080u) != ioRegs.end() &&
            ioRegs.find(0x10009080u) != ioRegs.end() &&
            ioRegs.find(0x1000A080u) != ioRegs.end() &&
            ioRegs.find(0x100039F0u) != ioRegs.end() &&
            ioRegs.find(0x1000E020u) != ioRegs.end() &&
            ioRegs.find(0x10003020u) != ioRegs.end())
        {
            return;
        }
        ioRegs.reserve(4096u);
        const uint32_t fixedKeys[] = {
            0x1000E000u, 0x1000E010u, 0x1000E020u,
            0x10003000u, 0x10003010u, 0x10003020u};
        for (uint32_t k : fixedKeys)
            (void)ioRegs[k];
        for (uint32_t k = 0x10008000u; k <= 0x10008080u; k += 0x10u)
            (void)ioRegs[k];
        for (uint32_t k = 0x10009000u; k <= 0x10009080u; k += 0x10u)
            (void)ioRegs[k];
        for (uint32_t k = 0x1000A000u; k <= 0x1000A080u; k += 0x10u)
            (void)ioRegs[k];
        for (uint32_t k = 0x10003800u; k <= 0x100039F0u; k += 0x10u)
            (void)ioRegs[k];
        for (uint32_t k = 0x10003C00u; k <= 0x10003CF0u; k += 0x10u)
            (void)ioRegs[k];
    }

    // Non-RAM access from the EE: VU memory / IO.
    inline void vif1SyncPhys(uint32_t physAddr)
    {
        if (!t_vif1IsKicker || vif1SyncExempt(physAddr))
            return;
        ps2Vif1WorkerSync((physAddr >= 0x11008000u && physAddr < 0x11010000u) ? 0u : physAddr);
    }

    // Reads: VU1 memory syncs here; IO reads sync inside readIORegister.
    inline void vif1SyncVuRead(uint32_t physAddr)
    {
        if (t_vif1IsKicker && physAddr - 0x11008000u < 0x8000u)
            ps2Vif1WorkerSync(0u);
    }
}

namespace
{

    inline uint64_t *gsRegPtr(GSRegisters &gs, uint32_t addr)
    {
        // Support both 64-bit base offsets and +4 dword aliases.
        uint32_t off = (addr - PS2_GS_PRIV_REG_BASE) & ~0x7u;
        switch (off)
        {
        case 0x0000:
            return &gs.pmode;
        case 0x0010:
            return &gs.smode1;
        case 0x0020:
            return &gs.smode2;
        case 0x0030:
            return &gs.srfsh;
        case 0x0040:
            return &gs.synch1;
        case 0x0050:
            return &gs.synch2;
        case 0x0060:
            return &gs.syncv;
        case 0x0070:
            return &gs.dispfb1;
        case 0x0080:
            return &gs.display1;
        case 0x0090:
            return &gs.dispfb2;
        case 0x00A0:
            return &gs.display2;
        case 0x00B0:
            return &gs.extbuf;
        case 0x00C0:
            return &gs.extdata;
        case 0x00D0:
            return &gs.extwrite;
        case 0x00E0:
            return &gs.bgcolor;
        // CSR (offset 0x1000) is intentionally not handled here: it is
        // std::atomic<uint64_t> and no longer converts to uint64_t*. Callers must
        // check for offset 0x1000 themselves and go through writeCsrHalf/
        // writeCsrFull/gs.csr.load() instead of gsRegPtr().
        case 0x1010:
            return &gs.imr;
        case 0x1040:
            return &gs.busdir;
        case 0x1080:
            return &gs.siglblid;
        default:
            return nullptr;
        }
    }

    constexpr uint32_t kGsCsrRegOffset = 0x1000u;

    // Atomically apply a 32-bit write to one half (off=0 low dword, off=4 high
    // dword) of the GS CSR register. Bits 0..1 of the low dword (SIGNAL/FINISH) are
    // write-one-to-clear; everything else is a plain merge. Uses compare_exchange
    // so the whole read-modify-write is a single atomic step -- this register is
    // also touched by the vsync worker (FIELD bit) and the GIF (SIGNAL/FINISH) on
    // other threads, so a load-then-store here would race with them.
    inline void writeCsrHalf(std::atomic<uint64_t> &csr, uint32_t off, uint32_t value)
    {
        constexpr uint32_t kW1cMask = 0x3u;
        uint64_t expected = csr.load();
        uint64_t desired;
        do
        {
            if (off == 0u)
            {
                uint32_t oldLow = static_cast<uint32_t>(expected & 0xFFFFFFFFull);
                uint32_t mergedLow = (oldLow & kW1cMask) | (value & ~kW1cMask);
                desired = (expected & 0xFFFFFFFF00000000ull) | static_cast<uint64_t>(mergedLow);
                desired &= ~static_cast<uint64_t>(value & kW1cMask);
            }
            else
            {
                uint64_t mask = 0xFFFFFFFFull << (off * 8u);
                desired = (expected & ~mask) | (static_cast<uint64_t>(value) << (off * 8u));
            }
        } while (!csr.compare_exchange_weak(expected, desired));
    }

    // Same as writeCsrHalf but for a full 64-bit CSR write (bits 0..1 are still
    // write-one-to-clear against the current value).
    inline void writeCsrFull(std::atomic<uint64_t> &csr, uint64_t value)
    {
        constexpr uint64_t kW1cMask = 0x3ull;
        uint64_t expected = csr.load();
        uint64_t desired;
        do
        {
            desired = (expected & kW1cMask) | (value & ~kW1cMask);
            desired &= ~(value & kW1cMask);
        } while (!csr.compare_exchange_weak(expected, desired));
    }

    constexpr std::array<uint32_t, 4> kEeTimerBases = {
        0x10000000u,
        0x10000800u,
        0x10001000u,
        0x10001800u,
    };
    constexpr uint32_t kEeTimerCountOffset = 0x00u;
    constexpr uint32_t kEeTimerModeOffset = 0x10u;
    constexpr uint32_t kEeTimerCompareOffset = 0x20u;
    constexpr uint32_t kEeTimerHoldOffset = 0x30u;
    constexpr uint32_t kEeTimerModeClksMask = 0x3u;
    constexpr uint32_t kEeTimerModeConfigMask = 0x3FFu;
    constexpr uint32_t kEeTimerModeStatusMask = 0xC00u;
    constexpr uint32_t kEeTimerModeZret = 1u << 6;
    constexpr uint32_t kEeTimerModeCue = 1u << 7;
    constexpr uint32_t kEeTimerModeCmpe = 1u << 8;
    constexpr uint32_t kEeTimerModeOvfe = 1u << 9;
    constexpr uint32_t kEeTimerModeEquf = 1u << 10;
    constexpr uint32_t kEeTimerModeOvff = 1u << 11;
    constexpr uint64_t kEeClockHz = 294912000ull;
    constexpr std::array<uint64_t, 4> kEeTimerClockHz = {
        147456000ull,
        9216000ull,
        576000ull,
        15734ull,
    };

    inline bool decodeEeTimerRegister(uint32_t address, size_t &timerIndex, uint32_t &offset)
    {
        for (size_t index = 0; index < kEeTimerBases.size(); ++index)
        {
            const uint32_t candidateOffset = address - kEeTimerBases[index];
            if (candidateOffset == kEeTimerCountOffset ||
                candidateOffset == kEeTimerModeOffset ||
                candidateOffset == kEeTimerCompareOffset ||
                (index < 2u && candidateOffset == kEeTimerHoldOffset))
            {
                timerIndex = index;
                offset = candidateOffset;
                return true;
            }
        }
        return false;
    }

    constexpr uint64_t ticksUntilMatch(uint32_t count, uint32_t target)
    {
        const uint32_t distance = (target - count) & 0xFFFFu;
        return distance == 0u ? 0x10000ull : static_cast<uint64_t>(distance);
    }

    struct DmaTagView
    {
        uint16_t qwc = 0;
        uint8_t id = 0;
        bool irq = false;
        uint32_t addr = 0;
        uint32_t upper = 0;
    };

    inline DmaTagView decodeDmaTag(uint64_t tag)
    {
        DmaTagView out{};
        out.qwc = static_cast<uint16_t>(tag & 0xFFFFu);
        out.id = static_cast<uint8_t>((tag >> 28u) & 0x7u);
        out.irq = ((tag >> 31u) & 0x1ull) != 0ull;
        out.addr = static_cast<uint32_t>((tag >> 32u) & 0x7FFFFFFFu);
        out.upper = static_cast<uint32_t>((tag >> 16u) & 0xFFFFu);
        return out;
    }

    inline uint32_t gifTagNloop(uint64_t tagLo)
    {
        return static_cast<uint32_t>(tagLo & 0x7FFFu);
    }

    inline uint8_t gifTagFlg(uint64_t tagLo)
    {
        return static_cast<uint8_t>((tagLo >> 58u) & 0x3u);
    }

    inline uint32_t gifTagNreg(uint64_t tagLo)
    {
        uint32_t nreg = static_cast<uint32_t>((tagLo >> 60u) & 0xFu);
        return nreg == 0u ? 16u : nreg;
    }

}

// Helpers for GS VRAM addressing (PSMCT32 path).
static inline uint32_t gs_vram_offset(uint32_t basePage, uint32_t x, uint32_t y, uint32_t fbw)
{
    // basePage is in 2048-byte units; fbw is in blocks of 64 pixels.
    uint32_t strideBytes = fbw * 64 * 4;
    return basePage * 2048 + y * strideBytes + x * 4;
}

PS2Memory::PS2Memory()
    : m_rdram(nullptr), m_scratchpad(nullptr), iop_ram(nullptr), m_seenGifCopy(false), m_gsVRAM(nullptr)
{
    ps2SetScratchpadHostPtr(nullptr);
}

PS2Memory::~PS2Memory()
{
    vif1AsyncQuiesceForMemory(this);

    if (m_rdram)
    {
        delete[] m_rdram;
        m_rdram = nullptr;
    }

    if (m_scratchpad)
    {
        ps2SetScratchpadHostPtr(nullptr);
        delete[] m_scratchpad;
        m_scratchpad = nullptr;
    }

    if (m_gsVRAM)
    {
        delete[] m_gsVRAM;
        m_gsVRAM = nullptr;
    }

    if (m_vu1Code)
    {
        delete[] m_vu1Code;
        m_vu1Code = nullptr;
    }
    if (m_vu1Data)
    {
        delete[] m_vu1Data;
        m_vu1Data = nullptr;
    }
    if (m_vu0Code)
    {
        delete[] m_vu0Code;
        m_vu0Code = nullptr;
    }
    if (m_vu0Data)
    {
        delete[] m_vu0Data;
        m_vu0Data = nullptr;
    }

    if (iop_ram)
    {
        delete[] iop_ram;
        iop_ram = nullptr;
    }
}

bool PS2Memory::initialize(size_t ramSize)
{
    vif1AsyncQuiesceForMemory(this);

    auto cleanup = [this]()
    {
        delete[] m_rdram;
        delete[] m_scratchpad;
        delete[] iop_ram;
        delete[] m_gsVRAM;
        delete[] m_vu0Code;
        delete[] m_vu0Data;
        delete[] m_vu1Code;
        delete[] m_vu1Data;
        m_rdram = nullptr;
        m_scratchpad = nullptr;
        ps2SetScratchpadHostPtr(nullptr);
        iop_ram = nullptr;
        m_gsVRAM = nullptr;
        m_vu0Code = nullptr;
        m_vu0Data = nullptr;
        m_vu1Code = nullptr;
        m_vu1Data = nullptr;
    };

    cleanup();
    m_seenGifCopy = false;
    m_dmaStartCount.store(0, std::memory_order_relaxed);
    m_gifCopyCount.store(0, std::memory_order_relaxed);
    m_gsWriteCount.store(0, std::memory_order_relaxed);
    m_vifWriteCount.store(0, std::memory_order_relaxed);
    {
        std::lock_guard<std::mutex> lock(m_completedDmacMutex);
        m_completedDmacCauses.clear();
        m_hasCompletedDmacCauses.store(false, std::memory_order_release);
    }
    m_codeRegions.clear();
    m_path3Masked = false;
    m_gifStatPath3Reads = 0u;
    m_path3MaskedFifo.clear();
    m_vif1PendingPath2ImageQwc = 0u;
    m_vif1PendingPath2DirectHl = false;
    resetEeTimers();

    try
    {
        // Allocate main RAM (+16-byte safety tail guard)
        m_rdram = new uint8_t[ramSize + 16u];
        std::memset(m_rdram, 0, ramSize + 16u);

        // Allocate scratchpad
        m_scratchpad = new uint8_t[PS2_SCRATCHPAD_SIZE];
        std::memset(m_scratchpad, 0, PS2_SCRATCHPAD_SIZE);
        ps2SetScratchpadHostPtr(m_scratchpad);

        // Initialize EE TLB entries (R5900 has 48 entries).
        m_tlbEntries.assign(48, TLBEntry{0, 0, 0, false});

        // Allocate IOP RAM
        iop_ram = new uint8_t[2 * 1024 * 1024]; // 2MB

        // Initialize IOP RAM with zeros
        std::memset(iop_ram, 0, 2 * 1024 * 1024);

        // Initialize I/O registers
        m_ioRegisters.clear();

        // Initialize GS registers
        memset(&gs_regs, 0, sizeof(gs_regs));
        // memset zero-fills std::atomic<uint64_t>::csr's bytes, which is not itself
        // a guaranteed-valid atomic store; make the zero-initialization explicit.
        gs_regs.csr.store(0);
        gs_regs.dispfb1 = (0ULL << 0) | (10ULL << 9) | (0ULL << 15) | (0ULL << 32) | (0ULL << 43);
        gs_regs.display1 = (0ULL << 0) | (0ULL << 12) | (0ULL << 23) | (0ULL << 27) | (639ULL << 32) | (447ULL << 44);
        gs_regs.dispfb2 = gs_regs.dispfb1;
        gs_regs.display2 = gs_regs.display1;

        // Allocate GS VRAM (4MB)
        m_gsVRAM = new uint8_t[PS2_GS_VRAM_SIZE];
        std::memset(m_gsVRAM, 0, PS2_GS_VRAM_SIZE);

        m_vu0Code = new uint8_t[PS2_VU0_CODE_SIZE];
        m_vu0Data = new uint8_t[PS2_VU0_DATA_SIZE];
        std::memset(m_vu0Code, 0, PS2_VU0_CODE_SIZE);
        std::memset(m_vu0Data, 0, PS2_VU0_DATA_SIZE);

        m_vu1Code = new uint8_t[PS2_VU1_CODE_SIZE];
        m_vu1Data = new uint8_t[PS2_VU1_DATA_SIZE];
        std::memset(m_vu1Code, 0, PS2_VU1_CODE_SIZE);
        std::memset(m_vu1Data, 0, PS2_VU1_DATA_SIZE);
        markVU0CodeModified();
        markVU1CodeModified();

        // Initialize VIF registers
        memset(&vif0_regs, 0, sizeof(vif0_regs));
        memset(&vif1_regs, 0, sizeof(vif1_regs));

        // Initialize DMA registers
        memset(dma_regs, 0, sizeof(dma_regs));

        return true;
    }
    catch (const std::exception &e)
    {
        std::cerr << "Error initializing PS2 memory: " << e.what() << std::endl;
        cleanup();
        return false;
    }
}

namespace
{
    std::atomic<bool> g_gifFqcDirty{false};
}

void PS2Memory::resetEeTimers() noexcept
{
    m_eeTimers = {};
    g_gifFqcDirty.store(true, std::memory_order_release);
}

uint32_t PS2Memory::advanceEeTimers(uint64_t eeCycles) noexcept
{
    if (eeCycles == 0u)
    {
        return 0u;
    }

    // Do not touch m_ioRegisters[GIF_STAT] while the async VIF1 worker may be updating it
    // from a PATH3 transfer inside INTC_VIF1; defer until the worker is idle.
    if (g_gifFqcDirty.load(std::memory_order_acquire) &&
        !vif1Async().busy.load(std::memory_order_acquire))
    {
        g_gifFqcDirty.store(false, std::memory_order_release);
        constexpr uint32_t kGifStat = 0x10003020u;
        constexpr uint32_t kGifFqcMask = 0x1F000000u;
        auto gifStatIt = m_ioRegisters.find(kGifStat);
        if (gifStatIt != m_ioRegisters.end())
            gifStatIt->second &= ~kGifFqcMask;
    }

    uint32_t interruptMask = 0u;
    for (size_t index = 0; index < m_eeTimers.size(); ++index)
    {
        EeTimer &timer = m_eeTimers[index];
        if ((timer.mode & kEeTimerModeCue) == 0u)
        {
            continue;
        }

        const uint64_t clockHz = kEeTimerClockHz[timer.mode & kEeTimerModeClksMask];
        uint64_t wholeSeconds = 0u;
        uint64_t remainingCycles = eeCycles;
        if (eeCycles >= kEeClockHz)
        {
            wholeSeconds = eeCycles / kEeClockHz;
            remainingCycles = eeCycles % kEeClockHz;
        }
        const uint64_t scaled = remainingCycles * clockHz + timer.clockRemainder;
        const uint64_t ticks = wholeSeconds * clockHz + scaled / kEeClockHz;
        timer.clockRemainder = scaled % kEeClockHz;
        if (ticks == 0u)
        {
            continue;
        }

        const uint32_t oldCount = timer.count & 0xFFFFu;
        const uint32_t compare = timer.compare & 0xFFFFu;
        const uint64_t compareDistance = ticksUntilMatch(oldCount, compare);
        const uint64_t overflowDistance = 0x10000ull - oldCount;
        const bool zeroReturn = (timer.mode & kEeTimerModeZret) != 0u;
        const bool compareReached = ticks >= compareDistance;
        bool overflowReached = false;

        if (zeroReturn)
        {
            overflowReached = ticks >= overflowDistance && overflowDistance <= compareDistance;
            if (compareReached)
            {
                const uint64_t remaining = ticks - compareDistance;
                timer.count = compare == 0u
                                  ? static_cast<uint32_t>(remaining & 0xFFFFu)
                                  : static_cast<uint32_t>(remaining % compare);
            }
            else
            {
                timer.count = static_cast<uint32_t>((oldCount + ticks) & 0xFFFFu);
            }
        }
        else
        {
            overflowReached = ticks >= overflowDistance;
            timer.count = static_cast<uint32_t>((oldCount + ticks) & 0xFFFFu);
        }

        if (compareReached && (timer.mode & kEeTimerModeCmpe) != 0u && (timer.mode & kEeTimerModeEquf) == 0u)
        {
            timer.mode |= kEeTimerModeEquf;
            interruptMask |= 1u << index;
        }
        if (overflowReached && (timer.mode & kEeTimerModeOvfe) != 0u && (timer.mode & kEeTimerModeOvff) == 0u)
        {
            timer.mode |= kEeTimerModeOvff;
            interruptMask |= 1u << index;
        }
    }
    return interruptMask;
}

uint64_t PS2Memory::cyclesUntilNextEeTimerInterrupt() const noexcept
{
    uint64_t nearest = std::numeric_limits<uint64_t>::max();
    for (const EeTimer &timer : m_eeTimers)
    {
        if ((timer.mode & kEeTimerModeCue) == 0u)
        {
            continue;
        }

        const uint32_t count = timer.count & 0xFFFFu;
        const uint32_t compare = timer.compare & 0xFFFFu;
        const uint64_t compareDistance = ticksUntilMatch(count, compare);
        const uint64_t overflowDistance = 0x10000ull - count;
        uint64_t eventTicks = std::numeric_limits<uint64_t>::max();

        if ((timer.mode & kEeTimerModeCmpe) != 0u &&
            (timer.mode & kEeTimerModeEquf) == 0u)
        {
            eventTicks = compareDistance;
        }
        const bool overflowCanOccur = (timer.mode & kEeTimerModeZret) == 0u ||
                                      overflowDistance <= compareDistance;
        if (overflowCanOccur &&
            (timer.mode & kEeTimerModeOvfe) != 0u &&
            (timer.mode & kEeTimerModeOvff) == 0u)
        {
            eventTicks = std::min(eventTicks, overflowDistance);
        }
        if (eventTicks == std::numeric_limits<uint64_t>::max())
        {
            continue;
        }

        const uint64_t clockHz = kEeTimerClockHz[timer.mode & kEeTimerModeClksMask];
        const uint64_t numerator = eventTicks * kEeClockHz - timer.clockRemainder;
        const uint64_t cycles = (numerator + clockHz - 1u) / clockHz;
        nearest = std::min(nearest, std::max<uint64_t>(1u, cycles));
    }
    return nearest;
}

bool PS2Memory::isScratchpad(uint32_t address) const
{
    return ps2IsScratchpadAddress(address);
}

uint8_t *PS2Memory::mapVuMemory(uint32_t physAddr, uint32_t size, uint32_t &offset, uint32_t &limit)
{
    return const_cast<uint8_t *>(static_cast<const PS2Memory *>(this)->mapVuMemory(physAddr, size, offset, limit));
}

const uint8_t *PS2Memory::mapVuMemory(uint32_t physAddr, uint32_t size, uint32_t &offset, uint32_t &limit) const
{
    auto mapRange = [&](uint32_t base, uint32_t rangeSize, const uint8_t *ptr) -> const uint8_t *
    {
        if (!ptr || physAddr < base)
        {
            return nullptr;
        }
        const uint32_t local = physAddr - base;
        if (local >= rangeSize || size > (rangeSize - local))
        {
            return nullptr;
        }
        offset = local;
        limit = rangeSize;
        return ptr;
    };

    if (const uint8_t *ptr = mapRange(PS2_VU0_CODE_BASE, PS2_VU0_CODE_SIZE, m_vu0Code))
    {
        return ptr;
    }
    if (const uint8_t *ptr = mapRange(PS2_VU0_DATA_BASE, PS2_VU0_DATA_SIZE, m_vu0Data))
    {
        return ptr;
    }
    if (const uint8_t *ptr = mapRange(PS2_VU1_CODE_BASE, PS2_VU1_CODE_SIZE, m_vu1Code))
    {
        return ptr;
    }
    return mapRange(PS2_VU1_DATA_BASE, PS2_VU1_DATA_SIZE, m_vu1Data);
}

uint32_t PS2Memory::translateAddress(uint32_t virtualAddress)
{
    if (isScratchpad(virtualAddress))
    {
        return ps2ScratchpadOffset(virtualAddress);
    }

    // EE uncached aliases of main RAM (per PS2 memory map):
    //   0x20000000-0x3FFFFFFF -> 32MB mirror of RDRAM
    // This includes the accelerated window rooted at 0x30100000.
    if (Ps2IsUncachedRamMirrorAddress(virtualAddress))
    {
        return virtualAddress & PS2_RAM_MASK;
    }

    // KSEG0/KSEG1 direct-mapped window.
    if (Ps2IsKseg01Address(virtualAddress))
    {
        return Ps2DirectMappedPhysicalAddress(virtualAddress);
    }

    // In this runtime, low segments are treated as physical-style addresses already.
    if (virtualAddress < 0x80000000)
    {
        return virtualAddress;
    }

    // KSEG2/KSEG3 are TLB mapped.
    if (Ps2IsKseg23Address(virtualAddress))
    {
        for (const auto &entry : m_tlbEntries)
        {
            if (entry.valid)
            {
                // PageMask uses bits [24:13]. Build an address-level mask (plus 4KB base page bits).
                const uint32_t mask = entry.mask & 0x01FFE000u;
                const uint32_t compareMask = ~(mask | 0xFFFu);
                if ((virtualAddress & compareMask) == (entry.vpn & compareMask))
                {
                    // TLB hit
                    const uint32_t pageOffsetMask = mask | 0xFFFu;
                    const uint32_t physBase = entry.pfn << 12;
                    return physBase | (virtualAddress & pageOffsetMask);
                }
            }
        }
        throw std::runtime_error("TLB miss for address: 0x" + std::to_string(virtualAddress));
    }

    return virtualAddress;
}

bool PS2Memory::tlbRead(uint32_t index, uint32_t &vpn, uint32_t &pfn, uint32_t &mask, bool &valid) const
{
    if (index >= m_tlbEntries.size())
    {
        return false;
    }

    const TLBEntry &entry = m_tlbEntries[index];
    vpn = entry.vpn;
    pfn = entry.pfn;
    mask = entry.mask;
    valid = entry.valid;
    return true;
}

bool PS2Memory::tlbWrite(uint32_t index, uint32_t vpn, uint32_t pfn, uint32_t mask, bool valid)
{
    if (index >= m_tlbEntries.size())
    {
        return false;
    }

    TLBEntry &entry = m_tlbEntries[index];
    entry.vpn = vpn & 0xFFFFF000u;
    entry.pfn = pfn & 0x000FFFFFu;
    entry.mask = mask & 0x01FFE000u;
    entry.valid = valid;
    return true;
}

int32_t PS2Memory::tlbProbe(uint32_t vpn) const
{
    const uint32_t normalizedVpn = vpn & 0xFFFFF000u;
    for (uint32_t i = 0; i < static_cast<uint32_t>(m_tlbEntries.size()); ++i)
    {
        const TLBEntry &entry = m_tlbEntries[i];
        if (!entry.valid)
        {
            continue;
        }

        const uint32_t mask = entry.mask & 0x01FFE000u;
        const uint32_t compareMask = ~(mask | 0xFFFu);
        if ((normalizedVpn & compareMask) == (entry.vpn & compareMask))
        {
            return static_cast<int32_t>(i);
        }
    }

    return -1;
}

uint8_t PS2Memory::read8(uint32_t address)
{
    const bool scratch = isScratchpad(address);
    uint32_t physAddr = translateAddress(address);

    if (scratch)
    {
        return m_scratchpad[physAddr];
    }
    if (physAddr < PS2_RAM_SIZE)
    {
        return m_rdram[physAddr];
    }
    vif1SyncVuRead(physAddr);
    uint32_t vuOffset = 0;
    uint32_t vuLimit = 0;
    if (const uint8_t *vuMem = mapVuMemory(physAddr, sizeof(uint8_t), vuOffset, vuLimit))
    {
        (void)vuLimit;
        return vuMem[vuOffset];
    }
    else if (isIoRegister(physAddr))
    {
        uint32_t regAddr = physAddr & ~0x3;
        uint32_t value = readIORegister(regAddr);
        uint32_t shift = (physAddr & 3) * 8;
        return static_cast<uint8_t>((value >> shift) & 0xFF);
    }

    return 0;
}

uint16_t PS2Memory::read16(uint32_t address)
{
    if (address & 1)
    {
        throw std::runtime_error("Unaligned 16-bit read at address: 0x" + std::to_string(address));
    }

    const bool scratch = isScratchpad(address);
    uint32_t physAddr = translateAddress(address);

    if (scratch)
    {
        return loadScalar<uint16_t>(m_scratchpad, physAddr, PS2_SCRATCHPAD_SIZE, "read16 scratchpad", address);
    }
    if (physAddr < PS2_RAM_SIZE)
    {
        return loadScalar<uint16_t>(m_rdram, physAddr, PS2_RAM_SIZE, "read16 rdram", address);
    }
    vif1SyncVuRead(physAddr);
    uint32_t vuOffset = 0;
    uint32_t vuLimit = 0;
    if (const uint8_t *vuMem = mapVuMemory(physAddr, sizeof(uint16_t), vuOffset, vuLimit))
    {
        return loadScalar<uint16_t>(vuMem, vuOffset, vuLimit, "read16 vu", address);
    }
    else if (isIoRegister(physAddr))
    {
        uint32_t regAddr = physAddr & ~0x3;
        uint32_t value = readIORegister(regAddr);
        uint32_t shift = (physAddr & 2) * 8;
        return static_cast<uint16_t>((value >> shift) & 0xFFFF);
    }

    return 0;
}

uint32_t PS2Memory::read32(uint32_t address)
{
    if (address & 3)
    {
        throw std::runtime_error("Unaligned 32-bit read at address: 0x" + std::to_string(address));
    }

    if (isGsPrivReg(address))
    {
        ps2Vif1WorkerSync(1u);
        uint32_t off = address & 7;
        const uint32_t regOff = (address - PS2_GS_PRIV_REG_BASE) & ~0x7u;
        if (regOff == kGsCsrRegOffset)
        {
            uint64_t val = gs_regs.csr.load();
            return (uint32_t)(val >> (off * 8));
        }
        uint64_t *reg = gsRegPtr(gs_regs, address);
        if (!reg)
            return 0;
        uint64_t val = *reg;
        return (uint32_t)(val >> (off * 8));
    }

    const bool scratch = isScratchpad(address);
    uint32_t physAddr = translateAddress(address);

    if (scratch)
    {
        return loadScalar<uint32_t>(m_scratchpad, physAddr, PS2_SCRATCHPAD_SIZE, "read32 scratchpad", address);
    }
    if (physAddr < PS2_RAM_SIZE)
    {
        return loadScalar<uint32_t>(m_rdram, physAddr, PS2_RAM_SIZE, "read32 rdram", address);
    }
    vif1SyncVuRead(physAddr);
    uint32_t vuOffset = 0;
    uint32_t vuLimit = 0;
    if (const uint8_t *vuMem = mapVuMemory(physAddr, sizeof(uint32_t), vuOffset, vuLimit))
    {
        return loadScalar<uint32_t>(vuMem, vuOffset, vuLimit, "read32 vu", address);
    }
    else if (isIoRegister(physAddr))
    {
        return readIORegister(physAddr);
    }

    return 0;
}

uint64_t PS2Memory::read64(uint32_t address)
{
    if (address & 7)
    {
        throw std::runtime_error("Unaligned 64-bit read at address: 0x" + std::to_string(address));
    }

    if (isGsPrivReg(address))
    {
        ps2Vif1WorkerSync(1u);
        const uint32_t regOff = (address - PS2_GS_PRIV_REG_BASE) & ~0x7u;
        if (regOff == kGsCsrRegOffset)
        {
            return gs_regs.csr.load();
        }
        uint64_t *reg = gsRegPtr(gs_regs, address);
        return reg ? *reg : 0;
    }

    const bool scratch = isScratchpad(address);
    uint32_t physAddr = translateAddress(address);

    if (scratch)
    {
        return loadScalar<uint64_t>(m_scratchpad, physAddr, PS2_SCRATCHPAD_SIZE, "read64 scratchpad", address);
    }
    if (physAddr < PS2_RAM_SIZE)
    {
        return loadScalar<uint64_t>(m_rdram, physAddr, PS2_RAM_SIZE, "read64 rdram", address);
    }
    vif1SyncVuRead(physAddr);
    uint32_t vuOffset = 0;
    uint32_t vuLimit = 0;
    if (const uint8_t *vuMem = mapVuMemory(physAddr, sizeof(uint64_t), vuOffset, vuLimit))
    {
        return loadScalar<uint64_t>(vuMem, vuOffset, vuLimit, "read64 vu", address);
    }

    // 64-bit IO read: compose from the two adjacent 32-bit IO register slots
    // to avoid any side-effects from read32 handlers.
    if (isIoRegister(address))
    {
        ps2Vif1WorkerSync(address | 1u);
        uint32_t lo = m_ioRegisters.count(address) ? m_ioRegisters[address] : 0u;
        uint32_t hi = m_ioRegisters.count(address + 4) ? m_ioRegisters[address + 4] : 0u;
        return static_cast<uint64_t>(lo) | (static_cast<uint64_t>(hi) << 32);
    }
    return (uint64_t)read32(address) | ((uint64_t)read32(address + 4) << 32);
}

__m128i PS2Memory::read128(uint32_t address)
{
    if (address & 15)
    {
        throw std::runtime_error("Unaligned 128-bit read at address: 0x" + std::to_string(address));
    }

    const bool scratch = isScratchpad(address);
    uint32_t physAddr = translateAddress(address);

    if (scratch)
    {
        inRange(physAddr, sizeof(__m128i), PS2_SCRATCHPAD_SIZE, "read128 scratchpad", address);
        return _mm_loadu_si128(reinterpret_cast<__m128i *>(&m_scratchpad[physAddr]));
    }
    if (physAddr < PS2_RAM_SIZE)
    {
        inRange(physAddr, sizeof(__m128i), PS2_RAM_SIZE, "read128 rdram", address);
        return _mm_loadu_si128(reinterpret_cast<__m128i *>(&m_rdram[physAddr]));
    }
    vif1SyncVuRead(physAddr);
    uint32_t vuOffset = 0;
    uint32_t vuLimit = 0;
    if (const uint8_t *vuMem = mapVuMemory(physAddr, sizeof(__m128i), vuOffset, vuLimit))
    {
        inRange(vuOffset, sizeof(__m128i), vuLimit, "read128 vu", address);
        return _mm_loadu_si128(reinterpret_cast<const __m128i *>(vuMem + vuOffset));
    }

    // 128-bit reads are primarily for quad-word loads in the EE, which are only valid for RAM areas
    // Return zeroes for unsupported areas
    return _mm_setzero_si128();
}

void PS2Memory::write8(uint32_t address, uint8_t value)
{
    const bool scratch = isScratchpad(address);
    uint32_t physAddr = translateAddress(address);

    if (scratch)
    {
        m_scratchpad[physAddr] = value;
    }
    else if (physAddr < PS2_RAM_SIZE)
    {
        m_rdram[physAddr] = value;
    }
    else
    {
        vif1SyncPhys(physAddr);
        uint32_t vuOffset = 0;
        uint32_t vuLimit = 0;
        if (uint8_t *vuMem = mapVuMemory(physAddr, sizeof(uint8_t), vuOffset, vuLimit))
        {
            (void)vuLimit;
            vuMem[vuOffset] = value;
            if (vuMem == m_vu0Code)
                markVU0CodeModified();
            else if (vuMem == m_vu1Code)
                markVU1CodeModified();
            return;
        }
    }
    if (isIoRegister(physAddr))
    {
        // IO registers - handle byte writes by modifying the appropriate byte in the word.
        // Always sync before sub-word IO RMW so m_ioRegisters[regAddr] never inserts concurrently.
        ps2Vif1WorkerSync(physAddr);
        uint32_t regAddr = physAddr & ~0x3;
        uint32_t shift = (physAddr & 3) * 8;
        uint32_t mask = ~(0xFF << shift);
        uint32_t newValue = (m_ioRegisters[regAddr] & mask) | ((uint32_t)value << shift);
        writeIORegister(regAddr, newValue);
    }
}

void PS2Memory::write16(uint32_t address, uint16_t value)
{
    if (address & 1)
    {
        throw std::runtime_error("Unaligned 16-bit write at address: 0x" + std::to_string(address));
    }

    const bool scratch = isScratchpad(address);
    uint32_t physAddr = translateAddress(address);

    if (scratch)
    {
        storeScalar<uint16_t>(m_scratchpad, physAddr, PS2_SCRATCHPAD_SIZE, value, "write16 scratchpad", address);
    }
    else if (physAddr < PS2_RAM_SIZE)
    {
        storeScalar<uint16_t>(m_rdram, physAddr, PS2_RAM_SIZE, value, "write16 rdram", address);
    }
    else
    {
        vif1SyncPhys(physAddr);
        uint32_t vuOffset = 0;
        uint32_t vuLimit = 0;
        if (uint8_t *vuMem = mapVuMemory(physAddr, sizeof(uint16_t), vuOffset, vuLimit))
        {
            storeScalar<uint16_t>(vuMem, vuOffset, vuLimit, value, "write16 vu", address);
            if (vuMem == m_vu0Code)
                markVU0CodeModified();
            else if (vuMem == m_vu1Code)
                markVU1CodeModified();
            return;
        }
    }
    if (isIoRegister(physAddr))
    {
        ps2Vif1WorkerSync(physAddr);
        uint32_t regAddr = physAddr & ~0x3;
        uint32_t shift = (physAddr & 2) * 8;
        uint32_t mask = ~(0xFFFF << shift);
        uint32_t newValue = (m_ioRegisters[regAddr] & mask) | ((uint32_t)value << shift);
        writeIORegister(regAddr, newValue);
    }
}

void PS2Memory::write32(uint32_t address, uint32_t value)
{
    if (address & 3)
    {
        throw std::runtime_error("Unaligned 32-bit write at address: 0x" + std::to_string(address));
    }

    if (isGsPrivReg(address))
    {
        ps2Vif1WorkerSync(1u);
        uint32_t off = address & 7;
        const uint32_t regOff = (address - PS2_GS_PRIV_REG_BASE) & ~0x7u;
        if (regOff == kGsCsrRegOffset)
        {
            // CSR: bits 0..1 of the low dword are write-one-to-clear status bits.
            // Done as a single atomic RMW -- see writeCsrHalf's comment.
            writeCsrHalf(gs_regs.csr, off, value);
        }
        else if (uint64_t *reg = gsRegPtr(gs_regs, address))
        {
            uint64_t mask = 0xFFFFFFFFULL << (off * 8);
            uint64_t newVal = (*reg & ~mask) | ((uint64_t)value << (off * 8));
            *reg = newVal;
            if (regOff == 0x0070u && off == 0u)
                msae_perf::onFrameSwap();
        }
        return;
    }

    const bool scratch = isScratchpad(address);
    uint32_t physAddr = translateAddress(address);

    if (scratch)
    {
        storeScalar<uint32_t>(m_scratchpad, physAddr, PS2_SCRATCHPAD_SIZE, value, "write32 scratchpad", address);
    }
    else if (physAddr < PS2_RAM_SIZE)
    {
        // Check if this might be code modification
        if (hasCodeOverlap(m_codeRegions, address, 4))
            markModified(address, 4);

        storeScalar<uint32_t>(m_rdram, physAddr, PS2_RAM_SIZE, value, "write32 rdram", address);
    }
    else
    {
        vif1SyncPhys(physAddr);
        uint32_t vuOffset = 0;
        uint32_t vuLimit = 0;
        if (uint8_t *vuMem = mapVuMemory(physAddr, sizeof(uint32_t), vuOffset, vuLimit))
        {
            storeScalar<uint32_t>(vuMem, vuOffset, vuLimit, value, "write32 vu", address);
            if (vuMem == m_vu0Code)
                markVU0CodeModified();
            else if (vuMem == m_vu1Code)
                markVU1CodeModified();
            return;
        }
    }
    if (isIoRegister(physAddr))
    {
        writeIORegister(physAddr, value);
    }
}

void PS2Memory::write64(uint32_t address, uint64_t value)
{
    if (address & 7)
    {
        throw std::runtime_error("Unaligned 64-bit write at address: 0x" + std::to_string(address));
    }

    if (isGsPrivReg(address))
    {
        ps2Vif1WorkerSync(1u);
        const uint32_t regOff = (address - PS2_GS_PRIV_REG_BASE) & ~0x7u;
        if (regOff == kGsCsrRegOffset)
        {
            // CSR: bits 0..1 are write-one-to-clear status bits. Done as a single
            // atomic RMW -- see writeCsrFull's comment.
            writeCsrFull(gs_regs.csr, value);
        }
        else if (uint64_t *reg = gsRegPtr(gs_regs, address))
        {
            *reg = value;
            if (regOff == 0x0070u)
                msae_perf::onFrameSwap();
        }
        return;
    }

    const bool scratch = isScratchpad(address);
    uint32_t physAddr = translateAddress(address);

    if (scratch)
    {
        storeScalar<uint64_t>(m_scratchpad, physAddr, PS2_SCRATCHPAD_SIZE, value, "write64 scratchpad", address);
    }
    else if (physAddr < PS2_RAM_SIZE)
    {
        if (hasCodeOverlap(m_codeRegions, address, 8))
            markModified(address, 8);
        storeScalar<uint64_t>(m_rdram, physAddr, PS2_RAM_SIZE, value, "write64 rdram", address);
    }
    else
    {
        vif1SyncPhys(physAddr);
        uint32_t vuOffset = 0;
        uint32_t vuLimit = 0;
        if (uint8_t *vuMem = mapVuMemory(physAddr, sizeof(uint64_t), vuOffset, vuLimit))
        {
            storeScalar<uint64_t>(vuMem, vuOffset, vuLimit, value, "write64 vu", address);
            if (vuMem == m_vu0Code)
                markVU0CodeModified();
            else if (vuMem == m_vu1Code)
                markVU1CodeModified();
            return;
        }
    }
    if (isIoRegister(physAddr))
    {
        write32(address, (uint32_t)value);
        write32(address + 4, (uint32_t)(value >> 32));
    }
}

void PS2Memory::write128(uint32_t address, __m128i value)
{
    if (address & 15)
    {
        throw std::runtime_error("Unaligned 128-bit write at address: 0x" + std::to_string(address));
    }

    const bool scratch = isScratchpad(address);
    uint32_t physAddr = translateAddress(address);

    if (!scratch && physAddr == 0x10004000u) // VIF0_FIFO
    {
        alignas(16) uint8_t fifoData[16];
        _mm_storeu_si128(reinterpret_cast<__m128i *>(fifoData), value);
        processVIF0Data(fifoData, sizeof(fifoData));
        return;
    }
    if (!scratch && physAddr == 0x10005000u) // VIF1_FIFO
    {
        vif1SyncPhys(physAddr);
        alignas(16) uint8_t fifoData[16];
        _mm_storeu_si128(reinterpret_cast<__m128i *>(fifoData), value);
        processVIF1Data(fifoData, sizeof(fifoData));
        return;
    }

    if (scratch)
    {
        inRange(physAddr, sizeof(__m128i), PS2_SCRATCHPAD_SIZE, "write128 scratchpad", address);
        _mm_storeu_si128(reinterpret_cast<__m128i *>(&m_scratchpad[physAddr]), value);
    }
    else if (physAddr < PS2_RAM_SIZE)
    {
        if (hasCodeOverlap(m_codeRegions, address, 16))
            markModified(address, 16);
        inRange(physAddr, sizeof(__m128i), PS2_RAM_SIZE, "write128 rdram", address);
        _mm_storeu_si128(reinterpret_cast<__m128i *>(&m_rdram[physAddr]), value);
    }
    else
    {
        vif1SyncPhys(physAddr);
        uint32_t vuOffset = 0;
        uint32_t vuLimit = 0;
        if (uint8_t *vuMem = mapVuMemory(physAddr, sizeof(__m128i), vuOffset, vuLimit))
        {
            inRange(vuOffset, sizeof(__m128i), vuLimit, "write128 vu", address);
            _mm_storeu_si128(reinterpret_cast<__m128i *>(vuMem + vuOffset), value);
            if (vuMem == m_vu0Code)
                markVU0CodeModified();
            else if (vuMem == m_vu1Code)
                markVU1CodeModified();
            return;
        }
    }
    if (isIoRegister(physAddr))
    {
        // Non-RAM 128-bit stores are modeled as two 64-bit stores.
        uint64_t lo = _mm_extract_epi64(value, 0);
        uint64_t hi = _mm_extract_epi64(value, 1);

        write64(address, lo);
        write64(address + 8, hi);
    }
}

bool PS2Memory::writeIORegister(uint32_t address, uint32_t value)
{
    size_t timerIndex = 0u;
    uint32_t timerOffset = 0u;
    if (!decodeEeTimerRegister(address, timerIndex, timerOffset))
        vif1SyncPhys(address);
    else
    {
        EeTimer &timer = m_eeTimers[timerIndex];
        switch (timerOffset)
        {
        case kEeTimerCountOffset:
            timer.count = value & 0xFFFFu;
            timer.clockRemainder = 0u;
            break;
        case kEeTimerModeOffset:
        {
            const uint32_t previousMode = timer.mode;
            const uint32_t status = (previousMode & kEeTimerModeStatusMask) & ~(value & kEeTimerModeStatusMask);
            timer.mode = (value & kEeTimerModeConfigMask) | status;
            if (((previousMode ^ timer.mode) & (kEeTimerModeClksMask | kEeTimerModeCue)) != 0u)
            {
                timer.clockRemainder = 0u;
            }
            break;
        }
        case kEeTimerCompareOffset:
            timer.compare = value & 0xFFFFu;
            break;
        case kEeTimerHoldOffset:
            timer.hold = value & 0xFFFFu;
            break;
        default:
            return false;
        }
        return true;
    }

    if (isGsPrivReg(address))
    {
        // NB: unreachable from write8/16/32/64 today since those all funnel IO
        // register writes through addresses in PS2_IO_BASE's range, which is
        // disjoint from PS2_GS_PRIV_REG_BASE; kept correct for direct callers.
        m_ioRegisters[address] = value;
        const uint32_t off = address & 7u;
        const uint32_t regOff = (address - PS2_GS_PRIV_REG_BASE) & ~0x7u;
        if (regOff == kGsCsrRegOffset)
        {
            writeCsrHalf(gs_regs.csr, off, value);
        }
        else if (uint64_t *reg = gsRegPtr(gs_regs, address))
        {
            const uint64_t mask = 0xFFFFFFFFull << (off * 8u);
            *reg = (*reg & ~mask) | (static_cast<uint64_t>(value) << (off * 8u));
        }
        m_gsWriteCount.fetch_add(1, std::memory_order_relaxed);
        return true;
    }

    if (address >= 0x10002000 && address <= 0x10002030)
    {
        if (address == 0x10002010)
        {
            m_ioRegisters[address] = value & ~(1u << 31);
            if (value & (1u << 30))
            {
                m_ioRegisters[0x10002000] = 0;
                m_ioRegisters[0x10002020] = 0;
                m_ioRegisters[0x10002030] = 0;
            }
        }
        else
        {
            m_ioRegisters[address] = value;
        }
        return true;
    }

    if (address == 0x1000E010u)
    {
        std::lock_guard<std::mutex> dstatLock(g_dstatMutex);
        const uint32_t current = m_ioRegisters.count(address) ? m_ioRegisters[address] : 0u;
        uint32_t status = current & 0x3FFu;
        uint32_t mask = (current >> 16) & 0x3FFu;

        // D_STAT low bits are W1C status, high bits [16..25] toggle masks on write-one.
        status &= ~(value & 0x3FFu);
        mask ^= ((value >> 16) & 0x3FFu);

        uint32_t next = (current & ~((0x3FFu) | (0x3FFu << 16) | (1u << 31)));
        next |= status | (mask << 16);
        if ((status & mask) != 0u)
            next |= (1u << 31);
        m_ioRegisters[address] = next;
        return true;
    }

    m_ioRegisters[address] = value;

    if (address >= 0x10003C00u && address < 0x10003E00u)
    {
        m_vifWriteCount.fetch_add(1, std::memory_order_relaxed);

        switch (address)
        {
        case 0x10003C10u:     // VIF1_FBRST
            if (value & 0x1u) // RST
            {
                const bool wasPath3Masked = m_path3Masked;
                std::memset(&vif1_regs, 0, sizeof(vif1_regs));
                m_vif1PendingPath2ImageQwc = 0u;
                m_vif1PendingPath2DirectHl = false;
                m_path3Masked = false;
                if (wasPath3Masked)
                    flushMaskedPath3Packets();
            }
            if (value & 0x8u) // STC
            {
                vif1_regs.stat &= ~((1u << 8) | (1u << 9) | (1u << 10) | (1u << 11) | (1u << 12) | (1u << 13));
                m_gifStatPath3Reads = 0u;
            }
            break;
        case 0x10003C30u:
            vif1_regs.mark = value & 0xFFFFu;
            vif1_regs.stat &= ~(1u << 6); // clear MRK flag on CPU write
            break;
        case 0x10003C40u:
            vif1_regs.cycle = value & 0xFFFFu;
            break;
        case 0x10003C50u:
            vif1_regs.mode = value & 0x3u;
            break;
        case 0x10003C60u:
            vif1_regs.num = value & 0xFFu;
            break;
        case 0x10003C70u:
            vif1_regs.mask = value;
            break;
        case 0x10003C80u:
            vif1_regs.code = value;
            break;
        case 0x10003C90u:
            vif1_regs.itops = value & 0x3FFu;
            break;
        case 0x10003CA0u:
            vif1_regs.base = value & 0x3FFu;
            break;
        case 0x10003CB0u:
            vif1_regs.ofst = value & 0x3FFu;
            break;
        case 0x10003CC0u:
            vif1_regs.tops = value & 0x3FFu;
            break;
        case 0x10003CD0u:
            vif1_regs.itop = value & 0x3FFu;
            break;
        case 0x10003CE0u:
            vif1_regs.top = value & 0x3FFu;
            break;
        default:
            break;
        }

        return true;
    }

    if (address >= 0x10003800u && address < 0x10003A00u)
    {
        m_vifWriteCount.fetch_add(1, std::memory_order_relaxed);
        return true;
    }

    if (address >= 0x10008000 && address < 0x1000F000)
    {
        if ((address & 0xFF) == 0x00 && (value & 0x100))
        {
            const auto dctrlIt = m_ioRegisters.find(0x1000E000u);
            const bool dmacEnabled = (dctrlIt == m_ioRegisters.end()) || ((dctrlIt->second & 0x1u) != 0u);
            if (!dmacEnabled)
            {
                return true;
            }

            const uint32_t channelBase = address & 0xFFFFFF00;
            const uint32_t madr = m_ioRegisters[channelBase + 0x10];
            const uint32_t qwc = m_ioRegisters[channelBase + 0x20];
            m_dmaStartCount.fetch_add(1, std::memory_order_relaxed);
            static const bool s_dmaLog = std::getenv("MSAE_DMA_LOG") != nullptr;
            static int s_dmaLogCount = 0;
            if (s_dmaLog && s_dmaLogCount < 256)
            {
                ++s_dmaLogCount;
                const uint32_t tadr = m_ioRegisters[channelBase + 0x30];
                std::cerr << "[dma] #" << s_dmaLogCount
                          << " ch=0x" << std::hex << channelBase
                          << " chcr=0x" << value
                          << " mode=" << ((value >> 2) & 0x3u)
                          << " tte=" << ((value >> 6) & 0x1u)
                          << " madr=0x" << madr
                          << " tadr=0x" << tadr
                          << " qwc=0x" << qwc
                          << std::dec << std::endl;
            }

            if (tryProcessScratchpadDma(channelBase, value))
            {
                return true;
            }

            // VIF0 while the async VIF1 worker is busy: process it here without the
            // shared pending lists / GIF arbiter (VIF0 only writes VU0 memory).
            const bool vif0AsyncBypass = (channelBase == 0x10008000u) && t_vif1IsKicker &&
                                         vif1Async().busy.load(std::memory_order_acquire);
            auto finishVif0Async = [&]()
            {
                m_ioRegisters[0x10008000u] &= ~0x100u;
                m_ioRegisters[0x10008020u] = 0u;
                {
                    std::lock_guard<std::mutex> dstatLock(g_dstatMutex);
                    uint32_t &dstat = m_ioRegisters[0x1000E010u];
                    dstat |= 1u;
                    if (((dstat & 0x3FFu) & ((dstat >> 16) & 0x3FFu)) != 0u)
                        dstat |= (1u << 31);
                    else
                        dstat &= ~(1u << 31);
                }
                queueCompletedDmacCause(0u);
            };
            if (vif0AsyncBypass && ((value >> 2) & 0x3u) != 1u)
            {
                if (qwc > 0u)
                {
                    uint32_t bytes = qwc * 16u;
                    if (isScratchpad(madr))
                    {
                        const uint32_t off = ps2ScratchpadOffset(madr);
                        if (off < PS2_SCRATCHPAD_SIZE)
                            processVIF0Data(m_scratchpad + off, std::min<uint32_t>(bytes, PS2_SCRATCHPAD_SIZE - off));
                    }
                    else
                    {
                        uint32_t srcPhys = 0u;
                        bool ok = true;
                        try
                        {
                            srcPhys = translateAddress(madr);
                        }
                        catch (...)
                        {
                            ok = false;
                        }
                        if (ok)
                            processVIF0Data(srcPhys, bytes);
                    }
                    finishVif0Async(); // the sync path completes only transfers that carried data
                }
                return true;
            }

            if ((channelBase == 0x1000A000u || channelBase == 0x10009000u || channelBase == 0x10008000u) && (m_gsVRAM || channelBase == 0x10008000u))
            {
                auto enqueueTransfer = [&](uint32_t srcAddr, uint32_t qwCount)
                {
                    if (qwCount == 0)
                        return;
                    const bool scratch = isScratchpad(srcAddr);
                    PendingTransfer pt;
                    pt.fromScratchpad = scratch;
                    pt.srcAddr = srcAddr;
                    pt.qwc = qwCount;
                    if (channelBase == 0x1000A000u)
                        m_pendingGifTransfers.push_back(pt);
                    else if (channelBase == 0x10009000u)
                        m_pendingVif1Transfers.push_back(pt);
                    else if (channelBase == 0x10008000u)
                        m_pendingVif0Transfers.push_back(pt);
                };

                uint32_t chcr = value;
                uint32_t mode = (chcr >> 2) & 0x3;

                if (mode == 0 && qwc > 0)
                {
                    enqueueTransfer(madr, qwc);
                }
                else if (mode == 1)
                {
                    PS2_TRACY_ZONE_N("DMA_Chain");
                    const bool perfOn = msae_perf::enabled();
                    const auto dmaStart = (perfOn || vif1Stats().on) ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{};
                    uint32_t tagAddr = m_ioRegisters[channelBase + 0x30];
                    uint32_t asr0 = m_ioRegisters[channelBase + 0x40];
                    uint32_t asr1 = m_ioRegisters[channelBase + 0x50];
                    uint32_t asp = (chcr >> 4) & 0x3u;
                    const bool tieEnabled = (chcr & (1u << 7)) != 0u;
                    const int kMaxChainTags = 65536;
                    std::vector<uint8_t> &chainBuf = acquireDmaChainBuf();

                    auto translateFast = [&](uint32_t va, uint32_t &outPhys) -> bool
                    {
                        if (isScratchpad(va))
                        {
                            outPhys = ps2ScratchpadOffset(va);
                            return true;
                        }
                        if (Ps2IsUncachedRamMirrorAddress(va))
                        {
                            outPhys = va & PS2_RAM_MASK;
                            return true;
                        }
                        if (Ps2IsKseg01Address(va))
                        {
                            outPhys = Ps2DirectMappedPhysicalAddress(va);
                            return true;
                        }
                        if (va < 0x80000000u)
                        {
                            outPhys = va;
                            return true;
                        }
                        try
                        {
                            outPhys = translateAddress(va);
                            return true;
                        }
                        catch (...)
                        {
                            return false;
                        }
                    };

                    auto appendData = [&](uint32_t srcAddr, uint32_t qwCount)
                    {
                        const uint64_t bytes64 = static_cast<uint64_t>(qwCount) * 16ull;
                        uint32_t bytes = (bytes64 > 0xFFFFFFFFull) ? 0xFFFFFFFFu : static_cast<uint32_t>(bytes64);
                        const bool scratch = isScratchpad(srcAddr);
                        uint32_t src = 0;
                        if (!translateFast(srcAddr, src))
                            src = translateAddress(srcAddr);
                        const uint8_t *base2;
                        uint32_t maxSz2;
                        if (scratch)
                        {
                            base2 = m_scratchpad;
                            maxSz2 = PS2_SCRATCHPAD_SIZE;
                        }
                        else
                        {
                            base2 = m_rdram;
                            maxSz2 = PS2_RAM_SIZE;
                        }

                        while (bytes > 0)
                        {
                            if (src >= maxSz2)
                                src = 0;
                            uint32_t chunk = bytes;
                            if (src + chunk > maxSz2)
                                chunk = maxSz2 - src;
                            if (chunk == 0)
                                break;
                            appendChainBytes(chainBuf, base2 + src, chunk);
                            bytes -= chunk;
                            src += chunk;
                        }
                    };

                    const bool isVifChannel =
                        channelBase == 0x10009000u || channelBase == 0x10008000u;
                    const bool transferTagData = isVifChannel && (chcr & 0x40u) != 0u;

                    int tagsProcessed = 0;
                    uint32_t lastTagUpper = (chcr >> 16) & 0xFFFFu;

                    while (tagsProcessed < kMaxChainTags)
                    {
                        const bool tagInSPR = isScratchpad(tagAddr);
                        uint32_t physTag = 0;
                        if (!translateFast(tagAddr, physTag))
                            break;
                        const uint8_t *tagBase;
                        uint32_t tagMax;
                        if (tagInSPR)
                        {
                            tagBase = m_scratchpad;
                            tagMax = PS2_SCRATCHPAD_SIZE;
                        }
                        else
                        {
                            tagBase = m_rdram;
                            tagMax = PS2_RAM_SIZE;
                        }
                        if (physTag + 16 > tagMax)
                            break;

                        const uint8_t *tp = tagBase + physTag;
                        uint64_t tag = 0ull;
                        std::memcpy(&tag, tp, sizeof(tag));
                        uint16_t tagQwc = static_cast<uint16_t>(tag & 0xFFFF);
                        uint32_t id = static_cast<uint32_t>((tag >> 28) & 0x7);
                        const bool irq = ((tag >> 31) & 0x1ull) != 0ull;
                        uint32_t addr = static_cast<uint32_t>((tag >> 32) & 0x7FFFFFFF);
                        if ((tag & (1ull << 63)) != 0ull)
                            addr = PS2_SCRATCHPAD_BASE | (addr & (PS2_SCRATCHPAD_SIZE - 1u));
                        lastTagUpper = static_cast<uint32_t>((tag >> 16) & 0xFFFFu);
                        ++tagsProcessed;

                        uint32_t dataAddr = 0;
                        bool hasPayload = (tagQwc > 0);
                        bool endChain = false;

                        switch (id)
                        {
                        case 0:
                            dataAddr = addr;
                            tagAddr = tagAddr + 16;
                            endChain = true;
                            break;
                        case 1:
                            dataAddr = tagAddr + 16;
                            tagAddr = dataAddr + static_cast<uint32_t>(tagQwc) * 16u;
                            break;
                        case 2:
                            dataAddr = tagAddr + 16;
                            tagAddr = addr;
                            break;
                        case 3:
                        case 4:
                            dataAddr = addr;
                            tagAddr = tagAddr + 16;
                            break;
                        case 5:
                            dataAddr = tagAddr + 16;
                            {
                                const uint32_t retAddr = dataAddr + static_cast<uint32_t>(tagQwc) * 16u;
                                if (asp == 0u)
                                {
                                    asr0 = retAddr;
                                    asp = 1u;
                                }
                                else if (asp == 1u)
                                {
                                    asr1 = retAddr;
                                    asp = 2u;
                                }
                            }
                            tagAddr = addr;
                            break;
                        case 6:
                            dataAddr = tagAddr + 16;
                            if (asp == 2u)
                            {
                                tagAddr = asr1;
                                asp = 1u;
                            }
                            else if (asp == 1u)
                            {
                                tagAddr = asr0;
                                asp = 0u;
                            }
                            else
                            {
                                endChain = true;
                            }
                            break;
                        case 7:
                            dataAddr = tagAddr + 16;
                            endChain = true;
                            break;
                        default:
                            hasPayload = false;
                            endChain = true;
                            break;
                        }

                        if (transferTagData)
                            appendChainBytes(chainBuf, tp + 8u, 8u);

                        if (hasPayload)
                            appendData(dataAddr, tagQwc);
                        if (irq && tieEnabled)
                            endChain = true;
                        if (endChain)
                            break;
                    }

                    m_ioRegisters[channelBase + 0x30] = tagAddr;
                    m_ioRegisters[channelBase + 0x40] = asr0;
                    m_ioRegisters[channelBase + 0x50] = asr1;
                    chcr = (chcr & ~(0x3u << 4)) | ((asp & 0x3u) << 4);
                    chcr = (chcr & 0x0000FFFFu) | (lastTagUpper << 16);
                    m_ioRegisters[channelBase + 0x00] = chcr;

                    const bool directVif1Chain =
                        (channelBase == 0x10009000u) &&
                        m_pendingGifTransfers.empty() &&
                        m_pendingVif0Transfers.empty() &&
                        m_pendingVif1Transfers.empty();
                    if (directVif1Chain)
                    {
                        // Swap into a stack-local buffer before processVIF1Data so a nested PATH3 DMA inside INTC_VIF1 never aliases t_dmaChainBuf.
                        std::vector<uint8_t> vif1Local;
                        vif1Local.swap(chainBuf);
                        if (perfOn)
                        {
                            const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - dmaStart).count();
                            msae_perf::recordDma(ms);
                        }
                        if (!vif1Local.empty() && !t_vif1IsWorker && vif1AsyncActive())
                        {
                            Vif1AsyncState &as = vif1Async();
                            // Worker is idle here: every EE path into this function synced first.
                            ensureVif1AsyncIoKeys(m_ioRegisters);
                            {
                                std::lock_guard<std::mutex> lk(as.m);
                                if (!as.started)
                                {
                                    as.started = true;
                                    as.quit = false;
                                    as.th = std::thread([]()
                                                        {
                                        t_vif1IsWorker = true;
                                        Vif1AsyncState &ws = vif1Async();
                                        std::vector<uint8_t> work;
                                        for (;;)
                                        {
                                            PS2Memory *mem = nullptr;
                                            {
                                                std::unique_lock<std::mutex> lk(ws.m);
                                                ws.cv.wait(lk, [&]() { return ws.hasJob || ws.quit; });
                                                if (ws.quit && !ws.hasJob)
                                                    return;
                                                work.swap(ws.job);
                                                mem = ws.jobMem;
                                                ws.jobMem = nullptr;
                                                ws.hasJob = false;
                                            }
                                            if (!mem)
                                            {
                                                ws.activeMem.store(nullptr, std::memory_order_release);
                                                {
                                                    std::lock_guard<std::mutex> lk(ws.doneM);
                                                    ws.busy.store(false, std::memory_order_release);
                                                }
                                                ws.doneCv.notify_all();
                                                continue;
                                            }
                                            {
                                                const int64_t h = ws.tHandoff.load(std::memory_order_relaxed);
                                                if (h != 0)
                                                    ws.startLatNs.fetch_add(static_cast<uint64_t>(vif1NowNs() - h), std::memory_order_relaxed);
                                            }
                                            const auto t0 = std::chrono::steady_clock::now();
                                            t_workerDeferredDmacCauses.clear();

                                            struct JobFinishGuard
                                            {
                                                Vif1AsyncState &ws;
                                                PS2Memory *mem;
                                                std::vector<uint8_t> &work;
                                                std::chrono::steady_clock::time_point t0;
                                                ~JobFinishGuard()
                                                {
                                                    // Always flush deferred DMAC causes (e.g. PATH3 + VIF1) atomically
                                                    // at chain completion so they arrive in order and never get dropped.
                                                    if (!t_workerDeferredDmacCauses.empty())
                                                    {
                                                        std::lock_guard<std::mutex> lock(mem->m_completedDmacMutex);
                                                        mem->m_completedDmacCauses.insert(
                                                            mem->m_completedDmacCauses.end(),
                                                            t_workerDeferredDmacCauses.begin(),
                                                            t_workerDeferredDmacCauses.end());
                                                        mem->m_hasCompletedDmacCauses.store(true, std::memory_order_release);
                                                        t_workerDeferredDmacCauses.clear();
                                                    }
                                                    g_vif1WorkerPhase.store(0u, std::memory_order_release);
                                                    const uint64_t ns = static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(
                                                                                                  std::chrono::steady_clock::now() - t0)
                                                                                                  .count());
                                                    ws.workerNs.fetch_add(ns, std::memory_order_relaxed);
                                                    if (msae_perf::enabled())
                                                        msae_perf::recordVif1(static_cast<double>(ns) * 1.0e-6);
                                                    {
                                                        // hand the buffer back for reuse by the next kick
                                                        std::lock_guard<std::mutex> lk(ws.m);
                                                        if (!ws.hasJob)
                                                            ws.job.swap(work);
                                                    }
                                                    // Signal EE DMAC-pending + wake event BEFORE clearing busy so
                                                    // any EE thread waking from ps2Vif1WorkerSync sees the event posted.
                                                    void (*doneHook)() = g_vif1AsyncDoneHook.load(std::memory_order_acquire);
                                                    if (doneHook)
                                                        doneHook();
                                                    ws.activeMem.store(nullptr, std::memory_order_release);
                                                    {
                                                        std::lock_guard<std::mutex> lk(ws.doneM);
                                                        ws.busy.store(false, std::memory_order_release);
                                                    }
                                                    ws.doneCv.notify_all();
                                                }
                                            } finishGuard{ws, mem, work, t0};

                                            try
                                            {
                                                g_vif1WorkerPhase.store(1u, std::memory_order_release);
                                                mem->processVIF1Data(work.data(), static_cast<uint32_t>(work.size()));
                                                g_vif1WorkerPhase.store(2u, std::memory_order_release);
                                                if (mem->m_gifArbiter)
                                                {
                                                    mem->m_gifArbiter->drain();
                                                    s_arbiterPendingCount = 0u;
                                                }
                                                g_vif1WorkerPhase.store(3u, std::memory_order_release);
                                                mem->m_ioRegisters[0x10009000u + 0x20u] = 0u;
                                                mem->completeDmacChannel(0x10009000u, 1u);
                                            }
                                            catch (const std::exception &e)
                                            {
                                                std::fprintf(stderr, "[vif1async] worker exception (phase=%u): %s\n",
                                                             g_vif1WorkerPhase.load(std::memory_order_acquire), e.what());
                                                std::fflush(stderr);
                                                mem->m_ioRegisters[0x10009000u + 0x20u] = 0u;
                                                mem->completeDmacChannel(0x10009000u, 1u);
                                            }
                                            catch (...)
                                            {
                                                std::fprintf(stderr, "[vif1async] worker exception (phase=%u)\n",
                                                             g_vif1WorkerPhase.load(std::memory_order_acquire));
                                                std::fflush(stderr);
                                                mem->m_ioRegisters[0x10009000u + 0x20u] = 0u;
                                                mem->completeDmacChannel(0x10009000u, 1u);
                                            }
                                        } });
                                }
                            }
                            if (void (*kickHook)() = g_vif1AsyncKickHook.load(std::memory_order_acquire))
                                kickHook();
                            t_vif1IsKicker = true;
                            as.chainWalkNs.fetch_add(static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(
                                                                               std::chrono::steady_clock::now() - dmaStart)
                                                                               .count()),
                                                     std::memory_order_relaxed);
                            {
                                const int64_t prev = as.tHandoff.exchange(vif1NowNs(), std::memory_order_acq_rel);
                                if (prev != 0) // no wait happened since the previous handoff
                                    as.eeActiveNs.fetch_add(static_cast<uint64_t>(vif1NowNs() - prev), std::memory_order_relaxed);
                            }
                            {
                                std::lock_guard<std::mutex> lk(as.m);
                                as.job.swap(vif1Local); // vif1Local now holds the previous (recycled) buffer
                                as.jobMem = this;
                                as.hasJob = true;
                                as.activeMem.store(this, std::memory_order_release);
                                as.busy.store(true, std::memory_order_release);
                            }
                            as.cv.notify_one();
                            as.asyncKicks.fetch_add(1, std::memory_order_relaxed);
                            recycleDmaChainBuf(vif1Local);
                            if (vif1Stats().on)
                            {
                                const auto now = std::chrono::steady_clock::now();
                                const double win = std::chrono::duration<double>(now - as.winStart).count();
                                if (win >= 2.0)
                                {
                                    as.winStart = now;
                                    const uint64_t kicks = as.asyncKicks.exchange(0);
                                    const uint64_t waits = as.waits.exchange(0);
                                    const uint64_t wns = as.waitNs.exchange(0);
                                    const uint64_t workNs = as.workerNs.exchange(0);
                                    const uint64_t latNs = as.startLatNs.exchange(0);
                                    const uint64_t actNs = as.eeActiveNs.exchange(0);
                                    const uint64_t walkNs = as.chainWalkNs.exchange(0);
                                    char buf[640];
                                    int n = std::snprintf(buf, sizeof(buf), "[vif1async] win=%.2fs kicks=%llu workerMs=%.1f waits=%llu waitMs=%.1f startLat=%.1f eeActive=%.1f chainWalk=%.1f |",
                                                          win, (unsigned long long)kicks, workNs * 1e-6, (unsigned long long)waits, wns * 1e-6,
                                                          latNs * 1e-6, actNs * 1e-6, walkNs * 1e-6);
                                    static const char *names[10] = {"vu", "gspriv", "gsfe", "dmach", "dctrl", "gif", "vif", "intc", "sif", "io"};
                                    for (int b = 0; b < 10 && n > 0 && n < (int)sizeof(buf); ++b)
                                    {
                                        const uint64_t c = as.bucketWaits[b].exchange(0);
                                        const uint64_t bn = as.bucketNs[b].exchange(0);
                                        if (c)
                                            n += std::snprintf(buf + n, sizeof(buf) - n, " %s=%llu/%.1fms", names[b], (unsigned long long)c, bn * 1e-6);
                                    }
                                    std::fprintf(stderr, "%s\n", buf);
                                    std::fflush(stderr);
                                }
                            }
                            return true;
                        }
                        if (!vif1Local.empty())
                        {
                            const auto vif1Start = perfOn ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{};
                            Vif1Stats &vst = vif1Stats();
                            const auto vstT0 = vst.on ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{};
                            struct VstEnd
                            {
                                Vif1Stats &s;
                                std::chrono::steady_clock::time_point t0;
                                size_t bytes;
                                ~VstEnd()
                                {
                                    if (!s.on)
                                        return;
                                    const auto t1 = std::chrono::steady_clock::now();
                                    const double ms = std::chrono::duration<double, std::milli>(t1 - t0).count();
                                    if (s.lastEnd.time_since_epoch().count() != 0)
                                        s.gapMs += std::chrono::duration<double, std::milli>(t0 - s.lastEnd).count();
                                    s.lastEnd = t1;
                                    ++s.kicks;
                                    s.bytes += bytes;
                                    s.kickMs += ms;
                                    if (ms > s.maxKickMs)
                                        s.maxKickMs = ms;
                                    const int b = ms < 0.01 ? 0 : ms < 0.05 ? 1 : ms < 0.1 ? 2 : ms < 0.5 ? 3 : ms < 1.0 ? 4 : ms < 2.0 ? 5 : ms < 5.0 ? 6 : 7;
                                    ++s.hist[b];
                                    const double win = std::chrono::duration<double>(t1 - s.winStart).count();
                                    if (win >= 2.0)
                                    {
                                        std::fprintf(stderr,
                                                     "[vif1stats] win=%.2fs kicks=%llu bytes=%llu kickMs=%.1f max=%.2f gapMs=%.1f irqs=%llu irqMs=%.1f chcrRd=%llu dstatRd=%llu hist(<10us,<50,<100,<500,<1ms,<2,<5,>=5)=%llu,%llu,%llu,%llu,%llu,%llu,%llu,%llu\n",
                                                     win, (unsigned long long)s.kicks, (unsigned long long)s.bytes, s.kickMs, s.maxKickMs, s.gapMs,
                                                     (unsigned long long)s.irqs, s.irqMs, (unsigned long long)s.chcrReads, (unsigned long long)s.dstatReads,
                                                     (unsigned long long)s.hist[0], (unsigned long long)s.hist[1], (unsigned long long)s.hist[2], (unsigned long long)s.hist[3],
                                                     (unsigned long long)s.hist[4], (unsigned long long)s.hist[5], (unsigned long long)s.hist[6], (unsigned long long)s.hist[7]);
                                        std::fflush(stderr);
                                        const bool on = s.on;
                                        s = Vif1Stats{};
                                        s.on = on;
                                        s.winStart = t1;
                                        s.lastEnd = t1;
                                    }
                                }
                            } vstEnd{vst, vstT0, vif1Local.size()};
                            processVIF1Data(vif1Local.data(), static_cast<uint32_t>(vif1Local.size()));
                            recycleDmaChainBuf(vif1Local);
                            if (perfOn)
                            {
                                const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - vif1Start).count();
                                msae_perf::recordVif1(ms);
                            }
                            if (m_gifArbiter)
                            {
                                m_gifArbiter->drain();
                                s_arbiterPendingCount = 0u;
                            }
                            completeDmacChannel(0x10009000u, 1u);
                            m_ioRegisters[0x10009000u + 0x20u] = 0u;
                        }
                        else if (m_gifArbiter)
                        {
                            m_gifArbiter->drain();
                            s_arbiterPendingCount = 0u;
                        }
                        return true;
                    }

                    if (vif0AsyncBypass)
                    {
                        if (!chainBuf.empty())
                            processVIF0Data(chainBuf.data(), static_cast<uint32_t>(chainBuf.size()));
                        if (perfOn)
                        {
                            const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - dmaStart).count();
                            msae_perf::recordDma(ms);
                        }
                        finishVif0Async();
                        return true;
                    }
                    if (!chainBuf.empty())
                    {
                        PendingTransfer pt;
                        pt.fromScratchpad = false;
                        pt.srcAddr = 0;
                        pt.qwc = 0;
                        pt.chainData.swap(chainBuf);
                        if (channelBase == 0x1000A000)
                        {
                            m_pendingGifTransfers.push_back(std::move(pt));
                        }
                        else if (channelBase == 0x10009000u)
                        {
                            m_pendingVif1Transfers.push_back(std::move(pt));
                        }
                        else if (channelBase == 0x10008000u)
                        {
                            m_pendingVif0Transfers.push_back(std::move(pt));
                        }
                    }
                    if (perfOn)
                    {
                        const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - dmaStart).count();
                        msae_perf::recordDma(ms);
                    }
                    // else if (channelBase == 0x10009000u)
                    // {

                    // }
                }
                else if (qwc > 0)
                {
                    enqueueTransfer(madr, qwc);
                }

                const bool autoProcessTransfers =
                    (channelBase == 0x1000A000u) ? (m_gifPacketCallback || m_gifArbiter != nullptr) : true;
                if (autoProcessTransfers)
                {
                    processPendingTransfers();
                }
            }
        }
        return true;
    }

    if (address >= 0x10000000 && address < 0x10010000)
    {
        if (address >= 0x10000200 && address < 0x10000300)
        {
            return true;
        }
        if (address >= 0x10000000 && address < 0x10000100)
        {
            return true;
        }
    }

    return false;
}

bool PS2Memory::tryProcessScratchpadDma(uint32_t channelBase, uint32_t chcr)
{
    static constexpr uint32_t kSprFromChannel = 0x1000D000u;
    static constexpr uint32_t kSprToChannel = 0x1000D400u;
    if (channelBase != kSprFromChannel && channelBase != kSprToChannel)
        return false;

    const uint32_t mode = (chcr >> 2u) & 0x3u;
    const bool fromScratchpad = channelBase == kSprFromChannel;

    if (mode == 1u)
    {
        const bool tieEnabled = (chcr & (1u << 7u)) != 0u;
        uint32_t sadr = m_ioRegisters[channelBase + 0x80u] & 0x3FF0u;
        uint32_t lastTagUpper = (chcr >> 16u) & 0xFFFFu;
        uint32_t lastMadr = m_ioRegisters[channelBase + 0x10u] & 0x7FFFFFF0u;

        auto translateMainRamFast = [&](uint32_t va, uint32_t &outPhys) -> bool
        {
            if (Ps2IsUncachedRamMirrorAddress(va))
            {
                outPhys = va & PS2_RAM_MASK;
                return true;
            }
            if (Ps2IsKseg01Address(va))
            {
                outPhys = Ps2DirectMappedPhysicalAddress(va);
                return true;
            }
            if (va < 0x80000000u && !isScratchpad(va))
            {
                outPhys = va;
                return true;
            }
            try
            {
                outPhys = translateAddress(va);
                return true;
            }
            catch (const std::exception &)
            {
                return false;
            }
        };

        if (fromScratchpad)
        {
            // Destination Chain Mode (fromSPR): DMAtags + payload live sequentially in SPR starting at SADR.
            for (int tagIdx = 0; tagIdx < 1024; ++tagIdx)
            {
                uint64_t tag = 0ull;
                std::memcpy(&tag, m_scratchpad + sadr, sizeof(tag));
                const uint16_t tagQwc = static_cast<uint16_t>(tag & 0xFFFFu);
                const uint32_t id = static_cast<uint32_t>((tag >> 28u) & 0x7u);
                const bool irq = ((tag >> 31u) & 0x1ull) != 0ull;
                const uint32_t dstAddr = static_cast<uint32_t>((tag >> 32u) & 0x7FFFFFF0u);
                lastTagUpper = static_cast<uint32_t>((tag >> 16u) & 0xFFFFu);
                sadr = (sadr + 16u) & 0x3FF0u;

                if (tagQwc > 0u)
                {
                    const uint32_t byteCount = static_cast<uint32_t>(tagQwc) * 16u;
                    uint32_t mainOffset = 0u;
                    if (!translateMainRamFast(dstAddr, mainOffset))
                        break;
                    if (mainOffset > PS2_RAM_SIZE || byteCount > PS2_RAM_SIZE - mainOffset)
                        break;

                    uint32_t bytesLeft = byteCount;
                    uint32_t copied = 0u;
                    while (bytesLeft != 0u)
                    {
                        const uint32_t scratchChunk = PS2_SCRATCHPAD_SIZE - sadr;
                        const uint32_t chunk = std::min(bytesLeft, scratchChunk);
                        std::memcpy(m_rdram + mainOffset + copied, m_scratchpad + sadr, chunk);
                        if (hasCodeOverlap(m_codeRegions, mainOffset + copied, chunk))
                            markModified(mainOffset + copied, chunk);
                        copied += chunk;
                        bytesLeft -= chunk;
                        sadr = (sadr + chunk) & (PS2_SCRATCHPAD_SIZE - 1u);
                    }
                    lastMadr = (dstAddr + byteCount) & 0x7FFFFFF0u;
                }

                if (id == 7u || (irq && tieEnabled))
                    break;
            }

            m_ioRegisters[channelBase + 0x10u] = lastMadr;
            m_ioRegisters[channelBase + 0x20u] = 0u;
            m_ioRegisters[channelBase + 0x80u] = sadr;
            m_ioRegisters[channelBase + 0x00u] = (chcr & 0x0000FFFFu) | (lastTagUpper << 16u);
            completeDmacChannel(channelBase, 8u);
            return true;
        }
        else
        {
            // Source Chain Mode (toSPR): DMAtags + payload in EE RAM copied into SPR starting at SADR.
            uint32_t tagAddr = m_ioRegisters[channelBase + 0x30u];
            uint32_t asr0 = m_ioRegisters[channelBase + 0x40u];
            uint32_t asr1 = m_ioRegisters[channelBase + 0x50u];
            uint32_t asp = (chcr >> 4u) & 0x3u;

            for (int tagIdx = 0; tagIdx < 1024; ++tagIdx)
            {
                uint32_t physTag = 0u;
                if (!translateMainRamFast(tagAddr, physTag))
                    break;
                if (physTag + 16u > PS2_RAM_SIZE)
                    break;

                uint64_t tag = 0ull;
                std::memcpy(&tag, m_rdram + physTag, sizeof(tag));
                const uint16_t tagQwc = static_cast<uint16_t>(tag & 0xFFFFu);
                const uint32_t id = static_cast<uint32_t>((tag >> 28u) & 0x7u);
                const bool irq = ((tag >> 31u) & 0x1ull) != 0ull;
                const uint32_t addr = static_cast<uint32_t>((tag >> 32u) & 0x7FFFFFF0u);
                lastTagUpper = static_cast<uint32_t>((tag >> 16u) & 0xFFFFu);

                uint32_t dataAddr = 0u;
                bool hasPayload = (tagQwc > 0u);
                bool endChain = false;
                switch (id)
                {
                case 0:
                    dataAddr = addr;
                    tagAddr = tagAddr + 16u;
                    endChain = true;
                    break;
                case 1:
                    dataAddr = tagAddr + 16u;
                    tagAddr = dataAddr + static_cast<uint32_t>(tagQwc) * 16u;
                    break;
                case 2:
                    dataAddr = tagAddr + 16u;
                    tagAddr = addr;
                    break;
                case 3:
                case 4:
                    dataAddr = addr;
                    tagAddr = tagAddr + 16u;
                    break;
                case 5:
                    dataAddr = tagAddr + 16u;
                    {
                        const uint32_t retAddr = dataAddr + static_cast<uint32_t>(tagQwc) * 16u;
                        if (asp == 0u) { asr0 = retAddr; asp = 1u; }
                        else if (asp == 1u) { asr1 = retAddr; asp = 2u; }
                    }
                    tagAddr = addr;
                    break;
                case 6:
                    dataAddr = tagAddr + 16u;
                    if (asp == 2u) { tagAddr = asr1; asp = 1u; }
                    else if (asp == 1u) { tagAddr = asr0; asp = 0u; }
                    else { endChain = true; }
                    break;
                case 7:
                    dataAddr = tagAddr + 16u;
                    endChain = true;
                    break;
                default:
                    hasPayload = false;
                    endChain = true;
                    break;
                }

                if (hasPayload)
                {
                    const uint32_t byteCount = static_cast<uint32_t>(tagQwc) * 16u;
                    uint32_t mainOffset = 0u;
                    if (!translateMainRamFast(dataAddr, mainOffset))
                        break;
                    if (mainOffset > PS2_RAM_SIZE || byteCount > PS2_RAM_SIZE - mainOffset)
                        break;

                    uint32_t bytesLeft = byteCount;
                    uint32_t copied = 0u;
                    while (bytesLeft != 0u)
                    {
                        const uint32_t scratchChunk = PS2_SCRATCHPAD_SIZE - sadr;
                        const uint32_t chunk = std::min(bytesLeft, scratchChunk);
                        std::memcpy(m_scratchpad + sadr, m_rdram + mainOffset + copied, chunk);
                        copied += chunk;
                        bytesLeft -= chunk;
                        sadr = (sadr + chunk) & (PS2_SCRATCHPAD_SIZE - 1u);
                    }
                    lastMadr = (dataAddr + byteCount) & 0x7FFFFFF0u;
                }

                if (endChain || (irq && tieEnabled))
                    break;
            }

            m_ioRegisters[channelBase + 0x10u] = lastMadr;
            m_ioRegisters[channelBase + 0x20u] = 0u;
            m_ioRegisters[channelBase + 0x30u] = tagAddr;
            m_ioRegisters[channelBase + 0x40u] = asr0;
            m_ioRegisters[channelBase + 0x50u] = asr1;
            m_ioRegisters[channelBase + 0x80u] = sadr;
            uint32_t nextChcr = (chcr & ~(0x3u << 4u)) | ((asp & 0x3u) << 4u);
            nextChcr = (nextChcr & 0x0000FFFFu) | (lastTagUpper << 16u);
            m_ioRegisters[channelBase + 0x00u] = nextChcr;
            completeDmacChannel(channelBase, 9u);
            return true;
        }
    }

    if (mode != 0u)
        return false;

    const uint32_t qwc = m_ioRegisters[channelBase + 0x20u] & 0xFFFFu;
    const uint32_t byteCount = qwc * 16u;
    const uint32_t originalMadr = m_ioRegisters[channelBase + 0x10u] & 0x7FFFFFF0u;
    const uint32_t originalSadr = m_ioRegisters[channelBase + 0x80u] & 0x3FF0u;

    uint32_t mainOffset = 0u;
    try
    {
        mainOffset = translateAddress(originalMadr);
    }
    catch (const std::exception &)
    {
        return false;
    }

    if (mainOffset > PS2_RAM_SIZE || byteCount > PS2_RAM_SIZE - mainOffset)
        return false;

    uint32_t scratchOffset = originalSadr;
    uint32_t bytesLeft = byteCount;
    uint32_t copied = 0u;
    while (bytesLeft != 0u)
    {
        const uint32_t scratchChunk = PS2_SCRATCHPAD_SIZE - scratchOffset;
        const uint32_t chunk = std::min(bytesLeft, scratchChunk);
        if (fromScratchpad)
        {
            std::memcpy(m_rdram + mainOffset + copied, m_scratchpad + scratchOffset, chunk);
            if (hasCodeOverlap(m_codeRegions, mainOffset + copied, chunk))
                markModified(mainOffset + copied, chunk);
        }
        else
        {
            std::memcpy(m_scratchpad + scratchOffset, m_rdram + mainOffset + copied, chunk);
        }

        copied += chunk;
        bytesLeft -= chunk;
        scratchOffset = (scratchOffset + chunk) & (PS2_SCRATCHPAD_SIZE - 1u);
    }

    m_ioRegisters[channelBase + 0x10u] = (originalMadr + byteCount) & 0x7FFFFFF0u;
    m_ioRegisters[channelBase + 0x20u] = 0u;
    m_ioRegisters[channelBase + 0x80u] = (originalSadr + byteCount) & 0x3FF0u;
    completeDmacChannel(channelBase, fromScratchpad ? 8u : 9u);
    return true;
}

void PS2Memory::completeDmacChannel(uint32_t channelBase, uint32_t cause)
{
    static constexpr uint32_t kDStat = 0x1000E010u;
    m_ioRegisters[channelBase] &= ~0x100u;

    std::unique_lock<std::mutex> dstatLock(g_dstatMutex);
    uint32_t dstat = m_ioRegisters.count(kDStat) ? m_ioRegisters[kDStat] : 0u;
    dstat |= 1u << cause;
    const uint32_t status = dstat & 0x3FFu;
    const uint32_t mask = (dstat >> 16u) & 0x3FFu;
    if ((status & mask) != 0u)
        dstat |= 1u << 31u;
    else
        dstat &= ~(1u << 31u);
    m_ioRegisters[kDStat] = dstat;
    queueCompletedDmacCause(cause);
}

void PS2Memory::processPendingTransfers()
{
    ps2Vif1WorkerSync(3u);
    PS2_TRACY_ZONE_N("PendingTransfers");
    auto gifTransfers = std::move(m_pendingGifTransfers);
    m_pendingGifTransfers.clear();
    const bool hadGif = !gifTransfers.empty();
    uint32_t observedGifQwc = 0u;
    for (const auto &transfer : gifTransfers)
    {
        const uint64_t transferQwc = !transfer.chainData.empty()
                                         ? (transfer.chainData.size() / 16u)
                                         : transfer.qwc;
        observedGifQwc = static_cast<uint32_t>(std::min<uint64_t>(16u, static_cast<uint64_t>(observedGifQwc) + transferQwc));
    }
    if (observedGifQwc != 0u)
    {
        constexpr uint32_t kGifStat = 0x10003020u;
        constexpr uint32_t kGifFqcMask = 0x1F000000u;
        uint32_t &gifStat = m_ioRegisters[kGifStat];
        gifStat = (gifStat & ~kGifFqcMask) | (observedGifQwc << 24u);
        g_gifFqcDirty.store(true, std::memory_order_release);
    }

    const bool perfPath3 = hadGif && msae_perf::enabled();
    const auto path3T0 = perfPath3 ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{};
    for (size_t idx = 0; idx < gifTransfers.size(); ++idx)
    {
        auto &p = gifTransfers[idx];
        if (!p.chainData.empty())
        {
            m_seenGifCopy = true;
            m_gifCopyCount.fetch_add(1, std::memory_order_relaxed);
            submitGifPacket(GifPathId::Path3, p.chainData.data(), static_cast<uint32_t>(p.chainData.size()), false);
            recycleDmaChainBuf(p.chainData);
        }
        else if (p.qwc > 0)
        {
            const uint64_t bytes64 = static_cast<uint64_t>(p.qwc) * 16ull;
            uint32_t sizeBytes = (bytes64 > 0xFFFFFFFFull) ? 0xFFFFFFFFu : static_cast<uint32_t>(bytes64);
            uint32_t srcPhys = 0;
            try
            {
                srcPhys = translateAddress(p.srcAddr);
            }
            catch (const std::exception &)
            {
                continue;
            }
            if (p.fromScratchpad)
            {
                uint32_t bytesLeft = sizeBytes;
                while (bytesLeft >= 16)
                {
                    if (srcPhys >= PS2_SCRATCHPAD_SIZE)
                        srcPhys = 0;
                    uint32_t chunk = bytesLeft;
                    if (srcPhys + chunk > PS2_SCRATCHPAD_SIZE)
                        chunk = PS2_SCRATCHPAD_SIZE - srcPhys;
                    if (chunk == 0)
                        break;
                    m_seenGifCopy = true;
                    m_gifCopyCount.fetch_add(1, std::memory_order_relaxed);
                    submitGifPacket(GifPathId::Path3, m_scratchpad + srcPhys, chunk, false);
                    bytesLeft -= chunk;
                    srcPhys += chunk;
                }
            }
            else
            {
                uint32_t bytesLeft = sizeBytes;
                while (bytesLeft >= 16)
                {
                    if (srcPhys >= PS2_RAM_SIZE)
                        srcPhys = 0;
                    uint32_t chunk = bytesLeft;
                    if (srcPhys + chunk > PS2_RAM_SIZE)
                        chunk = PS2_RAM_SIZE - srcPhys;
                    if (chunk == 0)
                        break;
                    m_seenGifCopy = true;
                    m_gifCopyCount.fetch_add(1, std::memory_order_relaxed);
                    submitGifPacket(GifPathId::Path3, m_rdram + srcPhys, chunk, false);
                    bytesLeft -= chunk;
                    srcPhys += chunk;
                }
            }
        }
    }
    if (hadGif)
    {
        // Signal transient OPH=1 (bit 9) + APATH=PATH3 (bits 10..11) for guest
        // interrupt handlers that poll GIF_STAT immediately after kicking PATH3.
        m_gifStatPath3Reads = 2u;
        if (perfPath3)
            msae_perf::recordPath3(std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - path3T0).count());
    }

    auto vif0Transfers = std::move(m_pendingVif0Transfers);
    m_pendingVif0Transfers.clear();
    const bool hadVif0 = !vif0Transfers.empty();
    for (auto &p : vif0Transfers)
    {
        if (!p.chainData.empty())
        {
            processVIF0Data(p.chainData.data(), static_cast<uint32_t>(p.chainData.size()));
            recycleDmaChainBuf(p.chainData);
        }
        else if (p.qwc > 0)
        {
            uint32_t srcPhys = 0;
            const uint64_t bytes64 = static_cast<uint64_t>(p.qwc) * 16ull;
            uint32_t sizeBytes = (bytes64 > 0xFFFFFFFFull) ? 0xFFFFFFFFu : static_cast<uint32_t>(bytes64);
            try
            {
                srcPhys = translateAddress(p.srcAddr);
            }
            catch (const std::exception &)
            {
                continue;
            }
            if (p.fromScratchpad)
            {
                uint32_t bytesLeft = sizeBytes;
                while (bytesLeft > 0)
                {
                    if (srcPhys >= PS2_SCRATCHPAD_SIZE)
                        srcPhys = 0;
                    uint32_t chunk = bytesLeft;
                    if (srcPhys + chunk > PS2_SCRATCHPAD_SIZE)
                        chunk = PS2_SCRATCHPAD_SIZE - srcPhys;
                    if (chunk == 0)
                        break;
                    processVIF0Data(m_scratchpad + srcPhys, chunk);
                    bytesLeft -= chunk;
                    srcPhys += chunk;
                }
            }
            else
            {
                uint32_t bytesLeft = sizeBytes;
                while (bytesLeft > 0)
                {
                    if (srcPhys >= PS2_RAM_SIZE)
                        srcPhys = 0;
                    uint32_t chunk = bytesLeft;
                    if (srcPhys + chunk > PS2_RAM_SIZE)
                        chunk = PS2_RAM_SIZE - srcPhys;
                    if (chunk == 0)
                        break;
                    processVIF0Data(srcPhys, chunk);
                    bytesLeft -= chunk;
                    srcPhys += chunk;
                }
            }
        }
    }
    auto vif1Transfers = std::move(m_pendingVif1Transfers);
    m_pendingVif1Transfers.clear();
    const bool hadVif1 = !vif1Transfers.empty();
    const bool perfVif1 = hadVif1 && msae_perf::enabled();
    const auto vif1Start = perfVif1 ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{};
    for (auto &p : vif1Transfers)
    {
        if (!p.chainData.empty())
        {
            processVIF1Data(p.chainData.data(), static_cast<uint32_t>(p.chainData.size()));
            recycleDmaChainBuf(p.chainData);
        }
        else if (p.qwc > 0)
        {
            uint32_t srcPhys = 0;
            const uint64_t bytes64 = static_cast<uint64_t>(p.qwc) * 16ull;
            uint32_t sizeBytes = (bytes64 > 0xFFFFFFFFull) ? 0xFFFFFFFFu : static_cast<uint32_t>(bytes64);
            try
            {
                srcPhys = translateAddress(p.srcAddr);
            }
            catch (const std::exception &)
            {
                continue;
            }
            if (p.fromScratchpad)
            {
                uint32_t bytesLeft = sizeBytes;
                while (bytesLeft > 0)
                {
                    if (srcPhys >= PS2_SCRATCHPAD_SIZE)
                        srcPhys = 0;
                    uint32_t chunk = bytesLeft;
                    if (srcPhys + chunk > PS2_SCRATCHPAD_SIZE)
                        chunk = PS2_SCRATCHPAD_SIZE - srcPhys;
                    if (chunk == 0)
                        break;
                    processVIF1Data(m_scratchpad + srcPhys, chunk);
                    bytesLeft -= chunk;
                    srcPhys += chunk;
                }
            }
            else
            {
                uint32_t bytesLeft = sizeBytes;
                while (bytesLeft > 0)
                {
                    if (srcPhys >= PS2_RAM_SIZE)
                        srcPhys = 0;
                    uint32_t chunk = bytesLeft;
                    if (srcPhys + chunk > PS2_RAM_SIZE)
                        chunk = PS2_RAM_SIZE - srcPhys;
                    if (chunk == 0)
                        break;
                    processVIF1Data(srcPhys, chunk);
                    bytesLeft -= chunk;
                    srcPhys += chunk;
                }
            }
        }
    }
    if (perfVif1)
    {
        const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - vif1Start).count();
        msae_perf::recordVif1(ms);
    }

    if (m_gifArbiter)
    {
        m_gifArbiter->drain();
        s_arbiterPendingCount = 0u;
    }

    static constexpr uint32_t GIF_CHANNEL = 0x1000A000;
    static constexpr uint32_t VIF0_CHANNEL = 0x10008000;
    static constexpr uint32_t VIF1_CHANNEL = 0x10009000;
    static constexpr uint32_t D_STAT = 0x1000E010u;

    auto raiseDStatChannel = [&](uint32_t channelBit)
    {
        std::lock_guard<std::mutex> dstatLock(g_dstatMutex);
        uint32_t dstat = m_ioRegisters.count(D_STAT) ? m_ioRegisters[D_STAT] : 0u;
        dstat |= (1u << channelBit);

        const uint32_t status = dstat & 0x3FFu;
        const uint32_t mask = (dstat >> 16) & 0x3FFu;
        if ((status & mask) != 0u)
            dstat |= (1u << 31);
        else
            dstat &= ~(1u << 31);

        m_ioRegisters[D_STAT] = dstat;
    };

    if (hadGif)
    {
        m_ioRegisters[GIF_CHANNEL + 0x00] &= ~0x100u;
        m_ioRegisters[GIF_CHANNEL + 0x20] = 0;
        raiseDStatChannel(2u); // GIF channel
        queueCompletedDmacCause(2u);
    }
    if (hadVif0)
    {
        m_ioRegisters[VIF0_CHANNEL + 0x00] &= ~0x100u;
        m_ioRegisters[VIF0_CHANNEL + 0x20] = 0;
        raiseDStatChannel(0u); // VIF0 channel
        queueCompletedDmacCause(0u);
    }
    if (hadVif1)
    {
        m_ioRegisters[VIF1_CHANNEL + 0x00] &= ~0x100u;
        m_ioRegisters[VIF1_CHANNEL + 0x20] = 0;
        raiseDStatChannel(1u); // VIF1 channel
        queueCompletedDmacCause(1u);
    }
}

void PS2Memory::queueCompletedDmacCause(uint32_t cause)
{
    if (t_vif1IsWorker)
    {
        t_workerDeferredDmacCauses.push_back(cause);
        return;
    }
    std::lock_guard<std::mutex> lock(m_completedDmacMutex);
    m_completedDmacCauses.push_back(cause);
    m_hasCompletedDmacCauses.store(true, std::memory_order_release);
}

std::vector<uint32_t> PS2Memory::consumeCompletedDmacCauses()
{
    std::lock_guard<std::mutex> lock(m_completedDmacMutex);
    std::vector<uint32_t> causes;
    causes.swap(m_completedDmacCauses);
    m_hasCompletedDmacCauses.store(false, std::memory_order_release);
    return causes;
}

void PS2Memory::flushMaskedPath3Packets(bool drainImmediately)
{
    ps2Vif1WorkerSync(0x10003000u);
    if (m_path3Masked || m_path3MaskedFifo.empty())
        return;

    auto emit = [&](const uint8_t *packetData, uint32_t packetSize)
    {
        if (m_gifArbiter)
        {
            m_gifArbiter->submit(GifPathId::Path3, packetData, packetSize, false);
            ++s_arbiterPendingCount;
        }
        else if (m_gifPacketCallback)
            m_gifPacketCallback(packetData, packetSize);
    };

    for (const auto &packet : m_path3MaskedFifo)
    {
        if (packet.size() >= 16u)
            emit(packet.data(), static_cast<uint32_t>(packet.size()));
    }
    m_path3MaskedFifo.clear();

    if (m_gifArbiter && drainImmediately)
    {
        m_gifArbiter->drain();
        s_arbiterPendingCount = 0u;
    }
}

void PS2Memory::submitGifPacket(GifPathId pathId, const uint8_t *data, uint32_t sizeBytes, bool drainImmediately, bool path2DirectHl)
{
    if (!data || sizeBytes < 16)
        return;

    if (pathId == GifPathId::Path3)
    {
        if (m_path3Masked)
        {
            m_path3MaskedFifo.emplace_back(data, data + sizeBytes);
            return;
        }
        flushMaskedPath3Packets(false);
    }

    if (drainImmediately && s_arbiterPendingCount == 0u && m_gifPacketCallback)
    {
        m_gifPacketCallback(data, sizeBytes);
        return;
    }

    if (m_gifArbiter)
    {
        m_gifArbiter->submit(pathId, data, sizeBytes, path2DirectHl);
        ++s_arbiterPendingCount;
    }
    else if (m_gifPacketCallback)
        m_gifPacketCallback(data, sizeBytes);

    if (m_gifArbiter && drainImmediately)
    {
        m_gifArbiter->drain();
        s_arbiterPendingCount = 0u;
    }
}

void PS2Memory::processGIFPacket(uint32_t srcPhysAddr, uint32_t qwCount)
{
    ps2Vif1WorkerSync(0x10003000u);
    if (!m_rdram || qwCount == 0)
        return;
    const uint64_t bytes64 = static_cast<uint64_t>(qwCount) * 16ull;
    uint32_t sizeBytes = (bytes64 > 0xFFFFFFFFull) ? 0xFFFFFFFFu : static_cast<uint32_t>(bytes64);
    uint32_t bytesLeft = sizeBytes;
    while (bytesLeft >= 16)
    {
        if (srcPhysAddr >= PS2_RAM_SIZE)
            srcPhysAddr = 0;
        uint32_t chunk = bytesLeft;
        if (srcPhysAddr + chunk > PS2_RAM_SIZE)
            chunk = PS2_RAM_SIZE - srcPhysAddr;
        if (chunk == 0)
            break;

        m_seenGifCopy = true;
        m_gifCopyCount.fetch_add(1, std::memory_order_relaxed);
        submitGifPacket(GifPathId::Path3, m_rdram + srcPhysAddr, chunk);

        bytesLeft -= chunk;
        srcPhysAddr += chunk;
    }
}

void PS2Memory::processGIFPacket(const uint8_t *data, uint32_t sizeBytes)
{
    ps2Vif1WorkerSync(0x10003000u);
    if (m_gifArbiter)
        submitGifPacket(GifPathId::Path3, data, sizeBytes);
    else if (m_gifPacketCallback && data && sizeBytes >= 16)
        m_gifPacketCallback(data, sizeBytes);
}

bool PS2Memory::tryProcessNativeGifImageUploadChain(GS &gs, uint32_t tadr, uint32_t chcr)
{
    ps2Vif1WorkerSync(0x1000A000u);
    static constexpr uint32_t GIF_CHANNEL = 0x1000A000u;
    static constexpr uint32_t D_STAT = 0x1000E010u;
    static constexpr uint32_t D_CTRL = 0x1000E000u;

    if (!m_rdram || !m_gsVRAM || m_path3Masked)
        return false;
    if (m_gifArbiter && !m_gifArbiter->empty())
        return false;
    if ((chcr & 0x100u) == 0u || ((chcr >> 2u) & 0x3u) != 1u)
        return false;
    if ((chcr & (1u << 7u)) != 0u || ((chcr >> 4u) & 0x3u) != 0u)
        return false;

    const auto dctrlIt = m_ioRegisters.find(D_CTRL);
    if (dctrlIt != m_ioRegisters.end() && ((dctrlIt->second & 0x1u) == 0u))
        return false;

    auto resolveContiguous = [&](uint32_t guestAddr, uint32_t bytes, const uint8_t *&out) -> bool
    {
        try
        {
            const bool scratch = isScratchpad(guestAddr);
            const uint32_t phys = translateAddress(guestAddr);
            const uint8_t *base = scratch ? m_scratchpad : m_rdram;
            const uint32_t limit = scratch ? PS2_SCRATCHPAD_SIZE : PS2_RAM_SIZE;
            if (!base || phys > limit || bytes > limit - phys)
                return false;
            out = base + phys;
            return true;
        }
        catch (const std::exception &)
        {
            return false;
        }
    };

    auto loadDmaTagAt = [&](uint32_t guestAddr, DmaTagView &out) -> bool
    {
        const uint8_t *ptr = nullptr;
        if (!resolveContiguous(guestAddr, 16u, ptr))
            return false;
        out = decodeDmaTag(loadScalar<uint64_t>(ptr, 0u, 16u, "native gif dma tag", guestAddr));
        return true;
    };

    auto decodeSetupPayload = [&](const uint8_t *payload, uint64_t (&regs)[4]) -> bool
    {
        const uint64_t tagLo = loadScalar<uint64_t>(payload, 0u, 80u, "native gif setup tag", 0u);
        const uint64_t tagHi = loadScalar<uint64_t>(payload, 8u, 80u, "native gif setup regs", 0u);
        if (gifTagNloop(tagLo) != 4u ||
            gifTagFlg(tagLo) != GIF_FMT_PACKED ||
            gifTagNreg(tagLo) != 1u ||
            (tagHi & 0xFull) != 0x0Eull)
        {
            return false;
        }

        static constexpr uint8_t kExpectedRegs[4] = {
            GS_REG_BITBLTBUF,
            GS_REG_TRXPOS,
            GS_REG_TRXREG,
            GS_REG_TRXDIR,
        };

        uint32_t offset = 16u;
        for (uint32_t i = 0; i < 4u; ++i)
        {
            regs[i] = loadScalar<uint64_t>(payload, offset, 80u, "native gif setup value", 0u);
            const uint64_t reg = loadScalar<uint64_t>(payload, offset + 8u, 80u, "native gif setup register", 0u);
            if ((reg & 0xFFu) != kExpectedRegs[i])
                return false;
            offset += 16u;
        }

        const uint32_t trxdirMode = static_cast<uint32_t>(regs[3] & 0x3ull);
        const uint32_t rrw = static_cast<uint32_t>(regs[2] & 0xFFFull);
        const uint32_t rrh = static_cast<uint32_t>((regs[2] >> 32u) & 0xFFFull);
        return trxdirMode == 0u && rrw != 0u && rrh != 0u;
    };

    DmaTagView setupTag{};
    if (!loadDmaTagAt(tadr, setupTag) ||
        setupTag.id != 1u ||
        setupTag.qwc != 5u ||
        setupTag.irq)
    {
        return false;
    }

    const uint8_t *setupPayload = nullptr;
    const uint32_t setupPayloadAddr = tadr + 16u;
    if (!resolveContiguous(setupPayloadAddr, 5u * 16u, setupPayload))
        return false;

    uint64_t setupRegs[4] = {};
    if (!decodeSetupPayload(setupPayload, setupRegs))
        return false;

    uint32_t imageTagDmaAddr = setupPayloadAddr + 5u * 16u;
    DmaTagView imageTagDma{};
    if (!loadDmaTagAt(imageTagDmaAddr, imageTagDma) ||
        imageTagDma.id != 1u ||
        imageTagDma.qwc != 1u ||
        imageTagDma.irq)
    {
        return false;
    }

    const uint8_t *imageGifTag = nullptr;
    if (!resolveContiguous(imageTagDmaAddr + 16u, 16u, imageGifTag))
        return false;

    const uint64_t imageTagLo = loadScalar<uint64_t>(imageGifTag, 0u, 16u, "native gif image tag", imageTagDmaAddr + 16u);
    if (gifTagFlg(imageTagLo) != GIF_FMT_IMAGE)
        return false;

    const uint32_t imageQwc = gifTagNloop(imageTagLo);
    if (imageQwc == 0u)
        return false;

    const uint64_t imageBytes64 = static_cast<uint64_t>(imageQwc) * 16ull;
    if (imageBytes64 > 0xFFFFFFFFull)
        return false;
    const uint32_t imageBytes = static_cast<uint32_t>(imageBytes64);

    const uint32_t payloadTagAddr = imageTagDmaAddr + 32u;
    DmaTagView payloadTag{};
    if (!loadDmaTagAt(payloadTagAddr, payloadTag) ||
        payloadTag.qwc != imageQwc ||
        payloadTag.irq)
    {
        return false;
    }

    uint32_t imageDataAddr = 0u;
    uint32_t finalTadr = payloadTagAddr;
    uint32_t lastTagUpper = payloadTag.upper;
    if (payloadTag.id == 3u || payloadTag.id == 4u)
    {
        imageDataAddr = payloadTag.addr;
        const uint32_t terminalTagAddr = payloadTagAddr + 16u;
        DmaTagView terminalTag{};
        if (!loadDmaTagAt(terminalTagAddr, terminalTag) ||
            terminalTag.qwc != 0u ||
            terminalTag.irq ||
            (terminalTag.id != 0u && terminalTag.id != 7u))
        {
            return false;
        }
        finalTadr = (terminalTag.id == 0u) ? (terminalTagAddr + 16u) : terminalTagAddr;
        lastTagUpper = terminalTag.upper;
    }
    else if (payloadTag.id == 7u)
    {
        imageDataAddr = payloadTagAddr + 16u;
        finalTadr = payloadTagAddr;
    }
    else
    {
        return false;
    }

    const uint8_t *imageData = nullptr;
    if (!resolveContiguous(imageDataAddr, imageBytes, imageData))
        return false;

    m_dmaStartCount.fetch_add(1, std::memory_order_relaxed);
    m_seenGifCopy = true;
    m_gifCopyCount.fetch_add(1, std::memory_order_relaxed);
    gs.uploadImageNative(setupRegs[0], setupRegs[1], setupRegs[2], setupRegs[3], imageData, imageBytes);

    m_ioRegisters[GIF_CHANNEL + 0x30u] = finalTadr;
    m_ioRegisters[GIF_CHANNEL + 0x40u] = 0u;
    m_ioRegisters[GIF_CHANNEL + 0x50u] = 0u;
    m_ioRegisters[GIF_CHANNEL + 0x00u] = ((chcr & 0x0000FFFFu) | (lastTagUpper << 16u)) & ~0x100u;
    m_ioRegisters[GIF_CHANNEL + 0x20u] = 0u;

    {
        std::lock_guard<std::mutex> dstatLock(g_dstatMutex);
        uint32_t dstat = m_ioRegisters.count(D_STAT) ? m_ioRegisters[D_STAT] : 0u;
        dstat |= (1u << 2u);
        const uint32_t status = dstat & 0x3FFu;
        const uint32_t mask = (dstat >> 16u) & 0x3FFu;
        if ((status & mask) != 0u)
            dstat |= (1u << 31u);
        else
            dstat &= ~(1u << 31u);
        m_ioRegisters[D_STAT] = dstat;
    }
    queueCompletedDmacCause(2u);
    return true;
}

bool PS2Memory::tryProcessNativeGifPackedChain(GS &gs, uint32_t tadr, uint32_t chcr)
{
    ps2Vif1WorkerSync(0x1000A000u);
    static constexpr uint32_t GIF_CHANNEL = 0x1000A000u;
    static constexpr uint32_t D_STAT = 0x1000E010u;
    static constexpr uint32_t D_CTRL = 0x1000E000u;

    if (!m_rdram || !m_gsVRAM || m_path3Masked)
        return false;
    if (m_gifArbiter && !m_gifArbiter->empty())
        return false;
    if ((chcr & 0x100u) == 0u || ((chcr >> 2u) & 0x3u) != 1u)
        return false;
    if ((chcr & (1u << 7u)) != 0u || ((chcr >> 4u) & 0x3u) != 0u)
        return false;

    const auto dctrlIt = m_ioRegisters.find(D_CTRL);
    if (dctrlIt != m_ioRegisters.end() && ((dctrlIt->second & 0x1u) == 0u))
        return false;

    auto resolveContiguous = [&](uint32_t guestAddr, uint32_t bytes, const uint8_t *&out) -> bool
    {
        try
        {
            const bool scratch = isScratchpad(guestAddr);
            const uint32_t phys = translateAddress(guestAddr);
            const uint8_t *base = scratch ? m_scratchpad : m_rdram;
            const uint32_t limit = scratch ? PS2_SCRATCHPAD_SIZE : PS2_RAM_SIZE;
            if (!base || phys > limit || bytes > limit - phys)
                return false;
            out = base + phys;
            return true;
        }
        catch (const std::exception &)
        {
            return false;
        }
    };

    const uint8_t *tagPtr = nullptr;
    if (!resolveContiguous(tadr, 16u, tagPtr))
        return false;

    const DmaTagView tag = decodeDmaTag(loadScalar<uint64_t>(tagPtr, 0u, 16u, "native packed gif dma tag", tadr));
    if (tag.id != 7u || tag.qwc == 0u || tag.irq)
        return false;

    const uint64_t payloadBytes64 = static_cast<uint64_t>(tag.qwc) * 16ull;
    if (payloadBytes64 > 0xFFFFFFFFull)
        return false;
    const uint32_t payloadBytes = static_cast<uint32_t>(payloadBytes64);

    const uint8_t *payload = nullptr;
    if (!resolveContiguous(tadr + 16u, payloadBytes, payload))
        return false;
    if (!gs.processNativePackedGIFPacket(payload, payloadBytes))
        return false;

    m_dmaStartCount.fetch_add(1, std::memory_order_relaxed);
    m_seenGifCopy = true;
    m_gifCopyCount.fetch_add(1, std::memory_order_relaxed);

    m_ioRegisters[GIF_CHANNEL + 0x30u] = tadr;
    m_ioRegisters[GIF_CHANNEL + 0x40u] = 0u;
    m_ioRegisters[GIF_CHANNEL + 0x50u] = 0u;
    m_ioRegisters[GIF_CHANNEL + 0x00u] = ((chcr & 0x0000FFFFu) | (tag.upper << 16u)) & ~0x100u;
    m_ioRegisters[GIF_CHANNEL + 0x20u] = 0u;

    {
        std::lock_guard<std::mutex> dstatLock(g_dstatMutex);
        uint32_t dstat = m_ioRegisters.count(D_STAT) ? m_ioRegisters[D_STAT] : 0u;
        dstat |= (1u << 2u);
        const uint32_t status = dstat & 0x3FFu;
        const uint32_t mask = (dstat >> 16u) & 0x3FFu;
        if ((status & mask) != 0u)
            dstat |= (1u << 31u);
        else
            dstat &= ~(1u << 31u);
        m_ioRegisters[D_STAT] = dstat;
    }
    queueCompletedDmacCause(2u);
    return true;
}

int PS2Memory::pollDmaRegisters()
{
    return 0;
}

uint32_t PS2Memory::readIORegister(uint32_t address)
{
    size_t timerIndex = 0u;
    uint32_t timerOffset = 0u;
    if (decodeEeTimerRegister(address, timerIndex, timerOffset))
    {
        const EeTimer &timer = m_eeTimers[timerIndex];
        switch (timerOffset)
        {
        case kEeTimerCountOffset:
            return timer.count & 0xFFFFu;
        case kEeTimerModeOffset:
            return timer.mode & (kEeTimerModeConfigMask | kEeTimerModeStatusMask);
        case kEeTimerCompareOffset:
            return timer.compare & 0xFFFFu;
        case kEeTimerHoldOffset:
            return timer.hold & 0xFFFFu;
        default:
            return 0u;
        }
    }
    vif1SyncPhys(address | 1u); // odd tag marks a read in the wait stats

    if (address == 0x1000E010u)
    {
        std::lock_guard<std::mutex> dstatLock(g_dstatMutex);
        const auto it = m_ioRegisters.find(address);
        return (it != m_ioRegisters.end()) ? it->second : 0u;
    }

    if (isGsPrivReg(address))
    {
        // NB: unreachable from read8/16/32/64 today, same reasoning as the write
        // path above; kept correct for direct callers.
        const uint32_t off = address & 7u;
        const uint32_t regOff = (address - PS2_GS_PRIV_REG_BASE) & ~0x7u;
        if (regOff == kGsCsrRegOffset)
        {
            return static_cast<uint32_t>((gs_regs.csr.load() >> (off * 8u)) & 0xFFFFFFFFull);
        }
        if (uint64_t *reg = gsRegPtr(gs_regs, address))
        {
            return static_cast<uint32_t>((*reg >> (off * 8u)) & 0xFFFFFFFFull);
        }
        return 0u;
    }

    if (address >= 0x10002000 && address <= 0x10002030)
    {
        uint32_t val = 0;
        switch (address)
        {
        case 0x10002000:
            val = m_ioRegisters[address];
            break;
        case 0x10002010:
            val = m_ioRegisters[address] & ~(1u << 31);
            break;
        case 0x10002020:
        case 0x10002030:
            val = m_ioRegisters[address];
            break;
        default:
            val = 0;
            break;
        }
        return val;
    }

    if (address == 0x10003020u) // GIF_STAT
    {
        uint32_t stat = m_ioRegisters.count(address) ? m_ioRegisters[address] : 0u;
        const uint32_t mode = m_ioRegisters.count(0x10003010u) ? m_ioRegisters[0x10003010u] : 0u;
        const uint32_t ctrl = m_ioRegisters.count(0x10003000u) ? m_ioRegisters[0x10003000u] : 0u;

        // M3R and IMT mirror GIF_MODE, PSE mirrors GIF_CTRL, and M3P is the
        // effective PATH3 mask controlled by the VIF1 MSKPATH3 command.
        stat = (stat & ~0xE0Fu) |
               (mode & 0x1u) |
               (m_path3Masked ? 0x2u : 0u) |
               (mode & 0x4u) |
               (ctrl & 0x8u);
        if (m_gifStatPath3Reads > 0u)
        {
            --m_gifStatPath3Reads;
            stat |= 0xE00u; // OPH=1 (0x200), APATH=PATH3 (0xC00)
        }
        return stat;
    }

    if (address >= 0x10000000 && address < 0x10010000)
    {
        if (address >= 0x10008000 && address < 0x1000F000)
        {
            if ((address & 0xFF) == 0x00)
            {
                if (address == 0x10009000u && vif1Stats().on)
                    ++vif1Stats().chcrReads;
                if (address == 0x1000E000u && false)
                    ++vif1Stats().dstatReads;
                uint32_t channelStatus = m_ioRegisters[address] & ~0x100u;
                m_ioRegisters[address] = channelStatus;
                return channelStatus;
            }
        }

        if (address >= 0x10000200 && address < 0x10000300)
        {
            return 0;
        }

        if (address >= 0x1000F200 && address <= 0x1000F260)
        {
            if (address == 0x1000F230)
            {
                return 0x60000;
            }
            if (address == 0x1000F240)
            {
                return 0xF0000002;
            }
            return 0;
        }
    }

    auto it = m_ioRegisters.find(address);
    if (it != m_ioRegisters.end())
    {
        return it->second;
    }

    return 0;
}

void PS2Memory::registerCodeRegion(uint32_t start, uint32_t end)
{
    if (end <= start)
    {
        std::cerr << "Ignoring invalid code region: start=0x" << std::hex << start
                  << " end=0x" << end << std::dec << std::endl;
        return;
    }

    if ((end - start) > PS2_RAM_SIZE)
    {
        std::cerr << "Ignoring oversized code region: start=0x" << std::hex << start
                  << " end=0x" << end << std::dec << std::endl;
        return;
    }

    for (const auto &existing : m_codeRegions)
    {
        if (existing.start == start && existing.end == end)
        {
            return;
        }
    }

    CodeRegion region;
    region.start = start;
    region.end = end;

    size_t sizeInWords = (end - start + 3u) / 4u;
    region.modified.resize(sizeInWords, false);

    m_codeRegions.push_back(region);
    RUNTIME_LOG("Registered code region: " << std::hex << start << " - " << end << std::dec);
}

bool PS2Memory::isAddressInRegion(uint32_t address, const CodeRegion &region)
{
    return (address >= region.start && address < region.end);
}

bool PS2Memory::isCodeAddress(uint32_t address) const
{
    for (const auto &region : m_codeRegions)
    {
        if (address >= region.start && address < region.end)
        {
            return true;
        }
    }
    return false;
}

void PS2Memory::markModified(uint32_t address, uint32_t size)
{
    if (size == 0)
    {
        return;
    }

    const uint64_t writeEnd = static_cast<uint64_t>(address) + static_cast<uint64_t>(size);
    for (auto &region : m_codeRegions)
    {
        const uint64_t regionStart = region.start;
        const uint64_t regionEnd = region.end;
        if (writeEnd <= regionStart || static_cast<uint64_t>(address) >= regionEnd)
        {
            continue;
        }

        uint32_t overlapStart = static_cast<uint32_t>(std::max<uint64_t>(address, regionStart));
        uint32_t overlapEnd = static_cast<uint32_t>(std::min<uint64_t>(writeEnd, regionEnd));

        for (uint32_t addr = overlapStart; addr < overlapEnd; addr += 4)
        {
            size_t bitIndex = (addr - region.start) / 4;
            if (bitIndex < region.modified.size())
            {
                region.modified[bitIndex] = true;
                RUNTIME_LOG("Marked code at " << std::hex << addr << std::dec << " as modified");
            }
        }
    }
}

bool PS2Memory::isCodeModified(uint32_t address, uint32_t size)
{
    if (size == 0)
    {
        return false;
    }

    const uint64_t writeEnd = static_cast<uint64_t>(address) + static_cast<uint64_t>(size);
    for (const auto &region : m_codeRegions)
    {
        const uint64_t regionStart = region.start;
        const uint64_t regionEnd = region.end;
        if (writeEnd <= regionStart || static_cast<uint64_t>(address) >= regionEnd)
        {
            continue;
        }

        uint32_t overlapStart = static_cast<uint32_t>(std::max<uint64_t>(address, regionStart));
        uint32_t overlapEnd = static_cast<uint32_t>(std::min<uint64_t>(writeEnd, regionEnd));

        for (uint32_t addr = overlapStart; addr < overlapEnd; addr += 4)
        {
            size_t bitIndex = (addr - region.start) / 4;
            if (bitIndex < region.modified.size() && region.modified[bitIndex])
            {
                return true; // Found modified code
            }
        }
    }

    return false; // No modifications found
}

void PS2Memory::clearModifiedFlag(uint32_t address, uint32_t size)
{
    if (size == 0)
    {
        return;
    }

    const uint64_t writeEnd = static_cast<uint64_t>(address) + static_cast<uint64_t>(size);
    for (auto &region : m_codeRegions)
    {
        const uint64_t regionStart = region.start;
        const uint64_t regionEnd = region.end;
        if (writeEnd <= regionStart || static_cast<uint64_t>(address) >= regionEnd)
        {
            continue;
        }

        uint32_t overlapStart = static_cast<uint32_t>(std::max<uint64_t>(address, regionStart));
        uint32_t overlapEnd = static_cast<uint32_t>(std::min<uint64_t>(writeEnd, regionEnd));

        for (uint32_t addr = overlapStart; addr < overlapEnd; addr += 4)
        {
            size_t bitIndex = (addr - region.start) / 4;
            if (bitIndex < region.modified.size())
            {
                region.modified[bitIndex] = false;
            }
        }
    }
}
