#pragma once

#include "runtime/gs/gs_backend.h"
#include "runtime/gs/gs_texture_page_cache.h"

#include <array>
#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <mutex>
#include <thread>
#include <vector>

class GSCpuBackend final : public GSRasterBackend
{
public:
    GSCpuBackend();
    ~GSCpuBackend() override;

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

    bool ClearFramebuffer(const GSContext &context, uint32_t rgba) override;
    uint32_t ConsumeLocalToHostBytes(uint8_t *dst, uint32_t maxBytes) override;

    uint32_t ReadVram(uint32_t psm, uint32_t base, uint32_t bw, uint32_t x, uint32_t y) const override;
    void WriteVram(uint32_t psm, uint32_t base, uint32_t bw, uint32_t x, uint32_t y, uint32_t value) override;
    void SnapshotVram(std::vector<uint8_t> &out) const override;
    GSTransferSnapshot GetTransferSnapshot() const override;

private:
    struct QueuedPrimitive
    {
        GSPrimitiveBatch batch;
        int minY = 0;
        int maxY = -1;
        int32_t clutIndex = -1;
    };

    void ResetUnlocked();
    void LoadClutUnlocked(const GSTex0Reg &tex0, const GSTexClutReg &texclut);
    void EnsureDecodedClutUnlocked(const GSDrawState &state);
    void markBatchReadPages(uint32_t startPage, uint32_t pageCount);
    bool batchPagesOverlap(uint32_t startPage, uint32_t pageCount) const;
    void FlushPendingUnlocked(uint8_t reason = 5u);
    void EnsureWorkersStarted();
    void ShutdownWorkers();
    void RasterizePendingRange(int stripY0, int stripY1, uint32_t &outPixels);
    uint32_t ReadVramUnlocked(uint32_t psm, uint32_t base, uint32_t bw, uint32_t x, uint32_t y) const;
    uint32_t ReadTextureVramUnlocked(uint32_t psm, uint32_t base, uint32_t bw, uint32_t x, uint32_t y);
    void WriteVramUnlocked(uint32_t psm, uint32_t base, uint32_t bw, uint32_t x, uint32_t y, uint32_t value);

    void DrawPrimitive(const GSPrimitiveBatch &batch);
    void DrawPrimitiveStrip(const GSPrimitiveBatch &batch, const uint32_t *clut, int stripY0, int stripY1, uint32_t &outPixels);
    void DrawSprite(const GSPrimitiveBatch &batch);
    void DrawSpriteStrip(const GSPrimitiveBatch &batch, const uint32_t *clut, int stripY0, int stripY1, uint32_t &outPixels);
    void DrawTriangle(const GSPrimitiveBatch &batch);
    void DrawTriangleStrip(const GSPrimitiveBatch &batch, const uint32_t *clut, int stripY0, int stripY1, uint32_t &outPixels);
    void DrawLine(const GSPrimitiveBatch &batch);
    void DrawLineStrip(const GSPrimitiveBatch &batch, int stripY0, int stripY1, uint32_t &outPixels);
    void WritePixel(const GSDrawState &state, int x, int y, int z, uint8_t r, uint8_t g, uint8_t b, uint8_t a, uint8_t fog);
    uint32_t SampleTexture(const GSDrawState &state, float s, float t, float q, uint16_t u, uint16_t v);
    uint32_t LookupCLUT(const GSDrawState &state, uint8_t index, uint8_t cpsm, uint8_t csm, uint8_t csa, uint8_t sourcePsm);

    void PerformLocalToLocalTransfer();
    void PerformLocalToHostTransfer();
    PresentationFrame PresentFromLocalMemory(const GSPresentationRequest &request);
    bool CopyFrameToHostRgba(const GSFrameReg &frame,
                             uint32_t width,
                             uint32_t height,
                             std::vector<uint8_t> &outPixels,
                             bool preserveAlpha,
                             bool useLocalMemoryLayout,
                             bool frameBaseIsPages,
                             uint32_t sourceOriginX,
                             uint32_t sourceOriginY) const;

    using WriteVramFunc = void (*)(uint8_t *, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t);
    using ReadVramFunc = uint32_t (*)(uint8_t *, uint32_t, uint32_t, uint32_t, uint32_t);

    static constexpr size_t kPsmHandlerCount = 1u << 6u;
    static constexpr uint32_t kRasterThreadCount = 12u;
    mutable std::mutex m_mutex;
    std::atomic<uintptr_t> m_packetOwnerTag{0u};
    uint8_t *m_vram = nullptr;
    uint32_t m_vramSize = 0;
    std::array<ReadVramFunc, kPsmHandlerCount> m_readVramFuncs{};
    std::array<WriteVramFunc, kPsmHandlerCount> m_writeVramFuncs{};
    std::array<uint16_t, 512> m_clut{};
    std::array<uint32_t, 2> m_clutCbp{};
    bool m_clutDirty = true;
    bool m_decodedClutValid = false;
    uint64_t m_decodedClutKey = 0u;
    std::array<uint32_t, 256> m_decodedClut{};
    int32_t m_lastBatchClutIndex = -1;
    uint64_t m_lastBatchClutKey = 0u;
    std::vector<QueuedPrimitive> m_pendingBatches;
    std::vector<std::array<uint32_t, 256>> m_batchCluts;
    std::array<uint64_t, 8> m_batchReadPages{};
    uint32_t m_batchFbpPage = 0u;
    uint32_t m_batchFbpSpanPages = 0u;
    uint32_t m_batchZbpPage = 0u;
    bool m_batchHasTallPrim = false;
    std::array<uint32_t, 16> m_batchWrittenFbpPages{};
    uint32_t m_batchWrittenFbpCount = 0u;
    bool m_batchOverflowWrite = false;
    GSMem::TexturePageCache m_texturePageCache;

    std::mutex m_workerMutex;
    std::condition_variable m_workerCv;
    std::condition_variable m_workerDoneCv;
    std::vector<std::thread> m_workers;
    bool m_workersStarted = false;
    bool m_workersStop = false;
    uint64_t m_workerGen = 0u;
    std::atomic<uint32_t> m_workersDone{0u};
    std::atomic<uint32_t> m_nextStrip{0u};
    uint32_t m_stripCount = 0u;
    int m_stripHeight = 64;
    std::array<uint32_t, 16u> m_workerPixelCounts{};

    GSTransferCommand m_transfer{};
    GSTransferSnapshot m_transferState{};
    std::vector<uint8_t> m_localToHostBuffer;
    size_t m_localToHostReadPos = 0;
};
