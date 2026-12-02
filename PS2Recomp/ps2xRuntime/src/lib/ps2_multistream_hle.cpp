#include "runtime/ps2_multistream_hle.h"

#include "ps2_runtime.h"
#include "runtime/ps2_audio.h"

#include <algorithm>
#include <atomic>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <unordered_map>
#include <vector>

namespace ps2_multistream_hle
{
    namespace
    {
        constexpr uint32_t kRdramMask = PS2_RAM_MASK;
        constexpr uint32_t kCore0Eea = 0x001FFFFFu;
        constexpr uint32_t kCore1Eea = 0x001DFFFFu;
        constexpr uint32_t kIopReportedFreeMem = 0x00100000u;

        // MultiStream V7.1 batch opcodes verified against SCES_555.73 (0x31FCD0 table)
        // and STREAM.IRX (0x9CE0 dispatcher / 0x141A0 jump table).
        constexpr int16_t kOpPlaySfx = 0x00;
        constexpr int16_t kOpPlayStream = 0x01;
        constexpr int16_t kOpSetVolLr = 0x02;
        constexpr int16_t kOpSetPitch = 0x03;
        constexpr int16_t kOpStopSfx = 0x04;
        constexpr int16_t kOpStopStream = 0x05;
        constexpr int16_t kOpInitSpu = 0x07;
        constexpr int16_t kOpGetCdStatus = 0x09;
        constexpr int16_t kOpInitStream = 0x0C;
        constexpr int16_t kOpAllocStreamBuffer = 0x0D;
        constexpr int16_t kOpSetSpuStartAddress = 0x0E;
        constexpr int16_t kOpCloseStreamBuffer = 0x0F;
        constexpr int16_t kOpSetMaxStreamLimit = 0x10;
        constexpr int16_t kOpEnableFx = 0x13;
        constexpr int16_t kOpDisableFx = 0x14;
        constexpr int16_t kOpSetFxMasterVol = 0x15;
        constexpr int16_t kOpFxAllChansOn = 0x16;
        constexpr int16_t kOpFxAllChansOff = 0x17;
        constexpr int16_t kOpFxChanOn = 0x18;
        constexpr int16_t kOpFxChanOff = 0x19;
        constexpr int16_t kOpPatchSfx = 0x1C;
        constexpr int16_t kOpCreateFileInfo = 0x1F;
        constexpr int16_t kOpFreeFileId = 0x20;
        constexpr int16_t kOpFreeAllFileId = 0x21;
        constexpr int16_t kOpAllocFileRam = 0x23;
        constexpr int16_t kOpFreeFileRam = 0x24;
        constexpr int16_t kOpAllocSfxRam = 0x25;
        constexpr int16_t kOpFreeSfxRam = 0x26;
        constexpr int16_t kOpFreeAllSfxId = 0x27;
        constexpr int16_t kOpFreeSfxId = 0x28;
        constexpr int16_t kOpSetFileOffsetAndSize = 0x29;
        constexpr int16_t kOpInitCd = 0x2A;
        constexpr int16_t kOpSetStreamParent = 0x2B;
        constexpr int16_t kOpSetStreamChild = 0x2C;
        constexpr int16_t kOpAllowKon = 0x2E;
        constexpr int16_t kOpDisableKon = 0x2F;
        constexpr int16_t kOpTransIopToSpu = 0x34;
        constexpr int16_t kOpCdErrorRestart = 0x35;
        constexpr int16_t kOpCdErrorPauseEx = 0x36;
        constexpr int16_t kOpCdCheck = 0x37;
        constexpr int16_t kOpCdErrorRestartEx = 0x38;
        constexpr int16_t kOpPlaySfxLoop = 0x39;
        constexpr int16_t kOpResizeStreamBuffer = 0x47;
        constexpr int16_t kOpInitWait = 0x49;
        constexpr int16_t kOpClosePcmPlayback = 0x4F;
        constexpr int16_t kOpResizeSpuBuffer = 0x52;
        constexpr int16_t kOpSetParam = 0x5C;
        constexpr int16_t kOpSetVolSmooth = 0x60;
        constexpr int16_t kOpSetMibEnd = 0x63;
        constexpr int16_t kOpPauseSpuChans = 0x65;
        constexpr int16_t kOpResumeSpuChans = 0x66;
        constexpr int16_t kOpCreateFileInfoWithHandle = 0x74;

