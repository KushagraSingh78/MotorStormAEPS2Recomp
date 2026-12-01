#include "ps2_vu1_jit.h"
#include "runtime/ps2_vu1.h"
#include "ps2_vu1_detail.h"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>

#if defined(_WIN64)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

namespace
{
    constexpr uint32_t kMaxJitPairs = 2048u;
    constexpr size_t kJitCodeCapacity = 2u * 1024u * 1024u;

    enum Reg64 : uint8_t
    {
        RAX = 0,
        RCX = 1,
        RDX = 2,
        RBX = 3,
        RSP = 4,
        RBP = 5,
        RSI = 6,
        RDI = 7,
        R8 = 8,
        R9 = 9,
        R10 = 10,
        R11 = 11,
        R12 = 12,
        R13 = 13,
        R14 = 14,
        R15 = 15
    };

    enum XmmReg : uint8_t
    {
        XMM0 = 0,
        XMM1 = 1,
        XMM2 = 2,
        XMM3 = 3,
        XMM4 = 4,
        XMM5 = 5,
        XMM6 = 6,
        XMM7 = 7,
        XMM8 = 8,
        XMM9 = 9,
        XMM10 = 10,
        XMM11 = 11,
        XMM12 = 12,
        XMM13 = 13,
        XMM14 = 14,
        XMM15 = 15
    };

    struct PatchRef
    {
        uint32_t dispOffset;
        uint32_t targetPair;
    };

    struct ColdDivZero
    {
        uint32_t jZeroDispOffset;
        uint32_t resumeOff;
        bool isDiv;
    };

    class X64Emitter
    {
    public:
        explicit X64Emitter(uint8_t *buf, size_t cap) : m_buf(buf), m_cap(cap) {}

        uint32_t pos() const { return static_cast<uint32_t>(m_pos); }
        uint8_t *ptrAt(uint32_t off) const { return m_buf + off; }
        bool overflowed() const { return m_overflow; }
        uint32_t hostCallCount = 0u;

        void emit8(uint8_t b)
        {
            if (m_pos + 1u > m_cap)
            {
                m_overflow = true;
                return;
            }
            m_buf[m_pos++] = b;
        }

        void emit32(uint32_t v)
        {
            if (m_pos + 4u > m_cap)
            {
                m_overflow = true;
                return;
            }
            std::memcpy(m_buf + m_pos, &v, 4u);
            m_pos += 4u;
        }

        void emit64(uint64_t v)
        {
            if (m_pos + 8u > m_cap)
            {
                m_overflow = true;
                return;
            }
            std::memcpy(m_buf + m_pos, &v, 8u);
            m_pos += 8u;
        }

        void rex(bool w, bool r, bool x, bool b)
        {
            uint8_t v = 0x40u | (w ? 8u : 0u) | (r ? 4u : 0u) | (x ? 2u : 0u) | (b ? 1u : 0u);
            if (v != 0x40u)
                emit8(v);
        }

        void modRmDisp(uint8_t reg, uint8_t base, int32_t disp)
        {
            const uint8_t r3 = reg & 7u;
            const uint8_t b3 = base & 7u;
            if (disp == 0 && b3 != RBP)
            {
                emit8(static_cast<uint8_t>((0u << 6) | (r3 << 3) | b3));
                if (b3 == RSP)
                    emit8(0x24u);
            }
            else if (disp >= -128 && disp <= 127)
            {
                emit8(static_cast<uint8_t>((1u << 6) | (r3 << 3) | b3));
                if (b3 == RSP)
                    emit8(0x24u);
                emit8(static_cast<uint8_t>(static_cast<int8_t>(disp)));
            }
            else
            {
                emit8(static_cast<uint8_t>((2u << 6) | (r3 << 3) | b3));
                if (b3 == RSP)
                    emit8(0x24u);
                emit32(static_cast<uint32_t>(disp));
            }
        }

        void modRmReg(uint8_t reg, uint8_t rm)
        {
            emit8(static_cast<uint8_t>(0xC0u | ((reg & 7u) << 3) | (rm & 7u)));
        }

        void push64(Reg64 r)
        {
            if (r >= 8)
                emit8(0x41u);
            emit8(static_cast<uint8_t>(0x50u + (r & 7u)));
        }

        void pop64(Reg64 r)
        {
            if (r >= 8)
                emit8(0x41u);
            emit8(static_cast<uint8_t>(0x58u + (r & 7u)));
        }

        void ret() { emit8(0xC3u); }

        void mov64(Reg64 dst, Reg64 src)
        {
            rex(true, (src & 8u) != 0, false, (dst & 8u) != 0);
            emit8(0x89u);
            modRmReg(src, dst);
        }

        void mov32(Reg64 dst, Reg64 src)
        {
            rex(false, (src & 8u) != 0, false, (dst & 8u) != 0);
            emit8(0x89u);
            modRmReg(src, dst);
        }

        void movImm32(Reg64 dst, uint32_t imm)
        {
            if (dst >= 8)
                emit8(0x41u);
            emit8(static_cast<uint8_t>(0xB8u + (dst & 7u)));
            emit32(imm);
        }

        void movImm64(Reg64 dst, uint64_t imm)
        {
            rex(true, false, false, (dst & 8u) != 0);
            emit8(static_cast<uint8_t>(0xB8u + (dst & 7u)));
            emit64(imm);
        }

        void movLoad64(Reg64 dst, Reg64 base, int32_t disp)
        {
            rex(true, (dst & 8u) != 0, false, (base & 8u) != 0);
            emit8(0x8Bu);
            modRmDisp(dst, base, disp);
        }

        void movStore64(Reg64 base, int32_t disp, Reg64 src)
        {
            rex(true, (src & 8u) != 0, false, (base & 8u) != 0);
            emit8(0x89u);
            modRmDisp(src, base, disp);
        }

        void movLoad32(Reg64 dst, Reg64 base, int32_t disp)
        {
            rex(false, (dst & 8u) != 0, false, (base & 8u) != 0);
            emit8(0x8Bu);
            modRmDisp(dst, base, disp);
        }

        void movStore32(Reg64 base, int32_t disp, Reg64 src)
        {
            rex(false, (src & 8u) != 0, false, (base & 8u) != 0);
            emit8(0x89u);
            modRmDisp(src, base, disp);
        }

        void movStoreMemImm32(Reg64 base, int32_t disp, uint32_t imm)
        {
            rex(false, false, false, (base & 8u) != 0);
            emit8(0xC7u);
            modRmDisp(0, base, disp);
            emit32(imm);
        }

        void movStoreMemImm8(Reg64 base, int32_t disp, uint8_t imm)
        {
            rex(false, false, false, (base & 8u) != 0);
            emit8(0xC6u);
            modRmDisp(0, base, disp);
            emit8(imm);
        }

        void movzx8Load(Reg64 dst, Reg64 base, int32_t disp)
        {
            rex(false, (dst & 8u) != 0, false, (base & 8u) != 0);
            emit8(0x0Fu);
            emit8(0xB6u);
            modRmDisp(dst, base, disp);
        }

        void movsx16Reg(Reg64 dst, Reg64 src)
        {
            rex(false, (dst & 8u) != 0, false, (src & 8u) != 0);
            emit8(0x0Fu);
            emit8(0xBFu);
            modRmReg(dst, src);
        }

        // movsx dst32, word ptr [r12 + idx]
        void movsx16BaseR12(Reg64 dst, Reg64 idx, int32_t disp = 0)
        {
            rex(false, (dst & 8u) != 0, (idx & 8u) != 0, true);
            emit8(0x0Fu);
            emit8(0xBFu);
            if (disp == 0)
            {
                emit8(static_cast<uint8_t>((0u << 6) | ((dst & 7u) << 3) | 4u));
                emit8(static_cast<uint8_t>((0u << 6) | ((idx & 7u) << 3) | 4u));
            }
            else
            {
                emit8(static_cast<uint8_t>((1u << 6) | ((dst & 7u) << 3) | 4u));
                emit8(static_cast<uint8_t>((0u << 6) | ((idx & 7u) << 3) | 4u));
                emit8(static_cast<uint8_t>(static_cast<int8_t>(disp)));
            }
        }

        // mov word ptr [r12 + idx + disp], src16
        void movStore16BaseR12(Reg64 idx, int32_t disp, Reg64 src)
        {
            emit8(0x66u);
            rex(false, (src & 8u) != 0, (idx & 8u) != 0, true);
            emit8(0x89u);
            if (disp == 0)
            {
                emit8(static_cast<uint8_t>((0u << 6) | ((src & 7u) << 3) | 4u));
                emit8(static_cast<uint8_t>((0u << 6) | ((idx & 7u) << 3) | 4u));
            }
            else
            {
                emit8(static_cast<uint8_t>((1u << 6) | ((src & 7u) << 3) | 4u));
                emit8(static_cast<uint8_t>((0u << 6) | ((idx & 7u) << 3) | 4u));
                emit8(static_cast<uint8_t>(static_cast<int8_t>(disp)));
            }
        }

        void add64Imm(Reg64 dst, int32_t imm)
        {
            rex(true, false, false, (dst & 8u) != 0);
            if (imm >= -128 && imm <= 127)
            {
                emit8(0x83u);
                modRmReg(0, dst);
                emit8(static_cast<uint8_t>(static_cast<int8_t>(imm)));
            }
            else
            {
                emit8(0x81u);
                modRmReg(0, dst);
                emit32(static_cast<uint32_t>(imm));
            }
        }

        void sub64Imm(Reg64 dst, int32_t imm)
        {
            rex(true, false, false, (dst & 8u) != 0);
            if (imm >= -128 && imm <= 127)
            {
                emit8(0x83u);
                modRmReg(5, dst);
                emit8(static_cast<uint8_t>(static_cast<int8_t>(imm)));
            }
            else
            {
                emit8(0x81u);
                modRmReg(5, dst);
                emit32(static_cast<uint32_t>(imm));
            }
        }

        void add32(Reg64 dst, Reg64 src)
        {
            rex(false, (src & 8u) != 0, false, (dst & 8u) != 0);
            emit8(0x01u);
            modRmReg(src, dst);
        }

        void sub32(Reg64 dst, Reg64 src)
        {
            rex(false, (src & 8u) != 0, false, (dst & 8u) != 0);
            emit8(0x29u);
            modRmReg(src, dst);
        }

        void and32(Reg64 dst, Reg64 src)
        {
            rex(false, (src & 8u) != 0, false, (dst & 8u) != 0);
            emit8(0x21u);
            modRmReg(src, dst);
        }

        void or32(Reg64 dst, Reg64 src)
        {
            rex(false, (src & 8u) != 0, false, (dst & 8u) != 0);
            emit8(0x09u);
            modRmReg(src, dst);
        }

        void xor32(Reg64 dst, Reg64 src)
        {
            rex(false, (src & 8u) != 0, false, (dst & 8u) != 0);
            emit8(0x31u);
            modRmReg(src, dst);
        }

        void add32Imm(Reg64 dst, int32_t imm)
        {
            rex(false, false, false, (dst & 8u) != 0);
            if (imm >= -128 && imm <= 127)
            {
                emit8(0x83u);
                modRmReg(0, dst);
                emit8(static_cast<uint8_t>(static_cast<int8_t>(imm)));
            }
            else
            {
                emit8(0x81u);
                modRmReg(0, dst);
                emit32(static_cast<uint32_t>(imm));
            }
        }

        void and32Imm(Reg64 dst, uint32_t imm)
        {
            rex(false, false, false, (dst & 8u) != 0);
            if (imm <= 127u)
            {
                emit8(0x83u);
                modRmReg(4, dst);
                emit8(static_cast<uint8_t>(imm));
            }
            else
            {
                emit8(0x81u);
                modRmReg(4, dst);
                emit32(imm);
            }
        }

        void or32Imm(Reg64 dst, uint32_t imm)
        {
            rex(false, false, false, (dst & 8u) != 0);
            if (imm <= 127u)
            {
                emit8(0x83u);
                modRmReg(1, dst);
                emit8(static_cast<uint8_t>(imm));
            }
            else
            {
                emit8(0x81u);
                modRmReg(1, dst);
                emit32(imm);
            }
        }

        void xor32Imm(Reg64 dst, uint32_t imm)
        {
            rex(false, false, false, (dst & 8u) != 0);
            emit8(0x81u);
            modRmReg(6, dst);
            emit32(imm);
        }

        void shl32Imm(Reg64 dst, uint8_t shift)
        {
            rex(false, false, false, (dst & 8u) != 0);
            emit8(0xC1u);
            modRmReg(4, dst);
            emit8(shift);
        }

        void cmp32(Reg64 lhs, Reg64 rhs)
        {
            rex(false, (rhs & 8u) != 0, false, (lhs & 8u) != 0);
            emit8(0x39u);
            modRmReg(rhs, lhs);
        }

        void cmp32Imm(Reg64 lhs, int32_t imm)
        {
            rex(false, false, false, (lhs & 8u) != 0);
            if (imm >= -128 && imm <= 127)
            {
                emit8(0x83u);
                modRmReg(7, lhs);
                emit8(static_cast<uint8_t>(static_cast<int8_t>(imm)));
            }
            else
            {
                emit8(0x81u);
                modRmReg(7, lhs);
                emit32(static_cast<uint32_t>(imm));
            }
        }

        void cmpMem8Imm(Reg64 base, int32_t disp, uint8_t imm)
        {
            rex(false, false, false, (base & 8u) != 0);
            emit8(0x80u);
            modRmDisp(7, base, disp);
            emit8(imm);
        }

        void test32(Reg64 a, Reg64 b)
        {
            rex(false, (b & 8u) != 0, false, (a & 8u) != 0);
            emit8(0x85u);
            modRmReg(b, a);
        }

        void setcc(uint8_t cc, Reg64 dst)
        {
            rex(false, false, false, (dst & 8u) != 0);
            emit8(0x0Fu);
            emit8(static_cast<uint8_t>(0x90u + cc));
            modRmReg(0, dst);
        }

        void movzx8Reg(Reg64 dst, Reg64 src)
        {
            rex(false, (dst & 8u) != 0, false, (src & 8u) != 0);
            emit8(0x0Fu);
            emit8(0xB6u);
            modRmReg(dst, src);
        }

        void callReg(Reg64 r)
        {
            ++hostCallCount;
            if (r >= 8)
                emit8(0x41u);
            emit8(0xFFu);
            modRmReg(2, r);
        }

        uint32_t jmpRel32(int32_t rel = 0)
        {
            emit8(0xE9u);
            const uint32_t dispOff = pos();
            emit32(static_cast<uint32_t>(rel));
            return dispOff;
        }

        uint32_t jccRel32(uint8_t cc, int32_t rel = 0)
        {
            emit8(0x0Fu);
            emit8(static_cast<uint8_t>(0x80u + cc));
            const uint32_t dispOff = pos();
            emit32(static_cast<uint32_t>(rel));
            return dispOff;
        }

        // jmp qword ptr [r15 + idx64 * 8]
        void jmpTableR15(Reg64 idx)
        {
            rex(false, false, (idx & 8u) != 0, true);
            emit8(0xFFu);
            emit8(static_cast<uint8_t>((0u << 6) | (4u << 3) | 4u));
            emit8(static_cast<uint8_t>((3u << 6) | ((idx & 7u) << 3) | 7u));
        }

        void patchRel32(uint32_t dispOff, uint32_t targetOff)
        {
            const int32_t rel = static_cast<int32_t>(targetOff) - static_cast<int32_t>(dispOff + 4u);
            std::memcpy(m_buf + dispOff, &rel, 4u);
        }

        // SSE instructions (XMM0..XMM15)
        void movupsLoad(XmmReg dst, Reg64 base, int32_t disp)
        {
            rex(false, (dst & 8u) != 0, false, (base & 8u) != 0);
            emit8(0x0Fu);
            emit8(0x10u);
            modRmDisp(dst, base, disp);
        }

