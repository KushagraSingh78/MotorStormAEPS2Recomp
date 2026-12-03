// Based on Blackline Interactive implementation
#include "runtime/ps2_memory.h"
#include "ps2_tracy.h"
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#if defined(_M_X64) || defined(__x86_64__) || defined(_M_IX86) || defined(__i386__)
#include <emmintrin.h>
#endif

namespace msae_perf
{
    bool enabled();
    void recordVu1Nested(double ms);
}
void msaeVif1StatIrq(double ms);
bool msaeVif1StatOn();
void ps2Vif1WorkerSync(uint32_t tag); // ps2_memory.cpp (MSAE_ASYNC_VIF1)
bool ps2Vif1OnWorker();
bool ps2Vif1AsyncWorkerIrq(PS2Memory &mem);

enum VIFCmd : uint8_t
{
    VIF_NOP = 0x00,
    VIF_STCYCL = 0x01,
    VIF_OFFSET = 0x02,
    VIF_BASE = 0x03,
    VIF_ITOP = 0x04,
    VIF_STMOD = 0x05,
    VIF_MSKPATH3 = 0x06,
    VIF_MARK = 0x07,
    VIF_FLUSHE = 0x10,
    VIF_FLUSH = 0x11,
    VIF_FLUSHA = 0x13,
    VIF_MSCAL = 0x14,
    VIF_MSCALF = 0x15,
    VIF_MSCNT = 0x17,
    VIF_STMASK = 0x20,
    VIF_STROW = 0x30,
    VIF_STCOL = 0x31,
    VIF_MPG = 0x4A,
    VIF_DIRECT = 0x50,
    VIF_DIRECTHL = 0x51,
};

namespace
{
    constexpr uint8_t kGifFmtImage = 2u;

    uint32_t pendingGifImageQwc(const uint8_t *data, uint32_t sizeBytes)
    {
        if (!data || sizeBytes < 16u)
            return 0u;

        uint32_t offset = 0u;
        while (offset + 16u <= sizeBytes)
        {
            uint64_t tagLo = 0u;
            std::memcpy(&tagLo, data + offset, sizeof(tagLo));
            offset += 16u;

            const uint32_t nloop = static_cast<uint32_t>(tagLo & 0x7FFFu);
            const uint8_t flg = static_cast<uint8_t>((tagLo >> 58) & 0x3u);
            uint32_t nreg = static_cast<uint32_t>((tagLo >> 60) & 0xFu);
            if (nreg == 0u)
                nreg = 16u;

            uint64_t payloadBytes = 0u;
            if (flg == 0u) // PACKED
            {
                payloadBytes = static_cast<uint64_t>(nloop) * nreg * 16ull;
            }
            else if (flg == 1u) // REGLIST, padded to a quadword
            {
                payloadBytes = static_cast<uint64_t>(nloop) * nreg * 8ull;
                payloadBytes = (payloadBytes + 15ull) & ~15ull;
            }
            else if (flg == kGifFmtImage || flg == 3u) // FLG=3 ("disabled" in the GS manual) behaves exactly like IMAGE: NLOOP qwords of image data.
            {
                payloadBytes = static_cast<uint64_t>(nloop) * 16ull;
                const uint64_t availableBytes = sizeBytes - offset;
                if (payloadBytes > availableBytes)
                {
                    return static_cast<uint32_t>((payloadBytes - availableBytes) / 16ull);
                }
            }
            else
            {
                return 0u;
            }

            if (payloadBytes > static_cast<uint64_t>(sizeBytes - offset))
                return 0u;
            offset += static_cast<uint32_t>(payloadBytes);
        }

        return 0u;
    }
}

void PS2Memory::processVIF0Data(uint32_t srcPhys, uint32_t sizeBytes)
{
    if (sizeBytes == 0u || srcPhys >= PS2_RAM_SIZE)
        return;

    const uint64_t requestedEnd = static_cast<uint64_t>(srcPhys) + static_cast<uint64_t>(sizeBytes);
    if (requestedEnd > static_cast<uint64_t>(PS2_RAM_SIZE))
        sizeBytes = PS2_RAM_SIZE - srcPhys;

    processVIF0Data(m_rdram + srcPhys, sizeBytes);
}

