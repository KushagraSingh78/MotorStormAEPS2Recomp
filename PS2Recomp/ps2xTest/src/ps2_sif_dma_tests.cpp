#include "MiniTest.h"
#include "ps2_runtime.h"
#include "ps2_iop_host.h"
#include "ps2_iop_transport.h"
#include "ps2_syscalls.h"
#include "ps2_stubs.h"
#include "Kernel/Stubs/SIF.h"
#include "runtime/ee_scheduler.h"

#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <stdexcept>
#include <thread>
#include <vector>

void ps2InstallVif1AsyncIrqHandler(PS2Runtime *runtime, uint32_t handlerPc, bool (*fn)(PS2Memory &));
void ps2SetVif1AsyncForceEnabled(int mode);
void ps2Vif1WorkerSync(uint32_t tag);
void ps2Vif1WorkerStop();
bool ps2Vif1OnWorker();
bool ps2Vif1AsyncWorkerIrq(PS2Memory &mem);

namespace ps2_stubs
{
    void resetSifState();
}

namespace
{
    constexpr int KE_OK = 0;

    struct TestEnv
    {
        std::vector<uint8_t> rdram;
        R5900Context ctx{};
        PS2Runtime runtime;

        TestEnv() : rdram(PS2_RAM_SIZE, 0u)
        {
            ps2_stubs::resetSifState();
            std::memset(&ctx, 0, sizeof(ctx));
        }
    };

    #pragma pack(push, 1)
    struct Ps2SifDmaTransfer
    {
        uint32_t src;
        uint32_t dest;
        int32_t size;
        int32_t attr;
    };

    struct SifRpcHeader
    {
        uint32_t pkt_addr;
        uint32_t rpc_id;
        int32_t sema_id;
        uint32_t mode;
    };

    struct SifRpcReceiveData
    {
        SifRpcHeader hdr;
        uint32_t src;
        uint32_t dest;
        int32_t size;
    };
    #pragma pack(pop)

    static_assert(sizeof(Ps2SifDmaTransfer) == 16u, "Unexpected Ps2SifDmaTransfer size.");
    static_assert(sizeof(SifRpcReceiveData) == 28u, "Unexpected SifRpcReceiveData size.");

    void setRegU32(R5900Context &ctx, int reg, uint32_t value)
    {
        ctx.r[reg] = _mm_set_epi64x(0, static_cast<int64_t>(value));
    }

