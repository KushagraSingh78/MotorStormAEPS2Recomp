#include "MiniTest.h"
#include "ps2_runtime.h"
#include "ps2_syscalls.h"
#include "runtime/ee_scheduler.h"

#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <exception>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

using namespace ps2_syscalls;

void ps2InstallVif1AsyncIrqHandler(PS2Runtime *runtime, uint32_t handlerPc, bool (*fn)(PS2Memory &));
void ps2SetVif1AsyncForceEnabled(int mode);
void ps2Vif1WorkerSync(uint32_t tag);
void ps2Vif1WorkerStop();

namespace
{
    constexpr int KE_OK = 0;
    constexpr int KE_EVF_COND = -421;

    constexpr uint32_t WEF_OR = 1u;
    constexpr uint32_t WEF_CLEAR = 0x10u;
    constexpr uint32_t WEF_CLEAR_ALL = 0x20u;

    struct Ps2EventFlagInfo
    {
        uint32_t attr;
        uint32_t option;
        uint32_t initBits;
        uint32_t currBits;
        int32_t numThreads;
        int32_t reserved1;
        int32_t reserved2;
    };

    static_assert(sizeof(Ps2EventFlagInfo) == 28u, "Unexpected Ps2EventFlagInfo layout.");

    struct TestEnv
    {
        std::vector<uint8_t> rdram;
        PS2Runtime runtime;

        TestEnv() : rdram(PS2_RAM_SIZE, 0u)
        {
        }
    };

    std::atomic<uint32_t> g_lastIntcArg{0u};
    constexpr uint32_t kIdleVSyncWaitPc = 0x00160000u;
    constexpr uint32_t kVSyncWaitPc = 0x00160100u;
    constexpr uint32_t kVSyncResumePc = 0x00160110u;
    constexpr uint32_t kIrqWaitPc = 0x00160200u;
    constexpr uint32_t kIrqResumePc = 0x00160210u;
    constexpr uint32_t kIntcHandlerPc = 0x00160220u;
    constexpr uint32_t kIrqStackWaitPc = 0x00160230u;
    constexpr uint32_t kIrqStackResumePc = 0x00160240u;
    constexpr uint32_t kIrqStackHandlerPc = 0x00160250u;
    constexpr uint32_t kIrqRegistrationSp = 0x001E0000u;
    constexpr uint32_t kIrqRegistrationGuardAddr = kIrqRegistrationSp - 16u;
    constexpr uint32_t kISemaWaitPc = 0x00160300u;
    constexpr uint32_t kISemaResumePc = 0x00160310u;
    constexpr uint32_t kISemaDriverPc = 0x00160320u;
    constexpr uint32_t kISemaHandlerPc = 0x00160330u;
    constexpr uint32_t kEventWaitPc = 0x00160400u;
    constexpr uint32_t kEventResumePc = 0x00160410u;
    constexpr uint32_t kEventProducerPc = 0x00160420u;
    constexpr uint32_t kTimer2WaitPc = 0x00160500u;
    constexpr uint32_t kTimer2ResumePc = 0x00160510u;
    constexpr uint32_t kTimer2HandlerPc = 0x00160520u;
    constexpr uint32_t kInvocationQueuePc = 0x00160530u;
    constexpr uint32_t kInvocationQueueResumePc = 0x00160540u;
    constexpr uint32_t kInvocationQueueHandlerPc = 0x00160550u;
    constexpr uint32_t kAsyncVif1NativeIrqPc = 0x00160600u;
    constexpr uint32_t kAsyncVif1DmacHandlerPc = 0x00160610u;
    constexpr uint32_t kAsyncVif1DriverPc = 0x00160620u;
    constexpr uint32_t kAsyncVif1ResumePc = 0x00160630u;
    constexpr uint32_t kAsyncVif1AltIrqPc = 0x00160640u;
    constexpr uint32_t kAsyncVif1ChurnDriverPc = 0x00160650u;
    constexpr uint32_t kAsyncVif1ChainAddr = 0x00050000u;

    constexpr uint32_t kTimer2Count = 0x10001000u;
    constexpr uint32_t kTimer2Mode = 0x10001010u;
    constexpr uint32_t kTimer2Compare = 0x10001020u;
    constexpr uint32_t kTimerModeBusClockDiv256 = 2u;
    constexpr uint32_t kTimerModeCue = 1u << 7u;
    constexpr uint32_t kTimerModeCmpe = 1u << 8u;
    constexpr uint32_t kTimerModeEquf = 1u << 10u;

    constexpr uint32_t kVSyncFlagAddr = 0x1800u;
    constexpr uint32_t kVSyncTickAddr = 0x1810u;
    constexpr uint32_t kEventResultAddr = 0x1820u;

    std::vector<int> g_dispatchTrace;
    int g_testSemaphoreId = 0;
    int g_testEventFlagId = 0;
    int32_t g_resumedResult = 0;
    uint32_t g_vsyncFlag = 0;
    uint64_t g_vsyncTick = 0;
    uint64_t g_vsyncCsr = 0;
    std::atomic<bool> g_timer2Resumed{false};
    uint32_t g_irqObservedSp = 0u;
    uint32_t g_invocationQueueRuns = 0u;
    uint32_t g_invocationQueueSp = 0u;
    bool g_invocationQueueSpChanged = false;

    std::atomic<uint32_t> g_asyncVif1NativeCount{0u};
    std::atomic<uint32_t> g_asyncVif1DmacCount{0u};
    std::atomic<uint32_t> g_asyncVif1AltIrqCount{0u};
    std::atomic<uint32_t> g_asyncVif1CompletedIters{0u};
    int g_asyncVif1SemaId = 0;
    uint32_t g_asyncVif1TargetIters = 0u;
    int g_asyncVif1InstalledHandlerId = 0;
    uint32_t g_asyncVif1ChurnStep = 0u;

