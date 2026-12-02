#pragma once

// Clean-room host HLE for Sony MultiStream V7.1 IOP SIF RPC server (SID 0x00012345).
//
// Targets:
//   - EE RPC client 0x251ED8 / batch builders 0x2554B8..0x256F70 (SID 0x00012345)
//   - IOP STREAM.IRX batch command executor (rpcFunc=0, 0x9CE0), reverb (0xB790),
//     reply packet builder (0x772C), and clean fallback on unhandled opcodes or
//     async IOP CD/file streaming (rpcFunc=1, 0x13460).
//
// Gated behind MSAE_MULTISTREAM_HLE=1|0 (default 0, opt-in).

#include "ps2x/iop/iop_types.h"

#include <array>
#include <cstdint>

class PS2Runtime;

namespace ps2_multistream_hle
{
    constexpr uint32_t kMultiStreamSid = 0x00012345u;
    constexpr uint16_t kBatchMagic = 0x0048u; // 'H'
    constexpr uint32_t kVoiceCount = 48u;
    constexpr uint32_t kCoreCount = 2u;
    constexpr uint32_t kDefaultSpuStartAddr = 0x00005010u;

    enum class VoiceStatus : uint8_t
    {
        Stopped = 0u,
        Playing = 1u,
        Paused = 2u,
        Stopping = 3u,
    };

    struct VoiceState
    {
        VoiceStatus status = VoiceStatus::Stopped;
        bool reverbSend = false;
        bool konDeferred = false;
        bool isStream = false;
        bool looping = false;
        uint16_t volL = 0u;
        uint16_t volR = 0u;
        uint16_t targetVolL = 0u;
        uint16_t targetVolR = 0u;
        uint16_t pitch = 0x1000u;
        uint16_t streamFlags = 0u;
        int16_t parentChannel = -1;
        uint32_t sampleId = 0u;
        uint32_t spuStartAddr = kDefaultSpuStartAddr;
        uint32_t fileId = 0u;
        uint32_t fileOffset = 0u;
        uint32_t fileSize = 0u;
        uint32_t readPos = 0u;
        uint32_t loopCount = 0u;
        uint32_t mibEndMode = 0u;
    };

    struct ReverbCoreState
    {
        bool enabled = false;
        uint16_t mode = 0u; // SD_REV_MODE (0..9)
        uint16_t depthL = 0u;
        uint16_t depthR = 0u;
        uint16_t delay = 0u;
        uint16_t feedback = 0u;
        uint16_t masterVolL = 0x3FFFu;
        uint16_t masterVolR = 0x3FFFu;
        uint32_t workAreaSize = 0u;
        uint32_t esa = 0u;
        uint32_t eea = 0u;
    };

    struct Stats
    {
        uint64_t batchesHandled = 0u;
        uint64_t commandsExecuted = 0u;
        uint64_t fallbackCalls = 0u;
        uint64_t dmaTransfers = 0u;
        uint32_t heartbeat = 0u;
        uint32_t spuStartAddr = kDefaultSpuStartAddr;
    };

    // Runtime env toggle: MSAE_MULTISTREAM_HLE=1|0 (default OFF).
    bool isEnabled();

    // Unit-test override: -1 = use env, 0 = force OFF, 1 = force ON.
    void setEnabledOverrideForTests(int mode);

    // Reset all host MultiStream voice/reverb/stream/stats state (thread-safe).
    void reset();

    // Pure helper: SPU2 reverb work-area byte size for SD_REV_MODE 0..9 (STREAM.IRX 0x143F8).
    uint32_t reverbWorkAreaBytes(uint16_t mode);

    // Pure helper: returns true if a batch subcommand opcode is handled by the host HLE.
    bool isSupportedBatchOpcode(int16_t opcode);

    // Intercept a MultiStream SIF RPC call (SID 0x00012345).
    // Returns true if fully handled (outResult populated and reply written into rdram),
    // or false to fall back cleanly to IOP emulation without mutating state.
    bool tryHandleRpc(PS2Runtime *runtime,
                      uint8_t *rdram,
                      const ps2x::iop::RpcRequest &request,
                      ps2x::iop::RpcResult &outResult);

    // Snapshot accessors for clean-room unit tests and diagnostics.
    VoiceState getVoiceSnapshot(uint32_t voiceIndex);
    ReverbCoreState getReverbSnapshot(uint32_t coreIndex);
    Stats getStatsSnapshot();
} // namespace ps2_multistream_hle