    int32_t getRegS32(const R5900Context &ctx, int reg)
    {
        return static_cast<int32_t>(::getRegU32(&ctx, reg));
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

    uint32_t g_dmacHandlerWriteAddr = 0u;
    uint32_t g_dmacHandlerValue = 0u;
    uint32_t g_dmacHandlerLastCause = 0u;
    uint32_t g_dmacHandlerLastArg = 0u;
    int32_t g_sifDmaResult = 0;

    constexpr uint32_t kSchedulerSifDmaEntryPc = 0x00101000u;
    constexpr uint32_t kSchedulerSifDmaResumePc = 0x00101010u;
    constexpr uint32_t kSchedulerSifDmaHandlerPc = 0x00101020u;
    constexpr uint32_t kSchedulerSifDmaDescAddr = 0x00020300u;
    constexpr uint32_t kSchedulerSifDmaHandlerArg = 0x12345678u;

    void testDmacHandler(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        (void)runtime;
        g_dmacHandlerLastCause = ::getRegU32(ctx, 4);
        g_dmacHandlerLastArg = ::getRegU32(ctx, 5);
        if (g_dmacHandlerWriteAddr != 0u)
        {
            writeGuestU32(rdram, g_dmacHandlerWriteAddr, g_dmacHandlerValue);
        }
        ctx->pc = 0u;
    }

    void schedulerSifDmaEntry(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        runtime->eeScheduler().addIrqHandler(true,
                                             5u,
                                             kSchedulerSifDmaHandlerPc,
                                             true,
                                             kSchedulerSifDmaHandlerArg,
                                             0u,
                                             0u);
        setRegU32(*ctx, 4, kSchedulerSifDmaDescAddr);
        setRegU32(*ctx, 5, 1u);
        ctx->pc = kSchedulerSifDmaResumePc;
        ps2_stubs::sceSifSetDma(rdram, ctx, runtime);
    }

    void schedulerSifDmaResume(uint8_t *, R5900Context *ctx, PS2Runtime *runtime)
    {
        g_sifDmaResult = getRegS32(*ctx, 2);
        ctx->pc = 0u;
        runtime->requestStop();
    }
}

void register_ps2_sif_dma_tests()
{
    MiniTest::Case("PS2SifDma", [](TestCase &tc)
    {
        tc.Run("sceSifSetDma copies payload and sceSifDmaStat reports complete", [](TestCase &t)
        {
            TestEnv env;

            constexpr uint32_t kDescAddr = 0x00020000u;
            constexpr uint32_t kSrcAddr = 0x00020100u;
            constexpr uint32_t kDstAddr = 0x00020200u;

            std::array<uint8_t, 16> payload{};
            for (size_t i = 0; i < payload.size(); ++i)
            {
                payload[i] = static_cast<uint8_t>(0x30u + i);
            }
            std::memcpy(env.rdram.data() + kSrcAddr, payload.data(), payload.size());
            std::memset(env.rdram.data() + kDstAddr, 0x5A, payload.size());

            const Ps2SifDmaTransfer desc{
                kSrcAddr,
                kDstAddr,
                static_cast<int32_t>(payload.size()),
                0};
            std::memcpy(env.rdram.data() + kDescAddr, &desc, sizeof(desc));

            setRegU32(env.ctx, 4, kDescAddr);
            setRegU32(env.ctx, 5, 1u);
            ps2_stubs::sceSifSetDma(env.rdram.data(), &env.ctx, &env.runtime);
            const int32_t dmaId = getRegS32(env.ctx, 2);
            t.IsTrue(dmaId > 0, "sceSifSetDma should return a positive transfer id on success");

            std::array<uint8_t, 16> iopReadback{};
            t.IsTrue(env.runtime.readIopMemory(kDstAddr, iopReadback.data(), iopReadback.size()) &&
                         iopReadback == payload,
                     "sceSifSetDma should copy EE payload into IOP RAM");
            const std::array<uint8_t, 16> eeSentinel = {
                0x5A, 0x5A, 0x5A, 0x5A, 0x5A, 0x5A, 0x5A, 0x5A,
                0x5A, 0x5A, 0x5A, 0x5A, 0x5A, 0x5A, 0x5A, 0x5A};
            t.IsTrue(std::memcmp(env.rdram.data() + kDstAddr, eeSentinel.data(), eeSentinel.size()) == 0,
                     "sceSifSetDma must not alias an equal-numbered EE address");

            setRegU32(env.ctx, 4, static_cast<uint32_t>(dmaId));
            ps2_stubs::sceSifDmaStat(env.rdram.data(), &env.ctx, &env.runtime);
            t.IsTrue(getRegS32(env.ctx, 2) < 0, "sceSifDmaStat should be negative when transfer is complete");
        });

        tc.Run("IOP heap DMA uses private backing instead of aliasing EE RDRAM", [](TestCase &t)
        {
            TestEnv env;

            constexpr uint32_t kDescAddr = 0x00020040u;
            constexpr uint32_t kSrcAddr = 0x00020140u;
            constexpr uint32_t kRoundTripAddr = 0x00020240u;
            constexpr uint32_t kIopBlockSize = 0x880u;

            std::array<uint8_t, 32> payload{};
            for (size_t i = 0; i < payload.size(); ++i)
            {
                payload[i] = static_cast<uint8_t>(0x80u + i);
            }
            std::memcpy(env.rdram.data() + kSrcAddr, payload.data(), payload.size());
            std::memset(env.rdram.data() + kRoundTripAddr, 0, payload.size());

            setRegU32(env.ctx, 4, kIopBlockSize);
            ps2_stubs::sceSifAllocIopHeap(env.rdram.data(), &env.ctx, &env.runtime);
            const uint32_t iopAddress = ::getRegU32(&env.ctx, 2);
            t.IsTrue(iopAddress >= 0x00120000u && iopAddress < 0x00200000u,
                     "sceSifAllocIopHeap should return an address in physical IOP RAM");
            std::memset(env.rdram.data() + iopAddress, 0x5Au, payload.size());

            Ps2SifDmaTransfer desc{
                kSrcAddr,
                iopAddress,
                static_cast<int32_t>(payload.size()),
                0};
            std::memcpy(env.rdram.data() + kDescAddr, &desc, sizeof(desc));
            setRegU32(env.ctx, 4, kDescAddr);
            setRegU32(env.ctx, 5, 1u);
            ps2_stubs::sceSifSetDma(env.rdram.data(), &env.ctx, &env.runtime);
            t.IsTrue(getRegS32(env.ctx, 2) > 0,
                     "EE-to-IOP DMA should accept a private IOP heap destination");

            const std::array<uint8_t, 32> aliasSentinel{
                0x5A, 0x5A, 0x5A, 0x5A, 0x5A, 0x5A, 0x5A, 0x5A,
                0x5A, 0x5A, 0x5A, 0x5A, 0x5A, 0x5A, 0x5A, 0x5A,
                0x5A, 0x5A, 0x5A, 0x5A, 0x5A, 0x5A, 0x5A, 0x5A,
                0x5A, 0x5A, 0x5A, 0x5A, 0x5A, 0x5A, 0x5A, 0x5A};
            t.IsTrue(std::memcmp(env.rdram.data() + iopAddress,
                                 aliasSentinel.data(), aliasSentinel.size()) == 0,
                     "IOP DMA must not overwrite the equal-numbered EE range");

            PS2IopHostAdapter host(env.runtime);
            auto scope = host.enterCall(&env.ctx, env.rdram.data());
            std::array<uint8_t, 32> hostReadback{};
            t.IsTrue(host.readIopMemory(iopAddress, hostReadback.data(), hostReadback.size()) &&
                         hostReadback == payload,
                     "IOP modules should read the shared physical IOP RAM");

            constexpr uint32_t kRdAddr = 0x00020340u;
            setRegU32(env.ctx, 4, kRdAddr);
            setRegU32(env.ctx, 5, iopAddress);
            setRegU32(env.ctx, 6, kRoundTripAddr);
            setRegU32(env.ctx, 7, static_cast<uint32_t>(payload.size()));
            ps2_stubs::sceSifGetOtherData(env.rdram.data(), &env.ctx, &env.runtime);
            t.Equals(getRegS32(env.ctx, 2), 0,
                     "IOP-to-EE transfer should accept a physical IOP source");
            t.IsTrue(std::memcmp(env.rdram.data() + kRoundTripAddr,
                                 payload.data(), payload.size()) == 0,
                     "IOP-to-EE DMA should round-trip the payload");
        });

        tc.Run("isceSifSetDma and isceSifSetDChain alias the SIF DMA helpers", [](TestCase &t)
        {
            TestEnv env;

            constexpr uint32_t kDescAddr = 0x00020240u;
            constexpr uint32_t kSrcAddr = 0x00020340u;
            constexpr uint32_t kDstAddr = 0x00020440u;

            std::array<uint8_t, 12> payload{};
            for (size_t i = 0; i < payload.size(); ++i)
            {
                payload[i] = static_cast<uint8_t>(0x50u + i);
            }
            std::memcpy(env.rdram.data() + kSrcAddr, payload.data(), payload.size());
            std::memset(env.rdram.data() + kDstAddr, 0x5A, payload.size());

            const Ps2SifDmaTransfer desc{
                kSrcAddr,
                kDstAddr,
                static_cast<int32_t>(payload.size()),
                0};
            std::memcpy(env.rdram.data() + kDescAddr, &desc, sizeof(desc));

            setRegU32(env.ctx, 4, kDescAddr);
            setRegU32(env.ctx, 5, 1u);
            ps2_stubs::isceSifSetDma(env.rdram.data(), &env.ctx, &env.runtime);
            t.IsTrue(getRegS32(env.ctx, 2) > 0, "isceSifSetDma should report a successful transfer id");
            std::array<uint8_t, 12> iopReadback{};
            t.IsTrue(env.runtime.readIopMemory(kDstAddr, iopReadback.data(), iopReadback.size()) &&
                         iopReadback == payload,
                     "isceSifSetDma should copy EE payload into IOP RAM");

            ps2_stubs::isceSifSetDChain(env.rdram.data(), &env.ctx, &env.runtime);
            t.Equals(getRegS32(env.ctx, 2), 0, "isceSifSetDChain should mirror sceSifSetDChain");
        });

        tc.Run("sceSifSetDma dispatches enabled DMAC handlers for cause 5", [](TestCase &t)
        {
            TestEnv env;

            constexpr uint32_t kSrcAddr = 0x00020400u;
            constexpr uint32_t kDstAddr = 0x00020500u;
            constexpr uint32_t kHandlerWriteAddr = 0x00020600u;

            g_dmacHandlerWriteAddr = kHandlerWriteAddr;
            g_dmacHandlerValue = 0xCAFEBABEu;
            g_dmacHandlerLastCause = 0u;
            g_dmacHandlerLastArg = 0u;
            g_sifDmaResult = 0;
            env.runtime.registerFunction(kSchedulerSifDmaEntryPc, schedulerSifDmaEntry);
            env.runtime.registerFunction(kSchedulerSifDmaResumePc, schedulerSifDmaResume);
            env.runtime.registerFunction(kSchedulerSifDmaHandlerPc, testDmacHandler);

            std::array<uint8_t, 16> payload{};
            for (size_t i = 0; i < payload.size(); ++i)
            {
                payload[i] = static_cast<uint8_t>(0x40u + i);
            }
            std::memcpy(env.rdram.data() + kSrcAddr, payload.data(), payload.size());

            const Ps2SifDmaTransfer desc{
                kSrcAddr,
                kDstAddr,
                static_cast<int32_t>(payload.size()),
                0};
            std::memcpy(env.rdram.data() + kSchedulerSifDmaDescAddr, &desc, sizeof(desc));

            R5900Context mainContext{};
            mainContext.pc = kSchedulerSifDmaEntryPc;
            env.runtime.eeScheduler().reset(env.rdram.data(), mainContext);
            env.runtime.eeScheduler().run();

            t.IsTrue(g_sifDmaResult > 0, "sceSifSetDma should still report success");
            t.Equals(readGuestU32(env.rdram.data(), kHandlerWriteAddr), g_dmacHandlerValue,
                     "the scheduler should execute the queued DMAC invocation");
            t.Equals(g_dmacHandlerLastCause, 5u, "DMAC handler should observe cause 5");
            t.Equals(g_dmacHandlerLastArg, kSchedulerSifDmaHandlerArg,
                     "DMAC handler should receive registered argument");
        });

        tc.Run("resetSifState seeds boot-ready SIF registers", [](TestCase &t)
        {
            TestEnv env;

            auto getReg = [&](uint32_t reg) -> uint32_t
            {
                setRegU32(env.ctx, 4, reg);
                ps2_stubs::sceSifGetReg(env.rdram.data(), &env.ctx, &env.runtime);
                return ::getRegU32(&env.ctx, 2);
            };

            t.Equals(getReg(0x4u), 0x00020000u, "SIF boot status register should expose ready bit by default");
            t.Equals(getReg(0x80000000u), 0u, "SIF main-address register should default to zero");
            t.Equals(getReg(0x80000001u), 0u, "SIF sub-address register should default to zero");
            t.Equals(getReg(0x80000002u), 0u, "SIF mscom register should default to zero");
        });

        tc.Run("sceSifExitCmd restores default boot-ready SIF registers", [](TestCase &t)
        {
            TestEnv env;

            setRegU32(env.ctx, 4, 0x4u);
            setRegU32(env.ctx, 5, 0x12340000u);
            ps2_stubs::sceSifSetReg(env.rdram.data(), &env.ctx, &env.runtime);

            setRegU32(env.ctx, 4, 0x80000002u);
            setRegU32(env.ctx, 5, 0x89ABCDEFu);
            ps2_stubs::sceSifSetReg(env.rdram.data(), &env.ctx, &env.runtime);

            ps2_stubs::sceSifExitCmd(env.rdram.data(), &env.ctx, &env.runtime);
            t.Equals(getRegS32(env.ctx, 2), 0, "sceSifExitCmd should succeed");

            auto getReg = [&](uint32_t reg) -> uint32_t
            {
                setRegU32(env.ctx, 4, reg);
                ps2_stubs::sceSifGetReg(env.rdram.data(), &env.ctx, &env.runtime);
                return ::getRegU32(&env.ctx, 2);
            };

            t.Equals(getReg(0x4u), 0x00020000u, "sceSifExitCmd should restore the boot-ready status bit");
            t.Equals(getReg(0x80000002u), 0u, "sceSifExitCmd should clear transient mscom state");
        });

        tc.Run("sceSifSetDma rejects invalid descriptors without partial writes", [](TestCase &t)
        {
            TestEnv env;

            constexpr uint32_t kDescAddr = 0x00021000u;
            constexpr uint32_t kSrcA = 0x00021100u;
            constexpr uint32_t kDstA = 0x00021200u;
            constexpr uint32_t kSrcB = 0x00021300u;
            constexpr uint32_t kInvalidDstB = 0xE0000100u; // unsupported guest segment

            std::array<uint8_t, 8> payloadA{};
            for (size_t i = 0; i < payloadA.size(); ++i)
            {
                payloadA[i] = static_cast<uint8_t>(0x70u + i);
            }
            std::array<uint8_t, 8> payloadB{};
            for (size_t i = 0; i < payloadB.size(); ++i)
            {
                payloadB[i] = static_cast<uint8_t>(0x90u + i);
            }

            std::memcpy(env.rdram.data() + kSrcA, payloadA.data(), payloadA.size());
            std::memcpy(env.rdram.data() + kSrcB, payloadB.data(), payloadB.size());
            std::memset(env.rdram.data() + kDstA, 0x5Au, payloadA.size());

            const Ps2SifDmaTransfer descs[2] = {
                {kSrcA, kDstA, static_cast<int32_t>(payloadA.size()), 0},
                {kSrcB, kInvalidDstB, static_cast<int32_t>(payloadB.size()), 0}};
            std::memcpy(env.rdram.data() + kDescAddr, descs, sizeof(descs));

            setRegU32(env.ctx, 4, kDescAddr);
            setRegU32(env.ctx, 5, 2u);
            ps2_stubs::sceSifSetDma(env.rdram.data(), &env.ctx, &env.runtime);
            t.Equals(getRegS32(env.ctx, 2), 0, "sceSifSetDma should fail when any descriptor is invalid");

            const std::array<uint8_t, 8> expectedUnchanged{
                0x5A, 0x5A, 0x5A, 0x5A, 0x5A, 0x5A, 0x5A, 0x5A};
            t.IsTrue(std::memcmp(env.rdram.data() + kDstA, expectedUnchanged.data(), expectedUnchanged.size()) == 0,
                     "failed multi-descriptor sceSifSetDma should not partially write earlier descriptors");
        });

        tc.Run("sceSifSetDma enforces descriptor count limit", [](TestCase &t)
        {
            TestEnv env;
            constexpr uint32_t kDescAddr = 0x00022000u;

            setRegU32(env.ctx, 4, kDescAddr);
            setRegU32(env.ctx, 5, 33u);
            ps2_stubs::sceSifSetDma(env.rdram.data(), &env.ctx, &env.runtime);
            t.Equals(getRegS32(env.ctx, 2), 0, "sceSifSetDma should reject count > 32");
        });

        tc.Run("sceSifGetOtherData copies payload and writes receive metadata", [](TestCase &t)
        {
            TestEnv env;

            constexpr uint32_t kRdAddr = 0x00023000u;
            constexpr uint32_t kSrcAddr = 0x00023100u;
            constexpr uint32_t kDstAddr = 0x00023200u;
            constexpr uint32_t kSize = 20u;

            std::array<uint8_t, kSize> payload{};
            for (size_t i = 0; i < payload.size(); ++i)
            {
                payload[i] = static_cast<uint8_t>((i * 7u) & 0xFFu);
            }
            t.IsTrue(env.runtime.writeIopMemory(kSrcAddr, payload.data(), payload.size()),
                     "test setup should populate physical IOP RAM");
            std::memset(env.rdram.data() + kDstAddr, 0, payload.size());
            std::memset(env.rdram.data() + kRdAddr, 0, sizeof(SifRpcReceiveData));

            setRegU32(env.ctx, 4, kRdAddr);
            setRegU32(env.ctx, 5, kSrcAddr);
            setRegU32(env.ctx, 6, kDstAddr);
            setRegU32(env.ctx, 7, kSize);
            ps2_stubs::sceSifGetOtherData(env.rdram.data(), &env.ctx, &env.runtime);
            t.Equals(getRegS32(env.ctx, 2), 0, "sceSifGetOtherData should succeed for valid transfer");

            t.IsTrue(std::memcmp(env.rdram.data() + kDstAddr, payload.data(), payload.size()) == 0,
                     "sceSifGetOtherData should copy payload");

            const SifRpcReceiveData rd = *reinterpret_cast<const SifRpcReceiveData *>(env.rdram.data() + kRdAddr);
            t.Equals(rd.src, kSrcAddr, "receive metadata src should be populated");
            t.Equals(rd.dest, kDstAddr, "receive metadata dest should be populated");
            t.Equals(static_cast<uint32_t>(rd.size), kSize, "receive metadata size should be populated");
        });

        tc.Run("sceSifGetOtherData rejects unsupported guest segments", [](TestCase &t)
        {
            TestEnv env;

            constexpr uint32_t kRdAddr = 0x00024000u;
            constexpr uint32_t kDstAddr = 0x00024100u;
            constexpr uint32_t kInvalidSrcAddr = 0xE0000200u;
            constexpr uint32_t kSize = 16u;

            std::memset(env.rdram.data() + kDstAddr, 0xA5, kSize);
            writeGuestU32(env.rdram.data(), kRdAddr + 0x10u, 0x11111111u);
            writeGuestU32(env.rdram.data(), kRdAddr + 0x14u, 0x22222222u);
            writeGuestU32(env.rdram.data(), kRdAddr + 0x18u, 0x33333333u);

            setRegU32(env.ctx, 4, kRdAddr);
            setRegU32(env.ctx, 5, kInvalidSrcAddr);
            setRegU32(env.ctx, 6, kDstAddr);
            setRegU32(env.ctx, 7, kSize);
            ps2_stubs::sceSifGetOtherData(env.rdram.data(), &env.ctx, &env.runtime);
            t.Equals(getRegS32(env.ctx, 2), -1, "sceSifGetOtherData should fail for unsupported source segment");

            std::array<uint8_t, kSize> expected{};
            expected.fill(0xA5u);
            t.IsTrue(std::memcmp(env.rdram.data() + kDstAddr, expected.data(), expected.size()) == 0,
                     "failed sceSifGetOtherData should not modify destination");
            t.Equals(readGuestU32(env.rdram.data(), kRdAddr + 0x10u), 0x11111111u,
                     "failed sceSifGetOtherData should not overwrite rd metadata");
        });
    });

    MiniTest::Case("PS2AsyncVif1", [](TestCase &tc)
    {
        struct Vif1AsyncTestGuard
        {
            Vif1AsyncTestGuard()
            {
                ps2Vif1WorkerStop();
                ps2InstallVif1AsyncIrqHandler(nullptr, 0u, nullptr);
                ps2SetVif1AsyncForceEnabled(1);
            }
            ~Vif1AsyncTestGuard()
            {
                ps2Vif1WorkerStop();
                ps2InstallVif1AsyncIrqHandler(nullptr, 0u, nullptr);
                ps2SetVif1AsyncForceEnabled(-1);
            }
        };

        struct ChainBuilder
        {
            static void writeDmaTag(uint8_t *rdram, uint32_t addr, uint16_t qwc, uint8_t id, uint32_t nextAddr, bool irq = false)
            {
                const uint32_t lo = static_cast<uint32_t>(qwc) |
                                    (static_cast<uint32_t>(id & 7u) << 28u) |
                                    (irq ? (1u << 31u) : 0u);
                writeGuestU32(rdram, addr + 0u, lo);
                writeGuestU32(rdram, addr + 4u, nextAddr);
                writeGuestU32(rdram, addr + 8u, 0u);
                writeGuestU32(rdram, addr + 12u, 0u);
            }

            // Writes a VIF1 chain (CNT QWC=2 -> STCYCL(1,1), UNPACK V4_32 1 vec at vuAddr=0,
            // NOP+I-bit; followed by END QWC=0) and a tiny PATH3 GIF chain (TEXFLUSH A+D).
            static void buildVif1AndPath3Chains(uint8_t *rdram,
                                                uint32_t vifChainAddr,
                                                uint32_t gifChainAddr,
                                                uint32_t payloadWord)
            {
                writeDmaTag(rdram, vifChainAddr, 2u, 1u, 0u, false);
                const uint32_t pkt = vifChainAddr + 16u;
                writeGuestU32(rdram, pkt + 0u, 0x01000101u);
                writeGuestU32(rdram, pkt + 4u, 0x6C010000u);
                writeGuestU32(rdram, pkt + 8u, payloadWord);
                writeGuestU32(rdram, pkt + 12u, payloadWord ^ 0xA5A5A5A5u);
                writeGuestU32(rdram, pkt + 16u, payloadWord + 1u);
                writeGuestU32(rdram, pkt + 20u, payloadWord + 2u);
                writeGuestU32(rdram, pkt + 24u, 0x80000000u);
                writeGuestU32(rdram, pkt + 28u, 0x00000000u);
                writeDmaTag(rdram, vifChainAddr + 48u, 0u, 7u, 0u, false);

                writeDmaTag(rdram, gifChainAddr, 2u, 7u, 0u, false);
                const uint32_t gifPkt = gifChainAddr + 16u;
                writeGuestU32(rdram, gifPkt + 0u, 0x00008001u);
                writeGuestU32(rdram, gifPkt + 4u, 0x10000000u);
                writeGuestU32(rdram, gifPkt + 8u, 0x0000000Eu);
                writeGuestU32(rdram, gifPkt + 12u, 0x00000000u);
                writeGuestU32(rdram, gifPkt + 16u, 0u);
                writeGuestU32(rdram, gifPkt + 20u, 0u);
                writeGuestU32(rdram, gifPkt + 24u, 0x3Fu);
                writeGuestU32(rdram, gifPkt + 28u, 0u);
            }
        };

        tc.Run("async VIF1 rapid chains with I-bit IRQ PATH3 kick and D1_CHCR/D_STAT polling", [](TestCase &t)
        {
            Vif1AsyncTestGuard guard;
            PS2Runtime runtime;
            t.IsTrue(runtime.memory().initialize(), "memory should initialize");
            t.IsTrue(runtime.syncCoreSubsystems(), "runtime core subsystems should bind");
            PS2Memory &mem = runtime.memory();
            uint8_t *rdram = mem.getRDRAM();

            static std::atomic<uint32_t> s_irqCount{0u};
            static std::atomic<bool> s_ranOnWorker{true};
            s_irqCount.store(0u, std::memory_order_release);
            s_ranOnWorker.store(true, std::memory_order_release);

            constexpr uint32_t kVifChainAddr = 0x00040000u;
            constexpr uint32_t kGifChainAddr = 0x00041000u;

            auto nativeIrq = [](PS2Memory &m) -> bool
            {
                if (!ps2Vif1OnWorker())
                {
                    s_ranOnWorker.store(false, std::memory_order_release);
                }
                // Mirrors MotorStorm's 0x27FA00 native handler:
                // D_STAT = 4; GIF_TADR = kGifChainAddr; GIF_CHCR = 0x185; VIF1_FBRST = 8;
                m.writeIORegister(0x1000E010u, 4u);
                m.writeIORegister(0x1000A030u, kGifChainAddr);
                m.writeIORegister(0x1000A020u, 0u);
                m.writeIORegister(0x1000A000u, 0x185u);
                m.writeIORegister(0x10003C10u, 8u);
                s_irqCount.fetch_add(1u, std::memory_order_acq_rel);
                return true;
            };
            ps2InstallVif1AsyncIrqHandler(&runtime, 0u, nativeIrq);

            // Enable DMAC (D_CTRL.DMAE = 1)
            mem.writeIORegister(0x1000E000u, 1u);

            constexpr uint32_t kIterations = 150u;
            for (uint32_t i = 0u; i < kIterations; ++i)
            {
                const uint32_t payload = 0x12340000u + i;
                ChainBuilder::buildVif1AndPath3Chains(rdram, kVifChainAddr, kGifChainAddr, payload);

                // Ack previous VIF1 D_STAT bit 1, kick VIF1 chain (CHCR=0x185).
                mem.writeIORegister(0x1000E010u, 1u << 1u);
                mem.writeIORegister(0x10009020u, 0u);
                mem.writeIORegister(0x10009030u, kVifChainAddr);
                mem.writeIORegister(0x10009000u, 0x185u);

                // Poll D1_CHCR and D_STAT on the EE thread until completion.
                const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
                while ((mem.readIORegister(0x10009000u) & 0x100u) != 0u ||
                       (mem.readIORegister(0x1000E010u) & (1u << 1u)) == 0u)
                {
                    if (std::chrono::steady_clock::now() >= deadline)
                    {
                        t.Fail("timed out polling D1_CHCR / D_STAT for async VIF1 chain completion");
                        return;
                    }
                    std::this_thread::yield();
                }

                uint32_t vuWord0 = 0u;
                std::memcpy(&vuWord0, mem.getVU1Data(), sizeof(vuWord0));
                t.Equals(vuWord0, payload, "VU1 data should observe UNPACK payload after D1 completion");
            }

            ps2Vif1WorkerSync(0x10009000u);
            t.Equals(s_irqCount.load(std::memory_order_acquire), kIterations,
                     "native VIF1 IRQ handler should fire once per async chain");
            t.IsTrue(s_ranOnWorker.load(std::memory_order_acquire),
                     "native VIF1 IRQ handler should execute on the VIF1 worker thread");
            t.Equals(mem.readIORegister(0x10009020u), 0u, "D1_QWC should be 0 after chain completion");
            t.IsTrue(mem.gifCopyCount() >= kIterations,
                     "PATH3 GIF chain kicked by native VIF1 IRQ should complete on every iteration");
        });

        tc.Run("async VIF1 tolerates concurrent VIF0 DMA, EE timers, and VU0 on EE thread", [](TestCase &t)
        {
            Vif1AsyncTestGuard guard;
            PS2Runtime runtime;
            t.IsTrue(runtime.memory().initialize(), "memory should initialize");
            t.IsTrue(runtime.syncCoreSubsystems(), "runtime core subsystems should bind");
            PS2Memory &mem = runtime.memory();
            uint8_t *rdram = mem.getRDRAM();

            static std::atomic<uint32_t> s_irqCount{0u};
            s_irqCount.store(0u, std::memory_order_release);

            constexpr uint32_t kVif1ChainAddr = 0x00042000u;
            constexpr uint32_t kGifChainAddr = 0x00043000u;
            constexpr uint32_t kVif0DataAddr = 0x00044000u;

            // Prepare a small VIF0 normal-mode DMA payload (4x NOP).
            for (uint32_t off = 0u; off < 16u; off += 4u)
            {
                writeGuestU32(rdram, kVif0DataAddr + off, 0u);
            }
            // Prepare a 2-instruction VU0 microprogram (NOP; NOP[E] + NOP; NOP) in VU0 code[0..15].
            std::memset(mem.getVU0Code(), 0, 32u);
            const uint32_t vu0UpperE = 0x400002FFu;
            const uint32_t vu0LowerNop = 0x8000033Cu;
            std::memcpy(mem.getVU0Code() + 0u, &vu0LowerNop, 4u);
            std::memcpy(mem.getVU0Code() + 4u, &vu0UpperE, 4u);
            std::memcpy(mem.getVU0Code() + 8u, &vu0LowerNop, 4u);
            std::memcpy(mem.getVU0Code() + 12u, &vu0LowerNop, 4u);

            auto nativeIrq = [](PS2Memory &m) -> bool
            {
                m.writeIORegister(0x1000E010u, 4u);
                m.writeIORegister(0x1000A030u, kGifChainAddr);
                m.writeIORegister(0x1000A020u, 0u);
                m.writeIORegister(0x1000A000u, 0x185u);
                m.writeIORegister(0x10003C10u, 8u);
                s_irqCount.fetch_add(1u, std::memory_order_acq_rel);
                return true;
            };
            ps2InstallVif1AsyncIrqHandler(&runtime, 0u, nativeIrq);

            mem.writeIORegister(0x1000E000u, 1u);
            // Enable EE Timer 0 (CUE=1, BUSCLK/16) so advanceEeTimers exercises live timer state.
            mem.writeIORegister(0x10000000u, 0u);
            mem.writeIORegister(0x10000020u, 0x1000u);
            mem.writeIORegister(0x10000010u, 0x0081u);

            constexpr uint32_t kIterations = 80u;
            for (uint32_t i = 0u; i < kIterations; ++i)
            {
                ChainBuilder::buildVif1AndPath3Chains(rdram, kVif1ChainAddr, kGifChainAddr, 0xCAFE0000u + i);
                mem.writeIORegister(0x10009020u, 0u);
                mem.writeIORegister(0x10009030u, kVif1ChainAddr);
                mem.writeIORegister(0x10009000u, 0x185u);

                // Immediately exercise exempt EE paths concurrently while the VIF1 worker is busy:
                // 1) VIF0 normal-mode DMA kick (pre-populated D0 registers)
                mem.writeIORegister(0x10008010u, kVif0DataAddr);
                mem.writeIORegister(0x10008020u, 1u);
                mem.writeIORegister(0x10008000u, 0x101u);
                // 2) EE timers advance (exercises g_gifFqcDirty + timer registers concurrently)
                mem.advanceEeTimers(2048u);
                (void)mem.readIORegister(0x10000000u);
                // 3) VU0 data write + VU0 microprogram run (exercises VU0 vs VU1 shared state)
                mem.write32(0x11004000u, 0x55AA0000u + i);
                runtime.vu0().execute(mem.getVU0Code(), PS2_VU0_CODE_SIZE,
                                      mem.getVU0Data(), PS2_VU0_DATA_SIZE,
                                      runtime.gs(), &mem, 0u, 0u, 0u, 256);

                ps2Vif1WorkerSync(0x10009000u);
            }

            t.Equals(s_irqCount.load(std::memory_order_acquire), kIterations,
                     "all async VIF1 chains should complete cleanly alongside concurrent VIF0/timers/VU0");
        });

        tc.Run("async VIF1 worker start/sync/stop/reset across multiple PS2Memory instances", [](TestCase &t)
        {
            Vif1AsyncTestGuard guard;
            static std::atomic<uint32_t> s_irqCount{0u};
            s_irqCount.store(0u, std::memory_order_release);

            constexpr uint32_t kVif1ChainAddr = 0x00045000u;
            constexpr uint32_t kGifChainAddr = 0x00046000u;

            auto nativeIrq = [](PS2Memory &m) -> bool
            {
                m.writeIORegister(0x10003C10u, 8u);
                s_irqCount.fetch_add(1u, std::memory_order_acq_rel);
                return true;
            };

            constexpr uint32_t kTransitions = 12u;
            for (uint32_t tr = 0u; tr < kTransitions; ++tr)
            {
                PS2Runtime runtime;
                t.IsTrue(runtime.memory().initialize(), "memory transition init");
                t.IsTrue(runtime.syncCoreSubsystems(), "core subsystems transition bind");
                ps2InstallVif1AsyncIrqHandler(&runtime, 0u, nativeIrq);

                PS2Memory &mem = runtime.memory();
                uint8_t *rdram = mem.getRDRAM();
                mem.writeIORegister(0x1000E000u, 1u);
                ChainBuilder::buildVif1AndPath3Chains(rdram, kVif1ChainAddr, kGifChainAddr, 0xBEEF0000u + tr);

                // Kick chain #1, then immediately hit previously unguarded barrier entry points:
                mem.writeIORegister(0x10009020u, 0u);
                mem.writeIORegister(0x10009030u, kVif1ChainAddr);
                mem.writeIORegister(0x10009000u, 0x185u);
                mem.processPendingTransfers();
                runtime.gs().reset();

                // Re-initialize memory mid-flight (tests vif1AsyncQuiesceForMemory + IO key re-population),
                // then kick chain #2 and destroy PS2Runtime/PS2Memory without an explicit manual sync!
                t.IsTrue(mem.initialize(PS2_RAM_SIZE), "mem re-initialize should succeed");
                t.IsTrue(runtime.syncCoreSubsystems(), "core subsystems rebind after mem init");
                mem.writeIORegister(0x1000E000u, 1u);
                ChainBuilder::buildVif1AndPath3Chains(mem.getRDRAM(), kVif1ChainAddr, kGifChainAddr, 0xDEAD0000u + tr);
                mem.writeIORegister(0x10009020u, 0u);
                mem.writeIORegister(0x10009030u, kVif1ChainAddr);
                mem.writeIORegister(0x10009000u, 0x185u);

                if ((tr & 1u) == 1u)
                {
                    ps2Vif1WorkerStop();
                }
                // Destructor of PS2Runtime/PS2Memory must quiesce any in-flight job safely (no UAF).
            }

            t.Equals(s_irqCount.load(std::memory_order_acquire), kTransitions * 2u,
                     "every transition chain should execute cleanly across memory resets and destructions");
        });

        tc.Run("async VIF1 worker exception safety clears busy and recovers", [](TestCase &t)
        {
            Vif1AsyncTestGuard guard;
            PS2Runtime runtime;
            t.IsTrue(runtime.memory().initialize(), "memory init");
            t.IsTrue(runtime.syncCoreSubsystems(), "core subsystems bind");
            PS2Memory &mem = runtime.memory();
            uint8_t *rdram = mem.getRDRAM();

            static std::atomic<uint32_t> s_calls{0u};
            s_calls.store(0u, std::memory_order_release);

            constexpr uint32_t kVif1ChainAddr = 0x00047000u;
            constexpr uint32_t kGifChainAddr = 0x00048000u;

            auto throwingOnceIrq = [](PS2Memory &m) -> bool
            {
                const uint32_t n = s_calls.fetch_add(1u, std::memory_order_acq_rel);
                if (n == 0u)
                {
                    throw std::runtime_error("simulated worker IRQ exception");
                }
                m.writeIORegister(0x10003C10u, 8u);
                return true;
            };
            ps2InstallVif1AsyncIrqHandler(&runtime, 0u, throwingOnceIrq);

            mem.writeIORegister(0x1000E000u, 1u);
            ChainBuilder::buildVif1AndPath3Chains(rdram, kVif1ChainAddr, kGifChainAddr, 0x11111111u);

            // Chain 1 triggers an exception inside the worker. Worker must catch it,
            // clear busy, and notify waiters so ps2Vif1WorkerSync returns immediately.
            mem.writeIORegister(0x10009020u, 0u);
            mem.writeIORegister(0x10009030u, kVif1ChainAddr);
            mem.writeIORegister(0x10009000u, 0x185u);
            ps2Vif1WorkerSync(0x10009000u);

            // Chain 2 must still execute cleanly on the recovered worker thread.
            ChainBuilder::buildVif1AndPath3Chains(rdram, kVif1ChainAddr, kGifChainAddr, 0x22222222u);
            mem.writeIORegister(0x10009020u, 0u);
            mem.writeIORegister(0x10009030u, kVif1ChainAddr);
            mem.writeIORegister(0x10009000u, 0x185u);
            ps2Vif1WorkerSync(0x10009000u);

            t.Equals(s_calls.load(std::memory_order_acquire), 2u,
                     "worker should recover from an exception and process subsequent chains");
            uint32_t vuWord0 = 0u;
            std::memcpy(&vuWord0, mem.getVU1Data(), sizeof(vuWord0));
            t.Equals(vuWord0, 0x22222222u, "subsequent chain after exception should unpack VU1 data");
        });
    });
}