        struct FileInfoEntry
        {
            uint32_t handle = 0u;
            uint32_t flags = 0u;
            uint32_t offset = 0u;
            uint32_t size = 0u;
            bool valid = false;
        };

        struct ParsedCommand
        {
            int16_t opcode = 0;
            uint16_t paramCount = 0u;
            const uint16_t *params = nullptr;
        };

        struct HostMultiStreamState
        {
            std::mutex mutex;
            std::array<VoiceState, kVoiceCount> voices{};
            std::array<ReverbCoreState, kCoreCount> reverb{};
            std::unordered_map<uint32_t, uint32_t> sfxSpuAddressMap;
            std::unordered_map<uint32_t, FileInfoEntry> fileInfoMap;
            uint32_t spuStartAddr = kDefaultSpuStartAddr;
            uint32_t maxStreamLimit = 4u;
            uint32_t heartbeat = 0u;
            uint64_t batchesHandled = 0u;
            uint64_t commandsExecuted = 0u;
            uint64_t fallbackCalls = 0u;
            uint64_t dmaTransfers = 0u;

            HostMultiStreamState()
            {
                resetLocked();
            }

            void resetLocked()
            {
                for (auto &v : voices)
                    v = VoiceState{};
                reverb[0] = ReverbCoreState{};
                reverb[0].eea = kCore0Eea;
                reverb[1] = ReverbCoreState{};
                reverb[1].eea = kCore1Eea;
                sfxSpuAddressMap.clear();
                fileInfoMap.clear();
                spuStartAddr = kDefaultSpuStartAddr;
                maxStreamLimit = 4u;
                heartbeat = 0u;
                batchesHandled = 0u;
                commandsExecuted = 0u;
                fallbackCalls = 0u;
                dmaTransfers = 0u;
            }
        };

        HostMultiStreamState &stateInstance()
        {
            static HostMultiStreamState instance;
            return instance;
        }

        std::atomic<int> g_enabledOverride{-1};

        bool parseEnvToggle(const char *val)
        {
            if (!val || val[0] == '\0')
                return false;
            if (val[0] == '0' && val[1] == '\0')
                return false;
            if (std::strcmp(val, "false") == 0 || std::strcmp(val, "FALSE") == 0 ||
                std::strcmp(val, "off") == 0 || std::strcmp(val, "OFF") == 0)
                return false;
            return true;
        }

        uint16_t readU16Param(const ParsedCommand &cmd, uint16_t idx, uint16_t defVal = 0u)
        {
            if (idx >= cmd.paramCount || !cmd.params)
                return defVal;
            uint16_t v = 0u;
            std::memcpy(&v, cmd.params + idx, sizeof(v));
            return v;
        }

        // EE 0x255648 splits a 32-bit word into two 16-bit halfwords (lo16, hi16).
        uint32_t readU32Param(const ParsedCommand &cmd, uint16_t idx, uint32_t defVal = 0u)
        {
            if (static_cast<uint32_t>(idx) + 1u >= static_cast<uint32_t>(cmd.paramCount) || !cmd.params)
                return defVal;
            const uint32_t lo = readU16Param(cmd, idx);
            const uint32_t hi = readU16Param(cmd, static_cast<uint16_t>(idx + 1u));
            return lo | (hi << 16);
        }

        float normalizedVolume(uint16_t volL, uint16_t volR)
        {
            const uint16_t peak = std::max(volL, volR);
            return std::min(1.0f, static_cast<float>(peak) / 16383.0f);
        }

        float normalizedPitch(uint16_t pitch)
        {
            if (pitch == 0u)
                return 1.0f;
            return std::clamp(static_cast<float>(pitch) / 4096.0f, 0.0625f, 4.0f);
        }

        void applyReverbConfig(ReverbCoreState &coreState,
                               uint32_t coreIdx,
                               uint16_t mode,
                               uint16_t depthL,
                               uint16_t depthR,
                               uint16_t delay,
                               uint16_t feedback)
        {
            const uint32_t eea = (coreIdx == 0u) ? kCore0Eea : kCore1Eea;
            const uint32_t workSize = reverbWorkAreaBytes(mode);
            coreState.enabled = (mode != 0u);
            coreState.mode = mode;
            coreState.depthL = depthL;
            coreState.depthR = depthR;
            coreState.delay = delay;
            coreState.feedback = feedback;
            coreState.workAreaSize = workSize;
            coreState.eea = eea;
            coreState.esa = (workSize > 0u && eea + 1u >= workSize) ? (eea + 1u - workSize) : 0u;
        }