        void movupsStore(Reg64 base, int32_t disp, XmmReg src)
        {
            rex(false, (src & 8u) != 0, false, (base & 8u) != 0);
            emit8(0x0Fu);
            emit8(0x11u);
            modRmDisp(src, base, disp);
        }

        // movups xmm, [r12 + idx]
        void movupsLoadBaseR12(XmmReg dst, Reg64 idx)
        {
            rex(false, (dst & 8u) != 0, (idx & 8u) != 0, true);
            emit8(0x0Fu);
            emit8(0x10u);
            emit8(static_cast<uint8_t>((0u << 6) | ((dst & 7u) << 3) | 4u));
            emit8(static_cast<uint8_t>((0u << 6) | ((idx & 7u) << 3) | 4u));
        }

        // movups [r12 + idx], xmm
        void movupsStoreBaseR12(Reg64 idx, XmmReg src)
        {
            rex(false, (src & 8u) != 0, (idx & 8u) != 0, true);
            emit8(0x0Fu);
            emit8(0x11u);
            emit8(static_cast<uint8_t>((0u << 6) | ((src & 7u) << 3) | 4u));
            emit8(static_cast<uint8_t>((0u << 6) | ((idx & 7u) << 3) | 4u));
        }

        void movapsReg(XmmReg dst, XmmReg src)
        {
            rex(false, (dst & 8u) != 0, false, (src & 8u) != 0);
            emit8(0x0Fu);
            emit8(0x28u);
            modRmReg(dst, src);
        }

        void movssLoad(XmmReg dst, Reg64 base, int32_t disp)
        {
            emit8(0xF3u);
            rex(false, (dst & 8u) != 0, false, (base & 8u) != 0);
            emit8(0x0Fu);
            emit8(0x10u);
            modRmDisp(dst, base, disp);
        }

        void movssStore(Reg64 base, int32_t disp, XmmReg src)
        {
            emit8(0xF3u);
            rex(false, (src & 8u) != 0, false, (base & 8u) != 0);
            emit8(0x0Fu);
            emit8(0x11u);
            modRmDisp(src, base, disp);
        }

        void shufpsReg(XmmReg dst, XmmReg src, uint8_t imm)
        {
            rex(false, (dst & 8u) != 0, false, (src & 8u) != 0);
            emit8(0x0Fu);
            emit8(0xC6u);
            modRmReg(dst, src);
            emit8(imm);
        }

        void addpsReg(XmmReg dst, XmmReg src)
        {
            rex(false, (dst & 8u) != 0, false, (src & 8u) != 0);
            emit8(0x0Fu);
            emit8(0x58u);
            modRmReg(dst, src);
        }

        void subpsReg(XmmReg dst, XmmReg src)
        {
            rex(false, (dst & 8u) != 0, false, (src & 8u) != 0);
            emit8(0x0Fu);
            emit8(0x5Cu);
            modRmReg(dst, src);
        }

        void mulpsReg(XmmReg dst, XmmReg src)
        {
            rex(false, (dst & 8u) != 0, false, (src & 8u) != 0);
            emit8(0x0Fu);
            emit8(0x59u);
            modRmReg(dst, src);
        }

        void maxpsReg(XmmReg dst, XmmReg src)
        {
            rex(false, (dst & 8u) != 0, false, (src & 8u) != 0);
            emit8(0x0Fu);
            emit8(0x5Fu);
            modRmReg(dst, src);
        }

        void minpsReg(XmmReg dst, XmmReg src)
        {
            rex(false, (dst & 8u) != 0, false, (src & 8u) != 0);
            emit8(0x0Fu);
            emit8(0x5Du);
            modRmReg(dst, src);
        }

        void andpsReg(XmmReg dst, XmmReg src)
        {
            rex(false, (dst & 8u) != 0, false, (src & 8u) != 0);
            emit8(0x0Fu);
            emit8(0x54u);
            modRmReg(dst, src);
        }

        void cvtdq2psReg(XmmReg dst, XmmReg src)
        {
            rex(false, (dst & 8u) != 0, false, (src & 8u) != 0);
            emit8(0x0Fu);
            emit8(0x5Bu);
            modRmReg(dst, src);
        }

        void cvttps2dqReg(XmmReg dst, XmmReg src)
        {
            emit8(0xF3u);
            rex(false, (dst & 8u) != 0, false, (src & 8u) != 0);
            emit8(0x0Fu);
            emit8(0x5Bu);
            modRmReg(dst, src);
        }

        void blendpsMem(XmmReg dst, Reg64 base, int32_t disp, uint8_t imm)
        {
            emit8(0x66u);
            rex(false, (dst & 8u) != 0, false, (base & 8u) != 0);
            emit8(0x0Fu);
            emit8(0x3Au);
            emit8(0x0Cu);
            modRmDisp(dst, base, disp);
            emit8(imm);
        }

        void blendpsReg(XmmReg dst, XmmReg src, uint8_t imm)
        {
            emit8(0x66u);
            rex(false, (dst & 8u) != 0, false, (src & 8u) != 0);
            emit8(0x0Fu);
            emit8(0x3Au);
            emit8(0x0Cu);
            modRmReg(dst, src);
            emit8(imm);
        }

        void xorpsReg(XmmReg dst, XmmReg src)
        {
            rex(false, (dst & 8u) != 0, false, (src & 8u) != 0);
            emit8(0x0Fu);
            emit8(0x57u);
            modRmReg(dst, src);
        }

        void divssReg(XmmReg dst, XmmReg src)
        {
            emit8(0xF3u);
            rex(false, (dst & 8u) != 0, false, (src & 8u) != 0);
            emit8(0x0Fu);
            emit8(0x5Eu);
            modRmReg(dst, src);
        }

        void sqrtssReg(XmmReg dst, XmmReg src)
        {
            emit8(0xF3u);
            rex(false, (dst & 8u) != 0, false, (src & 8u) != 0);
            emit8(0x0Fu);
            emit8(0x51u);
            modRmReg(dst, src);
        }

        void ucomissReg(XmmReg lhs, XmmReg rhs)
        {
            rex(false, (lhs & 8u) != 0, false, (rhs & 8u) != 0);
            emit8(0x0Fu);
            emit8(0x2Eu);
            modRmReg(lhs, rhs);
        }

        void movdToXmm(XmmReg dst, Reg64 src)
        {
            emit8(0x66u);
            rex(false, (dst & 8u) != 0, false, (src & 8u) != 0);
            emit8(0x0Fu);
            emit8(0x6Eu);
            modRmReg(dst, src);
        }

        void movdFromXmm(Reg64 dst, XmmReg src)
        {
            emit8(0x66u);
            rex(false, (src & 8u) != 0, false, (dst & 8u) != 0);
            emit8(0x0Fu);
            emit8(0x7Eu);
            modRmReg(src, dst);
        }

        void movmskps(Reg64 dst, XmmReg src)
        {
            rex(false, (dst & 8u) != 0, false, (src & 8u) != 0);
            emit8(0x0Fu);
            emit8(0x50u);
            modRmReg(dst, src);
        }

        void cmpeqpsReg(XmmReg dst, XmmReg src)
        {
            rex(false, (dst & 8u) != 0, false, (src & 8u) != 0);
            emit8(0x0Fu);
            emit8(0xC2u);
            modRmReg(dst, src);
            emit8(0x00u);
        }

        // movzx dst32, byte ptr [base + idx] (base != RBP/R13, idx != RSP)
        void movzx8LoadSIB(Reg64 dst, Reg64 base, Reg64 idx)
        {
            rex(false, (dst & 8u) != 0, (idx & 8u) != 0, (base & 8u) != 0);
            emit8(0x0Fu);
            emit8(0xB6u);
            emit8(static_cast<uint8_t>((0u << 6) | ((dst & 7u) << 3) | 4u));
            emit8(static_cast<uint8_t>((0u << 6) | ((idx & 7u) << 3) | (base & 7u)));
        }

    private:
        uint8_t *m_buf;
        size_t m_cap;
        size_t m_pos = 0;
        bool m_overflow = false;
    };

    constexpr uint8_t CC_E = 0x4u;
    constexpr uint8_t CC_NE = 0x5u;
    constexpr uint8_t CC_L = 0xCu;
    constexpr uint8_t CC_GE = 0xDu;
    constexpr uint8_t CC_LE = 0xEu;
    constexpr uint8_t CC_G = 0xFu;

    int32_t offVf(uint8_t reg) { return static_cast<int32_t>(offsetof(VU1State, vf) + static_cast<size_t>(reg) * 16u); }
    int32_t offVi(uint8_t reg) { return static_cast<int32_t>(offsetof(VU1State, vi) + static_cast<size_t>(reg) * 4u); }
    int32_t offAcc() { return static_cast<int32_t>(offsetof(VU1State, acc)); }
    int32_t offQ() { return static_cast<int32_t>(offsetof(VU1State, q)); }
    int32_t offI() { return static_cast<int32_t>(offsetof(VU1State, i)); }
    int32_t offMac() { return static_cast<int32_t>(offsetof(VU1State, mac)); }
    int32_t offClip() { return static_cast<int32_t>(offsetof(VU1State, clip)); }
    int32_t offStatus() { return static_cast<int32_t>(offsetof(VU1State, status)); }
    int32_t offPc() { return static_cast<int32_t>(offsetof(VU1State, pc)); }

    uint8_t vuDestToSseMask(uint8_t dest)
    {
        return static_cast<uint8_t>(((dest & 8u) >> 3) |
                                    ((dest & 4u) >> 1) |
                                    ((dest & 2u) << 1) |
                                    ((dest & 1u) << 3));
    }

    void emitMaskedStoreState(X64Emitter &e, XmmReg val, int32_t dstOff, uint8_t dest)
    {
        if (dest == 0u)
            return;
        if (dest == 0xFu)
        {
            e.movupsStore(RBP, dstOff, val);
            return;
        }
        if (dest == 0x8u)
        {
            e.movssStore(RBP, dstOff, val);
            return;
        }
        e.movupsLoad(XMM4, RBP, dstOff);
        const uint8_t keepOldMask = static_cast<uint8_t>((~vuDestToSseMask(dest)) & 0xFu);
        e.blendpsReg(val, XMM4, keepOldMask);
        e.movupsStore(RBP, dstOff, val);
    }

    void emitMaskedStoreVuData(X64Emitter &e, XmmReg val, Reg64 addrReg, uint8_t dest)
    {
        if (dest == 0u)
            return;
        if (dest == 0xFu)
        {
            e.movupsStoreBaseR12(addrReg, val);
            return;
        }
        e.movupsLoadBaseR12(XMM4, addrReg);
        const uint8_t keepOldMask = static_cast<uint8_t>((~vuDestToSseMask(dest)) & 0xFu);
        e.blendpsReg(val, XMM4, keepOldMask);
        e.movupsStoreBaseR12(addrReg, val);
    }

    bool isLowerNop(uint32_t lower)
    {
        return lower == 0u || lower == 0x8000033Cu;
    }

    bool isBranchLower(uint32_t lower)
    {
        if (isLowerNop(lower))
            return false;
        const uint8_t opHi = static_cast<uint8_t>((lower >> 25) & 0x7Fu);
        return opHi == 0x20u || opHi == 0x21u || opHi == 0x24u || opHi == 0x25u ||
               opHi == 0x28u || opHi == 0x29u || opHi == 0x2Cu || opHi == 0x2Du ||
               opHi == 0x2Eu || opHi == 0x2Fu;
    }

    bool isFlagReadingLower(uint32_t lower)
    {
        if (isLowerNop(lower))
            return false;
        const uint8_t opHi = static_cast<uint8_t>((lower >> 25) & 0x7Fu);
        return opHi == 0x14u || opHi == 0x16u || opHi == 0x17u ||
               opHi == 0x18u || opHi == 0x1Au || opHi == 0x1Bu;
    }

    bool lowerWritesViDelayed(uint32_t lower, uint8_t &writtenReg)
    {
        writtenReg = 0u;
        if (isLowerNop(lower))
            return false;
        const uint8_t opHi = static_cast<uint8_t>((lower >> 25) & 0x7Fu);
        if (opHi == 0x08u || opHi == 0x09u)
        {
            writtenReg = VIT(lower);
            return writtenReg != 0u;
        }
        if (opHi == 0x40u)
        {
            const uint8_t direct = static_cast<uint8_t>(lower & 0x3Fu);
            if (direct == 0x30u || direct == 0x31u || direct == 0x34u || direct == 0x35u)
            {
                writtenReg = VID(lower);
                return writtenReg != 0u;
            }
            if (direct == 0x32u)
            {
                writtenReg = VIT(lower);
                return writtenReg != 0u;
            }
            if (direct >= 0x3Cu)
            {
                const uint8_t special = static_cast<uint8_t>((lower & 3u) | ((lower >> 4) & 0x7Cu));
                if (special == 0x34u || special == 0x36u || special == 0x3Cu)
                {
                    writtenReg = (special == 0x3Cu) ? VIT(lower) : VIS(lower);
                    return writtenReg != 0u;
                }
                if (special == 0x35u || special == 0x37u)
                {
                    writtenReg = VIT(lower);
                    return writtenReg != 0u;
                }
            }
        }
        return false;
    }

    void decodeShadowInfo(uint32_t upper, uint32_t lower, bool iBit, uint8_t &shadowReg, uint8_t &suppressedLower)
    {
        shadowReg = 0u;
        suppressedLower = 0u;
        if (iBit || isLowerNop(lower))
            return;

        uint8_t upperWrite = 0u;
        const uint8_t upOp = static_cast<uint8_t>(upper & 0x3Fu);
        const uint8_t upDest = DEST(upper);
        if (upOp <= 0x2Fu && upDest != 0u)
        {
            upperWrite = FD(upper);
        }
        else if (upOp >= 0x3Cu)
        {
            const uint8_t special = static_cast<uint8_t>((upper & 3u) | ((upper >> 4) & 0x7Cu));
            if ((special >= 0x10u && special <= 0x17u) || special == 0x1Du)
            {
                if (upDest != 0u)
                    upperWrite = FT(upper);
            }
        }
        if (upperWrite == 0u)
            return;

        const uint8_t opHi = static_cast<uint8_t>((lower >> 25) & 0x7Fu);
        const uint8_t vfT = FT(lower);
        const uint8_t vfS = FS(lower);
        bool lowerTouches = false;
        uint8_t lowerWrite = 0u;
        if (opHi == 0x00u)
        {
            lowerWrite = vfT;
        }
        else if (opHi == 0x01u)
        {
            if (vfS == upperWrite)
                lowerTouches = true;
        }
        else if (opHi == 0x40u)
        {
            const uint8_t direct = static_cast<uint8_t>(lower & 0x3Fu);
            if (direct >= 0x3Cu)
            {
                const uint8_t sp = static_cast<uint8_t>((lower & 3u) | ((lower >> 4) & 0x7Cu));
                switch (sp)
                {
                case 0x30u:
                case 0x31u:
                    if (vfS == upperWrite)
                        lowerTouches = true;
                    lowerWrite = vfT;
                    break;
                case 0x34u:
                case 0x36u:
                case 0x3Du:
                case 0x40u:
                case 0x41u:
                case 0x64u:
                    lowerWrite = vfT;
                    break;
                case 0x35u:
                case 0x37u:
                case 0x38u:
                case 0x3Au:
                case 0x3Cu:
                case 0x42u:
                case 0x43u:
                case 0x70u:
                case 0x71u:
                case 0x72u:
                case 0x73u:
                case 0x74u:
                case 0x75u:
                case 0x76u:
                case 0x77u:
                case 0x78u:
                case 0x79u:
                case 0x7Au:
                case 0x7Cu:
                case 0x7Du:
                    if (vfS == upperWrite)
                        lowerTouches = true;
                    break;
                case 0x39u:
                    if (vfT == upperWrite)
                        lowerTouches = true;
                    break;
                default:
                    break;
                }
            }
        }
        if (lowerWrite == upperWrite)
        {
            lowerTouches = true;
            suppressedLower = upperWrite;
        }
        if (lowerTouches)
            shadowReg = upperWrite;
    }

