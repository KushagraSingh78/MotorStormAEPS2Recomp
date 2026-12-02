#pragma once

#include "runtime/gs/gs_backend.h"

#include <array>
#include <atomic>
#include <cstdint>
#include <functional>
#include <memory>
#include <vector>

class GS;

class GSGlBackend final : public GSRasterBackend
{
public:
    GSGlBackend();
    ~GSGlBackend() override;

    void Initialize(uint8_t *vram, uint32_t vramSize) override;
    void Reset() override;

    void BeginPacket() override;
    void EndPacket() override;

    void Submit(const GSPrimitiveBatch &batch) override;
    void LoadClut(const GSTex0Reg &tex0, const GSTexClutReg &texclut) override;

    void BeginTransfer(const GSTransferCommand &command) override;
    void UploadImage(const uint8_t *data, uint32_t sizeBytes) override;

    void Flush() override;
    void TextureFlush() override;
    void Sync(GSSyncReason reason) override;
    PresentationFrame Present(const GSPresentationRequest &request) override;
    bool SupportsDirectHostPresent() const override { return true; }
    bool RenderDirectHostPresent(const GSPresentationRequest &request, int hostWidth, int hostHeight) override;

    bool ClearFramebuffer(const GSContext &context, uint32_t rgba) override;
    uint32_t ConsumeLocalToHostBytes(uint8_t *dst, uint32_t maxBytes) override;

    uint32_t ReadVram(uint32_t psm, uint32_t base, uint32_t bw, uint32_t x, uint32_t y) const override;
    void WriteVram(uint32_t psm, uint32_t base, uint32_t bw, uint32_t x, uint32_t y, uint32_t value) override;
    void SnapshotVram(std::vector<uint8_t> &out) const override;
    GSTransferSnapshot GetTransferSnapshot() const override;

    struct Impl;
    Impl *implPtr() noexcept { return m_impl.get(); }

private:
    std::unique_ptr<Impl> m_impl;
};

namespace msae_gs
{
    // Compact pre-transformed VU1 HLE vertex for Direct VBO submission (MSAE_DIRECT_VBO=1).
    // Preserves 1:1 bit-exact coordinates, depth, STQ, RGBA, fog, and ADC semantics with
    // packed GIF ST+RGBAQ+XYZF2/XYZ2 streams while avoiding VU1 RAM packing and RenderThread
    // GIF bit-unpacking.
    struct DirectStripVertex
    {
        float x = 0.0f;
        float y = 0.0f;
        uint32_t z = 0u;
        float s = 0.0f;
        float t = 0.0f;
        float q = 1.0f;
        uint8_t r = 0u;
        uint8_t g = 0u;
        uint8_t b = 0u;
        uint8_t a = 0u;
        uint8_t fog = 0u;
        uint8_t adc = 0u; // 1 = skip draw (ADC bit set), 0 = draw
        uint16_t pad = 0u;
    };
    static_assert(sizeof(DirectStripVertex) == 32u, "DirectStripVertex must be 32 bytes");

    struct DirectTriStripHeader
    {
        uint32_t vertexCount = 0u;
        uint16_t primReg = 0u;
        uint8_t pre = 0u;
        uint8_t isXyzf2 = 1u;
    };
    static_assert(sizeof(DirectTriStripHeader) == 8u, "DirectTriStripHeader must be 8 bytes");

    struct DirectVboStats
    {
        uint64_t submissions = 0ull;
        uint64_t asyncEnqueues = 0ull;
        uint64_t syncSubmits = 0ull;
        uint64_t verticesSubmitted = 0ull;
        uint64_t trianglesEmitted = 0ull;
        uint64_t fallbacks = 0ull;
        uint64_t gpuVu1Submissions = 0ull;
        uint64_t gpuVu1Vertices = 0ull;
    };

    // Raw pre-clip/untransformed VU1 vertex & chunk header for True GPU Vertex-Shader HLE
    // (MSAE_GPU_VU1_HLE=1). Moves 4x4 MVP transform, 1/W perspective divide, screen-space FTOI4,
    // STQ perspective multiply, and clipW fog evaluation from EE/VU1 CPU into gsVu1Program VS.
    struct GpuVu1RawVertex
    {
        float px = 0.0f;
        float py = 0.0f;
        float pz = 0.0f;
        float u = 0.0f;
        float v = 0.0f;
        uint8_t r = 0u;
        uint8_t g = 0u;
        uint8_t b = 0u;
        uint8_t a = 0u;
        uint8_t adc = 0u;
        uint8_t pad0 = 0u;
        uint16_t pad1 = 0u;
        uint32_t packedNormal = 0u; // 3x signed 10-bit normalized local normal (bits [9:0], [19:10], [29:20])
    };
    static_assert(sizeof(GpuVu1RawVertex) == 32u, "GpuVu1RawVertex must be 32 bytes");