    void setRegU32(R5900Context &ctx, int reg, uint32_t value)
    {
        ctx.r[reg] = _mm_set_epi64x(0, static_cast<int64_t>(value));
    }

    int32_t getRegS32(const R5900Context &ctx, int reg)
    {
        return static_cast<int32_t>(::getRegU32(&ctx, reg));
    }

    bool callSyscall(uint32_t syscallNumber, uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        return dispatchNumericSyscall(syscallNumber, rdram, ctx, runtime);
    }

    void writeGuestU32(uint8_t *rdram, uint32_t addr, uint32_t value)
    {
        std::memcpy(rdram + addr, &value, sizeof(value));
    }

    uint32_t readGuestU32(const uint8_t *rdram, uint32_t addr)
    {
        uint32_t value = 0;
        std::memcpy(&value, rdram + addr, sizeof(value));
        return value;
    }

    uint64_t readGuestU64(const uint8_t *rdram, uint32_t addr)
    {
        uint64_t value = 0;
        std::memcpy(&value, rdram + addr, sizeof(value));
        return value;
    }

    template <typename Predicate>
    bool waitUntil(Predicate pred, std::chrono::milliseconds timeout)
    {
        const auto deadline = std::chrono::steady_clock::now() + timeout;
        while (std::chrono::steady_clock::now() < deadline)
        {
            if (pred())
            {
                return true;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        return pred();
    }

    void cleanupRuntime(TestEnv &env)
    {
        env.runtime.requestStop();
    }

    void idleVSyncWait(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        WaitVSyncTick(rdram, ctx, runtime, -1);
    }

    void schedulerVSyncWait(uint8_t *, R5900Context *ctx, PS2Runtime *runtime)
    {
        EeScheduler &scheduler = runtime->eeScheduler();
        scheduler.setVSyncFlag(kVSyncFlagAddr, kVSyncTickAddr);
        ctx->pc = kVSyncResumePc;
        scheduler.waitVSync(scheduler.currentVSyncTick());
    }

    void schedulerVSyncResume(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        g_vsyncFlag = readGuestU32(rdram, kVSyncFlagAddr);
        g_vsyncTick = readGuestU64(rdram, kVSyncTickAddr);
        g_vsyncCsr = runtime->memory().gs().csr.load(std::memory_order_acquire);
        g_resumedResult = getRegS32(*ctx, 2);
        ctx->pc = 0u;
        runtime->requestStop();
    }

    void schedulerIntcHandler(uint8_t *, R5900Context *ctx, PS2Runtime *)
    {
        g_dispatchTrace.push_back(2);
        g_lastIntcArg.store(getRegU32(ctx, 5), std::memory_order_relaxed);
        ctx->pc = 0u;
    }

    void schedulerIrqWait(uint8_t *, R5900Context *ctx, PS2Runtime *runtime)
    {
        g_dispatchTrace.push_back(1);
        EeScheduler &scheduler = runtime->eeScheduler();
        scheduler.addIrqHandler(false, 2u, kIntcHandlerPc, true, 0xCAFEu, 0u, 0u);
        ctx->pc = kIrqResumePc;
        scheduler.waitVSync(scheduler.currentVSyncTick());
    }

    void schedulerIrqResume(uint8_t *, R5900Context *ctx, PS2Runtime *runtime)
    {
        g_dispatchTrace.push_back(3);
        ctx->pc = 0u;
        runtime->requestStop();
    }

    void schedulerIrqStackHandler(uint8_t *rdram, R5900Context *ctx, PS2Runtime *)
    {
        g_irqObservedSp = getRegU32(ctx, 29);
        const uint64_t clobber = 0u;
        std::memcpy(rdram + g_irqObservedSp - sizeof(clobber), &clobber, sizeof(clobber));
        ctx->pc = 0u;
    }

    void schedulerIrqStackWait(uint8_t *, R5900Context *ctx, PS2Runtime *runtime)
    {
        EeScheduler &scheduler = runtime->eeScheduler();
        scheduler.addIrqHandler(false,
                                2u,
                                kIrqStackHandlerPc,
                                true,
                                0u,
                                0u,
                                kIrqRegistrationSp);
        ctx->pc = kIrqStackResumePc;
        scheduler.waitVSync(scheduler.currentVSyncTick());
    }

    void schedulerIrqStackResume(uint8_t *, R5900Context *ctx, PS2Runtime *runtime)
    {
        ctx->pc = 0u;
        runtime->requestStop();
    }

    void schedulerISemaHandler(uint8_t *, R5900Context *ctx, PS2Runtime *runtime)
    {
        g_dispatchTrace.push_back(3);
        runtime->eeScheduler().signalSemaphore(g_testSemaphoreId, true);
        g_dispatchTrace.push_back(4);
        ctx->pc = 0u;
    }

    void schedulerISemaDriver(uint8_t *, R5900Context *ctx, PS2Runtime *runtime)
    {
        g_dispatchTrace.push_back(2);
        ctx->pc = 0u;
        runtime->eeScheduler().dispatchIrq(true, 5u);
    }

    void schedulerISemaWait(uint8_t *, R5900Context *ctx, PS2Runtime *runtime)
    {
        g_dispatchTrace.push_back(1);
        EeScheduler &scheduler = runtime->eeScheduler();
        g_testSemaphoreId = scheduler.createSemaphore(0, 1, 0u, 0u);
        scheduler.addIrqHandler(true, 5u, kISemaHandlerPc, true, 0u, 0u, 0u);

        EeThreadCreateParams driver{};
        driver.entry = kISemaDriverPc;
        driver.stack = 0x1C000u;
        driver.stackSize = 0x1000u;
        driver.priority = 10;
        const int driverId = scheduler.createThread(driver);
        scheduler.startThread(driverId, 0u, *ctx, false);

        ctx->pc = kISemaResumePc;
        scheduler.waitSemaphore(g_testSemaphoreId);
    }

    void schedulerISemaResume(uint8_t *, R5900Context *ctx, PS2Runtime *runtime)
    {
        g_dispatchTrace.push_back(5);
        g_resumedResult = getRegS32(*ctx, 2);
        ctx->pc = 0u;
        runtime->requestStop();
    }

    void schedulerEventProducer(uint8_t *, R5900Context *ctx, PS2Runtime *runtime)
    {
        g_dispatchTrace.push_back(2);
        ctx->pc = 0u;
        runtime->eeScheduler().setEventFlag(g_testEventFlagId, 0x6u, false);
        runtime->eeScheduler().transferIfRequested(false);
    }

    void schedulerEventWait(uint8_t *, R5900Context *ctx, PS2Runtime *runtime)
    {
        g_dispatchTrace.push_back(1);
        EeScheduler &scheduler = runtime->eeScheduler();
        g_testEventFlagId = scheduler.createEventFlag(0u, 0u, 0u);

        EeThreadCreateParams producer{};
        producer.entry = kEventProducerPc;
        producer.stack = 0x1D000u;
        producer.stackSize = 0x1000u;
        producer.priority = 10;
        const int producerId = scheduler.createThread(producer);
        scheduler.startThread(producerId, 0u, *ctx, false);

        ctx->pc = kEventResumePc;
        scheduler.waitEventFlag(g_testEventFlagId, 0x2u, WEF_OR | WEF_CLEAR, kEventResultAddr);
    }

    void schedulerEventResume(uint8_t *, R5900Context *ctx, PS2Runtime *runtime)
    {
        g_dispatchTrace.push_back(3);
        g_resumedResult = getRegS32(*ctx, 2);
        ctx->pc = 0u;
        runtime->requestStop();
    }

    void schedulerTimer2Handler(uint8_t *, R5900Context *ctx, PS2Runtime *runtime)
    {
        g_dispatchTrace.push_back(2);
        PS2Memory &memory = runtime->memory();
        memory.writeIORegister(kTimer2Mode, memory.readIORegister(kTimer2Mode) | kTimerModeEquf);
        runtime->eeScheduler().signalSemaphore(g_testSemaphoreId, true);
        ctx->pc = 0u;
    }

    void schedulerTimer2Wait(uint8_t *, R5900Context *ctx, PS2Runtime *runtime)
    {
        g_dispatchTrace.push_back(1);
        EeScheduler &scheduler = runtime->eeScheduler();
        g_testSemaphoreId = scheduler.createSemaphore(0, 1, 0u, 0u);
        scheduler.addIrqHandler(false, 11u, kTimer2HandlerPc, true, 0u, 0u, 0u);

        PS2Memory &memory = runtime->memory();
        memory.writeIORegister(kTimer2Count, 0u);
        memory.writeIORegister(kTimer2Compare, 8u);
        memory.writeIORegister(kTimer2Mode,
                               kTimerModeBusClockDiv256 | kTimerModeCue | kTimerModeCmpe | kTimerModeEquf);

        ctx->pc = kTimer2ResumePc;
        scheduler.waitSemaphore(g_testSemaphoreId);
    }

    void schedulerTimer2Resume(uint8_t *, R5900Context *ctx, PS2Runtime *runtime)
    {
        g_dispatchTrace.push_back(3);
        g_resumedResult = getRegS32(*ctx, 2);
        g_timer2Resumed.store(true, std::memory_order_release);
        ctx->pc = 0u;
        runtime->requestStop();
    }

    void schedulerInvocationQueueHandler(uint8_t *, R5900Context *ctx, PS2Runtime *)
    {
        const uint32_t sp = getRegU32(ctx, 29);
        if (g_invocationQueueSp == 0u)
        {
            g_invocationQueueSp = sp;
        }
        else if (g_invocationQueueSp != sp)
        {
            g_invocationQueueSpChanged = true;
        }
        ++g_invocationQueueRuns;
        ctx->pc = 0u;
    }

    void schedulerQueueManyInvocations(uint8_t *, R5900Context *ctx, PS2Runtime *runtime)
    {
        constexpr uint32_t kInvocationCount = 96u;
        EeScheduler &scheduler = runtime->eeScheduler();
        for (uint32_t i = 0u; i < kInvocationCount; ++i)
        {
            GuestInvocation invocation{};
            invocation.kind = GuestInvocationKind::Interrupt;
            invocation.tag = i;
            invocation.context.pc = kInvocationQueueHandlerPc;
            setRegU32(invocation.context, 31, 0u);
            scheduler.queueInvocation(std::move(invocation));
        }
        ctx->pc = kInvocationQueueResumePc;
    }

    void schedulerInvocationQueueResume(uint8_t *, R5900Context *ctx, PS2Runtime *runtime)
    {
        ctx->pc = 0u;
        runtime->requestStop();
    }
}

void register_ps2_runtime_interrupt_tests()
{
    MiniTest::Case("PS2RuntimeInterrupt", [](TestCase &tc)
    {
        tc.Run("negative interrupt-safe EE syscall ids dispatch", [](TestCase &t)
        {
            TestEnv env;

            constexpr uint32_t kEventParamAddr = 0x1200u;
            constexpr uint32_t kStatusAddr = 0x1210u;

            const uint32_t eventParam[3] = {
                0u,
                0u,
                0u
            };
            std::memcpy(env.rdram.data() + kEventParamAddr, eventParam, sizeof(eventParam));

            R5900Context createCtx{};
            setRegU32(createCtx, 4, kEventParamAddr);
            CreateEventFlag(env.rdram.data(), &createCtx, &env.runtime);
            const int32_t eid = getRegS32(createCtx, 2);
            t.IsTrue(eid > 0, "CreateEventFlag should return a valid event id");

            R5900Context disableIntcCtx{};
            setRegU32(disableIntcCtx, 4, 2u);
            t.IsTrue(callSyscall(static_cast<uint32_t>(-0x1B), env.rdram.data(), &disableIntcCtx, &env.runtime),
                     "negative iDisableIntc syscall id should dispatch");
            t.Equals(getRegS32(disableIntcCtx, 2), KE_OK, "negative iDisableIntc should return KE_OK");

            R5900Context enableIntcCtx{};
            setRegU32(enableIntcCtx, 4, 2u);
            t.IsTrue(callSyscall(static_cast<uint32_t>(-0x1A), env.rdram.data(), &enableIntcCtx, &env.runtime),
                     "negative iEnableIntc syscall id should dispatch");
            t.Equals(getRegS32(enableIntcCtx, 2), KE_OK, "negative iEnableIntc should return KE_OK");

            R5900Context disableDmacCtx{};
            setRegU32(disableDmacCtx, 4, 5u);
            t.IsTrue(callSyscall(static_cast<uint32_t>(-0x1D), env.rdram.data(), &disableDmacCtx, &env.runtime),
                     "negative iDisableDmac syscall id should dispatch");
            t.Equals(getRegS32(disableDmacCtx, 2), KE_OK, "negative iDisableDmac should return KE_OK");

            R5900Context enableDmacCtx{};
            setRegU32(enableDmacCtx, 4, 5u);
            t.IsTrue(callSyscall(static_cast<uint32_t>(-0x1C), env.rdram.data(), &enableDmacCtx, &env.runtime),
                     "negative iEnableDmac syscall id should dispatch");
            t.Equals(getRegS32(enableDmacCtx, 2), KE_OK, "negative iEnableDmac should return KE_OK");

            R5900Context setEventFlagCtx{};
            setRegU32(setEventFlagCtx, 4, static_cast<uint32_t>(eid));
            setRegU32(setEventFlagCtx, 5, 0x6u);
            t.IsTrue(callSyscall(static_cast<uint32_t>(-0x53), env.rdram.data(), &setEventFlagCtx, &env.runtime),
                     "negative iSetEventFlag syscall id should dispatch");
            t.Equals(getRegS32(setEventFlagCtx, 2), KE_OK, "negative iSetEventFlag should return KE_OK");

            R5900Context referCtx{};
            setRegU32(referCtx, 4, static_cast<uint32_t>(eid));
            setRegU32(referCtx, 5, kStatusAddr);
            ReferEventFlagStatus(env.rdram.data(), &referCtx, &env.runtime);
            t.Equals(getRegS32(referCtx, 2), KE_OK, "ReferEventFlagStatus should succeed after iSetEventFlag");
            t.Equals(readGuestU32(env.rdram.data(), kStatusAddr + 12u), 0x6u,
                     "negative iSetEventFlag should publish the requested bits");

            R5900Context deleteCtx{};
            setRegU32(deleteCtx, 4, static_cast<uint32_t>(eid));
            DeleteEventFlag(env.rdram.data(), &deleteCtx, &env.runtime);

            cleanupRuntime(env);
        });

        tc.Run("PollEventFlag WEF_CLEAR clears only matched bits", [](TestCase &t)
        {
            TestEnv env;

            constexpr uint32_t kParamAddr = 0x1400u;
            constexpr uint32_t kResBitsAddr = 0x1410u;
            constexpr uint32_t kStatusAddr = 0x1420u;

            const uint32_t eventParam[3] = {
                0u, // attr
                0u, // option
                0x7u // init bits: 0b111
            };
            std::memcpy(env.rdram.data() + kParamAddr, eventParam, sizeof(eventParam));

            R5900Context createCtx{};
            setRegU32(createCtx, 4, kParamAddr);
            CreateEventFlag(env.rdram.data(), &createCtx, &env.runtime);
            const int32_t eid = getRegS32(createCtx, 2);
            t.IsTrue(eid > 0, "CreateEventFlag should return a valid id");

            R5900Context pollCtx{};
            setRegU32(pollCtx, 4, static_cast<uint32_t>(eid));
            setRegU32(pollCtx, 5, 0x1u);
            setRegU32(pollCtx, 6, WEF_OR | WEF_CLEAR);
            setRegU32(pollCtx, 7, kResBitsAddr);
            PollEventFlag(env.rdram.data(), &pollCtx, &env.runtime);
            t.Equals(getRegS32(pollCtx, 2), KE_OK, "PollEventFlag should succeed when condition is met");
            t.Equals(readGuestU32(env.rdram.data(), kResBitsAddr), 0x7u, "PollEventFlag should report bits before clear");

            R5900Context referCtx{};
            setRegU32(referCtx, 4, static_cast<uint32_t>(eid));
            setRegU32(referCtx, 5, kStatusAddr);
            ReferEventFlagStatus(env.rdram.data(), &referCtx, &env.runtime);
            t.Equals(getRegS32(referCtx, 2), KE_OK, "ReferEventFlagStatus should succeed");

            Ps2EventFlagInfo info{};
            std::memcpy(&info, env.rdram.data() + kStatusAddr, sizeof(info));
            t.Equals(info.currBits, 0x6u, "WEF_CLEAR should clear only requested bits, not all bits");

            R5900Context pollMissCtx{};
            setRegU32(pollMissCtx, 4, static_cast<uint32_t>(eid));
            setRegU32(pollMissCtx, 5, 0x1u);
            setRegU32(pollMissCtx, 6, WEF_OR);
            setRegU32(pollMissCtx, 7, 0u);
            PollEventFlag(env.rdram.data(), &pollMissCtx, &env.runtime);
            t.Equals(getRegS32(pollMissCtx, 2), KE_EVF_COND,
                     "after clearing bit 0, polling for bit 0 should fail condition");

            R5900Context deleteCtx{};
            setRegU32(deleteCtx, 4, static_cast<uint32_t>(eid));
            DeleteEventFlag(env.rdram.data(), &deleteCtx, &env.runtime);
            t.Equals(getRegS32(deleteCtx, 2), KE_OK, "DeleteEventFlag should succeed");

            cleanupRuntime(env);
        });

        tc.Run("VBlank deadline resumes the waiter and publishes flag tick and FIELD atomically", [](TestCase &t)
        {
            TestEnv env;
            t.IsTrue(env.runtime.memory().initialize(), "runtime memory initialize should succeed");
            env.runtime.registerFunction(kVSyncWaitPc, schedulerVSyncWait);
            env.runtime.registerFunction(kVSyncResumePc, schedulerVSyncResume);

            g_resumedResult = -1;
            g_vsyncFlag = 0u;
            g_vsyncTick = 0u;
            g_vsyncCsr = 0u;
            R5900Context mainContext{};
            mainContext.pc = kVSyncWaitPc;
            env.runtime.eeScheduler().reset(env.rdram.data(), mainContext);
            env.runtime.eeScheduler().run();

            t.Equals(g_vsyncFlag, 1u, "VBlank start should set the registered guest flag");
            t.Equals(g_vsyncTick, 1ull, "the first centralized VBlank deadline should publish tick one");
            t.Equals(g_resumedResult, 0, "the first VBlank field should return even-field parity");
            t.Equals(g_vsyncCsr & 0x2000ull, 0x2000ull,
                     "the first VBlank should publish GS CSR.FIELD before resuming guest code");
        });

        tc.Run("VBlank IRQ invocation completes before the resumed base context", [](TestCase &t)
        {
            TestEnv env;
            env.runtime.registerFunction(kIrqWaitPc, schedulerIrqWait);
            env.runtime.registerFunction(kIrqResumePc, schedulerIrqResume);
            env.runtime.registerFunction(kIntcHandlerPc, schedulerIntcHandler);

            g_dispatchTrace.clear();
            g_lastIntcArg.store(0u, std::memory_order_relaxed);
            R5900Context mainContext{};
            mainContext.pc = kIrqWaitPc;
            env.runtime.eeScheduler().reset(env.rdram.data(), mainContext);
            env.runtime.eeScheduler().run();

            const std::vector<int> expected{1, 2, 3};
            t.IsTrue(g_dispatchTrace == expected,
                     "the dispatcher should run wait, IRQ frame, then the resumed base context in exact order");
            t.Equals(g_lastIntcArg.load(std::memory_order_relaxed), 0xCAFEu,
                     "the IRQ frame should receive its registered argument");
        });

        tc.Run("IRQ callbacks use an isolated invocation stack", [](TestCase &t)
        {
            TestEnv env;
            env.runtime.registerFunction(kIrqStackWaitPc, schedulerIrqStackWait);
            env.runtime.registerFunction(kIrqStackResumePc, schedulerIrqStackResume);
            env.runtime.registerFunction(kIrqStackHandlerPc, schedulerIrqStackHandler);

            constexpr uint64_t guard = 0x1122334455667788ull;
            std::memcpy(env.rdram.data() + kIrqRegistrationGuardAddr, &guard, sizeof(guard));
            g_irqObservedSp = 0u;

            R5900Context mainContext{};
            mainContext.pc = kIrqStackWaitPc;
            env.runtime.eeScheduler().reset(env.rdram.data(), mainContext);
            env.runtime.eeScheduler().run();

            uint64_t guardAfter = 0u;
            std::memcpy(&guardAfter,
                        env.rdram.data() + kIrqRegistrationGuardAddr,
                        sizeof(guardAfter));
            t.IsTrue(g_irqObservedSp != 0u && g_irqObservedSp != kIrqRegistrationSp,
                     "IRQ handler must not reuse the transient stack captured at registration");
            t.Equals(guardAfter, guard,
                     "IRQ handler stack writes must not clobber the registering thread's live frame");
        });

        tc.Run("pending async callbacks execute sequentially on a reusable invocation stack", [](TestCase &t)
        {
            TestEnv env;
            env.runtime.registerFunction(kInvocationQueuePc, schedulerQueueManyInvocations);
            env.runtime.registerFunction(kInvocationQueueResumePc, schedulerInvocationQueueResume);
            env.runtime.registerFunction(kInvocationQueueHandlerPc, schedulerInvocationQueueHandler);

            g_invocationQueueRuns = 0u;
            g_invocationQueueSp = 0u;
            g_invocationQueueSpChanged = false;

            R5900Context mainContext{};
            mainContext.pc = kInvocationQueuePc;
            env.runtime.eeScheduler().reset(env.rdram.data(), mainContext);

            bool exhausted = false;
            try
            {
                env.runtime.eeScheduler().run();
            }
            catch (const std::runtime_error &error)
            {
                exhausted = std::string_view(error.what()) == "EE invocation stack space exhausted";
            }

            t.IsFalse(exhausted, "queued callbacks must not consume one invocation stack per pending item");
            t.Equals(g_invocationQueueRuns, 96u, "every queued callback should execute exactly once");
            t.IsFalse(g_invocationQueueSpChanged, "sequential callbacks should reuse the same stack depth");
        });

        tc.Run("iSignalSema defers selection until IRQ return", [](TestCase &t)
        {
            TestEnv env;
            env.runtime.registerFunction(kISemaWaitPc, schedulerISemaWait);
            env.runtime.registerFunction(kISemaResumePc, schedulerISemaResume);
            env.runtime.registerFunction(kISemaDriverPc, schedulerISemaDriver);
            env.runtime.registerFunction(kISemaHandlerPc, schedulerISemaHandler);

            g_dispatchTrace.clear();
            g_resumedResult = -1;
            R5900Context mainContext{};
            mainContext.pc = kISemaWaitPc;
            env.runtime.eeScheduler().reset(env.rdram.data(), mainContext);
            env.runtime.eeScheduler().run();

            const std::vector<int> expected{1, 2, 3, 4, 5};
            t.IsTrue(g_dispatchTrace == expected,
                     "iSignalSema should make the waiter ready but finish the IRQ frame before selecting it");
            t.Equals(g_resumedResult, g_testSemaphoreId,
                     "the resumed waiter should receive the semaphore id from the direct FIFO handoff");
            const EeSemaphore *semaphore = env.runtime.eeScheduler().semaphore(g_testSemaphoreId);
            t.IsTrue(semaphore != nullptr, "the signaled semaphore should still exist");
            if (semaphore)
            {
                t.Equals(semaphore->count, 0, "direct handoff must not increment the semaphore count");
                t.Equals(static_cast<uint32_t>(semaphore->waiters.size()), 0u,
                         "the awakened waiter must be removed from the semaphore queue");
            }
        });

        tc.Run("event-flag completion writes observed bits before strict-priority resume", [](TestCase &t)
        {
            TestEnv env;
            env.runtime.registerFunction(kEventWaitPc, schedulerEventWait);
            env.runtime.registerFunction(kEventResumePc, schedulerEventResume);
            env.runtime.registerFunction(kEventProducerPc, schedulerEventProducer);

            g_dispatchTrace.clear();
            g_resumedResult = -1;
            R5900Context mainContext{};
            mainContext.pc = kEventWaitPc;
            env.runtime.eeScheduler().reset(env.rdram.data(), mainContext);
            env.runtime.eeScheduler().run();

            const std::vector<int> expected{1, 2, 3};
            t.IsTrue(g_dispatchTrace == expected,
                     "the higher-priority event waiter should resume at the producer scheduling point");
            t.Equals(g_resumedResult, KE_OK, "the resumed event waiter should receive KE_OK");
            t.Equals(readGuestU32(env.rdram.data(), kEventResultAddr), 0x6u,
                     "the event output should contain the bits observed before clear mode is applied");
            const EeEventFlag *flag = env.runtime.eeScheduler().eventFlag(g_testEventFlagId);
            t.IsTrue(flag != nullptr, "the event flag should still exist");
            if (flag)
            {
                t.Equals(flag->bits, 0x4u, "WEF_CLEAR should remove only the requested matched bit");
            }
        });

        tc.Run("EE Timer2 compare IRQ wakes a DelayThread-style semaphore wait", [](TestCase &t)
        {
            TestEnv env;
            t.IsTrue(env.runtime.memory().initialize(), "runtime memory initialize should succeed");
            env.runtime.registerFunction(kTimer2WaitPc, schedulerTimer2Wait);
            env.runtime.registerFunction(kTimer2ResumePc, schedulerTimer2Resume);
            env.runtime.registerFunction(kTimer2HandlerPc, schedulerTimer2Handler);

            g_dispatchTrace.clear();
            g_resumedResult = -1;
            g_timer2Resumed.store(false, std::memory_order_release);
            R5900Context mainContext{};
            mainContext.pc = kTimer2WaitPc;
            std::atomic<bool> schedulerThrew{false};
            std::thread gameThread([&]()
            {
                try
                {
                    env.runtime.eeScheduler().reset(env.rdram.data(), mainContext);
                    env.runtime.eeScheduler().run();
                }
                catch (...)
                {
                    schedulerThrew.store(true, std::memory_order_release);
                }
            });

            const bool resumed = waitUntil([]()
            {
                return g_timer2Resumed.load(std::memory_order_acquire);
            }, std::chrono::milliseconds(150));
            if (!resumed)
            {
                env.runtime.requestStop();
            }
            gameThread.join();

            t.IsTrue(resumed, "Timer2 compare should dispatch INTC_TIM2 and wake the semaphore waiter");
            t.IsFalse(schedulerThrew.load(std::memory_order_acquire), "Timer2 IRQ path should not throw");
            const std::vector<int> expected{1, 2, 3};
            t.IsTrue(g_dispatchTrace == expected,
                     "Timer2 flow should run wait, interrupt handler, then the resumed thread");
            t.Equals(g_resumedResult, g_testSemaphoreId,
                     "the Timer2 handler should hand the semaphore directly to the waiter");
        });

        tc.Run("scheduler stop wakes an idle VSync wait without a timeout", [](TestCase &t)
        {
            TestEnv env;
            env.runtime.registerFunction(kIdleVSyncWaitPc, idleVSyncWait);

            R5900Context mainContext{};
            mainContext.pc = kIdleVSyncWaitPc;
            std::atomic<bool> schedulerDone{false};
            std::atomic<bool> schedulerThrew{false};
            std::thread gameThread([&]()
            {
                try
                {
                    env.runtime.eeScheduler().reset(env.rdram.data(), mainContext);
                    env.runtime.eeScheduler().run();
                }
                catch (...)
                {
                    schedulerThrew.store(true, std::memory_order_release);
                }
                schedulerDone.store(true, std::memory_order_release);
            });

            const bool becameIdle = waitUntil([&]() {
                const EeKernelSnapshot snapshot = env.runtime.eeScheduler().snapshot();
                return snapshot.runningThreadId == 0 &&
                       !snapshot.threads.empty() &&
                       snapshot.threads.front().waitReason == EeWaitReason::VSync;
            }, std::chrono::milliseconds(80));

            env.runtime.requestStop();
            gameThread.join();

            t.IsTrue(becameIdle, "VSync wait should leave the sole guest thread waiting");
            t.IsTrue(schedulerDone.load(std::memory_order_acquire),
                     "requestStop should wake the scheduler's event wait");
            t.IsFalse(schedulerThrew.load(std::memory_order_acquire),
                      "the scheduler stop path should not throw");

            cleanupRuntime(env);
        });

        tc.Run("async VIF1 DMAC completion wakes sleeping guest thread across 60 iterations", [](TestCase &t)
        {
            struct Guard
            {
                Guard()
                {
                    ps2Vif1WorkerStop();
                    ps2InstallVif1AsyncIrqHandler(nullptr, 0u, nullptr);
                    ps2SetVif1AsyncForceEnabled(1);
                }
                ~Guard()
                {
                    ps2Vif1WorkerStop();
                    ps2InstallVif1AsyncIrqHandler(nullptr, 0u, nullptr);
                    ps2SetVif1AsyncForceEnabled(-1);
                }
            } guard;

            PS2Runtime runtime;
            t.IsTrue(runtime.memory().initialize(), "memory initialize");
            t.IsTrue(runtime.syncCoreSubsystems(), "core subsystems bind");
            uint8_t *rdram = runtime.memory().getRDRAM();

            // Write a minimal VIF1 chain: CNT QWC=1 (NOP+I-bit, NOP, NOP, NOP) + END QWC=0.
            writeGuestU32(rdram, kAsyncVif1ChainAddr + 0u, (1u << 28u) | 1u);
            writeGuestU32(rdram, kAsyncVif1ChainAddr + 4u, 0u);
            writeGuestU32(rdram, kAsyncVif1ChainAddr + 8u, 0u);
            writeGuestU32(rdram, kAsyncVif1ChainAddr + 12u, 0u);
            writeGuestU32(rdram, kAsyncVif1ChainAddr + 16u, 0x80000000u);
            writeGuestU32(rdram, kAsyncVif1ChainAddr + 20u, 0u);
            writeGuestU32(rdram, kAsyncVif1ChainAddr + 24u, 0u);
            writeGuestU32(rdram, kAsyncVif1ChainAddr + 28u, 0u);
            writeGuestU32(rdram, kAsyncVif1ChainAddr + 32u, (7u << 28u));
            writeGuestU32(rdram, kAsyncVif1ChainAddr + 36u, 0u);
            writeGuestU32(rdram, kAsyncVif1ChainAddr + 40u, 0u);
            writeGuestU32(rdram, kAsyncVif1ChainAddr + 44u, 0u);

            g_asyncVif1NativeCount.store(0u, std::memory_order_release);
            g_asyncVif1DmacCount.store(0u, std::memory_order_release);
            g_asyncVif1CompletedIters.store(0u, std::memory_order_release);
            g_asyncVif1SemaId = 0;
            g_asyncVif1TargetIters = 60u;

            auto nativeIrq = [](PS2Memory &m) -> bool
            {
                m.writeIORegister(0x10003C10u, 8u);
                g_asyncVif1NativeCount.fetch_add(1u, std::memory_order_acq_rel);
                return true;
            };
            ps2InstallVif1AsyncIrqHandler(&runtime, kAsyncVif1NativeIrqPc, nativeIrq);

            runtime.registerFunction(kAsyncVif1NativeIrqPc, [](uint8_t *, R5900Context *ctx, PS2Runtime *)
            {
                ctx->pc = 0u;
            });
            runtime.registerFunction(kAsyncVif1DmacHandlerPc, [](uint8_t *, R5900Context *ctx, PS2Runtime *rt)
            {
                g_asyncVif1DmacCount.fetch_add(1u, std::memory_order_acq_rel);
                rt->eeScheduler().signalSemaphore(g_asyncVif1SemaId, true);
                ctx->pc = 0u;
            });
            runtime.registerFunction(kAsyncVif1DriverPc, [](uint8_t *, R5900Context *ctx, PS2Runtime *rt)
            {
                EeScheduler &ee = rt->eeScheduler();
                if (g_asyncVif1SemaId == 0)
                {
                    g_asyncVif1SemaId = ee.createSemaphore(0, 16, 0u, 0u);
                    ee.addIrqHandler(false, 5u, kAsyncVif1NativeIrqPc, true, 0u, 0u, 0u);
                    ee.addIrqHandler(true, 1u, kAsyncVif1DmacHandlerPc, true, 0u, 0u, 0u);
                    rt->memory().writeIORegister(0x1000E000u, 1u);
                }
                rt->memory().writeIORegister(0x10009020u, 0u);
                rt->memory().writeIORegister(0x10009030u, kAsyncVif1ChainAddr);
                rt->memory().writeIORegister(0x10009000u, 0x185u);
                ctx->pc = kAsyncVif1ResumePc;
                ee.waitSemaphore(g_asyncVif1SemaId);
            });
            runtime.registerFunction(kAsyncVif1ResumePc, [](uint8_t *, R5900Context *ctx, PS2Runtime *rt)
            {
                const uint32_t done = g_asyncVif1CompletedIters.fetch_add(1u, std::memory_order_acq_rel) + 1u;
                if (done < g_asyncVif1TargetIters)
                {
                    ctx->pc = kAsyncVif1DriverPc;
                }
                else
                {
                    ctx->pc = 0u;
                    rt->requestStop();
                }
            });

            R5900Context mainContext{};
            mainContext.pc = kAsyncVif1DriverPc;
            std::atomic<bool> finished{false};
            std::atomic<bool> threw{false};
            std::thread eeThread([&]()
            {
                try
                {
                    runtime.eeScheduler().reset(rdram, mainContext);
                    runtime.eeScheduler().run();
                }
                catch (...)
                {
                    threw.store(true, std::memory_order_release);
                }
                finished.store(true, std::memory_order_release);
            });

            const bool ok = waitUntil([&]()
            {
                return finished.load(std::memory_order_acquire);
            }, std::chrono::milliseconds(5000));
            if (!ok)
            {
                runtime.requestStop();
            }
            eeThread.join();

            t.IsTrue(ok, "all 60 async VIF1 DMAC wakeups should complete without stranding EeScheduler");
            t.IsFalse(threw.load(std::memory_order_acquire), "async VIF1 DMAC wakeup path should not throw");
            t.Equals(g_asyncVif1CompletedIters.load(std::memory_order_acquire), g_asyncVif1TargetIters,
                     "all 60 guest sleep/wake iterations should finish");
            t.Equals(g_asyncVif1NativeCount.load(std::memory_order_acquire), g_asyncVif1TargetIters,
                     "native worker IRQ should fire once per iteration");
            t.Equals(g_asyncVif1DmacCount.load(std::memory_order_acquire), g_asyncVif1TargetIters,
                     "DMAC channel 1 completion handler should fire once per iteration");
        });

        tc.Run("async VIF1 falls back to sync when INTC-5 handler changes during transition", [](TestCase &t)
        {
            struct Guard
            {
                Guard()
                {
                    ps2Vif1WorkerStop();
                    ps2InstallVif1AsyncIrqHandler(nullptr, 0u, nullptr);
                    ps2SetVif1AsyncForceEnabled(1);
                }
                ~Guard()
                {
                    ps2Vif1WorkerStop();
                    ps2InstallVif1AsyncIrqHandler(nullptr, 0u, nullptr);
                    ps2SetVif1AsyncForceEnabled(-1);
                }
            } guard;

            PS2Runtime runtime;
            t.IsTrue(runtime.memory().initialize(), "memory initialize");
            t.IsTrue(runtime.syncCoreSubsystems(), "core subsystems bind");
            uint8_t *rdram = runtime.memory().getRDRAM();

            // Write a minimal VIF1 chain with I-bit set.
            writeGuestU32(rdram, kAsyncVif1ChainAddr + 0u, (1u << 28u) | 1u);
            writeGuestU32(rdram, kAsyncVif1ChainAddr + 4u, 0u);
            writeGuestU32(rdram, kAsyncVif1ChainAddr + 8u, 0u);
            writeGuestU32(rdram, kAsyncVif1ChainAddr + 12u, 0u);
            writeGuestU32(rdram, kAsyncVif1ChainAddr + 16u, 0x80000000u);
            writeGuestU32(rdram, kAsyncVif1ChainAddr + 20u, 0u);
            writeGuestU32(rdram, kAsyncVif1ChainAddr + 24u, 0u);
            writeGuestU32(rdram, kAsyncVif1ChainAddr + 28u, 0u);
            writeGuestU32(rdram, kAsyncVif1ChainAddr + 32u, (7u << 28u));
            writeGuestU32(rdram, kAsyncVif1ChainAddr + 36u, 0u);
            writeGuestU32(rdram, kAsyncVif1ChainAddr + 40u, 0u);
            writeGuestU32(rdram, kAsyncVif1ChainAddr + 44u, 0u);

            g_asyncVif1NativeCount.store(0u, std::memory_order_release);
            g_asyncVif1AltIrqCount.store(0u, std::memory_order_release);
            g_asyncVif1InstalledHandlerId = 0;
            g_asyncVif1ChurnStep = 0u;

            auto nativeIrq = [](PS2Memory &m) -> bool
            {
                m.writeIORegister(0x10003C10u, 8u);
                g_asyncVif1NativeCount.fetch_add(1u, std::memory_order_acq_rel);
                return true;
            };
            ps2InstallVif1AsyncIrqHandler(&runtime, kAsyncVif1NativeIrqPc, nativeIrq);

            runtime.registerFunction(kAsyncVif1NativeIrqPc, [](uint8_t *, R5900Context *ctx, PS2Runtime *)
            {
                ctx->pc = 0u;
            });
            runtime.registerFunction(kAsyncVif1AltIrqPc, [](uint8_t *, R5900Context *ctx, PS2Runtime *rt)
            {
                rt->memory().writeIORegister(0x10003C10u, 8u);
                g_asyncVif1AltIrqCount.fetch_add(1u, std::memory_order_acq_rel);
                ctx->pc = 0u;
            });
            runtime.registerFunction(kAsyncVif1ChurnDriverPc, [](uint8_t *, R5900Context *ctx, PS2Runtime *rt)
            {
                EeScheduler &ee = rt->eeScheduler();
                rt->memory().writeIORegister(0x1000E000u, 1u);

                // Alternate 10 times between native INTC-5 handler (runs async on worker)
                // and a different guest INTC-5 handler (must fall back to sync on EE instead
                // of silently dropping the I-bit IRQ!).
                if (g_asyncVif1InstalledHandlerId > 0)
                {
                    ee.removeIrqHandler(false, 5u, g_asyncVif1InstalledHandlerId);
                    g_asyncVif1InstalledHandlerId = 0;
                }
                const bool useNative = ((g_asyncVif1ChurnStep & 1u) == 0u);
                g_asyncVif1InstalledHandlerId = ee.addIrqHandler(
                    false, 5u, useNative ? kAsyncVif1NativeIrqPc : kAsyncVif1AltIrqPc, true, 0u, 0u, 0u);

                rt->memory().writeIORegister(0x10009020u, 0u);
                rt->memory().writeIORegister(0x10009030u, kAsyncVif1ChainAddr);
                rt->memory().writeIORegister(0x10009000u, 0x185u);
                ps2Vif1WorkerSync(0x10009000u);

                ++g_asyncVif1ChurnStep;
                if (g_asyncVif1ChurnStep < 10u)
                {
                    ctx->pc = kAsyncVif1ChurnDriverPc;
                }
                else
                {
                    ctx->pc = 0u;
                    rt->requestStop();
                }
            });

            R5900Context mainContext{};
            mainContext.pc = kAsyncVif1ChurnDriverPc;
            runtime.eeScheduler().reset(rdram, mainContext);
            runtime.eeScheduler().run();

            t.Equals(g_asyncVif1NativeCount.load(std::memory_order_acquire), 5u,
                     "matching INTC-5 handler should offload 5 chains to the native async worker");
            t.Equals(g_asyncVif1AltIrqCount.load(std::memory_order_acquire), 5u,
                     "non-matching INTC-5 handler must fall back to sync EE dispatch instead of dropping I-bit IRQs");
        });
    });
}