    constexpr uint8_t kPinnedVfMax = 10u; // Top-10 hot VF regs pinned in Win64 callee-saved XMM6..XMM15

    struct PinnedViConfig
    {
        uint8_t regs[2]{0u, 0u}; // regs[0] -> RSI, regs[1] -> RDI
        std::array<uint8_t, kPinnedVfMax> vfRegs{};
        std::array<uint8_t, 32> vfSlot{};
        uint8_t vfCount = 0u;
    };

    inline bool isPinnedVf(const PinnedViConfig &pvi, uint8_t reg)
    {
        return reg >= 1u && reg < 32u && pvi.vfSlot[reg] < pvi.vfCount;
    }

    inline XmmReg pinnedVfXmm(const PinnedViConfig &pvi, uint8_t reg)
    {
        return static_cast<XmmReg>(6u + pvi.vfSlot[reg]);
    }

    void emitLoadVf(X64Emitter &e, const PinnedViConfig &pvi, XmmReg dst, uint8_t vfReg)
    {
        if (isPinnedVf(pvi, vfReg))
            e.movapsReg(dst, pinnedVfXmm(pvi, vfReg));
        else
            e.movupsLoad(dst, RBP, offVf(vfReg));
    }

    void emitStoreVfMasked(X64Emitter &e, const PinnedViConfig &pvi, XmmReg src, uint8_t vfReg, uint8_t dest)
    {
        if (vfReg == 0u || dest == 0u)
            return;
        if (isPinnedVf(pvi, vfReg))
        {
            const XmmReg dst = pinnedVfXmm(pvi, vfReg);
            if (dest == 0xFu)
                e.movapsReg(dst, src);
            else
                e.blendpsReg(dst, src, vuDestToSseMask(dest));
            return;
        }
        emitMaskedStoreState(e, src, offVf(vfReg), dest);
    }

    void emitLoadVfScalar(X64Emitter &e, const PinnedViConfig &pvi, XmmReg dst, uint8_t vfReg, int comp)
    {
        if (isPinnedVf(pvi, vfReg))
        {
            e.movapsReg(dst, pinnedVfXmm(pvi, vfReg));
            if (comp != 0)
                e.shufpsReg(dst, dst, static_cast<uint8_t>(comp * 0x55u));
        }
        else
        {
            e.movssLoad(dst, RBP, offVf(vfReg) + comp * 4);
        }
    }

    void emitLoadVfScalar32(X64Emitter &e, const PinnedViConfig &pvi, Reg64 dstGpr, uint8_t vfReg, int comp)
    {
        if (isPinnedVf(pvi, vfReg))
        {
            e.movapsReg(XMM0, pinnedVfXmm(pvi, vfReg));
            if (comp != 0)
                e.shufpsReg(XMM0, XMM0, static_cast<uint8_t>(comp * 0x55u));
            e.movdFromXmm(dstGpr, XMM0);
        }
        else
        {
            e.movLoad32(dstGpr, RBP, offVf(vfReg) + comp * 4);
        }
    }

    inline Reg64 pinnedViGpr(int slot)
    {
        return (slot == 0) ? RSI : RDI;
    }

    inline int findPinnedViSlot(const PinnedViConfig &pvi, uint8_t reg)
    {
        if (reg == 0u)
            return -1;
        if (pvi.regs[0] == reg)
            return 0;
        if (pvi.regs[1] == reg)
            return 1;
        return -1;
    }

    void emitLoadVi(X64Emitter &e, const PinnedViConfig &pvi, Reg64 dst, uint8_t reg)
    {
        if (reg == 0u)
        {
            e.movImm32(dst, 0u);
            return;
        }
        const int slot = findPinnedViSlot(pvi, reg);
        if (slot >= 0)
        {
            const Reg64 src = pinnedViGpr(slot);
            if (dst != src)
                e.mov32(dst, src);
            return;
        }
        e.movLoad32(dst, RBP, offVi(reg));
    }

    void emitStoreVi(X64Emitter &e, const PinnedViConfig &pvi, uint8_t reg, Reg64 src)
    {
        if (reg == 0u)
            return;
        const int slot = findPinnedViSlot(pvi, reg);
        if (slot >= 0)
        {
            const Reg64 dst = pinnedViGpr(slot);
            if (dst != src)
                e.mov32(dst, src);
            return;
        }
        e.movStore32(RBP, offVi(reg), src);
    }

    void emitStoreViImm(X64Emitter &e, const PinnedViConfig &pvi, uint8_t reg, uint32_t imm)
    {
        if (reg == 0u)
            return;
        const int slot = findPinnedViSlot(pvi, reg);
        if (slot >= 0)
        {
            e.movImm32(pinnedViGpr(slot), imm);
            return;
        }
        e.movStoreMemImm32(RBP, offVi(reg), imm);
    }

    void emitFlushPinnedState(X64Emitter &e, const PinnedViConfig &pvi)
    {
        e.movupsStore(RBP, offAcc(), XMM5);
        for (uint8_t k = 0u; k < pvi.vfCount; ++k)
            e.movupsStore(RBP, offVf(pvi.vfRegs[k]), static_cast<XmmReg>(XMM6 + k));
        for (int k = 0; k < 2; ++k)
        {
            if (pvi.regs[k] != 0u)
                e.movStore32(RBP, offVi(pvi.regs[k]), pinnedViGpr(k));
        }
    }

    void emitReloadPinnedState(X64Emitter &e, const PinnedViConfig &pvi)
    {
        e.movupsLoad(XMM5, RBP, offAcc());
        for (uint8_t k = 0u; k < pvi.vfCount; ++k)
            e.movupsLoad(static_cast<XmmReg>(XMM6 + k), RBP, offVf(pvi.vfRegs[k]));
        for (int k = 0; k < 2; ++k)
        {
            if (pvi.regs[k] != 0u)
                e.movLoad32(pinnedViGpr(k), RBP, offVi(pvi.regs[k]));
        }
    }

    void emitAccWrite(X64Emitter &e, XmmReg val, uint8_t dest)
    {
        if (dest == 0u)
            return;
        if (dest == 0xFu)
        {
            e.movapsReg(XMM5, val);
            return;
        }
        e.blendpsReg(XMM5, val, vuDestToSseMask(dest));
    }

    uint32_t s_jitFbUp = 0u;
    uint32_t s_jitFbLo = 0u;

    void emitFallbackUpper(X64Emitter &e, uint32_t upper, const PinnedViConfig &pvi)
    {
        ++s_jitFbUp;
        emitFlushPinnedState(e, pvi);
        e.movLoad64(RCX, RBX, static_cast<int32_t>(offsetof(Vu1JitContext, interp)));
        e.movImm32(RDX, upper);
        e.movLoad64(RAX, RBX, static_cast<int32_t>(offsetof(Vu1JitContext, execUpper)));
        e.callReg(RAX);
        emitReloadPinnedState(e, pvi);
    }

    void emitFallbackLower(X64Emitter &e, uint32_t lower, uint32_t upper, const PinnedViConfig &pvi, std::vector<uint32_t> &stopPatchOffsets, bool trackViBackup)
    {
        ++s_jitFbLo;
        emitFlushPinnedState(e, pvi);
        uint8_t mtirViT = 0u;
        if (trackViBackup)
        {
            const uint8_t opHi = static_cast<uint8_t>((lower >> 25) & 0x7Fu);
            const uint8_t direct = static_cast<uint8_t>(lower & 0x3Fu);
            const uint8_t special = static_cast<uint8_t>((lower & 3u) | ((lower >> 4) & 0x7Cu));
            const bool isMtir = (opHi == 0x40u && direct >= 0x3Cu && special == 0x3Cu);
            mtirViT = isMtir ? VIT(lower) : 0u;
            if (mtirViT != 0u)
            {
                emitLoadVi(e, pvi, RAX, mtirViT);
                e.movLoad64(R8, RBX, static_cast<int32_t>(offsetof(Vu1JitContext, viBranchBackupValue)));
                e.movStore32(R8, 0, RAX);
            }
        }

        e.movLoad64(RCX, RBX, static_cast<int32_t>(offsetof(Vu1JitContext, interp)));
        e.movImm32(RDX, lower);
        e.movImm32(R8, upper);
        e.movLoad64(RAX, RBX, static_cast<int32_t>(offsetof(Vu1JitContext, execLower)));
        e.callReg(RAX);
        emitReloadPinnedState(e, pvi);

        if (trackViBackup)
        {
            if (mtirViT != 0u)
            {
                e.movLoad64(R8, RBX, static_cast<int32_t>(offsetof(Vu1JitContext, viBranchBackupReg)));
                e.movStoreMemImm8(R8, 0, mtirViT);
                e.movLoad64(R8, RBX, static_cast<int32_t>(offsetof(Vu1JitContext, viBranchBackupValid)));
                e.movStoreMemImm8(R8, 0, 1u);
            }
            else
            {
                e.movLoad64(R8, RBX, static_cast<int32_t>(offsetof(Vu1JitContext, viBranchBackupValid)));
                e.movStoreMemImm8(R8, 0, 0u);
            }
        }

        e.movLoad64(RAX, RBX, static_cast<int32_t>(offsetof(Vu1JitContext, stopRequested)));
        e.cmpMem8Imm(RAX, 0, 0u);
        stopPatchOffsets.push_back(e.jccRel32(CC_NE));
    }

    alignas(16) constexpr uint8_t kSseToVuMacNibble[16] = {
        0u, 8u, 4u, 12u, 2u, 10u, 6u, 14u,
        1u, 9u, 5u, 13u, 3u, 11u, 7u, 15u
    };

    void emitUpdateMacStatusFlags(X64Emitter &e, XmmReg resXmm, uint8_t dest)
    {
        if (dest == 0u)
            return;
        e.movmskps(RAX, resXmm);
        e.xorpsReg(XMM4, XMM4);
        e.cmpeqpsReg(XMM4, resXmm);
        e.movmskps(RCX, XMM4);
        if (dest != 0xFu)
        {
            const uint32_t sseKeep = vuDestToSseMask(dest);
            e.and32Imm(RAX, sseKeep);
            e.and32Imm(RCX, sseKeep);
        }
        // status: bit 0 = Z, bit 1 = S; sticky bits at [11:6]
        e.test32(RCX, RCX);
        e.setcc(CC_NE, RDX);
        e.movzx8Reg(RDX, RDX);
        e.test32(RAX, RAX);
        e.setcc(CC_NE, R8);
        e.movzx8Reg(R8, R8);
        e.shl32Imm(R8, 1u);
        e.or32(RDX, R8);
        e.mov32(R8, RDX);
        e.shl32Imm(R8, 6u);
        e.or32(RDX, R8);
        e.movLoad32(R8, RBP, offStatus());
        e.and32Imm(R8, 0xFF0u);
        e.or32(R8, RDX);
        e.movStore32(RBP, offStatus(), R8);

        // mac: [7:4] = S (x..w = bits 7..4), [3:0] = Z (x..w = bits 3..0)
        e.movImm64(R8, reinterpret_cast<uint64_t>(kSseToVuMacNibble));
        e.movzx8LoadSIB(RAX, R8, RAX);
        e.shl32Imm(RAX, 4u);
        e.movzx8LoadSIB(RCX, R8, RCX);
        e.or32(RAX, RCX);
        e.movStore32(RBP, offMac(), RAX);
    }

    void emitSanitizeXmm(X64Emitter &e, XmmReg xmm, bool loadBounds = true)
    {
        if (loadBounds)
        {
            e.movupsLoad(XMM3, RBX, static_cast<int32_t>(offsetof(Vu1JitContext, consts) + offsetof(Vu1JitConsts, fltMax)));
            e.movupsLoad(XMM4, RBX, static_cast<int32_t>(offsetof(Vu1JitContext, consts) + offsetof(Vu1JitConsts, negFltMax)));
        }
        e.minpsReg(xmm, XMM3);
        e.maxpsReg(xmm, XMM4);
    }