        void executeCommandLocked(HostMultiStreamState &st,
                                  PS2Runtime *runtime,
                                  const ParsedCommand &cmd)
        {
            switch (cmd.opcode)
            {
            case kOpInitSpu:
            {
                for (auto &v : st.voices)
                    v = VoiceState{};
                st.spuStartAddr = kDefaultSpuStartAddr;
                break;
            }
            case kOpSetSpuStartAddress:
            {
                if (cmd.paramCount >= 2u)
                    st.spuStartAddr = readU32Param(cmd, 0u, st.spuStartAddr);
                break;
            }
            case kOpPatchSfx:
            {
                if (cmd.paramCount >= 4u)
                {
                    const uint32_t sfxId = readU32Param(cmd, 0u);
                    const uint32_t spuAddr = readU32Param(cmd, 2u);
                    st.sfxSpuAddressMap[sfxId] = spuAddr;
                }
                break;
            }
            case kOpFreeSfxId:
            {
                if (cmd.paramCount >= 2u)
                    st.sfxSpuAddressMap.erase(readU32Param(cmd, 0u));
                break;
            }
            case kOpFreeAllSfxId:
            case kOpFreeSfxRam:
            {
                st.sfxSpuAddressMap.clear();
                break;
            }
            case kOpPlaySfx:
            case kOpPlaySfxLoop:
            {
                // Wire format (0x255B44): u32 sampleId, u16 chan, u16 volL, u16 volR, u16 pitch, u16 flags, u16 extra
                const uint32_t sampleId = readU32Param(cmd, 0u);
                const uint32_t chan = readU16Param(cmd, 2u);
                if (chan < kVoiceCount)
                {
                    VoiceState &v = st.voices[chan];
                    v.sampleId = sampleId;
                    v.volL = readU16Param(cmd, 3u, 0x3FFFu);
                    v.volR = readU16Param(cmd, 4u, 0x3FFFu);
                    v.targetVolL = v.volL;
                    v.targetVolR = v.volR;
                    v.pitch = readU16Param(cmd, 5u, 0x1000u);
                    v.looping = (cmd.opcode == kOpPlaySfxLoop);
                    v.isStream = false;
                    const auto it = st.sfxSpuAddressMap.find(sampleId);
                    if (it != st.sfxSpuAddressMap.end())
                        v.spuStartAddr = it->second;
                    if (!v.konDeferred)
                    {
                        v.status = VoiceStatus::Playing;
                        if (runtime)
                        {
                            runtime->audioBackend().play(v.spuStartAddr,
                                                         normalizedPitch(v.pitch),
                                                         normalizedVolume(v.volL, v.volR),
                                                         chan);
                        }
                    }
                }
                break;
            }
            case kOpPlayStream:
            {
                // Wire format (0x255938): u32 fileId, u16 packedChan, u16 volL, u16 volR, u16 pitch, u16 flags, u16 mode
                const uint32_t fileId = readU32Param(cmd, 0u);
                const uint16_t packedChan = readU16Param(cmd, 2u);
                const uint32_t chan = static_cast<uint32_t>(packedChan & 0xFFu);
                if (chan < kVoiceCount)
                {
                    VoiceState &v = st.voices[chan];
                    v.isStream = true;
                    v.fileId = fileId;
                    v.volL = readU16Param(cmd, 3u, 0x3FFFu);
                    v.volR = readU16Param(cmd, 4u, 0x3FFFu);
                    v.targetVolL = v.volL;
                    v.targetVolR = v.volR;
                    v.pitch = readU16Param(cmd, 5u, 0x0EB3u);
                    v.streamFlags = readU16Param(cmd, 6u, 0u);
                    v.readPos = 0u;
                    const auto fit = st.fileInfoMap.find(fileId);
                    if (fit != st.fileInfoMap.end() && fit->second.valid)
                    {
                        v.fileOffset = fit->second.offset;
                        v.fileSize = fit->second.size;
                    }
                    if (!v.konDeferred)
                        v.status = VoiceStatus::Playing;
                }
                break;
            }
            case kOpSetVolLr:
            case kOpSetVolSmooth:
            {
                const uint32_t chan = readU16Param(cmd, 0u);
                if (chan < kVoiceCount)
                {
                    VoiceState &v = st.voices[chan];
                    const uint16_t vl = std::min<uint16_t>(readU16Param(cmd, 1u), 0x3FFFu);
                    const uint16_t vr = std::min<uint16_t>(readU16Param(cmd, 2u), 0x3FFFu);
                    v.targetVolL = vl;
                    v.targetVolR = vr;
                    v.volL = vl;
                    v.volR = vr;
                }
                break;
            }
            case kOpSetPitch:
            {
                const uint32_t chan = readU16Param(cmd, 0u);
                if (chan < kVoiceCount)
                {
                    st.voices[chan].pitch = std::min<uint16_t>(readU16Param(cmd, 1u, 0x1000u), 0x3FFFu);
                }
                break;
            }
            case kOpStopSfx:
            case kOpStopStream:
            {
                const uint32_t chan = readU16Param(cmd, 0u);
                if (chan < kVoiceCount)
                {
                    VoiceState &v = st.voices[chan];
                    v.status = VoiceStatus::Stopped;
                    v.konDeferred = false;
                    v.isStream = false;
                    v.parentChannel = -1;
                    if (runtime)
                        runtime->audioBackend().stop(chan);
                }
                break;
            }
            case kOpEnableFx:
            {
                // Wire format (0x2571C0): u16 core, u16 mode, u16 depthL, u16 depthR, u16 delay, u16 feedback
                const uint32_t core = readU16Param(cmd, 0u);
                if (core < kCoreCount)
                {
                    applyReverbConfig(st.reverb[core],
                                      core,
                                      readU16Param(cmd, 1u),
                                      readU16Param(cmd, 2u),
                                      readU16Param(cmd, 3u),
                                      readU16Param(cmd, 4u),
                                      readU16Param(cmd, 5u));
                }
                break;
            }
            case kOpDisableFx:
            {
                const uint32_t core = readU16Param(cmd, 0u);
                if (core < kCoreCount)
                {
                    st.reverb[core].enabled = false;
                    st.reverb[core].mode = 0u;
                    st.reverb[core].depthL = 0u;
                    st.reverb[core].depthR = 0u;
                }
                break;
            }
            case kOpSetFxMasterVol:
            {
                const uint32_t core = readU16Param(cmd, 0u);
                if (core < kCoreCount)
                {
                    st.reverb[core].masterVolL = readU16Param(cmd, 1u);
                    st.reverb[core].masterVolR = readU16Param(cmd, 2u);
                }
                break;
            }
            case kOpFxAllChansOn:
            case kOpFxAllChansOff:
            {
                const uint32_t core = readU16Param(cmd, 0u);
                const bool on = (cmd.opcode == kOpFxAllChansOn);
                if (core < kCoreCount)
                {
                    const uint32_t begin = core * 24u;
                    for (uint32_t c = begin; c < begin + 24u; ++c)
                        st.voices[c].reverbSend = on;
                }
                break;
            }
            case kOpFxChanOn:
            case kOpFxChanOff:
            {
                const uint32_t chan = readU16Param(cmd, 0u);
                if (chan < kVoiceCount)
                    st.voices[chan].reverbSend = (cmd.opcode == kOpFxChanOn);
                break;
            }
            case kOpCreateFileInfo:
            {
                const uint32_t fileId = readU32Param(cmd, 0u);
                const uint32_t handle = readU32Param(cmd, 2u);
                FileInfoEntry &entry = st.fileInfoMap[fileId];
                entry.handle = handle;
                entry.valid = true;
                break;
            }
            case kOpCreateFileInfoWithHandle:
            {
                const uint32_t fileId = readU32Param(cmd, 0u);
                const uint32_t handle = readU32Param(cmd, 2u);
                const uint32_t flags = readU32Param(cmd, 4u);
                FileInfoEntry &entry = st.fileInfoMap[fileId];
                entry.handle = handle;
                entry.flags = flags;
                entry.valid = true;
                break;
            }
            case kOpSetFileOffsetAndSize:
            {
                const uint32_t fileId = readU32Param(cmd, 0u);
                const uint32_t offset = readU32Param(cmd, 2u);
                const uint32_t size = readU32Param(cmd, 4u);
                FileInfoEntry &entry = st.fileInfoMap[fileId];
                entry.offset = offset;
                entry.size = size;
                entry.valid = true;
                break;
            }
            case kOpFreeFileId:
            {
                st.fileInfoMap.erase(readU32Param(cmd, 0u));
                break;
            }
            case kOpFreeAllFileId:
            case kOpFreeFileRam:
            {
                st.fileInfoMap.clear();
                break;
            }
            case kOpSetStreamParent:
            {
                const uint32_t chan = readU16Param(cmd, 0u);
                if (chan < kVoiceCount)
                {
                    st.voices[chan].isStream = true;
                    st.voices[chan].streamFlags = readU16Param(cmd, 1u);
                    st.voices[chan].parentChannel = static_cast<int16_t>(chan);
                    if (cmd.paramCount >= 4u)
                        st.voices[chan].fileId = readU32Param(cmd, 2u);
                }
                break;
            }
            case kOpSetStreamChild:
            {
                const uint16_t packedParent = readU16Param(cmd, 0u);
                const uint32_t chan = readU16Param(cmd, 1u);
                if (chan < kVoiceCount)
                {
                    VoiceState &v = st.voices[chan];
                    v.isStream = true;
                    v.parentChannel = static_cast<int16_t>(packedParent & 0xFFu);
                    v.streamFlags = readU16Param(cmd, 2u);
                    v.volL = readU16Param(cmd, 3u, v.volL);
                    v.volR = readU16Param(cmd, 4u, v.volR);
                    v.targetVolL = v.volL;
                    v.targetVolR = v.volR;
                    if (cmd.paramCount >= 7u)
                        v.fileId = readU32Param(cmd, 5u);
                    if (!v.konDeferred)
                        v.status = VoiceStatus::Playing;
                }
                break;
            }
            case kOpDisableKon:
            {
                const uint32_t chan = readU16Param(cmd, 0u);
                if (chan < kVoiceCount)
                    st.voices[chan].konDeferred = true;
                break;
            }
            case kOpAllowKon:
            {
                const uint32_t chan = readU16Param(cmd, 0u);
                if (chan < kVoiceCount)
                {
                    VoiceState &v = st.voices[chan];
                    v.konDeferred = false;
                    if (v.isStream || v.sampleId != 0u)
                    {
                        v.status = VoiceStatus::Playing;
                        if (runtime && !v.isStream)
                        {
                            runtime->audioBackend().play(v.spuStartAddr,
                                                         normalizedPitch(v.pitch),
                                                         normalizedVolume(v.volL, v.volR),
                                                         chan);
                        }
                    }
                }
                break;
            }
            case kOpTransIopToSpu:
            {
                // u32 iopSrc, u32 spuDst, u32 sizeBytes
                ++st.dmaTransfers;
                break;
            }
            case kOpSetMibEnd:
            {
                const uint32_t chan = readU16Param(cmd, 0u);
                if (chan < kVoiceCount)
                    st.voices[chan].mibEndMode = readU32Param(cmd, 1u);
                break;
            }
            case kOpPauseSpuChans:
            {
                const uint32_t first = readU16Param(cmd, 0u);
                const uint32_t last = readU16Param(cmd, 1u);
                if (first < kVoiceCount && last < kVoiceCount && first <= last)
                {
                    for (uint32_t c = first; c <= last; ++c)
                    {
                        if (st.voices[c].status == VoiceStatus::Playing)
                            st.voices[c].status = VoiceStatus::Paused;
                    }
                }
                break;
            }
            case kOpResumeSpuChans:
            {
                const uint32_t first = readU16Param(cmd, 0u);
                const uint32_t last = readU16Param(cmd, 1u);
                if (first < kVoiceCount && last < kVoiceCount && first <= last)
                {
                    for (uint32_t c = first; c <= last; ++c)
                    {
                        if (st.voices[c].status == VoiceStatus::Paused)
                            st.voices[c].status = VoiceStatus::Playing;
                    }
                }
                break;
            }
            case kOpSetMaxStreamLimit:
            {
                st.maxStreamLimit = std::min<uint32_t>(readU16Param(cmd, 0u, 4u), kVoiceCount);
                break;
            }
            case kOpInitStream:
            case kOpAllocStreamBuffer:
            case kOpCloseStreamBuffer:
            case kOpAllocFileRam:
            case kOpAllocSfxRam:
            case kOpInitCd:
            case kOpGetCdStatus:
            case kOpCdErrorRestart:
            case kOpCdErrorPauseEx:
            case kOpCdCheck:
            case kOpCdErrorRestartEx:
            case kOpResizeStreamBuffer:
            case kOpInitWait:
            case kOpClosePcmPlayback:
            case kOpResizeSpuBuffer:
            case kOpSetParam:
            default:
                break;
            }
        }