    struct GpuVu1ChunkHeader
    {
        uint32_t vertexCount = 0u;
        uint16_t primReg = 0u;
        uint8_t pre = 0u;
        uint8_t isXyzf2 = 1u;
        float mvp[16]{};
        float uvBiasX = 0.0f;
        float uvBiasY = 0.0f;
        float fogScale = 0.0f;
        float fogBias = 0.0f;
        float model[16]{};
        float vp[16]{};
        uint8_t shadowFlags = 0u; // bit 0: vehicle caster, bit 1: world caster, bit 2: valid VP, bit 3: envmap reflection pass
        uint8_t padShadow[3]{};
        float camWorldPos[3]{};
    };
    static_assert(sizeof(GpuVu1ChunkHeader) == 232u, "GpuVu1ChunkHeader must be 232 bytes");

    // Exact PS2 3-vertex shift-register ADC-to-GL_TRIANGLE_STRIP index builder with
    // primitive restart (0xFFFFFFFFu). Returns the number of indices written.
    // Caller must ensure outIndices has room for at least (2u * vertexCount + 2u) entries.
    uint32_t buildPs2TriStripIndices(uint32_t baseVtx,
                                     const uint8_t *adcBytes,
                                     size_t adcStride,
                                     uint32_t vertexCount,
                                     bool prependRestart,
                                     uint32_t *outIndices,
                                     uint32_t maxIndices);

    using DirectTriStripFrontendFn = std::function<bool(const DirectTriStripHeader &,
                                                        const DirectStripVertex *,
                                                        bool /*fromAsyncDrain*/)>;
    using GpuVu1ChunkFrontendFn = std::function<bool(const GpuVu1ChunkHeader &,
                                                     const GpuVu1RawVertex *,
                                                     bool /*fromAsyncDrain*/)>;

    void glRegisterDirectTriStripFrontend(GSRasterBackend *backend,
                                          const GS *gs,
                                          DirectTriStripFrontendFn fn);
    void glRegisterGpuVu1ChunkFrontend(GSRasterBackend *backend,
                                       const GS *gs,
                                       GpuVu1ChunkFrontendFn fn);
    bool glTrySubmitDirectTriStripFromVu1(GS *gs,
                                          const DirectTriStripHeader &hdr,
                                          const DirectStripVertex *verts);
    bool glTrySubmitGpuVu1ChunkFromVu1(GS *gs,
                                       const GpuVu1ChunkHeader &hdr,
                                       const GpuVu1RawVertex *verts);
    bool glSubmitDirectTriStrip(GSRasterBackend *backend,
                                const GSDrawState &state,
                                const DirectStripVertex *verts,
                                uint32_t vertexCount,
                                bool isXyzf2,
                                GSVertex *vtxQueue,
                                int &vtxCount,
                                int &vtxIndex,
                                float &curS,
                                float &curT,
                                float &curQ,
                                uint8_t &curR,
                                uint8_t &curG,
                                uint8_t &curB,
                                uint8_t &curA,
                                uint16_t curU,
                                uint16_t curV,
                                uint8_t curFog);
    bool glSubmitGpuVu1Chunk(GSRasterBackend *backend,
                             const GSDrawState &state,
                             const GpuVu1ChunkHeader &hdr,
                             const GpuVu1RawVertex *verts,
                             GSVertex *vtxQueue,
                             int &vtxCount,
                             int &vtxIndex,
                             float &curS,
                             float &curT,
                             float &curQ,
                             uint8_t &curR,
                             uint8_t &curG,
                             uint8_t &curB,
                             uint8_t &curA,
                             uint16_t curU,
                             uint16_t curV,
                             uint8_t curFog);
    void glGetDirectVboStats(GSRasterBackend *backend, DirectVboStats &outStats);
    void glResetDirectVboStats(GSRasterBackend *backend);
    void glSetDirectVboAsyncTestMode(GSRasterBackend *backend, bool enabled);
    void glDrainDirectVboAsyncTest(GSRasterBackend *backend);
} // namespace msae_gs