    bool tryEmitUpperInline(X64Emitter &e, const PinnedViConfig &pvi, uint32_t upper, bool updateFlags, bool sanitizeInputs)
    {
        const uint8_t op = static_cast<uint8_t>(upper & 0x3Fu);
        const uint8_t dest = DEST(upper);
        const uint8_t fs = FS(upper);
        const uint8_t ft = FT(upper);
        const uint8_t fd = FD(upper);

        if (op >= 0x3Cu)
        {
            const uint8_t sp = static_cast<uint8_t>((upper & 3u) | ((upper >> 4) & 0x7Cu));
            if (sp == 0x2Fu || sp == 0x30u)
                return true; // NOP
            if (sp == 0x1Fu) // CLIPw.xyz (ignores dest mask)
            {
                emitLoadVfScalar32(e, pvi, RCX, ft, 3); // wBits
                e.mov32(RDX, RCX);
                e.and32Imm(RDX, 0x7F800000u);
                e.and32Imm(RCX, 0x7FFFFFFFu);
                e.test32(RDX, RDX);
                const uint32_t jNonZeroExp = e.jccRel32(CC_NE);
                e.movImm32(RCX, 0x007FFFFFu);
                e.patchRel32(jNonZeroExp, e.pos());

                e.movImm32(R8, 0u);
                for (int c = 0; c < 3; ++c)
                {
                    emitLoadVfScalar32(e, pvi, RAX, fs, c);
                    e.cmp32(RAX, RCX);
                    e.setcc(CC_G, R9);
                    e.movzx8Reg(R9, R9);
                    if (c * 2 > 0)
                        e.shl32Imm(R9, static_cast<uint8_t>(c * 2));
                    e.or32(R8, R9);

                    e.xor32Imm(RAX, 0x80000000u);
                    e.cmp32(RAX, RCX);
                    e.setcc(CC_G, R9);
                    e.movzx8Reg(R9, R9);
                    e.shl32Imm(R9, static_cast<uint8_t>(c * 2 + 1));
                    e.or32(R8, R9);
                }

                e.movLoad32(RAX, RBP, offClip());
                e.shl32Imm(RAX, 6u);
                e.or32(RAX, R8);
                e.and32Imm(RAX, 0xFFFFFFu);
                e.movStore32(RBP, offClip(), RAX);
                return true;
            }
            if (dest == 0u)
                return true;

            if (sp >= 0x10u && sp <= 0x13u) // ITOF0/4/12/15 -> ft
            {
                if (ft == 0u)
                    return true;
                emitLoadVf(e, pvi, XMM0, fs);
                e.cvtdq2psReg(XMM0, XMM0);
                if (sp == 0x11u)
                {
                    e.movupsLoad(XMM1, RBX, static_cast<int32_t>(offsetof(Vu1JitContext, consts) + offsetof(Vu1JitConsts, scaleItof4)));
                    e.mulpsReg(XMM0, XMM1);
                }
                else if (sp == 0x12u)
                {
                    e.movupsLoad(XMM1, RBX, static_cast<int32_t>(offsetof(Vu1JitContext, consts) + offsetof(Vu1JitConsts, scaleItof12)));
                    e.mulpsReg(XMM0, XMM1);
                }
                else if (sp == 0x13u)
                {
                    e.movupsLoad(XMM1, RBX, static_cast<int32_t>(offsetof(Vu1JitContext, consts) + offsetof(Vu1JitConsts, scaleItof15)));
                    e.mulpsReg(XMM0, XMM1);
                }
                emitStoreVfMasked(e, pvi, XMM0, ft, dest);
                return true;
            }
            if (sp >= 0x14u && sp <= 0x17u) // FTOI0/4/12/15 -> ft
            {
                if (ft == 0u)
                    return true;
                emitLoadVf(e, pvi, XMM0, fs);
                if (sp == 0x15u)
                {
                    e.movupsLoad(XMM1, RBX, static_cast<int32_t>(offsetof(Vu1JitContext, consts) + offsetof(Vu1JitConsts, scaleFtoi4)));
                    e.mulpsReg(XMM0, XMM1);
                }
                else if (sp == 0x16u)
                {
                    e.movupsLoad(XMM1, RBX, static_cast<int32_t>(offsetof(Vu1JitContext, consts) + offsetof(Vu1JitConsts, scaleFtoi12)));
                    e.mulpsReg(XMM0, XMM1);
                }
                else if (sp == 0x17u)
                {
                    e.movupsLoad(XMM1, RBX, static_cast<int32_t>(offsetof(Vu1JitContext, consts) + offsetof(Vu1JitConsts, scaleFtoi15)));
                    e.mulpsReg(XMM0, XMM1);
                }
                e.cvttps2dqReg(XMM0, XMM0);
                emitStoreVfMasked(e, pvi, XMM0, ft, dest);
                return true;
            }
            if (sp == 0x1Du) // ABS -> ft
            {
                if (ft == 0u)
                    return true;
                emitLoadVf(e, pvi, XMM0, fs);
                e.movupsLoad(XMM1, RBX, static_cast<int32_t>(offsetof(Vu1JitContext, consts) + offsetof(Vu1JitConsts, absMask)));
                e.andpsReg(XMM0, XMM1);
                emitStoreVfMasked(e, pvi, XMM0, ft, dest);
                return true;
            }

            // ACC-writing ops
            emitLoadVf(e, pvi, XMM0, fs);
            if (sanitizeInputs && fs != 0u)
                emitSanitizeXmm(e, XMM0);
            if (sp <= 0x0Fu || (sp >= 0x18u && sp <= 0x1Bu))
            {
                emitLoadVf(e, pvi, XMM1, ft);
                const uint8_t bc = sp & 3u;
                e.shufpsReg(XMM1, XMM1, static_cast<uint8_t>(bc * 0x55u));
                if (sanitizeInputs && ft != 0u)
                    emitSanitizeXmm(e, XMM1, fs == 0u);
                if (sp <= 0x03u)
                    e.addpsReg(XMM0, XMM1);
                else if (sp <= 0x07u)
                    e.subpsReg(XMM0, XMM1);
                else if (sp <= 0x0Bu)
                {
                    // Sanitize non-vf0 Inf/NaN inputs to finite [-FLT_MAX, +FLT_MAX] like VU1 fastNorm()
                    // so untransformed/garbage padding qwords (e.g. 0xFFFFFFFF) never propagate NaN into FTOI4/XYZ2.
                    if (!sanitizeInputs && (fs != 0u || ft != 0u))
                    {
                        e.movupsLoad(XMM3, RBX, static_cast<int32_t>(offsetof(Vu1JitContext, consts) + offsetof(Vu1JitConsts, fltMax)));
                        e.movupsLoad(XMM4, RBX, static_cast<int32_t>(offsetof(Vu1JitContext, consts) + offsetof(Vu1JitConsts, negFltMax)));
                        if (fs != 0u)
                        {
                            e.minpsReg(XMM0, XMM3);
                            e.maxpsReg(XMM0, XMM4);
                        }
                        if (ft != 0u)
                        {
                            e.minpsReg(XMM1, XMM3);
                            e.maxpsReg(XMM1, XMM4);
                        }
                    }
                    e.mulpsReg(XMM0, XMM1);
                    e.addpsReg(XMM0, XMM5);
                }
                else if (sp <= 0x0Fu)
                {
                    e.mulpsReg(XMM0, XMM1);
                    e.movapsReg(XMM2, XMM5);
                    e.subpsReg(XMM2, XMM0);
                    e.movapsReg(XMM0, XMM2);
                }
                else
                    e.mulpsReg(XMM0, XMM1);
                if (updateFlags)
                    emitUpdateMacStatusFlags(e, XMM0, dest);
                emitAccWrite(e, XMM0, dest);
                return true;
            }
            if (sp == 0x1Cu || sp == 0x1Eu || (sp >= 0x20u && sp <= 0x27u))
            {
                const bool useI = (sp == 0x1Eu || sp == 0x22u || sp == 0x23u || sp == 0x26u || sp == 0x27u);
                e.movssLoad(XMM1, RBP, useI ? offI() : offQ());
                e.shufpsReg(XMM1, XMM1, 0x00u);
                if (sp == 0x1Cu || sp == 0x1Eu)
                    e.mulpsReg(XMM0, XMM1);
                else if (sp == 0x20u || sp == 0x22u)
                    e.addpsReg(XMM0, XMM1);
                else if (sp == 0x24u || sp == 0x26u)
                    e.subpsReg(XMM0, XMM1);
                else if (sp == 0x21u || sp == 0x23u)
                {
                    e.mulpsReg(XMM0, XMM1);
                    e.addpsReg(XMM0, XMM5);
                }
                else
                {
                    e.mulpsReg(XMM0, XMM1);
                    e.movapsReg(XMM2, XMM5);
                    e.subpsReg(XMM2, XMM0);
                    e.movapsReg(XMM0, XMM2);
                }
                if (updateFlags)
                    emitUpdateMacStatusFlags(e, XMM0, dest);
                emitAccWrite(e, XMM0, dest);
                return true;
            }
            if (sp >= 0x28u && sp <= 0x2Du)
            {
                XmmReg rhs = XMM1;
                if (sanitizeInputs && ft != 0u)
                {
                    emitLoadVf(e, pvi, XMM1, ft);
                    emitSanitizeXmm(e, XMM1, fs == 0u);
                }
                else if (isPinnedVf(pvi, ft))
                    rhs = pinnedVfXmm(pvi, ft);
                else
                    emitLoadVf(e, pvi, XMM1, ft);
                if (sp == 0x28u)
                    e.addpsReg(XMM0, rhs);
                else if (sp == 0x29u)
                {
                    e.mulpsReg(XMM0, rhs);
                    e.addpsReg(XMM0, XMM5);
                }
                else if (sp == 0x2Au)
                    e.mulpsReg(XMM0, rhs);
                else if (sp == 0x2Cu)
                    e.subpsReg(XMM0, rhs);
                else
                {
                    e.mulpsReg(XMM0, rhs);
                    e.movapsReg(XMM2, XMM5);
                    e.subpsReg(XMM2, XMM0);
                    e.movapsReg(XMM0, XMM2);
                }
                if (updateFlags)
                    emitUpdateMacStatusFlags(e, XMM0, dest);
                emitAccWrite(e, XMM0, dest);
                return true;
            }
            if (sp == 0x2Eu) // OPMULA
            {
                emitLoadVf(e, pvi, XMM0, fs);
                e.shufpsReg(XMM0, XMM0, 0xC9u); // y, z, x, w
                emitLoadVf(e, pvi, XMM1, ft);
                e.shufpsReg(XMM1, XMM1, 0xD2u); // z, x, y, w
                e.mulpsReg(XMM0, XMM1);
                if ((dest & 0x1u) != 0u)
                {
                    e.xorpsReg(XMM2, XMM2);
                    e.blendpsReg(XMM0, XMM2, 0x08u);
                }
                if (updateFlags)
                    emitUpdateMacStatusFlags(e, XMM0, dest);
                emitAccWrite(e, XMM0, dest);
                return true;
            }
            return false; // reserved
        }

        if (dest == 0u)
            return true;
        const bool isMaxMin = ((op >= 0x10u && op <= 0x17u) || op == 0x1Du || op == 0x1Fu || op == 0x2Bu || op == 0x2Fu);
        if (fd == 0u && (!updateFlags || isMaxMin))
            return true;

        emitLoadVf(e, pvi, XMM0, fs);
        if (sanitizeInputs && fs != 0u)
            emitSanitizeXmm(e, XMM0);
        if (op <= 0x1Bu)
        {
            emitLoadVf(e, pvi, XMM1, ft);
            const uint8_t bc = op & 3u;
            e.shufpsReg(XMM1, XMM1, static_cast<uint8_t>(bc * 0x55u));
            if (sanitizeInputs && ft != 0u)
                emitSanitizeXmm(e, XMM1, fs == 0u);
            if (op <= 0x03u)
                e.addpsReg(XMM0, XMM1);
            else if (op <= 0x07u)
                e.subpsReg(XMM0, XMM1);
            else if (op <= 0x0Bu)
            {
                e.mulpsReg(XMM0, XMM1);
                e.addpsReg(XMM0, XMM5);
            }
            else if (op <= 0x0Fu)
            {
                e.mulpsReg(XMM0, XMM1);
                e.movapsReg(XMM2, XMM5);
                e.subpsReg(XMM2, XMM0);
                e.movapsReg(XMM0, XMM2);
            }
            else if (op <= 0x13u)
                e.maxpsReg(XMM0, XMM1);
            else if (op <= 0x17u)
                e.minpsReg(XMM0, XMM1);
            else
                e.mulpsReg(XMM0, XMM1);
            if (updateFlags && !isMaxMin)
                emitUpdateMacStatusFlags(e, XMM0, dest);
            emitStoreVfMasked(e, pvi, XMM0, fd, dest);
            return true;
        }
        if (op <= 0x27u)
        {
            const bool useI = (op == 0x1Du || op == 0x1Eu || op == 0x1Fu || op == 0x22u || op == 0x23u || op == 0x26u || op == 0x27u);
            e.movssLoad(XMM1, RBP, useI ? offI() : offQ());
            e.shufpsReg(XMM1, XMM1, 0x00u);
            if (op == 0x1Cu || op == 0x1Eu)
                e.mulpsReg(XMM0, XMM1);
            else if (op == 0x1Du)
                e.maxpsReg(XMM0, XMM1);
            else if (op == 0x1Fu)
                e.minpsReg(XMM0, XMM1);
            else if (op == 0x20u || op == 0x22u)
                e.addpsReg(XMM0, XMM1);
            else if (op == 0x24u || op == 0x26u)
                e.subpsReg(XMM0, XMM1);
            else if (op == 0x21u || op == 0x23u)
            {
                e.mulpsReg(XMM0, XMM1);
                e.addpsReg(XMM0, XMM5);
            }
            else
            {
                e.mulpsReg(XMM0, XMM1);
                e.movapsReg(XMM2, XMM5);
                e.subpsReg(XMM2, XMM0);
                e.movapsReg(XMM0, XMM2);
            }
            if (updateFlags && !isMaxMin)
                emitUpdateMacStatusFlags(e, XMM0, dest);
            emitStoreVfMasked(e, pvi, XMM0, fd, dest);
            return true;
        }
        if (op >= 0x28u && op <= 0x2Fu)
        {
            if (op == 0x2Eu) // OPMSUB
            {
                emitLoadVf(e, pvi, XMM1, ft);
                e.shufpsReg(XMM0, XMM0, 0xC9u); // y, z, x, w
                e.shufpsReg(XMM1, XMM1, 0xD2u); // z, x, y, w
                e.mulpsReg(XMM0, XMM1);
                e.movapsReg(XMM2, XMM5);
                e.subpsReg(XMM2, XMM0);
                if ((dest & 0x1u) != 0u)
                {
                    e.xorpsReg(XMM3, XMM3);
                    e.blendpsReg(XMM2, XMM3, 0x08u);
                }
                if (updateFlags)
                    emitUpdateMacStatusFlags(e, XMM2, dest);
                emitStoreVfMasked(e, pvi, XMM2, fd, dest);
                return true;
            }
            XmmReg rhs = XMM1;
            if (sanitizeInputs && ft != 0u)
            {
                emitLoadVf(e, pvi, XMM1, ft);
                emitSanitizeXmm(e, XMM1, fs == 0u);
            }
            else if (isPinnedVf(pvi, ft))
                rhs = pinnedVfXmm(pvi, ft);
            else
                emitLoadVf(e, pvi, XMM1, ft);
            if (op == 0x28u)
                e.addpsReg(XMM0, rhs);
            else if (op == 0x29u)
            {
                e.mulpsReg(XMM0, rhs);
                e.addpsReg(XMM0, XMM5);
            }
            else if (op == 0x2Au)
                e.mulpsReg(XMM0, rhs);
            else if (op == 0x2Bu)
                e.maxpsReg(XMM0, rhs);
            else if (op == 0x2Cu)
                e.subpsReg(XMM0, rhs);
            else if (op == 0x2Du)
            {
                e.mulpsReg(XMM0, rhs);
                e.movapsReg(XMM2, XMM5);
                e.subpsReg(XMM2, XMM0);
                e.movapsReg(XMM0, XMM2);
            }
            else
                e.minpsReg(XMM0, rhs);
            if (updateFlags && !isMaxMin)
                emitUpdateMacStatusFlags(e, XMM0, dest);
            emitStoreVfMasked(e, pvi, XMM0, fd, dest);
            return true;
        }
        return false;
    }

