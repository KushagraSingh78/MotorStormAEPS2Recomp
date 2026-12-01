#include "MiniTest.h"
#include "ps2x/iop/ps2_path.h"
#include "../../ps2xIOP/src/emulator/core/iop_memory.h"
#include "../../ps2xIOP/tests/iop_compat_test_support.h"

#include <array>
#include <cmath>
#include <cstdint>
#include <vector>

namespace ps2x::iop
{
    void mixActiveSpu2Audio(int16_t *outStereoInterleaved, uint32_t frameCount);
    void configureSpu2AudioForTest(int interpMode, bool enhance, bool muteHeli, float musicGain, float sfxGain);
    void resetSpu2AudioConfigFromEnv();
    uint64_t getSpu2HeliMuteCount();
    uint64_t getSpu2HeliSignatureHash();
    void setSpu2HeliSignatureOverrideForTest(uint64_t hash);
    void syncActiveSpu2IopCycles(uint64_t iopTotalCycles) noexcept;
}

namespace
{
    uint64_t fnv1a64Bytes(const std::vector<uint8_t> &bytes, size_t len)
    {
        uint64_t h = 0xcbf29ce484222325ULL;
        for (size_t i = 0; i < len && i < bytes.size(); ++i)
        {
            h ^= bytes[i];
            h *= 0x100000001b3ULL;
        }
        return h;
    }

    void writeSpu2RamBlocks(ps2x::iop::detail::IopMemory &mem,
                            uint32_t core,
                            uint32_t ssaHalfwords,
                            const std::vector<uint8_t> &bytes)
    {
        const uint32_t base = (core & 1u) ? 0x1F900400u : 0x1F900000u;
        mem.write16(base + 0x1A8u, static_cast<uint16_t>((ssaHalfwords >> 16u) & 0xFu));
        mem.write16(base + 0x1AAu, static_cast<uint16_t>(ssaHalfwords & 0xFFFFu));
        for (size_t i = 0; i + 1 < bytes.size(); i += 2)
        {
            const uint16_t hw = static_cast<uint16_t>(bytes[i]) |
                                (static_cast<uint16_t>(bytes[i + 1]) << 8u);
            mem.write16(base + 0x1ACu, hw);
        }
    }

    void initSpu2Mixers(ps2x::iop::detail::IopMemory &mem)
    {
        // Core 0 master vol + dry voice mix
        mem.write16(0x1F900760u, 0x3FFFu);
        mem.write16(0x1F900762u, 0x3FFFu);
        mem.write16(0x1F900198u, 0x0FF0u);
        mem.write16(0x1F900188u, 0xFFFFu);
        mem.write16(0x1F90018Au, 0x00FFu);
        mem.write16(0x1F900190u, 0xFFFFu);
        mem.write16(0x1F900192u, 0x00FFu);

        // Core 1 master vol, Core 0 external vol (unity), and mix gates
        mem.write16(0x1F900788u, 0x3FFFu);
        mem.write16(0x1F90078Au, 0x3FFFu);
        mem.write16(0x1F900790u, 0x7FFFu);
        mem.write16(0x1F900792u, 0x7FFFu);
        mem.write16(0x1F900598u, 0x0FFCu);
        mem.write16(0x1F900588u, 0xFFFFu);
        mem.write16(0x1F90058Au, 0x00FFu);
        mem.write16(0x1F900590u, 0xFFFFu);
        mem.write16(0x1F900592u, 0x00FFu);
    }

    void keyOnVoice(ps2x::iop::detail::IopMemory &mem,
                    uint32_t core,
                    uint32_t voice,
                    uint32_t ssaHalfwords,
                    uint16_t pitch)
    {
        const uint32_t cBase = (core & 1u) ? 0x1F900400u : 0x1F900000u;
        const uint32_t vBase = cBase + (voice << 4u);
        const uint32_t aBase = cBase + 0x1C0u + voice * 12u;
        mem.write16(vBase + 0x0u, 0x3FFFu);
        mem.write16(vBase + 0x2u, 0x3FFFu);
        mem.write16(vBase + 0x4u, pitch);
        mem.write16(vBase + 0x6u, 0x00FFu);
        mem.write16(vBase + 0x8u, 0x1FC0u);
        mem.write16(aBase + 0x0u, static_cast<uint16_t>((ssaHalfwords >> 16u) & 0xFu));
        mem.write16(aBase + 0x2u, static_cast<uint16_t>(ssaHalfwords & 0xFFFFu));
        mem.write16(cBase + 0x1A0u, static_cast<uint16_t>(1u << voice));
    }