void PS2Memory::processVIF0Data(const uint8_t *data, uint32_t sizeBytes)
{
    if (sizeBytes == 0u)
        return;

    PS2_TRACY_ZONE_N("VIF0_Process");
    uint32_t pos = 0;
    while (pos + 4 <= sizeBytes)
    {
        uint32_t cmd = 0u;
        std::memcpy(&cmd, data + pos, sizeof(cmd));
        pos += 4u;

        const uint8_t opcode = static_cast<uint8_t>((cmd >> 24) & 0x7Fu);
        const uint16_t imm = static_cast<uint16_t>(cmd & 0xFFFFu);
        const uint8_t num = static_cast<uint8_t>((cmd >> 16) & 0xFFu);
        const bool irq = (cmd & 0x80000000u) != 0u;

        vif0_regs.code = cmd;
        vif0_regs.num = num;
        if (irq)
            vif0_regs.stat |= (1u << 11);

        if (opcode == VIF_NOP)
        {
            continue;
        }
        else if (opcode == VIF_STCYCL)
        {
            vif0_regs.cycle = imm;
            continue;
        }
        else if (opcode == VIF_ITOP)
        {
            vif0_regs.itops = imm & 0x3FFu;
            continue;
        }
        else if (opcode == VIF_STMOD)
        {
            vif0_regs.mode = imm & 3u;
            continue;
        }
        else if (opcode == VIF_MARK)
        {
            vif0_regs.mark = imm;
            vif0_regs.stat |= (1u << 6);
            continue;
        }
        else if (opcode == VIF_FLUSHE || opcode == VIF_FLUSH || opcode == VIF_FLUSHA)
        {
            continue;
        }
        else if (opcode == VIF_STMASK)
        {
            if (pos + 4u > sizeBytes)
                break;
            std::memcpy(&vif0_regs.mask, data + pos, sizeof(vif0_regs.mask));
            pos += 4u;
            continue;
        }
        else if (opcode == VIF_STROW)
        {
            if (pos + 16u > sizeBytes)
                break;
            std::memcpy(vif0_regs.row, data + pos, 16u);
            pos += 16u;
            continue;
        }
        else if (opcode == VIF_STCOL)
        {
            if (pos + 16u > sizeBytes)
                break;
            std::memcpy(vif0_regs.col, data + pos, 16u);
            pos += 16u;
            continue;
        }
        else if (opcode == VIF_MPG)
        {
            const uint32_t destAddr = static_cast<uint32_t>(imm & 0x1FFu) * 8u;
            const uint32_t instructionCount = (num == 0u) ? 256u : static_cast<uint32_t>(num);
            const uint32_t mpgBytes = instructionCount * 8u;
            uint32_t copyBytes = 0u;
            if (m_vu0Code && destAddr < PS2_VU0_CODE_SIZE && mpgBytes > 0u)
            {
                copyBytes = mpgBytes;
                if (destAddr + copyBytes > PS2_VU0_CODE_SIZE)
                    copyBytes = PS2_VU0_CODE_SIZE - destAddr;
                if (pos + copyBytes <= sizeBytes)
                {
                    std::memcpy(m_vu0Code + destAddr, data + pos, copyBytes);
                    markVU0CodeModified();
                }
            }

            pos += mpgBytes;
            if (pos > sizeBytes)
                break;
            continue;
        }
        else if ((opcode & 0x60u) == 0x60u)
        {
            const uint8_t vn = static_cast<uint8_t>((opcode >> 2) & 0x3u);
            const uint8_t vl = static_cast<uint8_t>(opcode & 0x3u);
            const int components = static_cast<int>(vn) + 1;
            int bitsPerComponent = 32;
            switch (vl)
            {
            case 0:
                bitsPerComponent = 32;
                break;
            case 1:
                bitsPerComponent = 16;
                break;
            case 2:
                bitsPerComponent = 8;
                break;
            case 3:
                bitsPerComponent = (vn == 3u) ? 4 : 16;
                break;
            default:
                break;
            }
            const int bitsPerVector = (vl == 3u && vn == 3u) ? 16 : (components * bitsPerComponent);
            uint32_t bytesPerVector = static_cast<uint32_t>((bitsPerVector + 7) / 8);
            const uint32_t writeVectorCount = (num == 0u) ? 256u : static_cast<uint32_t>(num);
            uint32_t cl = vif0_regs.cycle & 0xFFu;
            uint32_t wl = (vif0_regs.cycle >> 8) & 0xFFu;
            if (cl == 0u)
                cl = 1u;
            if (wl == 0u)
                wl = 1u;
            uint32_t sourceVectorCount = writeVectorCount;
            if (cl < wl)
            {
                const uint32_t fullBlocks = writeVectorCount / wl;
                uint32_t remainder = writeVectorCount % wl;
                if (remainder > cl)
                    remainder = cl;
                sourceVectorCount = fullBlocks * cl + remainder;
            }
            uint32_t totalBytes = sourceVectorCount * bytesPerVector;
            totalBytes = (totalBytes + 3u) & ~3u;

            if (m_vu0Data && pos + totalBytes <= sizeBytes && vl == 0u)
            {
                uint32_t vuAddr = static_cast<uint32_t>(imm & 0x3FFu);
                if ((imm & 0x8000u) != 0u)
                    vuAddr = (vuAddr + (vif0_regs.tops & 0x3FFu)) & 0x3FFu;
                const uint8_t *srcBase = data + pos;
                uint32_t srcIndex = 0u;
                for (uint32_t writeIndex = 0; writeIndex < writeVectorCount; ++writeIndex)
                {
                    const uint32_t cyclePos = writeIndex % wl;
                    const bool sourceAvailable = (cl >= wl) || (cyclePos < cl);
                    uint32_t destVec = (cl >= wl) ? ((vuAddr + (writeIndex / wl) * cl + cyclePos) & 0x3FFu)
                                                  : ((vuAddr + writeIndex) & 0x3FFu);
                    const uint32_t destOff = destVec * 16u;
                    if (destOff + 16u > PS2_VU0_DATA_SIZE)
                    {
                        if (sourceAvailable && srcIndex < sourceVectorCount)
                            ++srcIndex;
                        continue;
                    }
                    if (!sourceAvailable || srcIndex >= sourceVectorCount)
                        continue;
                    const uint8_t *srcVec = srcBase + srcIndex * bytesPerVector;
                    ++srcIndex;
                    uint32_t lanes[4] = {0u, 0u, 0u, 0u};
                    std::memcpy(lanes, m_vu0Data + destOff, sizeof(lanes));
                    const uint32_t limit = (components > 4) ? 4u : static_cast<uint32_t>(components);
                    for (uint32_t c = 0; c < limit; ++c)
                    {
                        uint32_t scalar = 0u;
                        std::memcpy(&scalar, srcVec + c * 4u, sizeof(scalar));
                        lanes[c] = scalar;
                    }
                    _mm_storeu_si128(reinterpret_cast<__m128i *>(m_vu0Data + destOff), _mm_loadu_si128(reinterpret_cast<const __m128i *>(lanes)));
                }
            }
            pos += totalBytes;
            if (pos > sizeBytes)
                break;
            continue;
        }
        else
        {
            break;
        }
    }
}

void PS2Memory::processVIF1Data(uint32_t srcPhys, uint32_t sizeBytes)
{
    if (sizeBytes == 0u || srcPhys >= PS2_RAM_SIZE)
        return;

    const uint64_t requestedEnd = static_cast<uint64_t>(srcPhys) + static_cast<uint64_t>(sizeBytes);
    if (requestedEnd > static_cast<uint64_t>(PS2_RAM_SIZE))
        sizeBytes = PS2_RAM_SIZE - srcPhys;

    processVIF1Data(m_rdram + srcPhys, sizeBytes);
}