    // Emits non-branch lower instruction inline or via callback
    void emitNonBranchLower(X64Emitter &e, uint32_t lower, uint32_t upper, const PinnedViConfig &pvi, std::vector<uint32_t> &stopPatchOffsets, bool trackViBackup, uint32_t vuDataMask, std::vector<ColdDivZero> *coldDivZeros)
    {
        auto clearBackup = [&]()
        {
            if (!trackViBackup)
                return;
            e.movLoad64(R8, RBX, static_cast<int32_t>(offsetof(Vu1JitContext, viBranchBackupValid)));
            e.movStoreMemImm8(R8, 0, 0u);
        };

        if (isLowerNop(lower))
        {
            clearBackup();
            return;
        }

        const uint8_t opHi = static_cast<uint8_t>((lower >> 25) & 0x7Fu);
        const uint8_t vfT = FT(lower);
        const uint8_t vfS = FS(lower);
        const uint8_t viT = VIT(lower);
        const uint8_t viS = VIS(lower);
        const uint8_t viD = VID(lower);
        const uint8_t dest = DEST(lower);

        auto recordBackup = [&](uint8_t reg, Reg64 oldValReg)
        {
            if (!trackViBackup)
                return;
            e.movLoad64(R8, RBX, static_cast<int32_t>(offsetof(Vu1JitContext, viBranchBackupValue)));
            e.movStore32(R8, 0, oldValReg);
            e.movLoad64(R8, RBX, static_cast<int32_t>(offsetof(Vu1JitContext, viBranchBackupReg)));
            e.movStoreMemImm8(R8, 0, reg);
            e.movLoad64(R8, RBX, static_cast<int32_t>(offsetof(Vu1JitContext, viBranchBackupValid)));
            e.movStoreMemImm8(R8, 0, 1u);
        };

        switch (opHi)
        {
        case 0x00u: // LQ
        {
            clearBackup();
            if (vfT == 0u || dest == 0u)
                return;
            const int32_t imm = IMM11(lower);
            if (viS == 0u)
            {
                const int32_t disp = static_cast<int32_t>((static_cast<uint32_t>(static_cast<int32_t>(imm)) * 16u) & vuDataMask);
                if (isPinnedVf(pvi, vfT) && dest == 0xFu)
                {
                    e.movupsLoad(pinnedVfXmm(pvi, vfT), R12, disp);
                }
                else
                {
                    e.movupsLoad(XMM0, R12, disp);
                    emitStoreVfMasked(e, pvi, XMM0, vfT, dest);
                }
                return;
            }
            emitLoadVi(e, pvi, RAX, viS);
            if (imm != 0)
                e.add32Imm(RAX, imm);
            e.shl32Imm(RAX, 4u);
            e.and32(RAX, R14);
            if (isPinnedVf(pvi, vfT) && dest == 0xFu)
            {
                e.movupsLoadBaseR12(pinnedVfXmm(pvi, vfT), RAX);
            }
            else
            {
                e.movupsLoadBaseR12(XMM0, RAX);
                emitStoreVfMasked(e, pvi, XMM0, vfT, dest);
            }
            return;
        }
        case 0x01u: // SQ
        {
            clearBackup();
            if (dest == 0u)
                return;
            const int32_t imm = IMM11(lower);
            if (viT == 0u)
            {
                const uint32_t off = (static_cast<uint32_t>(static_cast<int32_t>(imm)) * 16u) & vuDataMask;
                if (isPinnedVf(pvi, vfS) && dest == 0xFu)
                {
                    e.movupsStore(R12, static_cast<int32_t>(off), pinnedVfXmm(pvi, vfS));
                }
                else
                {
                    e.movImm32(RAX, off);
                    emitLoadVf(e, pvi, XMM0, vfS);
                    emitMaskedStoreVuData(e, XMM0, RAX, dest);
                }
                return;
            }
            emitLoadVi(e, pvi, RAX, viT);
            if (imm != 0)
                e.add32Imm(RAX, imm);
            e.shl32Imm(RAX, 4u);
            e.and32(RAX, R14);
            if (isPinnedVf(pvi, vfS) && dest == 0xFu)
            {
                e.movupsStoreBaseR12(RAX, pinnedVfXmm(pvi, vfS));
            }
            else
            {
                emitLoadVf(e, pvi, XMM0, vfS);
                emitMaskedStoreVuData(e, XMM0, RAX, dest);
            }
            return;
        }
        case 0x04u: // ILW
        {
            clearBackup();
            if (viT == 0u)
                return;
            const int32_t imm = IMM11(lower);
            int comp = 3;
            if (dest & 0x8u)
                comp = 0;
            else if (dest & 0x4u)
                comp = 1;
            else if (dest & 0x2u)
                comp = 2;
            if (viS == 0u)
            {
                const uint32_t off = (static_cast<uint32_t>(static_cast<int32_t>(imm)) * 16u) & vuDataMask;
                e.movImm32(RAX, off);
            }
            else
            {
                emitLoadVi(e, pvi, RAX, viS);
                if (imm != 0)
                    e.add32Imm(RAX, imm);
                e.shl32Imm(RAX, 4u);
                e.and32(RAX, R14);
            }
            e.movsx16BaseR12(RCX, RAX, comp * 4);
            emitStoreVi(e, pvi, viT, RCX);
            return;
        }
        case 0x05u: // ISW
        {
            clearBackup();
            if (dest == 0u)
                return;
            const int32_t imm = IMM11(lower);
            if (viS == 0u)
            {
                const uint32_t off = (static_cast<uint32_t>(static_cast<int32_t>(imm)) * 16u) & vuDataMask;
                e.movImm32(RAX, off);
            }
            else
            {
                emitLoadVi(e, pvi, RAX, viS);
                if (imm != 0)
                    e.add32Imm(RAX, imm);
                e.shl32Imm(RAX, 4u);
                e.and32(RAX, R14);
            }
            emitLoadVi(e, pvi, RCX, viT);
            for (int comp = 0; comp < 4; ++comp)
            {
                if ((dest & (1u << (3 - comp))) != 0u)
                    e.movStore16BaseR12(RAX, comp * 4, RCX);
            }
            return;
        }
        case 0x08u: // IADDIU
        case 0x09u: // ISUBIU
        {
            if (viT == 0u)
            {
                clearBackup();
                return;
            }
            const uint16_t rawImm = static_cast<uint16_t>((lower & 0x7FFu) | ((lower >> 10) & 0x7800u));
            const int32_t imm = static_cast<int32_t>(static_cast<int16_t>(rawImm));
            if (trackViBackup)
            {
                emitLoadVi(e, pvi, RDX, viT); // oldVi
                recordBackup(viT, RDX);
            }
            emitLoadVi(e, pvi, RAX, viS);
            e.add32Imm(RAX, (opHi == 0x08u) ? imm : -imm);
            e.movsx16Reg(RAX, RAX);
            emitStoreVi(e, pvi, viT, RAX);
            return;
        }
        case 0x10u: // FCEQ
        {
            clearBackup();
            const uint32_t imm24 = lower & 0xFFFFFFu;
            e.movLoad32(RAX, RBP, offClip());
            e.and32Imm(RAX, 0xFFFFFFu);
            e.cmp32Imm(RAX, static_cast<int32_t>(imm24));
            e.setcc(CC_E, RAX);
            e.movzx8Reg(RAX, RAX);
            emitStoreVi(e, pvi, 1u, RAX);
            return;
        }
        case 0x11u: // FCSET
            clearBackup();
            e.movStoreMemImm32(RBP, offClip(), lower & 0xFFFFFFu);
            return;
        case 0x12u: // FCAND
        {
            clearBackup();
            const uint32_t imm24 = lower & 0xFFFFFFu;
            e.movLoad32(RAX, RBP, offClip());
            e.and32Imm(RAX, imm24);
            e.test32(RAX, RAX);
            e.setcc(CC_NE, RAX);
            e.movzx8Reg(RAX, RAX);
            emitStoreVi(e, pvi, 1u, RAX);
            return;
        }
        case 0x13u: // FCOR
        {
            clearBackup();
            const uint32_t imm24 = lower & 0xFFFFFFu;
            e.movLoad32(RAX, RBP, offClip());
            e.and32Imm(RAX, 0xFFFFFFu);
            e.or32Imm(RAX, imm24);
            e.cmp32Imm(RAX, 0xFFFFFF);
            e.setcc(CC_E, RAX);
            e.movzx8Reg(RAX, RAX);
            emitStoreVi(e, pvi, 1u, RAX);
            return;
        }
        case 0x14u: // FSEQ
        {
            clearBackup();
            if (viT == 0u)
                return;
            const uint32_t imm12 = (((lower >> 21) & 0x1u) << 11) | (lower & 0x7FFu);
            e.movLoad32(RAX, RBP, offStatus());
            e.and32Imm(RAX, 0xFFFu);
            e.cmp32Imm(RAX, static_cast<int32_t>(imm12));
            e.setcc(CC_E, RAX);
            e.movzx8Reg(RAX, RAX);
            emitStoreVi(e, pvi, viT, RAX);
            return;
        }
        case 0x15u: // FSSET
        {
            clearBackup();
            const uint32_t imm12 = (((lower >> 21) & 0x1u) << 11) | (lower & 0x7FFu);
            e.movLoad32(RAX, RBP, offStatus());
            e.and32Imm(RAX, 0x03Fu);
            if ((imm12 & 0xFC0u) != 0u)
                e.or32Imm(RAX, imm12 & 0xFC0u);
            e.movStore32(RBP, offStatus(), RAX);
            return;
        }
        case 0x16u: // FSAND
        {
            clearBackup();
            if (viT == 0u)
                return;
            const uint32_t imm12 = (((lower >> 21) & 0x1u) << 11) | (lower & 0x7FFu);
            e.movLoad32(RAX, RBP, offStatus());
            e.and32Imm(RAX, imm12);
            emitStoreVi(e, pvi, viT, RAX);
            return;
        }
        case 0x17u: // FSOR
        {
            clearBackup();
            if (viT == 0u)
                return;
            const uint32_t imm12 = (((lower >> 21) & 0x1u) << 11) | (lower & 0x7FFu);
            e.movLoad32(RAX, RBP, offStatus());
            e.and32Imm(RAX, 0xFFFu);
            if (imm12 != 0u)
                e.or32Imm(RAX, imm12);
            emitStoreVi(e, pvi, viT, RAX);
            return;
        }
        case 0x18u: // FMEQ
        {
            clearBackup();
            if (viT == 0u)
                return;
            e.movLoad32(RAX, RBP, offMac());
            e.and32Imm(RAX, 0xFFFFu);
            emitLoadVi(e, pvi, RCX, viS);
            e.and32Imm(RCX, 0xFFFFu);
            e.cmp32(RAX, RCX);
            e.setcc(CC_E, RAX);
            e.movzx8Reg(RAX, RAX);
            emitStoreVi(e, pvi, viT, RAX);
            return;
        }
        case 0x1Au: // FMAND
        {
            clearBackup();
            if (viT == 0u)
                return;
            e.movLoad32(RAX, RBP, offMac());
            emitLoadVi(e, pvi, RCX, viS);
            e.and32Imm(RCX, 0xFFFFu);
            e.and32(RAX, RCX);
            emitStoreVi(e, pvi, viT, RAX);
            return;
        }
        case 0x1Bu: // FMOR
        {
            clearBackup();
            if (viT == 0u)
                return;
            e.movLoad32(RAX, RBP, offMac());
            e.and32Imm(RAX, 0xFFFFu);
            emitLoadVi(e, pvi, RCX, viS);
            e.and32Imm(RCX, 0xFFFFu);
            e.or32(RAX, RCX);
            emitStoreVi(e, pvi, viT, RAX);
            return;
        }
        case 0x1Cu: // FCGET
            clearBackup();
            if (viT == 0u)
                return;
            e.movLoad32(RAX, RBP, offClip());
            e.and32Imm(RAX, 0x0FFFu);
            emitStoreVi(e, pvi, viT, RAX);
            return;
        case 0x40u:
            break;
        default:
            emitFallbackLower(e, lower, upper, pvi, stopPatchOffsets, trackViBackup);
            return;
        }

        const uint8_t direct = static_cast<uint8_t>(lower & 0x3Fu);
        if (direct == 0x30u || direct == 0x31u || direct == 0x34u || direct == 0x35u)
        {
            if (viD == 0u)
            {
                clearBackup();
                return;
            }
            if (trackViBackup)
            {
                emitLoadVi(e, pvi, RDX, viD);
                recordBackup(viD, RDX);
            }
            emitLoadVi(e, pvi, RAX, viS);
            emitLoadVi(e, pvi, RCX, viT);
            if (direct == 0x30u)
            {
                e.add32(RAX, RCX);
                e.movsx16Reg(RAX, RAX);
            }
            else if (direct == 0x31u)
            {
                e.sub32(RAX, RCX);
                e.movsx16Reg(RAX, RAX);
            }
            else if (direct == 0x34u)
                e.and32(RAX, RCX);
            else
                e.or32(RAX, RCX);
            emitStoreVi(e, pvi, viD, RAX);
            return;
        }
        if (direct == 0x32u) // IADDI
        {
            if (viT == 0u)
            {
                clearBackup();
                return;
            }
            const int32_t imm5 = static_cast<int32_t>(static_cast<int16_t>((static_cast<int32_t>((lower >> 6) & 0x1Fu) << 27) >> 27));
            if (trackViBackup)
            {
                emitLoadVi(e, pvi, RDX, viT);
                recordBackup(viT, RDX);
            }
            emitLoadVi(e, pvi, RAX, viS);
            if (imm5 != 0)
                e.add32Imm(RAX, imm5);
            e.movsx16Reg(RAX, RAX);
            emitStoreVi(e, pvi, viT, RAX);
            return;
        }

        if (direct < 0x3Cu)
        {
            emitFallbackLower(e, lower, upper, pvi, stopPatchOffsets, trackViBackup);
            return;
        }

        const uint8_t special = static_cast<uint8_t>((lower & 3u) | ((lower >> 4) & 0x7Cu));
        switch (special)
        {
        case 0x30u: // MOVE
            clearBackup();
            if (vfT == 0u || dest == 0u)
                return;
            if (isPinnedVf(pvi, vfS) && isPinnedVf(pvi, vfT) && dest == 0xFu)
            {
                e.movapsReg(pinnedVfXmm(pvi, vfT), pinnedVfXmm(pvi, vfS));
            }
            else
            {
                emitLoadVf(e, pvi, XMM0, vfS);
                emitStoreVfMasked(e, pvi, XMM0, vfT, dest);
            }
            return;
        case 0x31u: // MR32
            clearBackup();
            if (vfT == 0u || dest == 0u)
                return;
            emitLoadVf(e, pvi, XMM0, vfS);
            e.shufpsReg(XMM0, XMM0, 0x39u);
            emitStoreVfMasked(e, pvi, XMM0, vfT, dest);
            return;
        case 0x34u: // LQI
        {
            if (viS != 0u && trackViBackup)
            {
                emitLoadVi(e, pvi, RDX, viS);
                recordBackup(viS, RDX);
            }
            else
                clearBackup();
            emitLoadVi(e, pvi, RAX, viS);
            e.mov32(RCX, RAX);
            e.shl32Imm(RAX, 4u);
            e.and32(RAX, R14);
            if (vfT != 0u && dest != 0u)
            {
                if (isPinnedVf(pvi, vfT) && dest == 0xFu)
                {
                    e.movupsLoadBaseR12(pinnedVfXmm(pvi, vfT), RAX);
                }
                else
                {
                    e.movupsLoadBaseR12(XMM0, RAX);
                    emitStoreVfMasked(e, pvi, XMM0, vfT, dest);
                }
            }
            if (viS != 0u)
            {
                e.add32Imm(RCX, 1);
                e.movsx16Reg(RCX, RCX);
                emitStoreVi(e, pvi, viS, RCX);
            }
            return;
        }
        case 0x35u: // SQI
        {
            if (viT != 0u && trackViBackup)
            {
                emitLoadVi(e, pvi, RDX, viT);
                recordBackup(viT, RDX);
            }
            else
                clearBackup();
            emitLoadVi(e, pvi, RAX, viT);
            e.mov32(RCX, RAX);
            e.shl32Imm(RAX, 4u);
            e.and32(RAX, R14);
            if (dest != 0u)
            {
                if (isPinnedVf(pvi, vfS) && dest == 0xFu)
                {
                    e.movupsStoreBaseR12(RAX, pinnedVfXmm(pvi, vfS));
                }
                else
                {
                    emitLoadVf(e, pvi, XMM0, vfS);
                    emitMaskedStoreVuData(e, XMM0, RAX, dest);
                }
            }
            if (viT != 0u)
            {
                e.add32Imm(RCX, 1);
                e.movsx16Reg(RCX, RCX);
                emitStoreVi(e, pvi, viT, RCX);
            }
            return;
        }
        case 0x36u: // LQD
        {
            if (viS != 0u)
            {
                emitLoadVi(e, pvi, RDX, viS);
                if (trackViBackup)
                    recordBackup(viS, RDX);
                e.mov32(RAX, RDX);
                e.add32Imm(RAX, -1);
                e.movsx16Reg(RAX, RAX);
                emitStoreVi(e, pvi, viS, RAX);
            }
            else
            {
                clearBackup();
                e.movImm32(RAX, 0u);
            }
            if (vfT != 0u && dest != 0u)
            {
                e.shl32Imm(RAX, 4u);
                e.and32(RAX, R14);
                if (isPinnedVf(pvi, vfT) && dest == 0xFu)
                {
                    e.movupsLoadBaseR12(pinnedVfXmm(pvi, vfT), RAX);
                }
                else
                {
                    e.movupsLoadBaseR12(XMM0, RAX);
                    emitStoreVfMasked(e, pvi, XMM0, vfT, dest);
                }
            }
            return;
        }
        case 0x37u: // SQD
        {
            if (viT != 0u)
            {
                emitLoadVi(e, pvi, RDX, viT);
                if (trackViBackup)
                    recordBackup(viT, RDX);
                e.mov32(RAX, RDX);
                e.add32Imm(RAX, -1);
                e.movsx16Reg(RAX, RAX);
                emitStoreVi(e, pvi, viT, RAX);
            }
            else
            {
                clearBackup();
                e.movImm32(RAX, 0u);
            }
            if (dest != 0u)
            {
                e.shl32Imm(RAX, 4u);
                e.and32(RAX, R14);
                if (isPinnedVf(pvi, vfS) && dest == 0xFu)
                {
                    e.movupsStoreBaseR12(RAX, pinnedVfXmm(pvi, vfS));
                }
                else
                {
                    emitLoadVf(e, pvi, XMM0, vfS);
                    emitMaskedStoreVuData(e, XMM0, RAX, dest);
                }
            }
            return;
        }
        case 0x38u: // DIV
        {
            clearBackup();
            const int fsf = (lower >> 21) & 3;
            const int ftf = (lower >> 23) & 3;
            emitLoadVfScalar(e, pvi, XMM0, vfS, fsf);
            emitLoadVfScalar(e, pvi, XMM1, vfT, ftf);
            e.xorpsReg(XMM2, XMM2);
            e.ucomissReg(XMM1, XMM2);
            if (coldDivZeros)
            {
                const uint32_t jZero = e.jccRel32(CC_E);
                e.divssReg(XMM0, XMM1);
                e.movssStore(RBP, offQ(), XMM0);
                coldDivZeros->push_back({jZero, e.pos(), true});
            }
            else
            {
                e.divssReg(XMM0, XMM1);
                e.movssStore(RBP, offQ(), XMM0);
            }
            return;
        }
        case 0x39u: // SQRT
        {
            clearBackup();
            const int ftf = (lower >> 23) & 3;
            emitLoadVfScalar(e, pvi, XMM0, vfT, ftf);
            e.movupsLoad(XMM1, RBX, static_cast<int32_t>(offsetof(Vu1JitContext, consts) + offsetof(Vu1JitConsts, absMask)));
            e.andpsReg(XMM0, XMM1);
            e.sqrtssReg(XMM0, XMM0);
            e.movssStore(RBP, offQ(), XMM0);
            return;
        }
        case 0x3Au: // RSQRT
        {
            clearBackup();
            const int fsf = (lower >> 21) & 3;
            const int ftf = (lower >> 23) & 3;
            emitLoadVfScalar(e, pvi, XMM0, vfS, fsf);
            emitLoadVfScalar(e, pvi, XMM1, vfT, ftf);
            e.movupsLoad(XMM2, RBX, static_cast<int32_t>(offsetof(Vu1JitContext, consts) + offsetof(Vu1JitConsts, absMask)));
            e.andpsReg(XMM1, XMM2);
            e.sqrtssReg(XMM1, XMM1);
            e.xorpsReg(XMM2, XMM2);
            e.ucomissReg(XMM1, XMM2);
            if (coldDivZeros)
            {
                const uint32_t jZero = e.jccRel32(CC_E);
                e.divssReg(XMM0, XMM1);
                e.movssStore(RBP, offQ(), XMM0);
                coldDivZeros->push_back({jZero, e.pos(), false});
            }
            else
            {
                e.divssReg(XMM0, XMM1);
                e.movssStore(RBP, offQ(), XMM0);
            }
            return;
        }
        case 0x3Bu: // WAITQ
        case 0x7Bu: // WAITP
            clearBackup();
            return;
        case 0x3Cu: // MTIR
        {
            if (viT == 0u)
            {
                clearBackup();
                return;
            }
            const int comp = (lower >> 21) & 3;
            if (trackViBackup)
            {
                emitLoadVi(e, pvi, RDX, viT);
                recordBackup(viT, RDX);
            }
            emitLoadVfScalar32(e, pvi, RAX, vfS, comp);
            e.movsx16Reg(RAX, RAX);
            emitStoreVi(e, pvi, viT, RAX);
            return;
        }
        case 0x3Du: // MFIR
            clearBackup();
            if (vfT == 0u || dest == 0u)
                return;
            emitLoadVi(e, pvi, RAX, viS);
            e.movsx16Reg(RAX, RAX);
            e.movdToXmm(XMM0, RAX);
            e.shufpsReg(XMM0, XMM0, 0x00u);
            emitStoreVfMasked(e, pvi, XMM0, vfT, dest);
            return;
        case 0x3Eu: // ILWR
        {
            clearBackup();
            if (viT == 0u)
                return;
            int comp = 3;
            if (dest & 0x8u)
                comp = 0;
            else if (dest & 0x4u)
                comp = 1;
            else if (dest & 0x2u)
                comp = 2;
            emitLoadVi(e, pvi, RAX, viS);
            e.shl32Imm(RAX, 4u);
            e.and32(RAX, R14);
            e.movsx16BaseR12(RCX, RAX, comp * 4);
            emitStoreVi(e, pvi, viT, RCX);
            return;
        }
        case 0x3Fu: // ISWR
        {
            clearBackup();
            if (dest == 0u)
                return;
            emitLoadVi(e, pvi, RAX, viS);
            e.shl32Imm(RAX, 4u);
            e.and32(RAX, R14);
            emitLoadVi(e, pvi, RCX, viT);
            for (int comp = 0; comp < 4; ++comp)
            {
                if ((dest & (1u << (3 - comp))) != 0u)
                    e.movStore16BaseR12(RAX, comp * 4, RCX);
            }
            return;
        }
        case 0x68u: // XTOP
            clearBackup();
            if (viT != 0u)
            {
                e.movLoad32(RAX, RBP, static_cast<int32_t>(offsetof(VU1State, top)));
                e.and32Imm(RAX, 0x3FFu);
                emitStoreVi(e, pvi, viT, RAX);
            }
            return;
        case 0x69u: // XITOP
            clearBackup();
            if (viT != 0u)
            {
                e.movLoad32(RAX, RBP, static_cast<int32_t>(offsetof(VU1State, itop)));
                e.and32Imm(RAX, 0x3FFu);
                emitStoreVi(e, pvi, viT, RAX);
            }
            return;
        case 0x6Cu: // XGKICK
            clearBackup();
            e.movupsStore(RBP, offAcc(), XMM5);
            e.movLoad64(RCX, RBX, static_cast<int32_t>(offsetof(Vu1JitContext, interp)));
            emitLoadVi(e, pvi, RDX, viS);
            e.and32Imm(RDX, 0x3FFu);
            e.movLoad64(RAX, RBX, static_cast<int32_t>(offsetof(Vu1JitContext, fastXgkick)));
            e.callReg(RAX);
            e.movupsLoad(XMM5, RBP, offAcc());
            return;
        default:
            emitFallbackLower(e, lower, upper, pvi, stopPatchOffsets, trackViBackup);
            return;
        }
    }

