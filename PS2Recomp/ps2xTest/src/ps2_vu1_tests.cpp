#include "MiniTest.h"
#include "runtime/gs/ps2_gif_arbiter.h"
#include "runtime/gs/gs_cpu_backend.h"
#include "runtime/gs/gs_frontend.h"
#include "runtime/gs/gs_gl_backend.h"
#include "runtime/gs/ps2_gs_psmct32.h"
#include "runtime/ps2_memory.h"
#include "runtime/ps2_vu1.h"
#include "runtime/ps2_vu1_hle.h"

#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <limits>
#include <memory>
#include <thread>
#include <vector>

namespace
{
    constexpr uint32_t kVuUpperNop = 0x000002FFu;

    struct Vu1Fixture
    {
        PS2Memory mem;
        GS gs;
        uint8_t *code = nullptr;
        uint8_t *data = nullptr;

        bool initialize()
        {
            if (!mem.initialize())
                return false;
            gs.init(mem.getGSVRAM(), static_cast<uint32_t>(PS2_GS_VRAM_SIZE), &mem.gs());
            code = mem.getVU1Code();
            data = mem.getVU1Data();
            std::memset(code, 0, PS2_VU1_CODE_SIZE);
            std::memset(data, 0, PS2_VU1_DATA_SIZE);
            return code != nullptr && data != nullptr;
        }
    };

    uint32_t makeVifCmd(uint8_t opcode, uint8_t num, uint16_t imm)
    {
        return (static_cast<uint32_t>(opcode) << 24) |
               (static_cast<uint32_t>(num) << 16) |
               static_cast<uint32_t>(imm);
    }

    uint64_t makeGifTag(uint16_t nloop, uint8_t flg, uint8_t nreg, bool eop = true)
    {
        uint64_t tag = static_cast<uint64_t>(nloop & 0x7FFFu);
        if (eop)
            tag |= (1ull << 15);
        tag |= (static_cast<uint64_t>(flg & 0x3u) << 58);
        tag |= (static_cast<uint64_t>(nreg & 0xFu) << 60);
        return tag;
    }

    uint32_t makeVuLowerSpecial(uint8_t specialOp, uint8_t is, uint8_t it = 0u, uint8_t id = 0u, uint8_t dest = 0u)
    {
        return (0x40u << 25) |
               (static_cast<uint32_t>(dest & 0xFu) << 21) |
               (static_cast<uint32_t>(it & 0x1Fu) << 16) |
               (static_cast<uint32_t>(is & 0x1Fu) << 11) |
               (static_cast<uint32_t>(id & 0x1Fu) << 6) |
               (static_cast<uint32_t>(specialOp & 0x7Cu) << 4) |
               static_cast<uint32_t>(specialOp & 0x3u) |
               0x3Cu;
    }

    uint32_t makeVuLowerDirect(uint8_t funct, uint8_t is, uint8_t it = 0u, uint8_t id = 0u, uint8_t dest = 0u)
    {
        return (0x40u << 25) |
               (static_cast<uint32_t>(dest & 0xFu) << 21) |
               (static_cast<uint32_t>(it & 0x1Fu) << 16) |
               (static_cast<uint32_t>(is & 0x1Fu) << 11) |
               (static_cast<uint32_t>(id & 0x1Fu) << 6) |
               static_cast<uint32_t>(funct & 0x3Fu);
    }

    uint32_t makeVuUpper(uint8_t op, uint8_t dest, uint8_t ft, uint8_t fs, uint8_t fd)
    {
        return (static_cast<uint32_t>(dest & 0xFu) << 21) |
               (static_cast<uint32_t>(ft & 0x1Fu) << 16) |
               (static_cast<uint32_t>(fs & 0x1Fu) << 11) |
               (static_cast<uint32_t>(fd & 0x1Fu) << 6) |
               static_cast<uint32_t>(op & 0x3Fu);
    }

    uint32_t makeVuUpperSpecial(uint8_t specialOp, uint8_t dest, uint8_t ft, uint8_t fs)
    {
        return (static_cast<uint32_t>(dest & 0xFu) << 21) |
               (static_cast<uint32_t>(ft & 0x1Fu) << 16) |
               (static_cast<uint32_t>(fs & 0x1Fu) << 11) |
               (static_cast<uint32_t>(specialOp & 0x7Cu) << 4) |
               static_cast<uint32_t>(specialOp & 0x3u) |
               0x3Cu;
    }

    uint32_t makeVuFlagImmediate(uint8_t opcode, uint8_t targetVi, uint16_t immediate)
    {
        return (static_cast<uint32_t>(opcode & 0x7Fu) << 25) |
               (static_cast<uint32_t>((immediate >> 11) & 0x1u) << 21) |
               (static_cast<uint32_t>(targetVi & 0xFu) << 16) |
               static_cast<uint32_t>(immediate & 0x7FFu);
    }

    uint32_t makeVuFlagRegister(uint8_t opcode, uint8_t targetVi, uint8_t sourceVi)
    {
        return (static_cast<uint32_t>(opcode & 0x7Fu) << 25) |
               (static_cast<uint32_t>(targetVi & 0xFu) << 16) |
               (static_cast<uint32_t>(sourceVi & 0xFu) << 11);
    }

    uint32_t makeVuLq(uint8_t dest, uint8_t targetVf, uint8_t baseVi, int16_t imm)
    {
        return (static_cast<uint32_t>(dest & 0xFu) << 21) |
               (static_cast<uint32_t>(targetVf & 0x1Fu) << 16) |
               (static_cast<uint32_t>(baseVi & 0xFu) << 11) |
               (static_cast<uint32_t>(imm) & 0x7FFu);
    }

    uint32_t makeVuSq(uint8_t dest, uint8_t sourceVf, uint8_t baseVi, int16_t imm)
    {
        return (0x01u << 25) |
               (static_cast<uint32_t>(dest & 0xFu) << 21) |
               (static_cast<uint32_t>(baseVi & 0xFu) << 16) |
               (static_cast<uint32_t>(sourceVf & 0x1Fu) << 11) |
               (static_cast<uint32_t>(imm) & 0x7FFu);
    }

    uint32_t makeVuIaddiu(uint8_t it, uint8_t is, int16_t imm)
    {
        return (0x08u << 25) |
               (static_cast<uint32_t>(it & 0xFu) << 16) |
               (static_cast<uint32_t>(is & 0xFu) << 11) |
               (static_cast<uint32_t>(imm) & 0x7FFu);
    }

    uint32_t makeVuBranch(int16_t imm)
    {
        return (0x20u << 25) | (static_cast<uint32_t>(imm) & 0x7FFu);
    }

    uint32_t makeVuJr(uint8_t is)
    {
        return (0x24u << 25) |
               (static_cast<uint32_t>(is & 0xFu) << 11);
    }

    uint32_t makeVuIbne(uint8_t is, uint8_t it, int16_t imm)
    {
        return (0x29u << 25) |
               (static_cast<uint32_t>(it & 0xFu) << 16) |
               (static_cast<uint32_t>(is & 0xFu) << 11) |
               (static_cast<uint32_t>(imm) & 0x7FFu);
    }

    uint32_t makeVuIlw(uint8_t dest, uint8_t targetVi, uint8_t baseVi, int16_t imm)
    {
        return (0x04u << 25) |
               (static_cast<uint32_t>(dest & 0xFu) << 21) |
               (static_cast<uint32_t>(targetVi & 0xFu) << 16) |
               (static_cast<uint32_t>(baseVi & 0xFu) << 11) |
               (static_cast<uint32_t>(imm) & 0x7FFu);
    }

    uint32_t makeVuDiv(uint8_t fs, uint8_t ft, uint8_t fsf, uint8_t ftf)
    {
        return makeVuLowerSpecial(0x38u, fs, ft, 0u, static_cast<uint8_t>(((ftf & 0x3u) << 2) | (fsf & 0x3u)));
    }

    uint32_t makeVuSqrt(uint8_t ft, uint8_t ftf)
    {
        return makeVuLowerSpecial(0x39u, 0u, ft, 0u, static_cast<uint8_t>((ftf & 0x3u) << 2));
    }

    void writeVuInstructionPair(uint8_t *code, uint32_t pc, uint32_t lower, uint32_t upper)
    {
        std::memcpy(code + pc, &lower, sizeof(lower));
        std::memcpy(code + pc + sizeof(lower), &upper, sizeof(upper));
    }

    uint64_t packVuInstructionPair(uint32_t lower, uint32_t upper)
    {
        return static_cast<uint64_t>(lower) | (static_cast<uint64_t>(upper) << 32);
    }

    void writeTrackedVuInstructionPair(Vu1Fixture &fx, uint32_t pc, uint32_t lower, uint32_t upper)
    {
        fx.mem.write64(PS2_VU1_CODE_BASE + pc, packVuInstructionPair(lower, upper));
    }

    void appendU32(std::vector<uint8_t> &bytes, uint32_t value)
    {
        const uint8_t *src = reinterpret_cast<const uint8_t *>(&value);
        bytes.insert(bytes.end(), src, src + sizeof(value));
    }

    void uploadVu1Mpg(PS2Memory &mem, uint16_t instructionAddress, uint32_t lower, uint32_t upper)
    {
        std::vector<uint8_t> packet;
        appendU32(packet, makeVifCmd(0x4Au, 1u, instructionAddress));
        appendU32(packet, lower);
        appendU32(packet, upper);
        mem.processVIF1Data(packet.data(), static_cast<uint32_t>(packet.size()));
    }

    void writeVuQword(uint8_t *data, uint32_t qwordIndex, const float values[4])
    {
        std::memcpy(data + qwordIndex * 16u, values, sizeof(float) * 4u);
    }

    void readVuQword(const uint8_t *data, uint32_t qwordIndex, float values[4])
    {
        std::memcpy(values, data + qwordIndex * 16u, sizeof(float) * 4u);
    }
}