        // Populate exact MultiStream V7.1 reply buffer layout (STREAM.IRX 0x772C / EE 0x2563F0..0x256D88).
        void writeReplyPacketLocked(HostMultiStreamState &st,
                                    uint8_t *rdram,
                                    uint32_t recvAddr,
                                    uint32_t recvSize)
        {
            if (!rdram || recvAddr == 0u || recvSize < 4u)
                return;

            const uint32_t normRecv = recvAddr & kRdramMask;
            const uint32_t maxWords = std::min<uint32_t>(recvSize / 4u, (PS2_RAM_SIZE - normRecv) / 4u);
            if (maxWords == 0u)
                return;

            std::vector<uint32_t> reply(maxWords, 0u);
            auto putWord = [&](uint32_t idx, uint32_t val)
            {
                if (idx < maxWords)
                    reply[idx] = val;
            };

            // Emit 9-word entries for each active stream channel (matching STREAM.IRX 0x77B0..0x7980).
            uint32_t activeStreamCount = 0u;
            uint32_t wordCursor = 1u;
            for (uint32_t ch = 0u; ch < kVoiceCount; ++ch)
            {
                const VoiceState &v = st.voices[ch];
                if (!v.isStream || v.status == VoiceStatus::Stopped)
                    continue;
                if (wordCursor + 9u > maxWords)
                    break;

                const uint32_t subState = (v.status == VoiceStatus::Paused) ? 2u : 1u;
                const uint32_t headerWord =
                    ((ch & 0x3Fu) << 4) |
                    ((subState & 0x3u) << 2) |
                    ((v.fileId & 0xFFFFu) << 16);
                putWord(wordCursor + 0u, headerWord);
                putWord(wordCursor + 1u, v.fileOffset);
                putWord(wordCursor + 2u, v.fileSize);
                putWord(wordCursor + 3u, (v.status == VoiceStatus::Playing) ? 1u : 0u);
                putWord(wordCursor + 4u, v.readPos);
                putWord(wordCursor + 5u, 0x4000u); // healthy stream ring headroom
                putWord(wordCursor + 6u, v.loopCount);
                putWord(wordCursor + 7u, (v.spuStartAddr >> 4) & 0xFFFFu);
                putWord(wordCursor + 8u, 0u);

                wordCursor += 9u;
                ++activeStreamCount;
            }

            // Word 0: (activeStreamCount & 0xFF) | (spuDmaBusy << 8)
            putWord(0u, activeStreamCount & 0xFFu);

            // Footer starting at word index `base = 1 + activeStreamCount * 9` (STREAM.IRX 0x79C8..0x7D90).
            const uint32_t base = 1u + activeStreamCount * 9u;
            ++st.heartbeat;
            putWord(base + 0u, st.heartbeat);
            putWord(base + 1u, kIopReportedFreeMem);
            putWord(base + 2u, 0u); // cdBusy = 0
            putWord(base + 3u, 0u); // cdError = 0
            putWord(base + 4u, st.spuStartAddr);

            // Pack 48 x 2-bit voice states into 3 words MSB-first (EE 0x2567B0..0x256844).
            for (uint32_t wordIdx = 0u; wordIdx < 3u; ++wordIdx)
            {
                uint32_t packed = 0u;
                for (uint32_t sub = 0u; sub < 16u; ++sub)
                {
                    const uint32_t voiceIdx = wordIdx * 16u + sub;
                    const uint32_t code = static_cast<uint32_t>(st.voices[voiceIdx].status) & 0x3u;
                    packed |= (code << (30u - sub * 2u));
                }
                putWord(base + 5u + wordIdx, packed);
            }

            // SPU transfer completion word (EE 0x256B74: spuTransferStatus = 0 -> idle/done)
            // and 48 channel SPU2 addresses (EE 0x256B88..0x256BC0).
            const uint32_t tailBase = base + 47u;
            putWord(tailBase + 21u, 0u);
            for (uint32_t ch = 0u; ch < kVoiceCount; ++ch)
            {
                putWord(tailBase + 22u + ch, st.voices[ch].spuStartAddr);
            }

            std::memcpy(rdram + normRecv, reply.data(), static_cast<size_t>(maxWords) * sizeof(uint32_t));
        }
    } // namespace