    // Emits one complete non-branch pair (upper + lower/iBit, respecting shadow & vf0/vi0 invariants)
    void emitPairBody(X64Emitter &e,
                      uint32_t upper,
                      uint32_t lower,
                      bool forceUpperFallback,
                      bool sanitizeInputs,
                      bool isBranch,
                      bool trackViBackup,
                      const PinnedViConfig &pvi,
                      std::vector<uint32_t> &stopPatchOffsets,
                      uint32_t vuDataMask,
                      std::vector<ColdDivZero> *coldDivZeros)
    {
        const bool iBit = (upper & 0x80000000u) != 0u;
        uint8_t shadowReg = 0u, suppressedLower = 0u;
        if (!isBranch)
            decodeShadowInfo(upper, lower, iBit, shadowReg, suppressedLower);

        auto emitUpper = [&]()
        {
            if (!tryEmitUpperInline(e, pvi, upper, forceUpperFallback, sanitizeInputs))
                emitFallbackUpper(e, upper, pvi);
        };

        auto emitLowerOrImm = [&]()
        {
            if (iBit)
            {
                // Normalize I register immediately (simple bits: normal floats stored directly; inf/denorm handled identically on load or rare)
                uint32_t bits = lower;
                const uint32_t exp = (bits >> 23) & 0xFFu;
                if (exp == 0u)
                    bits &= 0x80000000u;
                else if (exp == 0xFFu)
                    bits = (bits & 0x80000000u) | 0x7F7FFFFFu;
                e.movStoreMemImm32(RBP, offI(), bits);
                if (trackViBackup)
                {
                    e.movLoad64(R8, RBX, static_cast<int32_t>(offsetof(Vu1JitContext, viBranchBackupValid)));
                    e.movStoreMemImm8(R8, 0, 0u);
                }
            }
            else if (!isBranch)
            {
                emitNonBranchLower(e, lower, upper, pvi, stopPatchOffsets, trackViBackup, vuDataMask, coldDivZeros);
            }
        };

        if (shadowReg != 0u)
        {
            emitLoadVf(e, pvi, XMM0, shadowReg);
            e.movupsStore(RSP, 0x20, XMM0);
            emitUpper();
            emitLoadVf(e, pvi, XMM0, shadowReg);
            e.movupsStore(RSP, 0x30, XMM0);
            e.movupsLoad(XMM0, RSP, 0x20);
            emitStoreVfMasked(e, pvi, XMM0, shadowReg, 0xFu);
            emitLowerOrImm();
            e.movupsLoad(XMM0, RSP, 0x30);
            emitStoreVfMasked(e, pvi, XMM0, shadowReg, 0xFu);
        }
        else
        {
            emitUpper();
            emitLowerOrImm();
        }
        (void)suppressedLower;
    }

    // Read vi[reg] into dst (respecting viBranchBackupValid if active!)
    void emitReadBranchVi(X64Emitter &e, const PinnedViConfig &pvi, uint8_t reg, Reg64 dst, bool mayHaveBackup)
    {
        if (reg == 0u)
        {
            e.movImm32(dst, 0u);
            return;
        }
        emitLoadVi(e, pvi, dst, reg);
        if (!mayHaveBackup)
            return;
        e.movLoad64(R8, RBX, static_cast<int32_t>(offsetof(Vu1JitContext, viBranchBackupValid)));
        e.cmpMem8Imm(R8, 0, 0u);
        const uint32_t jNotValid = e.jccRel32(CC_E);
        e.movLoad64(R8, RBX, static_cast<int32_t>(offsetof(Vu1JitContext, viBranchBackupReg)));
        e.movzx8Load(R8, R8, 0);
        e.cmp32Imm(R8, static_cast<int32_t>(reg));
        const uint32_t jNotMatch = e.jccRel32(CC_NE);
        e.movLoad64(R8, RBX, static_cast<int32_t>(offsetof(Vu1JitContext, viBranchBackupValue)));
        e.movLoad32(dst, R8, 0);
        const uint32_t doneOff = e.pos();
        e.patchRel32(jNotValid, doneOff);
        e.patchRel32(jNotMatch, doneOff);
    }

    bool isFmacFlagProducingUpper(uint32_t upper)
    {
        const uint8_t dest = DEST(upper);
        if (dest == 0u)
            return false;
        const uint8_t op = static_cast<uint8_t>(upper & 0x3Fu);
        if (op <= 0x2Fu)
            return !((op >= 0x10u && op <= 0x17u) || op == 0x1Du || op == 0x1Fu || op == 0x2Bu || op == 0x2Fu);
        if (op >= 0x3Cu)
        {
            const uint8_t sp = static_cast<uint8_t>((upper & 3u) | ((upper >> 4) & 0x7Cu));
            return sp <= 0x0Fu || (sp >= 0x18u && sp <= 0x1Cu) || sp == 0x1Eu || (sp >= 0x20u && sp <= 0x2Eu);
        }
        return false;
    }

    bool isMacOnlyFlagReadingLower(uint32_t lower)
    {
        const uint8_t opHi = static_cast<uint8_t>((lower >> 25) & 0x7Fu);
        return opHi == 0x18u || opHi == 0x1Au || opHi == 0x1Bu; // FMEQ, FMAND, FMOR
    }

    struct CompiledVu1Program
    {
        uint8_t *codeMem = nullptr;
        size_t codeCap = 0u;
        uint64_t generation = 0;
        uint64_t codeHash = 0u;
        uint64_t lastUsedTick = 0u;
        uint32_t codeSize = 0;
        uint32_t pairCount = 0;
        uint32_t epilogueOff = 0;
        bool valid = false;
        bool hasSnapshot = false;
        uint8_t codeSnapshot[0x1000u]{};
        uint8_t fullSnapshot[0x4000u]{};
        std::array<void *, kMaxJitPairs> pairTargets{};
        std::array<bool, kMaxJitPairs> fallbackPair{};
    };

    constexpr uint32_t kVu1CacheSlots = 16u;
    std::array<CompiledVu1Program, kVu1CacheSlots> g_vu1Cache{};
    uint32_t g_lastVu1Slot = 0u;
    uint64_t g_vu1CacheTick = 0u;
    CompiledVu1Program g_compiledVu0{};

    inline uint64_t hashVuCode64(const uint8_t *vuCode, uint32_t codeSize)
    {
        uint64_t h = 0xcbf29ce484222325ull;
        const uint32_t words = codeSize / 8u;
        for (uint32_t i = 0u; i < words; ++i)
        {
            uint64_t w = 0u;
            std::memcpy(&w, vuCode + i * 8u, 8u);
            h ^= w;
            h *= 0x100000001b3ull;
        }
        return h;
    }

