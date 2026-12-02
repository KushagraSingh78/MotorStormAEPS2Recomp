#include "MiniTest.h"
#include "ps2x/iop/ps2_path.h"
#include "runtime/ps2_multistream_hle.h"
#include "../../ps2xIOP/src/emulator/core/iop_memory.h"
#include "../../ps2xIOP/tests/iop_compat_test_support.h"

#include <array>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <cstring>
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

        tc.Run("MultiStream V7.1 HLE dispatches voice/reverb/stream batches, builds reply struct, and falls back atomically", [](TestCase &t)
        {
            ps2_multistream_hle::reset();

            // Verify default toggle is OFF when env is unset.
            ps2_multistream_hle::setEnabledOverrideForTests(-1);
            const char *env = std::getenv("MSAE_MULTISTREAM_HLE");
            const bool expectedEnv = (env != nullptr && env[0] != '\0' && env[0] != '0');
            t.Equals(ps2_multistream_hle::isEnabled(), expectedEnv, "MSAE_MULTISTREAM_HLE must default OFF");

            // Exact STREAM.IRX reverb work-area byte sizes (Core 0 Hall & Room).
            t.Equals(ps2_multistream_hle::reverbWorkAreaBytes(1u), 0x026C0u, "SD_REV_MODE_ROOM size");
            t.Equals(ps2_multistream_hle::reverbWorkAreaBytes(5u), 0x0ADE0u, "SD_REV_MODE_HALL size");
            t.Equals(ps2_multistream_hle::reverbWorkAreaBytes(99u), 0u, "out-of-range reverb mode returns 0");

            ps2_multistream_hle::setEnabledOverrideForTests(1);

            constexpr size_t kTestRdramSize = 32u * 1024u * 1024u;
            std::vector<uint8_t> rdram(kTestRdramSize, 0u);
            constexpr uint32_t kSendAddr = 0x00120000u;
            constexpr uint32_t kRecvAddr = 0x00130000u;
            constexpr uint32_t kRecvSize = 0x00001000u;

            auto writeBatch = [&](const std::vector<uint16_t> &words) -> uint32_t
            {
                std::memcpy(rdram.data() + kSendAddr, words.data(), words.size() * sizeof(uint16_t));
                return static_cast<uint32_t>(words.size() * sizeof(uint16_t));
            };

            // Build a realistic MultiStream V7.1 'H' batch:
            //   1. SND_INIT_SPU (0x07)
            //   2. SND_ENABLE_FX (0x13): core=0, mode=5 (HALL), depthL=0x0666, depthR=0x0666, delay=0, fb=0
            //   3. SND_FX_ALL_CHANS_ON (0x16): core=0
            //   4. SND_PATCH_SFX (0x1C): sfxId=7, spuAddr=0x00018000
            //   5. SND_PLAY_SFX_LOOP (0x39): sfxId=7, chan=3, volL=0x2000, volR=0x1800, pitch=0x0C00, flags=0, extra=0
            //   6. SND_SET_VOL_SMOOTH (0x60): chan=3, volL=0x2800, volR=0x2400
            //   7. SND_SET_PITCH (0x03): chan=3, pitch=0x0E00
            //   8. SND_DISABLE_KON (0x2F): chan=44
            //   9. SND_PLAY_STREAM (0x01): fileId=11, chan=44, volL=0x3FFF, volR=0, pitch=0x0EB3, flags=0, mode=0
            //  10. SND_FX_CHAN_OFF (0x19): chan=44
            //  11. SND_ALLOW_KON (0x2E): chan=44
            //  12. SND_PAUSE_SPU_CHANS (0x65): 44..44
            //  13. SND_TRANS_IOP_TO_SPU (0x34): iopSrc=0x40000, spuDst=0x5010, size=0x2000
            //  14. SND_SET_SPU_START_ADDRESS (0x0E): 0x7010
            const std::vector<uint16_t> batch = {
                0x0048u, 14u,
                0x0007u, 0u,
                0x0013u, 6u, 0u, 5u, 0x0666u, 0x0666u, 0u, 0u,
                0x0016u, 1u, 0u,
                0x001Cu, 4u, 7u, 0u, 0x8000u, 0x0001u,
                0x0039u, 8u, 7u, 0u, 3u, 0x2000u, 0x1800u, 0x0C00u, 0u, 0u,
                0x0060u, 3u, 3u, 0x2800u, 0x2400u,
                0x0003u, 2u, 3u, 0x0E00u,
                0x002Fu, 1u, 44u,
                0x0001u, 8u, 11u, 0u, 44u, 0x3FFFu, 0u, 0x0EB3u, 0u, 0u,
                0x0019u, 1u, 44u,
                0x002Eu, 1u, 44u,
                0x0065u, 2u, 44u, 44u,
                0x0034u, 6u, 0x0000u, 0x0004u, 0x5010u, 0x0000u, 0x2000u, 0x0000u,
                0x000Eu, 2u, 0x7010u, 0x0000u,
            };

            ps2x::iop::RpcRequest req{};
            req.sid = ps2_multistream_hle::kMultiStreamSid;
            req.function = 0u;
            req.send = {kSendAddr, writeBatch(batch)};
            req.receive = {kRecvAddr, kRecvSize};

            ps2x::iop::RpcResult res{};
            t.IsTrue(ps2_multistream_hle::tryHandleRpc(nullptr, rdram.data(), req, res),
                     "valid MultiStream batch must be handled by HLE");
            t.IsTrue(res.handled, "RpcResult.handled must be true");
            t.Equals(res.resultAddress, kRecvAddr, "RpcResult.resultAddress must point to receive buffer");

            const auto v3 = ps2_multistream_hle::getVoiceSnapshot(3u);
            t.Equals(static_cast<uint32_t>(v3.status), static_cast<uint32_t>(ps2_multistream_hle::VoiceStatus::Playing),
                     "voice 3 must be playing");
            t.IsTrue(v3.reverbSend, "voice 3 must have Core 0 reverb send enabled");
            t.Equals(v3.volL, uint16_t{0x2800u}, "voice 3 smooth volL updated");
            t.Equals(v3.volR, uint16_t{0x2400u}, "voice 3 smooth volR updated");
            t.Equals(v3.pitch, uint16_t{0x0E00u}, "voice 3 pitch updated");
            t.Equals(v3.spuStartAddr, 0x00018000u, "voice 3 resolved patched SPU2 address");

            const auto v44 = ps2_multistream_hle::getVoiceSnapshot(44u);
            t.Equals(static_cast<uint32_t>(v44.status), static_cast<uint32_t>(ps2_multistream_hle::VoiceStatus::Paused),
                     "stream voice 44 must be paused after SND_PAUSE_SPU_CHANS");
            t.IsFalse(v44.reverbSend, "music stream voice 44 must remain dry after SND_FX_CHAN_OFF");

            const auto rev0 = ps2_multistream_hle::getReverbSnapshot(0u);
            t.IsTrue(rev0.enabled, "Core 0 reverb enabled");
            t.Equals(rev0.mode, uint16_t{5u}, "Core 0 Hall mode");
            t.Equals(rev0.esa, 0x001F5220u, "Core 0 Hall ESA matches 0x1FFFFF + 1 - 0xADE0");

            // Verify exact MultiStream reply packet words in RDRAM.
            auto readReplyWord = [&](uint32_t idx) -> uint32_t
            {
                uint32_t w = 0u;
                std::memcpy(&w, rdram.data() + kRecvAddr + idx * 4u, sizeof(w));
                return w;
            };
            t.Equals(readReplyWord(0u), 1u, "reply[0] must report 1 active stream (ch 44) and spuDmaBusy=0");
            const uint32_t streamHdr = readReplyWord(1u);
            t.Equals((streamHdr >> 4) & 0x3Fu, 44u, "stream entry channel index must be 44");
            t.Equals((streamHdr >> 16) & 0xFFFFu, 11u, "stream entry fileId must be 11");
            const uint32_t base = 1u + 9u;
            t.Equals(readReplyWord(base + 0u), 1u, "heartbeat incremented to 1");
            t.Equals(readReplyWord(base + 4u), 0x7010u, "SPU2 cursor advanced to 0x7010");
            const uint32_t voiceWord0 = readReplyWord(base + 5u);
            const uint32_t voiceWord2 = readReplyWord(base + 7u);
            t.Equals((voiceWord0 >> (30u - 3u * 2u)) & 0x3u, 1u, "packed 2-bit status for voice 3 == Playing (1)");
            t.Equals((voiceWord2 >> (30u - (44u - 32u) * 2u)) & 0x3u, 2u, "packed 2-bit status for voice 44 == Paused (2)");

            // Atomic fallback: unknown opcode in batch must NOT mutate voice 3 pitch or increment heartbeat!
            const std::vector<uint16_t> badBatch = {
                0x0048u, 2u,
                0x0003u, 2u, 3u, 0x0123u, // valid command first
                0x007Fu, 0u,              // unknown opcode -> must abort whole batch cleanly
            };
            req.send = {kSendAddr, writeBatch(badBatch)};
            ps2x::iop::RpcResult fbRes{};
            t.IsFalse(ps2_multistream_hle::tryHandleRpc(nullptr, rdram.data(), req, fbRes),
                      "batch with unknown opcode must fall back to IOP");
            t.Equals(ps2_multistream_hle::getVoiceSnapshot(3u).pitch, uint16_t{0x0E00u},
                     "atomic fallback must not partially execute prior commands in rejected batch");

            // rpcFunc == 1 (async CD/file streaming 0x13460) must fall back cleanly to IOP.
            req.function = 1u;
            t.IsFalse(ps2_multistream_hle::tryHandleRpc(nullptr, rdram.data(), req, fbRes),
                      "rpcFunc=1 async streaming service must fall back to IOP");

            // Non-MultiStream SID must never be intercepted.
            req.sid = 0x80000701u;
            req.function = 0u;
            t.IsFalse(ps2_multistream_hle::tryHandleRpc(nullptr, rdram.data(), req, fbRes),
                      "non-MultiStream SID must pass through untouched");

            const auto stats = ps2_multistream_hle::getStatsSnapshot();
            t.Equals(stats.batchesHandled, uint64_t{1u}, "1 batch handled");
            t.Equals(stats.commandsExecuted, uint64_t{14u}, "14 subcommands executed");
            t.Equals(stats.fallbackCalls, uint64_t{2u}, "2 MultiStream fallback calls recorded");
            t.Equals(stats.dmaTransfers, uint64_t{1u}, "1 SPU DMA transfer recorded");

            ps2_multistream_hle::setEnabledOverrideForTests(-1);
            ps2_multistream_hle::reset();
        });

    });
}