    bool isEnabled()
    {
        const int ov = g_enabledOverride.load(std::memory_order_relaxed);
        if (ov >= 0)
            return ov != 0;
        static const bool envOn = parseEnvToggle(std::getenv("MSAE_MULTISTREAM_HLE"));
        return envOn;
    }

    void setEnabledOverrideForTests(int mode)
    {
        g_enabledOverride.store(mode, std::memory_order_relaxed);
    }

    void reset()
    {
        HostMultiStreamState &st = stateInstance();
        std::lock_guard<std::mutex> lock(st.mutex);
        st.resetLocked();
    }

    uint32_t reverbWorkAreaBytes(uint16_t mode)
    {
        // Exact STREAM.IRX 0x143F8 work-area size table for SD_REV_MODE 0..9.
        static constexpr uint32_t kTable[10] = {
            0x00000u, // 0: SD_REV_MODE_OFF
            0x026C0u, // 1: SD_REV_MODE_ROOM
            0x01F40u, // 2: SD_REV_MODE_STUDIO_A
            0x04840u, // 3: SD_REV_MODE_STUDIO_B
            0x06FE0u, // 4: SD_REV_MODE_STUDIO_C
            0x0ADE0u, // 5: SD_REV_MODE_HALL
            0x0F6C0u, // 6: SD_REV_MODE_SPACE
            0x18040u, // 7: SD_REV_MODE_ECHO
            0x18040u, // 8: SD_REV_MODE_DELAY
            0x03C00u, // 9: SD_REV_MODE_PIPE
        };
        return (mode < 10u) ? kTable[mode] : 0u;
    }