    bool compileVu1Program(CompiledVu1Program &prog,
                           const uint8_t *vuCode,
                           uint32_t codeSize,
                           uint64_t generation,
                           uint32_t pairMask)
    {
        const size_t desiredCap = (codeSize <= 0x1000u) ? (512u * 1024u) : kJitCodeCapacity;
        if (!prog.codeMem)
        {
            prog.codeMem = static_cast<uint8_t *>(
                VirtualAlloc(nullptr, desiredCap, MEM_COMMIT | MEM_RESERVE, PAGE_EXECUTE_READWRITE));
            if (!prog.codeMem)
                return false;
            prog.codeCap = desiredCap;
        }

        const uint32_t codeMask = codeSize - 1u;
        const uint32_t pairCount = std::min<uint32_t>(codeSize / 8u, kMaxJitPairs);
        if (pairCount == 0u)
            return false;
        s_jitFbUp = 0u;
        s_jitFbLo = 0u;

        std::vector<uint32_t> uppers(pairCount);
        std::vector<uint32_t> lowers(pairCount);
        std::vector<bool> forceUpperFallback(pairCount, false);
        std::vector<bool> hasStopBit(pairCount, false);
        std::vector<bool> isBranch(pairCount, false);
        std::vector<bool> isDirectTarget(pairCount, false);
        prog.fallbackPair.fill(false);

        bool anyIndirectBranch = false;
        const bool sanitizeInputs = (codeSize == 0x1000u);
        for (uint32_t i = 0; i < pairCount; ++i)
        {
            std::memcpy(&lowers[i], vuCode + i * 8u, 4u);
            std::memcpy(&uppers[i], vuCode + i * 8u + 4u, 4u);
            const bool iBit = (uppers[i] & 0x80000000u) != 0u;
            isBranch[i] = !iBit && isBranchLower(lowers[i]);
            hasStopBit[i] = (uppers[i] & 0x18000000u) != 0u; // D or T bit
            if (isBranch[i])
            {
                const uint8_t opHi = static_cast<uint8_t>((lowers[i] >> 25) & 0x7Fu);
                if (opHi == 0x24u || opHi == 0x25u)
                    anyIndirectBranch = true;
            }
        }
        isDirectTarget[0] = true;
        for (uint32_t i = 0; i < pairCount; ++i)
        {
            if (isBranch[i])
            {
                const uint8_t opHi = static_cast<uint8_t>((lowers[i] >> 25) & 0x7Fu);
                if (opHi != 0x24u && opHi != 0x25u)
                {
                    const uint32_t target = (i + 1u + static_cast<uint32_t>(static_cast<int32_t>(IMM11(lowers[i])))) & pairMask;
                    if (target < pairCount)
                        isDirectTarget[target] = true;
                }
                const uint32_t fall = (i + 2u) % pairCount;
                isDirectTarget[fall] = true;
            }
        }
        (void)anyIndirectBranch;

        // Pre-scan flag readers: in fast mode, MAC-only readers (FMEQ/FMAND/FMOR) only observe the single
        // most recent FMAC flag-producing pair; sticky Status readers keep the 8-pair lookback.
        static const bool s_fastVu1 = (std::getenv("MSAE_VU1_EXACT") == nullptr);
        for (uint32_t i = 0; i < pairCount; ++i)
        {
            const bool iBit = (uppers[i] & 0x80000000u) != 0u;
            if (!iBit && isFlagReadingLower(lowers[i]))
            {
                const uint32_t backStart = (i >= 8u) ? (i - 8u) : 0u;
                if (s_fastVu1 && isMacOnlyFlagReadingLower(lowers[i]))
                {
                    for (int32_t k = static_cast<int32_t>(i); k >= static_cast<int32_t>(backStart); --k)
                    {
                        const uint32_t uk = static_cast<uint32_t>(k);
                        if (isFmacFlagProducingUpper(uppers[uk]))
                        {
                            forceUpperFallback[uk] = true;
                            break;
                        }
                        if (k < static_cast<int32_t>(i) && isDirectTarget[uk])
                            break;
                    }
                }
                else
                {
                    for (uint32_t k = backStart; k <= i; ++k)
                    {
                        if (isFmacFlagProducingUpper(uppers[k]))
                            forceUpperFallback[k] = true;
                    }
                }
            }
            if (isBranch[i])
            {
                const uint8_t opHi = static_cast<uint8_t>((lowers[i] >> 25) & 0x7Fu);
                if (opHi != 0x24u && opHi != 0x25u) // direct branch target check
                {
                    const uint32_t target = (i + 1u + static_cast<uint32_t>(IMM11(lowers[i]))) & pairMask;
                    bool targetReadsFlags = false;
                    bool targetMacOnly = true;
                    for (uint32_t d = 0u; d < 4u; ++d)
                    {
                        const uint32_t tp = (target + d) & pairMask;
                        if (tp < pairCount && !(uppers[tp] & 0x80000000u) && isFlagReadingLower(lowers[tp]))
                        {
                            targetReadsFlags = true;
                            if (!isMacOnlyFlagReadingLower(lowers[tp]))
                                targetMacOnly = false;
                        }
                    }
                    if (targetReadsFlags)
                    {
                        const uint32_t backStart = (i >= 7u) ? (i - 7u) : 0u;
                        const uint32_t backEnd = (i + 1u < pairCount) ? (i + 1u) : (pairCount - 1u);
                        if (s_fastVu1 && targetMacOnly)
                        {
                            for (int32_t k = static_cast<int32_t>(backEnd); k >= static_cast<int32_t>(backStart); --k)
                            {
                                const uint32_t uk = static_cast<uint32_t>(k);
                                if (isFmacFlagProducingUpper(uppers[uk]))
                                {
                                    forceUpperFallback[uk] = true;
                                    break;
                                }
                                if (k < static_cast<int32_t>(backEnd) && isDirectTarget[uk])
                                    break;
                            }
                        }
                        else
                        {
                            for (uint32_t k = backStart; k <= backEnd; ++k)
                            {
                                if (isFmacFlagProducingUpper(uppers[k]))
                                    forceUpperFallback[k] = true;
                            }
                        }
                    }
                }
            }
            if (codeSize == 0x1000u && (((uppers[i] & 0x40000000u) != 0u) || hasStopBit[i]))
            {
                const uint32_t backStart = (i >= 31u) ? (i - 31u) : 0u;
                const uint32_t backEnd = ((uppers[i] & 0x40000000u) != 0u && i + 1u < pairCount) ? (i + 1u) : i;
                for (uint32_t k = backStart; k <= backEnd; ++k)
                {
                    if (isFmacFlagProducingUpper(uppers[k]))
                        forceUpperFallback[k] = true;
                }
            }
        }

        // Count loop-weighted VI & VF accesses to pin top-2 VI (RSI, RDI) and top-10 VF (XMM6..XMM15)
        PinnedViConfig pvi{};
        pvi.vfSlot.fill(0xFFu);
        {
            std::vector<uint32_t> pairWeight(pairCount, 1u);
            for (uint32_t i = 0; i < pairCount; ++i)
            {
                if (!isBranch[i])
                    continue;
                const uint8_t opHi = static_cast<uint8_t>((lowers[i] >> 25) & 0x7Fu);
                if (opHi == 0x24u || opHi == 0x25u)
                    continue;
                const uint32_t target = (i + 1u + static_cast<uint32_t>(static_cast<int32_t>(IMM11(lowers[i])))) & pairMask;
                if (target <= i && (i - target) <= 64u)
                {
                    const uint32_t loopEnd = std::min<uint32_t>(i + 1u, pairCount - 1u);
                    for (uint32_t k = target; k <= loopEnd; ++k)
                        pairWeight[k] = std::min<uint32_t>(pairWeight[k] + 4u, 32u);
                }
            }

            std::array<uint32_t, 16> viFreq{};
            std::array<uint32_t, 32> vfFreq{};
            auto bumpVi = [&](uint8_t r, uint32_t w)
            {
                if (r >= 1u && r <= 15u)
                    viFreq[r] += w;
            };
            auto bumpVf = [&](uint8_t r, uint32_t w)
            {
                if (r >= 1u && r <= 31u)
                    vfFreq[r] += w;
            };
            for (uint32_t i = 0; i < pairCount; ++i)
            {
                const uint32_t w = pairWeight[i];
                const uint32_t up = uppers[i];
                const uint8_t upOp = static_cast<uint8_t>(up & 0x3Fu);
                const bool upNop = (upOp >= 0x3Cu && (((up & 3u) | ((up >> 4) & 0x7Cu)) == 0x2Fu || ((up & 3u) | ((up >> 4) & 0x7Cu)) == 0x30u));
                if (!upNop)
                {
                    bumpVf(FS(up), w);
                    bumpVf(FT(up), w);
                    if (upOp <= 0x2Fu)
                        bumpVf(FD(up), w);
                }

                if ((up & 0x80000000u) != 0u || isLowerNop(lowers[i]))
                    continue;
                const uint32_t lo = lowers[i];
                const uint8_t opHi = static_cast<uint8_t>((lo >> 25) & 0x7Fu);
                const uint8_t viS = VIS(lo), viT = VIT(lo), viD = VID(lo);
                if (opHi == 0x00u || opHi == 0x01u)
                {
                    bumpVf(opHi == 0x00u ? FT(lo) : FS(lo), w);
                }
                if (opHi == 0x00u || opHi == 0x04u || opHi == 0x3Du)
                {
                    bumpVi(viS, w);
                    if (opHi == 0x04u) bumpVi(viT, w);
                }
                else if (opHi == 0x01u)
                {
                    bumpVi(viT, w);
                }
                else if (opHi == 0x05u || opHi == 0x08u || opHi == 0x09u || opHi == 0x18u || opHi == 0x1Au || opHi == 0x1Bu)
                {
                    bumpVi(viS, w);
                    bumpVi(viT, w);
                }
                else if (opHi == 0x14u || opHi == 0x16u || opHi == 0x17u || opHi == 0x1Cu || opHi == 0x21u)
                {
                    bumpVi(viT, w);
                }
                else if (opHi == 0x24u || opHi == 0x25u || (opHi >= 0x28u && opHi <= 0x2Fu))
                {
                    bumpVi(viS, w * 2u);
                    if (opHi == 0x25u || opHi == 0x28u || opHi == 0x29u)
                        bumpVi(viT, w * 2u);
                }
                else if (opHi == 0x40u)
                {
                    const uint8_t direct = static_cast<uint8_t>(lo & 0x3Fu);
                    if (direct == 0x30u || direct == 0x31u || direct == 0x34u || direct == 0x35u)
                    {
                        bumpVi(viS, w); bumpVi(viT, w); bumpVi(viD, w);
                    }
                    else if (direct == 0x32u)
                    {
                        bumpVi(viS, w); bumpVi(viT, w);
                    }
                    else if (direct >= 0x3Cu)
                    {
                        const uint8_t sp = static_cast<uint8_t>((lo & 3u) | ((lo >> 4) & 0x7Cu));
                        if (sp == 0x30u || sp == 0x31u) { bumpVf(FS(lo), w); bumpVf(FT(lo), w); }
                        else if (sp == 0x34u || sp == 0x36u) { bumpVf(FT(lo), w); }
                        else if (sp == 0x35u || sp == 0x37u) { bumpVf(FS(lo), w); }
                        else if (sp == 0x38u || sp == 0x3Au) { bumpVf(FS(lo), w); bumpVf(FT(lo), w); }
                        else if (sp == 0x39u || sp == 0x3Du) { bumpVf(FT(lo), w); }
                        else if (sp == 0x3Cu) { bumpVf(FS(lo), w); }

                        if (sp == 0x34u || sp == 0x36u || sp == 0x6Cu) bumpVi(viS, w * 2u);
                        else if (sp == 0x35u || sp == 0x37u) bumpVi(viT, w * 2u);
                        else if (sp == 0x3Cu || sp == 0x68u || sp == 0x69u) bumpVi(viT, w);
                        else if (sp == 0x3Du) bumpVi(viS, w);
                        else if (sp == 0x3Eu || sp == 0x3Fu) { bumpVi(viS, w); bumpVi(viT, w); }
                    }
                }
            }
            uint8_t best1 = 0u, best2 = 0u;
            for (uint8_t r = 1u; r < 16u; ++r)
            {
                if (viFreq[r] > viFreq[best1])
                {
                    best2 = best1;
                    best1 = r;
                }
                else if (viFreq[r] > viFreq[best2])
                {
                    best2 = r;
                }
            }
            if (viFreq[best1] > 0u) pvi.regs[0] = best1;
            if (viFreq[best2] > 0u) pvi.regs[1] = best2;

            std::array<uint8_t, 31> vfOrder{};
            for (uint8_t k = 0u; k < 31u; ++k)
                vfOrder[k] = static_cast<uint8_t>(k + 1u);
            std::stable_sort(vfOrder.begin(), vfOrder.end(), [&](uint8_t a, uint8_t b)
            {
                return vfFreq[a] > vfFreq[b];
            });
            for (uint8_t k = 0u; k < kPinnedVfMax; ++k)
            {
                const uint8_t r = vfOrder[k];
                if (vfFreq[r] == 0u)
                    break;
                pvi.vfRegs[pvi.vfCount] = r;
                pvi.vfSlot[r] = pvi.vfCount;
                ++pvi.vfCount;
            }
        }

        // Compute which VI registers can possibly have a pending backup from any branch delay slot
        uint16_t possibleDelaySlotBackupViMask = 0u;
        for (uint32_t i = 0; i < pairCount; ++i)
        {
            if (!isBranch[i])
                continue;
            const uint32_t dsIdx = (i + 1u < pairCount) ? (i + 1u) : 0u;
            const uint8_t opHi = static_cast<uint8_t>((lowers[i] >> 25) & 0x7Fu);
            const bool isIndirect = (opHi == 0x24u || opHi == 0x25u);
            const uint32_t fallPair = (i + 2u) % pairCount;
            const uint32_t targetPair = (i + 1u + static_cast<uint32_t>(static_cast<int32_t>(IMM11(lowers[i])))) & pairMask;
            const bool dsTrack = isIndirect || isBranch[targetPair] || isBranch[fallPair];
            if (dsTrack && !(uppers[dsIdx] & 0x80000000u))
            {
                uint8_t w = 0u;
                if (lowerWritesViDelayed(lowers[dsIdx], w) && w != 0u)
                    possibleDelaySlotBackupViMask |= static_cast<uint16_t>(1u << w);
            }
        }

        X64Emitter e(prog.codeMem, prog.codeCap);
        std::vector<PatchRef> jumpPatches;
        std::vector<uint32_t> epiloguePatches;
        std::vector<uint32_t> stopPatches;
        struct ColdBudgetExit
        {
            uint32_t jleDispOffset;
            uint32_t nextPcPair;
        };
        struct ColdCondBudgetExit
        {
            uint32_t jleDispOffset;
            uint32_t targetPair;
            uint32_t fallPair;
        };
        std::vector<ColdBudgetExit> coldExits;
        std::vector<ColdCondBudgetExit> coldCondExits;
        std::vector<ColdDivZero> coldDivZeros;
        const uint32_t vuDataMask = (codeSize == 0x1000u) ? 0x0FF0u : 0x3FF0u;

        // Prologue: (RCX = ctx, RDX = startPairIdx, R8 = maxCycles)
        e.push64(RBX);
        e.push64(RBP);
        e.push64(RSI);
        e.push64(RDI);
        e.push64(R12);
        e.push64(R13);
        e.push64(R14);
        e.push64(R15);
        e.sub64Imm(RSP, 0xE8);
        for (uint8_t k = 0u; k < pvi.vfCount; ++k)
            e.movupsStore(RSP, 0x40 + static_cast<int32_t>(k) * 16, static_cast<XmmReg>(XMM6 + k));

        e.mov64(RBX, RCX);
        e.movLoad64(RBP, RBX, static_cast<int32_t>(offsetof(Vu1JitContext, state)));
        emitReloadPinnedState(e, pvi);
        e.movLoad64(R12, RBX, static_cast<int32_t>(offsetof(Vu1JitContext, vuData)));
        e.mov64(R13, R8);
        e.movLoad32(R14, RBX, static_cast<int32_t>(offsetof(Vu1JitContext, dataSize)));
        e.add32Imm(R14, -1);
        e.movImm64(R15, reinterpret_cast<uint64_t>(prog.pairTargets.data()));
        e.mov32(RAX, RDX);
        e.jmpTableR15(RAX);

        std::array<uint32_t, kMaxJitPairs> pairOffsets{};
        uint32_t blockCycles = 0u;

        auto emitBudgetCheck = [&](uint32_t nextPcPair, uint32_t cyclesInBlock)
        {
            e.sub64Imm(R13, static_cast<int32_t>(cyclesInBlock));
            coldExits.push_back({e.jccRel32(CC_LE), nextPcPair});
        };

        auto emitBudgetCheckReg = [&](Reg64 nextPcPairReg, uint32_t cyclesInBlock)
        {
            e.sub64Imm(R13, static_cast<int32_t>(cyclesInBlock));
            const uint32_t jOk = e.jccRel32(CC_G);
            e.mov32(RAX, nextPcPairReg);
            e.shl32Imm(RAX, 3u);
            e.movStore32(RBP, offPc(), RAX);
            e.movImm32(RAX, 0u);
            epiloguePatches.push_back(e.jmpRel32());
            e.patchRel32(jOk, e.pos());
        };

        for (uint32_t i = 0; i < pairCount; ++i)
        {
            if ((isDirectTarget[i] || blockCycles >= 32u) && blockCycles > 0u)
            {
                emitBudgetCheck(i, blockCycles);
                blockCycles = 0u;
            }
            pairOffsets[i] = e.pos();

            // Fallback pairs with D/T bits or delay-slot chain edge cases to C++ cleanly
            const uint32_t upper = uppers[i];
            const uint32_t lower = lowers[i];
            const bool eBit = (upper & 0x40000000u) != 0u;

            if (hasStopBit[i])
            {
                prog.fallbackPair[i] = true;
                e.movStoreMemImm32(RBP, offPc(), (i * 8u) & codeMask);
                e.movImm32(RAX, 2u); // request C++ execution
                epiloguePatches.push_back(e.jmpRel32());
                blockCycles = 0u;
                continue;
            }

            if (eBit)
            {
                const uint32_t dsIdx = (i + 1u < pairCount) ? (i + 1u) : 0u;
                if (hasStopBit[dsIdx] || isBranch[dsIdx])
                {
                    prog.fallbackPair[i] = true;
                    e.movStoreMemImm32(RBP, offPc(), (i * 8u) & codeMask);
                    e.movImm32(RAX, 2u);
                    epiloguePatches.push_back(e.jmpRel32());
                    blockCycles = 0u;
                    continue;
                }
                emitPairBody(e, upper, lower, forceUpperFallback[i], sanitizeInputs, isBranch[i], false, pvi, stopPatches, vuDataMask, &coldDivZeros);
                emitPairBody(e, uppers[dsIdx], lowers[dsIdx], forceUpperFallback[dsIdx], sanitizeInputs, false, false, pvi, stopPatches, vuDataMask, &coldDivZeros);
                e.sub64Imm(R13, static_cast<int32_t>(blockCycles + 2u));
                const uint32_t endPair = (dsIdx + 1u < pairCount) ? (dsIdx + 1u) : 0u;
                e.movStoreMemImm32(RBP, offPc(), (endPair * 8u) & codeMask);
                e.movImm32(RAX, 1u); // programEnded
                epiloguePatches.push_back(e.jmpRel32());
                blockCycles = 0u;
                continue;
            }

            if (isBranch[i])
            {
                const uint32_t dsIdx = (i + 1u < pairCount) ? (i + 1u) : 0u;
                const bool dsEBit = (uppers[dsIdx] & 0x40000000u) != 0u;
                if (hasStopBit[dsIdx] || isBranch[dsIdx] || dsEBit)
                {
                    prog.fallbackPair[i] = true;
                    e.movStoreMemImm32(RBP, offPc(), (i * 8u) & codeMask);
                    e.movImm32(RAX, 2u);
                    epiloguePatches.push_back(e.jmpRel32());
                    blockCycles = 0u;
                    continue;
                }

                const uint8_t opHi = static_cast<uint8_t>((lower >> 25) & 0x7Fu);
                const uint8_t viS = VIS(lower);
                const uint8_t viT = VIT(lower);
                const int16_t imm = IMM11(lower);
                const uint32_t fallPair = (i + 2u) % pairCount;
                const uint32_t targetPair = (i + 1u + static_cast<uint32_t>(static_cast<int32_t>(imm))) & pairMask;
                const bool isIndirect = (opHi == 0x24u || opHi == 0x25u);
                const bool alwaysTaken = (opHi == 0x20u || opHi == 0x21u || isIndirect);

                auto canViHaveBackup = [&](uint8_t r) -> bool
                {
                    if (r == 0u)
                        return false;
                    if ((possibleDelaySlotBackupViMask & (1u << r)) != 0u)
                        return true;
                    if (i > 0u && !isBranch[i - 1u])
                    {
                        uint8_t prevW = 0u;
                        if (!(uppers[i - 1u] & 0x80000000u) && lowerWritesViDelayed(lowers[i - 1u], prevW) && prevW == r)
                            return true;
                    }
                    return false;
                };

                // Upper executes first in pair i
                emitPairBody(e, upper, lower, forceUpperFallback[i], sanitizeInputs, true, false, pvi, stopPatches, vuDataMask, &coldDivZeros);

                // Evaluate branch condition / target / link before delay slot
                // R11 holds indirect targetPair; R10 holds conditional branch taken flag.
                // Note: if delay slot could call C++, spill R10/R11 to [RSP+0xE0] across delay slot.
                if (isIndirect)
                {
                    emitReadBranchVi(e, pvi, viS, R11, canViHaveBackup(viS));
                    e.and32Imm(R11, pairMask);
                    if (opHi == 0x25u && viT != 0u) // JALR
                    {
                        const uint32_t linkVal = (i + 2u) & pairMask;
                        emitStoreViImm(e, pvi, viT, linkVal);
                    }
                }
                else if (opHi == 0x21u && viT != 0u) // BAL
                {
                    const uint32_t linkVal = (i + 2u) & pairMask;
                    emitStoreViImm(e, pvi, viT, linkVal);
                }
                else if (!alwaysTaken)
                {
                    emitReadBranchVi(e, pvi, viS, RAX, canViHaveBackup(viS));
                    e.movsx16Reg(RAX, RAX);
                    if (opHi == 0x28u || opHi == 0x29u) // IBEQ / IBNE
                    {
                        emitReadBranchVi(e, pvi, viT, RCX, canViHaveBackup(viT));
                        e.movsx16Reg(RCX, RCX);
                        e.cmp32(RAX, RCX);
                        e.setcc(opHi == 0x28u ? CC_E : CC_NE, R10);
                    }
                    else
                    {
                        e.cmp32Imm(RAX, 0);
                        uint8_t cc = CC_E;
                        if (opHi == 0x2Cu)
                            cc = CC_L;
                        else if (opHi == 0x2Du)
                            cc = CC_G;
                        else if (opHi == 0x2Eu)
                            cc = CC_LE;
                        else
                            cc = CC_GE;
                        e.setcc(cc, R10);
                    }
                    e.movzx8Reg(R10, R10);
                }

                // Clear branch backup after consuming it in branch instruction i (delay slot may set a new one)
                if ((possibleDelaySlotBackupViMask != 0u) ||
                    (i > 0u && !isBranch[i - 1u] && !(uppers[i - 1u] & 0x80000000u) && [&]() { uint8_t pw = 0u; return lowerWritesViDelayed(lowers[i - 1u], pw); }()))
                {
                    e.movLoad64(R8, RBX, static_cast<int32_t>(offsetof(Vu1JitContext, viBranchBackupValid)));
                    e.movStoreMemImm8(R8, 0, 0u);
                }

                // Inline delay slot (i + 1)
                const bool dsTrackViBackup = isIndirect || isBranch[targetPair] || isBranch[fallPair];
                bool spillBranchTemp = false;
                if (isIndirect || !alwaysTaken)
                {
                    uint8_t probeBuf[1024];
                    X64Emitter probe(probeBuf, sizeof(probeBuf));
                    std::vector<uint32_t> scratchStops;
                    emitPairBody(probe, uppers[dsIdx], lowers[dsIdx], forceUpperFallback[dsIdx], sanitizeInputs, false, dsTrackViBackup, pvi, scratchStops, vuDataMask, nullptr);
                    spillBranchTemp = (probe.hostCallCount != 0u);
                }
                if (spillBranchTemp)
                    e.movStore32(RSP, 0xE0, isIndirect ? R11 : R10);

                emitPairBody(e, uppers[dsIdx], lowers[dsIdx], forceUpperFallback[dsIdx], sanitizeInputs, false, dsTrackViBackup, pvi, stopPatches, vuDataMask, &coldDivZeros);
                const uint32_t cyc = blockCycles + 2u;
                blockCycles = 0u;

                if (spillBranchTemp)
                    e.movLoad32(isIndirect ? R11 : R10, RSP, 0xE0);

                if (isIndirect)
                {
                    emitBudgetCheckReg(R11, cyc);
                    e.mov32(RAX, R11);
                    e.jmpTableR15(RAX);
                }
                else if (alwaysTaken)
                {
                    emitBudgetCheck(targetPair, cyc);
                    jumpPatches.push_back({e.jmpRel32(), targetPair});
                }
                else
                {
                    e.sub64Imm(R13, static_cast<int32_t>(cyc));
                    coldCondExits.push_back({e.jccRel32(CC_LE), targetPair, fallPair});
                    e.test32(R10, R10);
                    jumpPatches.push_back({e.jccRel32(CC_NE), targetPair});
                    jumpPatches.push_back({e.jmpRel32(), fallPair});
                }
                continue;
            }

            // Regular pair
            const uint32_t nextIdx = (i + 1u < pairCount) ? (i + 1u) : 0u;
            emitPairBody(e, upper, lower, forceUpperFallback[i], sanitizeInputs, false, isBranch[nextIdx], pvi, stopPatches, vuDataMask, &coldDivZeros);
            ++blockCycles;
            if (blockCycles >= 64u || i + 1u == pairCount)
            {
                const uint32_t nextP = (i + 1u < pairCount) ? (i + 1u) : 0u;
                emitBudgetCheck(nextP, blockCycles);
                blockCycles = 0u;
                if (i + 1u == pairCount)
                    jumpPatches.push_back({e.jmpRel32(), 0u});
            }
        }

        // Cold out-of-line budget exits (keep loop bodies compact in I-cache)
        for (const ColdBudgetExit &ce : coldExits)
        {
            e.patchRel32(ce.jleDispOffset, e.pos());
            e.movStoreMemImm32(RBP, offPc(), (ce.nextPcPair * 8u) & codeMask);
            e.movImm32(RAX, 0u);
            epiloguePatches.push_back(e.jmpRel32());
        }
        for (const ColdCondBudgetExit &cce : coldCondExits)
        {
            e.patchRel32(cce.jleDispOffset, e.pos());
            e.test32(R10, R10);
            const uint32_t jNotTaken = e.jccRel32(CC_E);
            e.movStoreMemImm32(RBP, offPc(), (cce.targetPair * 8u) & codeMask);
            const uint32_t jDone = e.jmpRel32();
            e.patchRel32(jNotTaken, e.pos());
            e.movStoreMemImm32(RBP, offPc(), (cce.fallPair * 8u) & codeMask);
            e.patchRel32(jDone, e.pos());
            e.movImm32(RAX, 0u);
            epiloguePatches.push_back(e.jmpRel32());
        }
        for (const ColdDivZero &cd : coldDivZeros)
        {
            e.patchRel32(cd.jZeroDispOffset, e.pos());
            e.movdFromXmm(RAX, XMM0);
            if (cd.isDiv)
            {
                e.movdFromXmm(RCX, XMM1);
                e.xor32(RAX, RCX);
            }
            e.and32Imm(RAX, 0x80000000u);
            e.or32Imm(RAX, 0x7F7FFFFFu);
            e.movStore32(RBP, offQ(), RAX);
            const uint32_t jBack = e.jmpRel32();
            e.patchRel32(jBack, cd.resumeOff);
        }

        // Stop patch landing (exit cleanly with stopRequested)
        const uint32_t stopLanding = e.pos();
        for (uint32_t patchOff : stopPatches)
            e.patchRel32(patchOff, stopLanding);
        e.movImm32(RAX, 0u);

        // Shared epilogue
        const uint32_t epilogueOff = e.pos();
        for (uint32_t patchOff : epiloguePatches)
            e.patchRel32(patchOff, epilogueOff);
        emitFlushPinnedState(e, pvi);
        // cyclesExecuted = r8_orig? We saved nothing for r8_orig, let's return cyclesLeft or handle it in C++!
        // Actually store remaining cycles into ctx->cyclesExecuted and compute executed = maxCycles - remaining in C++!
        e.movStore64(RBX, static_cast<int32_t>(offsetof(Vu1JitContext, cyclesExecuted)), R13);
        for (uint8_t k = 0u; k < pvi.vfCount; ++k)
            e.movupsLoad(static_cast<XmmReg>(XMM6 + k), RSP, 0x40 + static_cast<int32_t>(k) * 16);
        e.add64Imm(RSP, 0xE8);
        e.pop64(R15);
        e.pop64(R14);
        e.pop64(R13);
        e.pop64(R12);
        e.pop64(RDI);
        e.pop64(RSI);
        e.pop64(RBP);
        e.pop64(RBX);
        e.ret();

        if (e.overflowed())
            return false;

        for (uint32_t i = 0; i < pairCount; ++i)
            prog.pairTargets[i] = e.ptrAt(pairOffsets[i]);
        for (uint32_t i = pairCount; i < kMaxJitPairs; ++i)
            prog.pairTargets[i] = e.ptrAt(epilogueOff);

        for (const PatchRef &p : jumpPatches)
            e.patchRel32(p.dispOffset, pairOffsets[p.targetPair]);

        FlushInstructionCache(GetCurrentProcess(), prog.codeMem, e.pos());

        if (codeSize <= 0x1000u)
        {
            std::memcpy(prog.codeSnapshot, vuCode, codeSize);
            prog.hasSnapshot = true;
        }
        prog.generation = generation;
        prog.codeSize = codeSize;
        prog.pairCount = pairCount;
        prog.epilogueOff = epilogueOff;
        prog.valid = true;
        if (codeSize == 0x4000u && std::getenv("MSAE_FPS_LOG") != nullptr)
        {
            uint32_t forceCnt = 0u;
            for (bool f : forceUpperFallback)
                if (f)
                    ++forceCnt;
            std::fprintf(stderr, "[vu1:jit] pairs=%u forceUp=%u fbUp=%u fbLo=%u\n",
                         pairCount, forceCnt, s_jitFbUp, s_jitFbLo);
            std::fflush(stderr);
        }
        return true;
    }
}