    std::vector<uint8_t> makeAdpcmToneBlocks(uint32_t blockCount, bool loopForever, bool dcBias)
    {
        std::vector<uint8_t> out(blockCount * 16u, 0u);
        for (uint32_t b = 0u; b < blockCount; ++b)
        {
            const size_t off = b * 16u;
            out[off] = dcBias ? 0x02u : 0x22u; // shift=2, filter=0 (or 2 for AC)
            uint8_t fl = 0x00u;
            if (loopForever)
            {
                if (b == 0u)
                    fl = 0x06u;
                else if (b + 1u == blockCount)
                    fl = 0x03u;
                else
                    fl = 0x02u;
            }
            else if (b + 1u == blockCount)
            {
                fl = 0x01u;
            }
            out[off + 1u] = fl;
            for (size_t i = 2u; i < 16u; ++i)
            {
                if (dcBias)
                {
                    // Zero filter with small positive + negative pair? No, pure positive bias.
                    out[off + i] = 0x33u;
                }
                else
                {
                    out[off + i] = ((i & 1u) == 0u) ? 0x45u : 0xBCu;
                }
            }
        }
        return out;
    }

    double stereoRms(const std::vector<int16_t> &pcm, size_t startFrame = 0u)
    {
        double sumSq = 0.0;
        size_t n = 0u;
        for (size_t i = startFrame * 2u; i < pcm.size(); ++i)
        {
            const double s = static_cast<double>(pcm[i]);
            sumSq += s * s;
            ++n;
        }
        return n ? std::sqrt(sumSq / static_cast<double>(n)) : 0.0;
    }
}