    bool isSupportedBatchOpcode(int16_t opcode)
    {
        switch (opcode)
        {
        case kOpPlaySfx:
        case kOpPlayStream:
        case kOpSetVolLr:
        case kOpSetPitch:
        case kOpStopSfx:
        case kOpStopStream:
        case kOpInitSpu:
        case kOpGetCdStatus:
        case kOpInitStream:
        case kOpAllocStreamBuffer:
        case kOpSetSpuStartAddress:
        case kOpCloseStreamBuffer:
        case kOpSetMaxStreamLimit:
        case kOpEnableFx:
        case kOpDisableFx:
        case kOpSetFxMasterVol:
        case kOpFxAllChansOn:
        case kOpFxAllChansOff:
        case kOpFxChanOn:
        case kOpFxChanOff:
        case kOpPatchSfx:
        case kOpCreateFileInfo:
        case kOpFreeFileId:
        case kOpFreeAllFileId:
        case kOpAllocFileRam:
        case kOpFreeFileRam:
        case kOpAllocSfxRam:
        case kOpFreeSfxRam:
        case kOpFreeAllSfxId:
        case kOpFreeSfxId:
        case kOpSetFileOffsetAndSize:
        case kOpInitCd:
        case kOpSetStreamParent:
        case kOpSetStreamChild:
        case kOpAllowKon:
        case kOpDisableKon:
        case kOpTransIopToSpu:
        case kOpCdErrorRestart:
        case kOpCdErrorPauseEx:
        case kOpCdCheck:
        case kOpCdErrorRestartEx:
        case kOpPlaySfxLoop:
        case kOpResizeStreamBuffer:
        case kOpInitWait:
        case kOpClosePcmPlayback:
        case kOpResizeSpuBuffer:
        case kOpSetParam:
        case kOpSetVolSmooth:
        case kOpSetMibEnd:
        case kOpPauseSpuChans:
        case kOpResumeSpuChans:
        case kOpCreateFileInfoWithHandle:
            return true;
        default:
            return false;
        }
    }