bool tryRunVu1Jit(Vu1JitContext &ctx,
                  const uint8_t *vuCode,
                  uint32_t codeSize,
                  uint64_t generation,
                  uint32_t maxCycles,
                  bool &programEnded)
{
    static const bool s_noJit = (std::getenv("MSAE_VU1_NO_JIT") != nullptr);
    if (s_noJit || !vuCode || (codeSize != 0x4000u && codeSize != 0x1000u) || ctx.dataSize < codeSize || maxCycles == 0u)
        return false;

    VU1State *state = ctx.state;
    if (!state || (state->pc & 7u) != 0u || state->branchPending || state->ebit || state->haltAfterDelaySlot)
        return false;

    const uint32_t pairMask = (codeSize / 8u) - 1u;
    CompiledVu1Program *progPtr = nullptr;
    if (codeSize == 0x1000u)
    {
        if (!g_compiledVu0.valid || g_compiledVu0.codeSize != codeSize)
        {
            if (!compileVu1Program(g_compiledVu0, vuCode, codeSize, generation, pairMask))
                return false;
        }
        else if (g_compiledVu0.generation != generation)
        {
            if (g_compiledVu0.hasSnapshot && std::memcmp(g_compiledVu0.codeSnapshot, vuCode, codeSize) == 0)
                g_compiledVu0.generation = generation;
            else if (!compileVu1Program(g_compiledVu0, vuCode, codeSize, generation, pairMask))
                return false;
        }
        progPtr = &g_compiledVu0;
    }
    else
    {
        CompiledVu1Program &last = g_vu1Cache[g_lastVu1Slot];
        if (last.valid && last.generation == generation && last.codeSize == codeSize)
        {
            progPtr = &last;
        }
        else
        {
            const uint64_t h = hashVuCode64(vuCode, codeSize);
            int hitIdx = -1;
            int victimIdx = 0;
            uint64_t minTick = UINT64_MAX;
            for (uint32_t i = 0u; i < kVu1CacheSlots; ++i)
            {
                CompiledVu1Program &slot = g_vu1Cache[i];
                if (slot.valid &&
                    slot.codeSize == codeSize &&
                    slot.codeHash == h &&
                    std::memcmp(slot.fullSnapshot, vuCode, codeSize) == 0)
                {
                    hitIdx = static_cast<int>(i);
                    break;
                }
                if (!slot.valid)
                {
                    victimIdx = static_cast<int>(i);
                    minTick = 0u;
                }
                else if (minTick != 0u && slot.lastUsedTick < minTick)
                {
                    minTick = slot.lastUsedTick;
                    victimIdx = static_cast<int>(i);
                }
            }
            if (hitIdx >= 0)
            {
                CompiledVu1Program &slot = g_vu1Cache[static_cast<size_t>(hitIdx)];
                slot.generation = generation;
                slot.lastUsedTick = ++g_vu1CacheTick;
                g_lastVu1Slot = static_cast<uint32_t>(hitIdx);
                progPtr = &slot;
            }
            else
            {
                CompiledVu1Program &slot = g_vu1Cache[static_cast<size_t>(victimIdx)];
                if (!compileVu1Program(slot, vuCode, codeSize, generation, pairMask))
                    return false;
                slot.codeHash = h;
                std::memcpy(slot.fullSnapshot, vuCode, codeSize);
                slot.lastUsedTick = ++g_vu1CacheTick;
                g_lastVu1Slot = static_cast<uint32_t>(victimIdx);
                progPtr = &slot;
            }
        }
    }
    CompiledVu1Program &prog = *progPtr;

    const uint32_t startPair = (state->pc >> 3u);
    if (startPair >= prog.pairCount || prog.fallbackPair[startPair])
        return false;

    using JitEntryFn = uint32_t (*)(Vu1JitContext *, uint32_t, uint64_t);
    auto entry = reinterpret_cast<JitEntryFn>(prog.codeMem);

    ctx.cyclesExecuted = maxCycles;
    const uint32_t res = entry(&ctx, startPair, static_cast<uint64_t>(maxCycles));
    const int64_t remaining = static_cast<int64_t>(ctx.cyclesExecuted);
    const int64_t used = static_cast<int64_t>(maxCycles) - remaining;
    ctx.cyclesExecuted = (used > 0) ? static_cast<uint64_t>(used) : 1ull;

    state->vf[0][0] = 0.0f;
    state->vf[0][1] = 0.0f;
    state->vf[0][2] = 0.0f;
    state->vf[0][3] = 1.0f;
    state->vi[0] = 0;

    if (res == 2u) // fallback requested from a stop-bit pair
    {
        programEnded = false;
        return false; // let caller run remaining cycles in C++ loop
    }

    programEnded = (res == 1u);
    return true;
}

#else

bool tryRunVu1Jit(Vu1JitContext &,
                  const uint8_t *,
                  uint32_t,
                  uint64_t,
                  uint32_t,
                  bool &)
{
    return false;
}

#endif