void register_ps2_iop_tests()
{
    MiniTest::Case("PS2IopSubsystem", [](TestCase &tc)
    {
        tc.Run("PS2 path parsing is shared and normalizes ISO/module names", [](TestCase &t)
        {
            const ps2x::iop::ParsedPs2Path cd = ps2x::iop::parsePs2Path("CDROM0:\\MODULES\\LIBSD.IRX;1");
            t.Equals(cd.device, ps2x::iop::Ps2PathDevice::Cdrom,
                     "device names should be case-insensitive");
            t.Equals(cd.path, std::string("MODULES/LIBSD.IRX"),
                     "separators and ISO version suffixes should normalize once");
            t.Equals(ps2x::iop::ps2PathLeafKey(cd), std::string("libsd"),
                     "module lookup should use a normalized IRX leaf key");

            const ps2x::iop::ParsedPs2Path rom = ps2x::iop::parsePs2Path("rom0:ROMVER");
            t.Equals(rom.device, ps2x::iop::Ps2PathDevice::Rom0,
                     "ROM0 should remain a distinct virtual device");
            t.IsFalse(static_cast<bool>(ps2x::iop::parsePs2Path("unknown0:file.irx")),
                      "unsupported devices must not fall through to cdrom0");
        });

        tc.Run("HLE services activate only after a recognized module load", [](TestCase &t)
        {
            iop_test::Host host;
            ps2x::iop::IopSubsystem subsystem(host);
            t.IsFalse(subsystem.canBindRpc(0x80000701u),
                      "LIBSD RPC must not exist before LIBSD is loaded");

            const ps2x::iop::ModuleLoadResult unknown = subsystem.loadModule("rom0:NOT_A_REAL_MODULE");
            t.IsTrue(unknown.handled, "the module manager should return a real load result");
            t.IsTrue(unknown.moduleId < 0, "unknown ROM modules must fail instead of receiving fake IDs");

            const ps2x::iop::ModuleLoadResult loaded = subsystem.loadModule("rom0:LIBSD");
            t.IsTrue(loaded.moduleId > 0, "a registered no-BIOS HLE module should load");
            t.IsTrue(subsystem.canBindRpc(0x80000701u),
                     "loading LIBSD should activate its HLE RPC endpoint");

            ps2x::iop::RpcRequest request{};
            request.sid = 0x80000701u;
            request.function = 3u;
            t.IsTrue(subsystem.handleRpc(request).handled,
                     "the activated LIBSD service should handle its RPC");
            t.Equals(host.audioCalls, 1u, "the RPC should reach the HLE audio contract");

            int32_t stopResult = -1;
            t.IsTrue(subsystem.stopModule(loaded.moduleId, &stopResult),
                     "an HLE module should have a real stoppable lifecycle");
            t.Equals(stopResult, 0, "stopping an HLE module should report success");
            t.IsFalse(subsystem.canBindRpc(0x80000701u),
                      "stopping LIBSD should deactivate its RPC endpoint");
        });

        tc.Run("unknown SID remains unhandled without a loaded IRX", [](TestCase &t)
        {
            iop_test::Host host;
            ps2x::iop::IopSubsystem subsystem(host);

            ps2x::iop::RpcRequest request{};
            request.sid = 0xDEADC0DEu;
            request.function = 0x99u;
            const ps2x::iop::RpcResult result = subsystem.handleRpc(request);
            t.IsFalse(result.handled, "an unknown SID should not be claimed by the IOP subsystem");
            t.Equals(result.resultAddress, 0u, "an unknown SID should not return a guest result address");
            t.IsFalse(result.signalNowaitCompletion, "an unknown SID should not signal nowait completion");
            t.Equals(result.callbackPolicy, ps2x::iop::CallbackPolicy::RuntimeDefault,
                     "an unknown SID should preserve runtime callback handling");
        });

        tc.Run("SPU2 resampling modes (hermite, gaussian, linear) produce clean distinct output", [](TestCase &t)
        {
            const std::vector<uint8_t> adpcm = makeAdpcmToneBlocks(16u, true, false);
            auto renderMode = [&](int mode) -> std::vector<int16_t>
            {
                ps2x::iop::detail::IopMemory mem;
                initSpu2Mixers(mem);
                writeSpu2RamBlocks(mem, 1u, 0x10000u, adpcm);
                ps2x::iop::configureSpu2AudioForTest(mode, false, true, 1.00f, 1.00f);
                keyOnVoice(mem, 1u, 0u, 0x10000u, 0x0555u);
                std::vector<int16_t> pcm(256u * 2u, 0);
                ps2x::iop::mixActiveSpu2Audio(pcm.data(), 256u);
                mem.reset();
                return pcm;
            };

            const std::vector<int16_t> hermite = renderMode(0);
            const std::vector<int16_t> gaussian = renderMode(1);
            const std::vector<int16_t> linear = renderMode(2);
            ps2x::iop::resetSpu2AudioConfigFromEnv();

            t.IsTrue(stereoRms(hermite) > 50.0, "Hermite output should be non-silent");
            t.IsTrue(stereoRms(gaussian) > 50.0, "Gaussian output should be non-silent");
            t.IsTrue(stereoRms(linear) > 50.0, "Linear output should be non-silent");
            t.IsTrue(hermite != gaussian, "Hermite resampling should differ from Gaussian");
            t.IsTrue(hermite != linear, "Hermite resampling should differ from Linear");
            t.IsTrue(gaussian != linear, "Gaussian resampling should differ from Linear");
        });

        tc.Run("SPU2 output polish (MSAE_AUDIO_ENHANCE) blocks DC offset and preserves AC audio", [](TestCase &t)
        {
            const std::vector<uint8_t> dcAdpcm = makeAdpcmToneBlocks(16u, true, true);
            const std::vector<uint8_t> acAdpcm = makeAdpcmToneBlocks(16u, true, false);

            auto measureMeanTail = [&](const std::vector<uint8_t> &adpcm, bool enhance, double &outRms) -> double
            {
                ps2x::iop::detail::IopMemory mem;
                initSpu2Mixers(mem);
                writeSpu2RamBlocks(mem, 1u, 0x10000u, adpcm);
                ps2x::iop::configureSpu2AudioForTest(0, enhance, true, 1.00f, 1.00f);
                keyOnVoice(mem, 1u, 0u, 0x10000u, 0x1000u);
                std::vector<int16_t> pcm(1536u * 2u, 0);
                ps2x::iop::mixActiveSpu2Audio(pcm.data(), 1536u);
                outRms = stereoRms(pcm, 1024u);
                double sum = 0.0;
                for (size_t i = 1024u * 2u; i < pcm.size(); i += 2u)
                    sum += static_cast<double>(pcm[i]);
                mem.reset();
                return sum / 512.0;
            };

            double dcRmsOff = 0.0, dcRmsOn = 0.0, acRmsOn = 0.0;
            const double dcMeanOff = measureMeanTail(dcAdpcm, false, dcRmsOff);
            const double dcMeanOn = measureMeanTail(dcAdpcm, true, dcRmsOn);
            (void)measureMeanTail(acAdpcm, true, acRmsOn);
            ps2x::iop::resetSpu2AudioConfigFromEnv();

            t.IsTrue(std::fabs(dcMeanOff) > 500.0, "unpolished DC ADPCM should have large DC offset");
            t.IsTrue(std::fabs(dcMeanOn) < std::fabs(dcMeanOff) * 0.25,
                     "output polish DC blocker should attenuate DC offset");
            t.IsTrue(acRmsOn > 50.0, "output polish should preserve AC audio");
        });

        tc.Run("SPU2 music/SFX balance applies 1.08x music gain vs 1.00x SFX gain", [](TestCase &t)
        {
            const std::vector<uint8_t> acAdpcm = makeAdpcmToneBlocks(16u, true, false);
            auto renderCore = [&](uint32_t core) -> double
            {
                ps2x::iop::detail::IopMemory mem;
                initSpu2Mixers(mem);
                writeSpu2RamBlocks(mem, core, 0x10000u, acAdpcm);
                ps2x::iop::configureSpu2AudioForTest(0, false, true, 1.08f, 1.00f);
                keyOnVoice(mem, core, 0u, 0x10000u, 0x0555u);
                std::vector<int16_t> pcm(512u * 2u, 0);
                ps2x::iop::mixActiveSpu2Audio(pcm.data(), 512u);
                mem.reset();
                return stereoRms(pcm);
            };

            const double sfxRms = renderCore(0u);
            const double musicRms = renderCore(1u);
            ps2x::iop::resetSpu2AudioConfigFromEnv();

            t.IsTrue(sfxRms > 50.0, "Core 0 SFX RMS should be audible");
            t.IsTrue(musicRms > sfxRms * 1.05 && musicRms < sfxRms * 1.12,
                     "Core 1 music RMS should be ~1.08x louder than Core 0 SFX");
        });

        tc.Run("SPU2 helicopter mute silences matching ADPCM signature while preserving other SFX", [](TestCase &t)
        {
            t.Equals(ps2x::iop::getSpu2HeliSignatureHash(), uint64_t{0x3e87bafa3dcde4e7ULL},
                     "verified MotorStorm helicopter ADPCM hash should remain pinned");

            const std::vector<uint8_t> heliAdpcm = makeAdpcmToneBlocks(16u, false, false);
            const uint64_t heliHash = fnv1a64Bytes(heliAdpcm, 256u);
            std::vector<uint8_t> otherAdpcm = makeAdpcmToneBlocks(16u, true, false);
            otherAdpcm[2u] ^= 0x11u;

            ps2x::iop::detail::IopMemory mem;
            initSpu2Mixers(mem);
            writeSpu2RamBlocks(mem, 0u, 0x10000u, heliAdpcm);
            writeSpu2RamBlocks(mem, 0u, 0x12000u, otherAdpcm);
            ps2x::iop::setSpu2HeliSignatureOverrideForTest(heliHash);
            ps2x::iop::configureSpu2AudioForTest(0, true, true, 1.08f, 1.00f);

            // Key on matching helicopter sound on Core 0 voice 0 -> must mute output yet advance ENDX.
            keyOnVoice(mem, 0u, 0u, 0x10000u, 0x1000u);
            t.Equals(ps2x::iop::getSpu2HeliMuteCount(), uint64_t{1u},
                     "matching helicopter KON should increment heliMuteCount");

            std::vector<int16_t> pcmMuted(512u * 2u, 0);
            ps2x::iop::mixActiveSpu2Audio(pcmMuted.data(), 512u);
            int32_t maxMuted = 0;
            for (int16_t s : pcmMuted)
                maxMuted = std::max(maxMuted, std::abs(static_cast<int32_t>(s)));
            t.Equals(maxMuted, 0, "muted helicopter voice must produce exact silence");
            t.IsTrue((mem.read16(0x1F900340u) & 1u) != 0u,
                     "muted helicopter voice must still advance ADPCM blocks and set ENDX");

            // Non-helicopter SFX on Core 0 voice 1 must remain audible.
            keyOnVoice(mem, 0u, 1u, 0x12000u, 0x0555u);
            std::vector<int16_t> pcmOther(256u * 2u, 0);
            ps2x::iop::mixActiveSpu2Audio(pcmOther.data(), 256u);
            t.IsTrue(stereoRms(pcmOther) > 50.0, "non-helicopter Core 0 SFX must remain audible");
            t.Equals(ps2x::iop::getSpu2HeliMuteCount(), uint64_t{1u},
                     "non-helicopter SFX must not increment heliMuteCount");

            // With MSAE_MUTE_HELI=0 (muteHeli=false), the matching signature plays normally.
            mem.reset();
            initSpu2Mixers(mem);
            writeSpu2RamBlocks(mem, 0u, 0x10000u, heliAdpcm);
            ps2x::iop::configureSpu2AudioForTest(0, true, false, 1.08f, 1.00f);
            keyOnVoice(mem, 0u, 0u, 0x10000u, 0x0555u);
            std::vector<int16_t> pcmUnmuted(256u * 2u, 0);
            ps2x::iop::mixActiveSpu2Audio(pcmUnmuted.data(), 256u);
            t.Equals(ps2x::iop::getSpu2HeliMuteCount(), uint64_t{0u},
                     "muteHeli=false must not mute helicopter voice");
            t.IsTrue(stereoRms(pcmUnmuted) > 50.0,
                     "muteHeli=false must allow helicopter voice to play");

            mem.reset();
            ps2x::iop::resetSpu2AudioConfigFromEnv();
        });

        tc.Run("spu2 volume sweep tracks IOP clock rather than wall-clock mix frames", [](TestCase &t)
        {
            ps2x::iop::detail::IopMemory mem;
            initSpu2Mixers(mem);
            ps2x::iop::configureSpu2AudioForTest(0, true, false, 1.08f, 1.00f);

            const std::vector<uint8_t> toneAdpcm = makeAdpcmToneBlocks(16u, true, false);
            writeSpu2RamBlocks(mem, 0u, 0x10000u, toneAdpcm);
            keyOnVoice(mem, 0u, 0u, 0x10000u, 0x1000u);

            // Reset initial fixed volume to 0, then arm linear increase sweep 0x8023 (+32/sample).
            mem.write16(0x1F900000u, 0x0000u);
            mem.write16(0x1F900002u, 0x0000u);
            ps2x::iop::syncActiveSpu2IopCycles(0ull);
            mem.write16(0x1F900000u, 0x8023u);
            mem.write16(0x1F900002u, 0x8023u);

            // Advance IOP clock by 800 samples (800 * 768 cycles) while mixing 2400 wall-clock frames.
            // Sweep must advance by 800 samples (= 25600, 0x6400) instead of slamming to 0x7FFF.
            ps2x::iop::syncActiveSpu2IopCycles(800ull * 768ull);
            std::vector<int16_t> pcm(2400u * 2u, 0);
            ps2x::iop::mixActiveSpu2Audio(pcm.data(), 2400u);

            const uint16_t volxl = mem.read16(0x1F90000Cu);
            const uint16_t volxr = mem.read16(0x1F90000Eu);
            t.Equals(volxl, uint16_t{0x6400u}, "VOLXL must match 800 IOP-clocked steps (0x6400)");
            t.Equals(volxr, uint16_t{0x6400u}, "VOLXR must match 800 IOP-clocked steps (0x6400)");

            // Direct register read after IOP advance with no audio mix must also flush sweep.
            ps2x::iop::syncActiveSpu2IopCycles(900ull * 768ull);
            const uint16_t volxlFlushed = mem.read16(0x1F90000Cu);
            t.Equals(volxlFlushed, uint16_t{0x7080u}, "VOLXL must flush pending IOP steps (900 * 32 = 0x7080)");

            mem.reset();
            ps2x::iop::resetSpu2AudioConfigFromEnv();
        });

    });
}