    bool tryHandleRpc(PS2Runtime *runtime,
                      uint8_t *rdram,
                      const ps2x::iop::RpcRequest &request,
                      ps2x::iop::RpcResult &outResult)
    {
        if (request.sid != kMultiStreamSid || !isEnabled())
            return false;

        HostMultiStreamState &st = stateInstance();

        // rpcFunc == 1 (async IOP CD/file streaming 0x13460) and any unknown rpcFunc
        // fall back cleanly to the IOP STREAM.IRX emulator.
        if (request.function != 0u || !rdram || request.send.address == 0u || request.send.size < 4u)
        {
            std::lock_guard<std::mutex> lock(st.mutex);
            ++st.fallbackCalls;
            return false;
        }

        const uint32_t normSend = request.send.address & kRdramMask;
        if (normSend >= PS2_RAM_SIZE || request.send.size > PS2_RAM_SIZE - normSend)
        {
            std::lock_guard<std::mutex> lock(st.mutex);
            ++st.fallbackCalls;
            return false;
        }

        const uint8_t *pkt = rdram + normSend;
        const uint32_t totalHalfwords = request.send.size / 2u;
        int16_t magic = 0;
        int16_t cmdCount = 0;
        std::memcpy(&magic, pkt + 0u, sizeof(magic));
        std::memcpy(&cmdCount, pkt + 2u, sizeof(cmdCount));

        if (static_cast<uint16_t>(magic) != kBatchMagic || cmdCount < 0 || cmdCount > 1024)
        {
            std::lock_guard<std::mutex> lock(st.mutex);
            ++st.fallbackCalls;
            return false;
        }

        // Phase 1: Validate every subcommand in the batch BEFORE mutating state.
        // If any opcode is unhandled or truncated, fall back atomically to IOP RPC.
        std::vector<uint16_t> halfwords(totalHalfwords, 0u);
        std::memcpy(halfwords.data(), pkt, static_cast<size_t>(totalHalfwords) * sizeof(uint16_t));

        std::vector<ParsedCommand> commands;
        commands.reserve(static_cast<size_t>(cmdCount));

        uint32_t cursor = 2u; // skip { magic, cmdCount }
        for (int16_t i = 0; i < cmdCount; ++i)
        {
            if (cursor + 2u > totalHalfwords)
            {
                std::lock_guard<std::mutex> lock(st.mutex);
                ++st.fallbackCalls;
                return false;
            }
            const int16_t opcode = static_cast<int16_t>(halfwords[cursor + 0u]);
            const int16_t nParams = static_cast<int16_t>(halfwords[cursor + 1u]);
            cursor += 2u;
            if (nParams < 0 || cursor + static_cast<uint32_t>(nParams) > totalHalfwords ||
                !isSupportedBatchOpcode(opcode))
            {
                std::lock_guard<std::mutex> lock(st.mutex);
                ++st.fallbackCalls;
                return false;
            }
            commands.push_back(ParsedCommand{
                opcode,
                static_cast<uint16_t>(nParams),
                (nParams > 0) ? (halfwords.data() + cursor) : nullptr,
            });
            cursor += static_cast<uint32_t>(nParams);
        }

        // Phase 2: Execute validated batch atomically.
        // In live runtime (runtime != nullptr), shadow the batch into HostMultiStreamState
        // and let STREAM.IRX execute + write the authoritative reply packet so real CD/PAK
        // reads, stream positions, and SPU2 synthesis stay 100% synchronized.
        const bool needsIopStreamSync = (runtime != nullptr);
        {
            std::lock_guard<std::mutex> lock(st.mutex);
            for (const ParsedCommand &cmd : commands)
            {
                executeCommandLocked(st, runtime, cmd);
                ++st.commandsExecuted;
            }
            if (needsIopStreamSync)
            {
                ++st.fallbackCalls;
                return false;
            }
            ++st.batchesHandled;
            writeReplyPacketLocked(st, rdram, request.receive.address, request.receive.size);
        }

        outResult = ps2x::iop::RpcResult{};
        outResult.handled = true;
        outResult.resultAddress = request.receive.address;
        outResult.signalCompletion = true;
        outResult.signalNowaitCompletion = true;
        outResult.serverDispatchPolicy = ps2x::iop::ServerDispatchPolicy::Suppress;
        return true;
    }

    VoiceState getVoiceSnapshot(uint32_t voiceIndex)
    {
        HostMultiStreamState &st = stateInstance();
        std::lock_guard<std::mutex> lock(st.mutex);
        if (voiceIndex >= kVoiceCount)
            return VoiceState{};
        return st.voices[voiceIndex];
    }

    ReverbCoreState getReverbSnapshot(uint32_t coreIndex)
    {
        HostMultiStreamState &st = stateInstance();
        std::lock_guard<std::mutex> lock(st.mutex);
        if (coreIndex >= kCoreCount)
            return ReverbCoreState{};
        return st.reverb[coreIndex];
    }

    Stats getStatsSnapshot()
    {
        HostMultiStreamState &st = stateInstance();
        std::lock_guard<std::mutex> lock(st.mutex);
        return Stats{
            st.batchesHandled,
            st.commandsExecuted,
            st.fallbackCalls,
            st.dmaTransfers,
            st.heartbeat,
            st.spuStartAddr,
        };
    }
} // namespace ps2_multistream_hle