void PS2Memory::processVIF1Data(const uint8_t *data, uint32_t sizeBytes)
{
    ps2Vif1WorkerSync(0x10005000u);
    if (sizeBytes == 0u)
        return;

    PS2_TRACY_ZONE_N("VIF1_Process");
    uint32_t pos = 0;

    while (pos + 4 <= sizeBytes)
    {
        if (m_vif1PendingPath2ImageQwc != 0u)
        {
            const uint32_t availableQw = (sizeBytes - pos) / 16u;
            if (availableQw == 0u)
            {
                break;
            }

            const uint32_t chunkQw = std::min<uint32_t>({m_vif1PendingPath2ImageQwc, availableQw, 0x7FFFu});
            thread_local std::vector<uint8_t> s_path2ImageScratch;
            s_path2ImageScratch.resize(16u + static_cast<size_t>(chunkQw) * 16u);
            const uint64_t imageTag =
                static_cast<uint64_t>(chunkQw & 0x7FFFu) |
                ((m_vif1PendingPath2ImageQwc == chunkQw) ? (1ull << 15) : 0ull) |
                (static_cast<uint64_t>(kGifFmtImage) << 58);
            std::memcpy(s_path2ImageScratch.data(), &imageTag, sizeof(imageTag));
            std::memset(s_path2ImageScratch.data() + 8u, 0, 8u);
            std::memcpy(s_path2ImageScratch.data() + 16u, data + pos, static_cast<size_t>(chunkQw) * 16u);
            submitGifPacket(GifPathId::Path2, s_path2ImageScratch.data(), static_cast<uint32_t>(s_path2ImageScratch.size()), true, m_vif1PendingPath2DirectHl);

            pos += chunkQw * 16u;
            m_vif1PendingPath2ImageQwc -= chunkQw;
            if (m_vif1PendingPath2ImageQwc == 0u)
            {
                m_vif1PendingPath2DirectHl = false;
            }
            continue;
        }

        uint32_t cmd;
        memcpy(&cmd, data + pos, 4);
        pos += 4;

        uint8_t opcode = (cmd >> 24) & 0x7F;
        uint16_t imm = cmd & 0xFFFF;
        uint8_t num = (cmd >> 16) & 0xFF;
        const bool irq = (cmd & 0x80000000u) != 0u;

        // Track most-recent command for VIFn_CODE emulation.
        vif1_regs.code = cmd;
        vif1_regs.num = num;
        if (irq)
            vif1_regs.stat |= (1u << 11); // INT

        struct Vif1IrqGuard
        {
            bool active;
            PS2Memory *mem;
            ~Vif1IrqGuard()
            {
                if (active && ps2Vif1OnWorker())
                {
                    // Guest code cannot run off the EE thread: use the native handler.
                    ps2Vif1AsyncWorkerIrq(*mem);
                }
                else if (active && mem->m_vif1IrqCallback)
                {
                    if (msaeVif1StatOn())
                    {
                        const auto t0 = std::chrono::steady_clock::now();
                        mem->m_vif1IrqCallback();
                        msaeVif1StatIrq(std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count());
                    }
                    else
                        mem->m_vif1IrqCallback();
                }
            }
        } vif1IrqGuard{irq, this};

        if (opcode == VIF_NOP)
        {
            continue;
        }
        else if (opcode == VIF_STCYCL)
        {
            vif1_regs.cycle = imm;
            continue;
        }
        else if (opcode == VIF_OFFSET)
        {
            // VIF double-buffer setup. OFFSET clears DBF and resets TOPS to BASE.
            // Do not rewrite BASE from the previous TOPS value.
            vif1_regs.ofst = imm & 0x3FFu;
            vif1_regs.tops = vif1_regs.base & 0x3FFu;
            vif1_regs.stat &= ~(1u << 7); // clear DBF
            continue;
        }
        else if (opcode == VIF_BASE)
        {
            // BASE only updates the base register. TOPS changes on OFFSET/MSCAL.
            vif1_regs.base = imm & 0x3FFu;
            continue;
        }
        else if (opcode == VIF_ITOP)
        {
            // ITOP VIFcode writes pending ITOPS; VU XITOP observes it after MSCAL/MSCNT.
            vif1_regs.itops = imm & 0x3FFu;
            continue;
        }
        else if (opcode == VIF_STMOD)
        {
            vif1_regs.mode = imm & 3u;
            continue;
        }
        else if (opcode == VIF_MSKPATH3)
        {
            // VIF command docs: MSKPATH3 uses IMMEDIATE bit 15.
            const bool wasMasked = m_path3Masked;
            m_path3Masked = (imm & 0x8000u) != 0u;
            if (wasMasked && !m_path3Masked)
                flushMaskedPath3Packets();
            continue;
        }
        else if (opcode == VIF_MARK)
        {
            vif1_regs.mark = imm;
            vif1_regs.stat |= (1u << 6); // MRK
            continue;
        }
        else if (opcode == VIF_FLUSHE || opcode == VIF_FLUSH || opcode == VIF_FLUSHA)
        {
            continue;
        }
        else if (opcode == VIF_MSCAL || opcode == VIF_MSCALF)
        {
            uint32_t startPC = (uint32_t)imm * 8u;

            const uint32_t runTop = vif1_regs.tops & 0x3FFu;
            const uint32_t runItop = vif1_regs.itops & 0x3FFu;
            vif1_regs.top = runTop;
            vif1_regs.itop = runItop;

            const bool dbf = (vif1_regs.stat & (1u << 7)) != 0u;
            if (dbf)
                vif1_regs.tops = vif1_regs.base & 0x3FFu;
            else
                vif1_regs.tops = (vif1_regs.base + vif1_regs.ofst) & 0x3FFu;
            vif1_regs.stat ^= (1u << 7); // toggle DBF

            if (m_vu1MscalCallback)
            {
                const bool perfOn = msae_perf::enabled();
                const auto vu1Start = perfOn ? std::chrono::steady_clock::now()
                                             : std::chrono::steady_clock::time_point{};
                m_vu1MscalCallback(startPC, runTop, runItop);
                if (perfOn)
                {
                    msae_perf::recordVu1Nested(std::chrono::duration<double, std::milli>(
                                        std::chrono::steady_clock::now() - vu1Start).count());
                }
            }
            continue;
        }
        else if (opcode == VIF_MSCNT)
        {
            const uint32_t runTop = vif1_regs.tops & 0x3FFu;
            const uint32_t runItop = vif1_regs.itops & 0x3FFu;
            vif1_regs.top = runTop;
            vif1_regs.itop = runItop;

            const bool dbf = (vif1_regs.stat & (1u << 7)) != 0u;
            if (dbf)
                vif1_regs.tops = vif1_regs.base & 0x3FFu;
            else
                vif1_regs.tops = (vif1_regs.base + vif1_regs.ofst) & 0x3FFu;
            vif1_regs.stat ^= (1u << 7); // toggle DBF

            if (m_vu1MscntCallback)
            {
                const bool perfOn = msae_perf::enabled();
                const auto vu1Start = perfOn ? std::chrono::steady_clock::now()
                                             : std::chrono::steady_clock::time_point{};
                m_vu1MscntCallback(runTop, runItop);
                if (perfOn)
                {
                    msae_perf::recordVu1Nested(std::chrono::duration<double, std::milli>(
                                                   std::chrono::steady_clock::now() - vu1Start)
                                                   .count());
                }
            }
            continue;
        }
        else if (opcode == VIF_STMASK)
        {
            if (pos + 4 > sizeBytes)
                break;
            uint32_t maskValue = 0;
            std::memcpy(&maskValue, data + pos, sizeof(maskValue));
            vif1_regs.mask = maskValue;
            pos += 4;
            continue;
        }
        else if (opcode == VIF_STROW)
        {
            if (pos + 16 > sizeBytes)
                break;
            std::memcpy(vif1_regs.row, data + pos, 16);
            pos += 16;
            continue;
        }
        else if (opcode == VIF_STCOL)
        {
            if (pos + 16 > sizeBytes)
                break;
            std::memcpy(vif1_regs.col, data + pos, 16);
            pos += 16;
            continue;
        }
        else if (opcode == VIF_MPG)
        {
            uint32_t destAddr = (uint32_t)imm * 8u;
            const uint32_t instructionCount = (num == 0u) ? 256u : static_cast<uint32_t>(num);
            const uint32_t mpgBytes = instructionCount * 8u;
            uint32_t copyBytes = mpgBytes;
            if (destAddr < PS2_VU1_CODE_SIZE && destAddr + copyBytes > PS2_VU1_CODE_SIZE)
                copyBytes = PS2_VU1_CODE_SIZE - destAddr;
            else if (destAddr >= PS2_VU1_CODE_SIZE)
                copyBytes = 0u;
            const bool truncated = (pos + copyBytes > sizeBytes);

            if (m_vu1Code && copyBytes > 0u && !truncated)
            {
                std::memcpy(m_vu1Code + destAddr, data + pos, copyBytes);
                markVU1CodeModified();
            }
            pos += mpgBytes;
            if (pos > sizeBytes)
                break;
            continue;
        }
        else if (opcode == VIF_DIRECT || opcode == VIF_DIRECTHL)
        {
            uint32_t qwCount = imm;
            if (qwCount == 0)
                qwCount = 65536;
            const uint32_t availableQw = (sizeBytes - pos) / 16u;
            const bool truncated = qwCount > availableQw;
            if (truncated)
            {
                static const bool s_perfLog = (std::getenv("MSAE_FPS_LOG") != nullptr);
                static int s_directTruncLogs = 0;
                if (s_perfLog && s_directTruncLogs < 20)
                {
                    ++s_directTruncLogs;
                    std::fprintf(stderr, "[vif1:direct_trunc] imm=%u avail=%u pos=0x%x sz=0x%x\n",
                                 imm, availableQw, pos, sizeBytes);
                }
            }
            if (qwCount > availableQw)
                qwCount = availableQw;

            static const bool s_vifLog = std::getenv("MSAE_DMA_LOG") != nullptr;
            static int s_vifDirectLogCount = 0;
            if (s_vifLog && s_vifDirectLogCount < 128)
            {
                ++s_vifDirectLogCount;
                uint64_t tagLo = 0, tagHi = 0;
                if (qwCount > 0)
                {
                    std::memcpy(&tagLo, data + pos, 8);
                    std::memcpy(&tagHi, data + pos + 8, 8);
                }
                std::cerr << "[vif1] " << (opcode == VIF_DIRECTHL ? "DIRECTHL" : "DIRECT")
                          << " imm=" << imm << " avail=" << availableQw
                          << " trunc=" << truncated
                          << " pos=" << pos << " sz=" << sizeBytes
                          << " tagLo=0x" << std::hex << tagLo
                          << " tagHi=0x" << tagHi << std::dec << std::endl;
            }

            if (qwCount > 0)
            {
                const bool directHl = (opcode == VIF_DIRECTHL);
                const uint32_t firstBytes = qwCount * 16u;
                const uint32_t pendingImageQw = pendingGifImageQwc(data + pos, firstBytes);

                if (!irq && !truncated && pendingImageQw == 0u && !s_vifLog)
                {
                    constexpr uint32_t kMaxBatchedPath2Bytes = 262144u;
                    thread_local std::vector<uint8_t> s_path2DirectBatch;
                    bool merged = false;
                    uint32_t mergedEndPos = pos + firstBytes;
                    uint32_t scanPos = mergedEndPos;

                    while (scanPos + 4u <= sizeBytes)
                    {
                        uint32_t nextCmd = 0u;
                        std::memcpy(&nextCmd, data + scanPos, 4u);
                        const uint8_t nextOp = (nextCmd >> 24) & 0x7Fu;
                        const bool nextIrq = (nextCmd & 0x80000000u) != 0u;
                        if (nextOp == VIF_NOP && !nextIrq)
                        {
                            scanPos += 4u;
                            continue;
                        }
                        if (nextOp != opcode || nextIrq)
                            break;

                        const uint16_t nextImm = static_cast<uint16_t>(nextCmd & 0xFFFFu);
                        const uint32_t nextQw = (nextImm == 0u) ? 65536u : static_cast<uint32_t>(nextImm);
                        const uint64_t nextBytes64 = static_cast<uint64_t>(nextQw) * 16ull;
                        const uint32_t payloadStart = scanPos + 4u;
                        if (nextQw == 0u || nextBytes64 > static_cast<uint64_t>(sizeBytes - payloadStart))
                            break;

                        const uint32_t nextBytes = static_cast<uint32_t>(nextBytes64);
                        const uint32_t currentBatchBytes = merged ? static_cast<uint32_t>(s_path2DirectBatch.size()) : firstBytes;
                        if (currentBatchBytes + nextBytes > kMaxBatchedPath2Bytes)
                            break;
                        if (pendingGifImageQwc(data + payloadStart, nextBytes) != 0u)
                            break;

                        if (!merged)
                        {
                            s_path2DirectBatch.clear();
                            s_path2DirectBatch.insert(s_path2DirectBatch.end(), data + pos, data + pos + firstBytes);
                            merged = true;
                        }
                        s_path2DirectBatch.insert(s_path2DirectBatch.end(), data + payloadStart, data + payloadStart + nextBytes);
                        vif1_regs.code = nextCmd;
                        vif1_regs.num = static_cast<uint8_t>((nextCmd >> 16) & 0xFFu);
                        scanPos = payloadStart + nextBytes;
                        mergedEndPos = scanPos;
                    }

                    if (merged)
                    {
                        submitGifPacket(GifPathId::Path2, s_path2DirectBatch.data(),
                                        static_cast<uint32_t>(s_path2DirectBatch.size()), true, directHl);
                        pos = mergedEndPos;
                        continue;
                    }
                }

                submitGifPacket(GifPathId::Path2, data + pos, firstBytes, true, directHl);
                if (pendingImageQw != 0u)
                {
                    m_vif1PendingPath2ImageQwc = pendingImageQw;
                    m_vif1PendingPath2DirectHl = directHl;
                }
            }

            pos += qwCount * 16;
            if (truncated)
            {
                pos = sizeBytes;
                break;
            }
            continue;
        }
        else if ((opcode & 0x60) == 0x60)
        {
            uint8_t vn = (opcode >> 2) & 0x3;
            uint8_t vl = opcode & 0x3;
            const bool maskEnable = (opcode & 0x10u) != 0u;
            int components = vn + 1;
            int bitsPerComponent = 32;
            switch (vl)
            {
            case 0:
                bitsPerComponent = 32;
                break;
            case 1:
                bitsPerComponent = 16;
                break;
            case 2:
                bitsPerComponent = 8;
                break;
            case 3:
                bitsPerComponent = (vn == 3) ? 4 : 16;
                break;
            default:
                break;
            }
            int bitsPerVector = (vl == 3 && vn == 3) ? 16 : (components * bitsPerComponent);
            uint32_t bytesPerVector = (bitsPerVector + 7) / 8;
            // UNPACK semantics: NUM is 8-bit and NUM==0 means 256 vectors (writes).
            const uint32_t writeVectorCount = (num == 0u) ? 256u : static_cast<uint32_t>(num);

            // STCYCL controls write cycles for UNPACK.
            uint32_t cl = vif1_regs.cycle & 0xFFu;
            uint32_t wl = (vif1_regs.cycle >> 8) & 0xFFu;
            if (cl == 0u)
                cl = 1u;
            if (wl == 0u)
                wl = 1u;

            uint32_t sourceVectorCount = writeVectorCount;
            if (cl < wl)
            {
                const uint32_t fullBlocks = writeVectorCount / wl;
                uint32_t remainder = writeVectorCount % wl;
                if (remainder > cl)
                    remainder = cl;
                sourceVectorCount = fullBlocks * cl + remainder;
            }

            uint32_t totalBytes = sourceVectorCount * bytesPerVector;
            totalBytes = (totalBytes + 3) & ~3u;

            uint32_t vuAddr = (uint32_t)imm & 0x3FFu;
            if ((imm & 0x8000u) != 0u)
                vuAddr = (vuAddr + (vif1_regs.tops & 0x3FFu)) & 0x3FFu;

            const bool zeroExtend = (imm & 0x4000u) != 0u;

            if (pos + totalBytes > sizeBytes)
            {
                static const bool s_perfLog = (std::getenv("MSAE_FPS_LOG") != nullptr);
                static int s_unpackTruncLogs = 0;
                if (s_perfLog && s_unpackTruncLogs < 20)
                {
                    ++s_unpackTruncLogs;
                    std::fprintf(stderr, "[vif1:unpack_trunc] op=0x%02x num=%u imm=0x%04x totalBytes=0x%x pos=0x%x sz=0x%x\n",
                                 opcode, num, imm, totalBytes, pos, sizeBytes);
                }
            }

            if (m_vu1Data && totalBytes > 0 && pos + totalBytes <= sizeBytes)
            {
                const uint8_t *srcBase = data + pos;
                const bool effectiveMask = maskEnable && (vif1_regs.mask != 0u);
                const uint32_t vmode = vif1_regs.mode & 3u;
                const bool isFastUnpack = !effectiveMask && (vmode == 0u || vmode == 1u || vmode == 3u) && cl >= wl && vl <= 2u && components >= 2;
                if (msae_perf::enabled())
                {
                    static uint64_t s_vifFastUnpack = 0u;
                    static uint64_t s_vifSlowUnpack = 0u;
                    static uint64_t s_vifVl0 = 0u;
                    static uint64_t s_vifVl1 = 0u;
                    static uint64_t s_vifVl2 = 0u;
                    static auto s_vifLastPrint = std::chrono::steady_clock::now();
                    if (isFastUnpack)
                        ++s_vifFastUnpack;
                    else
                        ++s_vifSlowUnpack;
                    if (vl == 0u)
                        ++s_vifVl0;
                    else if (vl == 1u)
                        ++s_vifVl1;
                    else if (vl == 2u)
                        ++s_vifVl2;
                    if (((s_vifFastUnpack + s_vifSlowUnpack) & 0x3FFu) == 0u)
                    {
                        const auto now = std::chrono::steady_clock::now();
                        if (std::chrono::duration<double>(now - s_vifLastPrint).count() >= 4.0)
                        {
                            std::fprintf(stderr, "[vif1:unpack] fast=%llu slow=%llu vl=(%llu,%llu,%llu)\n",
                                         static_cast<unsigned long long>(s_vifFastUnpack),
                                         static_cast<unsigned long long>(s_vifSlowUnpack),
                                         static_cast<unsigned long long>(s_vifVl0),
                                         static_cast<unsigned long long>(s_vifVl1),
                                         static_cast<unsigned long long>(s_vifVl2));
                            std::fflush(stderr);
                            s_vifFastUnpack = 0u;
                            s_vifSlowUnpack = 0u;
                            s_vifVl0 = 0u;
                            s_vifVl1 = 0u;
                            s_vifVl2 = 0u;
                            s_vifLastPrint = now;
                        }
                    }
                }
                if (isFastUnpack)
                {
                    const bool addRow = (vmode == 1u);
                    const uint32_t strideSkip = cl - wl;
                    uint32_t destVec = vuAddr;
                    uint32_t cPos = 0u;
                    if (vl == 0u)
                    {
                        if (!addRow && cl == wl && (vuAddr + writeVectorCount <= 1024u))
                        {
                            uint8_t *dstPtr = m_vu1Data + vuAddr * 16u;
                            switch (components)
                            {
                            case 4:
                                std::memcpy(dstPtr, srcBase, static_cast<size_t>(writeVectorCount) * 16u);
                                break;
                            case 3:
                                for (uint32_t i = 0; i < writeVectorCount; ++i)
                                    std::memcpy(dstPtr + i * 16u, srcBase + i * 12u, 12u);
                                break;
                            case 2:
                                for (uint32_t i = 0; i < writeVectorCount; ++i)
                                    std::memcpy(dstPtr + i * 16u, srcBase + i * 8u, 8u);
                                break;
                            default:
                                for (uint32_t i = 0; i < writeVectorCount; ++i)
                                    std::memcpy(dstPtr + i * 16u, srcBase + i * 4u, 4u);
                                break;
                            }
                        }
                        else if (!addRow && components == 4 && wl == 1u)
                        {
                            for (uint32_t i = 0; i < writeVectorCount; ++i)
                            {
                                std::memcpy(m_vu1Data + destVec * 16u, srcBase + i * 16u, 16u);
                                destVec = (destVec + cl) & 0x3FFu;
                            }
                        }
                        else
                        {
                            const uint32_t copyBytes = static_cast<uint32_t>(components) * 4u;
                            for (uint32_t i = 0; i < writeVectorCount; ++i)
                            {
                                const uint32_t destOff = destVec * 16u;
                                if (!addRow)
                                {
                                    std::memcpy(m_vu1Data + destOff, srcBase + i * bytesPerVector, copyBytes);
                                }
                                else
                                {
                                    uint32_t tmp[4];
                                    std::memcpy(tmp, m_vu1Data + destOff, 16u);
                                    std::memcpy(tmp, srcBase + i * bytesPerVector, copyBytes);
                                    tmp[0] += vif1_regs.row[0];
                                    tmp[1] += vif1_regs.row[1];
                                    tmp[2] += vif1_regs.row[2];
                                    tmp[3] += vif1_regs.row[3];
                                    std::memcpy(m_vu1Data + destOff, tmp, 16u);
                                }
                                if (++cPos >= wl)
                                {
                                    cPos = 0u;
                                    destVec = (destVec + 1u + strideSkip) & 0x3FFu;
                                }
                                else
                                {
                                    destVec = (destVec + 1u) & 0x3FFu;
                                }
                            }
                        }
                    }
                    else if (vl == 1u)
                    {
                        if (!addRow && components == 4 && (cl == wl || wl == 1u))
                        {
#if defined(_M_X64) || defined(__x86_64__) || defined(_M_IX86) || defined(__i386__)
                            const __m128i zero = _mm_setzero_si128();
                            if (cl == wl && (vuAddr + writeVectorCount <= 1024u))
                            {
                                uint8_t *dstPtr = m_vu1Data + vuAddr * 16u;
                                uint32_t i = 0u;
                                if (zeroExtend)
                                {
                                    for (; i + 2u <= writeVectorCount; i += 2u)
                                    {
                                        const __m128i v = _mm_loadu_si128(reinterpret_cast<const __m128i *>(srcBase + i * 8u));
                                        _mm_storeu_si128(reinterpret_cast<__m128i *>(dstPtr + i * 16u), _mm_unpacklo_epi16(v, zero));
                                        _mm_storeu_si128(reinterpret_cast<__m128i *>(dstPtr + (i + 1u) * 16u), _mm_unpackhi_epi16(v, zero));
                                    }
                                    if (i < writeVectorCount)
                                    {
                                        const __m128i v = _mm_loadl_epi64(reinterpret_cast<const __m128i *>(srcBase + i * 8u));
                                        _mm_storeu_si128(reinterpret_cast<__m128i *>(dstPtr + i * 16u), _mm_unpacklo_epi16(v, zero));
                                    }
                                }
                                else
                                {
                                    for (; i + 2u <= writeVectorCount; i += 2u)
                                    {
                                        const __m128i v = _mm_loadu_si128(reinterpret_cast<const __m128i *>(srcBase + i * 8u));
                                        _mm_storeu_si128(reinterpret_cast<__m128i *>(dstPtr + i * 16u), _mm_srai_epi32(_mm_unpacklo_epi16(zero, v), 16));
                                        _mm_storeu_si128(reinterpret_cast<__m128i *>(dstPtr + (i + 1u) * 16u), _mm_srai_epi32(_mm_unpackhi_epi16(zero, v), 16));
                                    }
                                    if (i < writeVectorCount)
                                    {
                                        const __m128i v = _mm_loadl_epi64(reinterpret_cast<const __m128i *>(srcBase + i * 8u));
                                        _mm_storeu_si128(reinterpret_cast<__m128i *>(dstPtr + i * 16u), _mm_srai_epi32(_mm_unpacklo_epi16(zero, v), 16));
                                    }
                                }
                            }
                            else
                            {
                                const uint32_t step = (cl == wl) ? 1u : cl;
                                if (zeroExtend)
                                {
                                    for (uint32_t i = 0; i < writeVectorCount; ++i)
                                    {
                                        const __m128i v = _mm_loadl_epi64(reinterpret_cast<const __m128i *>(srcBase + i * 8u));
                                        _mm_storeu_si128(reinterpret_cast<__m128i *>(m_vu1Data + destVec * 16u), _mm_unpacklo_epi16(v, zero));
                                        destVec = (destVec + step) & 0x3FFu;
                                    }
                                }
                                else
                                {
                                    for (uint32_t i = 0; i < writeVectorCount; ++i)
                                    {
                                        const __m128i v = _mm_loadl_epi64(reinterpret_cast<const __m128i *>(srcBase + i * 8u));
                                        _mm_storeu_si128(reinterpret_cast<__m128i *>(m_vu1Data + destVec * 16u), _mm_srai_epi32(_mm_unpacklo_epi16(zero, v), 16));
                                        destVec = (destVec + step) & 0x3FFu;
                                    }
                                }
                            }
#else
                            const uint32_t step = (cl == wl) ? 1u : cl;
                            for (uint32_t i = 0; i < writeVectorCount; ++i)
                            {
                                const uint8_t *srcVec = srcBase + i * 8u;
                                uint32_t tmp[4];
                                for (int c = 0; c < 4; ++c)
                                {
                                    uint16_t raw = 0;
                                    std::memcpy(&raw, srcVec + c * 2, sizeof(raw));
                                    tmp[c] = zeroExtend ? static_cast<uint32_t>(raw) : static_cast<uint32_t>(static_cast<int32_t>(static_cast<int16_t>(raw)));
                                }
                                std::memcpy(m_vu1Data + destVec * 16u, tmp, 16u);
                                destVec = (destVec + step) & 0x3FFu;
                            }
#endif
                        }
                        else if (!addRow && components == 2 && (cl == wl || wl == 1u))
                        {
#if defined(_M_X64) || defined(__x86_64__) || defined(_M_IX86) || defined(__i386__)
                            const __m128i zero = _mm_setzero_si128();
                            if (cl == wl && (vuAddr + writeVectorCount <= 1024u))
                            {
                                uint8_t *dstPtr = m_vu1Data + vuAddr * 16u;
                                uint32_t i = 0u;
                                if (zeroExtend)
                                {
                                    for (; i + 4u <= writeVectorCount; i += 4u)
                                    {
                                        const __m128i v = _mm_loadu_si128(reinterpret_cast<const __m128i *>(srcBase + i * 4u));
                                        const __m128i lo = _mm_unpacklo_epi16(v, zero);
                                        const __m128i hi = _mm_unpackhi_epi16(v, zero);
                                        _mm_storel_epi64(reinterpret_cast<__m128i *>(dstPtr + i * 16u), lo);
                                        _mm_storeh_pd(reinterpret_cast<double *>(dstPtr + (i + 1u) * 16u), _mm_castsi128_pd(lo));
                                        _mm_storel_epi64(reinterpret_cast<__m128i *>(dstPtr + (i + 2u) * 16u), hi);
                                        _mm_storeh_pd(reinterpret_cast<double *>(dstPtr + (i + 3u) * 16u), _mm_castsi128_pd(hi));
                                    }
                                    for (; i < writeVectorCount; ++i)
                                    {
                                        uint32_t raw4 = 0u;
                                        std::memcpy(&raw4, srcBase + i * 4u, 4u);
                                        const __m128i v = _mm_cvtsi32_si128(static_cast<int>(raw4));
                                        _mm_storel_epi64(reinterpret_cast<__m128i *>(dstPtr + i * 16u), _mm_unpacklo_epi16(v, zero));
                                    }
                                }
                                else
                                {
                                    for (; i + 4u <= writeVectorCount; i += 4u)
                                    {
                                        const __m128i v = _mm_loadu_si128(reinterpret_cast<const __m128i *>(srcBase + i * 4u));
                                        const __m128i lo = _mm_srai_epi32(_mm_unpacklo_epi16(zero, v), 16);
                                        const __m128i hi = _mm_srai_epi32(_mm_unpackhi_epi16(zero, v), 16);
                                        _mm_storel_epi64(reinterpret_cast<__m128i *>(dstPtr + i * 16u), lo);
                                        _mm_storeh_pd(reinterpret_cast<double *>(dstPtr + (i + 1u) * 16u), _mm_castsi128_pd(lo));
                                        _mm_storel_epi64(reinterpret_cast<__m128i *>(dstPtr + (i + 2u) * 16u), hi);
                                        _mm_storeh_pd(reinterpret_cast<double *>(dstPtr + (i + 3u) * 16u), _mm_castsi128_pd(hi));
                                    }
                                    for (; i < writeVectorCount; ++i)
                                    {
                                        uint32_t raw4 = 0u;
                                        std::memcpy(&raw4, srcBase + i * 4u, 4u);
                                        const __m128i v = _mm_cvtsi32_si128(static_cast<int>(raw4));
                                        _mm_storel_epi64(reinterpret_cast<__m128i *>(dstPtr + i * 16u), _mm_srai_epi32(_mm_unpacklo_epi16(zero, v), 16));
                                    }
                                }
                            }
                            else
                            {
                                const uint32_t step = (cl == wl) ? 1u : cl;
                                if (zeroExtend)
                                {
                                    for (uint32_t i = 0; i < writeVectorCount; ++i)
                                    {
                                        uint32_t raw4 = 0u;
                                        std::memcpy(&raw4, srcBase + i * 4u, 4u);
                                        const __m128i v = _mm_cvtsi32_si128(static_cast<int>(raw4));
                                        _mm_storel_epi64(reinterpret_cast<__m128i *>(m_vu1Data + destVec * 16u), _mm_unpacklo_epi16(v, zero));
                                        destVec = (destVec + step) & 0x3FFu;
                                    }
                                }
                                else
                                {
                                    for (uint32_t i = 0; i < writeVectorCount; ++i)
                                    {
                                        uint32_t raw4 = 0u;
                                        std::memcpy(&raw4, srcBase + i * 4u, 4u);
                                        const __m128i v = _mm_cvtsi32_si128(static_cast<int>(raw4));
                                        _mm_storel_epi64(reinterpret_cast<__m128i *>(m_vu1Data + destVec * 16u), _mm_srai_epi32(_mm_unpacklo_epi16(zero, v), 16));
                                        destVec = (destVec + step) & 0x3FFu;
                                    }
                                }
                            }
#else
                            const uint32_t step = (cl == wl) ? 1u : cl;
                            for (uint32_t i = 0; i < writeVectorCount; ++i)
                            {
                                const uint8_t *srcVec = srcBase + i * 4u;
                                uint32_t tmp[2];
                                for (int c = 0; c < 2; ++c)
                                {
                                    uint16_t raw = 0;
                                    std::memcpy(&raw, srcVec + c * 2, sizeof(raw));
                                    tmp[c] = zeroExtend ? static_cast<uint32_t>(raw) : static_cast<uint32_t>(static_cast<int32_t>(static_cast<int16_t>(raw)));
                                }
                                std::memcpy(m_vu1Data + destVec * 16u, tmp, 8u);
                                destVec = (destVec + step) & 0x3FFu;
                            }
#endif
                        }
                        else
                        {
                            for (uint32_t i = 0; i < writeVectorCount; ++i)
                            {
                                const uint32_t destOff = destVec * 16u;
                                const uint8_t *srcVec = srcBase + i * bytesPerVector;
                                uint32_t tmp[4];
                                if (addRow && components < 4)
                                    std::memcpy(tmp, m_vu1Data + destOff, 16u);
                                for (int c = 0; c < components; ++c)
                                {
                                    uint16_t raw = 0;
                                    std::memcpy(&raw, srcVec + c * 2, sizeof(raw));
                                    tmp[c] = zeroExtend ? static_cast<uint32_t>(raw) : static_cast<uint32_t>(static_cast<int32_t>(static_cast<int16_t>(raw)));
                                }
                                if (!addRow)
                                {
                                    std::memcpy(m_vu1Data + destOff, tmp, static_cast<size_t>(components) * 4u);
                                }
                                else
                                {
                                    tmp[0] += vif1_regs.row[0];
                                    tmp[1] += vif1_regs.row[1];
                                    tmp[2] += vif1_regs.row[2];
                                    tmp[3] += vif1_regs.row[3];
                                    std::memcpy(m_vu1Data + destOff, tmp, 16u);
                                }
                                if (++cPos >= wl)
                                {
                                    cPos = 0u;
                                    destVec = (destVec + 1u + strideSkip) & 0x3FFu;
                                }
                                else
                                {
                                    destVec = (destVec + 1u) & 0x3FFu;
                                }
                            }
                        }
                    }
                    else
                    {
                        if (!addRow && components == 4 && (cl == wl || wl == 1u))
                        {
#if defined(_M_X64) || defined(__x86_64__) || defined(_M_IX86) || defined(__i386__)
                            const __m128i zero = _mm_setzero_si128();
                            if (cl == wl && (vuAddr + writeVectorCount <= 1024u))
                            {
                                uint8_t *dstPtr = m_vu1Data + vuAddr * 16u;
                                uint32_t i = 0u;
                                if (zeroExtend)
                                {
                                    for (; i + 4u <= writeVectorCount; i += 4u)
                                    {
                                        const __m128i v = _mm_loadu_si128(reinterpret_cast<const __m128i *>(srcBase + i * 4u));
                                        const __m128i lo16 = _mm_unpacklo_epi8(v, zero);
                                        const __m128i hi16 = _mm_unpackhi_epi8(v, zero);
                                        _mm_storeu_si128(reinterpret_cast<__m128i *>(dstPtr + i * 16u), _mm_unpacklo_epi16(lo16, zero));
                                        _mm_storeu_si128(reinterpret_cast<__m128i *>(dstPtr + (i + 1u) * 16u), _mm_unpackhi_epi16(lo16, zero));
                                        _mm_storeu_si128(reinterpret_cast<__m128i *>(dstPtr + (i + 2u) * 16u), _mm_unpacklo_epi16(hi16, zero));
                                        _mm_storeu_si128(reinterpret_cast<__m128i *>(dstPtr + (i + 3u) * 16u), _mm_unpackhi_epi16(hi16, zero));
                                    }
                                    for (; i < writeVectorCount; ++i)
                                    {
                                        uint32_t raw4 = 0u;
                                        std::memcpy(&raw4, srcBase + i * 4u, 4u);
                                        const __m128i v = _mm_cvtsi32_si128(static_cast<int>(raw4));
                                        _mm_storeu_si128(reinterpret_cast<__m128i *>(dstPtr + i * 16u), _mm_unpacklo_epi16(_mm_unpacklo_epi8(v, zero), zero));
                                    }
                                }
                                else
                                {
                                    for (; i + 4u <= writeVectorCount; i += 4u)
                                    {
                                        const __m128i v = _mm_loadu_si128(reinterpret_cast<const __m128i *>(srcBase + i * 4u));
                                        const __m128i lo16 = _mm_unpacklo_epi8(zero, v);
                                        const __m128i hi16 = _mm_unpackhi_epi8(zero, v);
                                        _mm_storeu_si128(reinterpret_cast<__m128i *>(dstPtr + i * 16u), _mm_srai_epi32(_mm_unpacklo_epi16(zero, lo16), 24));
                                        _mm_storeu_si128(reinterpret_cast<__m128i *>(dstPtr + (i + 1u) * 16u), _mm_srai_epi32(_mm_unpackhi_epi16(zero, lo16), 24));
                                        _mm_storeu_si128(reinterpret_cast<__m128i *>(dstPtr + (i + 2u) * 16u), _mm_srai_epi32(_mm_unpacklo_epi16(zero, hi16), 24));
                                        _mm_storeu_si128(reinterpret_cast<__m128i *>(dstPtr + (i + 3u) * 16u), _mm_srai_epi32(_mm_unpackhi_epi16(zero, hi16), 24));
                                    }
                                    for (; i < writeVectorCount; ++i)
                                    {
                                        uint32_t raw4 = 0u;
                                        std::memcpy(&raw4, srcBase + i * 4u, 4u);
                                        const __m128i v = _mm_cvtsi32_si128(static_cast<int>(raw4));
                                        _mm_storeu_si128(reinterpret_cast<__m128i *>(dstPtr + i * 16u), _mm_srai_epi32(_mm_unpacklo_epi16(zero, _mm_unpacklo_epi8(zero, v)), 24));
                                    }
                                }
                            }
                            else
                            {
                                const uint32_t step = (cl == wl) ? 1u : cl;
                                if (zeroExtend)
                                {
                                    for (uint32_t i = 0; i < writeVectorCount; ++i)
                                    {
                                        uint32_t raw4 = 0u;
                                        std::memcpy(&raw4, srcBase + i * 4u, 4u);
                                        const __m128i v = _mm_cvtsi32_si128(static_cast<int>(raw4));
                                        _mm_storeu_si128(reinterpret_cast<__m128i *>(m_vu1Data + destVec * 16u), _mm_unpacklo_epi16(_mm_unpacklo_epi8(v, zero), zero));
                                        destVec = (destVec + step) & 0x3FFu;
                                    }
                                }
                                else
                                {
                                    for (uint32_t i = 0; i < writeVectorCount; ++i)
                                    {
                                        uint32_t raw4 = 0u;
                                        std::memcpy(&raw4, srcBase + i * 4u, 4u);
                                        const __m128i v = _mm_cvtsi32_si128(static_cast<int>(raw4));
                                        _mm_storeu_si128(reinterpret_cast<__m128i *>(m_vu1Data + destVec * 16u), _mm_srai_epi32(_mm_unpacklo_epi16(zero, _mm_unpacklo_epi8(zero, v)), 24));
                                        destVec = (destVec + step) & 0x3FFu;
                                    }
                                }
                            }
#else
                            const uint32_t step = (cl == wl) ? 1u : cl;
                            for (uint32_t i = 0; i < writeVectorCount; ++i)
                            {
                                const uint8_t *srcVec = srcBase + i * 4u;
                                uint32_t tmp[4];
                                for (int c = 0; c < 4; ++c)
                                {
                                    const uint8_t raw = srcVec[c];
                                    tmp[c] = zeroExtend ? static_cast<uint32_t>(raw) : static_cast<uint32_t>(static_cast<int32_t>(static_cast<int8_t>(raw)));
                                }
                                std::memcpy(m_vu1Data + destVec * 16u, tmp, 16u);
                                destVec = (destVec + step) & 0x3FFu;
                            }
#endif
                        }
                        else
                        {
                            for (uint32_t i = 0; i < writeVectorCount; ++i)
                            {
                                const uint32_t destOff = destVec * 16u;
                                const uint8_t *srcVec = srcBase + i * bytesPerVector;
                                uint32_t tmp[4];
                                if (addRow && components < 4)
                                    std::memcpy(tmp, m_vu1Data + destOff, 16u);
                                for (int c = 0; c < components; ++c)
                                {
                                    const uint8_t raw = srcVec[c];
                                    tmp[c] = zeroExtend ? static_cast<uint32_t>(raw) : static_cast<uint32_t>(static_cast<int32_t>(static_cast<int8_t>(raw)));
                                }
                                if (!addRow)
                                {
                                    std::memcpy(m_vu1Data + destOff, tmp, static_cast<size_t>(components) * 4u);
                                }
                                else
                                {
                                    tmp[0] += vif1_regs.row[0];
                                    tmp[1] += vif1_regs.row[1];
                                    tmp[2] += vif1_regs.row[2];
                                    tmp[3] += vif1_regs.row[3];
                                    std::memcpy(m_vu1Data + destOff, tmp, 16u);
                                }
                                if (++cPos >= wl)
                                {
                                    cPos = 0u;
                                    destVec = (destVec + 1u + strideSkip) & 0x3FFu;
                                }
                                else
                                {
                                    destVec = (destVec + 1u) & 0x3FFu;
                                }
                            }
                        }
                    }
                }
                else
                {
                uint32_t srcIndex = 0u;
                for (uint32_t writeIndex = 0; writeIndex < writeVectorCount; ++writeIndex)
                {
                    const uint32_t cyclePos = writeIndex % wl;
                    const bool sourceAvailable = (cl >= wl) || (cyclePos < cl);

                    uint32_t destVec = 0;
                    if (cl >= wl)
                    {
                        destVec = (vuAddr + (writeIndex / wl) * cl + cyclePos) & 0x3FFu;
                    }
                    else
                    {
                        destVec = (vuAddr + writeIndex) & 0x3FFu;
                    }

                    uint32_t destOff = destVec * 16u;
                    if (destOff + 16u > PS2_VU1_DATA_SIZE)
                    {
                        if (sourceAvailable && srcIndex < sourceVectorCount)
                            ++srcIndex;
                        continue;
                    }

                    uint32_t lanes[4] = {0u, 0u, 0u, 0u};
                    std::memcpy(lanes, m_vu1Data + destOff, sizeof(lanes));
                    uint32_t decompressed[4] = {lanes[0], lanes[1], lanes[2], lanes[3]};
                    bool decoded = false;

                    const uint8_t *srcVec = nullptr;
                    if (sourceAvailable && srcIndex < sourceVectorCount)
                    {
                        srcVec = srcBase + srcIndex * bytesPerVector;
                        ++srcIndex;
                        decoded = true;
                    }

                    auto extend16 = [&](uint16_t raw) -> uint32_t
                    {
                        if (zeroExtend)
                            return static_cast<uint32_t>(raw);
                        return static_cast<uint32_t>(static_cast<int32_t>(static_cast<int16_t>(raw)));
                    };

                    auto extend8 = [&](uint8_t raw) -> uint32_t
                    {
                        if (zeroExtend)
                            return static_cast<uint32_t>(raw);
                        return static_cast<uint32_t>(static_cast<int32_t>(static_cast<int8_t>(raw)));
                    };

                    bool handledFormat = true;
                    if (!decoded)
                    {
                        handledFormat = false;
                    }
                    else if (vl == 0u)
                    {
                        if (components == 1)
                        {
                            uint32_t scalar = 0;
                            std::memcpy(&scalar, srcVec, sizeof(scalar));
                            decompressed[0] = scalar;
                            decompressed[1] = scalar;
                            decompressed[2] = scalar;
                            decompressed[3] = scalar;
                        }
                        else
                        {
                            const uint32_t limit = (components > 4) ? 4u : static_cast<uint32_t>(components);
                            for (uint32_t c = 0; c < limit; ++c)
                            {
                                uint32_t scalar = 0;
                                std::memcpy(&scalar, srcVec + c * 4u, sizeof(scalar));
                                decompressed[c] = scalar;
                            }
                        }
                    }
                    else if (vl == 1u)
                    {
                        if (components == 1)
                        {
                            uint16_t raw = 0;
                            std::memcpy(&raw, srcVec, sizeof(raw));
                            const uint32_t scalar = extend16(raw);
                            decompressed[0] = scalar;
                            decompressed[1] = scalar;
                            decompressed[2] = scalar;
                            decompressed[3] = scalar;
                        }
                        else
                        {
                            const uint32_t limit = (components > 4) ? 4u : static_cast<uint32_t>(components);
                            for (uint32_t c = 0; c < limit; ++c)
                            {
                                uint16_t raw = 0;
                                std::memcpy(&raw, srcVec + c * 2u, sizeof(raw));
                                decompressed[c] = extend16(raw);
                            }
                        }
                    }
                    else if (vl == 2u)
                    {
                        if (components == 1)
                        {
                            const uint32_t scalar = extend8(srcVec[0]);
                            decompressed[0] = scalar;
                            decompressed[1] = scalar;
                            decompressed[2] = scalar;
                            decompressed[3] = scalar;
                        }
                        else
                        {
                            const uint32_t limit = (components > 4) ? 4u : static_cast<uint32_t>(components);
                            for (uint32_t c = 0; c < limit; ++c)
                            {
                                decompressed[c] = extend8(srcVec[c]);
                            }
                        }
                    }
                    else if (vl == 3u && vn == 3u)
                    {
                        // V4-5: packed color-like format in a single 16-bit value.
                        uint16_t packed = 0;
                        std::memcpy(&packed, srcVec, sizeof(packed));
                        decompressed[0] = packed & 0x1Fu;
                        decompressed[1] = (packed >> 5) & 0x1Fu;
                        decompressed[2] = (packed >> 10) & 0x1Fu;
                        decompressed[3] = (packed >> 15) & 0x01u;
                    }
                    else
                    {
                        handledFormat = false;
                    }

                    // Unknown compressed format fallback: preserve legacy raw-copy behavior.
                    if (!handledFormat && decoded && !maskEnable && (vif1_regs.mode == 0u || vif1_regs.mode == 3u))
                    {
                        uint32_t copyBytes = (bytesPerVector < 16u) ? bytesPerVector : 16u;
                        std::memcpy(m_vu1Data + destOff, srcVec, copyBytes);
                        continue;
                    }

                    const bool canAdd = (vl != 3u || vn != 3u);
                    const uint32_t mode = vif1_regs.mode & 3u;
                    const uint32_t colIdx = (cyclePos > 3u) ? 3u : cyclePos;
                    const uint32_t maskCycle = (cyclePos > 3u) ? 3u : cyclePos;

                    for (uint32_t field = 0u; field < 4u; ++field)
                    {
                        uint32_t maskSpec = 0u;
                        if (maskEnable)
                        {
                            const uint32_t shift = ((maskCycle * 4u) + field) * 2u;
                            maskSpec = (vif1_regs.mask >> shift) & 0x3u;
                        }

                        // In fill-write cycles with suspended source reads, treat raw-data selections as row-fill.
                        if (!decoded && maskSpec == 0u)
                            maskSpec = 1u;

                        uint32_t writeVal = lanes[field];
                        if (maskSpec == 0u)
                        {
                            if (handledFormat)
                            {
                                writeVal = decompressed[field];
                                if (canAdd && (mode == 1u || mode == 2u))
                                {
                                    writeVal = writeVal + vif1_regs.row[field];
                                    if (mode == 2u)
                                        vif1_regs.row[field] = writeVal;
                                }
                            }
                        }
                        else if (maskSpec == 1u)
                        {
                            writeVal = vif1_regs.row[field];
                        }
                        else if (maskSpec == 2u)
                        {
                            writeVal = vif1_regs.col[colIdx];
                        }
                        else
                        {
                            continue; // write-protect
                        }

                        lanes[field] = writeVal;
                    }

                    std::memcpy(m_vu1Data + destOff, lanes, sizeof(lanes));
                }
                }
            }
            pos += totalBytes;

            if (pos > sizeBytes)
                break;
            continue;
        }
        else
        {
            continue;
        }
    }
}
