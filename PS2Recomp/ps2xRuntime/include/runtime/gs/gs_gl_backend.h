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
    };

    using DirectTriStripFrontendFn = std::function<bool(const DirectTriStripHeader &,
                                                        const DirectStripVertex *,
                                                        bool /*fromAsyncDrain*/)>;

    void glRegisterDirectTriStripFrontend(GSRasterBackend *backend,
                                          const GS *gs,
                                          DirectTriStripFrontendFn fn);
    bool glTrySubmitDirectTriStripFromVu1(GS *gs,
                                          const DirectTriStripHeader &hdr,
                                          const DirectStripVertex *verts);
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
    void glGetDirectVboStats(GSRasterBackend *backend, DirectVboStats &outStats);
    void glResetDirectVboStats(GSRasterBackend *backend);
    void glSetDirectVboAsyncTestMode(GSRasterBackend *backend, bool enabled);
    void glDrainDirectVboAsyncTest(GSRasterBackend *backend);
} // namespace msae_gs