void register_ps2_vu1_tests()
{
    MiniTest::Case("PS2VU1", [](TestCase &tc)
    {
        tc.Run("upper ADD applies the destination mask", [](TestCase &t)
        {
            Vu1Fixture fx;
            t.IsTrue(fx.initialize(), "VU1 fixture should initialize");

            writeVuInstructionPair(fx.code, 0u, 0u, makeVuUpper(0x28u, 0xAu, 2u, 1u, 3u)); // ADD.xz vf3, vf1, vf2

            VU1Interpreter vu1;
            vu1.state().vf[1][0] = 1.0f;
            vu1.state().vf[1][1] = 2.0f;
            vu1.state().vf[1][2] = 3.0f;
            vu1.state().vf[1][3] = 4.0f;
            vu1.state().vf[2][0] = 10.0f;
            vu1.state().vf[2][1] = 20.0f;
            vu1.state().vf[2][2] = 30.0f;
            vu1.state().vf[2][3] = 40.0f;
            vu1.state().vf[3][0] = -1.0f;
            vu1.state().vf[3][1] = -2.0f;
            vu1.state().vf[3][2] = -3.0f;
            vu1.state().vf[3][3] = -4.0f;

            vu1.execute(fx.code, PS2_VU1_CODE_SIZE, fx.data, PS2_VU1_DATA_SIZE, fx.gs, &fx.mem, 0u, 0u, 0u, 1u);

            t.Equals(vu1.state().vf[3][0], -1.0f,
                     "FMAC destination must remain hidden before its four-cycle writeback");
            vu1.resume(fx.code, PS2_VU1_CODE_SIZE, fx.data, PS2_VU1_DATA_SIZE,
                       fx.gs, &fx.mem, 0u, 0u, 3u);
            t.Equals(vu1.state().vf[3][0], 11.0f, "ADD.x should write x");
            t.Equals(vu1.state().vf[3][1], -2.0f, "ADD.xz should preserve y");
            t.Equals(vu1.state().vf[3][2], 33.0f, "ADD.xz should write z");
            t.Equals(vu1.state().vf[3][3], -4.0f, "ADD.xz should preserve w");
        });

        tc.Run("LOI commits the lower immediate after the upper instruction", [](TestCase &t)
        {
            Vu1Fixture fx;
            t.IsTrue(fx.initialize(), "VU1 fixture should initialize");

            const float newI = 7.0f;
            uint32_t lowerImmediate = 0u;
            std::memcpy(&lowerImmediate, &newI, sizeof(newI));
            const uint32_t upperAddiWithIBit = makeVuUpper(0x22u, 0xFu, 0u, 1u, 2u) | 0x80000000u; // ADDi.xyzw vf2, vf1
            writeVuInstructionPair(fx.code, 0u, lowerImmediate, upperAddiWithIBit);

            VU1Interpreter vu1;
            vu1.state().i = 2.0f;
            vu1.state().vf[1][0] = 1.0f;
            vu1.state().vf[1][1] = 2.0f;
            vu1.state().vf[1][2] = 3.0f;
            vu1.state().vf[1][3] = 4.0f;

            vu1.execute(fx.code, PS2_VU1_CODE_SIZE, fx.data, PS2_VU1_DATA_SIZE, fx.gs, &fx.mem, 0u, 0u, 0u, 1u);

            t.Equals(vu1.state().vf[2][0], 0.0f,
                     "ADDi result should remain in the FMAC pipeline");
            t.Equals(vu1.state().i, 7.0f,
                     "LOI should become visible after the upper from the same pair");
            vu1.resume(fx.code, PS2_VU1_CODE_SIZE, fx.data, PS2_VU1_DATA_SIZE,
                       fx.gs, &fx.mem, 0u, 0u, 3u);
            t.Equals(vu1.state().vf[2][0], 3.0f, "ADDi should use old I for x");
            t.Equals(vu1.state().vf[2][1], 4.0f, "ADDi should use old I for y");
            t.Equals(vu1.state().vf[2][2], 5.0f, "ADDi should use old I for z");
            t.Equals(vu1.state().vf[2][3], 6.0f, "ADDi should use old I for w");
            t.Equals(vu1.state().i, 7.0f, "LOI should commit lower immediate into I after upper execution");
        });

        tc.Run("ITOF converts the raw signed integer bits without float normalization", [](TestCase &t)
        {
            Vu1Fixture fx;
            t.IsTrue(fx.initialize(), "VU1 fixture should initialize");

            writeVuInstructionPair(
                fx.code, 0u, 0u,
                makeVuUpperSpecial(0x10u, 0xFu, 2u, 1u));

            VU1Interpreter vu1;
            const int32_t raw[4] = {1, -16, 4096, -32768};
            std::memcpy(vu1.state().vf[1], raw, sizeof(raw));
            vu1.execute(fx.code, PS2_VU1_CODE_SIZE,
                        fx.data, PS2_VU1_DATA_SIZE, fx.gs, &fx.mem,
                        0u, 0u, 0u, 4u);

            t.Equals(vu1.state().vf[2][0], 1.0f,
                     "ITOF0 must not flush an integer bit pattern that resembles a denormal");
            t.Equals(vu1.state().vf[2][1], -16.0f,
                     "ITOF0 must preserve negative integer bit patterns");
            t.Equals(vu1.state().vf[2][2], 4096.0f,
                     "ITOF0 should convert positive fixed-point source bits");
            t.Equals(vu1.state().vf[2][3], -32768.0f,
                     "ITOF0 should convert negative fixed-point source bits");
        });

        tc.Run("MTIR decodes fsf as a component selector", [](TestCase &t)
        {
            Vu1Fixture fx;
            t.IsTrue(fx.initialize(), "VU1 fixture should initialize");

            for (uint32_t component = 0; component < 4u; ++component)
            {
                writeVuInstructionPair(
                    fx.code, component * 8u,
                    makeVuLowerSpecial(0x3Cu, 1u,
                                       static_cast<uint8_t>(component + 2u),
                                       0u,
                                       static_cast<uint8_t>(component)),
                    kVuUpperNop);
            }

            VU1Interpreter vu1;
            const uint32_t raw[4] = {0x00001111u, 0x00002222u, 0x00003333u, 0x00004444u};
            std::memcpy(vu1.state().vf[1], raw, sizeof(raw));
            vu1.execute(fx.code, PS2_VU1_CODE_SIZE,
                        fx.data, PS2_VU1_DATA_SIZE, fx.gs, &fx.mem,
                        0u, 0u, 0u, 4u);

            t.Equals(vu1.state().vi[2], 0x1111,
                     "MTIR fsf=x should read VF.x");
            t.Equals(vu1.state().vi[3], 0x2222,
                     "MTIR fsf=y should read VF.y");
            t.Equals(vu1.state().vi[4], 0x3333,
                     "MTIR fsf=z should read VF.z");
            t.Equals(vu1.state().vi[5], 0x4444,
                     "MTIR fsf=w should read VF.w");
        });

        tc.Run("LQ and SQ use VI qword addressing and destination masks", [](TestCase &t)
        {
            Vu1Fixture fx;
            t.IsTrue(fx.initialize(), "VU1 fixture should initialize");

            const float sourceQw[4] = {10.0f, 20.0f, 30.0f, 40.0f};
            const float destQw[4] = {-1.0f, -2.0f, -3.0f, -4.0f};
            writeVuQword(fx.data, 3u, sourceQw);
            writeVuQword(fx.data, 5u, destQw);
            writeVuInstructionPair(fx.code, 0u, makeVuLq(0x5u, 4u, 1u, 1), kVuUpperNop); // LQ.yw vf4, 1(vi1)
            writeVuInstructionPair(fx.code, 8u, makeVuSq(0xAu, 4u, 2u, 1), kVuUpperNop); // SQ.xz vf4, 1(vi2)

            VU1Interpreter vu1;
            vu1.state().vi[1] = 2;
            vu1.state().vi[2] = 4;
            vu1.state().vf[4][0] = 100.0f;
            vu1.state().vf[4][1] = 200.0f;
            vu1.state().vf[4][2] = 300.0f;
            vu1.state().vf[4][3] = 400.0f;

            vu1.execute(fx.code, PS2_VU1_CODE_SIZE, fx.data, PS2_VU1_DATA_SIZE, fx.gs, &fx.mem, 0u, 0u, 0u, 3u);

            t.Equals(vu1.state().vf[4][1], 200.0f,
                     "LQ result should remain hidden before its fourth cycle");
            vu1.resume(fx.code, PS2_VU1_CODE_SIZE, fx.data, PS2_VU1_DATA_SIZE,
                       fx.gs, &fx.mem, 0u, 0u, 1u);
            t.Equals(vu1.state().vf[4][0], 100.0f, "LQ.yw should preserve x");
            t.Equals(vu1.state().vf[4][1], 20.0f, "LQ.yw should load y");
            t.Equals(vu1.state().vf[4][2], 300.0f, "LQ.yw should preserve z");
            t.Equals(vu1.state().vf[4][3], 40.0f, "LQ.yw should load w");

            float stored[4] = {};
            readVuQword(fx.data, 5u, stored);
            t.Equals(stored[0], 100.0f, "SQ.xz should store x");
            t.Equals(stored[1], -2.0f, "SQ.xz should preserve y");
            t.Equals(stored[2], 300.0f, "SQ.xz should store z");
            t.Equals(stored[3], -4.0f, "SQ.xz should preserve w");
            t.Equals(vu1.state().cycles, static_cast<uint64_t>(4u),
                     "disjoint LQ/SQ lanes should issue without delaying LQ writeback");
        });

        tc.Run("integer lower ops keep VI0 hardwired to zero", [](TestCase &t)
        {
            Vu1Fixture fx;
            t.IsTrue(fx.initialize(), "VU1 fixture should initialize");

            writeVuInstructionPair(fx.code, 0u, makeVuIaddiu(2u, 1u, 5), kVuUpperNop);      // IADDIU vi2, vi1, 5
            writeVuInstructionPair(fx.code, 8u, makeVuIaddiu(0u, 2u, 7), kVuUpperNop);      // IADDIU vi0, vi2, 7
            writeVuInstructionPair(fx.code, 16u, makeVuLowerDirect(0x30u, 2u, 1u, 3u), kVuUpperNop); // IADD vi3, vi2, vi1

            VU1Interpreter vu1;
            vu1.state().vi[0] = 99;
            vu1.state().vi[1] = 10;

            vu1.execute(fx.code, PS2_VU1_CODE_SIZE, fx.data, PS2_VU1_DATA_SIZE, fx.gs, &fx.mem, 0u, 0u, 0u, 3u);

            t.Equals(vu1.state().vi[2], 15, "IADDIU should add signed immediate to VI source");
            t.Equals(vu1.state().vi[3], 25, "IADD should add VI source registers");
            t.Equals(vu1.state().vi[0], 0, "VI0 should remain hardwired to zero");
        });

        tc.Run("XTOP and XITOP expose VIF TOP values to VI registers", [](TestCase &t)
        {
            Vu1Fixture fx;
            t.IsTrue(fx.initialize(), "VU1 fixture should initialize");

            writeVuInstructionPair(fx.code, 0u, makeVuLowerSpecial(0x68u, 0u, 2u), kVuUpperNop); // XTOP vi2
            writeVuInstructionPair(fx.code, 8u, makeVuLowerSpecial(0x69u, 0u, 3u), kVuUpperNop); // XITOP vi3

            VU1Interpreter vu1;
            vu1.execute(fx.code, PS2_VU1_CODE_SIZE, fx.data, PS2_VU1_DATA_SIZE, fx.gs, &fx.mem, 0u, 0x123u, 0x2ABu, 2u);

            t.Equals(vu1.state().vi[2], 0x123, "XTOP should move TOP into the target VI register");
            t.Equals(vu1.state().vi[3], 0x2AB, "XITOP should move ITOP into the target VI register");
        });

        tc.Run("lower branch commits after one delay-slot instruction", [](TestCase &t)
        {
            Vu1Fixture fx;
            t.IsTrue(fx.initialize(), "VU1 fixture should initialize");

            writeVuInstructionPair(fx.code, 0u, makeVuBranch(2), kVuUpperNop);              // target pc = 24
            writeVuInstructionPair(fx.code, 8u, makeVuIaddiu(1u, 0u, 1), kVuUpperNop);      // delay slot
            writeVuInstructionPair(fx.code, 16u, makeVuIaddiu(2u, 0u, 99), kVuUpperNop);    // skipped
            writeVuInstructionPair(fx.code, 24u, makeVuIaddiu(3u, 0u, 7), kVuUpperNop);     // branch target

            VU1Interpreter vu1;
            vu1.execute(fx.code, PS2_VU1_CODE_SIZE, fx.data, PS2_VU1_DATA_SIZE, fx.gs, &fx.mem, 0u, 0u, 0u, 3u);

            t.Equals(vu1.state().vi[1], 1, "branch delay slot should execute");
            t.Equals(vu1.state().vi[2], 0, "instruction between delay slot and target should be skipped");
            t.Equals(vu1.state().vi[3], 7, "branch target should execute after the delay slot");
        });

        tc.Run("lower side sees old VF value when upper writes the same register", [](TestCase &t)
        {
            Vu1Fixture fx;
            t.IsTrue(fx.initialize(), "VU1 fixture should initialize");

            writeVuInstructionPair(fx.code,
                                   0u,
                                   makeVuSq(0xFu, 1u, 1u, 0),                 // SQ.xyzw vf1, 0(vi1)
                                   makeVuUpper(0x28u, 0xFu, 3u, 2u, 1u));     // ADD.xyzw vf1, vf2, vf3

            VU1Interpreter vu1;
            vu1.state().vi[1] = 6;
            vu1.state().vf[1][0] = 1.0f;
            vu1.state().vf[1][1] = 2.0f;
            vu1.state().vf[1][2] = 3.0f;
            vu1.state().vf[1][3] = 4.0f;
            vu1.state().vf[2][0] = 10.0f;
            vu1.state().vf[2][1] = 20.0f;
            vu1.state().vf[2][2] = 30.0f;
            vu1.state().vf[2][3] = 40.0f;
            vu1.state().vf[3][0] = 100.0f;
            vu1.state().vf[3][1] = 200.0f;
            vu1.state().vf[3][2] = 300.0f;
            vu1.state().vf[3][3] = 400.0f;

            vu1.execute(fx.code, PS2_VU1_CODE_SIZE, fx.data, PS2_VU1_DATA_SIZE, fx.gs, &fx.mem, 0u, 0u, 0u, 2u);

            float stored[4] = {};
            readVuQword(fx.data, 6u, stored);
            t.Equals(stored[0], 1.0f, "SQ should observe old VF value for x");
            t.Equals(stored[1], 2.0f, "SQ should observe old VF value for y");
            t.Equals(stored[2], 3.0f, "SQ should observe old VF value for z");
            t.Equals(stored[3], 4.0f, "SQ should observe old VF value for w");
            vu1.resume(fx.code, PS2_VU1_CODE_SIZE, fx.data, PS2_VU1_DATA_SIZE,
                       fx.gs, &fx.mem, 0u, 0u, 2u);
            t.Equals(vu1.state().vf[1][0], 110.0f, "upper ADD should write x after lower read");
            t.Equals(vu1.state().vf[1][1], 220.0f, "upper ADD should write y after lower read");
            t.Equals(vu1.state().vf[1][2], 330.0f, "upper ADD should write z after lower read");
            t.Equals(vu1.state().vf[1][3], 440.0f, "upper ADD should write w after lower read");
        });

        tc.Run("upper suppresses only the colliding lower VF write", [](TestCase &t)
        {
            Vu1Fixture fx;
            t.IsTrue(fx.initialize(), "VU1 fixture should initialize");

            const float loaded[4] = {90.0f, 91.0f, 92.0f, 93.0f};
            writeVuQword(fx.data, 5u, loaded);
            writeVuInstructionPair(
                fx.code,
                0u,
                makeVuLowerSpecial(0x34u, 1u, 1u, 0u, 0xFu),
                makeVuUpper(0x28u, 0x8u, 3u, 2u, 1u));

            VU1Interpreter vu1;
            vu1.state().vi[1] = 5;
            vu1.state().vf[1][0] = 1.0f;
            vu1.state().vf[1][1] = 2.0f;
            vu1.state().vf[1][2] = 3.0f;
            vu1.state().vf[1][3] = 4.0f;
            vu1.state().vf[2][0] = 10.0f;
            vu1.state().vf[3][0] = 100.0f;

            vu1.execute(fx.code, PS2_VU1_CODE_SIZE,
                        fx.data, PS2_VU1_DATA_SIZE, fx.gs, &fx.mem,
                        0u, 0u, 0u, 1u);

            t.Equals(vu1.state().vf[1][0], 1.0f,
                     "upper write should remain pending until the FMAC writeback cycle");
            t.Equals(vu1.state().vi[1], 6,
                     "LQI post-increment should commit after one cycle");
            vu1.resume(fx.code, PS2_VU1_CODE_SIZE,
                       fx.data, PS2_VU1_DATA_SIZE, fx.gs, &fx.mem,
                       0u, 0u, 3u);
            t.Equals(vu1.state().vf[1][0], 110.0f,
                     "upper x should be written");
            t.Equals(vu1.state().vf[1][1], 2.0f,
                     "discarded lower must not leak y into the upper result");
            t.Equals(vu1.state().vf[1][2], 3.0f,
                     "discarded lower must not leak z into the upper result");
            t.Equals(vu1.state().vf[1][3], 4.0f,
                      "discarded lower must not leak w into the upper result");
            t.Equals(vu1.state().vi[1], 6,
                     "LQI post-increment must survive suppression of its colliding VF write");
        });

        tc.Run("upper and lower both read the pre-pair VF state", [](TestCase &t)
        {
            Vu1Fixture fx;
            t.IsTrue(fx.initialize(), "VU1 fixture should initialize");

            writeVuInstructionPair(
                fx.code, 0u,
                makeVuLowerSpecial(0x30u, 1u, 2u, 0u, 0x8u),
                makeVuUpper(0x28u, 0x8u, 3u, 2u, 1u));

            VU1Interpreter vu1;
            vu1.state().vf[1][0] = 10.0f;
            vu1.state().vf[2][0] = 20.0f;
            vu1.state().vf[3][0] = 1.0f;
            vu1.execute(fx.code, PS2_VU1_CODE_SIZE,
                        fx.data, PS2_VU1_DATA_SIZE, fx.gs, &fx.mem,
                        0u, 0u, 0u, 1u);

            vu1.resume(fx.code, PS2_VU1_CODE_SIZE,
                       fx.data, PS2_VU1_DATA_SIZE, fx.gs, &fx.mem,
                       0u, 0u, 3u);
            t.Equals(vu1.state().vf[1][0], 21.0f,
                     "upper must read vf2 before lower MOVE overwrites it");
            t.Equals(vu1.state().vf[2][0], 10.0f,
                     "lower must read vf1 before upper ADD overwrites it");
        });

        tc.Run("FMAC dependency stalls only the lanes that are read", [](TestCase &t)
        {
            Vu1Fixture fx;
            t.IsTrue(fx.initialize(), "VU1 fixture should initialize");

            writeVuInstructionPair(
                fx.code, 0u, 0u,
                makeVuUpper(0x28u, 0x8u, 2u, 1u, 3u));
            writeVuInstructionPair(
                fx.code, 8u, 0u,
                makeVuUpper(0x28u, 0x8u, 2u, 3u, 4u));

            VU1Interpreter vu1;
            vu1.state().vf[1][0] = 1.0f;
            vu1.state().vf[2][0] = 2.0f;
            vu1.execute(fx.code, PS2_VU1_CODE_SIZE,
                        fx.data, PS2_VU1_DATA_SIZE, fx.gs, &fx.mem,
                        0u, 0u, 0u, 5u);

            t.Equals(vu1.state().vf[4][0], 0.0f,
                     "the dependent result should remain pending until its own writeback");
            vu1.resume(fx.code, PS2_VU1_CODE_SIZE,
                       fx.data, PS2_VU1_DATA_SIZE, fx.gs, &fx.mem,
                       0u, 0u, 3u);
            t.Equals(vu1.state().vf[4][0], 5.0f,
                     "dependent ADD should consume the completed x lane");
            t.Equals(vu1.state().cycles, static_cast<uint64_t>(8u),
                     "dependency stall and the dependent FMAC writeback must both consume cycles");
        });

        tc.Run("ACC forwarding feeds the next upper instruction without a dependency stall", [](TestCase &t)
        {
            Vu1Fixture fx;
            t.IsTrue(fx.initialize(), "VU1 fixture should initialize");

            writeVuInstructionPair(
                fx.code, 0u, 0u,
                makeVuUpperSpecial(0x28u, 0x8u, 2u, 1u)); // ADDA.x acc, vf1, vf2
            writeVuInstructionPair(
                fx.code, 8u, 0u,
                makeVuUpper(0x29u, 0x8u, 4u, 3u, 5u)); // MADD.x vf5, vf3, vf4

            VU1Interpreter vu1;
            vu1.state().vf[1][0] = 1.0f;
            vu1.state().vf[2][0] = 10.0f;
            vu1.state().vf[3][0] = 2.0f;
            vu1.state().vf[4][0] = 3.0f;
            vu1.execute(fx.code, PS2_VU1_CODE_SIZE,
                        fx.data, PS2_VU1_DATA_SIZE, fx.gs, &fx.mem,
                        0u, 0u, 0u, 5u);

            t.Equals(vu1.state().acc[0], 11.0f,
                     "ADDA should forward ACC to the following upper instruction");
            t.Equals(vu1.state().vf[5][0], 17.0f,
                     "MADD should consume the forwarded ACC value without stalling");
            t.Equals(vu1.state().cycles, static_cast<uint64_t>(5u),
                     "ACC forwarding must not introduce a four-cycle dependency stall");
        });

        tc.Run("ILW result becomes visible after four cycles before IALU consumes it", [](TestCase &t)
        {
            Vu1Fixture fx;
            t.IsTrue(fx.initialize(), "VU1 fixture should initialize");

            const uint32_t source[4] = {0x1234u, 0u, 0u, 0u};
            std::memcpy(fx.data + 2u * 16u, source, sizeof(source));
            writeVuInstructionPair(
                fx.code, 0u, makeVuIlw(0x8u, 2u, 1u, 0), kVuUpperNop);
            writeVuInstructionPair(
                fx.code, 8u, makeVuIaddiu(3u, 2u, 1), kVuUpperNop);

            VU1Interpreter vu1;
            vu1.state().vi[1] = 2;
            vu1.execute(fx.code, PS2_VU1_CODE_SIZE,
                        fx.data, PS2_VU1_DATA_SIZE, fx.gs, &fx.mem,
                        0u, 0u, 0u, 5u);

            t.Equals(vu1.state().vi[2], 0x1234,
                     "ILW should commit the selected word after four cycles");
            t.Equals(vu1.state().vi[3], 0x1235,
                     "IADDIU should wait for and consume the ILW result");
            t.Equals(vu1.state().cycles, static_cast<uint64_t>(5u),
                     "ILW-to-IALU dependency should account for all stalled cycles");
        });

        tc.Run("DIV and SQRT update the Q register from selected vector components", [](TestCase &t)
        {
            Vu1Fixture fx;
            t.IsTrue(fx.initialize(), "VU1 fixture should initialize");

            writeVuInstructionPair(fx.code, 0u, makeVuDiv(1u, 2u, 1u, 2u), kVuUpperNop);              // Q = vf1.y / vf2.z
            writeVuInstructionPair(fx.code, 8u, makeVuLowerSpecial(0x3Bu, 0u), kVuUpperNop);          // WAITQ
            writeVuInstructionPair(fx.code, 16u, makeVuSqrt(3u, 3u), kVuUpperNop);                    // Q = sqrt(abs(vf3.w))
            writeVuInstructionPair(fx.code, 24u, makeVuLowerSpecial(0x3Bu, 0u), kVuUpperNop);         // WAITQ

            VU1Interpreter vu1;
            vu1.state().vf[1][1] = 18.0f;
            vu1.state().vf[2][2] = 3.0f;
            vu1.state().vf[3][3] = 25.0f;

            vu1.execute(fx.code, PS2_VU1_CODE_SIZE, fx.data, PS2_VU1_DATA_SIZE, fx.gs, &fx.mem, 0u, 0u, 0u, 8u);
            t.Equals(vu1.state().q, 6.0f, "WAITQ should expose DIV after its seven-cycle latency");
            t.Equals(vu1.state().cycles, static_cast<uint64_t>(8u),
                     "maxCycles should count FDIV stalls as elapsed VU cycles");

            vu1.resume(fx.code, PS2_VU1_CODE_SIZE, fx.data, PS2_VU1_DATA_SIZE, fx.gs, &fx.mem, 0u, 0u, 8u);
            t.Equals(vu1.state().q, 5.0f, "WAITQ should expose SQRT after its seven-cycle latency");
        });

        tc.Run("FDIV resource serializes back-to-back scalar operations", [](TestCase &t)
        {
            Vu1Fixture fx;
            t.IsTrue(fx.initialize(), "VU1 fixture should initialize");

            writeVuInstructionPair(
                fx.code, 0u,
                makeVuDiv(1u, 2u, 0u, 0u),
                kVuUpperNop); // Q = vf1.x / vf2.x
            writeVuInstructionPair(
                fx.code, 8u,
                makeVuSqrt(3u, 0u),
                kVuUpperNop); // Must wait for the shared FDIV unit.
            writeVuInstructionPair(
                fx.code, 16u,
                makeVuLowerSpecial(0x3Bu, 0u),
                kVuUpperNop); // WAITQ

            VU1Interpreter vu1;
            vu1.state().vf[1][0] = 18.0f;
            vu1.state().vf[2][0] = 3.0f;
            vu1.state().vf[3][0] = 25.0f;
            vu1.execute(fx.code, PS2_VU1_CODE_SIZE,
                        fx.data, PS2_VU1_DATA_SIZE, fx.gs, &fx.mem,
                        0u, 0u, 0u, 15u);

            t.Equals(vu1.state().q, 5.0f,
                     "the second FDIV operation should commit the final Q value");
            t.Equals(vu1.state().cycles, static_cast<uint64_t>(15u),
                     "back-to-back FDIV operations should include the resource stall");
        });

        tc.Run("FDIV commits current and sticky divide-invalid status", [](TestCase &t)
        {
            Vu1Fixture fx;
            t.IsTrue(fx.initialize(), "VU1 fixture should initialize");

            writeVuInstructionPair(
                fx.code, 0u, makeVuDiv(1u, 2u, 0u, 0u),
                kVuUpperNop);
            writeVuInstructionPair(
                fx.code, 8u, makeVuLowerSpecial(0x3Bu, 0u),
                kVuUpperNop);

            VU1Interpreter vu1;
            vu1.state().vf[1][0] = 0.0f;
            vu1.state().vf[2][0] = 0.0f;
            vu1.execute(fx.code, PS2_VU1_CODE_SIZE,
                        fx.data, PS2_VU1_DATA_SIZE, fx.gs, &fx.mem,
                        0u, 0u, 0u, 8u);
            t.Equals(vu1.state().status, 0x410u,
                     "zero divided by zero should set current and sticky I");

            vu1.reset();
            vu1.state().vf[1][0] = 1.0f;
            vu1.state().vf[2][0] = 0.0f;
            vu1.execute(fx.code, PS2_VU1_CODE_SIZE,
                        fx.data, PS2_VU1_DATA_SIZE, fx.gs, &fx.mem,
                        0u, 0u, 0u, 8u);
            t.Equals(vu1.state().status, 0x820u,
                     "a nonzero numerator divided by zero should set current and sticky D");
        });

        tc.Run("EFU WAITP and RNG execute with architectural latency and state", [](TestCase &t)
        {
            Vu1Fixture fx;
            t.IsTrue(fx.initialize(), "VU1 fixture should initialize");

            writeVuInstructionPair(
                fx.code, 0u,
                makeVuLowerSpecial(0x70u, 1u),
                kVuUpperNop); // ESADD P, vf1
            writeVuInstructionPair(
                fx.code, 8u,
                makeVuLowerSpecial(0x7Bu, 0u),
                kVuUpperNop); // WAITP
            writeVuInstructionPair(
                fx.code, 16u,
                makeVuLowerSpecial(0x42u, 2u, 0u, 0u, 0x8u),
                kVuUpperNop); // RINIT R, vf2.x
            writeVuInstructionPair(
                fx.code, 24u,
                makeVuLowerSpecial(0x40u, 0u, 3u, 0u, 0x8u),
                kVuUpperNop); // RNEXT.x vf3

            VU1Interpreter vu1;
            vu1.state().vf[1][0] = 1.0f;
            vu1.state().vf[1][1] = 2.0f;
            vu1.state().vf[1][2] = 3.0f;
            vu1.state().vf[2][0] = 1.5f;
            vu1.execute(fx.code, PS2_VU1_CODE_SIZE,
                        fx.data, PS2_VU1_DATA_SIZE, fx.gs, &fx.mem,
                        0u, 0u, 0u, 14u);

            t.Equals(vu1.state().p, 14.0f,
                     "WAITP should expose ESADD after eleven cycles");
            t.Equals(vu1.state().vf[3][0], 0.0f,
                     "RNEXT vector result should respect FMAC writeback latency");
            vu1.resume(fx.code, PS2_VU1_CODE_SIZE,
                       fx.data, PS2_VU1_DATA_SIZE, fx.gs, &fx.mem,
                       0u, 0u, 3u);
            t.IsTrue(vu1.state().vf[3][0] >= 1.0f &&
                         vu1.state().vf[3][0] < 2.0f &&
                         vu1.state().vf[3][0] != 1.5f,
                      "RNEXT should advance the 23-bit R LFSR and write a 1.x value");
        });

        tc.Run("EFU resource observes throughput separately from P visibility", [](TestCase &t)
        {
            Vu1Fixture fx;
            t.IsTrue(fx.initialize(), "VU1 fixture should initialize");

            writeVuInstructionPair(
                fx.code, 0u,
                makeVuLowerSpecial(0x70u, 1u),
                kVuUpperNop); // ESADD: result at cycle 11, resource free at 10.
            writeVuInstructionPair(
                fx.code, 8u,
                makeVuLowerSpecial(0x72u, 1u),
                kVuUpperNop); // ELENG: must issue at cycle 10.
            writeVuInstructionPair(
                fx.code, 16u,
                makeVuLowerSpecial(0x7Bu, 0u),
                kVuUpperNop); // WAITP waits for ELENG at cycle 28.

            VU1Interpreter vu1;
            vu1.state().vf[1][0] = 1.0f;
            vu1.state().vf[1][1] = 2.0f;
            vu1.state().vf[1][2] = 3.0f;
            vu1.execute(fx.code, PS2_VU1_CODE_SIZE,
                        fx.data, PS2_VU1_DATA_SIZE, fx.gs, &fx.mem,
                        0u, 0u, 0u, 29u);

            t.IsTrue(vu1.state().p > 3.7f && vu1.state().p < 3.8f,
                     "WAITP should expose the second EFU result");
            t.Equals(vu1.state().cycles, static_cast<uint64_t>(29u),
                     "EFU scheduling should use opcode throughput and result latency");
        });

        tc.Run("all EFU opcodes produce P at their architectural latency", [](TestCase &t)
        {
            Vu1Fixture fx;
            t.IsTrue(fx.initialize(), "VU1 fixture should initialize");

            struct EfuCase
            {
                uint8_t opcode;
                uint32_t latency;
            };
            constexpr EfuCase cases[] = {
                {0x70u, 11u}, {0x71u, 18u}, {0x72u, 18u}, {0x73u, 24u},
                {0x74u, 54u}, {0x75u, 54u}, {0x76u, 12u}, {0x77u, 18u},
                {0x78u, 12u}, {0x79u, 29u}, {0x7Au, 12u}, {0x7Cu, 54u},
                {0x7Du, 44u}};

            for (const EfuCase &efu : cases)
            {
                std::memset(fx.code, 0, PS2_VU1_CODE_SIZE);
                writeVuInstructionPair(
                    fx.code, 0u,
                    makeVuLowerSpecial(efu.opcode, 1u, 0u, 0u, 0u),
                    kVuUpperNop);
                writeVuInstructionPair(
                    fx.code, 8u,
                    makeVuLowerSpecial(0x7Bu, 0u),
                    kVuUpperNop);

                VU1Interpreter vu1;
                vu1.state().vf[1][0] = 0.25f;
                vu1.state().vf[1][1] = 0.5f;
                vu1.state().vf[1][2] = 0.75f;
                vu1.state().vf[1][3] = 1.0f;
                vu1.execute(fx.code, PS2_VU1_CODE_SIZE,
                            fx.data, PS2_VU1_DATA_SIZE, fx.gs, &fx.mem,
                            0u, 0u, 0u, efu.latency + 1u);

                t.Equals(vu1.state().cycles,
                         static_cast<uint64_t>(efu.latency + 1u),
                         "WAITP should count every EFU stall as an elapsed VU cycle");
                t.IsTrue(std::isfinite(vu1.state().p),
                         "architected EFU opcode should commit a finite P result");
            }
        });

        tc.Run("E and enabled D/T stop with their architectural delay rules", [](TestCase &t)
        {
            Vu1Fixture fx;
            t.IsTrue(fx.initialize(), "VU1 fixture should initialize");

            writeVuInstructionPair(
                fx.code, 0u, 0u,
                kVuUpperNop | 0x40000000u);
            writeVuInstructionPair(
                fx.code, 8u, makeVuIaddiu(1u, 0u, 7),
                kVuUpperNop);
            writeVuInstructionPair(
                fx.code, 16u, makeVuIaddiu(2u, 0u, 9),
                kVuUpperNop);

            VU1Interpreter vu1;
            vu1.execute(fx.code, PS2_VU1_CODE_SIZE,
                        fx.data, PS2_VU1_DATA_SIZE, fx.gs, &fx.mem,
                        0u, 0u, 0u, 32u);
            t.Equals(vu1.state().vi[1], 7,
                     "E should execute exactly one sequential delay slot");
            t.Equals(vu1.state().vi[2], 0,
                     "E should stop before the instruction after its delay slot");

            vu1.reset();
            writeTrackedVuInstructionPair(
                fx, 0u, makeVuIaddiu(1u, 0u, 3),
                kVuUpperNop | 0x08000000u);
            writeTrackedVuInstructionPair(
                fx, 8u, makeVuIaddiu(2u, 0u, 5),
                kVuUpperNop);
            vu1.execute(fx.code, PS2_VU1_CODE_SIZE,
                        fx.data, PS2_VU1_DATA_SIZE, fx.gs, &fx.mem,
                        0u, 0u, 0u, 2u);
            t.Equals(vu1.state().vi[2], 5,
                     "T must be ignored while TE is disabled");

            vu1.reset();
            vu1.state().tBitEnabled = true;
            vu1.execute(fx.code, PS2_VU1_CODE_SIZE,
                        fx.data, PS2_VU1_DATA_SIZE, fx.gs, &fx.mem,
                        0u, 0u, 0u, 32u);
            t.Equals(vu1.state().vi[1], 3,
                     "T instruction itself should complete");
            t.Equals(vu1.state().vi[2], 0,
                     "enabled T should stop without an ordinary delay slot");
            t.IsTrue(vu1.state().stoppedByT,
                     "the stop reason should identify T");

            vu1.reset();
            vu1.state().dBitEnabled = true;
            writeTrackedVuInstructionPair(
                fx, 0u, makeVuIaddiu(1u, 0u, 4),
                kVuUpperNop | 0x10000000u);
            writeTrackedVuInstructionPair(
                fx, 8u, makeVuIaddiu(2u, 0u, 6),
                kVuUpperNop);
            vu1.execute(fx.code, PS2_VU1_CODE_SIZE,
                        fx.data, PS2_VU1_DATA_SIZE, fx.gs, &fx.mem,
                        0u, 0u, 0u, 32u);
            t.Equals(vu1.state().vi[1], 4,
                     "D instruction itself should complete");
            t.Equals(vu1.state().vi[2], 0,
                     "enabled D should stop without an ordinary delay slot");
            t.IsTrue(vu1.state().stoppedByD,
                     "the stop reason should identify D");

            vu1.resume(fx.code, PS2_VU1_CODE_SIZE,
                       fx.data, PS2_VU1_DATA_SIZE, fx.gs, &fx.mem,
                       0u, 0u, 1u);
            t.Equals(vu1.state().vi[2], 6,
                     "MSCNT-style resume should continue at the stopped TPC");
            t.IsTrue(!vu1.state().stoppedByD && !vu1.state().stoppedByT,
                     "resuming should clear the previous D/T stop reason");

            vu1.reset();
            vu1.state().tBitEnabled = true;
            writeTrackedVuInstructionPair(
                fx, 0u, makeVuBranch(1),
                kVuUpperNop | 0x08000000u);
            writeTrackedVuInstructionPair(
                fx, 8u, makeVuIaddiu(2u, 0u, 11),
                kVuUpperNop);
            writeTrackedVuInstructionPair(
                fx, 16u, makeVuIaddiu(3u, 0u, 13),
                kVuUpperNop);
            vu1.execute(fx.code, PS2_VU1_CODE_SIZE,
                        fx.data, PS2_VU1_DATA_SIZE, fx.gs, &fx.mem,
                        0u, 0u, 0u, 32u);
            t.Equals(vu1.state().vi[2], 11,
                     "T on a branch should still execute its branch delay slot");
            t.Equals(vu1.state().vi[3], 0,
                     "T on a branch should stop before executing the branch target");
            t.Equals(vu1.state().pc, 16u,
                     "the stopped TPC should be the branch destination");
        });

        tc.Run("conditional branch sees the previous VI value for one instruction", [](TestCase &t)
        {
            Vu1Fixture fx;
            t.IsTrue(fx.initialize(), "VU1 fixture should initialize");

            writeVuInstructionPair(
                fx.code, 0u, makeVuIaddiu(1u, 0u, 1),
                kVuUpperNop);
            writeVuInstructionPair(
                fx.code, 8u, makeVuIbne(1u, 0u, 2),
                kVuUpperNop);
            writeVuInstructionPair(
                fx.code, 16u, makeVuIaddiu(2u, 0u, 2),
                kVuUpperNop);
            writeVuInstructionPair(
                fx.code, 24u, makeVuIaddiu(3u, 0u, 3),
                kVuUpperNop);
            writeVuInstructionPair(
                fx.code, 32u, makeVuIaddiu(4u, 0u, 4),
                kVuUpperNop);

            VU1Interpreter vu1;
            vu1.execute(fx.code, PS2_VU1_CODE_SIZE,
                        fx.data, PS2_VU1_DATA_SIZE, fx.gs, &fx.mem,
                        0u, 0u, 0u, 4u);

            t.Equals(vu1.state().vi[2], 2,
                     "the instruction after a conditional branch remains its delay slot");
            t.Equals(vu1.state().vi[3], 3,
                     "an immediately following branch should see the pre-write VI value");

            vu1.reset();
            writeTrackedVuInstructionPair(fx, 8u, 0u, kVuUpperNop);
            writeTrackedVuInstructionPair(
                fx, 16u, makeVuIbne(1u, 0u, 2),
                kVuUpperNop);
            writeTrackedVuInstructionPair(
                fx, 40u, makeVuIaddiu(5u, 0u, 5),
                kVuUpperNop);
            vu1.execute(fx.code, PS2_VU1_CODE_SIZE,
                        fx.data, PS2_VU1_DATA_SIZE, fx.gs, &fx.mem,
                        0u, 0u, 0u, 5u);
            t.Equals(vu1.state().vi[3], 3,
                     "taken branch should still execute its delay slot");
            t.Equals(vu1.state().vi[4], 0,
                     "after one intervening instruction the branch should observe and branch on the new VI value");
            t.Equals(vu1.state().vi[5], 5,
                     "taken branch should arrive at its target after the delay slot");

            vu1.reset();
            writeTrackedVuInstructionPair(
                fx, 0u, makeVuIaddiu(1u, 0u, 1),
                makeVuUpper(0x28u, 0x8u, 2u, 1u, 3u));
            writeTrackedVuInstructionPair(
                fx, 8u, makeVuIbne(1u, 0u, 2),
                makeVuUpper(0x28u, 0x8u, 0u, 3u, 4u));
            writeTrackedVuInstructionPair(
                fx, 16u, makeVuIaddiu(2u, 0u, 2),
                kVuUpperNop);
            writeTrackedVuInstructionPair(
                fx, 24u, makeVuIaddiu(3u, 0u, 3),
                kVuUpperNop);
            writeTrackedVuInstructionPair(
                fx, 32u, makeVuIaddiu(4u, 0u, 4),
                kVuUpperNop);
            vu1.execute(fx.code, PS2_VU1_CODE_SIZE,
                        fx.data, PS2_VU1_DATA_SIZE, fx.gs, &fx.mem,
                        0u, 0u, 0u, 7u);
            t.Equals(vu1.state().vi[2], 2,
                     "a stalled conditional branch should retain its delay slot");
            t.Equals(vu1.state().vi[3], 3,
                     "the VI bypass must survive VF hazard stalls before the next pair issues");
            t.Equals(vu1.state().vi[4], 0,
                     "elapsed stall cycles must not expire the one-instruction VI bypass");
        });

        tc.Run("flag checks are visible to an immediately following branch", [](TestCase &t)
        {
            Vu1Fixture fx;
            t.IsTrue(fx.initialize(), "VU1 fixture should initialize");

            writeVuInstructionPair(
                fx.code, 0u,
                makeVuFlagImmediate(0x16u, 1u, 0x001u),
                kVuUpperNop);
            writeVuInstructionPair(
                fx.code, 8u, makeVuIbne(1u, 0u, 2),
                kVuUpperNop);
            writeVuInstructionPair(
                fx.code, 16u, makeVuIaddiu(2u, 0u, 2),
                kVuUpperNop);
            writeVuInstructionPair(
                fx.code, 24u, makeVuIaddiu(3u, 0u, 3),
                kVuUpperNop);
            writeVuInstructionPair(
                fx.code, 32u, makeVuIaddiu(4u, 0u, 4),
                kVuUpperNop);

            VU1Interpreter vu1;
            vu1.state().status = 0x001u;
            vu1.execute(fx.code, PS2_VU1_CODE_SIZE,
                        fx.data, PS2_VU1_DATA_SIZE, fx.gs, &fx.mem,
                        0u, 0u, 0u, 4u);

            t.Equals(vu1.state().vi[1], 1,
                     "FSAND should publish its result after one cycle");
            t.Equals(vu1.state().vi[2], 2,
                     "the taken branch should still execute its delay slot");
            t.Equals(vu1.state().vi[3], 0,
                     "the immediately following branch must consume the flag-check result");
            t.Equals(vu1.state().vi[4], 4,
                     "the flag-driven branch should arrive at its target");
        });

        tc.Run("JR shares the one-instruction VI branch visibility rule", [](TestCase &t)
        {
            Vu1Fixture fx;
            t.IsTrue(fx.initialize(), "VU1 fixture should initialize");

            writeVuInstructionPair(
                fx.code, 0u, makeVuIaddiu(1u, 0u, 2),
                kVuUpperNop);
            writeVuInstructionPair(
                fx.code, 8u, makeVuJr(1u),
                kVuUpperNop);
            writeVuInstructionPair(
                fx.code, 16u, makeVuIaddiu(2u, 0u, 2),
                kVuUpperNop);
            writeVuInstructionPair(
                fx.code, 24u, makeVuIaddiu(3u, 0u, 3),
                kVuUpperNop);
            writeVuInstructionPair(
                fx.code, 32u, makeVuIaddiu(4u, 0u, 4),
                kVuUpperNop);

            VU1Interpreter vu1;
            vu1.state().vi[1] = 4;
            vu1.execute(fx.code, PS2_VU1_CODE_SIZE,
                        fx.data, PS2_VU1_DATA_SIZE, fx.gs, &fx.mem,
                        0u, 0u, 0u, 4u);

            t.Equals(vu1.state().vi[1], 2,
                     "the pending IALU write should still commit normally");
            t.Equals(vu1.state().vi[2], 2,
                     "JR should execute exactly one delay-slot pair");
            t.Equals(vu1.state().vi[3], 0,
                     "JR should skip the sequential instruction after its delay slot");
            t.Equals(vu1.state().vi[4], 4,
                     "JR immediately after a VI write should branch using the previous VI value");
        });

        tc.Run("MPG upload invalidates cached VU1 decode before MSCAL", [](TestCase &t)
        {
            Vu1Fixture fx;
            t.IsTrue(fx.initialize(), "VU1 fixture should initialize");

            VU1Interpreter vu1;
            fx.mem.setVu1MscalCallback([&](uint32_t startPC, uint32_t top, uint32_t itop)
            {
                vu1.execute(fx.code,
                            PS2_VU1_CODE_SIZE,
                            fx.data,
                            PS2_VU1_DATA_SIZE,
                            fx.gs,
                            &fx.mem,
                            startPC,
                            top,
                            itop,
                            1u);
            });

            uploadVu1Mpg(fx.mem, 0u, makeVuIaddiu(1u, 0u, 1), kVuUpperNop);
            const uint32_t firstMscal = makeVifCmd(0x14u, 0u, 0u);
            fx.mem.processVIF1Data(reinterpret_cast<const uint8_t *>(&firstMscal), sizeof(firstMscal));
            t.Equals(vu1.state().vi[1], 1, "first MSCAL should execute the first uploaded program");

            uploadVu1Mpg(fx.mem, 0u, makeVuIaddiu(1u, 0u, 2), kVuUpperNop);
            const uint32_t secondMscal = makeVifCmd(0x14u, 0u, 0u);
            fx.mem.processVIF1Data(reinterpret_cast<const uint8_t *>(&secondMscal), sizeof(secondMscal));
            t.Equals(vu1.state().vi[1], 2, "second MSCAL should see the MPG-updated instruction");
        });

        tc.Run("direct VU1 code writes invalidate cached decode", [](TestCase &t)
        {
            Vu1Fixture fx;
            t.IsTrue(fx.initialize(), "VU1 fixture should initialize");

            VU1Interpreter vu1;
            fx.mem.write64(PS2_VU1_CODE_BASE, packVuInstructionPair(makeVuIaddiu(1u, 0u, 1), kVuUpperNop));
            vu1.execute(fx.code, PS2_VU1_CODE_SIZE, fx.data, PS2_VU1_DATA_SIZE, fx.gs, &fx.mem, 0u, 0u, 0u, 1u);
            t.Equals(vu1.state().vi[1], 1, "first execution should use the original direct write");

            fx.mem.write64(PS2_VU1_CODE_BASE, packVuInstructionPair(makeVuIaddiu(1u, 0u, 2), kVuUpperNop));
            vu1.execute(fx.code, PS2_VU1_CODE_SIZE, fx.data, PS2_VU1_DATA_SIZE, fx.gs, &fx.mem, 0u, 0u, 0u, 1u);
            t.Equals(vu1.state().vi[1], 2, "second execution should rebuild decode after the direct write");
        });

        tc.Run("XGKICK sends a VU memory GIF packet through PATH1", [](TestCase &t)
        {
            PS2Memory mem;
            t.IsTrue(mem.initialize(), "PS2Memory initialize should succeed");

            std::vector<std::vector<uint8_t>> captured;
            mem.setGifPacketCallback([&](const uint8_t *data, uint32_t sizeBytes)
            {
                captured.emplace_back(data, data + sizeBytes);
            });

            std::vector<uint8_t> vram(PS2_GS_VRAM_SIZE, 0u);
            GS gs;
            gs.init(vram.data(), static_cast<uint32_t>(vram.size()), nullptr);

            uint8_t *vuCode = mem.getVU1Code();
            uint8_t *vuData = mem.getVU1Data();
            std::memset(vuCode, 0, PS2_VU1_CODE_SIZE);
            std::memset(vuData, 0, PS2_VU1_DATA_SIZE);

            constexpr uint32_t kLastQw = (PS2_VU1_DATA_SIZE / 16u) - 1u;
            const uint32_t tagOffset = kLastQw * 16u;

            const uint64_t imageTag = makeGifTag(1u, GIF_FMT_IMAGE, 0u, true);
            std::memcpy(vuData + tagOffset, &imageTag, sizeof(imageTag));

            for (uint32_t i = 0; i < 16u; ++i)
            {
                vuData[i] = static_cast<uint8_t>(0xC0u + i);
            }

            const uint32_t lower = makeVuLowerSpecial(0x6Cu, 1u);
            std::memcpy(vuCode + 0u, &lower, sizeof(lower));
            const uint32_t upper = 0u;
            std::memcpy(vuCode + 4u, &upper, sizeof(upper));

            VU1Interpreter vu1;
            vu1.state().vi[1] = static_cast<int32_t>(kLastQw);
            vu1.execute(vuCode,
                        PS2_VU1_CODE_SIZE,
                        vuData,
                        PS2_VU1_DATA_SIZE,
                        gs,
                        &mem,
                        0u,
                        0u,
                        0u,
                        3u);

            t.Equals(captured.size(), static_cast<size_t>(1u), "XGKICK should emit one wrapped GIF packet");
            if (!captured.empty())
            {
                t.Equals(captured[0].size(), static_cast<size_t>(32u), "wrapped packet should include tag plus one qword payload");
                bool payloadOk = true;
                for (uint32_t i = 0; i < 16u; ++i)
                {
                    if (captured[0].size() < 32u || captured[0][16u + i] != static_cast<uint8_t>(0xC0u + i))
                    {
                        payloadOk = false;
                        break;
                    }
                }
                t.IsTrue(payloadOk, "wrapped payload should be copied from start of VU1 memory");
            }
        });

        tc.Run("XGKICK observes stores committed before a future PATH1 qword", [](TestCase &t)
        {
            PS2Memory mem;
            t.IsTrue(mem.initialize(), "PS2Memory initialize should succeed");

            std::vector<std::vector<uint8_t>> captured;
            mem.setGifPacketCallback([&](const uint8_t *packet, uint32_t sizeBytes)
            {
                captured.emplace_back(packet, packet + sizeBytes);
            });

            std::vector<uint8_t> vram(PS2_GS_VRAM_SIZE, 0u);
            GS gs;
            gs.init(vram.data(), static_cast<uint32_t>(vram.size()), nullptr);

            uint8_t *code = mem.getVU1Code();
            uint8_t *data = mem.getVU1Data();
            std::memset(code, 0, PS2_VU1_CODE_SIZE);
            std::memset(data, 0xFF, PS2_VU1_DATA_SIZE);

            const uint64_t imageTag = makeGifTag(1u, GIF_FMT_IMAGE, 0u, true);
            std::memset(data, 0, 16u);
            std::memcpy(data, &imageTag, sizeof(imageTag));
            writeVuInstructionPair(
                code, 0u,
                makeVuLowerSpecial(0x6Cu, 1u),
                kVuUpperNop);
            writeVuInstructionPair(
                code, 8u,
                makeVuSq(0xFu, 4u, 2u, 0),
                kVuUpperNop);
            writeVuInstructionPair(code, 16u, 0u, kVuUpperNop);

            VU1Interpreter vu1;
            vu1.state().vi[1] = 0;
            vu1.state().vi[2] = 1;
            const float replacement[4] = {0.0f, 0.0f, 0.0f, 1.0f};
            std::memcpy(vu1.state().vf[4], replacement, sizeof(replacement));
            vu1.execute(code, PS2_VU1_CODE_SIZE,
                        data, PS2_VU1_DATA_SIZE, gs, &mem,
                        0u, 0u, 0u, 3u);

            t.Equals(captured.size(), static_cast<size_t>(1u),
                     "PATH1 should finish after consuming the updated payload");
            if (!captured.empty())
            {
                t.IsTrue(captured[0].size() >= 32u &&
                             std::memcmp(captured[0].data() + 16u,
                                         replacement,
                                         sizeof(replacement)) == 0,
                         "XGKICK must read each qword in its transfer cycle");
            }
        });

        tc.Run("a second XGKICK stalls until the active PATH1 transfer completes", [](TestCase &t)
        {
            PS2Memory mem;
            t.IsTrue(mem.initialize(), "PS2Memory initialize should succeed");

            std::vector<std::vector<uint8_t>> captured;
            mem.setGifPacketCallback([&](const uint8_t *packet, uint32_t sizeBytes)
            {
                captured.emplace_back(packet, packet + sizeBytes);
            });

            std::vector<uint8_t> vram(PS2_GS_VRAM_SIZE, 0u);
            GS gs;
            gs.init(vram.data(), static_cast<uint32_t>(vram.size()), nullptr);
            uint8_t *code = mem.getVU1Code();
            uint8_t *data = mem.getVU1Data();
            std::memset(code, 0, PS2_VU1_CODE_SIZE);
            std::memset(data, 0, PS2_VU1_DATA_SIZE);

            const uint64_t imageTag = makeGifTag(1u, GIF_FMT_IMAGE, 0u, true);
            std::memcpy(data + 0u, &imageTag, sizeof(imageTag));
            std::memcpy(data + 32u, &imageTag, sizeof(imageTag));
            std::memset(data + 16u, 0x11, 16u);
            std::memset(data + 48u, 0x22, 16u);
            writeVuInstructionPair(
                code, 0u,
                makeVuLowerSpecial(0x6Cu, 1u),
                kVuUpperNop);
            writeVuInstructionPair(
                code, 8u,
                makeVuLowerSpecial(0x6Cu, 2u),
                kVuUpperNop);
            writeVuInstructionPair(code, 16u, 0u, kVuUpperNop);
            writeVuInstructionPair(code, 24u, 0u, kVuUpperNop);

            VU1Interpreter vu1;
            vu1.state().vi[1] = 0;
            vu1.state().vi[2] = 2;
            vu1.execute(code, PS2_VU1_CODE_SIZE,
                        data, PS2_VU1_DATA_SIZE, gs, &mem,
                        0u, 0u, 0u, 6u);

            t.Equals(captured.size(), static_cast<size_t>(2u),
                     "both PATH1 transfers should complete in issue order");
            if (captured.size() == 2u)
            {
                t.IsTrue(captured[0].size() >= 32u && captured[0][16u] == 0x11u,
                         "the first XGKICK payload should be delivered first");
                t.IsTrue(captured[1].size() >= 32u && captured[1][16u] == 0x22u,
                         "the stalled XGKICK should retain its own source address");
            }
            t.Equals(vu1.state().cycles, static_cast<uint64_t>(6u),
                     "XGKICK resource stalls should consume VU cycles");
        });

        tc.Run("synthetic Code Veronica text packet preserves black-frame PATH1 data", [](TestCase &t)
        {
            PS2Memory mem;
            t.IsTrue(mem.initialize(), "PS2Memory initialize should succeed");

            std::vector<std::vector<uint8_t>> captured;
            mem.setGifPacketCallback([&](const uint8_t *data, uint32_t sizeBytes)
            {
                captured.emplace_back(data, data + sizeBytes);
            });

            std::vector<uint8_t> vram(PS2_GS_VRAM_SIZE, 0u);
            GS gs;
            gs.init(vram.data(), static_cast<uint32_t>(vram.size()), nullptr);

            uint8_t *code = mem.getVU1Code();
            uint8_t *data = mem.getVU1Data();
            std::memset(code, 0, PS2_VU1_CODE_SIZE);
            std::memset(data, 0, PS2_VU1_DATA_SIZE);

            const uint64_t imageTag = makeGifTag(1u, GIF_FMT_IMAGE, 0u, true);
            std::memcpy(data, &imageTag, sizeof(imageTag));
            writeVuInstructionPair(
                code, 0u, 0u,
                makeVuUpper(0x28u, 0xFu, 3u, 2u, 4u));
            writeVuInstructionPair(
                code, 8u,
                makeVuSq(0xFu, 4u, 2u, 0),
                kVuUpperNop);
            writeVuInstructionPair(
                code, 16u,
                makeVuLowerSpecial(0x6Cu, 1u),
                kVuUpperNop);

            VU1Interpreter vu1;
            vu1.state().vi[1] = 0;
            vu1.state().vi[2] = 1;
            const float a[4] = {0.0f, 0.0f, 0.0f, 0.0f};
            const float b[4] = {0.0f, 0.0f, 0.0f, 1.0f};
            std::memcpy(vu1.state().vf[2], a, sizeof(a));
            std::memcpy(vu1.state().vf[3], b, sizeof(b));

            vu1.execute(code, PS2_VU1_CODE_SIZE,
                        data, PS2_VU1_DATA_SIZE, gs, &mem,
                        0u, 0u, 0u, 10u);

            t.Equals(captured.size(), static_cast<size_t>(1u),
                     "the synthetic scene should emit exactly one PATH1 packet");
            if (!captured.empty())
            {
                const float expected[4] = {0.0f, 0.0f, 0.0f, 1.0f};
                t.Equals(captured[0].size(), static_cast<size_t>(32u),
                         "text regression packet should contain one image qword");
                t.IsTrue(captured[0].size() >= 32u &&
                             std::memcmp(captured[0].data() + 16u,
                                         expected,
                                         sizeof(expected)) == 0,
                         "PATH1 must observe the post-FMAC store, not stale blue/magenta data");
            }
        });

        tc.Run("MSCAL can start a VU1 XGKICK program and update GS VRAM", [](TestCase &t)
        {
            PS2Memory mem;
            t.IsTrue(mem.initialize(), "PS2Memory initialize should succeed");

            GS gs;
            gs.init(mem.getGSVRAM(), static_cast<uint32_t>(PS2_GS_VRAM_SIZE), &mem.gs());
            GifArbiter arbiter([&](const uint8_t *data, uint32_t sizeBytes)
            {
                gs.processGIFPacket(data, sizeBytes);
            });
            mem.setGifArbiter(&arbiter);

            const uint64_t bitblt =
                (static_cast<uint64_t>(0u) << 0) |
                (static_cast<uint64_t>(1u) << 16) |
                (static_cast<uint64_t>(0u) << 24) |
                (static_cast<uint64_t>(0u) << 32) |
                (static_cast<uint64_t>(1u) << 48) |
                (static_cast<uint64_t>(0u) << 56);
            gs.writeRegister(GS_REG_BITBLTBUF, bitblt);
            gs.writeRegister(GS_REG_TRXPOS, 0ull);
            gs.writeRegister(GS_REG_TRXREG, (4ull << 0) | (1ull << 32));
            gs.writeRegister(GS_REG_TRXDIR, 0ull);

            uint8_t *vuCode = mem.getVU1Code();
            uint8_t *vuData = mem.getVU1Data();
            std::memset(vuCode, 0, PS2_VU1_CODE_SIZE);
            std::memset(vuData, 0, PS2_VU1_DATA_SIZE);

            const uint32_t lower = makeVuLowerSpecial(0x6Cu, 0u);
            std::memcpy(vuCode + 0u, &lower, sizeof(lower));
            const uint32_t upper = 0u;
            std::memcpy(vuCode + 4u, &upper, sizeof(upper));

            const uint64_t gifTag = makeGifTag(1u, GIF_FMT_IMAGE, 0u, true);
            std::memcpy(vuData + 0u, &gifTag, sizeof(gifTag));
            const uint64_t tagHi = 0u;
            std::memcpy(vuData + 8u, &tagHi, sizeof(tagHi));
            for (uint32_t i = 0; i < 16u; ++i)
            {
                vuData[16u + i] = static_cast<uint8_t>(0x90u + i);
            }

            VU1Interpreter vu1;
            mem.setVu1MscalCallback([&](uint32_t startPC, uint32_t top, uint32_t itop)
            {
                vu1.execute(vuCode,
                            PS2_VU1_CODE_SIZE,
                            vuData,
                            PS2_VU1_DATA_SIZE,
                            gs,
                            &mem,
                            startPC,
                            top,
                            itop,
                            3u);
            });

            const uint32_t mscalCmd = makeVifCmd(0x14u, 0u, 0u);
            mem.processVIF1Data(reinterpret_cast<const uint8_t *>(&mscalCmd), sizeof(mscalCmd));

            const uint8_t *vramOut = mem.getGSVRAM();
            bool imageOk = true;
            for (uint32_t x = 0; x < 4u && imageOk; ++x)
            {
                const uint32_t off = GSPSMCT32::addrPSMCT32(0u, 1u, x, 0u);
                for (uint32_t c = 0; c < 4u; ++c)
                {
                    if (vramOut[off + c] != static_cast<uint8_t>(0x90u + x * 4u + c))
                    {
                        imageOk = false;
                        break;
                    }
                }
            }
            t.IsTrue(imageOk, "MSCAL-triggered XGKICK should route PATH1 packet into GS VRAM");
        });

        tc.Run("standalone VU1 code honors the nullable PS2Memory API", [](TestCase &t)
        {
            std::vector<uint8_t> code(8u, 0u);
            std::vector<uint8_t> data(16u, 0u);
            std::vector<uint8_t> vram(PS2_GS_VRAM_SIZE, 0u);
            GS gs;
            gs.init(vram.data(), static_cast<uint32_t>(vram.size()), nullptr);

            VU1Interpreter vu1;
            vu1.execute(code.data(), static_cast<uint32_t>(code.size()),
                        data.data(), static_cast<uint32_t>(data.size()),
                        gs, nullptr, 0u, 0u, 0u, 1u);

            t.Equals(vu1.state().pc, 0u,
                     "external code should execute and wrap without dereferencing a null memory tracker");
        });

        tc.Run("VU1 status-immediate ops decode IMM12 and their target VI", [](TestCase &t)
        {
            Vu1Fixture fx;
            t.IsTrue(fx.initialize(), "VU1 fixture should initialize");

            writeVuInstructionPair(fx.code, 0u,
                                   makeVuFlagImmediate(0x14u, 5u, 0x812u),
                                   kVuUpperNop);
            writeVuInstructionPair(fx.code, 8u,
                                   makeVuFlagImmediate(0x16u, 6u, 0x810u),
                                   kVuUpperNop);
            writeVuInstructionPair(fx.code, 16u,
                                   makeVuFlagImmediate(0x17u, 7u, 0x040u),
                                   kVuUpperNop);

            VU1Interpreter vu1;
            vu1.state().status = 0x812u;
            vu1.execute(fx.code, PS2_VU1_CODE_SIZE,
                        fx.data, PS2_VU1_DATA_SIZE, fx.gs, &fx.mem,
                        0u, 0u, 0u, 3u);

            t.Equals(vu1.state().vi[5], 1,
                     "FSEQ should compare all 12 immediate bits and write IT");
            t.Equals(vu1.state().vi[6], 0x810,
                     "FSAND should return the masked 12-bit status in IT");
            t.Equals(vu1.state().vi[7], 0x852,
                     "FSOR should return the 12-bit OR value rather than a boolean");
            t.Equals(vu1.state().vi[1], 0,
                     "status-immediate ops should not hardcode VI1");
        });

        tc.Run("VU1 FSSET enters the four-cycle flag pipeline", [](TestCase &t)
        {
            Vu1Fixture fx;
            t.IsTrue(fx.initialize(), "VU1 fixture should initialize");

            writeVuInstructionPair(fx.code, 0u,
                                   makeVuFlagImmediate(0x15u, 0u, 0xA80u),
                                   kVuUpperNop);

            VU1Interpreter vu1;
            vu1.state().status = 0x015u;
            vu1.execute(fx.code, PS2_VU1_CODE_SIZE,
                        fx.data, PS2_VU1_DATA_SIZE, fx.gs, &fx.mem,
                        0u, 0u, 0u, 3u);
            t.Equals(vu1.state().status, 0x015u,
                     "FSSET should not be visible before four cycles elapse");

            vu1.resume(fx.code, PS2_VU1_CODE_SIZE,
                       fx.data, PS2_VU1_DATA_SIZE, fx.gs, &fx.mem,
                       0u, 0u, 1u);
            t.Equals(vu1.state().status, 0xA95u,
                     "FSSET should replace sticky bits while preserving current and D/I bits");
        });

        tc.Run("VU1 has one flag pipeline and FSSET wins a same-pair conflict", [](TestCase &t)
        {
            Vu1Fixture fx;
            t.IsTrue(fx.initialize(), "VU1 fixture should initialize");

            writeVuInstructionPair(fx.code, 0u,
                                   makeVuFlagImmediate(0x15u, 0u, 0xA80u),
                                   makeVuUpper(0x28u, 0xAu, 2u, 1u, 3u));
            for (uint32_t pc = 8u; pc <= 32u; pc += 8u)
                writeVuInstructionPair(fx.code, pc, 0u, kVuUpperNop);

            VU1Interpreter vu1;
            vu1.state().vf[1][0] = 1.0f;
            vu1.state().vf[1][2] = -3.0f;
            vu1.state().vf[2][0] = -1.0f;
            vu1.state().vf[2][2] = 1.0f;

            vu1.execute(fx.code, PS2_VU1_CODE_SIZE,
                        fx.data, PS2_VU1_DATA_SIZE, fx.gs, &fx.mem,
                        0u, 0u, 0u, 5u);

            t.Equals(vu1.state().mac, 0x28u,
                     "same-pair FSSET should suppress only STATUS, not the upper MAC result");
            t.Equals(vu1.state().status, 0xA80u,
                     "the single runtime pipeline should commit FSSET sticky bits");
        });

        tc.Run("VU1 FMAC flags respect destination lanes and become visible after four cycles", [](TestCase &t)
        {
            Vu1Fixture fx;
            t.IsTrue(fx.initialize(), "VU1 fixture should initialize");

            writeVuInstructionPair(fx.code, 0u, 0u,
                                   makeVuUpper(0x28u, 0xAu, 2u, 1u, 3u));
            writeVuInstructionPair(fx.code, 8u,
                                   makeVuFlagRegister(0x18u, 6u, 7u),
                                   kVuUpperNop);
            writeVuInstructionPair(fx.code, 16u,
                                   0u,
                                   kVuUpperNop);
            writeVuInstructionPair(fx.code, 24u,
                                   0u,
                                   kVuUpperNop);
            writeVuInstructionPair(fx.code, 32u,
                                   makeVuFlagRegister(0x1Au, 4u, 5u),
                                   kVuUpperNop);

            VU1Interpreter vu1;
            vu1.state().vf[1][0] = 1.0f;
            vu1.state().vf[1][2] = -3.0f;
            vu1.state().vf[2][0] = -1.0f;
            vu1.state().vf[2][2] = 1.0f;
            vu1.state().vi[5] = 0xFFFF;
            vu1.state().vi[7] = 0;

            vu1.execute(fx.code, PS2_VU1_CODE_SIZE,
                        fx.data, PS2_VU1_DATA_SIZE, fx.gs, &fx.mem,
                        0u, 0u, 0u, 3u);

            t.Equals(vu1.state().mac, 0u,
                     "FMAC flags should remain hidden before four cycles elapse");
            t.Equals(vu1.state().vi[6], 1,
                     "FMEQ before the commit cycle should observe the old MAC flags");

            vu1.resume(fx.code, PS2_VU1_CODE_SIZE,
                       fx.data, PS2_VU1_DATA_SIZE, fx.gs, &fx.mem,
                       0u, 0u, 2u);

            t.Equals(vu1.state().mac, 0x28u,
                     "ADD.xz should report zero on x and sign on z only");
            t.Equals(vu1.state().status, 0xC3u,
                     "FMAC commit should update current Z/S and accumulate their sticky bits");
            t.Equals(vu1.state().vi[4], 0x28,
                      "FMAND on the commit cycle should observe the new MAC flags");
        });

        tc.Run("VU1 CLIP and FCGET share the four-cycle flag timeline", [](TestCase &t)
        {
            Vu1Fixture fx;
            t.IsTrue(fx.initialize(), "VU1 fixture should initialize");

            writeVuInstructionPair(
                fx.code, 0u, 0u,
                makeVuUpperSpecial(0x1Fu, 0u, 2u, 1u));
            writeVuInstructionPair(
                fx.code, 8u,
                makeVuFlagRegister(0x1Cu, 3u, 0u),
                kVuUpperNop);
            writeVuInstructionPair(fx.code, 16u, 0u, kVuUpperNop);
            writeVuInstructionPair(fx.code, 24u, 0u, kVuUpperNop);
            writeVuInstructionPair(
                fx.code, 32u,
                makeVuFlagRegister(0x1Cu, 4u, 0u),
                kVuUpperNop);

            VU1Interpreter vu1;
            vu1.state().vf[1][0] = 2.0f;
            vu1.state().vf[2][3] = 1.0f;
            vu1.execute(fx.code, PS2_VU1_CODE_SIZE,
                        fx.data, PS2_VU1_DATA_SIZE, fx.gs, &fx.mem,
                        0u, 0u, 0u, 5u);

            t.Equals(vu1.state().vi[3], 0,
                     "FCGET before cycle four should observe the previous CLIP value");
            t.Equals(vu1.state().vi[4], 1,
                     "FCGET on cycle four should observe the committed +X CLIP bit");
            t.Equals(vu1.state().clip, 1u,
                     "CLIP should shift and commit the six new comparison bits");
        });

        tc.Run("VU1 FMAC normalizes overflow and underflow before writing results", [](TestCase &t)
        {
            Vu1Fixture fx;
            t.IsTrue(fx.initialize(), "VU1 fixture should initialize");

            writeVuInstructionPair(fx.code, 0u, 0u,
                                   makeVuUpper(0x2Au, 0xFu, 2u, 1u, 3u));

            VU1Interpreter vu1;
            vu1.state().vf[1][0] = std::numeric_limits<float>::max();
            vu1.state().vf[1][1] = std::numeric_limits<float>::min();
            vu1.state().vf[1][2] = -2.0f;
            vu1.state().vf[1][3] = 0.0f;
            vu1.state().vf[2][0] = 2.0f;
            vu1.state().vf[2][1] = 0.5f;
            vu1.state().vf[2][2] = 1.0f;
            vu1.state().vf[2][3] = 1.0f;

            vu1.execute(fx.code, PS2_VU1_CODE_SIZE,
                        fx.data, PS2_VU1_DATA_SIZE, fx.gs, &fx.mem,
                        0u, 0u, 0u, 5u);

            t.Equals(vu1.state().mac, 0x8425u,
                     "MUL should report x overflow, y underflow+zero, z sign and w zero");
            t.Equals(vu1.state().status, 0x3CFu,
                     "current and sticky status should summarize Z/S/U/O");
            t.Equals(vu1.state().vf[3][0], std::numeric_limits<float>::max(),
                     "overflow should clamp to the largest finite VU value");
            t.Equals(vu1.state().vf[3][1], 0.0f,
                     "underflow should flush to signed zero before writeback");
        });

        tc.Run("FMAC product contributes Z/S/U/O sticky flags", [](TestCase &t)
        {
            Vu1Fixture fx;
            t.IsTrue(fx.initialize(), "VU1 fixture should initialize");

            writeVuInstructionPair(
                fx.code, 0u, 0u,
                makeVuUpper(0x29u, 0x8u, 2u, 1u, 3u)); // MADD.x

            VU1Interpreter vu1;
            vu1.state().acc[0] = 1.0f;
            vu1.state().vf[1][0] = std::numeric_limits<float>::min();
            vu1.state().vf[2][0] = 0.5f;
            vu1.execute(fx.code, PS2_VU1_CODE_SIZE,
                        fx.data, PS2_VU1_DATA_SIZE, fx.gs, &fx.mem,
                        0u, 0u, 0u, 5u);

            t.Equals(vu1.state().vf[3][0], 1.0f,
                     "the accumulated FMAC result should remain normal");
            t.Equals(vu1.state().mac, 0u,
                     "MAC flags should describe the final accumulated value");
            t.Equals(vu1.state().status, 0x140u,
                     "the underflowing product should set sticky Z and U");
        });

        tc.Run("reserved opcodes stop before executing or corrupting state", [](TestCase &t)
        {
            Vu1Fixture fx;
            t.IsTrue(fx.initialize(), "VU1 fixture should initialize");

            writeVuInstructionPair(fx.code, 0u, 0u, 0x30u);
            writeVuInstructionPair(
                fx.code, 8u, makeVuIaddiu(1u, 0u, 7),
                kVuUpperNop);

            VU1Interpreter vu1;
            vu1.execute(fx.code, PS2_VU1_CODE_SIZE,
                        fx.data, PS2_VU1_DATA_SIZE, fx.gs, &fx.mem,
                        0u, 0u, 0u, 8u);

            t.Equals(vu1.state().cycles, static_cast<uint64_t>(0u),
                     "reserved opcode should stop before consuming its issue cycle");
            t.Equals(vu1.state().pc, 0u,
                     "reserved opcode should retain the diagnostic PC");
            t.Equals(vu1.state().vi[1], 0,
                     "instruction following a reserved opcode must not execute");
        });

        tc.Run("Card 2 Overlay B entry PC classifier accepts all six vehicle shader legs", [](TestCase &t)
        {
            t.IsTrue(ps2_vu1_hle::isOverlayBEntryPc(0x24C0u), "0x24C0 loader leg should be recognized");
            t.IsTrue(ps2_vu1_hle::isOverlayBEntryPc(0x2860u), "0x2860 mode 0 leg should be recognized");
            t.IsTrue(ps2_vu1_hle::isOverlayBEntryPc(0x2928u), "0x2928 mode 1 leg should be recognized");
            t.IsTrue(ps2_vu1_hle::isOverlayBEntryPc(0x2B40u), "0x2B40 mode 2 leg should be recognized");
            t.IsTrue(ps2_vu1_hle::isOverlayBEntryPc(0x2CB8u), "0x2CB8 mode 3 envmap leg should be recognized");
            t.IsTrue(ps2_vu1_hle::isOverlayBEntryPc(0x31B0u), "0x31B0 mode 8 leg should be recognized");

            t.IsFalse(ps2_vu1_hle::isOverlayBEntryPc(0x1C28u), "Overlay A body PC must not match Overlay B");
            t.IsFalse(ps2_vu1_hle::isOverlayBEntryPc(0x1B40u), "Overlay A loader PC must not match Overlay B");
            t.IsFalse(ps2_vu1_hle::isOverlayBEntryPc(0x0000u), "zero PC must not match Overlay B");
            t.IsFalse(ps2_vu1_hle::isOverlayBEntryPc(0x2868u), "mid-leg PC must not match Overlay B");
        });

        tc.Run("Card 2 Overlay B HLE falls back without mutating state on non-matching microcode", [](TestCase &t)
        {
            Vu1Fixture fx;
            t.IsTrue(fx.initialize(), "VU1 fixture should initialize");

            // Populate synthetic non-Overlay-B microcode and sentinel VU1 data.
            writeVuInstructionPair(fx.code, 0x2860u, 0u, kVuUpperNop);
            fx.data[0] = 0x5Au;
            fx.data[32u * 16u] = 0xA5u;

            VU1State state{};
            state.pc = 0x2860u;
            state.vi[4] = 0x018C;
            state.vi[9] = 0;

            uint32_t kickCount = 0u;
            ps2_vu1_hle::Vu1HleLegContext ctx{};
            ctx.state = &state;
            ctx.vuCode = fx.code;
            ctx.codeSize = PS2_VU1_CODE_SIZE;
            ctx.codeGeneration = 77ull;
            ctx.vuData = fx.data;
            ctx.dataSize = PS2_VU1_DATA_SIZE;
            ctx.xgkickUser = &kickCount;
            ctx.xgkick = [](void *user, uint32_t)
            {
                ++(*static_cast<uint32_t *>(user));
            };

            const bool handled = ps2_vu1_hle::tryRunOverlayBLeg(ctx);
            t.IsFalse(handled, "non-Overlay-B microcode hash must cleanly fall back");
            t.Equals(kickCount, 0u, "rejected Overlay B call must not issue XGKICK");
            t.Equals(state.pc, 0x2860u, "rejected Overlay B call must preserve PC");
            t.Equals(state.vi[4], static_cast<int16_t>(0x018C), "rejected Overlay B call must preserve vi04");
            t.Equals(fx.data[0], static_cast<uint8_t>(0x5Au), "rejected Overlay B call must preserve VU1 data");
            t.Equals(fx.data[32u * 16u], static_cast<uint8_t>(0xA5u), "rejected Overlay B call must preserve ring header");
        });

        tc.Run("Direct VBO toggle defaults OFF and respects kill-switch override", [](TestCase &t)
        {
            ps2_vu1_hle::setDirectVboOverrideForTests(-1);
            const char *env = std::getenv("MSAE_DIRECT_VBO");
            const bool expectedEnv = (env != nullptr && env[0] != '\0' && env[0] != '0');
            t.Equals(ps2_vu1_hle::directVboEnabled(), expectedEnv,
                     "MSAE_DIRECT_VBO should default OFF when env is unset");

            ps2_vu1_hle::setDirectVboOverrideForTests(1);
            t.IsTrue(ps2_vu1_hle::directVboEnabled(), "override=1 must enable direct VBO");

            ps2_vu1_hle::setDirectVboOverrideForTests(0);
            t.IsFalse(ps2_vu1_hle::directVboEnabled(), "kill-switch override=0 must disable direct VBO");

            ps2_vu1_hle::setDirectVboOverrideForTests(-1);
        });

        tc.Run("Direct VBO seam matches XGKICK GIF register state, ADC skip, scissor and degenerate culling", [](TestCase &t)
        {
            std::vector<uint8_t> vramGif(PS2_GS_VRAM_SIZE, 0u);
            std::vector<uint8_t> vramDirect(PS2_GS_VRAM_SIZE, 0u);

            GS gsGif;
            GS gsDirect;
            auto glGif = std::make_unique<GSGlBackend>();
            auto glDirect = std::make_unique<GSGlBackend>();
            GSGlBackend *glDirectRaw = glDirect.get();
            gsGif.setRasterBackend(std::move(glGif));
            gsDirect.setRasterBackend(std::move(glDirect));
            gsGif.init(vramGif.data(), static_cast<uint32_t>(vramGif.size()));
            gsDirect.init(vramDirect.data(), static_cast<uint32_t>(vramDirect.size()));

            // Build identical A+D GS setup packet: FRAME_1, ZBUF_1, XYOFFSET_1, SCISSOR_1, TEST_1, ALPHA_1, TEX0_1, FOGCOL
            std::vector<uint8_t> setupPkt(16u * 9u, 0u);
            const uint64_t adTagLo = 8ull | (1ull << 15u) | (1ull << 60u); // NLOOP=8, EOP=1, PACKED, NREG=1
            const uint64_t adTagHi = 0x0Eull;                              // A+D
            std::memcpy(setupPkt.data() + 0u, &adTagLo, 8u);
            std::memcpy(setupPkt.data() + 8u, &adTagHi, 8u);
            auto putAd = [&](size_t idx, uint8_t reg, uint64_t val)
            {
                const size_t off = (1u + idx) * 16u;
                const uint64_t r64 = reg;
                std::memcpy(setupPkt.data() + off, &val, 8u);
                std::memcpy(setupPkt.data() + off + 8u, &r64, 8u);
            };
            putAd(0u, GS_REG_FRAME_1, (10ull << 16u));                         // fbp=0, fbw=10, CT32
            putAd(1u, GS_REG_ZBUF_1, 0x00000080ull);                           // zbp=0x80, Z32
            putAd(2u, GS_REG_XYOFFSET_1, (2048ull << 4u) | ((2048ull << 4u) << 32u));
            putAd(3u, GS_REG_SCISSOR_1, (0ull) | (639ull << 16u) | (0ull << 32u) | (447ull << 48u));
            putAd(4u, GS_REG_TEST_1, (1ull << 16u) | (1ull << 17u));           // ZTE=1, ZTST=ALWAYS
            putAd(5u, GS_REG_ALPHA_1, 0x44ull | (0x80ull << 32u));             // (Cs-Cd)*As + Cd
            putAd(6u, GS_REG_TEX0_1, 0x0100ull | (4ull << 14u) | (6ull << 26u) | (6ull << 30u));
            putAd(7u, GS_REG_FOGCOL, 0x00112233ull);

            gsGif.processGIFPacket(setupPkt.data(), static_cast<uint32_t>(setupPkt.size()));
            gsDirect.processGIFPacket(setupPkt.data(), static_cast<uint32_t>(setupPkt.size()));

            // Construct a 6-vertex TRISTRIP containing:
            //   v0,v1,v2: valid visible triangle (kept #1)
            //   v3: ADC=1 skip bit (not drawn)
            //   v4: degenerate collinear triangle (culled)
            //   v5: valid visible triangle (kept #2)
            //   plus a second strip entirely outside scissor (culled)
            const uint16_t primReg = static_cast<uint16_t>(GS_PRIM_TRISTRIP | (1u << 3u) | (1u << 4u) | (1u << 5u) | (1u << 6u));
            auto makeDirectVert = [](float sx, float sy, uint32_t z24, float s, float tCoord, float q,
                                     uint8_t r, uint8_t g, uint8_t b, uint8_t a, uint8_t fog, uint8_t adc)
            {
                msae_gs::DirectStripVertex v{};
                v.x = 2048.0f + sx;
                v.y = 2048.0f + sy;
                v.z = z24;
                v.s = s;
                v.t = tCoord;
                v.q = q;
                v.r = r;
                v.g = g;
                v.b = b;
                v.a = a;
                v.fog = fog;
                v.adc = adc;
                return v;
            };

            const msae_gs::DirectStripVertex stripVerts[6] = {
                makeDirectVert(10.0f, 10.0f, 0x123456u, 0.1f, 0.2f, 1.0f, 200u, 100u, 50u, 128u, 0x20u, 0u),
                makeDirectVert(80.0f, 10.0f, 0x123456u, 0.9f, 0.2f, 1.0f, 180u, 120u, 60u, 128u, 0x22u, 0u),
                makeDirectVert(10.0f, 80.0f, 0x123456u, 0.1f, 0.9f, 1.0f, 160u, 140u, 70u, 128u, 0x24u, 0u), // tri 1 kept
                makeDirectVert(80.0f, 80.0f, 0x123456u, 0.9f, 0.9f, 1.0f, 140u, 160u, 80u, 128u, 0x26u, 1u), // ADC skip
                makeDirectVert(10.0f, 80.0f, 0x123456u, 0.1f, 0.9f, 1.0f, 160u, 140u, 70u, 128u, 0x28u, 0u), // degenerate (v2==v4)
                makeDirectVert(140.0f, 10.0f, 0x123456u, 0.5f, 0.5f, 1.0f, 220u, 210u, 200u, 128u, 0x2Au, 0u), // tri 2 kept
            };

            // Encode the exact same 6 vertices as a packed GIF packet (ST + RGBAQ + XYZF2)
            std::vector<uint8_t> gifPkt(16u + 6u * 48u, 0u);
            const uint64_t triTagLo = 6ull | (1ull << 15u) | (1ull << 46u) |
                                      (static_cast<uint64_t>(primReg) << 47u) | (3ull << 60u);
            const uint64_t triTagHi = 0x412ull; // ST(2), RGBAQ(1), XYZF2(4)
            std::memcpy(gifPkt.data(), &triTagLo, 8u);
            std::memcpy(gifPkt.data() + 8u, &triTagHi, 8u);
            for (size_t i = 0u; i < 6u; ++i)
            {
                const auto &dv = stripVerts[i];
                uint8_t *dst = gifPkt.data() + 16u + i * 48u;
                uint32_t sb = 0u, tb = 0u, qb = 0u;
                std::memcpy(&sb, &dv.s, 4u);
                std::memcpy(&tb, &dv.t, 4u);
                std::memcpy(&qb, &dv.q, 4u);
                const uint64_t stLo = static_cast<uint64_t>(sb) | (static_cast<uint64_t>(tb) << 32u);
                const uint64_t stHi = static_cast<uint64_t>(qb);
                const uint64_t colLo = static_cast<uint64_t>(dv.r) | (static_cast<uint64_t>(dv.g) << 32u);
                const uint64_t colHi = static_cast<uint64_t>(dv.b) | (static_cast<uint64_t>(dv.a) << 32u);
                const uint16_t vx = static_cast<uint16_t>(dv.x * 16.0f);
                const uint16_t vy = static_cast<uint16_t>(dv.y * 16.0f);
                const uint64_t xyzLo = static_cast<uint64_t>(vx) | (static_cast<uint64_t>(vy) << 32u);
                const uint64_t xyzHi = (static_cast<uint64_t>(dv.z & 0xFFFFFFu) << 4u) |
                                       (static_cast<uint64_t>(dv.fog) << 36u) |
                                       (static_cast<uint64_t>(dv.adc & 1u) << 47u);
                std::memcpy(dst + 0u, &stLo, 8u);
                std::memcpy(dst + 8u, &stHi, 8u);
                std::memcpy(dst + 16u, &colLo, 8u);
                std::memcpy(dst + 24u, &colHi, 8u);
                std::memcpy(dst + 32u, &xyzLo, 8u);
                std::memcpy(dst + 40u, &xyzHi, 8u);
            }

            gsGif.processGIFPacket(gifPkt.data(), static_cast<uint32_t>(gifPkt.size()));

            msae_gs::DirectTriStripHeader hdr{};
            hdr.vertexCount = 6u;
            hdr.primReg = primReg;
            hdr.pre = 1u;
            hdr.isXyzf2 = 1u;
            msae_gs::glResetDirectVboStats(glDirectRaw);
            const bool accepted = msae_gs::glTrySubmitDirectTriStripFromVu1(&gsDirect, hdr, stripVerts);
            t.IsTrue(accepted, "Direct VBO seam should accept valid triangle strip on GSGlBackend");

            // Also submit an off-scissor strip (x in [700..800]) and confirm it emits 0 triangles
            const msae_gs::DirectStripVertex offScissor[3] = {
                makeDirectVert(700.0f, 10.0f, 0x1000u, 0.0f, 0.0f, 1.0f, 255u, 0u, 0u, 128u, 0u, 0u),
                makeDirectVert(800.0f, 10.0f, 0x1000u, 1.0f, 0.0f, 1.0f, 255u, 0u, 0u, 128u, 0u, 0u),
                makeDirectVert(750.0f, 80.0f, 0x1000u, 0.5f, 1.0f, 1.0f, 255u, 0u, 0u, 128u, 0u, 0u),
            };
            msae_gs::DirectTriStripHeader offHdr{};
            offHdr.vertexCount = 3u;
            offHdr.primReg = primReg;
            offHdr.pre = 1u;
            offHdr.isXyzf2 = 1u;
            t.IsTrue(msae_gs::glTrySubmitDirectTriStripFromVu1(&gsDirect, offHdr, offScissor),
                     "off-scissor strip should be accepted and scissor-culled cleanly");

            msae_gs::DirectVboStats stats{};
            msae_gs::glGetDirectVboStats(glDirectRaw, stats);
            t.Equals(stats.submissions, static_cast<uint64_t>(2u), "expected 2 direct VBO submissions");
            t.Equals(stats.verticesSubmitted, static_cast<uint64_t>(9u), "expected 9 submitted direct vertices");
            t.Equals(stats.trianglesEmitted, static_cast<uint64_t>(2u),
                     "expected exactly 2 kept triangles (1 ADC skip + 1 degenerate + 1 scissor culled)");

            // Verify 1:1 GS register snapshot parity between XGKICK and Direct VBO
            const GSDebugSnapshot snapGif = gsGif.getDebugSnapshot();
            const GSDebugSnapshot snapDirect = gsDirect.getDebugSnapshot();
            t.Equals(snapDirect.prim.type, snapGif.prim.type, "PRIM type must match XGKICK");
            t.Equals(snapDirect.prim.iip, snapGif.prim.iip, "PRIM iip must match XGKICK");
            t.Equals(snapDirect.prim.tme, snapGif.prim.tme, "PRIM tme must match XGKICK");
            t.Equals(snapDirect.prim.fge, snapGif.prim.fge, "PRIM fge must match XGKICK");
            t.Equals(snapDirect.prim.abe, snapGif.prim.abe, "PRIM abe must match XGKICK");
            t.Equals(snapDirect.ctx[0].tex0.tbp0, snapGif.ctx[0].tex0.tbp0, "TEX0 must match XGKICK");
            t.Equals(snapDirect.ctx[0].alpha, snapGif.ctx[0].alpha, "ALPHA_1 must match XGKICK");
            t.Equals(snapDirect.ctx[0].test, snapGif.ctx[0].test, "TEST_1 must match XGKICK");
        });

        tc.Run("Direct VBO async SPSC ring preserves strict draw-order interleaving under concurrent producer/consumer", [](TestCase &t)
        {
            std::vector<uint8_t> vram(PS2_GS_VRAM_SIZE, 0u);
            GS gs;
            auto glBackend = std::make_unique<GSGlBackend>();
            GSGlBackend *glRaw = glBackend.get();
            gs.setRasterBackend(std::move(glBackend));
            gs.init(vram.data(), static_cast<uint32_t>(vram.size()));

            // Enable SPSC ring queueing for headless TSan producer/consumer stress.
            msae_gs::glSetDirectVboAsyncTestMode(glRaw, true);
            msae_gs::glResetDirectVboStats(glRaw);

            // Set up valid scissor/test/xyoffset synchronously first via A+D packet
            std::vector<uint8_t> initPkt(16u * 5u, 0u);
            const uint64_t tagLo = 4ull | (1ull << 15u) | (1ull << 60u);
            const uint64_t tagHi = 0x0Eull;
            std::memcpy(initPkt.data(), &tagLo, 8u);
            std::memcpy(initPkt.data() + 8u, &tagHi, 8u);
            auto putAd = [&](std::vector<uint8_t> &pkt, size_t idx, uint8_t reg, uint64_t val)
            {
                const size_t off = (1u + idx) * 16u;
                const uint64_t r64 = reg;
                std::memcpy(pkt.data() + off, &val, 8u);
                std::memcpy(pkt.data() + off + 8u, &r64, 8u);
            };
            putAd(initPkt, 0u, GS_REG_FRAME_1, (10ull << 16u));
            putAd(initPkt, 1u, GS_REG_XYOFFSET_1, (2048ull << 4u) | ((2048ull << 4u) << 32u));
            putAd(initPkt, 2u, GS_REG_SCISSOR_1, (0ull) | (639ull << 16u) | (0ull << 32u) | (447ull << 48u));
            putAd(initPkt, 3u, GS_REG_TEST_1, (1ull << 16u) | (1ull << 17u));
            gs.processGIFPacket(initPkt.data(), static_cast<uint32_t>(initPkt.size()));
            msae_gs::glDrainDirectVboAsyncTest(glRaw);

            constexpr uint32_t kIterations = 256u;
            std::atomic<bool> producerDone{false};

            std::thread consumer([&]()
            {
                while (!producerDone.load(std::memory_order_acquire))
                {
                    msae_gs::glDrainDirectVboAsyncTest(glRaw);
                    std::this_thread::yield();
                }
                msae_gs::glDrainDirectVboAsyncTest(glRaw);
            });

            // Interleave raw GIF TEX0 register updates (kind=0) with Direct VBO triangle strips (kind=4)
            std::vector<uint8_t> texPkt(32u, 0u);
            const uint64_t tLo = 1ull | (1ull << 15u) | (1ull << 60u);
            const uint64_t tHi = 0x0Eull;
            std::memcpy(texPkt.data(), &tLo, 8u);
            std::memcpy(texPkt.data() + 8u, &tHi, 8u);

            msae_gs::DirectStripVertex tri[3]{};
            tri[0].x = 2058.0f; tri[0].y = 2058.0f; tri[0].z = 0x1000u; tri[0].q = 1.0f; tri[0].r = 255u; tri[0].a = 128u;
            tri[1].x = 2128.0f; tri[1].y = 2058.0f; tri[1].z = 0x1000u; tri[1].q = 1.0f; tri[1].g = 255u; tri[1].a = 128u;
            tri[2].x = 2058.0f; tri[2].y = 2128.0f; tri[2].z = 0x1000u; tri[2].q = 1.0f; tri[2].b = 255u; tri[2].a = 128u;

            msae_gs::DirectTriStripHeader hdr{};
            hdr.vertexCount = 3u;
            hdr.primReg = static_cast<uint16_t>(GS_PRIM_TRISTRIP | (1u << 3u));
            hdr.pre = 1u;
            hdr.isXyzf2 = 1u;

            for (uint32_t i = 0u; i < kIterations; ++i)
            {
                const uint64_t tex0Val = static_cast<uint64_t>(0x0200u + i) | (4ull << 14u);
                putAd(texPkt, 0u, GS_REG_TEX0_1, tex0Val);
                gs.processGIFPacket(texPkt.data(), static_cast<uint32_t>(texPkt.size()));
                const bool ok = msae_gs::glTrySubmitDirectTriStripFromVu1(&gs, hdr, tri);
                t.IsTrue(ok, "async direct VBO enqueue must succeed");
            }

            producerDone.store(true, std::memory_order_release);
            consumer.join();
            msae_gs::glSetDirectVboAsyncTestMode(glRaw, false);

            msae_gs::DirectVboStats stats{};
            msae_gs::glGetDirectVboStats(glRaw, stats);
            t.Equals(stats.submissions, static_cast<uint64_t>(kIterations), "all async submissions counted");
            t.Equals(stats.asyncEnqueues, static_cast<uint64_t>(kIterations), "all went through SPSC async ring");
            t.Equals(stats.trianglesEmitted, static_cast<uint64_t>(kIterations), "all triangles emitted in order");

            // Final TEX0 must equal the last interleaved raw-GIF packet's TBP0
            const GSDebugSnapshot snap = gs.getDebugSnapshot();
            t.Equals(snap.ctx[0].tex0.tbp0, static_cast<uint32_t>(0x0200u + kIterations - 1u),
                     "final TEX0 proves strict FIFO ordering between kind=0 raw GIF and kind=4 direct strips");
        });

        tc.Run("Direct VBO falls back cleanly on CPU backend and unpaused debug history", [](TestCase &t)
        {
            std::vector<uint8_t> vram(PS2_GS_VRAM_SIZE, 0u);
            GS gs;
            gs.setRasterBackend(std::make_unique<GSCpuBackend>());
            gs.init(vram.data(), static_cast<uint32_t>(vram.size()));

            msae_gs::DirectStripVertex tri[3]{};
            tri[0].x = 2058.0f; tri[0].y = 2058.0f; tri[0].q = 1.0f;
            tri[1].x = 2128.0f; tri[1].y = 2058.0f; tri[1].q = 1.0f;
            tri[2].x = 2058.0f; tri[2].y = 2128.0f; tri[2].q = 1.0f;

            msae_gs::DirectTriStripHeader hdr{};
            hdr.vertexCount = 3u;
            hdr.primReg = GS_PRIM_TRISTRIP;
            hdr.pre = 1u;
            hdr.isXyzf2 = 1u;

            // CPU backend MUST decline Direct VBO so VU1 HLE cleanly falls back to XGKICK
            t.IsFalse(msae_gs::glTrySubmitDirectTriStripFromVu1(&gs, hdr, tri),
                      "CPU backend (MSAE_GS_BACKEND=cpu) must fall back to standard XGKICK");

            // Switching to GL backend with debug history unpaused must also fall back cleanly
            auto glBackend = std::make_unique<GSGlBackend>();
            GSGlBackend *glRaw = glBackend.get();
            gs.setRasterBackend(std::move(glBackend));
            gs.init(vram.data(), static_cast<uint32_t>(vram.size()));
            gs.setDebugHistoryPaused(false);
            msae_gs::glResetDirectVboStats(glRaw);

            t.IsFalse(msae_gs::glTrySubmitDirectTriStripFromVu1(&gs, hdr, tri),
                      "unpaused GS debug history must fall back to standard XGKICK");
            msae_gs::DirectVboStats stats{};
            msae_gs::glGetDirectVboStats(glRaw, stats);
            t.Equals(stats.fallbacks, static_cast<uint64_t>(1u), "fallback counter incremented");
            gs.setDebugHistoryPaused(true);
            t.IsTrue(msae_gs::glTrySubmitDirectTriStripFromVu1(&gs, hdr, tri),
                     "re-pausing debug history re-enables Direct VBO");
        });

        tc.Run("Native PS2 triangle strip index builder matches all ADC kick/skip patterns", [](TestCase &t)
        {
            constexpr uint32_t kRestart = 0xFFFFFFFFu;
            uint32_t out[32]{};

            // Normal 4-vertex strip (adc: 1,1,0,0 -> base+0, base+1, base+2, base+3)
            {
                const uint8_t adc[4]{1u, 1u, 0u, 0u};
                const uint32_t n = msae_gs::buildPs2TriStripIndices(100u, adc, 1u, 4u, false, out, 32u);
                t.Equals(n, 4u, "normal 4-vtx strip count");
                t.Equals(out[0], 100u, "normal[0]");
                t.Equals(out[1], 101u, "normal[1]");
                t.Equals(out[2], 102u, "normal[2]");
                t.Equals(out[3], 103u, "normal[3]");
            }

            // Two disconnected sub-strips: 1,1,0,0,1,1,0,0
            {
                const uint8_t adc[8]{1u, 1u, 0u, 0u, 1u, 1u, 0u, 0u};
                const uint32_t n = msae_gs::buildPs2TriStripIndices(10u, adc, 1u, 8u, false, out, 32u);
                t.Equals(n, 9u, "two sub-strips emit restart + second seed");
                const uint32_t expected[9]{10u, 11u, 12u, 13u, kRestart, 14u, 15u, 16u, 17u};
                for (uint32_t i = 0u; i < 9u; ++i)
                    t.Equals(out[i], expected[i], "sub-strip restart index");
            }

            // Single isolated ADC skip: 1,1,0,0,1,0,0 -> second strip seeds with (3,4) and kicks (3,4,5) and (4,5,6)
            {
                const uint8_t adc[7]{1u, 1u, 0u, 0u, 1u, 0u, 0u};
                const uint32_t n = msae_gs::buildPs2TriStripIndices(0u, adc, 1u, 7u, false, out, 32u);
                t.Equals(n, 9u, "isolated ADC restarts cleanly with (i-1,i) seed");
                const uint32_t expected[9]{0u, 1u, 2u, 3u, kRestart, 3u, 4u, 5u, 6u};
                for (uint32_t i = 0u; i < 9u; ++i)
                    t.Equals(out[i], expected[i], "isolated ADC index");
            }

            // Triple ADC: 1,1,1,0 -> no draw until vertex 3 kicks (1,2,3)
            {
                const uint8_t adc[4]{1u, 1u, 1u, 0u};
                const uint32_t n = msae_gs::buildPs2TriStripIndices(50u, adc, 1u, 4u, false, out, 32u);
                t.Equals(n, 3u, "triple ADC rolls seed forward cleanly");
                t.Equals(out[0], 51u, "triple[0]");
                t.Equals(out[1], 52u, "triple[1]");
                t.Equals(out[2], 53u, "triple[2]");
            }

            // Trailing incomplete stub rollback + prependRestart
            {
                const uint8_t adc[6]{1u, 1u, 0u, 0u, 1u, 1u};
                const uint32_t n = msae_gs::buildPs2TriStripIndices(20u, adc, 1u, 6u, true, out, 32u);
                t.Equals(n, 5u, "prependRestart + trailing stub rollback");
                const uint32_t expected[5]{kRestart, 20u, 21u, 22u, 23u};
                for (uint32_t i = 0u; i < 5u; ++i)
                    t.Equals(out[i], expected[i], "rollback+prepend index");
            }
        });

        tc.Run("GPU VU1 chunk async SPSC ring and CPU/debug fallback behavior", [](TestCase &t)
        {
            std::vector<uint8_t> vram(PS2_GS_VRAM_SIZE, 0u);
            GS gs;
            gs.setRasterBackend(std::make_unique<GSCpuBackend>());
            gs.init(vram.data(), static_cast<uint32_t>(vram.size()));

            msae_gs::GpuVu1RawVertex rv[3]{};
            rv[0].px = -1.0f; rv[0].py = -1.0f; rv[0].pz = 0.0f; rv[0].r = 255u; rv[0].a = 128u; rv[0].adc = 1u;
            rv[1].px = 1.0f;  rv[1].py = -1.0f; rv[1].pz = 0.0f; rv[1].g = 255u; rv[1].a = 128u; rv[1].adc = 1u;
            rv[2].px = 0.0f;  rv[2].py = 1.0f;  rv[2].pz = 0.0f; rv[2].b = 255u; rv[2].a = 128u; rv[2].adc = 0u;

            msae_gs::GpuVu1ChunkHeader hdr{};
            hdr.vertexCount = 3u;
            hdr.primReg = GS_PRIM_TRISTRIP;
            hdr.pre = 1u;
            hdr.isXyzf2 = 1u;
            hdr.mvp[0] = 320.0f; hdr.mvp[5] = 224.0f; hdr.mvp[10] = 1000.0f; hdr.mvp[15] = 1.0f;
            hdr.mvp[12] = 2048.0f; hdr.mvp[13] = 2048.0f;

            // CPU backend must decline GPU VU1 chunk
            t.IsFalse(msae_gs::glTrySubmitGpuVu1ChunkFromVu1(&gs, hdr, rv),
                      "CPU backend must fall back from GPU VU1 chunk");

            auto glBackend = std::make_unique<GSGlBackend>();
            GSGlBackend *glRaw = glBackend.get();
            gs.setRasterBackend(std::move(glBackend));
            gs.init(vram.data(), static_cast<uint32_t>(vram.size()));

            // Unpaused debug history must fall back
            gs.setDebugHistoryPaused(false);
            msae_gs::glResetDirectVboStats(glRaw);
            t.IsFalse(msae_gs::glTrySubmitGpuVu1ChunkFromVu1(&gs, hdr, rv),
                      "unpaused GS debug history must fall back from GPU VU1 chunk");

            // Async ring enqueue & drain test (initialize FRAME/XYOFFSET/SCISSOR/TEST first)
            gs.setDebugHistoryPaused(true);
            {
                std::vector<uint8_t> initPkt(16u * 5u, 0u);
                const uint64_t tagLo = 4ull | (1ull << 15u) | (1ull << 60u);
                const uint64_t tagHi = 0x0Eull;
                std::memcpy(initPkt.data(), &tagLo, 8u);
                std::memcpy(initPkt.data() + 8u, &tagHi, 8u);
                auto putAd = [&](size_t idx, uint8_t reg, uint64_t val)
                {
                    const size_t off = (1u + idx) * 16u;
                    const uint64_t r64 = reg;
                    std::memcpy(initPkt.data() + off, &val, 8u);
                    std::memcpy(initPkt.data() + off + 8u, &r64, 8u);
                };
                putAd(0u, GS_REG_FRAME_1, (10ull << 16u));
                putAd(1u, GS_REG_XYOFFSET_1, (2048ull << 4u) | ((2048ull << 4u) << 32u));
                putAd(2u, GS_REG_SCISSOR_1, (0ull) | (639ull << 16u) | (0ull << 32u) | (447ull << 48u));
                putAd(3u, GS_REG_TEST_1, (1ull << 16u) | (1ull << 17u));
                gs.processGIFPacket(initPkt.data(), static_cast<uint32_t>(initPkt.size()));
            }
            msae_gs::glResetDirectVboStats(glRaw);
            msae_gs::glSetDirectVboAsyncTestMode(glRaw, true);
            const bool enqueued = msae_gs::glTrySubmitGpuVu1ChunkFromVu1(&gs, hdr, rv);
            t.IsTrue(enqueued, "paused GL backend enqueues GPU VU1 chunk into async ring");
            msae_gs::glDrainDirectVboAsyncTest(glRaw);
            msae_gs::glSetDirectVboAsyncTestMode(glRaw, false);

            msae_gs::DirectVboStats stats{};
            msae_gs::glGetDirectVboStats(glRaw, stats);
            t.Equals(stats.gpuVu1Submissions, static_cast<uint64_t>(1u), "gpuVu1Submissions counted");
            t.Equals(stats.gpuVu1Vertices, static_cast<uint64_t>(3u), "gpuVu1Vertices counted");
            t.Equals(stats.trianglesEmitted, static_cast<uint64_t>(1u), "fallback triangle emitted on headless GL");
        });

        tc.Run("Card 2 Overlay B covers all 6 entry PCs and rejects non-Overlay-B microcode cleanly on every leg", [](TestCase &t)
        {
            const uint32_t overlayBPcs[] = {0x24C0u, 0x2860u, 0x2928u, 0x2B40u, 0x2CB8u, 0x31B0u};
            for (uint32_t pc : overlayBPcs)
            {
                t.IsTrue(ps2_vu1_hle::isOverlayBEntryPc(pc), "Overlay B entry PC must be recognized");
            }
            t.IsFalse(ps2_vu1_hle::isOverlayBEntryPc(0x0098u), "internal sprite-strip PC must not be top-level entry");
            t.IsFalse(ps2_vu1_hle::isOverlayBEntryPc(0x1368u), "internal clipper PC must not be top-level entry");

            Vu1Fixture fx;
            t.IsTrue(fx.initialize(), "VU1 fixture should initialize");

            for (uint32_t pc : overlayBPcs)
            {
                writeVuInstructionPair(fx.code, pc, 0u, kVuUpperNop);
                fx.data[65u * 16u + 8u] = 0x20u; // bit 5 (0x0098 path on 0x24C0)
                VU1State state{};
                state.pc = pc;
                state.vi[4] = 0x0020;

                uint32_t kicks = 0u;
                ps2_vu1_hle::Vu1HleLegContext ctx{};
                ctx.state = &state;
                ctx.vuCode = fx.code;
                ctx.codeSize = PS2_VU1_CODE_SIZE;
                ctx.codeGeneration = 100ull + pc;
                ctx.vuData = fx.data;
                ctx.dataSize = PS2_VU1_DATA_SIZE;
                ctx.xgkickUser = &kicks;
                ctx.xgkick = [](void *user, uint32_t)
                {
                    ++(*static_cast<uint32_t *>(user));
                };

                t.IsFalse(ps2_vu1_hle::tryRunOverlayBLeg(ctx),
                          "non-Overlay-B code hash must cleanly fall back on every leg");
                t.Equals(kicks, 0u, "fallback must not issue XGKICK");
                t.Equals(state.pc, pc, "fallback must leave PC intact");
            }
        });

        tc.Run("World VU1 overlays (Slot 3 Overlay D & Slot 5 Overlay F) cover all 5 entry PCs and reject non-matching microcode cleanly", [](TestCase &t)
        {
            const uint32_t worldPcs[] = {0x1DD8u, 0x1F08u, 0x1340u, 0x1440u, 0x14E0u};
            for (uint32_t pc : worldPcs)
            {
                t.IsTrue(ps2_vu1_hle::isWorldOverlayEntryPc(pc), "World overlay entry PC must be recognized");
            }
            t.IsFalse(ps2_vu1_hle::isWorldOverlayEntryPc(0x1B40u), "Overlay A loader must not match World");
            t.IsFalse(ps2_vu1_hle::isWorldOverlayEntryPc(0x24C0u), "Overlay B loader must not match World");
            t.IsFalse(ps2_vu1_hle::isWorldOverlayEntryPc(0x0ED0u), "internal Slot 3 clipper must not be top-level entry");
            t.IsFalse(ps2_vu1_hle::isWorldOverlayEntryPc(0x0870u), "internal cull/clip PC must not be top-level entry");

            // Null / short buffer guards
            {
                ps2_vu1_hle::Vu1HleLegContext badCtx{};
                t.IsFalse(ps2_vu1_hle::tryRunWorldOverlayLeg(badCtx), "null context must return false");
            }

            Vu1Fixture fx;
            t.IsTrue(fx.initialize(), "VU1 fixture should initialize");

            for (uint32_t pc : worldPcs)
            {
                writeVuInstructionPair(fx.code, pc, 0u, kVuUpperNop);
                VU1State state{};
                state.pc = pc;
                state.vi[4] = 0x0084;

                uint32_t kicks = 0u;
                ps2_vu1_hle::Vu1HleLegContext ctx{};
                ctx.state = &state;
                ctx.vuCode = fx.code;
                ctx.codeSize = PS2_VU1_CODE_SIZE;
                ctx.codeGeneration = 200ull + pc;
                ctx.vuData = fx.data;
                ctx.dataSize = PS2_VU1_DATA_SIZE;
                ctx.xgkickUser = &kicks;
                ctx.xgkick = [](void *user, uint32_t)
                {
                    ++(*static_cast<uint32_t *>(user));
                };

                t.IsFalse(ps2_vu1_hle::tryRunWorldOverlayLeg(ctx),
                          "non-matching microcode hash must cleanly fall back to VU1 JIT");
                t.Equals(kicks, 0u, "fallback must not issue XGKICK");
                t.Equals(state.pc, pc, "fallback must leave PC intact");
                t.Equals(state.vi[4], static_cast<int32_t>(0x0084), "fallback must leave VI regs intact");
            }
        });

        tc.Run("Card 2 Overlay A guards null/non-matching fallback and GPU VU1 ADC-restart strip", [](TestCase &t)
        {
            // Null / short buffer guards for tryRunOverlayALeg
            {
                ps2_vu1_hle::Vu1HleLegContext badCtx{};
                t.IsFalse(ps2_vu1_hle::tryRunOverlayALeg(badCtx), "null Overlay A context must return false");
            }

            Vu1Fixture fx;
            t.IsTrue(fx.initialize(), "VU1 fixture should initialize");
            for (uint32_t pc : {0x1B40u, 0x1C28u})
            {
                writeVuInstructionPair(fx.code, pc, 0u, kVuUpperNop);
                VU1State state{};
                state.pc = pc;
                state.vi[2] = 0x1234;
                state.vi[8] = 0x0056;
                uint32_t kicks = 0u;
                ps2_vu1_hle::Vu1HleLegContext ctx{};
                ctx.state = &state;
                ctx.vuCode = fx.code;
                ctx.codeSize = PS2_VU1_CODE_SIZE;
                ctx.codeGeneration = 400ull + pc;
                ctx.vuData = fx.data;
                ctx.dataSize = PS2_VU1_DATA_SIZE;
                ctx.xgkickUser = &kicks;
                ctx.xgkick = [](void *user, uint32_t)
                {
                    ++(*static_cast<uint32_t *>(user));
                };
                t.IsFalse(ps2_vu1_hle::tryRunOverlayALeg(ctx),
                          "non-matching Overlay A microcode must cleanly fall back to VU1 JIT");
                t.Equals(kicks, 0u, "Overlay A fallback must not issue XGKICK");
                t.Equals(state.pc, pc, "Overlay A fallback must leave PC intact");
                t.Equals(state.vi[2], static_cast<int32_t>(0x1234), "Overlay A fallback must preserve VI2");
                t.Equals(state.vi[8], static_cast<int32_t>(0x0056), "Overlay A fallback must preserve VI8");
            }

            // Multi-vertex GPU VU1 chunk with ADC=1 strip restart on headless GL backend
            std::vector<uint8_t> vram(4u * 1024u * 1024u, 0u);
            GS gs;
            auto glBackend = std::make_unique<GSGlBackend>();
            GSGlBackend *glRaw = glBackend.get();
            gs.setRasterBackend(std::move(glBackend));
            gs.init(vram.data(), static_cast<uint32_t>(vram.size()));
            gs.setDebugHistoryPaused(true);

            std::vector<uint8_t> initPkt(16u * 5u, 0u);
            const uint64_t tagLo = 4ull | (1ull << 15u) | (1ull << 60u);
            const uint64_t tagHi = 0x0Eull;
            std::memcpy(initPkt.data(), &tagLo, 8u);
            std::memcpy(initPkt.data() + 8u, &tagHi, 8u);
            auto putAd = [&](size_t idx, uint8_t reg, uint64_t val)
            {
                const size_t off = (1u + idx) * 16u;
                const uint64_t r64 = reg;
                std::memcpy(initPkt.data() + off, &val, 8u);
                std::memcpy(initPkt.data() + off + 8u, &r64, 8u);
            };
            putAd(0u, GS_REG_FRAME_1, (10ull << 16u));
            putAd(1u, GS_REG_XYOFFSET_1, (2048ull << 4u) | ((2048ull << 4u) << 32u));
            putAd(2u, GS_REG_SCISSOR_1, (0ull) | (639ull << 16u) | (0ull << 32u) | (447ull << 48u));
            putAd(3u, GS_REG_TEST_1, (1ull << 16u) | (1ull << 17u));
            gs.processGIFPacket(initPkt.data(), static_cast<uint32_t>(initPkt.size()));

            msae_gs::GpuVu1ChunkHeader hdr{};
            hdr.vertexCount = 6u;
            hdr.primReg = 0x00Cu; // GS_PRIM_TRISTRIP | IIP
            hdr.pre = 1u;
            hdr.isXyzf2 = 1u;
            hdr.mvp[0] = 1.0f;
            hdr.mvp[5] = 1.0f;
            hdr.mvp[10] = 1.0f;
            hdr.mvp[15] = 1.0f;
            hdr.mvp[12] = 2048.0f;
            hdr.mvp[13] = 2048.0f;
            hdr.mvp[14] = 1000.0f;

            msae_gs::GpuVu1RawVertex rv[6]{};
            const float xs[6] = {10.0f, 30.0f, 10.0f, 40.0f, 60.0f, 40.0f};
            const float ys[6] = {10.0f, 10.0f, 30.0f, 10.0f, 10.0f, 30.0f};
            const uint8_t adcs[6] = {1u, 1u, 0u, 1u, 1u, 0u};
            for (uint32_t i = 0u; i < 6u; ++i)
            {
                rv[i].px = xs[i];
                rv[i].py = ys[i];
                rv[i].pz = 0.0f;
                rv[i].r = 255u;
                rv[i].g = 255u;
                rv[i].b = 255u;
                rv[i].a = 128u;
                rv[i].adc = adcs[i];
            }

            msae_gs::glResetDirectVboStats(glRaw);
            msae_gs::glSetDirectVboAsyncTestMode(glRaw, true);
            t.IsTrue(msae_gs::glTrySubmitGpuVu1ChunkFromVu1(&gs, hdr, rv),
                     "6-vertex ADC-restart GPU VU1 chunk should enqueue cleanly");
            msae_gs::glDrainDirectVboAsyncTest(glRaw);
            msae_gs::glSetDirectVboAsyncTestMode(glRaw, false);

            msae_gs::DirectVboStats stats{};
            msae_gs::glGetDirectVboStats(glRaw, stats);
            t.Equals(stats.gpuVu1Submissions, static_cast<uint64_t>(1u), "gpuVu1Submissions counted");
            t.Equals(stats.gpuVu1Vertices, static_cast<uint64_t>(6u), "6 gpuVu1Vertices counted");
            t.Equals(stats.trianglesEmitted, static_cast<uint64_t>(2u),
                     "ADC-restart strip emits exactly 2 triangles");
        });
    });
}
